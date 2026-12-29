#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gatt.h>
#if IS_ENABLED(CONFIG_SHELL)
#include <zephyr/shell/shell.h>
#endif
#if IS_ENABLED(CONFIG_WATCHDOG)
#include <zephyr/drivers/watchdog.h>
#endif
#if IS_ENABLED(CONFIG_HWINFO)
#include <zephyr/drivers/hwinfo.h>
#endif
#if IS_ENABLED(CONFIG_GPIO)
#include <zephyr/drivers/gpio.h>
#endif
#include <zephyr/sys/reboot.h>
#include <hal/nrf_power.h>

#include "app_config.h"
#include "pf550_ver_info.h"
#include "dual_adv.h"
#include "pf550_service.h"
#include "pm5_service.h"
#include "ftms_service.h"
#include "rower_central.h"
#include "ant_fec.h"
#include "status_led.h"
#include "flight_log.h"
#include "ble_sync.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

#define ROWER_GRACE_MS            10000u
#define ROWER_GRACE_RECONN_MAX_MS 25000u
#define ROWER_SILENCE_MS          12000u
#define GLOBAL_STOP_DEDUP_MS       2500u

/* Incoming 0x2AD1 frame queue (from real rower or runtime simulator) */
K_MSGQ_DEFINE(row_frame_q, sizeof(struct row_frame), 48, 4);

/*
 * Deferred auxiliary rower-to-Chuandao queue (2AD9/FD09/FEC2/FEC3/FEC4/BAT/Chuandao STOP).
 * CRITICAL: Never call bt_gatt_notify()/bt_gatt_indicate() from inside Zephyr BT RX
 * callbacks, or ATT/ACL TX pool exhaustion permanently self-deadlocks bt_rx_wq!
 */
enum aux_frame_kind {
	AUX_KIND_2AD9 = 0,
	AUX_KIND_FD09,
	AUX_KIND_FEC2,
	AUX_KIND_FEC3,
	AUX_KIND_FEC4,
	AUX_KIND_BATTERY,
	AUX_KIND_CHUANDAO_STOP,
};

struct aux_frame {
	uint8_t kind;
	uint8_t len;
	uint8_t data[64];
};

K_MSGQ_DEFINE(aux_frame_q, sizeof(struct aux_frame), 64, 4);

static volatile uint32_t last_rx_ms;
static uint32_t last_global_stop_ms;
static volatile uint32_t rx_frames_total;
static uint32_t tx_pf550_ok;
static volatile uint32_t row_drops;
static volatile uint32_t aux_drops;
static uint8_t  rower_battery_pct = 0xFF;

#define ROWER_HR_TIMEOUT_MS 10000u
static uint8_t  rower_hr_bpm;
static uint32_t rower_hr_ms;

/* One-shot per-connection protocol probes (checks if 0x0180 / FEC3 / FEC4 / 0x00FE carry 1Hz HR) */
static bool     logged_0180_sample;
static bool     logged_00fe_ext;
static uint8_t  logged_fec3_cnt;
static uint8_t  logged_fec4_cnt;

/* Lightweight force-curve diagnostic tap (active only when `pf curve on`) */
#define FC_POS_MAX 80u
static uint16_t diag_last_pos;
static uint8_t  diag_last_spm;
static uint16_t diag_last_watts;
static uint16_t diag_last_pace;
static uint16_t diag_last_drag;
static uint16_t diag_last_strokes;
static uint32_t diag_last_meters;
static uint32_t fc_drive_t0_ms;
static uint16_t fc_pos_dt[FC_POS_MAX];
static uint16_t fc_pos_val[FC_POS_MAX];
static uint8_t  fc_pos_cnt;
static bool     fc_in_drive;

/* Cached active console workout START frame (replayed once to late-joining Chuandao) */
static uint8_t  active_start_frame[16];
static uint8_t  active_start_len;
static bool     active_start_sent_to_pf550;
static uint32_t pf550_fec2_sub_ms;

/* Relay enable / 10s grace / 5-min no-stroke idle standby state */
static bool     relay_active;
static bool     grace_active;
static bool     idle_standby;
static uint32_t grace_start_ms;
static uint32_t boot_ms;
static uint32_t subscribed_at_ms;
static uint32_t last_activity_ms;
static uint32_t last_start_ms;
static bool     stop_since_act;
static uint32_t idle_timeout_ms = (uint32_t)CONFIG_PF550_IDLE_TIMEOUT_SEC * 1000u;
static bool     have_act_prev;
static uint16_t prev_act_strokes;
static uint32_t prev_act_meters;
static bool     fatal_fault;

/* Runtime simulator toggle (initialized from CONFIG_PF550_SIM_MODE, toggleable via `pf sim`) */
static bool     sim_enabled = IS_ENABLED(CONFIG_PF550_SIM_MODE);
static bool     sim_paused;
static uint16_t sim_strokes;
static uint32_t sim_meters;

enum stop_origin {
	STOP_ORIGIN_ROWER = 0,
	STOP_ORIGIN_CHUANDAO,
	STOP_ORIGIN_ERGDATA,
	STOP_ORIGIN_SHELL,
};

static inline bool is_start_frame(const uint8_t *p, uint16_t n)
{
	return n >= 10 && p[0] >= 0x20 && p[0] <= 0x2F && p[0] != 0x23 &&
	       (p[1] == 0x00 || p[1] == 0x0B) && p[2] == 0x00;
}

static inline bool is_stop_frame(const uint8_t *p, uint16_t n)
{
	/*
	 * PF-R550 workout state frames (11-12B): 0x20..0x2F <0x00|0x0B> <state> <ts4> ...
	 *   byte 1 = 0x0B (Chuandao App initiated) or 0x00 (console local initiated)
	 *   0x25 = Free Row, 0x21 = Target Distance (e.g. 200m/5000m), 0x22/0x24 = Time/Cal
	 *   state 0x02 = STOP. Exclude 0x23 (7B time-sync where p[2] is ts LSB).
	 */
	return n >= 10 && p[0] >= 0x20 && p[0] <= 0x2F && p[0] != 0x23 &&
	       (p[1] == 0x00 || p[1] == 0x0B) && p[2] == 0x02;
}

static void on_pf550_mtu_exchanged(struct bt_conn *conn, uint8_t err,
				   struct bt_gatt_exchange_params *params)
{
	ARG_UNUSED(params);
	LOG_INF("PF-R550 MTU exchange %s (mtu=%u)", err ? "failed" : "OK", bt_gatt_get_mtu(conn));
}

static struct bt_gatt_exchange_params pf550_mtu_params = {
	.func = on_pf550_mtu_exchanged,
};

/* ---------- 4-Way Synchronized STOP Coordinator ---------- */
static void trigger_global_stop(enum stop_origin origin, const uint8_t *stop_pkt, uint16_t stop_len)
{
	uint32_t now = k_uptime_get_32();
	if (last_global_stop_ms != 0 && (now - last_global_stop_ms) < GLOBAL_STOP_DEDUP_MS) {
		LOG_DBG("Global STOP deduped (origin=%d)", (int)origin);
		return;
	}
	last_global_stop_ms = now;
	stop_since_act = true;

	static const char *const names[] = { "ROWER", "CHUANDAO", "ERGDATA", "SHELL" };
	LOG_INF("=== GLOBAL 4-WAY SYNC STOP (origin=%s) ===", names[origin]);

	/* 1. Notify Physical Rower (when initiated by ErgData; Chuandao forwards directly) */
	if (origin == STOP_ORIGIN_ERGDATA && stop_pkt && stop_len > 0) {
#if IS_ENABLED(CONFIG_PF550_ENABLE_CENTRAL)
		if (rower_central_is_subscribed()) {
			(void)rower_central_write_fec1(stop_pkt, stop_len);
		}
#endif
	}

	/* 2. Notify Chuandao (when initiated by ErgData or Shell; Rower sends native FEC2) */
	if ((origin == STOP_ORIGIN_ERGDATA || origin == STOP_ORIGIN_SHELL) &&
	    stop_pkt && stop_len > 0) {
		struct bt_conn *pf_conn = dual_adv_ref_conn(BLE_ID_PF550);
		if (pf_conn) {
			(void)pf550_service_notify_fec2(pf_conn, stop_pkt, stop_len);
			bt_conn_unref(pf_conn);
		}
	}

	/* 3. Notify ErgData / PM5 (when initiated by Rower, Chuandao, or Shell) */
	if (origin != STOP_ORIGIN_ERGDATA) {
		pm5_service_on_global_stop(now);
	}

	/* 4. Notify Standard FTMS (Scheme B: follows global STOP; local FTMS actions stay local) */
	ftms_service_on_global_stop();

	/* 5. ANT+ FE-C is intentionally independent of global STOP (watch controls start/stop) */

	/* 6. Snapshot & safely flush onboard flight recorder session (delayed 2s after PM5 summary) */
	flight_log_on_workout_stop(names[origin], now);
}

/* ---------- BLE Peripheral & Central Callbacks ---------- */
static void on_dual_adv_conn(enum pf550_ble_id id, struct bt_conn *conn, bool connected)
{
	if (id == BLE_ID_PF550) {
		pf550_service_on_conn(connected);
		active_start_sent_to_pf550 = false;
		pf550_fec2_sub_ms = 0;
		if (connected && conn) {
			int err = bt_gatt_exchange_mtu(conn, &pf550_mtu_params);
			if (err) {
				LOG_WRN("PF-R550 bt_gatt_exchange_mtu err=%d", err);
			}
		}
	} else if (id == BLE_ID_PM5) {
		pm5_service_on_conn(conn, connected);
	} else if (id == BLE_ID_FTMS) {
		ftms_service_on_conn(conn, connected);
	} else if (id == BLE_ID_SYNC) {
		ble_sync_on_conn(conn, connected);
	}
}

static void enqueue_aux(enum aux_frame_kind kind, const uint8_t *data, uint16_t len)
{
	if (!data || len == 0 || len > sizeof(((struct aux_frame *)0)->data)) {
		return;
	}
	struct aux_frame af = {
		.kind = (uint8_t)kind,
		.len = (uint8_t)len,
	};
	memcpy(af.data, data, len);
	if (k_msgq_put(&aux_frame_q, &af, K_NO_WAIT) != 0) {
		++aux_drops;
	}
}

static void on_pf550_app_write(enum pf550_upstream_char ch, const uint8_t *data, uint16_t len)
{
	/* Full transparent bidirectional passthrough to physical PF-R550 console (queued via k_work) */
#if IS_ENABLED(CONFIG_PF550_ENABLE_CENTRAL)
	if (rower_central_is_subscribed()) {
		(void)rower_central_write(ch, data, len);
	}
#endif

	/* Defer global STOP fan-out to main thread (never notify peripherals from BT RX!) */
	if (ch == PF550_CHAR_FEC1 && is_stop_frame(data, len)) {
		enqueue_aux(AUX_KIND_CHUANDAO_STOP, data, len);
	}
}

static void on_rower_2ad1(const uint8_t *data, uint16_t len)
{
	if (len < 2 || len > PF550_MAX_ROW_FRAME_LEN) {
		return;
	}
	struct row_frame f = {
		.when_ms = k_uptime_get_32(),
		.len = (uint8_t)len,
	};
	memcpy(f.data, data, len);
	last_rx_ms = f.when_ms;
	++rx_frames_total;
	if (k_msgq_put(&row_frame_q, &f, K_NO_WAIT) != 0) {
		++row_drops;
	}
}

static void on_rower_2ad9(const uint8_t *data, uint16_t len)
{
	enqueue_aux(AUX_KIND_2AD9, data, len);
}

static void on_rower_fd09(const uint8_t *data, uint16_t len)
{
	enqueue_aux(AUX_KIND_FD09, data, len);
}

static void on_rower_fec2(const uint8_t *data, uint16_t len)
{
	enqueue_aux(AUX_KIND_FEC2, data, len);
}

static void on_rower_fec3(const uint8_t *data, uint16_t len)
{
	enqueue_aux(AUX_KIND_FEC3, data, len);
}

static void on_rower_fec4(const uint8_t *data, uint16_t len)
{
	enqueue_aux(AUX_KIND_FEC4, data, len);
}

static void on_rower_battery(uint8_t pct)
{
	enqueue_aux(AUX_KIND_BATTERY, &pct, 1);
}

static uint8_t get_live_hr_bpm(uint32_t now_ms)
{
	if (rower_hr_bpm >= 30u && rower_hr_bpm <= 240u && rower_hr_ms != 0u &&
	    (now_ms - rower_hr_ms) < ROWER_HR_TIMEOUT_MS) {
		return rower_hr_bpm;
	}
	return 0u;
}

static void dispatch_hr(uint8_t bpm, uint32_t now_ms)
{
	if (bpm == 0u) {
		rower_hr_bpm = 0u;
		rower_hr_ms = 0u;
	} else if (bpm >= 30u && bpm <= 240u) {
		rower_hr_bpm = bpm;
		rower_hr_ms = now_ms;
	} else {
		return;
	}
	pm5_service_on_hr(bpm, now_ms);
	ftms_service_on_hr(bpm, now_ms);
	ant_fec_on_hr(bpm, now_ms);
}

static void log_probe_hex(const char *tag, const uint8_t *buf, uint16_t len)
{
	char hex[96];
	size_t pos = 0;
	for (uint16_t i = 0; i < len && pos + 3 < sizeof(hex); i++) {
		pos += snprintk(hex + pos, sizeof(hex) - pos, "%02X ", buf[i]);
	}
	LOG_INF("%s len=%u: %s", tag, len, hex);
}

static void fc_flush_pos_trace(void)
{
	if (fc_pos_cnt == 0u) {
		fc_in_drive = false;
		return;
	}
	for (uint8_t start = 0; start < fc_pos_cnt; start += 12u) {
		char line[160];
		size_t lp = 0;
		uint8_t end = (start + 12u < fc_pos_cnt) ? (start + 12u) : fc_pos_cnt;
		for (uint8_t i = start; i < end && lp + 14 < sizeof(line); i++) {
			lp += snprintk(line + lp, sizeof(line) - lp, "%s%u:%u",
				       (i > start) ? "," : "", fc_pos_dt[i], fc_pos_val[i]);
		}
		LOG_INF("FC_POS t0=%u idx=%u pairs=%s", fc_drive_t0_ms, start, line);
	}
	fc_pos_cnt = 0;
	fc_in_drive = false;
}

static void diag_on_row_frame(const struct row_frame *f)
{
	const uint8_t *p = f->data;
	uint8_t len = f->len;

	if (len >= 19u && p[0] == 0xFE && (p[1] == 0x00 || p[1] == 0x02)) {
		diag_last_spm     = p[2];
		diag_last_strokes = (uint16_t)(p[3] | (p[4] << 8));
		diag_last_meters  = (uint32_t)p[6] | ((uint32_t)p[7] << 8) | ((uint32_t)p[8] << 16);
		diag_last_pace    = (uint16_t)(p[9] | (p[10] << 8));
		int16_t w         = (int16_t)(p[13] | (p[14] << 8));
		diag_last_watts   = w > 0 ? (uint16_t)w : 0u;
		uint16_t d        = (uint16_t)(p[17] | (p[18] << 8));
		if (d > 0u && d < 500u) {
			diag_last_drag = d;
		}
		return;
	}

	if (!pm5_service_get_curve_log()) {
		return;
	}

	if (len >= 6u && p[0] == 0x01 && p[1] == 0x40) {
		uint8_t blen = p[2];
		uint8_t off  = p[3];
		if (blen < 2u || 4u + blen > len) {
			return;
		}
		if (off == 0u) {
			if (fc_in_drive) {
				fc_flush_pos_trace();
			}
			fc_in_drive = true;
			fc_drive_t0_ms = f->when_ms;
			fc_pos_cnt = 0;
		}
		uint8_t npts = blen / 2u;
		for (uint8_t start = 0; start < npts; start += 16u) {
			char pts_str[140];
			size_t lp = 0;
			uint8_t end = (start + 16u < npts) ? (start + 16u) : npts;
			for (uint8_t i = start; i < end && lp + 8 < sizeof(pts_str); i++) {
				uint16_t v = (uint16_t)(p[4u + i * 2u] | (p[5u + i * 2u] << 8));
				lp += snprintk(pts_str + lp, sizeof(pts_str) - lp, "%s%u",
					       (i > start) ? "," : "", v);
			}
			LOG_INF("FC_FRAG t=%u len=%u foff=%u fblen=%u off=%u pos=%u spm=%u w=%u pace=%u drag=%u m=%u s=%u pts=%s",
				f->when_ms, len, off, blen, (unsigned)(off + start * 2u),
				diag_last_pos, diag_last_spm, diag_last_watts, diag_last_pace,
				diag_last_drag, diag_last_meters, diag_last_strokes, pts_str);
		}
		uint16_t last_val = (uint16_t)(p[4u + blen - 2u] | (p[4u + blen - 1u] << 8));
		if (last_val == 0u && fc_in_drive) {
			fc_flush_pos_trace();
		}
	}
}

static void drain_aux_queue(void)
{
	struct aux_frame af;
	for (int n = 0; n < 16 && k_msgq_get(&aux_frame_q, &af, K_NO_WAIT) == 0; n++) {
		if (af.kind == AUX_KIND_CHUANDAO_STOP) {
			trigger_global_stop(STOP_ORIGIN_CHUANDAO, af.data, af.len);
			continue;
		}
		if (af.kind == AUX_KIND_FEC2) {
			pm5_service_on_fec2_frame(af.data, af.len);
			/* Track ~50Hz handle position (40 0B / 40 00) for force-curve diagnostics & COACH blackbox */
			if (af.len == 5u && af.data[0] == 0x40) {
				uint16_t pos = (uint16_t)(af.data[3] | (af.data[4] << 8));
				diag_last_pos = pos;
				flight_log_on_fec2_pos(pos);
				if (pm5_service_get_curve_log() && fc_in_drive && fc_pos_cnt < FC_POS_MAX) {
					uint32_t dt = k_uptime_get_32() - fc_drive_t0_ms;
					fc_pos_dt[fc_pos_cnt] = (uint16_t)(dt > 65535u ? 65535u : dt);
					fc_pos_val[fc_pos_cnt] = pos;
					++fc_pos_cnt;
				}
			}
			/* PF-R550 stroke summary frame (41 0B / 41 00, 11B): byte 8 = HR, bytes 9..10 = meters */
			if (af.len >= 11u && af.data[0] == 0x41 &&
			    (af.data[1] == 0x0B || af.data[1] == 0x00)) {
				uint32_t now_s = k_uptime_get_32();
				uint32_t m_s = (uint32_t)af.data[9] | ((uint32_t)af.data[10] << 8);
				dispatch_hr(af.data[8], now_s);
				flight_log_on_fec2_stroke(m_s, af.data[8], now_s);
			}
			if (is_start_frame(af.data, af.len) && af.len <= sizeof(active_start_frame)) {
				uint32_t now_st = k_uptime_get_32();
				memcpy(active_start_frame, af.data, af.len);
				active_start_len = af.len;
				active_start_sent_to_pf550 = false;
				last_activity_ms = now_st;
				last_start_ms = now_st;
				stop_since_act = false;
				if (idle_standby) {
					idle_standby = false;
					LOG_INF("Console START frame received -> waking from silent standby!");
				}
			} else if (is_stop_frame(af.data, af.len)) {
				active_start_len = 0;
				active_start_sent_to_pf550 = false;
			}
		} else if (af.kind == AUX_KIND_FEC3 && logged_fec3_cnt < 2u) {
			++logged_fec3_cnt;
			log_probe_hex("Probe FEC3", af.data, af.len);
		} else if (af.kind == AUX_KIND_FEC4 && logged_fec4_cnt < 2u) {
			++logged_fec4_cnt;
			log_probe_hex("Probe FEC4", af.data, af.len);
		}

		struct bt_conn *pf_conn = dual_adv_ref_conn(BLE_ID_PF550);
		if (pf_conn) {
			switch (af.kind) {
			case AUX_KIND_2AD9:
				(void)pf550_service_indicate_cp(pf_conn, af.data, af.len);
				break;
			case AUX_KIND_FD09:
				(void)pf550_service_notify_fd09(pf_conn, af.data, af.len);
				break;
			case AUX_KIND_FEC2:
				if (pf550_service_is_fec2_subscribed(pf_conn) &&
				    is_start_frame(af.data, af.len)) {
					active_start_sent_to_pf550 = true;
				}
				(void)pf550_service_notify_fec2(pf_conn, af.data, af.len);
				break;
			case AUX_KIND_FEC3:
				(void)pf550_service_notify_fec3(pf_conn, af.data, af.len);
				break;
			case AUX_KIND_FEC4:
				(void)pf550_service_notify_fec4(pf_conn, af.data, af.len);
				break;
			case AUX_KIND_BATTERY:
				if (rower_battery_pct != af.data[0]) {
					rower_battery_pct = af.data[0];
					LOG_INF("Real PF-R550 console battery: %u%%", rower_battery_pct);
				}
				pf550_service_set_battery(pf_conn, af.data[0]);
				break;
			default:
				break;
			}
			bt_conn_unref(pf_conn);
		} else if (af.kind == AUX_KIND_BATTERY) {
			if (rower_battery_pct != af.data[0]) {
				rower_battery_pct = af.data[0];
				LOG_INF("Real PF-R550 console battery: %u%%", rower_battery_pct);
			}
			pf550_service_set_battery(NULL, af.data[0]);
		}

		if (af.kind == AUX_KIND_FEC2 && is_stop_frame(af.data, af.len)) {
			trigger_global_stop(STOP_ORIGIN_ROWER, af.data, af.len);
		}
	}
}

static void on_rower_dis(enum pf550_dis_field field, const uint8_t *data, uint16_t len)
{
	pf550_service_set_dis(field, data, len);
}

static void on_rower_state(bool subscribed)
{
	uint32_t now = k_uptime_get_32();
	LOG_INF("Real PF-R550 rower state: %s", subscribed ? "SUBSCRIBED" : "DISCONNECTED");

	if (subscribed) {
		subscribed_at_ms = now;
		last_activity_ms = now;
		stop_since_act = false;
		grace_active = false;
		idle_standby = false;
		have_act_prev = false;
		logged_0180_sample = false;
		logged_00fe_ext = false;
		logged_fec3_cnt = 0;
		logged_fec4_cnt = 0;
	} else {
		have_act_prev = false;
		active_start_len = 0;
		active_start_sent_to_pf550 = false;
		dispatch_hr(0u, now);
		/* Start 10-second grace period only if relay was actively awake */
		if (relay_active && !idle_standby && !sim_enabled &&
		    !IS_ENABLED(CONFIG_PF550_ALWAYS_ADVERTISE)) {
			grace_active = true;
			grace_start_ms = now;
			LOG_INF("Rower disconnected -> 10s grace period started");
		} else if (!rower_central_is_waiting_off()) {
			idle_standby = false;
		}
	}
}

static void check_rowing_activity(const struct row_frame *f)
{
	bool active = false;

	if (f->len >= 6 && f->data[0] == 0x01 && f->data[1] == 0x40) {
		active = true;
	} else if (f->len >= 19 && f->data[0] == 0xFE && (f->data[1] == 0x00 || f->data[1] == 0x02)) {
		uint8_t  spm     = f->data[2];
		uint16_t strokes = (uint16_t)(f->data[3] | (f->data[4] << 8));
		uint32_t meters  = (uint32_t)f->data[6] | ((uint32_t)f->data[7] << 8) |
				   ((uint32_t)f->data[8] << 16);
		int16_t  watts   = (int16_t)(f->data[13] | (f->data[14] << 8));

		if (spm > 0 || watts > 0) {
			active = true;
		} else if (have_act_prev && (strokes != prev_act_strokes || meters > prev_act_meters)) {
			active = true;
		}
		prev_act_strokes = strokes;
		prev_act_meters = meters;
		have_act_prev = true;
	}

	if (active) {
		last_activity_ms = f->when_ms;
		stop_since_act = false;
		if (idle_standby) {
			idle_standby = false;
			LOG_INF("Rowing activity detected -> waking from silent standby!");
		}
	}
}

/* ---------- Runtime Desk Simulator ---------- */
static void feed_simulated_telemetry(uint32_t now_ms)
{
	static uint32_t last_main_ms;
	static uint32_t last_stroke_ms;

	if (sim_paused) {
		return;
	}

	if (now_ms - last_main_ms >= 500u) {
		last_main_ms = now_ms;
		sim_meters += 2;
		uint8_t f[19] = {0};
		f[0] = 0xFE; f[1] = 0x00;
		f[2] = 24;
		f[3] = (uint8_t)(sim_strokes & 0xFF);
		f[4] = (uint8_t)(sim_strokes >> 8);
		f[5] = 24;
		f[6] = (uint8_t)(sim_meters & 0xFF);
		f[7] = (uint8_t)((sim_meters >> 8) & 0xFF);
		f[8] = (uint8_t)((sim_meters >> 16) & 0xFF);
		f[9] = 125; f[10] = 0;  /* 2:05 / 500m */
		f[11] = 125; f[12] = 0; /* avg 2:05 / 500m */
		f[13] = 180; f[14] = 0; /* 180 W */
		f[15] = 180; f[16] = 0; /* avg 180 W */
		f[17] = 120; f[18] = 0; /* Drag 120 */
		on_rower_2ad1(f, sizeof(f));
	}

	if (now_ms - last_stroke_ms >= 2500u) {
		last_stroke_ms = now_ms;
		++sim_strokes;
		dispatch_hr(132u, now_ms);
		static const uint16_t pts[13] = {
			20, 65, 130, 210, 275, 310, 290, 230, 160, 95, 45, 15, 0
		};
		uint8_t fc[4 + sizeof(pts)];
		fc[0] = 0x01; fc[1] = 0x40;
		fc[2] = sizeof(pts);
		fc[3] = 0x00;
		memcpy(fc + 4, pts, sizeof(pts));
		on_rower_2ad1(fc, sizeof(fc));
	}
}

/* ---------- Relay Lifecycle (Power-on / 10s Grace / 15-min True Sleep) ---------- */
static void update_relay_lifecycle(uint32_t now)
{
	bool rower_sub = rower_central_is_subscribed();

	if (grace_active) {
		if (rower_sub || sim_enabled) {
			grace_active = false;
		} else {
			uint32_t elapsed = now - grace_start_ms;
			bool reconnecting = rower_central_is_connecting();
			uint32_t limit = reconnecting ? ROWER_GRACE_RECONN_MAX_MS : ROWER_GRACE_MS;
			if (elapsed >= limit) {
				grace_active = false;
				LOG_INF("Grace expired (%us, reconn=%d) -> disabling BLE adv & ANT+",
					(unsigned)(elapsed / 1000u), reconnecting ? 1 : 0);
			}
		}
	}

	/* Once physical console confirmed OFF (>=20s adv silence), exit idle_standby into quiet SCAN */
	if (idle_standby && !rower_sub && !rower_central_is_waiting_off()) {
		idle_standby = false;
		LOG_INF("Console confirmed OFF -> idle standby cleared, ready to auto-wake on next power-on");
	}

	if (relay_active && !idle_standby && !sim_enabled &&
	    !ble_sync_is_connected() &&
	    !IS_ENABLED(CONFIG_PF550_ALWAYS_ADVERTISE) &&
	    idle_timeout_ms > 0u && last_activity_ms != 0u &&
	    (int32_t)(now - last_activity_ms) >= (int32_t)idle_timeout_ms) {
		idle_standby = true;
		grace_active = false;
		LOG_INF("No stroke for %us -> entering true idle sleep (will disconnect physical PF-R550)",
			(unsigned)(idle_timeout_ms / 1000u));
	}

	bool want_relay = (!idle_standby && (rower_sub || grace_active)) ||
			  sim_enabled ||
			  IS_ENABLED(CONFIG_PF550_ALWAYS_ADVERTISE);

	/* Before disabling BLE on grace/idle shutdown, flush any unsaved PM5 workout summary
	 * and hold the link for the full 1.5s deadline so ErgData finishes its CSAFE 99/90/6A read. */
	static uint32_t pm5_flush_deadline_ms;
	if (!want_relay && relay_active) {
		if (pm5_service_has_unsaved_workout()) {
			pm5_service_on_global_stop(now);
			pm5_flush_deadline_ms = now + 1500u;
			return;
		}
		if (pm5_flush_deadline_ms != 0u && (int32_t)(pm5_flush_deadline_ms - now) > 0) {
			return;
		}
	} else {
		pm5_flush_deadline_ms = 0;
	}

	if (want_relay != relay_active) {
		relay_active = want_relay;
		dual_adv_set_enabled(relay_active);
		ant_fec_set_enabled(relay_active);
		if (!relay_active) {
			dual_adv_disconnect_all();
			pm5_service_reset_workout(true);
			ftms_service_on_global_stop();
			ant_fec_reset();
			if (idle_standby) {
				flight_log_on_idle_sleep(now);
				rower_central_enter_idle_sleep();
			}
		}
		LOG_INF("Relay outputs %s (BLE x3 + ANT+ 55000)", relay_active ? "ENABLED" : "DISABLED");
	}
}

static enum status_led_mode compute_led_mode(uint32_t now, bool rower_live)
{
	if (fatal_fault) {
		return LED_MODE_ERROR;
	}
	if ((now - boot_ms) < 500u) {
		return LED_MODE_BOOT;
	}
	if (idle_standby) {
		return LED_MODE_IDLE_SLEEP;
	}
	if (grace_active) {
		return LED_MODE_GRACE;
	}

	int nconn = (dual_adv_get_conn(BLE_ID_PF550) ? 1 : 0) +
		    (dual_adv_get_conn(BLE_ID_PM5) ? 1 : 0) +
		    (dual_adv_get_conn(BLE_ID_FTMS) ? 1 : 0);

	if (rower_live || sim_enabled) {
		if (nconn >= 3) {
			return LED_MODE_CONN_3;
		}
		if (nconn == 2) {
			return LED_MODE_CONN_2;
		}
		if (nconn == 1) {
			return LED_MODE_CONN_1;
		}
		return LED_MODE_LIVE_IDLE;
	}
	if (rower_central_is_subscribed()) {
		return LED_MODE_WAIT_DATA;
	}
	if (rower_central_is_connecting()) {
		return LED_MODE_CONNECTING;
	}
	return LED_MODE_SEARCH;
}

static void format_hw_id(char out[17])
{
	strcpy(out, "UNKNOWN");
#if IS_ENABLED(CONFIG_HWINFO)
	uint8_t id[8];
	ssize_t n = hwinfo_get_device_id(id, sizeof(id));
	if (n == (ssize_t)sizeof(id)) {
		snprintf(out, 17, "%02X%02X%02X%02X%02X%02X%02X%02X",
			 id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7]);
	}
#endif
}

/* ---------- USB Serial Test Shell (`pf` commands) ---------- */
#if IS_ENABLED(CONFIG_SHELL)
static int cmd_pf_ver(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	char hw_id[17];
	format_hw_id(hw_id);
	struct fl_persisted_cfg rcfg;
	flight_log_get_cfg(&rcfg);
	shell_print(sh, "FW   : PF550_Z v%s [%s] (git=%s, branch=%s, built=%s)",
		    PF550_FW_VERSION, PF550_LOG_PROFILE_NAME,
		    PF550_GIT_SHA, PF550_GIT_BRANCH, PF550_BUILD_TIME);
	shell_print(sh, "HW-ID: %s (nRF52840 / S340 0x00031000)", hw_id);
	shell_print(sh, "RX   : mode=%s pattern=\"%s\"",
		    rcfg.rx_mode ? "EXACT" : "WILDCARD", rcfg.rx_name);
	shell_print(sh, "Radio: PF550=\"%s\"(%s) | PM5=\"%s\"(%s) | FTMS=\"%s\"(%s) | SYNC=\"%s\" | ANT+=%u(%s)",
		    rcfg.pf550_name, (rcfg.out_enable_mask & FL_CFG_OUT_PF550) ? "ON" : "OFF",
		    rcfg.pm5_name,   (rcfg.out_enable_mask & FL_CFG_OUT_PM5)   ? "ON" : "OFF",
		    rcfg.ftms_name,  (rcfg.out_enable_mask & FL_CFG_OUT_FTMS)  ? "ON" : "OFF",
		    CONFIG_PF550_SYNC_ADV_NAME,
		    ant_fec_get_dev_num(), (rcfg.out_enable_mask & FL_CFG_OUT_ANT) ? "ON" : "OFF");
	return 0;
}

static int cmd_pf_stat(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	uint32_t now = k_uptime_get_32();
	bool live = (last_rx_ms != 0) && ((now - last_rx_ms) < 4000u);
	enum status_led_mode lm = compute_led_mode(now, live);
	char hw_id[17];
	format_hw_id(hw_id);

	char rname[32];
	rower_central_get_last_name(rname, sizeof(rname));
	const char *st_pf550 = dual_adv_get_conn(BLE_ID_PF550) ? "CONN"
			     : (!dual_adv_is_id_enabled(BLE_ID_PF550) ? "DIS" : (relay_active ? "ADV" : "OFF"));
	const char *st_pm5   = dual_adv_get_conn(BLE_ID_PM5) ? "CONN"
			     : (!dual_adv_is_id_enabled(BLE_ID_PM5) ? "DIS" : (relay_active ? "ADV" : "OFF"));
	const char *st_ftms  = dual_adv_get_conn(BLE_ID_FTMS) ? "CONN"
			     : (!dual_adv_is_id_enabled(BLE_ID_FTMS) ? "DIS" : (relay_active ? "ADV" : "OFF"));

	uint32_t idle_sec = last_activity_ms ? ((now - last_activity_ms) / 1000u) : 0u;
	shell_print(sh, "FW   : PF550_Z v%s [%s] (git=%s, branch=%s) | HW-ID=%s",
		    PF550_FW_VERSION, PF550_LOG_PROFILE_NAME,
		    PF550_GIT_SHA, PF550_GIT_BRANCH, hw_id);
	if (rname[0] != '\0') {
		shell_print(sh, "Rower: %s name=\"%s\" (live=%d bat=%u%% hr=%u rx=%u drop=%u/%u scan_r=%u grace=%d standby=%d idle=%u/%us) | Sim=%s (paused=%d)",
			    rower_central_state_str(), rname,
			    live ? 1 : 0, (rower_battery_pct <= 100u) ? rower_battery_pct : 0u,
			    get_live_hr_bpm(now),
			    rx_frames_total, row_drops, aux_drops, rower_central_get_scan_reports(),
			    grace_active ? 1 : 0,
			    idle_standby ? 1 : 0, (unsigned)idle_sec, (unsigned)(idle_timeout_ms / 1000u),
			    sim_enabled ? "ON" : "OFF", sim_paused ? 1 : 0);
	} else {
		shell_print(sh, "Rower: %s (live=%d bat=%u%% hr=%u rx=%u drop=%u/%u scan_r=%u grace=%d standby=%d idle=%u/%us) | Sim=%s (paused=%d)",
			    rower_central_state_str(),
			    live ? 1 : 0, (rower_battery_pct <= 100u) ? rower_battery_pct : 0u,
			    get_live_hr_bpm(now),
			    rx_frames_total, row_drops, aux_drops, rower_central_get_scan_reports(),
			    grace_active ? 1 : 0,
			    idle_standby ? 1 : 0, (unsigned)idle_sec, (unsigned)(idle_timeout_ms / 1000u),
			    sim_enabled ? "ON" : "OFF", sim_paused ? 1 : 0);
	}
	shell_print(sh, "BLE  : PF550=%s(tx=%u) | PM5=%s(csafe=%u curves=%u) | FTMS=%s(tx=%u) | SYNC=%s",
		    st_pf550, tx_pf550_ok,
		    st_pm5, pm5_service_get_csafe_rx(), pm5_service_get_curves_sent(),
		    st_ftms, ftms_service_get_tx_ok(),
		    ble_sync_state_name(ble_sync_get_state()));
	shell_print(sh, "ANT+ : %s (dev=%u ticks=%u) | LED=%s (override=%d)",
		    ant_fec_is_open() ? "OPEN" : "CLOSED",
		    ant_fec_get_dev_num(), ant_fec_get_tx_ticks(),
		    status_led_mode_name(lm), status_led_get_override());
	return 0;
}

static int cmd_pf_sim(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Usage: pf sim <on|off|stop>");
		return -EINVAL;
	}
	if (strcmp(argv[1], "on") == 0) {
		sim_enabled = true;
		sim_paused = false;
		idle_standby = false;
		last_activity_ms = k_uptime_get_32();
		rower_central_exit_idle_sleep();
		shell_print(sh, "Desk simulator ENABLED (BLE adv + ANT+ active)");
	} else if (strcmp(argv[1], "off") == 0) {
		sim_enabled = false;
		sim_paused = false;
		sim_strokes = 0;
		sim_meters = 0;
		dispatch_hr(0u, k_uptime_get_32());
		shell_print(sh, "Desk simulator DISABLED");
	} else if (strcmp(argv[1], "stop") == 0) {
		sim_paused = true;
		uint8_t stop_pkt[11] = { 0x25, 0x0B, 0x02, 0, 0, 0, 0, 0, 0, 0xF4, 0x01 };
		trigger_global_stop(STOP_ORIGIN_SHELL, stop_pkt, sizeof(stop_pkt));
		shell_print(sh, "Injected global STOP event (sim paused; run 'pf sim on' to resume)");
	} else {
		shell_print(sh, "Usage: pf sim <on|off|stop>");
		return -EINVAL;
	}
	return 0;
}

static int cmd_pf_led(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Usage: pf led <0..10|auto>");
		for (int i = 0; i < LED_MODE_COUNT; i++) {
			shell_print(sh, "  %d = %s", i, status_led_mode_name((enum status_led_mode)i));
		}
		return 0;
	}
	if (strcmp(argv[1], "auto") == 0) {
		status_led_set_override(-1);
		shell_print(sh, "LED override cleared (auto)");
		return 0;
	}
	int m = atoi(argv[1]);
	if (m < 0 || m >= LED_MODE_COUNT) {
		shell_print(sh, "Invalid mode %d (valid: 0..%d or auto)", m, LED_MODE_COUNT - 1);
		return -EINVAL;
	}
	status_led_set_override(m);
	shell_print(sh, "LED forced to %d (%s)", m, status_led_mode_name((enum status_led_mode)m));
	return 0;
}

static int cmd_pf_dump(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Usage: pf dump <on|off>");
		return -EINVAL;
	}
	bool en = (strcmp(argv[1], "on") == 0);
	pf550_service_set_dump(en);
	shell_print(sh, "PF-R550 hex dump %s", en ? "ON" : "OFF");
	return 0;
}

static int cmd_pf_curve(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Force curve diagnostic trace: %s (Usage: pf curve <on|off>)",
			    pm5_service_get_curve_log() ? "ON" : "OFF");
		return 0;
	}
	bool en;
	if (strcmp(argv[1], "on") == 0) {
		en = true;
	} else if (strcmp(argv[1], "off") == 0) {
		en = false;
	} else {
		shell_print(sh, "Usage: pf curve <on|off>");
		return -EINVAL;
	}
	pm5_service_set_curve_log(en);
	if (!en) {
		fc_in_drive = false;
		fc_pos_cnt = 0;
	}
	shell_print(sh, "Force curve diagnostic trace %s (FC_FRAG + FC_POS + FC_PM5)",
		    en ? "ON" : "OFF");
	return 0;
}

static int cmd_pf_timeout(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Idle standby timeout: %u s (Usage: pf timeout <sec>, 0=disable)",
			    (unsigned)(idle_timeout_ms / 1000u));
		return 0;
	}
	int sec = atoi(argv[1]);
	if (sec < 0 || sec > 3600) {
		shell_print(sh, "Invalid timeout %d (valid: 0..3600 seconds)", sec);
		return -EINVAL;
	}
	idle_timeout_ms = (uint32_t)sec * 1000u;
	last_activity_ms = k_uptime_get_32();
	idle_standby = false;
	rower_central_exit_idle_sleep();
	shell_print(sh, "Idle standby timeout set to %d s", sec);
	return 0;
}

static int cmd_pf_wake(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	idle_standby = false;
	last_activity_ms = k_uptime_get_32();
	rower_central_exit_idle_sleep();
	shell_print(sh, "Cleared idle sleep / WAIT_OFF -> active scan resumed");
	return 0;
}

static int cmd_pf_log_stat(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	return flight_log_shell_stat(sh);
}

static int cmd_pf_log_events(const struct shell *sh, size_t argc, char **argv)
{
	size_t max_n = (argc >= 2) ? (size_t)atoi(argv[1]) : 0u;
	return flight_log_shell_events(sh, max_n);
}

static int cmd_pf_log_list(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	return flight_log_shell_list(sh);
}

static int cmd_pf_log_dump(const struct shell *sh, size_t argc, char **argv)
{
	const char *a1 = (argc >= 2) ? argv[1] : NULL;
	const char *a2 = (argc >= 3) ? argv[2] : NULL;
	return flight_log_shell_dump(sh, a1, a2);
}

static int cmd_pf_log_flush(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	return flight_log_shell_flush(sh);
}

static int cmd_pf_log_clear(const struct shell *sh, size_t argc, char **argv)
{
	const char *t = (argc >= 2) ? argv[1] : NULL;
	return flight_log_shell_clear(sh, t);
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_pf_log,
	SHELL_CMD(stat,   NULL, "Show A/B1/B2 flight recorder usage & RAM buffer", cmd_pf_log_stat),
	SHELL_CMD(events, NULL, "Dump A-zone lifecycle event log: [last_N]", cmd_pf_log_events),
	SHELL_CMD(list,   NULL, "List saved B2 (fault) & B1 (normal) workout sessions", cmd_pf_log_list),
	SHELL_CMD(dump,   NULL, "Export 5s telemetry CSV: <id|live> or <b1|b2> <id>", cmd_pf_log_dump),
	SHELL_CMD(flush,  NULL, "Flush current RAM buffer to Flash immediately", cmd_pf_log_flush),
	SHELL_CMD(clear,  NULL, "Erase stored logs: <all|events|normal|fault>", cmd_pf_log_clear),
	SHELL_SUBCMD_SET_END
);

static void sync_op_apply_cfg(const struct fl_persisted_cfg *cfg);

static int cmd_pf_cfg(const struct shell *sh, size_t argc, char **argv)
{
	if (argc >= 2 && strcasecmp(argv[1], "reset") == 0) {
		(void)flight_log_reset_cfg();
		struct fl_persisted_cfg def;
		flight_log_get_cfg(&def);
		sync_op_apply_cfg(&def);
		ble_sync_set_idle_delay_s(def.sync_idle_s);
		shell_print(sh, "Persisted config reset to factory defaults (B-zone workout logs preserved)");
		return 0;
	}
	if (argc >= 2 && strcasecmp(argv[1], "set") == 0) {
		if (argc < 4) {
			shell_print(sh, "Usage: pf cfg set <key> <val>");
			shell_print(sh, "Keys: idle_timeout, led_dim, sync_idle_s, rx_mode, rx_name, out_mask, pf550_name, pm5_name, ftms_name, ant_dev_num");
			return -EINVAL;
		}
		const char *key = argv[2];
		char val_buf[FL_CFG_RX_MAX_LEN + 2];
		size_t vlen = 0u;
		for (size_t i = 3u; i < argc; i++) {
			size_t alen = strlen(argv[i]);
			size_t need = (vlen > 0u ? 1u : 0u) + alen;
			if (vlen + need >= sizeof(val_buf)) {
				shell_print(sh, "ERR: value too long (max %u chars)", (unsigned)(sizeof(val_buf) - 1u));
				return -EINVAL;
			}
			if (vlen > 0u) {
				val_buf[vlen++] = ' ';
			}
			memcpy(val_buf + vlen, argv[i], alen);
			vlen += alen;
		}
		val_buf[vlen] = '\0';

		struct fl_persisted_cfg c;
		flight_log_get_cfg(&c);
		bool ok = true;
		if (strcasecmp(key, "rx_name") == 0) {
			if (vlen > FL_CFG_RX_MAX_LEN) {
				ok = false;
			} else {
				memcpy(c.rx_name, val_buf, vlen + 1u);
			}
		} else if (strcasecmp(key, "pf550_name") == 0) {
			if (vlen > FL_CFG_PF550_MAX_LEN) {
				ok = false;
			} else {
				memcpy(c.pf550_name, val_buf, vlen + 1u);
			}
		} else if (strcasecmp(key, "pm5_name") == 0) {
			if (vlen > FL_CFG_PM5_MAX_LEN) {
				ok = false;
			} else {
				memcpy(c.pm5_name, val_buf, vlen + 1u);
			}
		} else if (strcasecmp(key, "ftms_name") == 0) {
			if (vlen > FL_CFG_FTMS_MAX_LEN) {
				ok = false;
			} else {
				memcpy(c.ftms_name, val_buf, vlen + 1u);
			}
		} else {
			char *vend = NULL;
			long v = strtol(val_buf, &vend, 0);
			if (!vend || vend == val_buf || *vend != '\0') {
				ok = false;
			} else if (strcasecmp(key, "idle_timeout") == 0) {
				if (v != 0 && (v < 60 || v > 3600)) {
					ok = false;
				} else {
					c.idle_timeout_s = (uint16_t)v;
				}
			} else if (strcasecmp(key, "led_dim") == 0) {
				if (v < 0 || v > 2) {
					ok = false;
				} else {
					c.led_dim = (uint8_t)v;
				}
			} else if (strcasecmp(key, "sync_idle_s") == 0) {
				if (v < 30 || v > 300) {
					ok = false;
				} else {
					c.sync_idle_s = (uint16_t)v;
				}
			} else if (strcasecmp(key, "rx_mode") == 0) {
				if (v < 0 || v > 1) {
					ok = false;
				} else {
					c.rx_mode = (uint8_t)v;
				}
			} else if (strcasecmp(key, "out_mask") == 0) {
				if (v < 0 || v > (long)FL_CFG_OUT_ALL) {
					ok = false;
				} else {
					c.out_enable_mask = (uint8_t)v;
				}
			} else if (strcasecmp(key, "ant_dev_num") == 0) {
				if (v < 1 || v > 65535) {
					ok = false;
				} else {
					c.ant_dev_num = (uint16_t)v;
				}
			} else {
				ok = false;
			}
		}

		if (!ok || flight_log_save_cfg(&c) != 0) {
			shell_print(sh, "ERR: invalid config key or value (%s = \"%s\")", key, val_buf);
			return -EINVAL;
		}
		ble_sync_set_idle_delay_s(c.sync_idle_s);
		sync_op_apply_cfg(&c);
		shell_print(sh, "Saved & applied: %s = \"%s\"", key, val_buf);
		return 0;
	}
	struct fl_persisted_cfg c;
	flight_log_get_cfg(&c);
	shell_print(sh, "idle_timeout=%us | led_dim=%u | sync_idle_s=%us",
		    c.idle_timeout_s, c.led_dim, c.sync_idle_s);
	shell_print(sh, "rx_mode=%u (%s) | rx_name=\"%s\"",
		    c.rx_mode, c.rx_mode ? "EXACT" : "WILDCARD", c.rx_name);
	shell_print(sh, "out_mask=0x%x | pf550=\"%s\" | pm5=\"%s\" | ftms=\"%s\" | ant=%u",
		    c.out_enable_mask, c.pf550_name, c.pm5_name, c.ftms_name, c.ant_dev_num);
	shell_print(sh, "Usage: pf cfg [set <key> <val> | reset]");
	return 0;
}

static int cmd_pf_scan(const struct shell *sh, size_t argc, char **argv)
{
	char pat[FL_CFG_RX_MAX_LEN + 1];
	if (argc >= 2 && argv[1][0] != '\0') {
		size_t pl = strlen(argv[1]);
		if (pl > FL_CFG_RX_MAX_LEN) {
			pl = FL_CFG_RX_MAX_LEN;
		}
		memcpy(pat, argv[1], pl);
		pat[pl] = '\0';
	} else {
		strcpy(pat, "PF-R550*");
	}
	shell_print(sh, "Scanning for upstream consoles matching \"%s\" (~4s)...", pat);
	struct rower_scan_entry entries[12];
	size_t cnt = 0u;
	int err = rower_central_scan_probe(pat, 4000u, entries, ARRAY_SIZE(entries), &cnt);
	if (err == -EBUSY) {
		shell_print(sh, "ERR: scan busy (retry in a moment)");
		return -EBUSY;
	}
	if (err != 0) {
		shell_print(sh, "ERR: scan failed (err=%d)", err);
		return err;
	}
	if (cnt == 0u) {
		shell_print(sh, "No matching consoles found.");
		return 0;
	}
	shell_print(sh, "Found %u console(s):", (unsigned)cnt);
	shell_print(sh, "  CONN  RSSI   ADDR               NAME");
	for (size_t i = 0; i < cnt; i++) {
		shell_print(sh, "  %-4s  %4d   %-17s  %s",
			    entries[i].connected ? "yes" : "-",
			    (int)entries[i].rssi,
			    entries[i].addr,
			    entries[i].name);
	}
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_pf,
	SHELL_CMD(ver,     NULL, "Show firmware version, git SHA, build time & chip HW-ID", cmd_pf_ver),
	SHELL_CMD(stat,    NULL, "Show live bridge & radio status", cmd_pf_stat),
	SHELL_CMD(cfg,     NULL, "Show, set, or reset persisted config: [set <key> <val> | reset]", cmd_pf_cfg),
	SHELL_CMD(scan,    NULL, "Probe nearby upstream BLE consoles: [pattern]", cmd_pf_scan),
	SHELL_CMD(sim,     NULL, "Control desk simulator: on | off | stop", cmd_pf_sim),
	SHELL_CMD(led,     NULL, "Test onboard LED: 0..10 | auto", cmd_pf_led),
	SHELL_CMD(dump,    NULL, "Toggle raw hex dump: on | off", cmd_pf_dump),
	SHELL_CMD(curve,   NULL, "Toggle force curve diagnostic trace: on | off", cmd_pf_curve),
	SHELL_CMD(timeout, NULL, "Set no-stroke idle sleep seconds (default 900, 0=off)", cmd_pf_timeout),
	SHELL_CMD(wake,    NULL, "Exit WAIT_OFF idle sleep and resume scanning immediately", cmd_pf_wake),
	SHELL_CMD(log,     &sub_pf_log, "Onboard Flash flight recorder (stat/events/list/dump/flush/clear)", NULL),
	SHELL_SUBCMD_SET_END
);
SHELL_CMD_REGISTER(pf, &sub_pf, "PF550_Z bridge diagnostics & test commands", NULL);
#endif /* CONFIG_SHELL */

/* ---------- Wireless BLE Sync v2 System Snapshot & Control Hooks ---------- */
static int sync_op_format_sys_json(char *buf, size_t len)
{
	uint32_t now = k_uptime_get_32();
	uint32_t up_s = (uint32_t)(k_uptime_get() / 1000);
	uint32_t ep = 0u;
	int8_t tz = -128;
	(void)flight_log_get_clock(&ep, &tz);

	bool live = (last_rx_ms != 0u) && ((now - last_rx_ms) < 4000u);
	enum status_led_mode lm = compute_led_mode(now, live);
	uint32_t idle_sec = last_activity_ms ? ((now - last_activity_ms) / 1000u) : 0u;
	struct bt_conn *sync_c = dual_adv_ref_conn(BLE_ID_SYNC);
	uint16_t sync_mtu = sync_c ? bt_gatt_get_mtu(sync_c) : 0u;
	if (sync_c) {
		bt_conn_unref(sync_c);
	}

	char rname[32];
	char rname_esc[65];
	rower_central_get_last_name(rname, sizeof(rname));
	size_t ri = 0u;
	for (const char *p = rname; *p && ri + 1u < sizeof(rname_esc); p++) {
		unsigned char c = (unsigned char)*p;
		if (c == '"' || c == '\\') {
			if (ri + 2u >= sizeof(rname_esc)) {
				break;
			}
			rname_esc[ri++] = '\\';
			rname_esc[ri++] = (char)c;
		} else if (c < 0x20u || c >= 0x7Fu) {
			rname_esc[ri++] = '?';
		} else {
			rname_esc[ri++] = (char)c;
		}
	}
	rname_esc[ri] = '\0';

	const char *st_pf550 = dual_adv_get_conn(BLE_ID_PF550) ? "CONN"
			     : (!dual_adv_is_id_enabled(BLE_ID_PF550) ? "DIS" : (relay_active ? "ADV" : "OFF"));
	const char *st_pm5   = dual_adv_get_conn(BLE_ID_PM5) ? "CONN"
			     : (!dual_adv_is_id_enabled(BLE_ID_PM5) ? "DIS" : (relay_active ? "ADV" : "OFF"));
	const char *st_ftms  = dual_adv_get_conn(BLE_ID_FTMS) ? "CONN"
			     : (!dual_adv_is_id_enabled(BLE_ID_FTMS) ? "DIS" : (relay_active ? "ADV" : "OFF"));

	int n = snprintk(buf, len,
			 "{\"up_s\":%u,\"epoch\":%u,\"tz\":%d,"
			 "\"rower\":{\"state\":\"%s\",\"name\":\"%s\",\"live\":%s,\"bat\":%u,\"hr\":%u,"
			 "\"rx\":%u,\"drop_r\":%u,\"drop_a\":%u,\"scan_r\":%u,"
			 "\"grace\":%s,\"standby\":%s,\"idle_s\":%u,\"timeout_s\":%u},"
			 "\"ble\":{\"pf550\":\"%s\",\"pf_tx\":%u,\"pm5\":\"%s\",\"csafe\":%u,"
			 "\"curves\":%u,\"ftms\":\"%s\",\"ft_tx\":%u,\"sync\":\"%s\",\"mtu\":%u},"
			 "\"ant\":{\"open\":%s,\"dev\":%u,\"ticks\":%u},"
			 "\"led\":{\"mode\":\"%s\",\"override\":%d,\"dim\":%u},"
			 "\"sim\":{\"en\":%s,\"paused\":%s}}\n",
			 up_s, ep, (int)tz,
			 rower_central_state_str(), rname_esc, live ? "true" : "false",
			 (rower_battery_pct <= 100u) ? rower_battery_pct : 0u,
			 get_live_hr_bpm(now),
			 rx_frames_total, row_drops, aux_drops, rower_central_get_scan_reports(),
			 grace_active ? "true" : "false", idle_standby ? "true" : "false",
			 idle_sec, (unsigned)(idle_timeout_ms / 1000u),
			 st_pf550,
			 tx_pf550_ok,
			 st_pm5,
			 pm5_service_get_csafe_rx(), pm5_service_get_curves_sent(),
			 st_ftms,
			 ftms_service_get_tx_ok(),
			 ble_sync_state_name(ble_sync_get_state()), sync_mtu,
			 ant_fec_is_open() ? "true" : "false",
			 ant_fec_get_dev_num(), ant_fec_get_tx_ticks(),
			 status_led_mode_name(lm), status_led_get_override(), status_led_get_dim(),
			 sim_enabled ? "true" : "false", sim_paused ? "true" : "false");
	if (n < 0) {
		return -EIO;
	}
	return ((size_t)n >= len) ? (int)(len - 1u) : n;
}

static void sync_op_wake_rower(void)
{
	idle_standby = false;
	last_activity_ms = k_uptime_get_32();
	rower_central_exit_idle_sleep();
}

static void sync_op_apply_cfg(const struct fl_persisted_cfg *cfg)
{
	if (!cfg) {
		return;
	}
	idle_timeout_ms = (uint32_t)cfg->idle_timeout_s * 1000u;
	status_led_set_dim(cfg->led_dim);
	rower_central_set_rx_filter(cfg->rx_mode, cfg->rx_name,
				    cfg->pf550_name, cfg->pm5_name, cfg->ftms_name);
	dual_adv_apply_radio_cfg(cfg->out_enable_mask,
				 cfg->pf550_name, cfg->pm5_name, cfg->ftms_name);
	ant_fec_apply_cfg((cfg->out_enable_mask & FL_CFG_OUT_ANT) != 0u, cfg->ant_dev_num);
	if (cfg->idle_timeout_s == 0u || idle_standby) {
		idle_standby = false;
		last_activity_ms = k_uptime_get_32();
		rower_central_exit_idle_sleep();
	}
}

static int sync_op_sim_ctrl(const char *action)
{
	if (!action) {
		return -EINVAL;
	}
	if (strcasecmp(action, "on") == 0) {
		sim_enabled = true;
		sim_paused = false;
		idle_standby = false;
		last_activity_ms = k_uptime_get_32();
		rower_central_exit_idle_sleep();
		return 0;
	}
	if (strcasecmp(action, "off") == 0) {
		sim_enabled = false;
		sim_paused = false;
		sim_strokes = 0;
		sim_meters = 0;
		dispatch_hr(0u, k_uptime_get_32());
		return 0;
	}
	if (strcasecmp(action, "stop") == 0) {
		sim_paused = true;
		uint8_t stop_pkt[11] = { 0x25, 0x0B, 0x02, 0, 0, 0, 0, 0, 0, 0xF4, 0x01 };
		trigger_global_stop(STOP_ORIGIN_SHELL, stop_pkt, sizeof(stop_pkt));
		return 0;
	}
	return -EINVAL;
}

#define BOOTLOOP_GPREGRET_MAGIC 0xA0u
#define BOOTLOOP_GPREGRET_MASK  0xF0u
#define BOOTLOOP_MAX_FAILS      3u
#define HW_RESET_PIN            17u /* nice!nano v2 pad 017 (P0.17), adjacent to GND */
#define HW_RESET_HOLD_MS        1000u

#if IS_ENABLED(CONFIG_GPIO)
static const struct device *hw_rst_gpio0;
static uint32_t hw_rst_low_since_ms;
#endif

static bool check_hw_pad_reset(void)
{
#if IS_ENABLED(CONFIG_GPIO)
	const struct device *g0 = DEVICE_DT_GET(DT_NODELABEL(gpio0));
	if (!device_is_ready(g0)) {
		return false;
	}
	if (gpio_pin_configure(g0, HW_RESET_PIN, GPIO_INPUT | GPIO_PULL_UP) != 0) {
		return false;
	}
	hw_rst_gpio0 = g0;
	k_msleep(10);
	if (gpio_pin_get(g0, HW_RESET_PIN) != 0) {
		return false;
	}
	/* Debounce: 5x50ms = 250ms (UF2 bootloader already waits ~500ms before jumping to app) */
	for (int i = 0; i < 5; i++) {
		k_msleep(50);
		if (gpio_pin_get(g0, HW_RESET_PIN) != 0) {
			return false;
		}
	}
	/* Visual confirmation: 5 rapid blue LED flashes (LED_MODE_ERROR strobes 60ms/60ms) */
	for (int i = 0; i < 10; i++) {
		status_led_update(LED_MODE_ERROR, (uint32_t)(i * 60u));
		k_msleep(60);
	}
	return true;
#else
	return false;
#endif
}

static bool poll_hw_pad_reset(uint32_t now_ms)
{
#if IS_ENABLED(CONFIG_GPIO)
	if (!hw_rst_gpio0) {
		return false;
	}
	if (gpio_pin_get(hw_rst_gpio0, HW_RESET_PIN) == 0) {
		if (hw_rst_low_since_ms == 0u) {
			hw_rst_low_since_ms = now_ms ? now_ms : 1u;
		} else if ((uint32_t)(now_ms - hw_rst_low_since_ms) >= HW_RESET_HOLD_MS) {
			return true;
		}
	} else {
		hw_rst_low_since_ms = 0u;
	}
#else
	ARG_UNUSED(now_ms);
#endif
	return false;
}

static bool check_bootloop_guard(void)
{
	uint32_t reg = nrf_power_gpregret_get(NRF_POWER, 1);
	uint8_t cnt = ((reg & BOOTLOOP_GPREGRET_MASK) == BOOTLOOP_GPREGRET_MAGIC)
			      ? (uint8_t)(reg & 0x0Fu)
			      : 0u;
	if (cnt >= BOOTLOOP_MAX_FAILS) {
		nrf_power_gpregret_set(NRF_POWER, 1, BOOTLOOP_GPREGRET_MAGIC);
		return true;
	}
	nrf_power_gpregret_set(NRF_POWER, 1, BOOTLOOP_GPREGRET_MAGIC | ((cnt + 1u) & 0x0Fu));
	return false;
}

static bool bootloop_cleared;

int main(void)
{
	boot_ms = k_uptime_get_32();
	(void)status_led_init();

	bool hw_cfg_reset = check_hw_pad_reset();
	bool bootloop_rollback = check_bootloop_guard();

	(void)flight_log_init();

	if (hw_cfg_reset) {
		LOG_WRN("HW pad reset (GND+017) detected -> resetting persisted config to factory defaults");
		(void)flight_log_reset_cfg();
		flight_log_event(FL_EV_WRN, "HW_RESET: GND+017 cleared persisted CFG");
		flight_log_request_flush(false, 0u);
	} else if (bootloop_rollback) {
		LOG_WRN("Boot-loop guard triggered (>=3 early resets) -> rolling back persisted CFG to defaults");
		(void)flight_log_reset_cfg();
		flight_log_event(FL_EV_WRN, "BOOTLOOP_GUARD: rolled back persisted CFG");
	}

	/* Restore persisted runtime configuration (timers, LED, upstream & downstream radio cfg) */
	struct fl_persisted_cfg saved_cfg;
	flight_log_get_cfg(&saved_cfg);
	idle_timeout_ms = (uint32_t)saved_cfg.idle_timeout_s * 1000u;
	status_led_set_dim(saved_cfg.led_dim);
	ble_sync_set_idle_delay_s(saved_cfg.sync_idle_s);
	rower_central_set_rx_filter(saved_cfg.rx_mode, saved_cfg.rx_name,
				    saved_cfg.pf550_name, saved_cfg.pm5_name, saved_cfg.ftms_name);
	dual_adv_apply_radio_cfg(saved_cfg.out_enable_mask,
				 saved_cfg.pf550_name, saved_cfg.pm5_name, saved_cfg.ftms_name);
	ant_fec_apply_cfg((saved_cfg.out_enable_mask & FL_CFG_OUT_ANT) != 0u, saved_cfg.ant_dev_num);

	char hw_id[17];
	format_hw_id(hw_id);
	LOG_INF("=== PF550_Z v%s (git=%s branch=%s built=%s) HW=%s | Tri-BLE 2M/21.25ms/lat0/SDC-RX10/+8dBm + HR + FlightLog + 10s WDT + Indep ANT+ %u + 15m Sleep ===",
		PF550_FW_VERSION, PF550_GIT_SHA, PF550_GIT_BRANCH, PF550_BUILD_TIME, hw_id,
		saved_cfg.ant_dev_num);

	/* Initialize ANT+ stack before bt_enable() for clean MPSL radio coexistence */
	int err = ant_fec_init();
	if (err) {
		LOG_ERR("ant_fec_init failed (err %d) — continuing BLE only", err);
	}

	err = bt_enable(NULL);
	if (err) {
		LOG_ERR("bt_enable failed (err %d)", err);
		fatal_fault = true;
		while (1) {
			status_led_update(LED_MODE_ERROR, k_uptime_get_32());
			k_msleep(20);
		}
	}

	pf550_service_init(on_pf550_app_write);
	static const struct ble_sync_ops sync_ops = {
		.format_sys_json = sync_op_format_sys_json,
		.wake_rower      = sync_op_wake_rower,
		.apply_cfg       = sync_op_apply_cfg,
		.sim_ctrl        = sync_op_sim_ctrl,
	};
	ble_sync_init(&sync_ops);

	err = dual_adv_init(on_dual_adv_conn);
	if (err) {
		LOG_ERR("dual_adv_init failed (err %d)", err);
		fatal_fault = true;
		while (1) {
			status_led_update(LED_MODE_ERROR, k_uptime_get_32());
			k_msleep(20);
		}
	}

#if IS_ENABLED(CONFIG_PF550_ENABLE_CENTRAL)
	static const struct rower_central_cbs rcbs = {
		.on_2ad1    = on_rower_2ad1,
		.on_2ad9    = on_rower_2ad9,
		.on_fd09    = on_rower_fd09,
		.on_fec2    = on_rower_fec2,
		.on_fec3    = on_rower_fec3,
		.on_fec4    = on_rower_fec4,
		.on_battery = on_rower_battery,
		.on_dis     = on_rower_dis,
		.on_state   = on_rower_state,
	};
	rower_central_init(&rcbs);
#endif

#if IS_ENABLED(CONFIG_WATCHDOG) && DT_NODE_HAS_STATUS(DT_ALIAS(watchdog0), okay)
	const struct device *wdt_dev = DEVICE_DT_GET(DT_ALIAS(watchdog0));
	int wdt_ch = -1;
	if (device_is_ready(wdt_dev)) {
		struct wdt_timeout_cfg wdt_cfg = {
			.window = { .min = 0u, .max = 10000u },
			.callback = NULL,
			.flags = WDT_FLAG_RESET_SOC,
		};
		wdt_ch = wdt_install_timeout(wdt_dev, &wdt_cfg);
		if (wdt_ch >= 0) {
			int werr = wdt_setup(wdt_dev, WDT_OPT_PAUSE_HALTED_BY_DBG);
			if (werr == 0) {
				LOG_INF("Hardware WDT armed (10s timeout -> auto-reboot + FlightLog MCU_RESET)");
			} else {
				LOG_WRN("wdt_setup failed (err %d)", werr);
				wdt_ch = -1;
			}
		}
	}
#endif

	uint32_t last_status_log = 0;

	while (1) {
#if IS_ENABLED(CONFIG_WATCHDOG) && DT_NODE_HAS_STATUS(DT_ALIAS(watchdog0), okay)
		if (wdt_ch >= 0) {
			(void)wdt_feed(wdt_dev, wdt_ch);
		}
#endif
		struct row_frame f;
		if (k_msgq_get(&row_frame_q, &f, K_MSEC(10)) == 0) {
			for (int n = 0; n < 8; n++) {
				check_rowing_activity(&f);
				diag_on_row_frame(&f);
				if (f.len >= 20u && f.data[0] == 0xFE && f.data[1] == 0x02) {
					dispatch_hr(f.data[19], f.when_ms);
				}
				if (!logged_00fe_ext && f.len > 19u && f.data[0] == 0xFE) {
					logged_00fe_ext = true;
					log_probe_hex("Probe 2AD1-FE-ext", f.data, f.len);
				}
				if (!logged_0180_sample && f.len >= 6u && f.data[0] == 0x01 && f.data[1] == 0x80) {
					logged_0180_sample = true;
					log_probe_hex("Probe 2AD1-0180", f.data, f.len);
				}
				/* 1. Forward raw 0x2AD1 to Chuandao (Identity 0) */
				struct bt_conn *pf_conn = dual_adv_ref_conn(BLE_ID_PF550);
				if (pf_conn) {
					if (pf550_service_notify_row_data(pf_conn, f.data, f.len) == 0) {
						++tx_pf550_ok;
					}
					bt_conn_unref(pf_conn);
				}
				/* 2. Feed Concept2 PM5 (Identity 1) */
				if (dual_adv_get_conn(BLE_ID_PM5)) {
					pm5_service_on_row_frame(f.data, f.len, f.when_ms);
				}
				/* 3. Feed Standard FTMS Rower (Identity 2, Scheme B) */
				if (dual_adv_get_conn(BLE_ID_FTMS)) {
					ftms_service_on_row_frame(f.data, f.len, f.when_ms);
				}
				/* 4. Feed ANT+ FE-C (Channel 0, Dev 55000) */
				ant_fec_on_row_frame(f.data, f.len, f.when_ms);
				/* 5. Feed Onboard Flight Recorder (RAM only, zero Flash erase) */
				flight_log_on_row_frame(f.data, f.len, f.when_ms);

				if (k_msgq_get(&row_frame_q, &f, K_NO_WAIT) != 0) {
					break;
				}
			}
		}

		/* Drain deferred FEC2/3/4/FD09/2AD9/BAT & Chuandao STOP safely on main thread */
		drain_aux_queue();

		/* Snapshot volatile last_rx_ms BEFORE reading now to prevent uint32 underflow */
		uint32_t lrx = last_rx_ms;
		uint32_t now = k_uptime_get_32();

		if (fc_in_drive && (now - fc_drive_t0_ms) > 2600u) {
			fc_flush_pos_trace();
		}

		/* Replay cached console START frame once if Chuandao connected after course began */
		if (active_start_len > 0 && !active_start_sent_to_pf550) {
			struct bt_conn *pf_conn = dual_adv_ref_conn(BLE_ID_PF550);
			if (pf_conn) {
				if (pf550_service_is_fec2_subscribed(pf_conn)) {
					if (pf550_fec2_sub_ms == 0) {
						pf550_fec2_sub_ms = now;
					} else if ((now - pf550_fec2_sub_ms) >= 300u) {
						if (pf550_service_notify_fec2(pf_conn, active_start_frame,
									      active_start_len) == 0) {
							active_start_sent_to_pf550 = true;
							LOG_INF("Replayed active rower START frame (%uB) to late-joining Chuandao",
								active_start_len);
						}
					}
				}
				bt_conn_unref(pf_conn);
			}
		}

		/* Clear boot-loop guard counter after 15s of stable uptime */
		if (!bootloop_cleared && (now - boot_ms) >= 15000u) {
			bootloop_cleared = true;
			nrf_power_gpregret_set(NRF_POWER, 1, BOOTLOOP_GPREGRET_MAGIC);
		}

		/* Runtime desk simulator (active when sim_enabled && no real rower subscribed) */
		if (sim_enabled && !rower_central_is_subscribed()) {
			feed_simulated_telemetry(now);
			lrx = last_rx_ms;
		}

		/* 12-second silence watchdog on real rower (signed delta prevents race underflow) */
#if IS_ENABLED(CONFIG_PF550_ENABLE_CENTRAL)
		if (rower_central_is_subscribed() && !sim_enabled) {
			uint32_t ref_ms = ((int32_t)(lrx - subscribed_at_ms) > 0) ? lrx : subscribed_at_ms;
			if ((int32_t)(now - ref_ms) > (int32_t)ROWER_SILENCE_MS) {
				LOG_WRN("Real rower 2AD1 silent for >12s -> reconnecting");
				flight_log_on_rower_silence_wd(now);
				rower_central_disconnect();
			}
		}
#endif

		update_relay_lifecycle(now);

		struct ble_sync_tick_ctx sctx = {
			.now_ms           = now,
			.rower_sub        = rower_central_is_subscribed(),
			.rower_conn_busy  = rower_central_is_connecting(),
			.grace_active     = grace_active,
			.wait_off         = rower_central_is_waiting_off(),
			.flash_busy       = flight_log_is_flushing(),
			.sim_active       = (sim_enabled && !sim_paused),
			.stop_since_act   = stop_since_act,
			.last_stop_ms       = last_global_stop_ms,
			.last_activity_ms   = last_activity_ms,
			.last_start_ms      = last_start_ms,
			.rower_sub_since_ms = subscribed_at_ms,
		};
		ble_sync_tick(&sctx);

		bool rower_live = (lrx != 0) && ((int32_t)(now - lrx) < 4000);
		pm5_service_tick(now, rower_live);
		ftms_service_tick(now, rower_live);

		/* 4-Way Sync: ErgData verified user STOP -> notify Rower + Chuandao + FTMS + ANT+ */
		uint8_t stop_cmd[11];
		if (pm5_service_take_rower_stop_request(stop_cmd, now)) {
			trigger_global_stop(STOP_ORIGIN_ERGDATA, stop_cmd, sizeof(stop_cmd));
		}

		/* 11-State PWM Soft-Glow Blue LED */
		status_led_update(compute_led_mode(now, rower_live), now);

		/* Runtime HW pad reset (GND + 017 held LOW >= 1s -> reset CFG, flash LED, reboot) */
		if (poll_hw_pad_reset(now)) {
			LOG_WRN("HW_RESET: runtime GND+017 -> resetting persisted CFG & rebooting");
			(void)flight_log_reset_cfg();
			flight_log_event(FL_EV_WRN, "HW_RESET: runtime GND+017 cleared persisted CFG");
			flight_log_request_flush(false, 0u);
			struct fl_persisted_cfg def_cfg;
			flight_log_get_cfg(&def_cfg);
			sync_op_apply_cfg(&def_cfg);
			ble_sync_set_idle_delay_s(def_cfg.sync_idle_s);
			for (int i = 0; i < 10; i++) {
#if IS_ENABLED(CONFIG_WATCHDOG) && DT_NODE_HAS_STATUS(DT_ALIAS(watchdog0), okay)
				if (wdt_ch >= 0) {
					(void)wdt_feed(wdt_dev, wdt_ch);
				}
#endif
				status_led_update(LED_MODE_ERROR, (uint32_t)(i * 60u));
				k_msleep(60);
			}
			for (int i = 0; i < 20 && flight_log_is_flushing(); i++) {
#if IS_ENABLED(CONFIG_WATCHDOG) && DT_NODE_HAS_STATUS(DT_ALIAS(watchdog0), okay)
				if (wdt_ch >= 0) {
					(void)wdt_feed(wdt_dev, wdt_ch);
				}
#endif
				k_msleep(25);
			}
			sys_reboot(SYS_REBOOT_COLD);
		}

		/* Periodic diagnostic heartbeat every 5 seconds */
		if (now - last_status_log >= 5000u) {
			last_status_log = now;
			uint8_t cur_hr = get_live_hr_bpm(now);
			bool pf_c = dual_adv_get_conn(BLE_ID_PF550) != NULL;
			bool pm_c = dual_adv_get_conn(BLE_ID_PM5) != NULL;
			bool ft_c = dual_adv_get_conn(BLE_ID_FTMS) != NULL;
			bool ant_c = ant_fec_is_open();

			struct fl_tick_input fl_in = {
				.now_ms = now,
				.rx_total = rx_frames_total,
				.tx_pf550_total = tx_pf550_ok,
				.row_drops_total = row_drops,
				.aux_drops_total = aux_drops,
				.pf550_skips_total = pf550_service_get_tx_skips(),
				.live_hr = cur_hr,
				.rower_up = rower_central_is_subscribed(),
				.pf550_conn = pf_c,
				.pm5_conn = pm_c,
				.ftms_conn = ft_c,
				.ant_open = ant_c,
			};
			flight_log_on_5s_tick(&fl_in);

			LOG_INF("STAT rower=%s(sr=%u) hr=%u rx=%u drop=%u/%u | PF550=%s tx=%u | PM5=%s csafe=%u curves=%u | FTMS=%s tx=%u | ANT=%s ticks=%u",
				sim_enabled ? "SIM" : rower_central_state_str(),
				rower_central_get_scan_reports(),
				cur_hr,
				rx_frames_total,
				row_drops,
				aux_drops,
				pf_c ? "CONN" : (relay_active ? "ADV" : "OFF"),
				tx_pf550_ok,
				pm_c ? "CONN" : (relay_active ? "ADV" : "OFF"),
				pm5_service_get_csafe_rx(),
				pm5_service_get_curves_sent(),
				ft_c ? "CONN" : (relay_active ? "ADV" : "OFF"),
				ftms_service_get_tx_ok(),
				ant_c ? "OPEN" : "OFF",
				ant_fec_get_tx_ticks());
		}
	}

	return 0;
}
