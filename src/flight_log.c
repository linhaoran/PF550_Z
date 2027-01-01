#include "flight_log.h"
#include "app_config.h"
#include "pf550_ver_info.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/sys/crc.h>

LOG_MODULE_REGISTER(flight_log, LOG_LEVEL_INF);

/* ---------- Flash Geometry & Formats (nRF52840: 4 KB pages, 4B write align) ---------- */
#define FL_PAGE_SIZE          4096u
#define FL_EV_PAGES           7u    /* A  zone: storage_partition      = 28 KB */
#define FL_B1_PAGES           20u   /* B1 zone: flight_norm_partition  = 80 KB */
#define FL_B2_PAGES           12u   /* B2 zone: flight_fault_partition = 48 KB */

#define FL_EV_PAGE_MAGIC      0x50464556u /* "PFEV" */
#define FL_EV_REC_MAGIC       0xA55Au
#define FL_EV_MAX_TEXT        104u
#define FL_EV_STAGE_BYTES     2048u       /* 2 KB RAM staging for A-zone events */

#define FL_SESS_MAGIC         0x50465331u /* "PFS1" (DEBUG 5s snapshot session) */
#define FL_SESS_VERSION       2u          /* v2: 16B/5s + native start_time & tz_qhr */
#define FL_MAX_RAM_SAMPLES    1408u       /* 1408 * 16 B = 22,528 B (22 KB -> 117 min @ 5s) */
#define FL_MAX_SESS_PAGES     6u          /* 6 * 4096 = 24,576 B >= 64 + 22,528 B */

#define FL_COACH_MAGIC         0x50464331u /* "PFC1" (COACH 64B/stroke force-curve session) */
#define FL_COACH_VERSION       3u          /* v3: 2nd-order 4-bit DPCM2 (78 pts) + native start_time & tz_qhr */
#define FL_COACH_PAGES         (FL_B1_PAGES + FL_B2_PAGES) /* 20 + 12 = 32 pages (128 KB) */
#define FL_COACH_CURVE_BYTES   40u
#define FL_COACH_DPCM2_MAX_PTS 78u         /* 2B (y0, y1) + 38B (76 x 4-bit residuals) = 78 pts */
#define FL_COACH_MAX_STROKES   640u        /* 640 * 64 B = 40,960 B (40 KB -> ~7,000m / 32 min) */
#define FL_COACH_MAX_SESS_PGS  11u         /* 11 * 4096 = 45,056 B >= 64 + 40,960 B */
#define FL_CURVE_MAX_PTS      128u
#define FL_CURVE_MISSING_VAL  0xFFFFu

struct fl_ev_page_hdr {
	uint32_t magic;
	uint32_t page_seq;
	uint32_t boot_seq;
	uint32_t reserved;
};
BUILD_ASSERT(sizeof(struct fl_ev_page_hdr) == 16u, "fl_ev_page_hdr must be 16B");

struct fl_ev_rec_hdr {
	uint16_t magic;
	uint8_t  level;
	uint8_t  text_len;
	uint32_t uptime_ms;
	uint32_t crc32;
};
BUILD_ASSERT(sizeof(struct fl_ev_rec_hdr) == 12u, "fl_ev_rec_hdr must be 12B");

/* 16-byte compact 5-second rowing telemetry snapshot (DEBUG profile) */
struct fl_sample {
	uint16_t rel_sec;
	uint8_t  drx;
	uint8_t  dtx;
	uint16_t meters;
	uint16_t watts;
	uint16_t pace_s;
	uint8_t  spm;
	uint8_t  hr;
	uint8_t  max_stroke_dt_ds;
	uint8_t  q_drops;
	uint16_t flags;
};
BUILD_ASSERT(sizeof(struct fl_sample) == 16u, "fl_sample must be 16B");

/* 64-byte per-stroke telemetry + 40B encoded force curve (COACH profile)
 * v1: 40 x uint8 resampled points; v2: 2nd-order 4-bit DPCM2 (up to 78 points).
 * Exact divisor of 4096B Flash page & 512B IO buffer -> zero cross-page struct split. */
struct fl_coach_stroke {
	uint16_t rel_sec;
	uint16_t meters;
	uint16_t watts;
	uint16_t pace_s;
	uint16_t peak_raw;
	uint16_t avg_raw;
	uint16_t drive_ms;
	uint16_t max_pos;
	uint8_t  spm;
	uint8_t  hr;
	uint8_t  drag;
	uint8_t  raw_pts_cnt;
	uint8_t  gap_cnt;
	uint8_t  interp_cnt;
	uint16_t flags;
	uint8_t  curve[FL_COACH_CURVE_BYTES];
};
BUILD_ASSERT(sizeof(struct fl_coach_stroke) == 64u, "fl_coach_stroke must be 64B");

/* 64-byte workout session header v3 (stored at offset 0 of session's first page) */
struct fl_sess_hdr {
	uint32_t magic;
	uint16_t session_id;
	uint16_t boot_seq;
	uint32_t start_time; /* >= FL_EPOCH_MIN: UTC Unix epoch; < FL_EPOCH_MIN: unsynced uptime_s */
	uint16_t version;
	uint16_t fault_mask;
	uint16_t duration_s;
	uint16_t meters;
	uint16_t strokes;
	uint16_t avg_watts;
	uint16_t cal;
	uint8_t  avg_hr;
	uint8_t  max_hr;
	uint8_t  min_drx;
	uint8_t  max_stroke_dt_ds;
	uint8_t  rower_disc_reason;
	uint8_t  periph_disc_reason;
	uint32_t rx_total;
	uint32_t tx_total;
	uint16_t row_drops;
	uint16_t aux_drops;
	uint16_t pf550_skips;
	uint16_t sample_count;
	uint8_t  samples_wrapped;
	uint8_t  end_reason; /* 0=STOP, 1=ROWER_DISC, 2=IDLE_SLEEP, 3=MANUAL */
	uint16_t gap_strokes;
	uint16_t interp_points;
	uint8_t  avg_drag;
	int8_t   tz_qhr;     /* UTC offset in 15-min steps (UTC+8 = +32, -128 = unknown) */
	uint32_t data_crc32;
	uint32_t hdr_crc32;
};
BUILD_ASSERT(sizeof(struct fl_sess_hdr) == 64u, "fl_sess_hdr must be 64B");

/* ---------- RAM Buffers (DEBUG: ~24 KB, COACH: ~42 KB) ---------- */
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
static struct fl_coach_stroke ram_strokes[FL_COACH_MAX_STROKES]; /* 40,960 B */
static uint16_t fl_c_buf[FL_CURVE_MAX_PTS];                      /* 256 B in-place assembler */
static bool     fl_c_in_progress;
static uint16_t fl_c_bytes;
static uint16_t fl_c_next_off;
static uint8_t  fl_c_gap_cnt;
static uint32_t fl_c_start_ms;
static uint32_t fl_c_last_ms;
static uint16_t fl_c_max_pos;
static uint8_t  fl_live_hr;
static uint8_t  fl_live_drag;
static uint16_t fl_live_conn_flags;
#else
static struct fl_sample ram_samples[FL_MAX_RAM_SAMPLES]; /* 22,528 B */
#endif
static uint8_t ev_stage_buf[FL_EV_STAGE_BYTES] __aligned(4); /* 2,048 B */
static uint16_t ev_stage_len;
static uint32_t ev_stage_drops;

/* Scratch buffer for 4B-aligned flash reads/writes (512 B, protected by flash_mutex) */
static uint8_t flash_io_buf[512] __aligned(4);
static uint8_t ev_flush_buf[256] __aligned(4);
static struct {
	struct fl_sess_hdr h;
	uint8_t pg;
} list_items_buf[IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH) ? FL_COACH_PAGES : FL_B1_PAGES];

static struct k_spinlock ram_lock;
static K_MUTEX_DEFINE(flash_mutex);

/* Dedicated lowest-priority workqueue for Flash erase/write (zero BLE/ANT+ interference) */
K_THREAD_STACK_DEFINE(fl_wq_stack, 1536);
static struct k_work_q fl_wq;
static struct k_work_delayable fl_flush_work;
static atomic_t pending_flush_session = ATOMIC_INIT(0);
static atomic_t flush_in_progress = ATOMIC_INIT(0);

/* Partition state */
static bool fl_ready;
static uint32_t cur_boot_seq = 1u;
static uint32_t next_session_id = 1u;
static uint32_t boot_reset_cause;

/* A-zone cursor */
static uint8_t  ev_cur_page;
static uint16_t ev_cur_off;
static uint32_t ev_cur_seq;

/* B1 / B2 circular page ring cursors */
struct fl_ring_state {
	uint8_t  part_id;
	uint8_t  num_pages;
	uint8_t  next_page;
	uint32_t last_sess_id;
	const char *label;
};

#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
static struct fl_ring_state coach_ring = {
	.part_id = FIXED_PARTITION_ID(flight_norm_partition), /* spans B1 (20pg) + B2 (12pg) */
	.num_pages = FL_COACH_PAGES,
	.label = "COACH-128K",
};
#else
static struct fl_ring_state b1_ring = {
	.part_id = FIXED_PARTITION_ID(flight_norm_partition),
	.num_pages = FL_B1_PAGES,
	.label = "B1-NORM",
};

static struct fl_ring_state b2_ring = {
	.part_id = FIXED_PARTITION_ID(flight_fault_partition),
	.num_pages = FL_B2_PAGES,
	.label = "B2-FAULT",
};
#endif

/* ---------- Active Workout Session & 9-Condition Fault Detector State ---------- */
struct fl_live_session {
	bool     active;
	uint32_t start_ms;
	uint32_t last_act_ms;
	uint32_t last_tick_ms;
	uint16_t fault_mask;

	/* Ring buffer write cursor in ram_samples[] */
	uint16_t head;
	uint16_t count;
	bool     wrapped;

	/* Cumulative workout stats */
	bool     have_base;
	uint32_t base_meters;
	uint16_t base_strokes;
	uint32_t cur_meters;
	uint16_t cur_strokes;
	uint16_t cur_watts;
	uint16_t cur_pace_s;
	uint8_t  cur_spm;
	uint32_t watts_sum;
	uint32_t watts_cnt;
	uint32_t hr_sum;
	uint32_t hr_cnt;
	uint8_t  hr_max;

	/* Deltas for 5s tick */
	bool     have_sess_base;
	uint32_t prev_tick_meters;
	uint16_t prev_tick_strokes;
	uint32_t start_rx;
	uint32_t start_tx;
	uint32_t start_row_drops;
	uint32_t start_aux_drops;
	uint32_t start_pf_skips;
	uint32_t last_rx;
	uint32_t last_tx;
	uint32_t last_row_drops;
	uint32_t last_aux_drops;
	uint32_t last_pf_skips;

	/* Anomaly detector accumulators */
	uint8_t  min_active_drx;
	uint8_t  consec_low_drx;
	uint8_t  win_max_stroke_dt_ds;
	uint8_t  sess_max_stroke_dt_ds;
	uint32_t last_stroke_ms;
	uint32_t last_stroke_m;
	uint8_t  consec_stroke_lag;
	uint8_t  hr_first_val;
	uint16_t hr_same_strokes;
	bool     hr_varied;
	uint8_t  rower_disc_reason;
	uint8_t  periph_disc_reason;
	uint8_t  end_reason;
	uint32_t start_time;     /* >= FL_EPOCH_MIN: UTC Unix epoch; else uptime_s at workout start */
	uint32_t start_uptime_s; /* monotonic uptime_s at workout start (for retroactive upgrade) */
	int8_t   tz_qhr;         /* 15-min UTC offset, FL_TZ_UNCHECKED (-127), or FL_TZ_UNKNOWN (-128) */
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	uint16_t gap_strokes;
	uint32_t interp_points;
	uint32_t drag_sum;
	uint16_t drag_cnt;
#endif
};

static struct fl_live_session live;

/* Wall-clock anchor synced via Chuandao 0x23 / PF550-Sync TIME (P1) or rower FEC2 (P2) */
#define FL_MAX_FORWARD_JUMP_S (365u * 86400u)
static int64_t  g_boot_epoch_s;       /* 0 = unsynced; >0 = unix_s - (k_uptime_get() / 1000) */
static int64_t  g_rower_boot_epoch_s; /* P2 rower RTC anchor (for retroactive P1 delta fix) */
static int8_t   g_tz_qhr = FL_TZ_UNKNOWN;
static bool     g_clock_trusted;     /* true once P1 (Beacon / App 0x23 / PF550-Sync TIME) has synced */
static uint32_t g_first_sync_epoch_s;/* earliest P1 trusted sync UTC epoch since boot (0 = unsynced) */
static uint32_t g_max_known_epoch_s; /* high-water mark from stored trusted sessions & P1 sync */

/* Persisted runtime config (restored from A-zone CFG records on boot) */
static struct fl_persisted_cfg g_persisted_cfg = {
	.idle_timeout_s  = CONFIG_PF550_IDLE_TIMEOUT_SEC,
	.led_dim         = 0u,
	.sync_idle_s     = 60u,
	.rx_mode         = FL_CFG_RX_MODE_WILDCARD,
	.rx_name         = "PF-R550*",
	.out_enable_mask = FL_CFG_OUT_ALL,
	.pf550_name      = CONFIG_PF550_ADV_NAME,
	.pm5_name        = CONFIG_PM5_ADV_NAME,
	.ftms_name       = CONFIG_FTMS_ADV_NAME,
	.ant_dev_num     = CONFIG_PF550_ANT_DEVICE_NUM,
};
static bool g_cfg_replaying;

/* Monotonic tick counters preserved across idle -> active session transitions */
static bool     g_have_prev_tick;
static uint32_t g_prev_tick_ms;
static uint32_t g_prev_rx;
static uint32_t g_prev_tx;
static uint32_t g_prev_row_drops;
static uint32_t g_prev_aux_drops;
static uint32_t g_prev_pf_skips;

/* Snapshot frozen for async Flash flush */
static struct fl_sess_hdr flush_hdr;
static uint16_t flush_start_idx;
static uint16_t flush_sample_cnt;
static bool     flush_has_session;

static inline uint32_t align4(uint32_t n)
{
	return (n + 3u) & ~3u;
}

static uint32_t calc_sess_hdr_crc(const struct fl_sess_hdr *h)
{
	return crc32_ieee((const uint8_t *)h, offsetof(struct fl_sess_hdr, hdr_crc32));
}

static uint32_t calc_ev_rec_crc(const struct fl_ev_rec_hdr *h, const uint8_t *text)
{
	uint32_t c = crc32_ieee((const uint8_t *)h, offsetof(struct fl_ev_rec_hdr, crc32));
	return crc32_ieee_update(c, text, h->text_len);
}

static void format_fault_mask(uint16_t mask, char *buf, size_t len)
{
	if (mask == 0u) {
		snprintk(buf, len, "OK");
		return;
	}
	static const struct {
		uint16_t bit;
		const char *name;
	} names[] = {
		{ FL_FAULT_ROWER_DISC,   "ROWER_DISC" },
		{ FL_FAULT_ROWER_SILENT, "SILENT_12S" },
		{ FL_FAULT_LINK_STALL,   "LINK_STALL" },
		{ FL_FAULT_STROKE_LAG,   "STROKE_LAG" },
		{ FL_FAULT_Q_OVERFLOW,   "Q_OVERFLOW" },
		{ FL_FAULT_MAIN_JITTER,  "MAIN_JITTER" },
		{ FL_FAULT_PERIPH_0X08,  "PERIPH_0x08" },
		{ FL_FAULT_HR_FROZEN,    "HR_FROZEN" },
		{ FL_FAULT_MCU_RESET,    "MCU_RESET" },
	};
	size_t pos = 0;
	buf[0] = '\0';
	for (size_t i = 0; i < ARRAY_SIZE(names); i++) {
		if (mask & names[i].bit) {
			pos += snprintk(buf + pos, (pos < len) ? (len - pos) : 0,
					"%s%s", pos ? "|" : "", names[i].name);
		}
	}
}

static void cfg_copy_str(char *dst, size_t dst_sz, const char *src)
{
	if (!dst || dst_sz == 0u) {
		return;
	}
	if (!src) {
		dst[0] = '\0';
		return;
	}
	size_t n = strlen(src);
	if (n >= dst_sz) {
		n = dst_sz - 1u;
	}
	memcpy(dst, src, n);
	dst[n] = '\0';
}

static bool is_valid_ascii_name(const char *s, size_t max_len)
{
	if (!s) {
		return false;
	}
	size_t len = strlen(s);
	if (len == 0u || len > max_len) {
		return false;
	}
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)s[i];
		if (c < 0x20u || c > 0x7Eu || c == '"' || c == '\\') {
			return false;
		}
	}
	return true;
}

void flight_log_cfg_set_defaults(struct fl_persisted_cfg *out)
{
	if (!out) {
		return;
	}
	memset(out, 0, sizeof(*out));
	out->idle_timeout_s  = CONFIG_PF550_IDLE_TIMEOUT_SEC;
	out->led_dim         = 0u;
	out->sync_idle_s     = 60u;
	out->rx_mode         = FL_CFG_RX_MODE_WILDCARD;
	cfg_copy_str(out->rx_name, sizeof(out->rx_name), "PF-R550*");
	out->out_enable_mask = FL_CFG_OUT_ALL;
	cfg_copy_str(out->pf550_name, sizeof(out->pf550_name), CONFIG_PF550_ADV_NAME);
	cfg_copy_str(out->pm5_name, sizeof(out->pm5_name), CONFIG_PM5_ADV_NAME);
	cfg_copy_str(out->ftms_name, sizeof(out->ftms_name), CONFIG_FTMS_ADV_NAME);
	out->ant_dev_num     = CONFIG_PF550_ANT_DEVICE_NUM;
}

bool flight_log_cfg_validate(const struct fl_persisted_cfg *cfg)
{
	if (!cfg) {
		return false;
	}
	if (cfg->idle_timeout_s != 0u &&
	    (cfg->idle_timeout_s < 60u || cfg->idle_timeout_s > 3600u)) {
		return false;
	}
	if (cfg->led_dim > 2u) {
		return false;
	}
	if (cfg->sync_idle_s < 30u || cfg->sync_idle_s > 300u) {
		return false;
	}
	if (cfg->rx_mode > FL_CFG_RX_MODE_EXACT) {
		return false;
	}
	if (!is_valid_ascii_name(cfg->rx_name, FL_CFG_RX_MAX_LEN)) {
		return false;
	}
	if (cfg->out_enable_mask > FL_CFG_OUT_ALL) {
		return false;
	}
	if (!is_valid_ascii_name(cfg->pf550_name, FL_CFG_PF550_MAX_LEN)) {
		return false;
	}
	if (!is_valid_ascii_name(cfg->pm5_name, FL_CFG_PM5_MAX_LEN)) {
		return false;
	}
	if (!is_valid_ascii_name(cfg->ftms_name, FL_CFG_FTMS_MAX_LEN)) {
		return false;
	}
	if (cfg->ant_dev_num < 1u) {
		return false;
	}
	if (cfg->rx_mode == FL_CFG_RX_MODE_EXACT &&
	    (cfg->out_enable_mask & FL_CFG_OUT_PF550) &&
	    strcmp(cfg->rx_name, cfg->pf550_name) == 0) {
		return false;
	}
	return true;
}

static inline bool cfg_numeric_is_default(const struct fl_persisted_cfg *c)
{
	return c->idle_timeout_s == CONFIG_PF550_IDLE_TIMEOUT_SEC &&
	       c->led_dim == 0u &&
	       c->sync_idle_s == 60u &&
	       c->ant_dev_num == CONFIG_PF550_ANT_DEVICE_NUM &&
	       c->out_enable_mask == FL_CFG_OUT_ALL &&
	       c->rx_mode == FL_CFG_RX_MODE_WILDCARD;
}

static bool is_cfg_record_text(const char *txt, uint8_t len)
{
	if (!txt || len < 4u) {
		return false;
	}
	return (len >= 5u && memcmp(txt, "CFG ", 4u) == 0) ||
	       (len >= 8u && memcmp(txt, "CFG_RX ", 7u) == 0) ||
	       (len >= 8u && memcmp(txt, "CFG_PF ", 7u) == 0) ||
	       (len >= 9u && memcmp(txt, "CFG_PM5 ", 8u) == 0) ||
	       (len >= 10u && memcmp(txt, "CFG_FTMS ", 9u) == 0) ||
	       (len == 9u && memcmp(txt, "CFG_RESET", 9u) == 0);
}

static void parse_cfg_from_text(const char *txt, uint8_t len, struct fl_persisted_cfg *out)
{
	if (!txt || !out || !is_cfg_record_text(txt, len)) {
		return;
	}
	char buf[FL_EV_MAX_TEXT + 1];
	uint8_t n = (len < sizeof(buf) - 1u) ? len : (uint8_t)(sizeof(buf) - 1u);
	memcpy(buf, txt, n);
	buf[n] = '\0';

	if (strcmp(buf, "CFG_RESET") == 0) {
		flight_log_cfg_set_defaults(out);
		return;
	}
	if (strncmp(buf, "CFG_RX ", 7) == 0) {
		if (is_valid_ascii_name(buf + 7, FL_CFG_RX_MAX_LEN)) {
			cfg_copy_str(out->rx_name, sizeof(out->rx_name), buf + 7);
		}
		return;
	}
	if (strncmp(buf, "CFG_PF ", 7) == 0) {
		if (is_valid_ascii_name(buf + 7, FL_CFG_PF550_MAX_LEN)) {
			cfg_copy_str(out->pf550_name, sizeof(out->pf550_name), buf + 7);
		}
		return;
	}
	if (strncmp(buf, "CFG_PM5 ", 8) == 0) {
		if (is_valid_ascii_name(buf + 8, FL_CFG_PM5_MAX_LEN)) {
			cfg_copy_str(out->pm5_name, sizeof(out->pm5_name), buf + 8);
		}
		return;
	}
	if (strncmp(buf, "CFG_FTMS ", 9) == 0) {
		if (is_valid_ascii_name(buf + 9, FL_CFG_FTMS_MAX_LEN)) {
			cfg_copy_str(out->ftms_name, sizeof(out->ftms_name), buf + 9);
		}
		return;
	}

	const char *p;
	if ((p = strstr(buf, "idle=")) != NULL) {
		int v = atoi(p + 5);
		if (v == 0 || (v >= 60 && v <= 3600)) {
			out->idle_timeout_s = (uint16_t)v;
		}
	}
	if ((p = strstr(buf, "dim=")) != NULL) {
		int v = atoi(p + 4);
		if (v >= 0 && v <= 2) {
			out->led_dim = (uint8_t)v;
		}
	}
	if ((p = strstr(buf, "sync=")) != NULL) {
		int v = atoi(p + 5);
		if (v >= 30 && v <= 300) {
			out->sync_idle_s = (uint16_t)v;
		}
	}
	if ((p = strstr(buf, "ant=")) != NULL) {
		int v = atoi(p + 4);
		if (v >= 1 && v <= 65535) {
			out->ant_dev_num = (uint16_t)v;
		}
	}
	if ((p = strstr(buf, "mask=")) != NULL) {
		int v = atoi(p + 5);
		if (v >= 0 && v <= (int)FL_CFG_OUT_ALL) {
			out->out_enable_mask = (uint8_t)v;
		}
	}
	if ((p = strstr(buf, "rxm=")) != NULL) {
		int v = atoi(p + 4);
		if (v == 0 || v == 1) {
			out->rx_mode = (uint8_t)v;
		}
	}
}

static void ev_write_one_cfg_rec_locked(const struct flash_area *fa, const char *txt)
{
	if (!fa || !txt) {
		return;
	}
	size_t slen = strlen(txt);
	if (slen == 0u || slen > FL_EV_MAX_TEXT) {
		return;
	}
	uint8_t tlen = (uint8_t)slen;
	uint16_t pad = (uint16_t)align4(tlen);
	uint16_t rsz = (uint16_t)(sizeof(struct fl_ev_rec_hdr) + pad);
	if (ev_cur_off + rsz > FL_PAGE_SIZE) {
		return;
	}
	struct fl_ev_rec_hdr rh = {
		.magic = FL_EV_REC_MAGIC,
		.level = FL_EV_INF,
		.text_len = tlen,
		.uptime_ms = k_uptime_get_32(),
		.crc32 = 0u,
	};
	rh.crc32 = calc_ev_rec_crc(&rh, (const uint8_t *)txt);
	uint8_t raw[sizeof(rh) + FL_EV_MAX_TEXT];
	memcpy(raw, &rh, sizeof(rh));
	memcpy(raw + sizeof(rh), txt, tlen);
	for (uint16_t i = tlen; i < pad; i++) {
		raw[sizeof(rh) + i] = 0xFFu;
	}
	off_t dst = (off_t)ev_cur_page * FL_PAGE_SIZE + ev_cur_off;
	if (flash_area_write(fa, dst, raw, rsz) == 0) {
		ev_cur_off += rsz;
	}
}

static void ev_write_cfg_direct_locked(const struct flash_area *fa)
{
	if (g_cfg_replaying) {
		return;
	}
	char txt[FL_EV_MAX_TEXT + 1];
	if (!cfg_numeric_is_default(&g_persisted_cfg)) {
		int n = snprintk(txt, sizeof(txt),
				 "CFG idle=%u dim=%u sync=%u ant=%u mask=%u rxm=%u",
				 g_persisted_cfg.idle_timeout_s,
				 g_persisted_cfg.led_dim,
				 g_persisted_cfg.sync_idle_s,
				 g_persisted_cfg.ant_dev_num,
				 g_persisted_cfg.out_enable_mask,
				 g_persisted_cfg.rx_mode);
		if (n > 0) {
			ev_write_one_cfg_rec_locked(fa, txt);
		}
	}
	if (strcmp(g_persisted_cfg.rx_name, "PF-R550*") != 0) {
		if (snprintk(txt, sizeof(txt), "CFG_RX %s", g_persisted_cfg.rx_name) > 0) {
			ev_write_one_cfg_rec_locked(fa, txt);
		}
	}
	if (strcmp(g_persisted_cfg.pf550_name, CONFIG_PF550_ADV_NAME) != 0) {
		if (snprintk(txt, sizeof(txt), "CFG_PF %s", g_persisted_cfg.pf550_name) > 0) {
			ev_write_one_cfg_rec_locked(fa, txt);
		}
	}
	if (strcmp(g_persisted_cfg.pm5_name, CONFIG_PM5_ADV_NAME) != 0) {
		if (snprintk(txt, sizeof(txt), "CFG_PM5 %s", g_persisted_cfg.pm5_name) > 0) {
			ev_write_one_cfg_rec_locked(fa, txt);
		}
	}
	if (strcmp(g_persisted_cfg.ftms_name, CONFIG_FTMS_ADV_NAME) != 0) {
		if (snprintk(txt, sizeof(txt), "CFG_FTMS %s", g_persisted_cfg.ftms_name) > 0) {
			ev_write_one_cfg_rec_locked(fa, txt);
		}
	}
}

/* ---------- Low-Level A-Zone (Event Journal) Flash Operations ---------- */
static int ev_open_page_locked(const struct flash_area *fa, uint8_t page_idx, uint32_t page_seq)
{
	off_t off = (off_t)page_idx * FL_PAGE_SIZE;
	int err = flash_area_erase(fa, off, FL_PAGE_SIZE);
	if (err) {
		LOG_ERR("A-zone erase page %u err=%d", page_idx, err);
		return err;
	}
	struct fl_ev_page_hdr hdr = {
		.magic = FL_EV_PAGE_MAGIC,
		.page_seq = page_seq,
		.boot_seq = cur_boot_seq,
		.reserved = 0xFFFFFFFFu,
	};
	err = flash_area_write(fa, off, &hdr, sizeof(hdr));
	if (err) {
		LOG_ERR("A-zone write hdr page %u err=%d", page_idx, err);
		return err;
	}
	ev_cur_page = page_idx;
	ev_cur_off = sizeof(hdr);
	ev_cur_seq = page_seq;
	/* Auto-preserve non-default runtime CFG across A-zone page wrap */
	ev_write_cfg_direct_locked(fa);
	return 0;
}

static uint32_t parse_boot_num_from_text(const char *txt, uint8_t len)
{
	/* Match "BOOT #<N> ..." written at every boot so boot_seq increments even within one 4 KB page */
	if (!txt || len < 7u || memcmp(txt, "BOOT #", 6u) != 0) {
		return 0u;
	}
	uint32_t v = 0u;
	uint8_t i = 6u;
	while (i < len && txt[i] >= '0' && txt[i] <= '9') {
		v = v * 10u + (uint32_t)(txt[i] - '0');
		++i;
	}
	return v;
}

static void ev_scan_locked(void)
{
	const struct flash_area *fa = NULL;
	if (flash_area_open(FIXED_PARTITION_ID(storage_partition), &fa) != 0) {
		LOG_ERR("Failed to open A-zone storage_partition");
		return;
	}

	struct {
		uint8_t  page;
		uint32_t seq;
		uint32_t boot;
	} pages[FL_EV_PAGES];
	size_t n_pages = 0u;
	uint32_t max_boot = 0u;
	uint32_t boot_recs = 0u;

	for (uint8_t p = 0; p < FL_EV_PAGES; p++) {
		struct fl_ev_page_hdr hdr;
		if (flash_area_read(fa, (off_t)p * FL_PAGE_SIZE, &hdr, sizeof(hdr)) == 0 &&
		    hdr.magic == FL_EV_PAGE_MAGIC && hdr.page_seq != 0xFFFFFFFFu) {
			if (hdr.boot_seq != 0xFFFFFFFFu && hdr.boot_seq > max_boot) {
				max_boot = hdr.boot_seq;
			}
			pages[n_pages].page = p;
			pages[n_pages].seq = hdr.page_seq;
			pages[n_pages].boot = hdr.boot_seq;
			++n_pages;
		}
	}
	/* Sort ascending by page_seq so the newest CFG record wins cleanly */
	for (size_t i = 0; i < n_pages; i++) {
		for (size_t j = i + 1; j < n_pages; j++) {
			if (pages[j].seq < pages[i].seq) {
				__typeof__(pages[0]) tmp = pages[i];
				pages[i] = pages[j];
				pages[j] = tmp;
			}
		}
	}

	for (size_t idx = 0; idx < n_pages; idx++) {
		off_t pbase = (off_t)pages[idx].page * FL_PAGE_SIZE;
		uint32_t poff = sizeof(struct fl_ev_page_hdr);
		while (poff + sizeof(struct fl_ev_rec_hdr) <= FL_PAGE_SIZE) {
			struct fl_ev_rec_hdr rh;
			if (flash_area_read(fa, pbase + poff, &rh, sizeof(rh)) != 0 ||
			    rh.magic != FL_EV_REC_MAGIC || rh.text_len == 0u ||
			    rh.text_len > FL_EV_MAX_TEXT) {
				break;
			}
			uint32_t rsz = sizeof(rh) + align4(rh.text_len);
			if (poff + rsz > FL_PAGE_SIZE) {
				break;
			}
			char txt[FL_EV_MAX_TEXT + 1];
			if (flash_area_read(fa, pbase + poff + sizeof(rh), txt, rh.text_len) == 0) {
				txt[rh.text_len] = '\0';
				if (calc_ev_rec_crc(&rh, (const uint8_t *)txt) == rh.crc32) {
					uint32_t b = parse_boot_num_from_text(txt, rh.text_len);
					if (b > 0u) {
						++boot_recs;
						if (b > max_boot) {
							max_boot = b;
						}
					} else if (is_cfg_record_text(txt, rh.text_len)) {
						parse_cfg_from_text(txt, rh.text_len, &g_persisted_cfg);
					}
				}
			}
			poff += rsz;
		}
	}

	if (boot_recs > max_boot) {
		max_boot = boot_recs;
	}
	cur_boot_seq = max_boot + 1u;

	if (n_pages == 0u) {
		(void)ev_open_page_locked(fa, 0u, 1u);
		flash_area_close(fa);
		return;
	}

	uint8_t best_page = pages[n_pages - 1u].page;
	uint32_t best_seq = pages[n_pages - 1u].seq;
	ev_cur_page = best_page;
	ev_cur_seq = best_seq;
	ev_cur_off = sizeof(struct fl_ev_page_hdr);

	/* Walk existing valid records to find next erased offset */
	off_t base = (off_t)best_page * FL_PAGE_SIZE;
	while (ev_cur_off + sizeof(struct fl_ev_rec_hdr) <= FL_PAGE_SIZE) {
		struct fl_ev_rec_hdr rh;
		if (flash_area_read(fa, base + ev_cur_off, &rh, sizeof(rh)) != 0) {
			break;
		}
		if (rh.magic == 0xFFFFu) {
			break; /* Free erased space */
		}
		if (rh.magic != FL_EV_REC_MAGIC || rh.text_len == 0u || rh.text_len > FL_EV_MAX_TEXT) {
			/* Corrupted tail -> advance to fresh page */
			uint8_t np = (uint8_t)((best_page + 1u) % FL_EV_PAGES);
			(void)ev_open_page_locked(fa, np, best_seq + 1u);
			break;
		}
		uint32_t rec_sz = sizeof(rh) + align4(rh.text_len);
		if (ev_cur_off + rec_sz > FL_PAGE_SIZE) {
			uint8_t np = (uint8_t)((best_page + 1u) % FL_EV_PAGES);
			(void)ev_open_page_locked(fa, np, best_seq + 1u);
			break;
		}
		ev_cur_off += (uint16_t)rec_sz;
	}

	flash_area_close(fa);
}

static void ev_flush_stage_locked(void)
{
	const struct flash_area *fa = NULL;
	bool opened = false;

	while (1) {
		uint16_t chunk = 0;
		k_spinlock_key_t key = k_spin_lock(&ram_lock);
		if (ev_stage_len > 0u) {
			/* Copy whole records fitting in ev_flush_buf */
			uint16_t pos = 0;
			while (pos + sizeof(struct fl_ev_rec_hdr) <= ev_stage_len) {
				struct fl_ev_rec_hdr rh;
				memcpy(&rh, ev_stage_buf + pos, sizeof(rh));
				uint16_t rsz = (uint16_t)(sizeof(rh) + align4(rh.text_len));
				if (pos + rsz > ev_stage_len || pos + rsz > sizeof(ev_flush_buf)) {
					break;
				}
				pos += rsz;
			}
			if (pos > 0u) {
				memcpy(ev_flush_buf, ev_stage_buf, pos);
				uint16_t rem = ev_stage_len - pos;
				if (rem > 0u) {
					memmove(ev_stage_buf, ev_stage_buf + pos, rem);
				}
				ev_stage_len = rem;
				chunk = pos;
			} else {
				/* Should never happen; clear corrupt staging */
				ev_stage_len = 0u;
			}
		}
		k_spin_unlock(&ram_lock, key);

		if (chunk == 0u) {
			break;
		}

		if (!opened) {
			if (flash_area_open(FIXED_PARTITION_ID(storage_partition), &fa) != 0) {
				return;
			}
			opened = true;
		}

		uint16_t off = 0;
		while (off + sizeof(struct fl_ev_rec_hdr) <= chunk) {
			struct fl_ev_rec_hdr rh;
			memcpy(&rh, ev_flush_buf + off, sizeof(rh));
			uint16_t rsz = (uint16_t)(sizeof(rh) + align4(rh.text_len));
			if (off + rsz > chunk) {
				break;
			}
			if (ev_cur_off + rsz > FL_PAGE_SIZE) {
				uint8_t np = (uint8_t)((ev_cur_page + 1u) % FL_EV_PAGES);
				if (ev_open_page_locked(fa, np, ev_cur_seq + 1u) != 0) {
					break;
				}
			}
			off_t dst = (off_t)ev_cur_page * FL_PAGE_SIZE + ev_cur_off;
			if (flash_area_write(fa, dst, ev_flush_buf + off, rsz) == 0) {
				ev_cur_off += rsz;
			}
			off += rsz;
		}
	}

	if (opened && fa) {
		flash_area_close(fa);
	}
}

/* ---------- Low-Level B-Zone Circular Session Ring Operations ---------- */
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)

struct coach_fa {
	const struct flash_area *b1;
	const struct flash_area *b2;
};

static int coach_fa_open(struct coach_fa *cf)
{
	cf->b1 = NULL;
	cf->b2 = NULL;
	int err = flash_area_open(FIXED_PARTITION_ID(flight_norm_partition), &cf->b1);
	if (err) {
		return err;
	}
	err = flash_area_open(FIXED_PARTITION_ID(flight_fault_partition), &cf->b2);
	if (err) {
		flash_area_close(cf->b1);
		cf->b1 = NULL;
		return err;
	}
	return 0;
}

static void coach_fa_close(struct coach_fa *cf)
{
	if (cf->b1) {
		flash_area_close(cf->b1);
		cf->b1 = NULL;
	}
	if (cf->b2) {
		flash_area_close(cf->b2);
		cf->b2 = NULL;
	}
}

static inline const struct flash_area *coach_fa_route(const struct coach_fa *cf,
						      uint8_t pg, uint32_t off, off_t *out_off)
{
	if (pg < FL_B1_PAGES) {
		*out_off = (off_t)pg * FL_PAGE_SIZE + off;
		return cf->b1;
	}
	*out_off = (off_t)(pg - FL_B1_PAGES) * FL_PAGE_SIZE + off;
	return cf->b2;
}

static int coach_fa_read(const struct coach_fa *cf, uint8_t pg, uint32_t off, void *dst, size_t len)
{
	off_t fo;
	const struct flash_area *fa = coach_fa_route(cf, pg, off, &fo);
	return flash_area_read(fa, fo, dst, len);
}

static int coach_fa_write(const struct coach_fa *cf, uint8_t pg, uint32_t off, const void *src, size_t len)
{
	off_t fo;
	const struct flash_area *fa = coach_fa_route(cf, pg, off, &fo);
	return flash_area_write(fa, fo, src, len);
}

static int coach_fa_erase(const struct coach_fa *cf, uint8_t pg)
{
	off_t fo;
	const struct flash_area *fa = coach_fa_route(cf, pg, 0u, &fo);
	return flash_area_erase(fa, fo, FL_PAGE_SIZE);
}

static uint8_t coach_pages_needed(uint16_t stroke_count)
{
	uint32_t bytes = sizeof(struct fl_sess_hdr) + (uint32_t)stroke_count * sizeof(struct fl_coach_stroke);
	uint8_t pages = (uint8_t)((bytes + FL_PAGE_SIZE - 1u) / FL_PAGE_SIZE);
	if (pages == 0u) {
		pages = 1u;
	}
	if (pages > FL_COACH_MAX_SESS_PGS) {
		pages = FL_COACH_MAX_SESS_PGS;
	}
	return pages;
}

static bool coach_verify_session(const struct coach_fa *cf, uint8_t start_page,
				 struct fl_sess_hdr *out_hdr)
{
	struct fl_sess_hdr h;
	if (coach_fa_read(cf, start_page, 0u, &h, sizeof(h)) != 0) {
		return false;
	}
	if (h.magic != FL_COACH_MAGIC ||
	    h.version != FL_COACH_VERSION ||
	    h.sample_count > FL_COACH_MAX_STROKES) {
		return false;
	}
	if (calc_sess_hdr_crc(&h) != h.hdr_crc32) {
		return false;
	}

	uint32_t remaining = (uint32_t)h.sample_count * sizeof(struct fl_coach_stroke);
	uint32_t crc = 0u;
	uint8_t page = start_page;
	uint32_t p_off = sizeof(struct fl_sess_hdr);

	while (remaining > 0u) {
		uint32_t avail = FL_PAGE_SIZE - p_off;
		uint32_t take = remaining < avail ? remaining : avail;
		if (take > sizeof(flash_io_buf)) {
			take = sizeof(flash_io_buf);
		}
		if (coach_fa_read(cf, page, p_off, flash_io_buf, take) != 0) {
			return false;
		}
		crc = crc32_ieee_update(crc, flash_io_buf, take);
		remaining -= take;
		p_off += take;
		if (p_off >= FL_PAGE_SIZE) {
			p_off = 0u;
			page = (uint8_t)((page + 1u) % FL_COACH_PAGES);
		}
	}

	if (crc != h.data_crc32) {
		return false;
	}
	if (out_hdr) {
		*out_hdr = h;
	}
	return true;
}

static void coach_ring_scan_locked(void)
{
	struct coach_fa cf;
	if (coach_fa_open(&cf) != 0) {
		LOG_ERR("Failed to open COACH-128K partitions");
		return;
	}
	uint32_t best_id = 0u;
	uint8_t best_next_page = 0u;

	for (uint8_t p = 0; p < FL_COACH_PAGES; p++) {
		struct fl_sess_hdr h;
		if (coach_verify_session(&cf, p, &h)) {
			if (h.start_time >= FL_EPOCH_MIN &&
			    h.tz_qhr != FL_TZ_UNCHECKED && h.tz_qhr != FL_TZ_UNKNOWN &&
			    h.tz_qhr != FL_TZ_ROWER) {
				uint32_t end_ep = h.start_time + (uint32_t)h.duration_s;
				if (end_ep > g_max_known_epoch_s) {
					g_max_known_epoch_s = end_ep;
				}
			}
			if (h.session_id >= best_id) {
				best_id = h.session_id;
				uint8_t np = coach_pages_needed(h.sample_count);
				best_next_page = (uint8_t)((p + np) % FL_COACH_PAGES);
			}
		}
	}

	coach_ring.last_sess_id = best_id;
	coach_ring.next_page = best_next_page;
	if (best_id >= next_session_id) {
		next_session_id = best_id + 1u;
	}
	coach_fa_close(&cf);
}

static int coach_ring_write_locked(const struct fl_sess_hdr *hdr,
				   uint16_t start_idx, uint16_t count)
{
	struct coach_fa cf;
	int err = coach_fa_open(&cf);
	if (err) {
		LOG_ERR("COACH-128K open err=%d", err);
		return err;
	}

	uint8_t n_pages = coach_pages_needed(count);
	uint8_t start_page = coach_ring.next_page;

	for (uint8_t k = 0; k < n_pages; k++) {
		uint8_t pg = (uint8_t)((start_page + k) % FL_COACH_PAGES);
		err = coach_fa_erase(&cf, pg);
		if (err) {
			LOG_ERR("COACH-128K erase pg=%u err=%d", pg, err);
			coach_fa_close(&cf);
			return err;
		}
	}

	err = coach_fa_write(&cf, start_page, 0u, hdr, sizeof(*hdr));
	if (err) {
		LOG_ERR("COACH-128K write hdr err=%d", err);
		coach_fa_close(&cf);
		return err;
	}

	uint8_t cur_pg = start_page;
	uint32_t pg_off = sizeof(*hdr);
	uint16_t written = 0u;

	while (written < count) {
		uint32_t room_bytes = FL_PAGE_SIZE - pg_off;
		uint16_t batch_cap = (uint16_t)(sizeof(flash_io_buf) / sizeof(struct fl_coach_stroke));
		uint16_t room_recs = (uint16_t)(room_bytes / sizeof(struct fl_coach_stroke));
		uint16_t n = count - written;
		if (n > batch_cap) {
			n = batch_cap;
		}
		if (n > room_recs) {
			n = room_recs;
		}

		struct fl_coach_stroke *dst = (struct fl_coach_stroke *)flash_io_buf;
		for (uint16_t i = 0; i < n; i++) {
			uint16_t idx = (uint16_t)((start_idx + written + i) % FL_COACH_MAX_STROKES);
			dst[i] = ram_strokes[idx];
		}

		uint32_t bytes = (uint32_t)n * sizeof(struct fl_coach_stroke);
		err = coach_fa_write(&cf, cur_pg, pg_off, flash_io_buf, bytes);
		if (err) {
			LOG_ERR("COACH-128K write strokes err=%d", err);
			coach_fa_close(&cf);
			return err;
		}

		written += n;
		pg_off += bytes;
		if (pg_off >= FL_PAGE_SIZE) {
			pg_off = 0u;
			cur_pg = (uint8_t)((cur_pg + 1u) % FL_COACH_PAGES);
		}
	}

	coach_ring.last_sess_id = hdr->session_id;
	coach_ring.next_page = (uint8_t)((start_page + n_pages) % FL_COACH_PAGES);
	coach_fa_close(&cf);
	return 0;
}

static void coach_reset_curve_locked(void)
{
	memset(fl_c_buf, 0xFF, sizeof(fl_c_buf));
	fl_c_in_progress = false;
	fl_c_bytes = 0u;
	fl_c_next_off = 0u;
	fl_c_gap_cnt = 0u;
	fl_c_start_ms = 0u;
	fl_c_last_ms = 0u;
	fl_c_max_pos = 0u;
}

static void coach_finalize_curve_locked(uint32_t now_ms)
{
	uint8_t raw_cnt = (uint8_t)(fl_c_bytes / 2u);
	if (raw_cnt > FL_CURVE_MAX_PTS) {
		raw_cnt = FL_CURVE_MAX_PTS;
	}

	/* Trim trailing zeros and unreceived missing-fragment sentinels */
	while (raw_cnt > 0u &&
	       (fl_c_buf[raw_cnt - 1u] == 0u || fl_c_buf[raw_cnt - 1u] == FL_CURVE_MISSING_VAL)) {
		--raw_cnt;
	}

	/* Trim leading missing sentinels if initial off==0 fragment was dropped */
	uint8_t lead = 0u;
	while (lead < raw_cnt && fl_c_buf[lead] == FL_CURVE_MISSING_VAL) {
		++lead;
	}
	if (lead > 0u) {
		raw_cnt = (uint8_t)(raw_cnt - lead);
		memmove(fl_c_buf, fl_c_buf + lead, raw_cnt * sizeof(uint16_t));
	}

	if (raw_cnt < 2u || !live.active || atomic_get(&flush_in_progress)) {
		coach_reset_curve_locked();
		return;
	}

	/* Linearly interpolate interior 0xFFFF missing-fragment runs */
	uint8_t interp_cnt = 0u;
	for (uint8_t i = 0u; i < raw_cnt; ) {
		if (fl_c_buf[i] != FL_CURVE_MISSING_VAL) {
			++i;
			continue;
		}
		uint8_t run_start = i;
		while (i < raw_cnt && fl_c_buf[i] == FL_CURVE_MISSING_VAL) {
			++i;
		}
		uint8_t left = (uint8_t)(run_start - 1u);
		uint8_t right = i;
		uint32_t vL = fl_c_buf[left];
		uint32_t vR = fl_c_buf[right];
		uint32_t span = (uint32_t)(right - left);
		for (uint8_t k = run_start; k < right; k++) {
			uint32_t dL = (uint32_t)(k - left);
			uint32_t dR = (uint32_t)(right - k);
			fl_c_buf[k] = (uint16_t)((vL * dR + vR * dL + span / 2u) / span);
			++interp_cnt;
		}
	}

	uint16_t peak_raw = 0u;
	uint32_t sum_raw = 0u;
	for (uint8_t i = 0u; i < raw_cnt; i++) {
		if (fl_c_buf[i] > peak_raw) {
			peak_raw = fl_c_buf[i];
		}
		sum_raw += fl_c_buf[i];
	}
	if (peak_raw == 0u) {
		coach_reset_curve_locked();
		return;
	}

	uint32_t rel_s = live.start_ms ? ((now_ms - live.start_ms) / 1000u) : 0u;
	uint32_t drv_ms = (fl_c_start_ms && now_ms >= fl_c_start_ms) ? (now_ms - fl_c_start_ms) : 0u;
	uint16_t sflags = fl_live_conn_flags | FL_SFLAG_ACTIVE;
	if (interp_cnt > 0u) {
		sflags |= FL_SFLAG_CURVE_INTERP;
	}

	struct fl_coach_stroke rec;
	memset(&rec, 0, sizeof(rec));
	rec.rel_sec = (uint16_t)(rel_s > 65535u ? 65535u : rel_s);
	rec.meters = (uint16_t)(live.cur_meters > 65535u ? 65535u : live.cur_meters);
	rec.watts = live.cur_watts;
	rec.pace_s = live.cur_pace_s;
	rec.peak_raw = peak_raw;
	rec.avg_raw = (uint16_t)(sum_raw / raw_cnt);
	rec.drive_ms = (uint16_t)(drv_ms > 65535u ? 65535u : drv_ms);
	rec.max_pos = fl_c_max_pos;
	rec.spm = live.cur_spm;
	rec.hr = fl_live_hr;
	rec.drag = fl_live_drag;
	rec.raw_pts_cnt = raw_cnt;
	rec.gap_cnt = fl_c_gap_cnt;
	rec.interp_cnt = interp_cnt;
	rec.flags = sflags;

	/* Non-uniform 16-level 2nd-order DPCM residual table on normalized 0..255 scale:
	 * exact 1:1 coverage for |d2| <= 5 (~99% of real rowing samples) + steep catch leaps. */
	static const int8_t dpcm2_lut[16] = {
		-18, -9, -6, -5, -4, -3, -2, -1, 0, 1, 2, 3, 4, 5, 9, 18
	};

	/* Encode up to 78 points into 40B via closed-loop 2nd-order 4-bit DPCM2:
	 * curve[0]=q[0], curve[1]=q[1], curve[2..39]=76 packed 4-bit residuals (low nibble first).
	 * Preserves 1:1 native sampling for <=78 pts; linearly caps >78 pts to 78 pts. */
	uint8_t n_pts = raw_cnt <= FL_COACH_DPCM2_MAX_PTS ? raw_cnt : FL_COACH_DPCM2_MAX_PTS;
	uint8_t q_buf[FL_COACH_DPCM2_MAX_PTS];
	if (raw_cnt <= FL_COACH_DPCM2_MAX_PTS) {
		for (uint8_t i = 0u; i < n_pts; i++) {
			uint32_t q = ((uint32_t)fl_c_buf[i] * 255u + (uint32_t)peak_raw / 2u) / (uint32_t)peak_raw;
			q_buf[i] = (uint8_t)(q > 255u ? 255u : q);
		}
	} else {
		const uint32_t denom = (uint32_t)(n_pts - 1u);
		for (uint8_t i = 0u; i < n_pts; i++) {
			uint32_t num = (uint32_t)i * (uint32_t)(raw_cnt - 1u);
			uint8_t i0 = (uint8_t)(num / denom);
			uint32_t rem = num % denom;
			uint8_t i1 = (i0 + 1u < raw_cnt) ? (uint8_t)(i0 + 1u) : i0;
			uint32_t v = ((uint32_t)fl_c_buf[i0] * (denom - rem) +
				      (uint32_t)fl_c_buf[i1] * rem + denom / 2u) / denom;
			uint32_t q = (v * 255u + (uint32_t)peak_raw / 2u) / (uint32_t)peak_raw;
			q_buf[i] = (uint8_t)(q > 255u ? 255u : q);
		}
	}

	rec.curve[0] = q_buf[0];
	rec.curve[1] = q_buf[1];
	int32_t p2 = (int32_t)q_buf[0];
	int32_t p1 = (int32_t)q_buf[1];
	for (uint8_t i = 2u; i < n_pts; i++) {
		int32_t pred = 2 * p1 - p2;
		if (pred < 0) {
			pred = 0;
		} else if (pred > 255) {
			pred = 255;
		}
		int32_t target = (int32_t)q_buf[i];
		uint8_t best_nib = 8u; /* dpcm2_lut[8] == 0 */
		int32_t best_err = 1000;
		int32_t best_val = pred;
		for (uint8_t nib = 0u; nib < 16u; nib++) {
			int32_t cand = pred + (int32_t)dpcm2_lut[nib];
			if (cand < 0) {
				cand = 0;
			} else if (cand > 255) {
				cand = 255;
			}
			int32_t err = cand - target;
			if (err < 0) {
				err = -err;
			}
			if (err < best_err) {
				best_err = err;
				best_nib = nib;
				best_val = cand;
				if (err == 0) {
					break;
				}
			}
		}
		uint8_t k = (uint8_t)(i - 2u);
		uint8_t byte_idx = (uint8_t)(2u + (k >> 1));
		if ((k & 1u) == 0u) {
			rec.curve[byte_idx] = best_nib;
		} else {
			rec.curve[byte_idx] |= (uint8_t)(best_nib << 4);
		}
		p2 = p1;
		p1 = best_val;
	}

	ram_strokes[live.head] = rec;
	live.head = (uint16_t)((live.head + 1u) % FL_COACH_MAX_STROKES);
	if (live.count < FL_COACH_MAX_STROKES) {
		++live.count;
	} else {
		live.wrapped = true;
	}
	if (fl_c_gap_cnt > 0u) {
		++live.gap_strokes;
	}
	live.interp_points += interp_cnt;
	if (fl_live_drag > 0u) {
		live.drag_sum += fl_live_drag;
		++live.drag_cnt;
	}
	coach_reset_curve_locked();
}

#else /* CONFIG_PF550_LOG_PROFILE_DEBUG */

static uint8_t sess_pages_needed(uint16_t sample_count)
{
	uint32_t bytes = sizeof(struct fl_sess_hdr) + (uint32_t)sample_count * sizeof(struct fl_sample);
	uint8_t pages = (uint8_t)((bytes + FL_PAGE_SIZE - 1u) / FL_PAGE_SIZE);
	if (pages == 0u) {
		pages = 1u;
	}
	if (pages > FL_MAX_SESS_PAGES) {
		pages = FL_MAX_SESS_PAGES;
	}
	return pages;
}

static bool ring_verify_session(const struct flash_area *fa, uint8_t num_pages,
				uint8_t start_page, struct fl_sess_hdr *out_hdr)
{
	struct fl_sess_hdr h;
	if (flash_area_read(fa, (off_t)start_page * FL_PAGE_SIZE, &h, sizeof(h)) != 0) {
		return false;
	}
	if (h.magic != FL_SESS_MAGIC || h.version != FL_SESS_VERSION ||
	    h.sample_count > FL_MAX_RAM_SAMPLES) {
		return false;
	}
	if (calc_sess_hdr_crc(&h) != h.hdr_crc32) {
		return false;
	}

	/* Verify payload CRC32 across wrapped pages */
	uint32_t remaining = (uint32_t)h.sample_count * sizeof(struct fl_sample);
	uint32_t crc = 0u;
	uint8_t page = start_page;
	uint32_t p_off = sizeof(struct fl_sess_hdr);

	while (remaining > 0u) {
		uint32_t avail = FL_PAGE_SIZE - p_off;
		uint32_t take = remaining < avail ? remaining : avail;
		if (take > sizeof(flash_io_buf)) {
			take = sizeof(flash_io_buf);
		}
		if (flash_area_read(fa, (off_t)page * FL_PAGE_SIZE + p_off, flash_io_buf, take) != 0) {
			return false;
		}
		crc = crc32_ieee_update(crc, flash_io_buf, take);
		remaining -= take;
		p_off += take;
		if (p_off >= FL_PAGE_SIZE) {
			p_off = 0u;
			page = (uint8_t)((page + 1u) % num_pages);
		}
	}

	if (crc != h.data_crc32) {
		return false;
	}
	if (out_hdr) {
		*out_hdr = h;
	}
	return true;
}

static void ring_scan_locked(struct fl_ring_state *r)
{
	const struct flash_area *fa = NULL;
	if (flash_area_open(r->part_id, &fa) != 0) {
		LOG_ERR("Failed to open %s partition", r->label);
		return;
	}

	uint32_t best_id = 0u;
	uint8_t  best_next_page = 0u;

	for (uint8_t p = 0; p < r->num_pages; p++) {
		struct fl_sess_hdr h;
		if (ring_verify_session(fa, r->num_pages, p, &h)) {
			if (h.start_time >= FL_EPOCH_MIN &&
			    h.tz_qhr != FL_TZ_UNCHECKED && h.tz_qhr != FL_TZ_UNKNOWN &&
			    h.tz_qhr != FL_TZ_ROWER) {
				uint32_t end_ep = h.start_time + (uint32_t)h.duration_s;
				if (end_ep > g_max_known_epoch_s) {
					g_max_known_epoch_s = end_ep;
				}
			}
			if (h.session_id >= best_id) {
				best_id = h.session_id;
				uint8_t np = sess_pages_needed(h.sample_count);
				best_next_page = (uint8_t)((p + np) % r->num_pages);
			}
		}
	}

	r->last_sess_id = best_id;
	r->next_page = best_next_page;
	if (best_id >= next_session_id) {
		next_session_id = best_id + 1u;
	}

	flash_area_close(fa);
}

static int ring_write_session_locked(struct fl_ring_state *r,
				     const struct fl_sess_hdr *hdr,
				     uint16_t start_idx, uint16_t count)
{
	const struct flash_area *fa = NULL;
	int err = flash_area_open(r->part_id, &fa);
	if (err) {
		LOG_ERR("%s open err=%d", r->label, err);
		return err;
	}

	uint8_t n_pages = sess_pages_needed(count);
	uint8_t start_page = r->next_page;

	/* Erase required pages first (modulo ring size, auto-reclaiming oldest sessions) */
	for (uint8_t k = 0; k < n_pages; k++) {
		uint8_t pg = (uint8_t)((start_page + k) % r->num_pages);
		err = flash_area_erase(fa, (off_t)pg * FL_PAGE_SIZE, FL_PAGE_SIZE);
		if (err) {
			LOG_ERR("%s erase pg=%u err=%d", r->label, pg, err);
			flash_area_close(fa);
			return err;
		}
	}

	/* Write header at page 0 offset 0 */
	err = flash_area_write(fa, (off_t)start_page * FL_PAGE_SIZE, hdr, sizeof(*hdr));
	if (err) {
		LOG_ERR("%s write hdr err=%d", r->label, err);
		flash_area_close(fa);
		return err;
	}

	/* Stream samples in chronological order across pages */
	uint8_t  cur_pg = start_page;
	uint32_t pg_off = sizeof(*hdr);
	uint16_t written = 0u;

	while (written < count) {
		uint32_t room_bytes = FL_PAGE_SIZE - pg_off;
		uint16_t batch_cap = (uint16_t)(sizeof(flash_io_buf) / sizeof(struct fl_sample));
		uint16_t room_samps = (uint16_t)(room_bytes / sizeof(struct fl_sample));
		uint16_t n = count - written;
		if (n > batch_cap) {
			n = batch_cap;
		}
		if (n > room_samps) {
			n = room_samps;
		}

		struct fl_sample *dst = (struct fl_sample *)flash_io_buf;
		for (uint16_t i = 0; i < n; i++) {
			uint16_t idx = (uint16_t)((start_idx + written + i) % FL_MAX_RAM_SAMPLES);
			dst[i] = ram_samples[idx];
		}

		uint32_t bytes = (uint32_t)n * sizeof(struct fl_sample);
		err = flash_area_write(fa, (off_t)cur_pg * FL_PAGE_SIZE + pg_off, flash_io_buf, bytes);
		if (err) {
			LOG_ERR("%s write samples err=%d", r->label, err);
			flash_area_close(fa);
			return err;
		}

		written += n;
		pg_off += bytes;
		if (pg_off >= FL_PAGE_SIZE) {
			pg_off = 0u;
			cur_pg = (uint8_t)((cur_pg + 1u) % r->num_pages);
		}
	}

	r->last_sess_id = hdr->session_id;
	r->next_page = (uint8_t)((start_page + n_pages) % r->num_pages);
	flash_area_close(fa);
	return 0;
}

#endif /* CONFIG_PF550_LOG_PROFILE_COACH */

/* ---------- Async Low-Priority Flush Worker ---------- */
static void fl_flush_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	if (!fl_ready) {
		return;
	}

	k_mutex_lock(&flash_mutex, K_FOREVER);

	/* 1. Flush pending B-zone workout session (if any) */
	if (atomic_cas(&pending_flush_session, 1, 0) && flush_has_session) {
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
		uint32_t dcrc = 0u;
		for (uint16_t i = 0; i < flush_sample_cnt; i++) {
			uint16_t idx = (uint16_t)((flush_start_idx + i) % FL_COACH_MAX_STROKES);
			dcrc = crc32_ieee_update(dcrc, (const uint8_t *)&ram_strokes[idx],
						 sizeof(struct fl_coach_stroke));
		}
		flush_hdr.data_crc32 = dcrc;
		flush_hdr.hdr_crc32 = calc_sess_hdr_crc(&flush_hdr);

		int e1 = coach_ring_write_locked(&flush_hdr, flush_start_idx, flush_sample_cnt);
		char fstr[96];
		format_fault_mask(flush_hdr.fault_mask, fstr, sizeof(fstr));
		LOG_WRN("CoachLog saved #%u (%um %us %uW %u strokes, %u pgs) -> %s [%s]",
			flush_hdr.session_id, flush_hdr.meters, flush_hdr.duration_s,
			flush_hdr.avg_watts, flush_sample_cnt,
			coach_pages_needed(flush_sample_cnt),
			(e1 == 0) ? "OK" : "ERR", fstr);
#else
		/* Compute data CRC32 + header CRC32 */
		uint32_t dcrc = 0u;
		for (uint16_t i = 0; i < flush_sample_cnt; i++) {
			uint16_t idx = (uint16_t)((flush_start_idx + i) % FL_MAX_RAM_SAMPLES);
			dcrc = crc32_ieee_update(dcrc, (const uint8_t *)&ram_samples[idx],
						 sizeof(struct fl_sample));
		}
		flush_hdr.data_crc32 = dcrc;
		flush_hdr.hdr_crc32 = calc_sess_hdr_crc(&flush_hdr);

		int e1 = ring_write_session_locked(&b1_ring, &flush_hdr,
						   flush_start_idx, flush_sample_cnt);
		int e2 = 0;
		if (flush_hdr.fault_mask != 0u) {
			e2 = ring_write_session_locked(&b2_ring, &flush_hdr,
						       flush_start_idx, flush_sample_cnt);
		}

		char fstr[96];
		format_fault_mask(flush_hdr.fault_mask, fstr, sizeof(fstr));
		LOG_INF("FlightLog saved #%u (%um %us %uW %u ticks) -> B1=%s%s [%s]",
			flush_hdr.session_id, flush_hdr.meters, flush_hdr.duration_s,
			flush_hdr.avg_watts, flush_sample_cnt,
			(e1 == 0) ? "OK" : "ERR",
			(flush_hdr.fault_mask != 0u) ? ((e2 == 0) ? " + B2=LOCKED" : " + B2=ERR") : "",
			fstr);
#endif
		flush_has_session = false;
		atomic_clear(&flush_in_progress);
	}

	/* 2. Flush pending A-zone lifecycle events */
	ev_flush_stage_locked();

	k_mutex_unlock(&flash_mutex);
}

static void capture_live_start_clock_locked(void)
{
	int64_t up_s = k_uptime_get() / 1000;
	live.start_uptime_s = (up_s < (int64_t)FL_EPOCH_MIN) ? (uint32_t)up_s : 0u;
	if (g_boot_epoch_s > 0) {
		live.start_time = (uint32_t)(g_boot_epoch_s + up_s);
		live.tz_qhr = g_tz_qhr;
	} else {
		live.start_time = live.start_uptime_s;
		live.tz_qhr = FL_TZ_UNKNOWN;
	}
}

static uint32_t resolve_hdr_epoch(const struct fl_sess_hdr *h, int8_t *tz_out)
{
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	int64_t be = g_boot_epoch_s;
	int64_t rbe = g_rower_boot_epoch_s;
	int8_t  tz = g_tz_qhr;
	bool    trusted = g_clock_trusted;
	k_spin_unlock(&ram_lock, key);

	if (h->start_time >= FL_EPOCH_MIN) {
		if ((h->tz_qhr == FL_TZ_ROWER || h->tz_qhr == FL_TZ_UNCHECKED) &&
		    h->boot_seq == (uint16_t)cur_boot_seq &&
		    trusted && rbe > 0 && be > 0) {
			int64_t fixed = (int64_t)h->start_time + (be - rbe);
			if (fixed >= (int64_t)FL_EPOCH_MIN) {
				if (tz_out) {
					*tz_out = tz;
				}
				return (uint32_t)fixed;
			}
		}
		if (tz_out) {
			*tz_out = (h->tz_qhr == FL_TZ_ROWER) ? 32 : h->tz_qhr;
		}
		return h->start_time;
	}
	if (h->boot_seq == (uint16_t)cur_boot_seq && be > 0 && h->start_time > 0u) {
		if (tz_out) {
			*tz_out = (tz == FL_TZ_ROWER) ? 32 : tz;
		}
		return (uint32_t)(be + (int64_t)h->start_time);
	}
	if (tz_out) {
		*tz_out = -128;
	}
	return 0u;
}

/* ---------- Live Session Helper (RAM only, spinlock-safe) ---------- */
static void reset_live_session_locked(uint32_t now_ms)
{
	memset(&live, 0, sizeof(live));
	live.min_active_drx = 255u;
	live.last_tick_ms = now_ms;
	live.tz_qhr = -128;
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	coach_reset_curve_locked();
#endif
}

static void snapshot_and_queue_session(uint8_t end_reason, uint32_t now_ms, uint32_t delay_ms)
{
	bool do_flush = false;
	uint16_t fmask = 0;
	uint16_t m_snap = 0;
	uint16_t dur_snap = 0;
	uint16_t avgw_snap = 0;
	uint8_t  avghr_snap = 0;
	uint8_t  maxhr_snap = 0;
	uint32_t sid = 0;

	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	if (live.active && !atomic_get(&flush_in_progress)) {
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
		if (fl_c_in_progress) {
			coach_finalize_curve_locked(now_ms);
		}
		bool meaningful = (live.count >= 3u || live.cur_meters >= 10u || live.fault_mask != 0u);
#else
		bool meaningful = (live.cur_meters >= 10u || live.count >= 6u || live.fault_mask != 0u);
#endif
		if (meaningful) {
			uint32_t dur_s = live.start_ms ? ((now_ms - live.start_ms) / 1000u) : 0u;
			if (dur_s > 65535u) {
				dur_s = 65535u;
			}
			uint16_t avg_w = live.watts_cnt ? (uint16_t)(live.watts_sum / live.watts_cnt) : 0u;
			uint8_t  avg_hr = live.hr_cnt ? (uint8_t)(live.hr_sum / live.hr_cnt) : 0u;
			uint16_t cal = (uint16_t)(((uint32_t)avg_w * 4u + 300u) * dur_s / 3600u);

			memset(&flush_hdr, 0, sizeof(flush_hdr));
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
			uint16_t avg_drag = live.drag_cnt ? (uint16_t)(live.drag_sum / live.drag_cnt) : 0u;
			flush_hdr.magic = FL_COACH_MAGIC;
			flush_hdr.version = FL_COACH_VERSION;
			flush_hdr.gap_strokes = live.gap_strokes;
			flush_hdr.interp_points = (uint16_t)(live.interp_points > 65535u ? 65535u : live.interp_points);
			flush_hdr.avg_drag = (uint8_t)(avg_drag > 255u ? 255u : avg_drag);
#else
			flush_hdr.magic = FL_SESS_MAGIC;
			flush_hdr.version = FL_SESS_VERSION;
#endif
			flush_hdr.session_id = (uint16_t)(next_session_id++);
			flush_hdr.boot_seq = (uint16_t)cur_boot_seq;
			flush_hdr.start_time = live.start_time;
			flush_hdr.tz_qhr = live.tz_qhr;
			if (flush_hdr.start_time >= FL_EPOCH_MIN &&
			    flush_hdr.tz_qhr != FL_TZ_UNCHECKED && flush_hdr.tz_qhr != FL_TZ_UNKNOWN &&
			    flush_hdr.tz_qhr != FL_TZ_ROWER) {
				uint32_t end_ep = flush_hdr.start_time + (uint32_t)dur_s;
				if (end_ep > g_max_known_epoch_s) {
					g_max_known_epoch_s = end_ep;
				}
			}
			flush_hdr.fault_mask = live.fault_mask;
			flush_hdr.duration_s = (uint16_t)dur_s;
			flush_hdr.meters = (uint16_t)(live.cur_meters > 65535u ? 65535u : live.cur_meters);
			flush_hdr.strokes = live.cur_strokes ? live.cur_strokes : live.count;
			flush_hdr.avg_watts = avg_w;
			flush_hdr.cal = cal;
			flush_hdr.avg_hr = avg_hr;
			flush_hdr.max_hr = live.hr_max;
			flush_hdr.min_drx = (live.min_active_drx == 255u) ? 0u : live.min_active_drx;
			flush_hdr.max_stroke_dt_ds = live.sess_max_stroke_dt_ds;
			flush_hdr.rower_disc_reason = live.rower_disc_reason;
			flush_hdr.periph_disc_reason = live.periph_disc_reason;
			flush_hdr.rx_total = live.last_rx - live.start_rx;
			flush_hdr.tx_total = live.last_tx - live.start_tx;
			flush_hdr.row_drops = (uint16_t)(live.last_row_drops - live.start_row_drops);
			flush_hdr.aux_drops = (uint16_t)(live.last_aux_drops - live.start_aux_drops);
			flush_hdr.pf550_skips = (uint16_t)(live.last_pf_skips - live.start_pf_skips);
			flush_hdr.sample_count = live.count;
			flush_hdr.samples_wrapped = live.wrapped ? 1u : 0u;
			flush_hdr.end_reason = end_reason;

			flush_sample_cnt = live.count;
			flush_start_idx = live.wrapped ? live.head : 0u;
			flush_has_session = true;
			atomic_set(&flush_in_progress, 1);
			atomic_set(&pending_flush_session, 1);

			sid = flush_hdr.session_id;
			fmask = flush_hdr.fault_mask;
			m_snap = flush_hdr.meters;
			dur_snap = flush_hdr.duration_s;
			avgw_snap = avg_w;
			avghr_snap = avg_hr;
			maxhr_snap = live.hr_max;
			do_flush = true;
		}
		reset_live_session_locked(now_ms);
	}
	k_spin_unlock(&ram_lock, key);

	if (do_flush) {
		char fstr[80];
		format_fault_mask(fmask, fstr, sizeof(fstr));
		flight_log_event(fmask ? FL_EV_FAULT : FL_EV_INF,
				 "SESS #%u END(r=%u) %um %us %uW hr=%u/%u [%s]",
				 sid, end_reason, m_snap, dur_snap, avgw_snap,
				 avghr_snap, maxhr_snap, fstr);
	}
	flight_log_request_flush(do_flush, delay_ms);
}

/* ---------- Public API ---------- */
int flight_log_init(void)
{
	k_work_queue_init(&fl_wq);
	k_work_queue_start(&fl_wq, fl_wq_stack, K_THREAD_STACK_SIZEOF(fl_wq_stack),
			   K_LOWEST_APPLICATION_THREAD_PRIO, NULL);
	k_thread_name_set(&fl_wq.thread, "flight_log_wq");
	k_work_init_delayable(&fl_flush_work, fl_flush_handler);

	k_mutex_lock(&flash_mutex, K_FOREVER);
	ev_scan_locked();
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	coach_ring_scan_locked();
#else
	ring_scan_locked(&b1_ring);
	ring_scan_locked(&b2_ring);
#endif
	fl_ready = true;
	k_mutex_unlock(&flash_mutex);

	reset_live_session_locked(k_uptime_get_32());

	/* Check hardware reset cause (Condition #9: MCU_RESET) */
	boot_reset_cause = 0u;
	(void)hwinfo_get_reset_cause(&boot_reset_cause);
	(void)hwinfo_clear_reset_cause();

	bool abnormal_rst = (boot_reset_cause & (RESET_WATCHDOG | RESET_CPU_LOCKUP | RESET_SOFTWARE)) != 0u;
	flight_log_event(abnormal_rst ? FL_EV_FAULT : FL_EV_INF,
			 "BOOT #%u v%s [%s] (%s) rst=0x%08x%s",
			 cur_boot_seq, PF550_FW_VERSION, PF550_LOG_PROFILE_NAME,
			 PF550_GIT_SHA, boot_reset_cause,
			 abnormal_rst ? " [FAULT:MCU_RESET]" : "");
	flight_log_request_flush(false, 2000u);

#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	LOG_WRN("FlightLog[COACH] ready: boot=#%u next_sess=#%u rst=0x%08x (A=28KB B=128KB-Coach RAM=42KB)",
		cur_boot_seq, next_session_id, boot_reset_cause);
#else
	LOG_INF("FlightLog[DEBUG] ready: boot=#%u next_sess=#%u rst=0x%08x (A=28KB B1=80KB B2=48KB RAM=24KB)",
		cur_boot_seq, next_session_id, boot_reset_cause);
#endif
	return 0;
}

void flight_log_event(enum fl_ev_level level, const char *fmt, ...)
{
	if (!fmt) {
		return;
	}
	char text[FL_EV_MAX_TEXT + 1];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintk(text, sizeof(text), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	uint8_t tlen = (uint8_t)((n > (int)FL_EV_MAX_TEXT) ? FL_EV_MAX_TEXT : n);
	uint16_t pad_len = (uint16_t)align4(tlen);
	uint16_t total = (uint16_t)(sizeof(struct fl_ev_rec_hdr) + pad_len);

	struct fl_ev_rec_hdr rh = {
		.magic = FL_EV_REC_MAGIC,
		.level = (uint8_t)level,
		.text_len = tlen,
		.uptime_ms = k_uptime_get_32(),
		.crc32 = 0u,
	};
	rh.crc32 = calc_ev_rec_crc(&rh, (const uint8_t *)text);

	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	if (ev_stage_len + total <= sizeof(ev_stage_buf)) {
		memcpy(ev_stage_buf + ev_stage_len, &rh, sizeof(rh));
		memcpy(ev_stage_buf + ev_stage_len + sizeof(rh), text, tlen);
		for (uint16_t p = tlen; p < pad_len; p++) {
			ev_stage_buf[ev_stage_len + sizeof(rh) + p] = 0xFFu;
		}
		ev_stage_len += total;
	} else {
		++ev_stage_drops;
	}
	k_spin_unlock(&ram_lock, key);
}

void flight_log_on_row_frame(const uint8_t *data, uint8_t len, uint32_t now_ms)
{
	if (!data || len < 6u) {
		return;
	}

#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	/* Direct 0x01 0x40 force-curve fragment assembly (works even when ErgData/PM5 is disconnected!) */
	if (data[0] == 0x01u && data[1] == 0x40u) {
		uint8_t blen = data[2];
		uint8_t off  = data[3];
		if (blen < 2u || (uint16_t)(4u + blen) > len || (off & 1u) != 0u || (blen & 1u) != 0u) {
			return;
		}
		uint16_t last_val = (uint16_t)(data[4u + blen - 2u] | (data[4u + blen - 1u] << 8));

		k_spinlock_key_t key = k_spin_lock(&ram_lock);
		if (!live.active && !atomic_get(&flush_in_progress) && !(off > 0u && blen == 2u && last_val == 0u)) {
			reset_live_session_locked(now_ms);
			live.active = true;
			live.start_ms = now_ms;
			live.last_act_ms = now_ms;
			capture_live_start_clock_locked();
		}
		if (live.active && !atomic_get(&flush_in_progress)) {
			live.last_act_ms = now_ms;
			if (off == 0u) {
				if (fl_c_in_progress && fl_c_bytes > 0u) {
					coach_finalize_curve_locked(now_ms);
				}
				coach_reset_curve_locked();
				fl_c_in_progress = true;
				fl_c_start_ms = now_ms;
				fl_c_last_ms = now_ms;
			} else if (!fl_c_in_progress) {
				if (blen == 2u && last_val == 0u) {
					k_spin_unlock(&ram_lock, key);
					return;
				}
				coach_reset_curve_locked();
				fl_c_in_progress = true;
				fl_c_start_ms = now_ms;
				fl_c_last_ms = now_ms;
				fl_c_gap_cnt = 1u;
			} else if (off > fl_c_next_off) {
				if (fl_c_gap_cnt < 255u) {
					++fl_c_gap_cnt;
				}
			}

			fl_c_last_ms = now_ms;
			uint8_t npts = blen / 2u;
			uint8_t start_idx = off / 2u;
			for (uint8_t i = 0u; i < npts; i++) {
				uint16_t dst_idx = (uint16_t)start_idx + i;
				if (dst_idx < FL_CURVE_MAX_PTS) {
					fl_c_buf[dst_idx] = (uint16_t)(data[4u + i * 2u] | (data[5u + i * 2u] << 8));
				}
			}
			uint16_t end_off = (uint16_t)off + blen;
			if (end_off > FL_CURVE_MAX_PTS * 2u) {
				end_off = FL_CURVE_MAX_PTS * 2u;
			}
			if (end_off > fl_c_bytes) {
				fl_c_bytes = end_off;
			}
			if (end_off > fl_c_next_off) {
				fl_c_next_off = end_off;
			}
			if (last_val == 0u) {
				coach_finalize_curve_locked(now_ms);
			}
		}
		k_spin_unlock(&ram_lock, key);
		return;
	}
#endif

	if (len < 19u || data[0] != 0xFEu || (data[1] != 0x00u && data[1] != 0x02u)) {
		return;
	}
	uint8_t  spm     = data[2];
	uint16_t strokes = (uint16_t)(data[3] | (data[4] << 8));
	uint32_t meters  = (uint32_t)data[6] | ((uint32_t)data[7] << 8) | ((uint32_t)data[8] << 16);
	uint16_t pace    = (uint16_t)(data[9] | (data[10] << 8));
	int16_t  watts_i = (int16_t)(data[13] | (data[14] << 8));
	uint16_t watts   = (watts_i > 0) ? (uint16_t)watts_i : 0u;
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	uint16_t drag_raw = (uint16_t)(data[17] | (data[18] << 8));
	uint8_t  hr_ext   = (data[1] == 0x02u && len >= 20u) ? data[19] : 0u;
#endif

	k_spinlock_key_t key = k_spin_lock(&ram_lock);
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	if (drag_raw > 0u && drag_raw <= 255u) {
		fl_live_drag = (uint8_t)drag_raw;
	}
	if (hr_ext >= 30u && hr_ext <= 240u) {
		fl_live_hr = hr_ext;
	}
#endif
	if (spm > 0u || watts > 0u) {
		live.last_act_ms = now_ms;
		if (!live.active && !atomic_get(&flush_in_progress)) {
			reset_live_session_locked(now_ms);
			live.active = true;
			live.start_ms = now_ms;
			live.last_act_ms = now_ms;
			capture_live_start_clock_locked();
			live.have_base = true;
			/* Fresh workout starting from 0m/0 strokes: avoid subtracting the first 3-5m stroke! */
			live.base_meters = (meters <= 15u && strokes <= 2u) ? 0u : meters;
			live.base_strokes = (meters <= 15u && strokes <= 2u) ? 0u : strokes;
		}
	}
	if (live.active) {
		if (!live.have_base || meters + 5u < live.base_meters || strokes < live.base_strokes) {
			live.have_base = true;
			live.base_meters = meters;
			live.base_strokes = strokes;
		}
		live.cur_meters = (meters > live.base_meters) ? (meters - live.base_meters) : 0u;
		live.cur_strokes = (uint16_t)(strokes - live.base_strokes);
		live.cur_watts = watts;
		live.cur_pace_s = (pace >= 8u && pace < 65535u) ? pace : 0u;
		live.cur_spm = spm;
		if (watts > 0u) {
			live.watts_sum += watts;
			++live.watts_cnt;
		}
	}
	k_spin_unlock(&ram_lock, key);
}

void flight_log_on_fec2_pos(uint16_t pos)
{
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	if (fl_c_in_progress && pos > fl_c_max_pos) {
		fl_c_max_pos = pos;
	}
	k_spin_unlock(&ram_lock, key);
#else
	ARG_UNUSED(pos);
#endif
}

void flight_log_on_fec2_stroke(uint32_t meters, uint8_t hr, uint32_t now_ms)
{
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	if (!live.active) {
		k_spin_unlock(&ram_lock, key);
		return;
	}
	/* Ignore duplicate FEC2 copies for the same meter mark */
	if (meters != live.last_stroke_m) {
		if (live.last_stroke_ms != 0u && meters > live.last_stroke_m) {
			uint32_t dt_ms = now_ms - live.last_stroke_ms;
			uint8_t dt_ds = (uint8_t)((dt_ms + 50u) / 100u > 255u ? 255u : (dt_ms + 50u) / 100u);
			if (dt_ds > live.win_max_stroke_dt_ds) {
				live.win_max_stroke_dt_ds = dt_ds;
			}
			if (dt_ds > live.sess_max_stroke_dt_ds) {
				live.sess_max_stroke_dt_ds = dt_ds;
			}
			/* Condition #4: STROKE_LAG (2 consecutive strokes >4.2s while spm >= 16) */
			if (dt_ms > 4200u && live.cur_spm >= 16u) {
				if (++live.consec_stroke_lag >= 2u) {
					live.fault_mask |= FL_FAULT_STROKE_LAG;
				}
			} else {
				live.consec_stroke_lag = 0u;
			}
		}
		live.last_stroke_ms = now_ms;
		live.last_stroke_m = meters;

		/* Condition #8: HR_FROZEN (>=3min & avgW>=80W: HR unchanged for >=60 strokes) */
		if (hr >= 30u && hr <= 240u) {
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
			fl_live_hr = hr;
#endif
			live.hr_sum += hr;
			++live.hr_cnt;
			if (hr > live.hr_max) {
				live.hr_max = hr;
			}
			if (live.hr_first_val == 0u) {
				live.hr_first_val = hr;
				live.hr_same_strokes = 1u;
			} else if (hr == live.hr_first_val && !live.hr_varied) {
				++live.hr_same_strokes;
				uint32_t rel_s = (now_ms - live.start_ms) / 1000u;
				uint16_t avg_w = live.watts_cnt ? (uint16_t)(live.watts_sum / live.watts_cnt) : 0u;
				if (rel_s >= 180u && avg_w >= 80u && live.hr_same_strokes >= 60u) {
					live.fault_mask |= FL_FAULT_HR_FROZEN;
				}
			} else {
				live.hr_varied = true;
			}
		}
	}
	k_spin_unlock(&ram_lock, key);
}

void flight_log_on_5s_tick(const struct fl_tick_input *in)
{
	if (!in) {
		return;
	}

	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	if (!g_have_prev_tick) {
		g_prev_rx = in->rx_total;
		g_prev_tx = in->tx_pf550_total;
		g_prev_row_drops = in->row_drops_total;
		g_prev_aux_drops = in->aux_drops_total;
		g_prev_pf_skips = in->pf550_skips_total;
		g_prev_tick_ms = in->now_ms;
		g_have_prev_tick = true;
		k_spin_unlock(&ram_lock, key);
		return;
	}

	uint32_t dt_ms  = in->now_ms - g_prev_tick_ms;
	uint32_t drx    = in->rx_total - g_prev_rx;
	uint32_t dtx    = in->tx_pf550_total - g_prev_tx;
	uint32_t dr_drp = in->row_drops_total - g_prev_row_drops;
	uint32_t da_drp = in->aux_drops_total - g_prev_aux_drops;
	uint32_t d_skip = in->pf550_skips_total - g_prev_pf_skips;

	g_prev_rx = in->rx_total;
	g_prev_tx = in->tx_pf550_total;
	g_prev_row_drops = in->row_drops_total;
	g_prev_aux_drops = in->aux_drops_total;
	g_prev_pf_skips = in->pf550_skips_total;
	g_prev_tick_ms = in->now_ms;

	if (!live.active || atomic_get(&flush_in_progress)) {
		k_spin_unlock(&ram_lock, key);
		return;
	}

	if (!live.have_sess_base) {
		live.have_sess_base = true;
		live.start_rx = in->rx_total - drx;
		live.start_tx = in->tx_pf550_total - dtx;
		live.start_row_drops = in->row_drops_total - dr_drp;
		live.start_aux_drops = in->aux_drops_total - da_drp;
		live.start_pf_skips = in->pf550_skips_total - d_skip;
		live.prev_tick_meters = 0u;
		live.prev_tick_strokes = 0u;
	}
	live.last_rx = in->rx_total;
	live.last_tx = in->tx_pf550_total;
	live.last_row_drops = in->row_drops_total;
	live.last_aux_drops = in->aux_drops_total;
	live.last_pf_skips = in->pf550_skips_total;

	bool rowing_now = (live.cur_meters > live.prev_tick_meters) ||
			  (live.cur_strokes > live.prev_tick_strokes);

	uint16_t sflags = 0u;
	if (rowing_now) {
		sflags |= FL_SFLAG_ACTIVE;
	}
	if (in->pf550_conn) { sflags |= FL_SFLAG_PF550_CONN; }
	if (in->pm5_conn)   { sflags |= FL_SFLAG_PM5_CONN; }
	if (in->ftms_conn)  { sflags |= FL_SFLAG_FTMS_CONN; }
	if (in->ant_open)   { sflags |= FL_SFLAG_ANT_OPEN; }

	/* Condition #6: MAIN_JITTER (>5.30s actual tick interval) */
	if (dt_ms > 5300u) {
		live.fault_mask |= FL_FAULT_MAIN_JITTER;
		sflags |= FL_SFLAG_JITTER;
	}

	/* Condition #3: LINK_STALL (active rowing window: >=2 consecutive 5s windows with drx < 65) */
	if (rowing_now && in->rower_up) {
		uint8_t drx_u8 = (uint8_t)(drx > 255u ? 255u : drx);
		if (drx_u8 < live.min_active_drx) {
			live.min_active_drx = drx_u8;
		}
		if (drx < 65u) {
			sflags |= FL_SFLAG_LOW_DRX;
			if (++live.consec_low_drx >= 2u) {
				live.fault_mask |= FL_FAULT_LINK_STALL;
			}
		} else {
			live.consec_low_drx = 0u;
		}
	} else {
		live.consec_low_drx = 0u;
	}

	/* Condition #5: Q_OVERFLOW */
	uint32_t sess_skips = in->pf550_skips_total - live.start_pf_skips;
	if (dr_drp > 0u || da_drp > 0u || sess_skips >= 50u) {
		live.fault_mask |= FL_FAULT_Q_OVERFLOW;
	}
	if (d_skip >= 5u) {
		sflags |= FL_SFLAG_PF_SKIP;
	}
	if (live.consec_stroke_lag >= 2u) {
		sflags |= FL_SFLAG_STROKE_LAG;
	}
	if (live.fault_mask & FL_FAULT_HR_FROZEN) {
		sflags |= FL_SFLAG_HR_FROZEN;
	}

#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	fl_live_conn_flags = (uint16_t)(sflags & (FL_SFLAG_PF550_CONN | FL_SFLAG_PM5_CONN |
						  FL_SFLAG_FTMS_CONN | FL_SFLAG_ANT_OPEN));
	if (in->live_hr >= 30u && in->live_hr <= 240u) {
		fl_live_hr = in->live_hr;
	}
	if (fl_c_in_progress && (in->now_ms - fl_c_last_ms) > 2500u) {
		coach_finalize_curve_locked(in->now_ms);
	}
#else
	uint32_t rel_s = (in->now_ms - live.start_ms) / 1000u;
	struct fl_sample s = {
		.rel_sec = (uint16_t)(rel_s > 65535u ? 65535u : rel_s),
		.drx = (uint8_t)(drx > 255u ? 255u : drx),
		.dtx = (uint8_t)(dtx > 255u ? 255u : dtx),
		.meters = (uint16_t)(live.cur_meters > 65535u ? 65535u : live.cur_meters),
		.watts = live.cur_watts,
		.pace_s = live.cur_pace_s,
		.spm = live.cur_spm,
		.hr = in->live_hr,
		.max_stroke_dt_ds = live.win_max_stroke_dt_ds,
		.q_drops = (uint8_t)((dr_drp + da_drp) > 255u ? 255u : (dr_drp + da_drp)),
		.flags = sflags,
	};

	ram_samples[live.head] = s;
	live.head = (uint16_t)((live.head + 1u) % FL_MAX_RAM_SAMPLES);
	if (live.count < FL_MAX_RAM_SAMPLES) {
		++live.count;
	} else {
		live.wrapped = true;
	}
#endif

	live.win_max_stroke_dt_ds = 0u;
	live.prev_tick_meters = live.cur_meters;
	live.prev_tick_strokes = live.cur_strokes;
	live.last_tick_ms = in->now_ms;
	k_spin_unlock(&ram_lock, key);
}

void flight_log_on_rower_disc(uint8_t reason, bool expected_idle_sleep, uint32_t now_ms)
{
	bool fault = false;
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	bool recent_act = live.active ||
			  (live.last_act_ms != 0u && (now_ms - live.last_act_ms) < 30000u);
	if (!expected_idle_sleep && reason != 0x16u && recent_act) {
		live.fault_mask |= FL_FAULT_ROWER_DISC;
		live.rower_disc_reason = reason;
		fault = true;
	}
	k_spin_unlock(&ram_lock, key);

	flight_log_event(fault ? FL_EV_FAULT : FL_EV_INF,
			 "ROWER DISC reason=0x%02x sleep=%d%s",
			 reason, expected_idle_sleep ? 1 : 0,
			 fault ? " [FAULT:ROWER_DISC]" : "");

	if (fault) {
		/* Console dropped mid-workout -> immediately lock RAM session to B1 + B2! */
		snapshot_and_queue_session(1u, now_ms, 200u);
	} else {
		flight_log_request_flush(false, 500u);
	}
}

void flight_log_on_rower_silence_wd(uint32_t now_ms)
{
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	if (live.active) {
		live.fault_mask |= FL_FAULT_ROWER_SILENT;
	}
	k_spin_unlock(&ram_lock, key);
	flight_log_event(FL_EV_FAULT, "ROWER SILENT >12s watchdog [FAULT:SILENT_12S]");
	ARG_UNUSED(now_ms);
}

void flight_log_on_rower_disc_error(const char *what)
{
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	if (live.active) {
		live.fault_mask |= FL_FAULT_PERIPH_0X08;
	}
	k_spin_unlock(&ram_lock, key);
	flight_log_event(FL_EV_ERR, "ROWER ERR: %s", what ? what : "?");
}

void flight_log_on_periph_disc(uint8_t ble_id, uint8_t reason, uint32_t now_ms)
{
	bool fault = false;
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	if (reason == 0x08u && live.active && live.cur_meters >= 20u) {
		live.fault_mask |= FL_FAULT_PERIPH_0X08;
		live.periph_disc_reason = (uint8_t)((ble_id << 4) | 0x08u);
		fault = true;
	}
	k_spin_unlock(&ram_lock, key);

	flight_log_event(fault ? FL_EV_FAULT : FL_EV_INF,
			 "PERIPH id=%u DISC reason=0x%02x%s",
			 ble_id, reason, fault ? " [FAULT:PERIPH_0x08]" : "");
	ARG_UNUSED(now_ms);
}

void flight_log_on_workout_stop(const char *origin, uint32_t now_ms)
{
	flight_log_event(FL_EV_INF, "GLOBAL STOP origin=%s", origin ? origin : "?");
	/* Wait 2s so ErgData 8-step summary completes before writing internal Flash */
	snapshot_and_queue_session(0u, now_ms, 2000u);
}

void flight_log_on_idle_sleep(uint32_t now_ms)
{
	flight_log_event(FL_EV_INF, "IDLE SLEEP -> WAIT_OFF (radio off)");
	snapshot_and_queue_session(2u, now_ms, 500u);
}

void flight_log_request_flush(bool flush_session, uint32_t delay_ms)
{
	ARG_UNUSED(flush_session);
	if (!fl_ready) {
		return;
	}
	k_work_reschedule_for_queue(&fl_wq, &fl_flush_work, K_MSEC(delay_ms));
}

/* ---------- USB Shell Inspection & Cleanup (`pf log ...`) ---------- */
#if IS_ENABLED(CONFIG_SHELL)

#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
static void count_coach_sessions_locked(uint32_t *out_cnt, uint32_t *out_pages)
{
	*out_cnt = 0u;
	*out_pages = 0u;
	struct coach_fa cf;
	if (coach_fa_open(&cf) != 0) {
		return;
	}
	for (uint8_t p = 0; p < FL_COACH_PAGES; p++) {
		struct fl_sess_hdr h;
		if (coach_verify_session(&cf, p, &h)) {
			++(*out_cnt);
			*out_pages += coach_pages_needed(h.sample_count);
		}
	}
	coach_fa_close(&cf);
}
#else
static void count_ring_sessions_locked(const struct fl_ring_state *r,
				       uint32_t *out_cnt, uint32_t *out_pages)
{
	*out_cnt = 0u;
	*out_pages = 0u;
	const struct flash_area *fa = NULL;
	if (flash_area_open(r->part_id, &fa) != 0) {
		return;
	}
	for (uint8_t p = 0; p < r->num_pages; p++) {
		struct fl_sess_hdr h;
		if (ring_verify_session(fa, r->num_pages, p, &h)) {
			++(*out_cnt);
			*out_pages += sess_pages_needed(h.sample_count);
		}
	}
	flash_area_close(fa);
}
#endif

int flight_log_shell_stat(const struct shell *sh)
{
	k_mutex_lock(&flash_mutex, K_FOREVER);
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	uint32_t c_cnt = 0, c_pg = 0;
	count_coach_sessions_locked(&c_cnt, &c_pg);
#else
	uint32_t b1_cnt = 0, b1_pg = 0, b2_cnt = 0, b2_pg = 0;
	count_ring_sessions_locked(&b1_ring, &b1_cnt, &b1_pg);
	count_ring_sessions_locked(&b2_ring, &b2_cnt, &b2_pg);
#endif
	k_mutex_unlock(&flash_mutex);

	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	bool act = live.active;
	uint16_t cnt = live.count;
	uint16_t fmask = live.fault_mask;
	uint16_t ev_q = ev_stage_len;
	uint32_t ev_d = ev_stage_drops;
	k_spin_unlock(&ram_lock, key);

	char fstr[80];
	format_fault_mask(fmask, fstr, sizeof(fstr));

	shell_print(sh, "=== PF550_Z Flight Recorder (v%s [%s] %s) ===",
		    PF550_FW_VERSION, PF550_LOG_PROFILE_NAME, PF550_GIT_SHA);
	shell_print(sh, "Boot #%u | NextSess #%u | LastResetCause=0x%08x",
		    cur_boot_seq, next_session_id, boot_reset_cause);
	shell_print(sh, "A  Zone (28 KB Events) : cur_pg=%u/%u off=%uB seq=%u | RAM_stage=%uB drops=%u",
		    ev_cur_page, FL_EV_PAGES, ev_cur_off, ev_cur_seq, ev_q, ev_d);
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	shell_print(sh, "B  Zone (128 KB Coach) : sessions=%u pages=%u/%u (%u%%) next_pg=%u",
		    c_cnt, c_pg, FL_COACH_PAGES, (unsigned)((c_pg * 100u) / FL_COACH_PAGES),
		    coach_ring.next_page);
	shell_print(sh, "Live RAM Buffer (40 KB): active=%d strokes=%u/%u (%u%%) faults=[%s]",
		    act ? 1 : 0, cnt, FL_COACH_MAX_STROKES,
		    (unsigned)((cnt * 100u) / FL_COACH_MAX_STROKES), fstr);
#else
	shell_print(sh, "B1 Zone (80 KB Normal) : sessions=%u pages=%u/%u next_pg=%u",
		    b1_cnt, b1_pg, FL_B1_PAGES, b1_ring.next_page);
	shell_print(sh, "B2 Zone (48 KB Faults) : sessions=%u pages=%u/%u next_pg=%u",
		    b2_cnt, b2_pg, FL_B2_PAGES, b2_ring.next_page);
	shell_print(sh, "Live RAM Buffer (22 KB): active=%d ticks=%u/%u (%u%%) faults=[%s]",
		    act ? 1 : 0, cnt, FL_MAX_RAM_SAMPLES,
		    (unsigned)((cnt * 100u) / FL_MAX_RAM_SAMPLES), fstr);
#endif
	return 0;
}

int flight_log_shell_events(const struct shell *sh, size_t max_count)
{
	static const char *const lvl_tag[] = { "INF", "WRN", "ERR", "FLT" };

	k_mutex_lock(&flash_mutex, K_FOREVER);
	ev_flush_stage_locked();

	const struct flash_area *fa = NULL;
	if (flash_area_open(FIXED_PARTITION_ID(storage_partition), &fa) != 0) {
		k_mutex_unlock(&flash_mutex);
		shell_print(sh, "ERR: cannot open A-zone");
		return -EIO;
	}

	/* Sort valid pages by page_seq ascending */
	struct {
		uint8_t  page;
		uint32_t seq;
		uint32_t boot;
	} order[FL_EV_PAGES];
	size_t n_valid = 0;

	for (uint8_t p = 0; p < FL_EV_PAGES; p++) {
		struct fl_ev_page_hdr hdr;
		if (flash_area_read(fa, (off_t)p * FL_PAGE_SIZE, &hdr, sizeof(hdr)) == 0 &&
		    hdr.magic == FL_EV_PAGE_MAGIC && hdr.page_seq != 0xFFFFFFFFu) {
			order[n_valid].page = p;
			order[n_valid].seq = hdr.page_seq;
			order[n_valid].boot = hdr.boot_seq;
			++n_valid;
		}
	}
	for (size_t i = 0; i < n_valid; i++) {
		for (size_t j = i + 1; j < n_valid; j++) {
			if (order[j].seq < order[i].seq) {
				__typeof__(order[0]) tmp = order[i];
				order[i] = order[j];
				order[j] = tmp;
			}
		}
	}

	/* First pass if max_count > 0: count total valid records */
	size_t total_recs = 0;
	for (size_t idx = 0; idx < n_valid; idx++) {
		off_t base = (off_t)order[idx].page * FL_PAGE_SIZE;
		uint32_t off = sizeof(struct fl_ev_page_hdr);
		while (off + sizeof(struct fl_ev_rec_hdr) <= FL_PAGE_SIZE) {
			struct fl_ev_rec_hdr rh;
			if (flash_area_read(fa, base + off, &rh, sizeof(rh)) != 0 ||
			    rh.magic != FL_EV_REC_MAGIC || rh.text_len == 0u || rh.text_len > FL_EV_MAX_TEXT) {
				break;
			}
			uint32_t rsz = sizeof(rh) + align4(rh.text_len);
			if (off + rsz > FL_PAGE_SIZE) {
				break;
			}
			++total_recs;
			off += rsz;
		}
	}

	size_t skip = (max_count > 0 && total_recs > max_count) ? (total_recs - max_count) : 0;
	shell_print(sh, "=== A-Zone Event Journal (pages=%u, showing %u/%u) ===",
		    (unsigned)n_valid, (unsigned)(total_recs - skip), (unsigned)total_recs);

	size_t seen = 0, printed = 0;
	uint32_t disp_boot = (n_valid > 0) ? order[0].boot : 1u;
	for (size_t idx = 0; idx < n_valid; idx++) {
		off_t base = (off_t)order[idx].page * FL_PAGE_SIZE;
		uint32_t off = sizeof(struct fl_ev_page_hdr);
		if (order[idx].boot > disp_boot) {
			disp_boot = order[idx].boot;
		}
		while (off + sizeof(struct fl_ev_rec_hdr) <= FL_PAGE_SIZE) {
			struct fl_ev_rec_hdr rh;
			if (flash_area_read(fa, base + off, &rh, sizeof(rh)) != 0 ||
			    rh.magic != FL_EV_REC_MAGIC || rh.text_len == 0u || rh.text_len > FL_EV_MAX_TEXT) {
				break;
			}
			uint32_t rsz = sizeof(rh) + align4(rh.text_len);
			if (off + rsz > FL_PAGE_SIZE) {
				break;
			}
			char txt[FL_EV_MAX_TEXT + 1];
			if (flash_area_read(fa, base + off + sizeof(rh), txt, rh.text_len) == 0) {
				txt[rh.text_len] = '\0';
				if (calc_ev_rec_crc(&rh, (const uint8_t *)txt) == rh.crc32) {
					uint32_t b = parse_boot_num_from_text(txt, rh.text_len);
					if (b > 0u) {
						disp_boot = b;
					}
					if (seen >= skip) {
						uint32_t s = rh.uptime_ms / 1000u;
						uint32_t ms = rh.uptime_ms % 1000u;
						shell_print(sh, "[B%03u %05u.%03us] <%s> %s",
							    disp_boot, s, ms,
							    lvl_tag[rh.level & 3u], txt);
						if (++printed % 16u == 0u) {
							k_msleep(5);
						}
					}
				}
			}
			++seen;
			off += rsz;
		}
	}

	flash_area_close(fa);
	k_mutex_unlock(&flash_mutex);
	return 0;
}

#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)

static void print_coach_stroke_line(const struct shell *sh, const struct fl_coach_stroke *st)
{
	static const char hex_dig[] = "0123456789abcdef";
	char hex[FL_COACH_CURVE_BYTES * 2u + 1u];
	for (uint8_t j = 0u; j < FL_COACH_CURVE_BYTES; j++) {
		hex[j * 2u]      = hex_dig[st->curve[j] >> 4];
		hex[j * 2u + 1u] = hex_dig[st->curve[j] & 0x0Fu];
	}
	hex[FL_COACH_CURVE_BYTES * 2u] = '\0';

	shell_print(sh, "%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,0x%04x,%s",
		    st->rel_sec, st->meters, st->watts, st->pace_s, st->spm, st->hr,
		    st->drag, st->peak_raw, st->avg_raw, st->drive_ms, st->max_pos,
		    st->raw_pts_cnt, st->gap_cnt, st->interp_cnt, st->flags, hex);
}

int flight_log_shell_list(const struct shell *sh)
{
	k_mutex_lock(&flash_mutex, K_FOREVER);
	struct coach_fa cf;
	if (coach_fa_open(&cf) != 0) {
		k_mutex_unlock(&flash_mutex);
		shell_print(sh, "ERR: cannot open COACH-128K partitions");
		return -EIO;
	}

	size_t n = 0;
	uint32_t used_pgs = 0;
	for (uint8_t p = 0; p < FL_COACH_PAGES && n < ARRAY_SIZE(list_items_buf); p++) {
		struct fl_sess_hdr h;
		if (coach_verify_session(&cf, p, &h)) {
			list_items_buf[n].h = h;
			list_items_buf[n].pg = p;
			used_pgs += coach_pages_needed(h.sample_count);
			++n;
		}
	}
	coach_fa_close(&cf);

	for (size_t i = 0; i < n; i++) {
		for (size_t j = i + 1; j < n; j++) {
			if (list_items_buf[j].h.session_id < list_items_buf[i].h.session_id) {
				struct fl_sess_hdr th = list_items_buf[i].h;
				uint8_t tp = list_items_buf[i].pg;
				list_items_buf[i] = list_items_buf[j];
				list_items_buf[j].h = th;
				list_items_buf[j].pg = tp;
			}
		}
	}

	shell_print(sh, "--- COACH-128K (%u sessions, %u/%u pages = %u%%) ---",
		    (unsigned)n, used_pgs, FL_COACH_PAGES,
		    (unsigned)((used_pgs * 100u) / FL_COACH_PAGES));
	if (n == 0) {
		shell_print(sh, "  (empty)");
		k_mutex_unlock(&flash_mutex);
		return 0;
	}
	shell_print(sh, "  ID  Boot  Dur   Dist   AvgW  HR(a/m) drag gapS/intP drop/skip strokes pgs Faults");
	for (size_t i = 0; i < n; i++) {
		const struct fl_sess_hdr *h = &list_items_buf[i].h;
		char fstr[80];
		format_fault_mask(h->fault_mask, fstr, sizeof(fstr));
		uint16_t gap_s = h->gap_strokes;
		uint16_t int_p = h->interp_points;
		uint8_t  avg_d = h->avg_drag;
		shell_print(sh, "  #%-3u B%-3u %4us %4um %4uW  %3u/%-3u  %3u  %3u/%-4u  %u+%u/%-3u   %4u   %2u  [%s]",
			    h->session_id, h->boot_seq, h->duration_s, h->meters, h->avg_watts,
			    h->avg_hr, h->max_hr, avg_d, gap_s, int_p,
			    h->row_drops, h->aux_drops, h->pf550_skips,
			    h->sample_count, coach_pages_needed(h->sample_count), fstr);
	}
	k_mutex_unlock(&flash_mutex);
	return 0;
}

int flight_log_shell_dump(const struct shell *sh, const char *arg1, const char *arg2)
{
	ARG_UNUSED(arg2);
	if (!arg1) {
		shell_print(sh, "Usage: pf log dump <id|live>");
		return -EINVAL;
	}

	if (strcmp(arg1, "live") == 0) {
		k_spinlock_key_t key = k_spin_lock(&ram_lock);
		uint16_t cnt = live.count;
		uint16_t start = live.wrapped ? live.head : 0u;
		uint16_t fmask = live.fault_mask;
		k_spin_unlock(&ram_lock, key);

		char fstr[80];
		format_fault_mask(fmask, fstr, sizeof(fstr));
		shell_print(sh, "=== LIVE COACH RAM Buffer (%u strokes, ver=%u, faults=[%s]) ===",
			    cnt, FL_COACH_VERSION, fstr);
		shell_print(sh, "sec,m,W,pace,spm,hr,drag,peak,avg,driveMs,maxPos,rawPts,gap,interp,flags,curve_v2_hex");
		for (uint16_t i = 0; i < cnt; i++) {
			struct fl_coach_stroke st = ram_strokes[(start + i) % FL_COACH_MAX_STROKES];
			print_coach_stroke_line(sh, &st);
			if ((i + 1u) % 8u == 0u) {
				k_msleep(5);
			}
		}
		shell_print(sh, "=== END LIVE COACH ===");
		return 0;
	}

	uint32_t sid = (uint32_t)atoi(arg1);
	if (sid == 0u) {
		shell_print(sh, "Invalid session ID");
		return -EINVAL;
	}

	k_mutex_lock(&flash_mutex, K_FOREVER);
	struct coach_fa cf;
	if (coach_fa_open(&cf) != 0) {
		k_mutex_unlock(&flash_mutex);
		return -EIO;
	}

	int found_pg = -1;
	struct fl_sess_hdr h;
	for (uint8_t p = 0; p < FL_COACH_PAGES; p++) {
		if (coach_verify_session(&cf, p, &h) && h.session_id == sid) {
			found_pg = p;
			break;
		}
	}
	if (found_pg < 0) {
		coach_fa_close(&cf);
		k_mutex_unlock(&flash_mutex);
		shell_print(sh, "Session #%u not found (run 'pf log list')", sid);
		return -ENOENT;
	}

	char fstr[96];
	format_fault_mask(h.fault_mask, fstr, sizeof(fstr));
	uint16_t gap_s = h.gap_strokes;
	uint16_t int_p = h.interp_points;
	uint8_t  avg_d = h.avg_drag;

	shell_print(sh, "=== COACH Session #%u (Boot #%u, end=%u, rowerDisc=0x%02x, periphDisc=0x%02x, ver=%u) ===",
		    h.session_id, h.boot_seq, h.end_reason,
		    h.rower_disc_reason, h.periph_disc_reason, h.version);
	shell_print(sh, "Summary: %um | %us | %u strokes | avgW=%u | cal=%u | HR=%u/%u | drag=%u | rx=%u tx=%u drop=%u/%u skip=%u | gapS=%u interpP=%u",
		    h.meters, h.duration_s, h.strokes, h.avg_watts, h.cal, h.avg_hr, h.max_hr, avg_d,
		    h.rx_total, h.tx_total, h.row_drops, h.aux_drops, h.pf550_skips, gap_s, int_p);
	shell_print(sh, "Faults : [%s] | minDrx=%u | maxStrokeDt=%u.%us | records=%u%s",
		    fstr, h.min_drx, h.max_stroke_dt_ds / 10u, h.max_stroke_dt_ds % 10u,
		    h.sample_count, h.samples_wrapped ? " (wrapped)" : "");
	shell_print(sh, "sec,m,W,pace,spm,hr,drag,peak,avg,driveMs,maxPos,rawPts,gap,interp,flags,%s",
		    h.version == FL_COACH_VERSION ? "curve_v2_hex" : "curve40hex");

	uint8_t cur_pg = (uint8_t)found_pg;
	uint32_t pg_off = sizeof(struct fl_sess_hdr);
	for (uint16_t i = 0; i < h.sample_count; i++) {
		struct fl_coach_stroke st;
		if (coach_fa_read(&cf, cur_pg, pg_off, &st, sizeof(st)) != 0) {
			break;
		}
		print_coach_stroke_line(sh, &st);
		pg_off += sizeof(st);
		if (pg_off >= FL_PAGE_SIZE) {
			pg_off = 0u;
			cur_pg = (uint8_t)((cur_pg + 1u) % FL_COACH_PAGES);
		}
		if ((i + 1u) % 8u == 0u) {
			k_msleep(5);
		}
	}
	shell_print(sh, "=== END COACH Session #%u ===", h.session_id);

	coach_fa_close(&cf);
	k_mutex_unlock(&flash_mutex);
	return 0;
}

#else /* CONFIG_PF550_LOG_PROFILE_DEBUG */

static void list_ring_locked(const struct shell *sh, const struct fl_ring_state *r)
{
	const struct flash_area *fa = NULL;
	if (flash_area_open(r->part_id, &fa) != 0) {
		return;
	}

	size_t n = 0;

	for (uint8_t p = 0; p < r->num_pages && n < ARRAY_SIZE(list_items_buf); p++) {
		struct fl_sess_hdr h;
		if (ring_verify_session(fa, r->num_pages, p, &h)) {
			list_items_buf[n].h = h;
			list_items_buf[n].pg = p;
			++n;
		}
	}
	flash_area_close(fa);

	/* Sort by session_id ascending (in-place using static list_items_buf, zero stack pressure) */
	for (size_t i = 0; i < n; i++) {
		for (size_t j = i + 1; j < n; j++) {
			if (list_items_buf[j].h.session_id < list_items_buf[i].h.session_id) {
				struct fl_sess_hdr th = list_items_buf[i].h;
				uint8_t tp = list_items_buf[i].pg;
				list_items_buf[i] = list_items_buf[j];
				list_items_buf[j].h = th;
				list_items_buf[j].pg = tp;
			}
		}
	}

	shell_print(sh, "--- %s (%u sessions) ---", r->label, (unsigned)n);
	if (n == 0) {
		shell_print(sh, "  (empty)");
		return;
	}
	shell_print(sh, "  ID  Boot  Dur   Dist   AvgW  HR(a/m) minDrx maxDt drop/skip ticks Faults");
	for (size_t i = 0; i < n; i++) {
		const struct fl_sess_hdr *h = &list_items_buf[i].h;
		char fstr[80];
		format_fault_mask(h->fault_mask, fstr, sizeof(fstr));
		shell_print(sh, "  #%-3u B%-3u %4us %4um %4uW  %3u/%-3u   %3u  %2u.%us  %u+%u/%-3u  %4u  [%s]",
			    h->session_id, h->boot_seq, h->duration_s, h->meters, h->avg_watts,
			    h->avg_hr, h->max_hr, h->min_drx,
			    h->max_stroke_dt_ds / 10u, h->max_stroke_dt_ds % 10u,
			    h->row_drops, h->aux_drops, h->pf550_skips, h->sample_count, fstr);
	}
}

int flight_log_shell_list(const struct shell *sh)
{
	k_mutex_lock(&flash_mutex, K_FOREVER);
	list_ring_locked(sh, &b2_ring);
	list_ring_locked(sh, &b1_ring);
	k_mutex_unlock(&flash_mutex);
	return 0;
}

static bool find_and_dump_ring_locked(const struct shell *sh, const struct fl_ring_state *r,
				      uint32_t target_id)
{
	const struct flash_area *fa = NULL;
	if (flash_area_open(r->part_id, &fa) != 0) {
		return false;
	}

	int found_pg = -1;
	struct fl_sess_hdr h;
	for (uint8_t p = 0; p < r->num_pages; p++) {
		if (ring_verify_session(fa, r->num_pages, p, &h) && h.session_id == target_id) {
			found_pg = p;
			break;
		}
	}
	if (found_pg < 0) {
		flash_area_close(fa);
		return false;
	}

	char fstr[96];
	format_fault_mask(h.fault_mask, fstr, sizeof(fstr));
	shell_print(sh, "=== %s Session #%u (Boot #%u, end=%u, rowerDisc=0x%02x, periphDisc=0x%02x) ===",
		    r->label, h.session_id, h.boot_seq, h.end_reason,
		    h.rower_disc_reason, h.periph_disc_reason);
	shell_print(sh, "Summary: %um | %us | %u strokes | avgW=%u | cal=%u | HR=%u/%u | rx=%u tx=%u drop=%u/%u skip=%u",
		    h.meters, h.duration_s, h.strokes, h.avg_watts, h.cal, h.avg_hr, h.max_hr,
		    h.rx_total, h.tx_total, h.row_drops, h.aux_drops, h.pf550_skips);
	shell_print(sh, "Faults : [%s] | minDrx=%u | maxStrokeDt=%u.%us | ticks=%u%s",
		    fstr, h.min_drx, h.max_stroke_dt_ds / 10u, h.max_stroke_dt_ds % 10u,
		    h.sample_count, h.samples_wrapped ? " (wrapped)" : "");
	shell_print(sh, "sec,drx,dtx,m,W,pace,spm,hr,maxDt,qDrop,flags");

	uint8_t  cur_pg = (uint8_t)found_pg;
	uint32_t pg_off = sizeof(struct fl_sess_hdr);
	for (uint16_t i = 0; i < h.sample_count; i++) {
		struct fl_sample s;
		if (flash_area_read(fa, (off_t)cur_pg * FL_PAGE_SIZE + pg_off, &s, sizeof(s)) != 0) {
			break;
		}
		shell_print(sh, "%u,%u,%u,%u,%u,%u,%u,%u,%u.%u,%u,0x%04x",
			    s.rel_sec, s.drx, s.dtx, s.meters, s.watts, s.pace_s, s.spm, s.hr,
			    s.max_stroke_dt_ds / 10u, s.max_stroke_dt_ds % 10u, s.q_drops, s.flags);
		pg_off += sizeof(s);
		if (pg_off >= FL_PAGE_SIZE) {
			pg_off = 0u;
			cur_pg = (uint8_t)((cur_pg + 1u) % r->num_pages);
		}
		if ((i + 1u) % 16u == 0u) {
			k_msleep(5);
		}
	}

	flash_area_close(fa);
	return true;
}

int flight_log_shell_dump(const struct shell *sh, const char *arg1, const char *arg2)
{
	if (!arg1) {
		shell_print(sh, "Usage: pf log dump <id|live>  OR  pf log dump <b1|b2> <id>");
		return -EINVAL;
	}

	if (strcmp(arg1, "live") == 0) {
		k_spinlock_key_t key = k_spin_lock(&ram_lock);
		uint16_t cnt = live.count;
		uint16_t start = live.wrapped ? live.head : 0u;
		uint16_t fmask = live.fault_mask;
		k_spin_unlock(&ram_lock, key);

		char fstr[80];
		format_fault_mask(fmask, fstr, sizeof(fstr));
		shell_print(sh, "=== LIVE RAM Buffer (%u ticks, faults=[%s]) ===", cnt, fstr);
		shell_print(sh, "sec,drx,dtx,m,W,pace,spm,hr,maxDt,qDrop,flags");
		for (uint16_t i = 0; i < cnt; i++) {
			struct fl_sample s = ram_samples[(start + i) % FL_MAX_RAM_SAMPLES];
			shell_print(sh, "%u,%u,%u,%u,%u,%u,%u,%u,%u.%u,%u,0x%04x",
				    s.rel_sec, s.drx, s.dtx, s.meters, s.watts, s.pace_s, s.spm, s.hr,
				    s.max_stroke_dt_ds / 10u, s.max_stroke_dt_ds % 10u, s.q_drops, s.flags);
			if ((i + 1u) % 16u == 0u) {
				k_msleep(5);
			}
		}
		return 0;
	}

	bool only_b1 = false, only_b2 = false;
	uint32_t sid = 0u;
	if (strcmp(arg1, "b1") == 0 && arg2) {
		only_b1 = true;
		sid = (uint32_t)atoi(arg2);
	} else if (strcmp(arg1, "b2") == 0 && arg2) {
		only_b2 = true;
		sid = (uint32_t)atoi(arg2);
	} else {
		sid = (uint32_t)atoi(arg1);
	}
	if (sid == 0u) {
		shell_print(sh, "Invalid session ID");
		return -EINVAL;
	}

	k_mutex_lock(&flash_mutex, K_FOREVER);
	bool ok = false;
	if (!only_b1) {
		ok = find_and_dump_ring_locked(sh, &b2_ring, sid);
	}
	if (!ok && !only_b2) {
		ok = find_and_dump_ring_locked(sh, &b1_ring, sid);
	}
	k_mutex_unlock(&flash_mutex);

	if (!ok) {
		shell_print(sh, "Session #%u not found (run 'pf log list')", sid);
		return -ENOENT;
	}
	return 0;
}

#endif /* CONFIG_PF550_LOG_PROFILE_COACH */

int flight_log_shell_flush(const struct shell *sh)
{
	snapshot_and_queue_session(3u, k_uptime_get_32(), 0u);
	shell_print(sh, "Scheduled immediate flush to Flash (check 'pf log stat' in 1s)");
	return 0;
}

static int erase_entire_part_locked(uint8_t part_id, uint8_t num_pages)
{
	const struct flash_area *fa = NULL;
	int err = flash_area_open(part_id, &fa);
	if (err) {
		return err;
	}
	for (uint8_t p = 0; p < num_pages; p++) {
		err = flash_area_erase(fa, (off_t)p * FL_PAGE_SIZE, FL_PAGE_SIZE);
		if (err) {
			break;
		}
	}
	flash_area_close(fa);
	return err;
}

int flight_log_shell_clear(const struct shell *sh, const char *target)
{
	if (!target) {
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
		shell_print(sh, "Usage: pf log clear <all|events|coach>");
#else
		shell_print(sh, "Usage: pf log clear <all|events|normal|fault>");
#endif
		return -EINVAL;
	}
	bool do_ev = (strcmp(target, "all") == 0 || strcmp(target, "events") == 0);
	bool do_b1 = (strcmp(target, "all") == 0 || strcmp(target, "normal") == 0 || strcmp(target, "coach") == 0);
	bool do_b2 = (strcmp(target, "all") == 0 || strcmp(target, "fault") == 0 || strcmp(target, "coach") == 0);
	if (!do_ev && !do_b1 && !do_b2) {
		shell_print(sh, "Usage: pf log clear <all|events|coach|normal|fault>");
		return -EINVAL;
	}

	k_mutex_lock(&flash_mutex, K_FOREVER);
	if (do_ev) {
		k_spinlock_key_t key = k_spin_lock(&ram_lock);
		ev_stage_len = 0u;
		ev_stage_drops = 0u;
		k_spin_unlock(&ram_lock, key);
		(void)erase_entire_part_locked(FIXED_PARTITION_ID(storage_partition), FL_EV_PAGES);
		const struct flash_area *fa = NULL;
		if (flash_area_open(FIXED_PARTITION_ID(storage_partition), &fa) == 0) {
			(void)ev_open_page_locked(fa, 0u, 1u);
			flash_area_close(fa);
		}
		shell_print(sh, "Cleared A-zone (28 KB events)");
	}
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	if (do_b1 || do_b2) {
		(void)erase_entire_part_locked(FIXED_PARTITION_ID(flight_norm_partition), FL_B1_PAGES);
		(void)erase_entire_part_locked(FIXED_PARTITION_ID(flight_fault_partition), FL_B2_PAGES);
		coach_ring.next_page = 0u;
		coach_ring.last_sess_id = 0u;
		shell_print(sh, "Cleared B-zone (128 KB COACH stroke blackbox)");
	}
#else
	if (do_b1) {
		(void)erase_entire_part_locked(b1_ring.part_id, b1_ring.num_pages);
		b1_ring.next_page = 0u;
		b1_ring.last_sess_id = 0u;
		shell_print(sh, "Cleared B1-zone (80 KB normal ring)");
	}
	if (do_b2) {
		(void)erase_entire_part_locked(b2_ring.part_id, b2_ring.num_pages);
		b2_ring.next_page = 0u;
		b2_ring.last_sess_id = 0u;
		shell_print(sh, "Cleared B2-zone (48 KB fault vault)");
	}
#endif
	k_mutex_unlock(&flash_mutex);
	return 0;
}

#endif /* CONFIG_SHELL */

/* ---------- Thread-Safe Helpers for BLE Sync Service (src/ble_sync.c) ---------- */
bool flight_log_is_flushing(void)
{
	return atomic_get(&flush_in_progress) != 0 || atomic_get(&pending_flush_session) != 0;
}

bool flight_log_is_active(void)
{
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	bool act = live.active;
	k_spin_unlock(&ram_lock, key);
	return act;
}

int flight_log_set_clock(uint32_t unix_s, int8_t tz_qhr)
{
	if (unix_s < FL_EPOCH_MIN || unix_s > 4102444800u || tz_qhr < -48 || tz_qhr > 56) {
		return -EINVAL;
	}
	int64_t up_s = k_uptime_get() / 1000;
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	g_boot_epoch_s = (int64_t)unix_s - up_s;
	g_tz_qhr = tz_qhr;
	g_clock_trusted = true;
	if (g_first_sync_epoch_s == 0u) {
		g_first_sync_epoch_s = unix_s;
	}
	if (unix_s > g_max_known_epoch_s) {
		g_max_known_epoch_s = unix_s;
	}
	/* Upgrade currently running unsynced, unchecked, or P2 rower-clock live session in place */
	if (live.active && (live.start_time < FL_EPOCH_MIN || live.tz_qhr == FL_TZ_UNCHECKED ||
			    live.tz_qhr == FL_TZ_ROWER)) {
		live.start_time = (uint32_t)(g_boot_epoch_s + (int64_t)live.start_uptime_s);
		live.tz_qhr = tz_qhr;
	}
	k_spin_unlock(&ram_lock, key);
	return 0;
}

int flight_log_set_clock_from_rower(uint32_t unix_s)
{
	if (unix_s < FL_EPOCH_MIN || unix_s > 4102444800u) {
		return -EINVAL;
	}
	int64_t up_s = k_uptime_get() / 1000;
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	if (g_clock_trusted) {
		k_spin_unlock(&ram_lock, key);
		return 0;
	}
	bool sane = (g_max_known_epoch_s == 0u) ||
		    (unix_s >= g_max_known_epoch_s &&
		     (unix_s - g_max_known_epoch_s) <= FL_MAX_FORWARD_JUMP_S);
	int8_t new_tz = sane ? FL_TZ_ROWER : FL_TZ_UNCHECKED;
	g_rower_boot_epoch_s = (int64_t)unix_s - up_s;
	g_boot_epoch_s = g_rower_boot_epoch_s;
	g_tz_qhr = new_tz;
	if (live.active && (live.start_time < FL_EPOCH_MIN || live.tz_qhr == FL_TZ_UNCHECKED ||
			    live.tz_qhr == FL_TZ_ROWER)) {
		live.start_time = (uint32_t)(g_boot_epoch_s + (int64_t)live.start_uptime_s);
		live.tz_qhr = new_tz;
	}
	k_spin_unlock(&ram_lock, key);
	return 0;
}

bool flight_log_get_clock(uint32_t *epoch_out, int8_t *tz_out)
{
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	int64_t be = g_boot_epoch_s;
	int8_t  tz = g_tz_qhr;
	k_spin_unlock(&ram_lock, key);
	if (be <= 0 || tz == FL_TZ_UNCHECKED) {
		if (epoch_out) {
			*epoch_out = 0u;
		}
		if (tz_out) {
			*tz_out = tz;
		}
		return false;
	}
	if (epoch_out) {
		*epoch_out = (uint32_t)(be + (k_uptime_get() / 1000));
	}
	if (tz_out) {
		*tz_out = (tz == FL_TZ_ROWER) ? 32 : tz;
	}
	return true;
}

void flight_log_get_cfg(struct fl_persisted_cfg *out)
{
	if (!out) {
		return;
	}
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	*out = g_persisted_cfg;
	k_spin_unlock(&ram_lock, key);
}

int flight_log_save_cfg(const struct fl_persisted_cfg *cfg)
{
	if (!flight_log_cfg_validate(cfg)) {
		return -EINVAL;
	}
	struct fl_persisted_cfg prev;
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	prev = g_persisted_cfg;
	g_persisted_cfg = *cfg;
	k_spin_unlock(&ram_lock, key);

	if (prev.idle_timeout_s != cfg->idle_timeout_s ||
	    prev.led_dim != cfg->led_dim ||
	    prev.sync_idle_s != cfg->sync_idle_s ||
	    prev.ant_dev_num != cfg->ant_dev_num ||
	    prev.out_enable_mask != cfg->out_enable_mask ||
	    prev.rx_mode != cfg->rx_mode) {
		flight_log_event(FL_EV_INF, "CFG idle=%u dim=%u sync=%u ant=%u mask=%u rxm=%u",
				 cfg->idle_timeout_s, cfg->led_dim, cfg->sync_idle_s,
				 cfg->ant_dev_num, cfg->out_enable_mask, cfg->rx_mode);
	}
	if (strcmp(prev.rx_name, cfg->rx_name) != 0) {
		flight_log_event(FL_EV_INF, "CFG_RX %s", cfg->rx_name);
	}
	if (strcmp(prev.pf550_name, cfg->pf550_name) != 0) {
		flight_log_event(FL_EV_INF, "CFG_PF %s", cfg->pf550_name);
	}
	if (strcmp(prev.pm5_name, cfg->pm5_name) != 0) {
		flight_log_event(FL_EV_INF, "CFG_PM5 %s", cfg->pm5_name);
	}
	if (strcmp(prev.ftms_name, cfg->ftms_name) != 0) {
		flight_log_event(FL_EV_INF, "CFG_FTMS %s", cfg->ftms_name);
	}
	flight_log_request_flush(false, 200u);
	return 0;
}

int flight_log_reset_cfg(void)
{
	struct fl_persisted_cfg def;
	flight_log_cfg_set_defaults(&def);
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	g_persisted_cfg = def;
	k_spin_unlock(&ram_lock, key);

	flight_log_event(FL_EV_WRN, "CFG_RESET");
	flight_log_request_flush(false, 200u);
	return 0;
}

int flight_log_sync_format_stat_json(char *buf, size_t len)
{
	if (!buf || len < 128u) {
		return -EINVAL;
	}
	k_mutex_lock(&flash_mutex, K_FOREVER);
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	uint32_t c_cnt = 0, c_pg = 0;
	count_coach_sessions_locked(&c_cnt, &c_pg);
#else
	uint32_t b1_cnt = 0, b1_pg = 0, b2_cnt = 0, b2_pg = 0;
	count_ring_sessions_locked(&b1_ring, &b1_cnt, &b1_pg);
	count_ring_sessions_locked(&b2_ring, &b2_cnt, &b2_pg);
#endif
	k_mutex_unlock(&flash_mutex);

	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	bool act = live.active;
	uint16_t cnt = live.count;
	uint16_t fmask = live.fault_mask;
	uint16_t ev_q = ev_stage_len;
	uint32_t ev_d = ev_stage_drops;
	bool clk_ok = (g_boot_epoch_s > 0 && g_tz_qhr != FL_TZ_UNCHECKED);
	bool clk_trusted = g_clock_trusted;
	uint32_t clk_first_ep = g_first_sync_epoch_s;
	k_spin_unlock(&ram_lock, key);

#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	int n = snprintk(buf, len,
			 "{\"boot\":%u,\"next_sid\":%u,\"reset_cause\":%u,\"clock_synced\":%s,"
			 "\"clock_trusted\":%s,\"clock_first_sync\":%u,"
			 "\"a_zone\":{\"pg\":%u,\"total_pg\":%u,\"off\":%u,\"stage_b\":%u,\"drops\":%u},"
			 "\"b_zone\":{\"mode\":\"COACH\",\"sessions\":%u,\"pg\":%u,\"total_pg\":%u},"
			 "\"ram\":{\"active\":%s,\"cnt\":%u,\"max\":%u,\"fmask\":%u}}\n",
			 cur_boot_seq, next_session_id, boot_reset_cause, clk_ok ? "true" : "false",
			 clk_trusted ? "true" : "false", clk_first_ep,
			 ev_cur_page, FL_EV_PAGES, ev_cur_off, ev_q, ev_d,
			 c_cnt, c_pg, FL_COACH_PAGES,
			 act ? "true" : "false", cnt, FL_COACH_MAX_STROKES, fmask);
#else
	int n = snprintk(buf, len,
			 "{\"boot\":%u,\"next_sid\":%u,\"reset_cause\":%u,\"clock_synced\":%s,"
			 "\"clock_trusted\":%s,\"clock_first_sync\":%u,"
			 "\"a_zone\":{\"pg\":%u,\"total_pg\":%u,\"off\":%u,\"stage_b\":%u,\"drops\":%u},"
			 "\"b_zone\":{\"mode\":\"DEBUG\",\"b1_sess\":%u,\"b1_pg\":%u,\"b1_total\":%u,"
			 "\"b2_sess\":%u,\"b2_pg\":%u,\"b2_total\":%u},"
			 "\"ram\":{\"active\":%s,\"cnt\":%u,\"max\":%u,\"fmask\":%u}}\n",
			 cur_boot_seq, next_session_id, boot_reset_cause, clk_ok ? "true" : "false",
			 clk_trusted ? "true" : "false", clk_first_ep,
			 ev_cur_page, FL_EV_PAGES, ev_cur_off, ev_q, ev_d,
			 b1_cnt, b1_pg, FL_B1_PAGES, b2_cnt, b2_pg, FL_B2_PAGES,
			 act ? "true" : "false", cnt, FL_MAX_RAM_SAMPLES, fmask);
#endif
	if (n < 0) {
		return -EIO;
	}
	return ((size_t)n >= len) ? (int)(len - 1u) : n;
}

int flight_log_sync_iter_list_json(bool (*cb)(const char *chunk, void *ctx), void *ctx)
{
	if (!cb) {
		return -EINVAL;
	}
	char line[220];
	bool cont = true;

	k_mutex_lock(&flash_mutex, K_FOREVER);
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	struct coach_fa cf;
	if (coach_fa_open(&cf) != 0) {
		k_mutex_unlock(&flash_mutex);
		return -EIO;
	}
	size_t cnt = 0;
	uint32_t used_pgs = 0;
	for (uint8_t p = 0; p < FL_COACH_PAGES && cnt < ARRAY_SIZE(list_items_buf); p++) {
		struct fl_sess_hdr h;
		if (coach_verify_session(&cf, p, &h)) {
			list_items_buf[cnt].h = h;
			list_items_buf[cnt].pg = p;
			used_pgs += coach_pages_needed(h.sample_count);
			++cnt;
		}
	}
	coach_fa_close(&cf);
	for (size_t i = 0; i < cnt; i++) {
		for (size_t j = i + 1; j < cnt; j++) {
			if (list_items_buf[j].h.session_id < list_items_buf[i].h.session_id) {
				struct fl_sess_hdr th = list_items_buf[i].h;
				uint8_t tp = list_items_buf[i].pg;
				list_items_buf[i] = list_items_buf[j];
				list_items_buf[j].h = th;
				list_items_buf[j].pg = tp;
			}
		}
	}
	snprintk(line, sizeof(line),
		 "{\"mode\":\"COACH\",\"used_pg\":%u,\"total_pg\":%u,\"sessions\":[",
		 used_pgs, FL_COACH_PAGES);
	cont = cb(line, ctx);
	for (size_t i = 0; cont && i < cnt; i++) {
		const struct fl_sess_hdr *h = &list_items_buf[i].h;
		int8_t tz = -128;
		uint32_t ts = resolve_hdr_epoch(h, &tz);
		snprintk(line, sizeof(line),
			 "%s{\"id\":%u,\"boot\":%u,\"ts\":%u,\"tz\":%d,\"dur\":%u,\"m\":%u,"
			 "\"w\":%u,\"hr_a\":%u,\"hr_m\":%u,\"drag\":%u,\"strokes\":%u,"
			 "\"pgs\":%u,\"gap\":%u,\"interp\":%u,\"drops\":%u,\"fmask\":%u}",
			 i ? "," : "",
			 h->session_id, h->boot_seq, ts, (int)tz, h->duration_s, h->meters,
			 h->avg_watts, h->avg_hr, h->max_hr, h->avg_drag, h->sample_count,
			 coach_pages_needed(h->sample_count), h->gap_strokes, h->interp_points,
			 (unsigned)(h->row_drops + h->aux_drops), h->fault_mask);
		cont = cb(line, ctx);
	}
	if (cont) {
		cont = cb("]}\n", ctx);
	}
#else
	size_t cnt = 0;
	uint32_t used_pgs = 0;
	const struct fl_ring_state *rings[2] = { &b2_ring, &b1_ring };
	for (int ri = 0; ri < 2; ri++) {
		const struct fl_ring_state *r = rings[ri];
		const struct flash_area *fa = NULL;
		if (flash_area_open(r->part_id, &fa) != 0) {
			continue;
		}
		for (uint8_t p = 0; p < r->num_pages && cnt < ARRAY_SIZE(list_items_buf); p++) {
			struct fl_sess_hdr h;
			if (ring_verify_session(fa, r->num_pages, p, &h)) {
				/* Deduplicate sessions stored in both B1 and B2 */
				bool dup = false;
				for (size_t k = 0; k < cnt; k++) {
					if (list_items_buf[k].h.session_id == h.session_id) {
						dup = true;
						break;
					}
				}
				if (!dup) {
					list_items_buf[cnt].h = h;
					list_items_buf[cnt].pg = p;
					used_pgs += sess_pages_needed(h.sample_count);
					++cnt;
				}
			}
		}
		flash_area_close(fa);
	}
	for (size_t i = 0; i < cnt; i++) {
		for (size_t j = i + 1; j < cnt; j++) {
			if (list_items_buf[j].h.session_id < list_items_buf[i].h.session_id) {
				struct fl_sess_hdr th = list_items_buf[i].h;
				uint8_t tp = list_items_buf[i].pg;
				list_items_buf[i] = list_items_buf[j];
				list_items_buf[j].h = th;
				list_items_buf[j].pg = tp;
			}
		}
	}
	snprintk(line, sizeof(line),
		 "{\"mode\":\"DEBUG\",\"used_pg\":%u,\"total_pg\":%u,\"sessions\":[",
		 used_pgs, FL_B1_PAGES + FL_B2_PAGES);
	cont = cb(line, ctx);
	for (size_t i = 0; cont && i < cnt; i++) {
		const struct fl_sess_hdr *h = &list_items_buf[i].h;
		int8_t tz = -128;
		uint32_t ts = resolve_hdr_epoch(h, &tz);
		snprintk(line, sizeof(line),
			 "%s{\"id\":%u,\"boot\":%u,\"ts\":%u,\"tz\":%d,\"dur\":%u,\"m\":%u,"
			 "\"w\":%u,\"hr_a\":%u,\"hr_m\":%u,\"drag\":0,\"strokes\":%u,"
			 "\"pgs\":%u,\"gap\":0,\"interp\":0,\"drops\":%u,\"fmask\":%u}",
			 i ? "," : "",
			 h->session_id, h->boot_seq, ts, (int)tz, h->duration_s, h->meters,
			 h->avg_watts, h->avg_hr, h->max_hr, h->sample_count,
			 sess_pages_needed(h->sample_count),
			 (unsigned)(h->row_drops + h->aux_drops), h->fault_mask);
		cont = cb(line, ctx);
	}
	if (cont) {
		cont = cb("]}\n", ctx);
	}
#endif
	k_mutex_unlock(&flash_mutex);
	return cont ? 0 : -ECANCELED;
}

int flight_log_sync_iter_events(size_t max_count,
				bool (*cb)(const char *line, void *ctx), void *ctx)
{
	static const char *const lvl_tag[] = { "INF", "WRN", "ERR", "FLT" };
	if (!cb) {
		return -EINVAL;
	}

	k_mutex_lock(&flash_mutex, K_FOREVER);
	ev_flush_stage_locked();

	const struct flash_area *fa = NULL;
	if (flash_area_open(FIXED_PARTITION_ID(storage_partition), &fa) != 0) {
		k_mutex_unlock(&flash_mutex);
		return -EIO;
	}

	struct {
		uint8_t  page;
		uint32_t seq;
		uint32_t boot;
	} order[FL_EV_PAGES];
	size_t n_valid = 0;

	for (uint8_t p = 0; p < FL_EV_PAGES; p++) {
		struct fl_ev_page_hdr hdr;
		if (flash_area_read(fa, (off_t)p * FL_PAGE_SIZE, &hdr, sizeof(hdr)) == 0 &&
		    hdr.magic == FL_EV_PAGE_MAGIC && hdr.page_seq != 0xFFFFFFFFu) {
			order[n_valid].page = p;
			order[n_valid].seq = hdr.page_seq;
			order[n_valid].boot = hdr.boot_seq;
			++n_valid;
		}
	}
	for (size_t i = 0; i < n_valid; i++) {
		for (size_t j = i + 1; j < n_valid; j++) {
			if (order[j].seq < order[i].seq) {
				__typeof__(order[0]) tmp = order[i];
				order[i] = order[j];
				order[j] = tmp;
			}
		}
	}

	size_t total_recs = 0;
	for (size_t idx = 0; idx < n_valid; idx++) {
		off_t base = (off_t)order[idx].page * FL_PAGE_SIZE;
		uint32_t off = sizeof(struct fl_ev_page_hdr);
		while (off + sizeof(struct fl_ev_rec_hdr) <= FL_PAGE_SIZE) {
			struct fl_ev_rec_hdr rh;
			if (flash_area_read(fa, base + off, &rh, sizeof(rh)) != 0 ||
			    rh.magic != FL_EV_REC_MAGIC || rh.text_len == 0u || rh.text_len > FL_EV_MAX_TEXT) {
				break;
			}
			uint32_t rsz = sizeof(rh) + align4(rh.text_len);
			if (off + rsz > FL_PAGE_SIZE) {
				break;
			}
			++total_recs;
			off += rsz;
		}
	}

	size_t skip = (max_count > 0 && total_recs > max_count) ? (total_recs - max_count) : 0;
	char line[160];
	snprintk(line, sizeof(line), "=== A-Zone Event Journal (pages=%u, showing %u/%u) ===\n",
		 (unsigned)n_valid, (unsigned)(total_recs - skip), (unsigned)total_recs);
	bool cont = cb(line, ctx);

	size_t seen = 0;
	uint32_t disp_boot = (n_valid > 0) ? order[0].boot : 1u;
	for (size_t idx = 0; cont && idx < n_valid; idx++) {
		off_t base = (off_t)order[idx].page * FL_PAGE_SIZE;
		uint32_t off = sizeof(struct fl_ev_page_hdr);
		if (order[idx].boot > disp_boot) {
			disp_boot = order[idx].boot;
		}
		while (cont && off + sizeof(struct fl_ev_rec_hdr) <= FL_PAGE_SIZE) {
			struct fl_ev_rec_hdr rh;
			if (flash_area_read(fa, base + off, &rh, sizeof(rh)) != 0 ||
			    rh.magic != FL_EV_REC_MAGIC || rh.text_len == 0u || rh.text_len > FL_EV_MAX_TEXT) {
				break;
			}
			uint32_t rsz = sizeof(rh) + align4(rh.text_len);
			if (off + rsz > FL_PAGE_SIZE) {
				break;
			}
			char txt[FL_EV_MAX_TEXT + 1];
			if (flash_area_read(fa, base + off + sizeof(rh), txt, rh.text_len) == 0) {
				txt[rh.text_len] = '\0';
				if (calc_ev_rec_crc(&rh, (const uint8_t *)txt) == rh.crc32) {
					uint32_t b = parse_boot_num_from_text(txt, rh.text_len);
					if (b > 0u) {
						disp_boot = b;
					}
					if (seen >= skip) {
						uint32_t s = rh.uptime_ms / 1000u;
						uint32_t ms = rh.uptime_ms % 1000u;
						snprintk(line, sizeof(line), "[B%03u %05u.%03us] <%s> %s\n",
							 disp_boot, s, ms, lvl_tag[rh.level & 3u], txt);
						cont = cb(line, ctx);
					}
				}
			}
			++seen;
			off += rsz;
		}
	}

	flash_area_close(fa);
	k_mutex_unlock(&flash_mutex);
	return cont ? 0 : -ECANCELED;
}

int flight_log_sync_find_session(uint32_t session_id, struct fl_sync_sess_info *out)
{
	if (!out || session_id == 0u) {
		return -EINVAL;
	}
	memset(out, 0, sizeof(*out));
	k_mutex_lock(&flash_mutex, K_FOREVER);
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	struct coach_fa cf;
	if (coach_fa_open(&cf) != 0) {
		k_mutex_unlock(&flash_mutex);
		return -EIO;
	}
	int err = -ENOENT;
	for (uint8_t p = 0; p < FL_COACH_PAGES; p++) {
		struct fl_sess_hdr h;
		if (coach_verify_session(&cf, p, &h) && h.session_id == session_id) {
			int8_t tz = -128;
			uint32_t ts = resolve_hdr_epoch(&h, &tz);
			if (ts >= FL_EPOCH_MIN) {
				h.start_time = ts;
				h.tz_qhr = tz;
			}
			memcpy(out->hdr_raw, &h, sizeof(h));
			out->is_coach = 1u;
			out->ring_id = 0u;
			out->start_pg = p;
			out->rec_size = sizeof(struct fl_coach_stroke);
			out->rec_count = h.sample_count;
			err = 0;
			break;
		}
	}
	coach_fa_close(&cf);
#else
	int err = -ENOENT;
	const struct fl_ring_state *rings[2] = { &b2_ring, &b1_ring };
	for (int ri = 0; ri < 2 && err != 0; ri++) {
		const struct fl_ring_state *r = rings[ri];
		const struct flash_area *fa = NULL;
		if (flash_area_open(r->part_id, &fa) != 0) {
			continue;
		}
		for (uint8_t p = 0; p < r->num_pages; p++) {
			struct fl_sess_hdr h;
			if (ring_verify_session(fa, r->num_pages, p, &h) && h.session_id == session_id) {
				int8_t tz = -128;
				uint32_t ts = resolve_hdr_epoch(&h, &tz);
				if (ts >= FL_EPOCH_MIN) {
					h.start_time = ts;
					h.tz_qhr = tz;
				}
				memcpy(out->hdr_raw, &h, sizeof(h));
				out->is_coach = 0u;
				out->ring_id = (uint8_t)(ri == 0 ? 1u : 0u); /* 1=B2, 0=B1 */
				out->start_pg = p;
				out->rec_size = sizeof(struct fl_sample);
				out->rec_count = h.sample_count;
				err = 0;
				break;
			}
		}
		flash_area_close(fa);
	}
#endif
	k_mutex_unlock(&flash_mutex);
	return err;
}

int flight_log_sync_read_records(const struct fl_sync_sess_info *info,
				 uint16_t start_idx, uint16_t count, void *dst)
{
	if (!info || !dst || start_idx + count > info->rec_count) {
		return -EINVAL;
	}
	uint32_t byte_pos = sizeof(struct fl_sess_hdr) + (uint32_t)start_idx * info->rec_size;
	uint32_t total = (uint32_t)count * info->rec_size;
	uint8_t *out_p = (uint8_t *)dst;

	k_mutex_lock(&flash_mutex, K_FOREVER);
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	struct coach_fa cf;
	int err = coach_fa_open(&cf);
	if (err) {
		k_mutex_unlock(&flash_mutex);
		return err;
	}
	uint8_t cur_pg = (uint8_t)((info->start_pg + byte_pos / FL_PAGE_SIZE) % FL_COACH_PAGES);
	uint32_t pg_off = byte_pos % FL_PAGE_SIZE;
	while (total > 0u) {
		uint32_t take = FL_PAGE_SIZE - pg_off;
		if (take > total) {
			take = total;
		}
		err = coach_fa_read(&cf, cur_pg, pg_off, out_p, take);
		if (err) {
			break;
		}
		out_p += take;
		total -= take;
		pg_off += take;
		if (pg_off >= FL_PAGE_SIZE) {
			pg_off = 0u;
			cur_pg = (uint8_t)((cur_pg + 1u) % FL_COACH_PAGES);
		}
	}
	coach_fa_close(&cf);
#else
	const struct fl_ring_state *r = (info->ring_id == 1u) ? &b2_ring : &b1_ring;
	const struct flash_area *fa = NULL;
	int err = flash_area_open(r->part_id, &fa);
	if (err) {
		k_mutex_unlock(&flash_mutex);
		return err;
	}
	uint8_t cur_pg = (uint8_t)((info->start_pg + byte_pos / FL_PAGE_SIZE) % r->num_pages);
	uint32_t pg_off = byte_pos % FL_PAGE_SIZE;
	while (total > 0u) {
		uint32_t take = FL_PAGE_SIZE - pg_off;
		if (take > total) {
			take = total;
		}
		err = flash_area_read(fa, (off_t)cur_pg * FL_PAGE_SIZE + pg_off, out_p, take);
		if (err) {
			break;
		}
		out_p += take;
		total -= take;
		pg_off += take;
		if (pg_off >= FL_PAGE_SIZE) {
			pg_off = 0u;
			cur_pg = (uint8_t)((cur_pg + 1u) % r->num_pages);
		}
	}
	flash_area_close(fa);
#endif
	k_mutex_unlock(&flash_mutex);
	return err;
}

int flight_log_sync_flush_now(char *json_out, size_t len)
{
	uint32_t now = k_uptime_get_32();
	k_spinlock_key_t key = k_spin_lock(&ram_lock);
	bool act = live.active;
	uint16_t cnt = live.count;
	uint32_t idle_ms = live.last_act_ms ? (now - live.last_act_ms) : 0u;
	k_spin_unlock(&ram_lock, key);

	/* Refuse if user is actively pulling strokes (recent activity < 6s) */
	if (act && idle_ms < 6000u) {
		if (json_out && len) {
			snprintk(json_out, len, "{\"ok\":false,\"err\":\"rowing_active\"}\n");
		}
		return -EBUSY;
	}
	if (!act || cnt == 0u) {
		flight_log_request_flush(false, 0u);
		if (json_out && len) {
			snprintk(json_out, len, "{\"ok\":true,\"flushed\":false,\"msg\":\"ram_empty\"}\n");
		}
		return 0;
	}

	uint32_t before_sid = next_session_id;
	snapshot_and_queue_session(3u, now, 0u);

	uint32_t waited = 0u;
	while (flight_log_is_flushing() && waited < 8000u) {
		k_msleep(20);
		waited += 20u;
	}
	bool saved = (next_session_id > before_sid);
	if (json_out && len) {
		if (saved) {
			snprintk(json_out, len,
				 "{\"ok\":true,\"flushed\":true,\"sid\":%u,\"records\":%u}\n",
				 before_sid, cnt);
		} else {
			snprintk(json_out, len,
				 "{\"ok\":true,\"flushed\":false,\"msg\":\"below_threshold\"}\n");
		}
	}
	return 0;
}

int flight_log_sync_clear(const char *target, char *json_out, size_t len)
{
	if (!target) {
		return -EINVAL;
	}
	/* Safety invariant: never erase internal Flash while actively rowing */
	k_spinlock_key_t akey = k_spin_lock(&ram_lock);
	bool active_now = live.active;
	k_spin_unlock(&ram_lock, akey);
	if (active_now) {
		if (json_out && len) {
			snprintk(json_out, len, "{\"ok\":false,\"err\":\"rowing_active\"}\n");
		}
		return -EBUSY;
	}

	bool do_ev = (strcmp(target, "all") == 0 || strcmp(target, "events") == 0);
	bool do_b1 = (strcmp(target, "all") == 0 || strcmp(target, "normal") == 0 || strcmp(target, "coach") == 0);
	bool do_b2 = (strcmp(target, "all") == 0 || strcmp(target, "fault") == 0 || strcmp(target, "coach") == 0);
	if (!do_ev && !do_b1 && !do_b2) {
		if (json_out && len) {
			snprintk(json_out, len, "{\"ok\":false,\"err\":\"invalid_target\"}\n");
		}
		return -EINVAL;
	}
	k_mutex_lock(&flash_mutex, K_FOREVER);
	if (do_ev) {
		k_spinlock_key_t key = k_spin_lock(&ram_lock);
		ev_stage_len = 0u;
		ev_stage_drops = 0u;
		/* Reset persisted runtime CFG to defaults when clearing A-zone */
		flight_log_cfg_set_defaults(&g_persisted_cfg);
		k_spin_unlock(&ram_lock, key);
		(void)erase_entire_part_locked(FIXED_PARTITION_ID(storage_partition), FL_EV_PAGES);
		const struct flash_area *fa = NULL;
		if (flash_area_open(FIXED_PARTITION_ID(storage_partition), &fa) == 0) {
			g_cfg_replaying = true;
			(void)ev_open_page_locked(fa, 0u, 1u);
			g_cfg_replaying = false;
			flash_area_close(fa);
		}
	}
#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
	if (do_b1 || do_b2) {
		(void)erase_entire_part_locked(FIXED_PARTITION_ID(flight_norm_partition), FL_B1_PAGES);
		(void)erase_entire_part_locked(FIXED_PARTITION_ID(flight_fault_partition), FL_B2_PAGES);
		coach_ring.next_page = 0u;
		coach_ring.last_sess_id = 0u;
	}
#else
	if (do_b1) {
		(void)erase_entire_part_locked(b1_ring.part_id, b1_ring.num_pages);
		b1_ring.next_page = 0u;
		b1_ring.last_sess_id = 0u;
	}
	if (do_b2) {
		(void)erase_entire_part_locked(b2_ring.part_id, b2_ring.num_pages);
		b2_ring.next_page = 0u;
		b2_ring.last_sess_id = 0u;
	}
#endif
	k_mutex_unlock(&flash_mutex);
	if (json_out && len) {
		snprintk(json_out, len, "{\"ok\":true,\"cleared\":\"%s\"}\n", target);
	}
	return 0;
}
