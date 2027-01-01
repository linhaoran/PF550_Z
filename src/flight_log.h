#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <zephyr/sys/util.h>

#if IS_ENABLED(CONFIG_SHELL)
#include <zephyr/shell/shell.h>
#endif

/* ---------- 9-Condition Fault Vault Bitmask (B2 Protection Triggers) ---------- */
#define FL_FAULT_ROWER_DISC   BIT(0) /* Mid-workout / recent-activity rower disconnect (non-sleep) */
#define FL_FAULT_ROWER_SILENT BIT(1) /* 12s 2AD1 silence watchdog triggered */
#define FL_FAULT_LINK_STALL   BIT(2) /* Active rowing: >=2 consecutive 5s windows with drx < 65 */
#define FL_FAULT_STROKE_LAG   BIT(3) /* >=2 consecutive strokes dt > 4.2s while spm >= 16 */
#define FL_FAULT_Q_OVERFLOW   BIT(4) /* row_drops/aux_drops > 0 or pf550_skips >= 50 */
#define FL_FAULT_MAIN_JITTER  BIT(5) /* Main loop 5s tick actual dt > 5.30s */
#define FL_FAULT_PERIPH_0X08  BIT(6) /* Mid-workout peripheral 0x08 timeout / GATT disc error */
#define FL_FAULT_HR_FROZEN    BIT(7) /* >=3min & avgW>=80W: HR present & unchanged >=60 strokes */
#define FL_FAULT_MCU_RESET    BIT(8) /* Hardware reset cause = WDT / CPU lockup / SW reset */

/* Per-sample 16-bit flags */
#define FL_SFLAG_ACTIVE       BIT(0)
#define FL_SFLAG_PF550_CONN   BIT(1)
#define FL_SFLAG_PM5_CONN     BIT(2)
#define FL_SFLAG_FTMS_CONN    BIT(3)
#define FL_SFLAG_ANT_OPEN     BIT(4)
#define FL_SFLAG_JITTER       BIT(5)
#define FL_SFLAG_LOW_DRX      BIT(6)
#define FL_SFLAG_STROKE_LAG   BIT(7)
#define FL_SFLAG_PF_SKIP      BIT(8)
#define FL_SFLAG_HR_FROZEN    BIT(9)
#define FL_SFLAG_CURVE_INTERP BIT(10)

#if IS_ENABLED(CONFIG_PF550_LOG_PROFILE_COACH)
#define PF550_LOG_PROFILE_NAME "COACH"
#else
#define PF550_LOG_PROFILE_NAME "DEBUG"
#endif

/* A-zone event severity levels */
enum fl_ev_level {
	FL_EV_INF   = 0,
	FL_EV_WRN   = 1,
	FL_EV_ERR   = 2,
	FL_EV_FAULT = 3,
};

/* Snapshot passed every 5s from main loop */
struct fl_tick_input {
	uint32_t now_ms;
	uint32_t rx_total;
	uint32_t tx_pf550_total;
	uint32_t row_drops_total;
	uint32_t aux_drops_total;
	uint32_t pf550_skips_total;
	uint8_t  live_hr;
	bool     rower_up;
	bool     pf550_conn;
	bool     pm5_conn;
	bool     ftms_conn;
	bool     ant_open;
};

/**
 * Initialize A/B1/B2 flash partitions, read hardware reset cause, and start
 * low-priority flash flush workqueue. Safe to call early in main().
 */
int flight_log_init(void);

/**
 * Append a compact lifecycle event into A-zone RAM staging buffer (non-blocking).
 */
void flight_log_event(enum fl_ev_level level, const char *fmt, ...) __printf_like(2, 3);

/**
 * Feed decoded 0x00FE rower telemetry frame (lightweight RAM tracking only).
 */
void flight_log_on_row_frame(const uint8_t *data, uint8_t len, uint32_t now_ms);

/**
 * Feed decoded FEC2 stroke summary frame (41 00 / 41 0B) for stroke-interval & HR-freeze detection.
 */
void flight_log_on_fec2_stroke(uint32_t meters, uint8_t hr, uint32_t now_ms);

/**
 * Feed decoded FEC2 handle position (40 00 / 40 0B) for per-stroke max drive length in COACH profile.
 */
void flight_log_on_fec2_pos(uint16_t pos);

/**
 * Called every ~5s from main loop to record a 16-byte B-zone sample and run fault checks.
 */
void flight_log_on_5s_tick(const struct fl_tick_input *in);

/**
 * Lifecycle hooks for fault classification & safe Flash flushing (never erases while rowing).
 */
void flight_log_on_rower_disc(uint8_t reason, bool expected_idle_sleep, uint32_t now_ms);
void flight_log_on_rower_silence_wd(uint32_t now_ms);
void flight_log_on_rower_disc_error(const char *what);
void flight_log_on_periph_disc(uint8_t ble_id, uint8_t reason, uint32_t now_ms);
void flight_log_on_workout_stop(const char *origin, uint32_t now_ms);
void flight_log_on_idle_sleep(uint32_t now_ms);

/**
 * Request an asynchronous flush of staged A-zone events (and B-zone session if force_session).
 */
void flight_log_request_flush(bool flush_session, uint32_t delay_ms);

/**
 * Returns true while an async Flash session flush is pending or running.
 */
bool flight_log_is_flushing(void);

/**
 * Returns true if a rowing workout session is currently active in RAM.
 */
bool flight_log_is_active(void);

/* ---------- Wall-Clock Sync (3-tier priority: App/PF550-Sync > Rower FEC2 > unchecked/notime) ---------- */
#define FL_EPOCH_MIN        1700000000u       /* >= this value in fl_sess_hdr.start_time means UTC Unix epoch */
#define FL_TZ_UNKNOWN       ((int8_t)-128)    /* unsynced wall clock (start_time holds uptime_s or 0) */
#define FL_TZ_UNCHECKED     ((int8_t)-127)    /* rower console epoch failed watermark check -> *_unchecked */
#define FL_TZ_ROWER         ((int8_t)-126)    /* P2 rower console RTC (UTC+8 assumed, upgradeable by P1) */

int  flight_log_set_clock(uint32_t unix_s, int8_t tz_qhr);
int  flight_log_set_clock_from_rower(uint32_t unix_s);
bool flight_log_get_clock(uint32_t *epoch_out, int8_t *tz_out);

/* ---------- Lightweight Persisted Runtime Config (A-Zone CFG records, zero DTS change) ---------- */
#define FL_CFG_RX_MAX_LEN        24u
#define FL_CFG_PF550_MAX_LEN     15u
#define FL_CFG_PM5_MAX_LEN       24u
#define FL_CFG_FTMS_MAX_LEN      15u

#define FL_CFG_RX_MODE_WILDCARD  0u
#define FL_CFG_RX_MODE_EXACT     1u

#define FL_CFG_OUT_PF550         BIT(0)
#define FL_CFG_OUT_PM5           BIT(1)
#define FL_CFG_OUT_FTMS          BIT(2)
#define FL_CFG_OUT_ANT           BIT(3)
#define FL_CFG_OUT_ALL           0x0Fu

struct fl_persisted_cfg {
	uint16_t idle_timeout_s; /* 0 or 60..3600 (default CONFIG_PF550_IDLE_TIMEOUT_SEC) */
	uint8_t  led_dim;        /* 0=normal, 1=night 20%, 2=night off (alerts only) */
	uint16_t sync_idle_s;    /* 30..300 (default 60) */
	uint8_t  rx_mode;        /* 0=wildcard (*,?), 1=exact */
	char     rx_name[FL_CFG_RX_MAX_LEN + 1];
	uint8_t  out_enable_mask; /* FL_CFG_OUT_* bitmask (default FL_CFG_OUT_ALL) */
	char     pf550_name[FL_CFG_PF550_MAX_LEN + 1];
	char     pm5_name[FL_CFG_PM5_MAX_LEN + 1];
	char     ftms_name[FL_CFG_FTMS_MAX_LEN + 1];
	uint16_t ant_dev_num;    /* 1..65535 (default CONFIG_PF550_ANT_DEVICE_NUM) */
};

void flight_log_cfg_set_defaults(struct fl_persisted_cfg *out);
bool flight_log_cfg_validate(const struct fl_persisted_cfg *cfg);
void flight_log_get_cfg(struct fl_persisted_cfg *out);
int  flight_log_save_cfg(const struct fl_persisted_cfg *cfg);
int  flight_log_reset_cfg(void);

/* ---------- Binary / JSON Query Helpers for BLE Sync Service v2 (src/ble_sync.c) ---------- */
struct fl_sync_sess_info {
	uint8_t  hdr_raw[64]; /* 64B fl_sess_hdr with resolved real start_time & tz_qhr */
	uint8_t  is_coach;    /* 1 = COACH (64B stroke), 0 = DEBUG (16B sample) */
	uint8_t  ring_id;     /* 0 = COACH/B1, 1 = B2 fault vault */
	uint8_t  start_pg;
	uint8_t  rec_size;    /* 64 or 16 */
	uint16_t rec_count;
};

int flight_log_sync_format_stat_json(char *buf, size_t len);
int flight_log_sync_iter_list_json(bool (*cb)(const char *chunk, void *ctx), void *ctx);
int flight_log_sync_iter_events(size_t max_count,
				bool (*cb)(const char *line, void *ctx), void *ctx);
int flight_log_sync_find_session(uint32_t session_id, struct fl_sync_sess_info *out);
int flight_log_sync_read_records(const struct fl_sync_sess_info *info,
				 uint16_t start_idx, uint16_t count, void *dst);
int flight_log_sync_flush_now(char *json_out, size_t len);
int flight_log_sync_clear(const char *target, char *json_out, size_t len);

#if IS_ENABLED(CONFIG_SHELL)
int flight_log_shell_stat(const struct shell *sh);
int flight_log_shell_events(const struct shell *sh, size_t max_count);
int flight_log_shell_list(const struct shell *sh);
int flight_log_shell_dump(const struct shell *sh, const char *arg1, const char *arg2);
int flight_log_shell_flush(const struct shell *sh);
int flight_log_shell_clear(const struct shell *sh, const char *target);
#endif
