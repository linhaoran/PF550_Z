#include "pm5_service.h"
#include "app_config.h"
#include "dual_adv.h"
#include "flight_log.h"

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/bluetooth/gatt.h>

LOG_MODULE_REGISTER(pm5_svc, LOG_LEVEL_INF);

#define PM5_FORCE_SCALE_TENTH_LBF 2.248f
#define PM5_SMOOTH_FORCE_CURVE    1
#define PM5_MAX_CURVE_PTS         80
#define PM5_CURVE_MISSING_VAL     0xFFFFu

static const char pm5_model[]  = "PM5";
static const char pm5_serial[] = "430550012";
static const char pm5_hw_rev[] = "468";
static const char pm5_fw_rev[] = "8200-000468-459.099";
static const char pm5_mfg[]    = "Concept2";
static const uint8_t pm5_erg_type = 0x00;

/* Runtime connection & session state */
static struct bt_conn *erg_conn;
static uint8_t  sample_rate_code = 1; /* 0=1s, 1=500ms, 2=250ms, 3=100ms */
static uint8_t  hr_belt_info[6];
static uint32_t last_status_push_ms;
static uint32_t last_3e_ms;
static uint32_t session_start_ms;
static uint32_t elapsed_cs;

static uint8_t  cur_spm;
static uint16_t raw_strokes;
static uint32_t raw_meters;
static uint16_t stroke_baseline;
static uint32_t meter_baseline;
static bool     have_baseline;
static uint16_t cur_strokes;
static uint32_t cur_meters;
static uint16_t cur_pace_sec;
static uint16_t cur_watts;
static uint32_t watts_sum;
static uint32_t watts_samples;
static uint32_t drag_sum;
static uint32_t drag_samples;
static uint16_t cur_drag = 120;

#define PM5_HR_TIMEOUT_MS 10000u
static uint8_t  cur_hr;
static uint32_t last_hr_ms;
static uint32_t hr_sum;
static uint32_t hr_samples;
static uint8_t  hr_min = 255u;
static uint8_t  hr_max;
static uint8_t  hr_last;

static bool     summary_sent;
static bool     pending_end_summary;
static uint8_t  summary_step;
static uint32_t summary_next_ms;
static uint16_t sum_log_date, sum_log_time;
static uint8_t  sum_avg_spm, sum_avg_drag;
static uint8_t  sum_avg_hr, sum_end_hr, sum_min_hr, sum_max_hr;
static uint16_t sum_avg_watts, sum_tot_cal, sum_avg_cal_hr, sum_avg_pace_tenths, sum_avg_speed_mms;
static uint32_t sum_elapsed_cs, sum_meters;
static bool     workout_terminated;
static uint32_t terminated_at_ms;
static uint32_t end_summary_at_ms;
static uint32_t auto_ready_at_ms;
static uint32_t post_stop_rearm_guard_ms;

/*
 * Lock-free BT RX -> main thread handoff queues/flags so workout state mutations
 * execute strictly on the main thread (zero BT RX vs main race, zero mutex deadlock).
 */
struct pm5_screen_cmd {
	uint8_t  type;
	uint8_t  val;
	uint32_t when_ms;
};
K_MSGQ_DEFINE(pm5_screen_q, sizeof(struct pm5_screen_cmd), 4, 4);
static atomic_t pending_conn_reset = ATOMIC_INIT(0);
static atomic_t pending_csafe_reset_full = ATOMIC_INIT(0);
static atomic_t pending_csafe_reset_soft = ATOMIC_INIT(0);
static atomic_t pending_erg_log_read_ms = ATOMIC_INIT(0);
static uint16_t peak_force_raw;
static uint16_t avg_force_raw;
static uint16_t max_drive_pos;
static bool     rower_active;
static uint32_t last_motion_ms;
static uint32_t last_raw_meters_seen;
static uint16_t last_raw_strokes_seen;

static uint8_t  workout_type;
static uint8_t  workout_state;
static uint8_t  interval_type = 0xFF;
static uint8_t  interval_count;
static uint8_t  operational_state = 0x01; /* 1=Ready, 2=Workout */
static uint8_t  last_screen_type;
static uint8_t  last_screen_value;
static uint16_t screen_number;
static uint32_t workout_duration;
static uint8_t  workout_duration_type;
static uint32_t split_duration;
static uint8_t  split_duration_type;
static bool     force_immediate_push;
static float    total_calories_f;
static uint32_t last_cal_ms;
static uint16_t last_pushed_stroke;
static uint32_t last_curve_push_ms;
static uint32_t erg_conn_at_ms;

static volatile bool     rower_stop_pending;
static volatile uint32_t last_rower_ts;
static volatile uint32_t last_rower_ts_ms;
static volatile bool     rower_console_start_event;
static volatile bool     rower_console_stop_event;

enum stroke_state_e {
	STROKE_WAITING_MIN_SPEED = 0,
	STROKE_ACCELERATING      = 1,
	STROKE_DRIVING           = 2,
	STROKE_DWELLING          = 3,
	STROKE_RECOVERY          = 4,
};

static enum stroke_state_e stroke_state = STROKE_WAITING_MIN_SPEED;
static uint32_t drive_start_ms;
static uint32_t drive_end_ms;
static uint16_t last_drive_ms;
static uint16_t last_recovery_ms;
static uint32_t prev_stroke_meters;
static uint16_t last_stroke_dist_cm;

static uint8_t  curve_buf[PM5_MAX_CURVE_PTS * 2];
static uint16_t curve_bytes;
static bool     curve_in_progress;
static uint8_t  curve_gap_cnt;
static uint8_t  curve_frag_cnt;
static uint8_t  curve_interp_cnt;

static void reset_curve_capture(void)
{
	memset(curve_buf, 0xFF, sizeof(curve_buf));
	curve_bytes = 0;
	curve_in_progress = false;
	curve_gap_cnt = 0;
	curve_frag_cnt = 0;
	curve_interp_cnt = 0;
}

static uint16_t completed_curve[PM5_MAX_CURVE_PTS];
static uint8_t  completed_pts;
static uint16_t completed_peak_tlbf;
static uint16_t completed_avg_tlbf;
static uint32_t curves_sent;
static uint32_t csafe_rx_count;
static volatile bool curve_log_enabled;

/* ---------- Helpers ---------- */
static inline void put_u16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFF);
	p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static inline void put_u24(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFF);
	p[1] = (uint8_t)((v >> 8) & 0xFF);
	p[2] = (uint8_t)((v >> 16) & 0xFF);
}

static inline uint16_t scale_force(uint16_t raw)
{
	float scaled = (float)raw * PM5_FORCE_SCALE_TENTH_LBF;
	if (scaled < 0.0f) {
		return 0;
	}
	if (scaled > 65535.0f) {
		return 65535;
	}
	return (uint16_t)(scaled + 0.5f);
}

static inline uint32_t status_interval_ms(void)
{
	switch (sample_rate_code) {
	case 0:  return 1000;
	case 1:  return 500;
	case 2:  return 250;
	case 3:  return 100;
	default: return 500;
	}
}

static uint8_t pm5_get_live_hr(uint32_t now_ms)
{
	if (cur_hr >= 30u && cur_hr <= 240u && last_hr_ms != 0u &&
	    (now_ms - last_hr_ms) < PM5_HR_TIMEOUT_MS) {
		return cur_hr;
	}
	return 0u;
}

/* ---------- GATT Read / Write / CCCD Callbacks ---------- */
static ssize_t read_str(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			void *buf, uint16_t len, uint16_t offset)
{
	const char *s = attr->user_data;
	return bt_gatt_attr_read(conn, attr, buf, len, offset, s, strlen(s));
}

static ssize_t read_u8(struct bt_conn *conn, const struct bt_gatt_attr *attr,
		       void *buf, uint16_t len, uint16_t offset)
{
	const uint8_t *v = attr->user_data;
	return bt_gatt_attr_read(conn, attr, buf, len, offset, v, 1);
}

static ssize_t read_hr_belt(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			    void *buf, uint16_t len, uint16_t offset)
{
	return bt_gatt_attr_read(conn, attr, buf, len, offset, hr_belt_info, sizeof(hr_belt_info));
}

static bool is_pm5_conn(struct bt_conn *conn)
{
	struct bt_conn_info info;
	return conn && bt_conn_get_info(conn, &info) == 0 && info.id == BLE_ID_PM5;
}

static ssize_t write_hr_belt(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			     const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);
	if (!is_pm5_conn(conn)) {
		return BT_GATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
	}
	uint16_t n = len > sizeof(hr_belt_info) ? sizeof(hr_belt_info) : len;
	memcpy(hr_belt_info, buf, n);
	return len;
}

extern const struct bt_gatt_service_static pm5_row_svc;

static bool pm5_client_subscribed(struct bt_conn *conn)
{
	if (!conn) {
		return false;
	}
	const struct bt_gatt_attr *a80 = pf_svc_find_attr(&pm5_row_svc, BT_UUID_C2_MULTIPLEX);
	if (a80 && bt_gatt_is_subscribed(conn, a80, BT_GATT_CCC_NOTIFY)) {
		return true;
	}
	const struct bt_gatt_attr *a31 = pf_svc_find_attr(&pm5_row_svc, BT_UUID_C2_GEN_STATUS);
	return a31 && bt_gatt_is_subscribed(conn, a31, BT_GATT_CCC_NOTIFY);
}

static ssize_t write_sample_rate(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				 const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);
	if (!is_pm5_conn(conn)) {
		return BT_GATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
	}
	erg_conn = conn;
	const uint8_t *d = buf;
	if (len >= 1 && d[0] <= 3) {
		sample_rate_code = d[0];
		LOG_INF("PM5 sample_rate_code=%u", sample_rate_code);
	}
	return len;
}

static void pm5_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	LOG_DBG("PM5 CCCD=0x%04x", value);
}

static ssize_t on_csafe_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			      const void *buf, uint16_t len, uint16_t offset, uint8_t flags);

/* ---------- Concept2 PM5 GATT Services ---------- */
static ssize_t read_pm5_primary_service(struct bt_conn *conn,
					const struct bt_gatt_attr *attr,
					void *buf, uint16_t len, uint16_t offset)
{
	if (!is_pm5_conn(conn)) {
		/* Hide Concept2 PM5 services completely from non-PM5 identities */
		return BT_GATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
	}
	return bt_gatt_attr_read_service(conn, attr, buf, len, offset);
}

#define PM5_PRIMARY_SERVICE(_service) \
	BT_GATT_ATTRIBUTE(BT_UUID_GATT_PRIMARY, BT_GATT_PERM_READ, \
			  read_pm5_primary_service, NULL, (void *)_service)

/* 1. Discovery Service (0x0000) */
BT_GATT_SERVICE_DEFINE(pm5_disc_svc,
	PM5_PRIMARY_SERVICE(BT_UUID_C2_DISC_SVC),
);

/* 2. Device Information Service (0x0010) */
BT_GATT_SERVICE_DEFINE(pm5_info_svc,
	PM5_PRIMARY_SERVICE(BT_UUID_C2_INFO_SVC),
	BT_GATT_CHARACTERISTIC(BT_UUID_C2_MODEL, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_str, NULL, (void *)pm5_model),
	BT_GATT_CHARACTERISTIC(BT_UUID_C2_SERIAL, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_str, NULL, (void *)pm5_serial),
	BT_GATT_CHARACTERISTIC(BT_UUID_C2_HW_REV, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_str, NULL, (void *)pm5_hw_rev),
	BT_GATT_CHARACTERISTIC(BT_UUID_C2_FW_REV, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_str, NULL, (void *)pm5_fw_rev),
	BT_GATT_CHARACTERISTIC(BT_UUID_C2_MFG, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_str, NULL, (void *)pm5_mfg),
	BT_GATT_CHARACTERISTIC(BT_UUID_C2_ERG_TYPE, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_u8, NULL, (void *)&pm5_erg_type),
);

/* 3. Control / CSAFE Service (0x0020) */
BT_GATT_SERVICE_DEFINE(pm5_ctrl_svc,
	PM5_PRIMARY_SERVICE(BT_UUID_C2_CTRL_SVC),
	BT_GATT_CHARACTERISTIC(BT_UUID_C2_CSAFE_RX,
			       BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_WRITE, NULL, on_csafe_write, NULL),
	BT_GATT_CHARACTERISTIC(BT_UUID_C2_CSAFE_TX,
			       BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

/* 4. Rowing Data Service (0x0030) */
BT_GATT_SERVICE_DEFINE(pm5_row_svc,
	PM5_PRIMARY_SERVICE(BT_UUID_C2_ROW_SVC),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_GEN_STATUS, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_ADD_STATUS1, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_ADD_STATUS2, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_SAMPLE_RATE,
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_READ | BT_GATT_PERM_WRITE,
			       read_u8, write_sample_rate, &sample_rate_code),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_STROKE_DATA, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_ADD_STROKE, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_SPLIT_DATA, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_ADD_SPLIT, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_END_SUMMARY, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_END_ADDSUM, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_HR_BELT,
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_READ | BT_GATT_PERM_WRITE,
			       read_hr_belt, write_hr_belt, NULL),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_END_ADDSUM2, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_FORCE_CURVE, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_ADD_STATUS3, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_LOGGED_WORK, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	BT_GATT_CHARACTERISTIC(BT_UUID_C2_MULTIPLEX, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(pm5_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

/* ---------- Notification Helpers (Direct or 0x0080 Multiplexed) ---------- */
static int push_char(struct bt_conn *conn, const struct bt_uuid *uuid,
		     uint8_t mux_id, const uint8_t *payload, uint8_t len)
{
	if (!conn) {
		return -ENOTCONN;
	}

	const struct bt_gatt_attr *attr = pf_svc_find_attr(&pm5_row_svc, uuid);
	if (attr && bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
		int err = bt_gatt_notify(conn, attr, payload, len);
		if (err) {
			LOG_WRN("PM5 notify 0x%02x err=%d", mux_id, err);
		}
		return err;
	}

	const struct bt_gatt_attr *mux_attr = pf_svc_find_attr(&pm5_row_svc, BT_UUID_C2_MULTIPLEX);
	if (!mux_attr || !bt_gatt_is_subscribed(conn, mux_attr, BT_GATT_CCC_NOTIFY)) {
		return 0;
	}

	uint8_t buf[20];
	int merr = 0;
	if (mux_id == 0x33 && len == 20) {
		buf[0] = 0x33;
		memcpy(buf + 1, payload, 4);
		memcpy(buf + 5, payload + 6, 14);
		merr = bt_gatt_notify(conn, mux_attr, buf, 19);
	} else if (mux_id == 0x35 && len == 20) {
		buf[0] = 0x35;
		memcpy(buf + 1, payload, 16);
		memcpy(buf + 17, payload + 18, 2);
		merr = bt_gatt_notify(conn, mux_attr, buf, 19);
	} else if (mux_id == 0x39 && len == 20) {
		buf[0] = 0x39;
		memcpy(buf + 1, payload, 18);
		merr = bt_gatt_notify(conn, mux_attr, buf, 19);
	} else if (mux_id == 0x3A && len == 19) {
		/* Concept2 0x0080 mux omits byte 4 (Split/Interval Type) -> 18B payload (19B total) */
		buf[0] = 0x3A;
		memcpy(buf + 1, payload, 4);
		memcpy(buf + 5, payload + 5, 14);
		merr = bt_gatt_notify(conn, mux_attr, buf, 19);
	} else if (len <= 19) {
		buf[0] = mux_id;
		memcpy(buf + 1, payload, len);
		merr = bt_gatt_notify(conn, mux_attr, buf, len + 1);
	}
	if (merr) {
		LOG_WRN("PM5 mux 0x%02x err=%d", mux_id, merr);
	}
	return merr;
}

/* Deferred CSAFE TX queue (keeps BT RX thread 100% free of blocking bt_gatt_notify!) */
struct csafe_tx_item {
	uint8_t len;
	uint8_t data[80];
};
K_MSGQ_DEFINE(csafe_tx_q, sizeof(struct csafe_tx_item), 8, 4);

static void flush_csafe_tx(struct bt_conn *conn)
{
	if (!conn) {
		return;
	}
	const struct bt_gatt_attr *tx_attr = pf_svc_find_attr(&pm5_ctrl_svc, BT_UUID_C2_CSAFE_TX);
	struct csafe_tx_item item;
	while (k_msgq_get(&csafe_tx_q, &item, K_NO_WAIT) == 0) {
		if (!tx_attr || !bt_gatt_is_subscribed(conn, tx_attr, BT_GATT_CCC_NOTIFY)) {
			continue;
		}
		for (uint8_t pos = 0; pos < item.len; pos += 20) {
			uint8_t chunk = (item.len - pos > 20) ? 20 : (item.len - pos);
			(void)bt_gatt_notify(conn, tx_attr, item.data + pos, chunk);
		}
	}
}

/* ---------- CSAFE Framing & Command Handler ---------- */
static void send_csafe_frame(struct bt_conn *conn, const uint8_t *body, uint8_t body_len)
{
	if (!conn) {
		return;
	}

	uint8_t raw[64];
	struct csafe_tx_item item;
	uint8_t n = 0;
	uint8_t csum = 0;

	uint8_t status = (rower_active || operational_state == 0x02) ? 0x05 : 0x01;
	raw[n++] = status;
	csum ^= status;
	for (uint8_t i = 0; i < body_len && n < sizeof(raw) - 2; i++) {
		raw[n++] = body[i];
		csum ^= body[i];
	}
	raw[n++] = csum;

	uint8_t o = 0;
	item.data[o++] = 0xF1;
	for (uint8_t i = 0; i < n && o < sizeof(item.data) - 3; i++) {
		uint8_t b = raw[i];
		if (b >= 0xF0 && b <= 0xF3) {
			item.data[o++] = 0xF3;
			item.data[o++] = (uint8_t)(b - 0xF0);
		} else {
			item.data[o++] = b;
		}
	}
	item.data[o++] = 0xF2;
	item.len = o;

	(void)k_msgq_put(&csafe_tx_q, &item, K_NO_WAIT);
}

static ssize_t on_csafe_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			      const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);

	static uint8_t rx_buf[96];
	static uint8_t rx_len;
	static bool in_frame;
	static bool escaped;

	if (!is_pm5_conn(conn)) {
		return BT_GATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
	}
	erg_conn = conn;
	++csafe_rx_count;
	const uint8_t *data = buf;

	for (uint16_t i = 0; i < len; i++) {
		uint8_t b = data[i];
		if (b == 0xF1) {
			in_frame = true;
			escaped = false;
			rx_len = 0;
			continue;
		}
		if (!in_frame) {
			continue;
		}
		if (b == 0xF2) {
			in_frame = false;
			if (rx_len < 2) {
				continue;
			}
			uint8_t cmd_len = rx_len - 1;
			{
				char chex[64];
				size_t cp = 0;
				for (uint8_t k = 0; k < cmd_len && k < 20 && cp + 3 < sizeof(chex); k++) {
					cp += snprintk(chex + cp, sizeof(chex) - cp, "%02X ", rx_buf[k]);
				}
				LOG_INF("PM5 CSAFE RX (%uB): %s", cmd_len, chex);
			}
			uint8_t resp[64];
			uint8_t rlen = 0;
			uint8_t p = 0;

			while (p < cmd_len && rlen < sizeof(resp) - 12) {
				uint8_t cmd = rx_buf[p++];
				if (cmd == 0x80) {
					/* GETSTATUS: status already in header */
				} else if (cmd == 0x81) {
					atomic_set(&pending_csafe_reset_full, 1);
				} else if (cmd == 0x82 || cmd == 0x86 || cmd == 0x87) {
					/* Handled passively; workout_state stays owned by main thread */
				} else if (cmd == 0x83 || cmd == 0x85) {
					/* Handled passively; main thread owns workout_state transitions */
				} else if (cmd == 0x91) { /* GETVERSION */
					resp[rlen++] = 0x91; resp[rlen++] = 7;
					resp[rlen++] = 22; resp[rlen++] = 2; resp[rlen++] = 5;
					put_u16(resp + rlen, 468); rlen += 2;
					put_u16(resp + rlen, 459); rlen += 2;
				} else if (cmd == 0x92) { /* GETID */
					resp[rlen++] = 0x92; resp[rlen++] = 5;
					memcpy(resp + rlen, "55012", 5); rlen += 5;
				} else if (cmd == 0x70 && p < cmd_len) { /* GETCAPS */
					uint8_t plen = rx_buf[p++];
					uint8_t cap = (plen >= 1 && p < cmd_len) ? rx_buf[p] : 0;
					p = (p + plen <= cmd_len) ? (p + plen) : cmd_len;
					if (cap == 0) {
						resp[rlen++] = 0x70; resp[rlen++] = 3;
						resp[rlen++] = 96; resp[rlen++] = 96; resp[rlen++] = 50;
					} else if (cap == 1) {
						resp[rlen++] = 0x70; resp[rlen++] = 2;
						resp[rlen++] = 0; resp[rlen++] = 0;
					}
				} else if (cmd == 0x93) { /* GETUNITS */
					resp[rlen++] = 0x93; resp[rlen++] = 1; resp[rlen++] = 0x00;
				} else if (cmd == 0x98) { /* GETSERIAL */
					resp[rlen++] = 0x98; resp[rlen++] = 9;
					memcpy(resp + rlen, pm5_serial, 9); rlen += 9;
				} else if (cmd == 0xA0) { /* GETTWORK */
					uint32_t total_sec = elapsed_cs / 100u;
					resp[rlen++] = 0xA0; resp[rlen++] = 3;
					resp[rlen++] = (uint8_t)(total_sec / 3600u);
					resp[rlen++] = (uint8_t)((total_sec / 60u) % 60u);
					resp[rlen++] = (uint8_t)(total_sec % 60u);
				} else if (cmd == 0xA1) { /* GETHORIZONTAL */
					uint16_t d = (uint16_t)(cur_meters > 65535u ? 65535u : cur_meters);
					resp[rlen++] = 0xA1; resp[rlen++] = 3;
					put_u16(resp + rlen, d); rlen += 2;
					resp[rlen++] = 0x24;
				} else if (cmd == 0xA3) { /* GETCALORIES */
					uint16_t cal = (uint16_t)(total_calories_f > 65535.0f ? 65535.0f : total_calories_f);
					resp[rlen++] = 0xA3; resp[rlen++] = 2;
					put_u16(resp + rlen, cal); rlen += 2;
				} else if (cmd == 0xA4) { /* GETPROGRAM */
					resp[rlen++] = 0xA4; resp[rlen++] = 2;
					resp[rlen++] = workout_type; resp[rlen++] = 0;
				} else if (cmd == 0xA6) { /* GETPACE */
					resp[rlen++] = 0xA6; resp[rlen++] = 3;
					put_u16(resp + rlen, cur_pace_sec); rlen += 2;
					resp[rlen++] = 0x39;
				} else if (cmd == 0xA7) { /* GETCADENCE */
					resp[rlen++] = 0xA7; resp[rlen++] = 3;
					resp[rlen++] = rower_active ? cur_spm : 0; resp[rlen++] = 0;
					resp[rlen++] = 0x52;
				} else if (cmd == 0xB0) { /* GETHRCUR */
					uint8_t hr_now = pm5_get_live_hr(k_uptime_get_32());
					resp[rlen++] = 0xB0; resp[rlen++] = 1;
					resp[rlen++] = hr_now;
				} else if (cmd == 0xB4) { /* GETPOWER */
					uint16_t w = rower_active ? cur_watts : 0;
					resp[rlen++] = 0xB4; resp[rlen++] = 3;
					put_u16(resp + rlen, w); rlen += 2;
					resp[rlen++] = 0x58;
				} else if (cmd == 0x20 && p < cmd_len) {
					uint8_t plen = rx_buf[p++];
					if (plen >= 3 && p + 3 <= cmd_len) {
						workout_duration_type = 0x00;
						workout_duration = ((uint32_t)rx_buf[p] * 3600u +
								    (uint32_t)rx_buf[p + 1] * 60u +
								    rx_buf[p + 2]) * 100u;
					}
					p = (p + plen <= cmd_len) ? (p + plen) : cmd_len;
				} else if (cmd == 0x21 && p < cmd_len) {
					uint8_t plen = rx_buf[p++];
					if (plen >= 2 && p + 2 <= cmd_len) {
						workout_duration_type = 0x80;
						workout_duration = (uint32_t)(rx_buf[p] | (rx_buf[p + 1] << 8));
					}
					p = (p + plen <= cmd_len) ? (p + plen) : cmd_len;
				} else if (cmd == 0x24 && p < cmd_len) {
					uint8_t plen = rx_buf[p++];
					if (plen >= 1 && p < cmd_len) {
						workout_type = rx_buf[p];
					}
					p = (p + plen <= cmd_len) ? (p + plen) : cmd_len;
				} else if (cmd == 0x1A || cmd == 0x76 || cmd == 0x77 ||
					   cmd == 0x7E || cmd == 0x7F) {
					if (p >= cmd_len) {
						break;
					}
					uint8_t sub_len = rx_buf[p++];
					uint8_t sub_end = (p + sub_len <= cmd_len) ? (p + sub_len) : cmd_len;
					uint8_t sub_resp[48];
					uint8_t sr = 0;

					while (p < sub_end && sr < sizeof(sub_resp) - 10) {
						uint8_t sc = rx_buf[p++];
						if (sc == 0x01 && p < sub_end) {
							uint8_t al = rx_buf[p++];
							if (al >= 1 && p < sub_end) {
								workout_type = rx_buf[p];
							}
							p = (p + al <= sub_end) ? (p + al) : sub_end;
						} else if (sc == 0x03 && p < sub_end) {
							uint8_t al = rx_buf[p++];
							if (al >= 5 && p + 5 <= sub_end) {
								workout_duration_type = rx_buf[p];
								workout_duration =
									((uint32_t)rx_buf[p + 1] << 24) |
									((uint32_t)rx_buf[p + 2] << 16) |
									((uint32_t)rx_buf[p + 3] << 8) |
									(uint32_t)rx_buf[p + 4];
							}
							p = (p + al <= sub_end) ? (p + al) : sub_end;
						} else if (sc == 0x05 && p < sub_end) {
							uint8_t al = rx_buf[p++];
							if (al >= 5 && p + 5 <= sub_end) {
								split_duration_type = rx_buf[p];
								split_duration =
									((uint32_t)rx_buf[p + 1] << 24) |
									((uint32_t)rx_buf[p + 2] << 16) |
									((uint32_t)rx_buf[p + 3] << 8) |
									(uint32_t)rx_buf[p + 4];
							}
							p = (p + al <= sub_end) ? (p + al) : sub_end;
						} else if (sc == 0x13 && p < sub_end) {
							uint8_t al = rx_buf[p++];
							if (al >= 2 && p + 2 <= sub_end) {
								struct pm5_screen_cmd scmd = {
									.type = rx_buf[p],
									.val = rx_buf[p + 1],
									.when_ms = k_uptime_get_32(),
								};
								last_screen_type = scmd.type;
								last_screen_value = scmd.val;
								(void)k_msgq_put(&pm5_screen_q, &scmd, K_NO_WAIT);
							}
							p = (p + al <= sub_end) ? (p + al) : sub_end;
						} else if (sc == 0x14 && p < sub_end) {
							uint8_t al = rx_buf[p++];
							if (al >= 1 && p < sub_end && rx_buf[p] == 0x01) {
								atomic_set(&pending_csafe_reset_soft, 1);
							}
							p = (p + al <= sub_end) ? (p + al) : sub_end;
						} else if (sc == 0x17 && p < sub_end) {
							uint8_t al = rx_buf[p++];
							if (al >= 1 && p < sub_end) {
								interval_count = rx_buf[p];
							}
							p = (p + al <= sub_end) ? (p + al) : sub_end;
						} else if (sc == 0x18 && p < sub_end) {
							uint8_t al = rx_buf[p++];
							if (al >= 1 && p < sub_end) {
								interval_type = rx_buf[p];
							}
							p = (p + al <= sub_end) ? (p + al) : sub_end;
						} else if (sc == 0x57 && p < sub_end) {
							uint8_t al = rx_buf[p++];
							uint8_t u = (al >= 1 && p < sub_end) ? rx_buf[p] : 0;
							p = (p + al <= sub_end) ? (p + al) : sub_end;
							sub_resp[sr++] = 0x57; sub_resp[sr++] = 7;
							sub_resp[sr++] = u;
							memset(sub_resp + sr, 0, 6); sr += 6;
						} else if (sc == 0x86) {
							sub_resp[sr++] = 0x86; sub_resp[sr++] = 2;
							sub_resp[sr++] = last_screen_type;
							sub_resp[sr++] = last_screen_value;
						} else if (sc == 0x89) {
							sub_resp[sr++] = 0x89; sub_resp[sr++] = 1;
							sub_resp[sr++] = workout_type;
						} else if (sc == 0x8D) {
							sub_resp[sr++] = 0x8D; sub_resp[sr++] = 1;
							sub_resp[sr++] = workout_state;
						} else if (sc == 0x8E) {
							sub_resp[sr++] = 0x8E; sub_resp[sr++] = 1;
							sub_resp[sr++] = interval_type;
						} else if (sc == 0x6A && p < sub_end) {
							uint8_t al = rx_buf[p++];
							p = (p + al <= sub_end) ? (p + al) : sub_end;
							sub_resp[sr++] = 0x6A; sub_resp[sr++] = 1;
							sub_resp[sr++] = 0x00;
							/* Record log-read timestamp for main-thread auto-READY transition */
							uint32_t ts = k_uptime_get_32();
							atomic_set(&pending_erg_log_read_ms, (atomic_val_t)(ts ? ts : 1u));
						} else if (sc == 0x8F) {
							sub_resp[sr++] = 0x8F; sub_resp[sr++] = 1;
							sub_resp[sr++] = operational_state;
						} else if (sc == 0x90) {
							sub_resp[sr++] = 0x90; sub_resp[sr++] = 1;
							sub_resp[sr++] = 0x00;
						} else if (sc == 0x93) {
							sub_resp[sr++] = 0x93; sub_resp[sr++] = 1;
							sub_resp[sr++] = rower_active ? 0x01 : 0x00;
						} else if (sc == 0x94) {
							sub_resp[sr++] = 0x94; sub_resp[sr++] = 1;
							sub_resp[sr++] = (uint8_t)(cur_drag > 255 ? 255 : cur_drag);
						} else if (sc == 0x99) {
							sub_resp[sr++] = 0x99; sub_resp[sr++] = 6;
							sub_resp[sr++] = 0x00; sub_resp[sr++] = 0x00;
							sub_resp[sr++] = 0x10; sub_resp[sr++] = 0x00;
							sub_resp[sr++] = 0x00; sub_resp[sr++] = 0x40;
						} else if (sc == 0x9A) {
							sub_resp[sr++] = 0x9A; sub_resp[sr++] = 1;
							sub_resp[sr++] = interval_count;
						} else if (sc == 0xA0) {
							sub_resp[sr++] = 0xA0; sub_resp[sr++] = 5;
							uint32_t t = elapsed_cs;
							sub_resp[sr++] = (uint8_t)(t & 0xFF);
							sub_resp[sr++] = (uint8_t)((t >> 8) & 0xFF);
							sub_resp[sr++] = (uint8_t)((t >> 16) & 0xFF);
							sub_resp[sr++] = (uint8_t)((t >> 24) & 0xFF);
							sub_resp[sr++] = 0;
						} else if (sc == 0xA3) {
							sub_resp[sr++] = 0xA3; sub_resp[sr++] = 5;
							uint32_t d = cur_meters * 10u;
							sub_resp[sr++] = (uint8_t)(d & 0xFF);
							sub_resp[sr++] = (uint8_t)((d >> 8) & 0xFF);
							sub_resp[sr++] = (uint8_t)((d >> 16) & 0xFF);
							sub_resp[sr++] = (uint8_t)((d >> 24) & 0xFF);
							sub_resp[sr++] = 0;
						} else if (sc == 0xB0) {
							/* CSAFE_PM_GET_TOTAL_AVG_POWER (2B watts LE) */
							uint16_t aw = watts_samples ? (uint16_t)(watts_sum / watts_samples) : cur_watts;
							sub_resp[sr++] = 0xB0; sub_resp[sr++] = 2;
							put_u16(sub_resp + sr, aw);
							sr += 2;
						} else if (sc == 0xEB) {
							sub_resp[sr++] = 0xEB; sub_resp[sr++] = 1;
							sub_resp[sr++] = 0x01;
						} else if (sc == 0x6B) {
							uint8_t al = (p < sub_end) ? rx_buf[p++] : 0;
							uint8_t req = (al >= 1 && p < sub_end) ? rx_buf[p++] : 32;
							if (al > 1) {
								p = (p + (al - 1) <= sub_end) ? (p + (al - 1)) : sub_end;
							}
							uint8_t max_pts = req / 2;
							if (max_pts > 14) {
								max_pts = 14;
							}
							uint8_t cnt = (completed_pts < max_pts) ? completed_pts : max_pts;
							sub_resp[sr++] = 0x6B;
							sub_resp[sr++] = (uint8_t)(1 + cnt * 2);
							sub_resp[sr++] = (uint8_t)(cnt * 2);
							for (uint8_t k = 0; k < cnt; k++) {
								put_u16(sub_resp + sr, completed_curve[k]);
								sr += 2;
							}
						} else if (sc < 0x80) {
							if (p < sub_end) {
								uint8_t skip = rx_buf[p++];
								p = (p + skip <= sub_end) ? (p + skip) : sub_end;
							}
						}
					}

					if (sr > 0 && rlen + 2 + sr <= sizeof(resp)) {
						resp[rlen++] = cmd;
						resp[rlen++] = sr;
						memcpy(resp + rlen, sub_resp, sr);
						rlen += sr;
					}
					p = sub_end;
				} else if (cmd < 0x80) {
					if (p < cmd_len) {
						uint8_t skip = rx_buf[p++];
						p = (p + skip <= cmd_len) ? (p + skip) : cmd_len;
					}
				}
			}

			send_csafe_frame(conn, resp, rlen);
			continue;
		}
		if (b == 0xF3) {
			escaped = true;
			continue;
		}
		if (escaped) {
			b = (uint8_t)(0xF0 + b);
			escaped = false;
		}
		if (rx_len < sizeof(rx_buf)) {
			rx_buf[rx_len++] = b;
		}
	}

	return len;
}

/* ---------- Date/Time, Force Curve & Summary Push ---------- */
static void decode_rower_datetime(uint32_t now_ms, uint16_t *out_date, uint16_t *out_time)
{
	uint32_t ts = last_rower_ts;
	if (ts > 1600000000u) {
		if (last_rower_ts_ms && now_ms > last_rower_ts_ms) {
			ts += (now_ms - last_rower_ts_ms) / 1000u;
		}
		int64_t z = (int64_t)(ts / 86400u) + 719468;
		uint32_t sod = ts % 86400u;
		int64_t era = (z >= 0 ? z : z - 146096) / 146097;
		uint32_t doe = (uint32_t)(z - era * 146097);
		uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
		int32_t  y   = (int32_t)yoe + (int32_t)(era * 400);
		uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
		uint32_t mp  = (5 * doy + 2) / 153;
		uint32_t d   = doy - (153 * mp + 2) / 5 + 1;
		uint32_t m   = mp < 10 ? mp + 3 : mp - 9;
		y += (m <= 2);
		uint32_t yr_off = (y >= 2000 && y <= 2127) ? (uint32_t)(y - 2000) : 26u;
		*out_date = (uint16_t)((yr_off << 9) | (d << 4) | m);
		*out_time = (uint16_t)(((sod / 3600u) << 8) | ((sod % 3600u) / 60u));
		return;
	}
	*out_date = (uint16_t)((26u << 9) | (19u << 4) | 12u);
	*out_time = (uint16_t)((((now_ms / 60000u) % 24u) << 8) | ((now_ms / 1000u) % 60u));
}

/* Non-blocking 7-step End-of-Workout Summary pump (zero k_msleep stalls!) */
static void start_end_of_workout_summary(uint32_t now_ms)
{
	if (summary_sent || (cur_meters == 0u && cur_strokes == 0u)) {
		summary_step = 0;
		return;
	}
	summary_sent = true;

	decode_rower_datetime(now_ms, &sum_log_date, &sum_log_time);
	sum_elapsed_cs = elapsed_cs;
	sum_meters = cur_meters;

	sum_avg_spm = cur_spm;
	if (elapsed_cs >= 100u && cur_strokes > 0) {
		uint32_t s = (uint32_t)cur_strokes * 6000u / elapsed_cs;
		sum_avg_spm = (uint8_t)(s > 99u ? 99u : (s < 1u ? 1u : s));
	}
	sum_avg_drag = drag_samples ? (uint8_t)(drag_sum / drag_samples)
				    : (uint8_t)(cur_drag > 255 ? 255 : cur_drag);
	sum_avg_watts = watts_samples ? (uint16_t)(watts_sum / watts_samples) : cur_watts;
	sum_avg_hr = hr_samples ? (uint8_t)((hr_sum + hr_samples / 2u) / hr_samples) : 0u;
	sum_end_hr = hr_samples ? hr_last : 0u;
	sum_min_hr = (hr_samples && hr_min <= 240u) ? hr_min : 0u;
	sum_max_hr = hr_samples ? hr_max : 0u;
	sum_tot_cal = (uint16_t)(total_calories_f > 65535.0f ? 65535.0f : total_calories_f);
	sum_avg_cal_hr = (uint16_t)(sum_avg_watts * 3.4416f + (sum_avg_watts > 0 ? 300.0f : 0.0f));
	sum_avg_pace_tenths = 0;
	sum_avg_speed_mms = 0;
	if (cur_meters >= 1u && elapsed_cs > 0) {
		uint64_t tenths = ((uint64_t)elapsed_cs * 50ULL + cur_meters / 2u) / cur_meters;
		sum_avg_pace_tenths = (uint16_t)(tenths > 65535ULL ? 65535ULL : tenths);
		uint64_t spd = ((uint64_t)cur_meters * 100000ULL + (elapsed_cs / 2u)) / elapsed_cs;
		sum_avg_speed_mms = (uint16_t)(spd > 65534ULL ? 65534ULL : spd);
	}

	/* Hold final workout stats intact while pumping WORKOUTEND -> Summary -> WORKOUTLOGGED */
	workout_state = 0x0A; /* WORKOUTSTATE_WORKOUTEND */
	summary_step = 1;
	summary_next_ms = now_ms;
}

static bool pump_end_of_workout_summary(struct bt_conn *conn, uint32_t now_ms)
{
	if (summary_step == 0) {
		return false;
	}
	if ((int32_t)(now_ms - summary_next_ms) < 0) {
		return true;
	}

	switch (summary_step) {
	case 1: {
		/* 0x0031 General Status: WORKOUTSTATE_WORKOUTEND (0x0A) */
		uint8_t s31[19] = {0};
		put_u24(s31 + 0, sum_elapsed_cs);
		put_u24(s31 + 3, sum_meters * 10u);
		s31[6] = workout_type; s31[7] = interval_type; s31[8] = 0x0A;
		put_u24(s31 + 11, sum_meters * 10u);
		put_u24(s31 + 14, workout_duration);
		s31[17] = workout_duration_type; s31[18] = sum_avg_drag;
		push_char(conn, BT_UUID_C2_GEN_STATUS, 0x31, s31, 19);
		break;
	}
	case 2: {
		/* 0x0037 Split/Interval Data */
		uint8_t s37[18] = {0};
		put_u24(s37 + 0, sum_elapsed_cs); put_u24(s37 + 3, sum_meters * 10u);
		put_u24(s37 + 6, sum_elapsed_cs / 10u); put_u24(s37 + 9, sum_meters);
		s37[16] = 0x00; /* Time/JustRow split */
		s37[17] = 1;
		push_char(conn, BT_UUID_C2_SPLIT_DATA, 0x37, s37, 18);
		break;
	}
	case 3: {
		/* 0x0038 Additional Split/Interval Data (with work HR + avg speed in 0.001 m/s) */
		uint8_t s38[18] = {0};
		put_u24(s38 + 0, sum_elapsed_cs); s38[3] = sum_avg_spm;
		s38[4] = sum_avg_hr; s38[5] = 0u;
		put_u16(s38 + 6, sum_avg_pace_tenths); put_u16(s38 + 8, sum_tot_cal);
		put_u16(s38 + 10, sum_avg_cal_hr); put_u16(s38 + 12, sum_avg_speed_mms);
		put_u16(s38 + 14, sum_avg_watts);
		s38[16] = sum_avg_drag; s38[17] = 1;
		push_char(conn, BT_UUID_C2_ADD_SPLIT, 0x38, s38, 18);
		break;
	}
	case 4: {
		/* 0x0039 End of Workout Summary (bytes 11..14 = End/Avg/Min/Max HR) */
		uint8_t s39[20] = {0};
		put_u16(s39 + 0, sum_log_date); put_u16(s39 + 2, sum_log_time);
		put_u24(s39 + 4, sum_elapsed_cs); put_u24(s39 + 7, sum_meters * 10u);
		s39[10] = sum_avg_spm;
		s39[11] = sum_end_hr; s39[12] = sum_avg_hr;
		s39[13] = sum_min_hr; s39[14] = sum_max_hr;
		s39[15] = sum_avg_drag; s39[17] = workout_type;
		put_u16(s39 + 18, sum_avg_pace_tenths);
		push_char(conn, BT_UUID_C2_END_SUMMARY, 0x39, s39, 20);
		break;
	}
	case 5: {
		/* 0x003A End of Workout Additional Summary 1 (mux skips byte 4 -> 18B) */
		uint8_t s3a[19] = {0};
		put_u16(s3a + 0, sum_log_date); put_u16(s3a + 2, sum_log_time);
		s3a[4] = 0x00; /* Split/Interval Type */
		put_u16(s3a + 5, 500); s3a[7] = 1;
		put_u16(s3a + 8, sum_tot_cal); put_u16(s3a + 10, sum_avg_watts);
		put_u16(s3a + 17, sum_avg_cal_hr);
		push_char(conn, BT_UUID_C2_END_ADDSUM, 0x3A, s3a, 19);
		break;
	}
	case 6: {
		/* 0x003C End of Workout Additional Summary 2 */
		uint8_t s3c[10] = {0};
		put_u16(s3c + 0, sum_log_date); put_u16(s3c + 2, sum_log_time);
		put_u16(s3c + 4, sum_avg_pace_tenths);
		s3c[9] = pm5_erg_type;
		push_char(conn, BT_UUID_C2_END_ADDSUM2, 0x3C, s3c, 10);
		break;
	}
	case 7: {
		/* 0x0031 General Status: WORKOUTSTATE_WORKOUTLOGGED (0x0C) */
		workout_state = 0x0C;
		uint8_t s31[19] = {0};
		put_u24(s31 + 0, sum_elapsed_cs);
		put_u24(s31 + 3, sum_meters * 10u);
		s31[6] = workout_type; s31[7] = interval_type; s31[8] = 0x0C;
		put_u24(s31 + 11, sum_meters * 10u);
		put_u24(s31 + 14, workout_duration);
		s31[17] = workout_duration_type; s31[18] = sum_avg_drag;
		push_char(conn, BT_UUID_C2_GEN_STATUS, 0x31, s31, 19);
		break;
	}
	case 8: {
		/* 0x003F Logged Workout (bytes 0..7 hash, 8..12 5B log addr, 13..14 2B size) */
		uint8_t s3f[15] = {0};
		put_u16(s3f + 0, sum_log_date);
		put_u16(s3f + 2, sum_log_time);
		put_u16(s3f + 4, (uint16_t)(sum_elapsed_cs & 0xFFFFu));
		put_u16(s3f + 6, (uint16_t)(sum_meters & 0xFFFFu));
		s3f[9] = 0x10;
		put_u16(s3f + 13, 64);
		push_char(conn, BT_UUID_C2_LOGGED_WORK, 0x3F, s3f, 15);

		/*
		 * Hold WORKOUTLOGGED (0x0C) briefly so ErgData completes its CSAFE 99/90/6A
		 * logbook save, then auto-transition op=2 -> op=1 (READY) once the flywheel
		 * settles so ErgData exits the live screen cleanly without coasting bounce-back.
		 */
		summary_step = 0;
		workout_state = 0x0C;
		elapsed_cs = sum_elapsed_cs;
		cur_meters = sum_meters;
		cur_spm = 0; cur_pace_sec = 0; cur_watts = 0;
		atomic_set(&pending_erg_log_read_ms, 0);
		auto_ready_at_ms = now_ms + 3500u;
		LOG_INF("PM5 SUMMARY SENT (m=%u t=%u.%02us avgW=%u avgSpm=%u cal=%u avgHR=%u maxHR=%u) -> WORKOUTLOGGED(0x0C), auto-READY armed",
			sum_meters, sum_elapsed_cs / 100u, sum_elapsed_cs % 100u,
			sum_avg_watts, sum_avg_spm, sum_tot_cal, sum_avg_hr, sum_max_hr);
		return false;
	}
	default:
		summary_step = 0;
		return false;
	}

	summary_step++;
	summary_next_ms = now_ms + 50u;
	return true;
}

static void push_force_curve_and_stroke(bool include_curve)
{
	struct bt_conn *conn = dual_adv_ref_conn(BLE_ID_PM5);
	if (!conn) {
		return;
	}
	last_pushed_stroke = cur_strokes;

	uint8_t s35[20] = {0};
	put_u24(s35 + 0, elapsed_cs);
	put_u24(s35 + 3, cur_meters * 10u);
	uint8_t drive_len_cm = 120;
	if (max_drive_pos > 100) {
		uint32_t cm = (uint32_t)max_drive_pos * 18u / 100u;
		drive_len_cm = (uint8_t)(cm < 50 ? 50 : (cm > 200 ? 200 : cm));
	}
	s35[6] = drive_len_cm;
	s35[7] = (uint8_t)((last_drive_ms / 10u) > 255u ? 255u : (last_drive_ms / 10u));
	put_u16(s35 + 8, (uint16_t)(last_recovery_ms / 10u));
	put_u16(s35 + 10, last_stroke_dist_cm);
	uint16_t peak_f = completed_peak_tlbf ? completed_peak_tlbf : scale_force(peak_force_raw);
	uint16_t avg_f  = completed_avg_tlbf  ? completed_avg_tlbf  : scale_force(avg_force_raw);
	put_u16(s35 + 12, peak_f);
	put_u16(s35 + 14, avg_f);
	put_u16(s35 + 18, cur_strokes);
	push_char(conn, BT_UUID_C2_STROKE_DATA, 0x35, s35, 20);

	uint8_t s36[15] = {0};
	put_u24(s36 + 0, elapsed_cs);
	put_u16(s36 + 3, cur_watts);
	uint16_t kcal_hr = (uint16_t)(cur_watts * 3.4416f + (cur_watts > 0 ? 300.0f : 0.0f));
	put_u16(s36 + 5, kcal_hr);
	put_u16(s36 + 7, cur_strokes);
	push_char(conn, BT_UUID_C2_ADD_STROKE, 0x36, s36, 15);

	if (!include_curve || completed_pts == 0) {
		bt_conn_unref(conn);
		return;
	}
	last_curve_push_ms = k_uptime_get_32();
	uint8_t pts = completed_pts > PM5_MAX_CURVE_PTS ? PM5_MAX_CURVE_PTS : completed_pts;
	uint8_t total_pkts = (pts + 7u) / 8u;
	if (total_pkts > 15) {
		total_pkts = 15;
	}

	uint8_t tx_errs = 0;
	for (uint8_t seq = 0; seq < total_pkts; seq++) {
		uint8_t start = seq * 8u;
		uint8_t cnt = (pts - start > 8u) ? 8u : (pts - start);
		uint8_t pkt[18];
		pkt[0] = (uint8_t)((total_pkts << 4) | (cnt & 0x0F));
		pkt[1] = seq;
		for (uint8_t j = 0; j < cnt; j++) {
			put_u16(pkt + 2 + j * 2, completed_curve[start + j]);
		}
		if (push_char(conn, BT_UUID_C2_FORCE_CURVE, 0x3D, pkt, (uint8_t)(2 + cnt * 2)) != 0) {
			++tx_errs;
		}
	}
	++curves_sent;

	if (curve_log_enabled) {
		const struct bt_gatt_attr *a3d = pf_svc_find_attr(&pm5_row_svc, BT_UUID_C2_FORCE_CURVE);
		const struct bt_gatt_attr *a80 = pf_svc_find_attr(&pm5_row_svc, BT_UUID_C2_MULTIPLEX);
		uint8_t s3d = (a3d && bt_gatt_is_subscribed(conn, a3d, BT_GATT_CCC_NOTIFY)) ? 1u : 0u;
		uint8_t s80 = (a80 && bt_gatt_is_subscribed(conn, a80, BT_GATT_CCC_NOTIFY)) ? 1u : 0u;
		LOG_INF("FC_PM5_HDR t=%u stroke=%u pts=%u drive=%u pos=%u peak=%u avg=%u pkts=%u smooth=%u frags=%u gap=%u interp=%u err=%u sub=%u%u",
			last_curve_push_ms, cur_strokes, pts, last_drive_ms, max_drive_pos,
			completed_peak_tlbf, completed_avg_tlbf, total_pkts,
			(unsigned)PM5_SMOOTH_FORCE_CURVE, curve_frag_cnt, curve_gap_cnt,
			curve_interp_cnt, tx_errs, s3d, s80);
		for (uint8_t start = 0; start < pts; start += 16u) {
			char line[140];
			size_t lp = 0;
			uint8_t end = (start + 16u < pts) ? (start + 16u) : pts;
			for (uint8_t i = start; i < end && lp + 8 < sizeof(line); i++) {
				lp += snprintk(line + lp, sizeof(line) - lp, "%s%u",
					       (i > start) ? "," : "", completed_curve[i]);
			}
			LOG_INF("FC_PM5_DAT idx=%u pts=%s", start, line);
		}
	}
	bt_conn_unref(conn);
}

static void finalize_force_curve(uint32_t now_ms)
{
	uint8_t raw_cnt = (uint8_t)(curve_bytes / 2u);
	if (raw_cnt > PM5_MAX_CURVE_PTS) {
		raw_cnt = PM5_MAX_CURVE_PTS;
	}

	uint16_t raw_pts[PM5_MAX_CURVE_PTS];
	for (uint8_t i = 0; i < raw_cnt; i++) {
		raw_pts[i] = (uint16_t)(curve_buf[i * 2u] | (curve_buf[i * 2u + 1u] << 8));
	}

	/* Trim trailing zeros and unreceived missing-fragment sentinels (prevents stale-tail bleed) */
	while (raw_cnt > 0u &&
	       (raw_pts[raw_cnt - 1u] == 0u || raw_pts[raw_cnt - 1u] == PM5_CURVE_MISSING_VAL)) {
		--raw_cnt;
	}

	/* Trim leading missing sentinels if the initial off==0 fragment was ever dropped */
	uint8_t lead = 0u;
	while (lead < raw_cnt && raw_pts[lead] == PM5_CURVE_MISSING_VAL) {
		++lead;
	}
	if (lead > 0u) {
		raw_cnt = (uint8_t)(raw_cnt - lead);
		memmove(raw_pts, raw_pts + lead, raw_cnt * sizeof(uint16_t));
	}

	if (raw_cnt < 2u) {
		reset_curve_capture();
		return;
	}

	/* Linearly interpolate interior missing-fragment runs (0xFFFF) using intact neighbors */
	uint8_t interp_cnt = 0u;
	for (uint8_t i = 0u; i < raw_cnt; ) {
		if (raw_pts[i] != PM5_CURVE_MISSING_VAL) {
			++i;
			continue;
		}
		uint8_t run_start = i;
		while (i < raw_cnt && raw_pts[i] == PM5_CURVE_MISSING_VAL) {
			++i;
		}
		uint8_t left = (uint8_t)(run_start - 1u);
		uint8_t right = i;
		uint32_t vL = raw_pts[left];
		uint32_t vR = raw_pts[right];
		uint32_t span = (uint32_t)(right - left);
		for (uint8_t k = run_start; k < right; k++) {
			uint32_t dL = (uint32_t)(k - left);
			uint32_t dR = (uint32_t)(right - k);
			raw_pts[k] = (uint16_t)((vL * dR + vR * dL + span / 2u) / span);
			++interp_cnt;
		}
	}
	curve_interp_cnt = interp_cnt;

	uint32_t sum = 0;
	uint16_t peak = 0;
	for (uint8_t i = 0; i < raw_cnt; i++) {
		uint16_t v = raw_pts[i];
#if PM5_SMOOTH_FORCE_CURVE
		if (i > 0 && i + 1 < raw_cnt) {
			v = (uint16_t)((raw_pts[i - 1] + 2u * raw_pts[i] + raw_pts[i + 1] + 2u) / 4u);
		}
#endif
		uint16_t c2v = scale_force(v);
		completed_curve[i] = c2v;
		if (c2v > peak) {
			peak = c2v;
		}
		sum += c2v;
	}
	completed_pts = raw_cnt;
	completed_peak_tlbf = peak;
	completed_avg_tlbf = (uint16_t)(sum / raw_cnt);

	if (drive_start_ms && now_ms >= drive_start_ms) {
		uint32_t d = now_ms - drive_start_ms;
		last_drive_ms = (uint16_t)(d > 2550u ? 2550u : d);
	}
	drive_end_ms = now_ms;
	stroke_state = STROKE_RECOVERY;
	curve_in_progress = false;
	curve_bytes = 0;

	if (cur_meters >= prev_stroke_meters) {
		uint32_t dm = cur_meters - prev_stroke_meters;
		last_stroke_dist_cm = (uint16_t)(dm * 100u > 65535u ? 65535u : dm * 100u);
	}
	prev_stroke_meters = cur_meters;

	push_force_curve_and_stroke(true);
	reset_curve_capture();
}

/* Apply deferred BT RX commands safely on main thread (zero concurrent state mutation) */
static void drain_pm5_rx_commands(uint32_t now_ms)
{
	if (atomic_cas(&pending_conn_reset, 1, 0)) {
		pm5_service_reset_workout(true);
		have_baseline = false;
		last_3e_ms = 0;
		force_immediate_push = true;
	}
	if (atomic_cas(&pending_csafe_reset_full, 1, 0)) {
		pm5_service_reset_workout(true);
	}
	if (atomic_cas(&pending_csafe_reset_soft, 1, 0)) {
		pm5_service_reset_workout(false);
	}

	uint32_t log_read_ts = (uint32_t)atomic_set(&pending_erg_log_read_ms, 0);
	if (log_read_ts != 0u && workout_terminated && summary_sent && operational_state == 0x02) {
		/* Wait >=1.5s after ErgData's 0x6A log read AND >=3.0s after STOP */
		uint32_t t_after_read = log_read_ts + 1500u;
		uint32_t t_min_stop   = terminated_at_ms + 3000u;
		auto_ready_at_ms = ((int32_t)(t_after_read - t_min_stop) >= 0) ? t_after_read : t_min_stop;
	}

	struct pm5_screen_cmd scmd;
	while (k_msgq_get(&pm5_screen_q, &scmd, K_NO_WAIT) == 0) {
		LOG_INF("PM5 SET_SCREENSTATE type=0x%02x val=0x%02x (op=%u term=%u)",
			scmd.type, scmd.val, operational_state, workout_terminated);
		if (scmd.type == 0x01 && (scmd.val == 0x01 || scmd.val == 0x04)) {
			workout_terminated = false;
			summary_sent = false;
			pending_end_summary = false;
			auto_ready_at_ms = 0;
			post_stop_rearm_guard_ms = 0;
			operational_state = 0x02;
			screen_number = 0x0001;
			workout_state = rower_active ? 0x01 : 0x00;
			force_immediate_push = true;
		} else if ((scmd.type == 0x01 && (scmd.val == 0x02 || scmd.val == 0x03)) ||
			   scmd.type == 0x00 || scmd.type == 0x04) {
			/*
			 * Dual Guard for ErgData STOP -> Global 4-way Sync:
			 *   Guard 1: connected >= 3000ms (filters ErgData startup handshake)
			 *   Guard 2: actual rowing progress (cur_meters > 0 || cur_strokes > 0)
			 */
			bool conn_settled = (erg_conn_at_ms != 0) &&
					    ((scmd.when_ms - erg_conn_at_ms) >= 3000u);
			bool has_progress = (cur_meters > 0u || cur_strokes > 0u);

			if (!conn_settled || !has_progress) {
				pm5_service_reset_workout(false);
			} else if (workout_terminated && summary_sent &&
				   !pending_end_summary && summary_step == 0) {
				pm5_service_reset_workout(false);
				operational_state = 0x01;
				screen_number = 0x0000;
				workout_state = 0x00;
				post_stop_rearm_guard_ms = now_ms + 3000u;
				force_immediate_push = true;
			} else {
				bool was_active = !workout_terminated && operational_state == 0x02;
				workout_terminated = true;
				terminated_at_ms = scmd.when_ms;
				rower_active = false;
				reset_curve_capture();
				if (was_active) {
					rower_stop_pending = true;
				}
				if (!summary_sent) {
					pending_end_summary = true;
					end_summary_at_ms = scmd.when_ms + 40u;
				}
			}
		}
	}
}

/* ---------- Public API ---------- */
void pm5_service_on_conn(struct bt_conn *conn, bool connected)
{
	k_msgq_purge(&csafe_tx_q);
	k_msgq_purge(&pm5_screen_q);
	atomic_set(&pending_csafe_reset_full, 0);
	atomic_set(&pending_csafe_reset_soft, 0);
	atomic_set(&pending_erg_log_read_ms, 0);
	rower_console_start_event = false;
	rower_console_stop_event = false;
	if (connected) {
		erg_conn = conn;
		erg_conn_at_ms = k_uptime_get_32();
		/* Defer full workout reset to main thread to avoid BT RX vs main race */
		atomic_set(&pending_conn_reset, 1);
	} else if (erg_conn == conn) {
		erg_conn = NULL;
		erg_conn_at_ms = 0;
	}
}

void pm5_service_reset_workout(bool clear_program)
{
	rower_console_start_event = false;
	rower_console_stop_event = false;
	session_start_ms = 0;
	elapsed_cs = 0;
	meter_baseline = raw_meters;
	stroke_baseline = raw_strokes;
	have_baseline = true;
	cur_meters = 0;
	cur_strokes = 0;
	cur_spm = 0;
	cur_pace_sec = 0;
	cur_watts = 0;
	last_pushed_stroke = 0;
	total_calories_f = 0.0f;
	last_cal_ms = 0;
	watts_sum = 0;
	watts_samples = 0;
	drag_sum = 0;
	drag_samples = 0;
	hr_sum = 0;
	hr_samples = 0;
	hr_min = 255u;
	hr_max = 0;
	hr_last = 0;
	last_motion_ms = 0;
	last_raw_meters_seen = raw_meters;
	last_raw_strokes_seen = raw_strokes;
	summary_sent = false;
	pending_end_summary = false;
	summary_step = 0;
	auto_ready_at_ms = 0;
	post_stop_rearm_guard_ms = 0;
	workout_terminated = false;
	prev_stroke_meters = 0;
	last_stroke_dist_cm = 0;
	completed_pts = 0;
	completed_peak_tlbf = 0;
	completed_avg_tlbf = 0;
	reset_curve_capture();
	workout_state = 0x00;

	if (clear_program) {
		workout_type = 0x00;
		interval_type = 0xFF;
		interval_count = 0;
		workout_duration = 0;
		workout_duration_type = 0x00;
		split_duration = 0;
		split_duration_type = 0x00;
		operational_state = 0x01;
		last_screen_type = 0x00;
		last_screen_value = 0x00;
		screen_number = 0x0000;
	}
	force_immediate_push = true;
}

void pm5_service_on_row_frame(const uint8_t *p, uint8_t len, uint32_t now_ms)
{
	if (len < 2) {
		return;
	}
	drain_pm5_rx_commands(now_ms);

	/* 1. Main FTMS frame (0xFE 0x00) */
	if (len >= 19 && p[0] == 0xFE && (p[1] == 0x00 || p[1] == 0x02)) {
		cur_spm     = p[2];
		raw_strokes = (uint16_t)(p[3] | (p[4] << 8));
		raw_meters  = (uint32_t)p[6] | ((uint32_t)p[7] << 8) | ((uint32_t)p[8] << 16);
		cur_pace_sec = (uint16_t)(p[9] | (p[10] << 8));
		int16_t w   = (int16_t)(p[13] | (p[14] << 8));
		cur_watts   = w > 0 ? (uint16_t)w : 0;
		uint16_t d  = (uint16_t)(p[17] | (p[18] << 8));
		if (d > 0 && d < 500) {
			cur_drag = d;
		}

		/*
		 * Check workout_terminated FIRST so a post-workout console counter reset to 0
		 * does NOT wipe elapsed_cs / cur_meters / WORKOUTLOGGED (0x0C) while ErgData
		 * is showing the Workout Summary screen!
		 */
		if (workout_terminated) {
			rower_active = false;
			last_cal_ms = 0;
			if ((now_ms - terminated_at_ms) > 3000u && summary_step == 0 && !pending_end_summary) {
				if (cur_spm > 0 && cur_watts > 0) {
					/* Auto-rearm on fresh strokes like a real PM5 */
					pm5_service_reset_workout(false);
					meter_baseline = raw_meters;
					stroke_baseline = raw_strokes;
					have_baseline = true;
				} else {
					meter_baseline = raw_meters;
					stroke_baseline = raw_strokes;
					return;
				}
			} else {
				return;
			}
		}

		if (!have_baseline ||
		    raw_strokes < stroke_baseline || raw_meters + 5u < meter_baseline ||
		    (raw_strokes == 0u && cur_strokes >= 1u) ||
		    (raw_meters == 0u && cur_meters >= 3u)) {
			bool ended_mid = have_baseline && !workout_terminated &&
					 operational_state == 0x02 &&
					 (cur_meters > 0u || cur_strokes > 0u);
			if (ended_mid) {
				workout_terminated = true;
				terminated_at_ms = now_ms;
				rower_active = false;
				curve_in_progress = false;
				curve_bytes = 0;
				last_cal_ms = 0;
				if (!summary_sent) {
					pending_end_summary = true;
					end_summary_at_ms = now_ms + 20u;
				}
				return;
			}
			meter_baseline = raw_meters;
			stroke_baseline = raw_strokes;
			last_raw_meters_seen = raw_meters;
			last_raw_strokes_seen = raw_strokes;
			have_baseline = true;
			session_start_ms = 0;
			elapsed_cs = 0;
			workout_state = 0x00;
		}
		cur_strokes = (uint16_t)(raw_strokes - stroke_baseline);
		cur_meters  = (raw_meters > meter_baseline) ? (raw_meters - meter_baseline) : 0;

		bool motion_now = (cur_spm > 0 || cur_watts > 0 || curve_in_progress ||
				   raw_meters > last_raw_meters_seen ||
				   raw_strokes > last_raw_strokes_seen);
		last_raw_meters_seen = raw_meters;
		last_raw_strokes_seen = raw_strokes;
		if (motion_now) {
			last_motion_ms = now_ms;
		}
		bool active = motion_now || (last_motion_ms != 0 && (now_ms - last_motion_ms) < 4000u);
		if (active) {
			if (operational_state != 0x02) {
				/* Ignore residual flywheel coasting right after auto-READY exit */
				if (post_stop_rearm_guard_ms != 0u &&
				    (int32_t)(now_ms - post_stop_rearm_guard_ms) < 0) {
					meter_baseline = raw_meters;
					stroke_baseline = raw_strokes;
					cur_meters = 0;
					cur_strokes = 0;
					rower_active = false;
					last_cal_ms = 0;
					return;
				}
				post_stop_rearm_guard_ms = 0u;
				/* Do not flip op=1 -> op=2 before ErgData subscribes and completes handshake */
				struct bt_conn *c = dual_adv_ref_conn(BLE_ID_PM5);
				bool sub_ok = pm5_client_subscribed(c);
				if (c) {
					bt_conn_unref(c);
				}
				if (!sub_ok) {
					meter_baseline = raw_meters;
					stroke_baseline = raw_strokes;
					cur_meters = 0;
					cur_strokes = 0;
					rower_active = false;
					last_cal_ms = 0;
					return;
				}
				operational_state = 0x02;
				screen_number = 0x0001;
				force_immediate_push = true;
			}
			if (session_start_ms == 0) {
				session_start_ms = now_ms;
			}
			workout_state = 0x01;
			if (last_cal_ms && now_ms > last_cal_ms && cur_watts > 0) {
				float dt_hr = (float)(now_ms - last_cal_ms) / 3600000.0f;
				total_calories_f += (cur_watts * 3.4416f + 300.0f) * dt_hr;
			}
			if (cur_watts > 0) {
				watts_sum += cur_watts;
				++watts_samples;
			}
			if (cur_drag > 0 && cur_drag < 300) {
				drag_sum += cur_drag;
				++drag_samples;
			}
			uint8_t live_hr = pm5_get_live_hr(now_ms);
			if (live_hr > 0u) {
				hr_sum += live_hr;
				++hr_samples;
				if (live_hr < hr_min) {
					hr_min = live_hr;
				}
				if (live_hr > hr_max) {
					hr_max = live_hr;
				}
				hr_last = live_hr;
			}
			last_cal_ms = now_ms;
		} else {
			last_cal_ms = 0;
		}
		rower_active = active;
		if (session_start_ms && rower_active) {
			elapsed_cs = (now_ms - session_start_ms) / 10u;
		}

		if (cur_strokes > last_pushed_stroke && !curve_in_progress &&
		    (now_ms - last_curve_push_ms) > 600u) {
			if (cur_meters >= prev_stroke_meters) {
				uint32_t dm = cur_meters - prev_stroke_meters;
				last_stroke_dist_cm = (uint16_t)(dm * 100u > 65535u ? 65535u : dm * 100u);
			}
			prev_stroke_meters = cur_meters;
			push_force_curve_and_stroke(false);
		}
		return;
	}

	/* 2. Extended summary frame (0x01 0x80) */
	if (len >= 23 && p[0] == 0x01 && p[1] == 0x80) {
		uint16_t d = (uint16_t)(p[3] | (p[4] << 8));
		if (d > 0 && d < 500) {
			cur_drag = d;
		}
		peak_force_raw = (uint16_t)(p[19] | (p[20] << 8));
		avg_force_raw  = (uint16_t)(p[21] | (p[22] << 8));
		return;
	}

	/* 3. Force curve fragment frame (0x01 0x40) */
	if (len >= 6 && p[0] == 0x01 && p[1] == 0x40) {
		if (workout_terminated) {
			return;
		}
		uint8_t blen = p[2];
		uint8_t off  = p[3];
		if (blen < 2 || 4u + blen > len) {
			return;
		}

		uint16_t last_val = (uint16_t)(p[4 + blen - 2] | (p[4 + blen - 1] << 8));

		if (off == 0) {
			if (curve_in_progress && curve_bytes >= 4) {
				finalize_force_curve(now_ms);
			}
			if (drive_end_ms && now_ms > drive_end_ms) {
				uint32_t r = now_ms - drive_end_ms;
				last_recovery_ms = (uint16_t)(r > 10000u ? 10000u : r);
			}
			reset_curve_capture();
			drive_start_ms = now_ms;
			if (session_start_ms == 0) {
				session_start_ms = now_ms;
			}
			rower_active = true;
			stroke_state = STROKE_DRIVING;
			curve_in_progress = true;
			max_drive_pos = 0;
		} else if (!curve_in_progress) {
			/* Ignore orphan terminator arriving after timeout/stop; else start clean with 0xFF leading gap */
			if (last_val == 0 && blen == 2) {
				return;
			}
			reset_curve_capture();
			drive_start_ms = now_ms;
			if (session_start_ms == 0) {
				session_start_ms = now_ms;
			}
			rower_active = true;
			stroke_state = STROKE_DRIVING;
			curve_in_progress = true;
			max_drive_pos = 0;
		}

		if (off > curve_bytes) {
			++curve_gap_cnt;
		}
		++curve_frag_cnt;

		if (off < sizeof(curve_buf)) {
			uint8_t copy_len = blen;
			if (off + copy_len > sizeof(curve_buf)) {
				copy_len = sizeof(curve_buf) - off;
			}
			memcpy(curve_buf + off, p + 4, copy_len);
			if (off + copy_len > curve_bytes) {
				curve_bytes = off + copy_len;
			}
		}

		if (last_val == 0 && curve_bytes >= 4) {
			finalize_force_curve(now_ms);
		}
	}
}

void pm5_service_on_hr(uint8_t bpm, uint32_t now_ms)
{
	if (bpm == 0u) {
		cur_hr = 0u;
		last_hr_ms = 0u;
	} else if (bpm >= 30u && bpm <= 240u) {
		cur_hr = bpm;
		last_hr_ms = now_ms;
	}
}

void pm5_service_on_fec2_frame(const uint8_t *p, uint8_t len)
{
	/* High-rate (~50Hz) handle position frames: 40 0B 00 <pos16> or 40 00 00 <pos16> */
	if (len == 5 && p[0] == 0x40) {
		uint16_t pos = (uint16_t)(p[3] | (p[4] << 8));
		if (pos > max_drive_pos) {
			max_drive_pos = pos;
		}
		return;
	}

	/* Log all non-handle-position FEC2 control/status frames for full protocol visibility */
	char hex[48];
	size_t hp = 0;
	for (uint8_t i = 0; i < len && hp + 3 < sizeof(hex); i++) {
		hp += snprintk(hex + hp, sizeof(hex) - hp, "%02X ", p[i]);
	}
	LOG_INF("Rower FEC2 len=%u: %s", len, hex);

	/* Workout state frames: 0x20..0x2F <0x00|0x0B> <state> <ts4> ... (exclude 7B 0x23 time-sync) */
	if (len >= 10 && p[0] >= 0x20 && p[0] <= 0x2F && p[0] != 0x23 &&
	    (p[1] == 0x00 || p[1] == 0x0B)) {
		uint8_t state = p[2];
		last_rower_ts = (uint32_t)p[3] | ((uint32_t)p[4] << 8) |
				((uint32_t)p[5] << 16) | ((uint32_t)p[6] << 24);
		last_rower_ts_ms = k_uptime_get_32();
		/* Rower FEC2 transmits CST (UTC+8) local pseudo-epoch; normalize to standard UTC */
		if (last_rower_ts >= 28800u) {
			(void)flight_log_set_clock_from_rower(last_rower_ts - 28800u);
		}
		if (erg_conn != NULL) {
			/* Only re-arm from WORKOUTLOGGED; never flip op=2 before ErgData's op=1 handshake! */
			if (state == 0x00 && workout_terminated) {
				rower_console_start_event = true;
			} else if (state == 0x02) {
				rower_console_stop_event = true;
			}
		}
	}
}

bool pm5_service_take_rower_stop_request(uint8_t out_cmd[11], uint32_t now_ms)
{
	if (!rower_stop_pending) {
		return false;
	}
	rower_stop_pending = false;

	uint32_t ts = last_rower_ts;
	if (last_rower_ts_ms && now_ms > last_rower_ts_ms) {
		ts += (now_ms - last_rower_ts_ms) / 1000u;
	}
	if (ts == 0) {
		ts = 0x6B263800u;
	}
	out_cmd[0] = 0x25; out_cmd[1] = 0x0B; out_cmd[2] = 0x02;
	out_cmd[3] = (uint8_t)(ts & 0xFF);
	out_cmd[4] = (uint8_t)((ts >> 8) & 0xFF);
	out_cmd[5] = (uint8_t)((ts >> 16) & 0xFF);
	out_cmd[6] = (uint8_t)((ts >> 24) & 0xFF);
	out_cmd[7] = 0x00; out_cmd[8] = 0x00; out_cmd[9] = 0xF4; out_cmd[10] = 0x01;
	return true;
}

void pm5_service_on_global_stop(uint32_t now_ms)
{
	if (workout_terminated) {
		return;
	}
	if (operational_state == 0x02 && (cur_meters > 0u || cur_strokes > 0u)) {
		workout_terminated = true;
		terminated_at_ms = now_ms;
		rower_active = false;
		reset_curve_capture();
		last_cal_ms = 0;
		if (!summary_sent) {
			pending_end_summary = true;
			end_summary_at_ms = now_ms + 20u;
		}
		LOG_INF("PM5 synced to global STOP (summary queued: m=%u t=%u.%02us)",
			cur_meters, elapsed_cs / 100u, elapsed_cs % 100u);
	}
}

void pm5_service_tick(uint32_t now_ms, bool rower_live)
{
	struct bt_conn *conn = dual_adv_ref_conn(BLE_ID_PM5);
	if (!conn) {
		k_msgq_purge(&csafe_tx_q);
		return;
	}

	/* Drain deferred BT RX CSAFE state commands & TX replies safely on main thread */
	drain_pm5_rx_commands(now_ms);
	flush_csafe_tx(conn);

	if (curve_in_progress && drive_start_ms && (now_ms - drive_start_ms) > 2500u) {
		finalize_force_curve(now_ms);
	}

	if (rower_console_start_event) {
		rower_console_start_event = false;
		if (workout_terminated || (cur_meters == 0u && cur_strokes == 0u)) {
			pm5_service_reset_workout(false);
			operational_state = 0x02;
			screen_number = 0x0001;
			workout_state = 0x00;
			LOG_INF("PM5 synced to rower START (clean 0m/0s ready)");
		}
	}

	if (rower_console_stop_event) {
		rower_console_stop_event = false;
		pm5_service_on_global_stop(now_ms);
	}

	if (pending_end_summary && (int32_t)(now_ms - end_summary_at_ms) >= 0) {
		pending_end_summary = false;
		start_end_of_workout_summary(now_ms);
		if (summary_step == 0) {
			operational_state = 0x01;
			screen_number = 0x0000;
			workout_state = 0x00;
			force_immediate_push = true;
		}
	}

	if (pump_end_of_workout_summary(conn, now_ms)) {
		bt_conn_unref(conn);
		return;
	}

	/*
	 * Auto-return to READY (op=1) once ErgData finishes CSAFE 0x6A log sync (or 3.5s fallback)
	 * AND the physical flywheel has settled (spm==0 && watts==0, or 5.0s hard cap), then apply
	 * a 3s rearm guard so flywheel coasting cannot immediately bounce ErgData back into op=2.
	 */
	if (workout_terminated && summary_sent && summary_step == 0 && !pending_end_summary &&
	    operational_state == 0x02 && auto_ready_at_ms != 0u &&
	    (int32_t)(now_ms - auto_ready_at_ms) >= 0) {
		bool flywheel_idle = (cur_spm == 0u && cur_watts == 0u);
		bool max_wait_hit  = ((int32_t)(now_ms - terminated_at_ms) >= 5000);
		if (flywheel_idle || max_wait_hit) {
			pm5_service_reset_workout(false);
			operational_state = 0x01;
			screen_number = 0x0000;
			workout_state = 0x00;
			post_stop_rearm_guard_ms = now_ms + 3000u;
			force_immediate_push = true;
			LOG_INF("PM5 auto-returned to READY(op=1) after ErgData log sync (idle=%d)",
				flywheel_idle ? 1 : 0);
		}
	}

	bool immediate = force_immediate_push;
	if (!immediate && (now_ms - last_status_push_ms < status_interval_ms())) {
		bt_conn_unref(conn);
		return;
	}
	force_immediate_push = false;
	last_status_push_ms = now_ms;

	if (!rower_live) {
		rower_active = false;
	}

	uint16_t avg_watts = watts_samples ? (uint16_t)(watts_sum / watts_samples) : cur_watts;

	/* 1. 0x0031 General Status */
	uint8_t s31[19] = {0};
	put_u24(s31 + 0, elapsed_cs);
	put_u24(s31 + 3, cur_meters * 10u);
	s31[6] = workout_type;
	s31[7] = interval_type;
	s31[8] = workout_state;
	s31[9] = rower_active ? 0x01 : 0x00;
	s31[10] = (uint8_t)stroke_state;
	put_u24(s31 + 11, cur_meters * 10u);
	put_u24(s31 + 14, workout_duration);
	s31[17] = workout_duration_type;
	s31[18] = (uint8_t)(cur_drag > 255 ? 255 : cur_drag);
	push_char(conn, BT_UUID_C2_GEN_STATUS, 0x31, s31, 19);

	/* 2. 0x0032 Additional Status 1 (official 19-byte layout -> 20B in 0x0080 mux)
	 *    Bytes 16..17 = Average Power (Watts, CSAFE_PM_GET_TOTAL_AVG_POWER)
	 *    Byte  18     = Erg Machine Type (0x00 = RowErg)
	 */
	uint8_t s32[19] = {0};
	put_u24(s32 + 0, elapsed_cs);
	uint16_t speed_mms = (rower_active && cur_pace_sec >= 8 && cur_pace_sec < 65535)
				     ? (uint16_t)((500000u + cur_pace_sec / 2u) / cur_pace_sec)
				     : 0;
	put_u16(s32 + 3, speed_mms);
	s32[5] = rower_active ? cur_spm : 0;
	uint8_t live_hr = pm5_get_live_hr(now_ms);
	s32[6] = live_hr ? live_hr : 255u;
	uint16_t pace_cs = (rower_active && cur_pace_sec >= 8 && cur_pace_sec < 655u)
				   ? (uint16_t)(cur_pace_sec * 100u)
				   : 0;
	uint16_t avg_pace_cs = pace_cs;
	if (cur_meters >= 5u && elapsed_cs > 0) {
		uint64_t tenths = ((uint64_t)elapsed_cs * 50ULL + cur_meters / 2u) / cur_meters;
		uint64_t ap = tenths * 10ULL;
		avg_pace_cs = (uint16_t)(ap > 65535ULL ? 65535ULL : ap);
	}
	put_u16(s32 + 7, pace_cs);
	put_u16(s32 + 9, avg_pace_cs);
	put_u16(s32 + 16, avg_watts);
	s32[18] = pm5_erg_type;
	push_char(conn, BT_UUID_C2_ADD_STATUS1, 0x32, s32, 19);

	/* 3. 0x0033 Additional Status 2 */
	uint8_t s33[20] = {0};
	put_u24(s33 + 0, elapsed_cs);
	s33[3] = (interval_count > 0) ? interval_count : (rower_active ? 1u : 0u);
	put_u16(s33 + 4, avg_watts);
	uint16_t tot_cal = (uint16_t)(total_calories_f > 65535.0f ? 65535.0f : total_calories_f);
	put_u16(s33 + 6, tot_cal);
	put_u16(s33 + 8, avg_pace_cs);
	put_u16(s33 + 10, avg_watts);
	put_u16(s33 + 12, tot_cal);
	put_u24(s33 + 14, elapsed_cs);
	put_u24(s33 + 17, cur_meters * 10u);
	push_char(conn, BT_UUID_C2_ADD_STATUS2, 0x33, s33, 20);

	/* 4. 0x003E Additional Status 3 (every 1s or immediate) */
	const struct bt_gatt_attr *s3e_attr = pf_svc_find_attr(&pm5_row_svc, BT_UUID_C2_ADD_STATUS3);
	if (s3e_attr && bt_gatt_is_subscribed(conn, s3e_attr, BT_GATT_CCC_NOTIFY) &&
	    (immediate || last_3e_ms == 0 || (now_ms - last_3e_ms) >= 1000u)) {
		last_3e_ms = now_ms;
		uint8_t s3e[19] = {0};
		s3e[0] = (!workout_terminated && rower_active) ? 0x02 : operational_state;
		put_u16(s3e + 2, screen_number);
		s3e[18] = 100; /* Battery % */
		(void)bt_gatt_notify(conn, s3e_attr, s3e, sizeof(s3e));
	}

	static uint32_t last_dbg_ms;
	if (now_ms - last_dbg_ms >= 5000u) {
		last_dbg_ms = now_ms;
		const struct bt_gatt_attr *a31 = pf_svc_find_attr(&pm5_row_svc, BT_UUID_C2_GEN_STATUS);
		const struct bt_gatt_attr *a32 = pf_svc_find_attr(&pm5_row_svc, BT_UUID_C2_ADD_STATUS1);
		const struct bt_gatt_attr *a33 = pf_svc_find_attr(&pm5_row_svc, BT_UUID_C2_ADD_STATUS2);
		const struct bt_gatt_attr *a3d = pf_svc_find_attr(&pm5_row_svc, BT_UUID_C2_FORCE_CURVE);
		const struct bt_gatt_attr *a3e = pf_svc_find_attr(&pm5_row_svc, BT_UUID_C2_ADD_STATUS3);
		const struct bt_gatt_attr *a3f = pf_svc_find_attr(&pm5_row_svc, BT_UUID_C2_LOGGED_WORK);
		const struct bt_gatt_attr *a80 = pf_svc_find_attr(&pm5_row_svc, BT_UUID_C2_MULTIPLEX);
		LOG_INF("PM5 DBG op=%u ws=0x%02x act=%u term=%u m=%u spm=%u pace=%u W=%u avgW=%u hr=%u sub(31=%d 32=%d 33=%d 3D=%d 3E=%d 3F=%d 80=%d)",
			operational_state, workout_state, rower_active, workout_terminated,
			cur_meters, cur_spm, cur_pace_sec, cur_watts, avg_watts, live_hr,
			a31 ? bt_gatt_is_subscribed(conn, a31, BT_GATT_CCC_NOTIFY) : 0,
			a32 ? bt_gatt_is_subscribed(conn, a32, BT_GATT_CCC_NOTIFY) : 0,
			a33 ? bt_gatt_is_subscribed(conn, a33, BT_GATT_CCC_NOTIFY) : 0,
			a3d ? bt_gatt_is_subscribed(conn, a3d, BT_GATT_CCC_NOTIFY) : 0,
			a3e ? bt_gatt_is_subscribed(conn, a3e, BT_GATT_CCC_NOTIFY) : 0,
			a3f ? bt_gatt_is_subscribed(conn, a3f, BT_GATT_CCC_NOTIFY) : 0,
			a80 ? bt_gatt_is_subscribed(conn, a80, BT_GATT_CCC_NOTIFY) : 0);
	}

	bt_conn_unref(conn);
}

bool pm5_service_has_unsaved_workout(void)
{
	return (erg_conn != NULL) && !summary_sent && !workout_terminated &&
	       operational_state == 0x02 &&
	       (cur_meters > 0u || cur_strokes > 0u);
}

bool pm5_service_is_summary_busy(void)
{
	return (erg_conn != NULL) && (pending_end_summary || summary_step > 0u);
}

uint32_t pm5_service_get_curves_sent(void)
{
	return curves_sent;
}

uint32_t pm5_service_get_csafe_rx(void)
{
	return csafe_rx_count;
}

void pm5_service_set_curve_log(bool enable)
{
	curve_log_enabled = enable;
}

bool pm5_service_get_curve_log(void)
{
	return curve_log_enabled;
}
