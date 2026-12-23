#include "ftms_service.h"
#include "app_config.h"
#include "dual_adv.h"

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/bluetooth/gatt.h>

LOG_MODULE_REGISTER(ftms_svc, LOG_LEVEL_INF);

static struct bt_conn *ftms_conn;
static uint32_t ftms_tx_ok;

/* FTMS Scheme B (Pure Follower): follows physical rower/Chuandao/ErgData start/stop,
 * never propagates local MyWhoosh Control Point Reset/Pause/Stop upward. */
static bool     have_baseline;
static uint16_t stroke_baseline;
static uint32_t meter_baseline;
static uint32_t session_start_ms;
static uint32_t last_push_ms;

static uint8_t  cur_spm;
static uint16_t cur_strokes;
static uint32_t cur_meters;
static uint16_t cur_pace_sec;
static uint16_t cur_watts;
static int16_t  cur_resist = 10;
static uint32_t watts_sum;
static uint32_t watts_samples;
static uint16_t elapsed_sec;
static bool     started_notified;

#define FTMS_HR_TIMEOUT_MS 10000u
static uint8_t  cur_hr;
static uint32_t last_hr_ms;

static uint8_t cp_rsp_buf[3];
static struct bt_gatt_indicate_params cp_ind_params;
static atomic_t cp_ind_busy = ATOMIC_INIT(0);

/* Deferred FTMS Control Point queue (never call bt_gatt_notify/indicate from BT RX thread) */
struct ftms_cp_req {
	uint8_t opcode;
	uint8_t param;
};
K_MSGQ_DEFINE(ftms_cp_q, sizeof(struct ftms_cp_req), 8, 4);

static const char ftms_mfg[]   = "Powerfun";
static const char ftms_model[] = "PF550-FTMS-Row";
static const char ftms_fw[]    = "2.0.0";

/*
 * Fitness Machine Feature (0x2ACC): 8 bytes LE
 *   Machine Features (4B): 0x00004E86
 *     bit 1  (0x0002): Cadence / Stroke Rate
 *     bit 2  (0x0004): Total Distance
 *     bit 7  (0x0080): Resistance Level
 *     bit 9  (0x0200): Expended Energy
 *     bit 10 (0x0400): Heart Rate Measurement
 *     bit 11 (0x0800): Elapsed Time
 *     bit 14 (0x4000): Power Measurement
 *   Target Setting Features (4B): 0x00000000
 */
static const uint8_t ftms_feature_val[8] = {
	0x86, 0x4E, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00,
};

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

static bool is_ftms_conn(struct bt_conn *conn)
{
	struct bt_conn_info info;
	return conn && bt_conn_get_info(conn, &info) == 0 && info.id == BLE_ID_FTMS;
}

static ssize_t read_ftms_primary_service(struct bt_conn *conn,
					 const struct bt_gatt_attr *attr,
					 void *buf, uint16_t len, uint16_t offset)
{
	if (!is_ftms_conn(conn)) {
		return BT_GATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
	}
	return bt_gatt_attr_read_service(conn, attr, buf, len, offset);
}

#define FTMS_PRIMARY_SERVICE(_service) \
	BT_GATT_ATTRIBUTE(BT_UUID_GATT_PRIMARY, BT_GATT_PERM_READ, \
			  read_ftms_primary_service, NULL, (void *)_service)

static ssize_t read_str(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			void *buf, uint16_t len, uint16_t offset)
{
	const char *s = attr->user_data;
	return bt_gatt_attr_read(conn, attr, buf, len, offset, s, strlen(s));
}

static ssize_t read_feature(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			    void *buf, uint16_t len, uint16_t offset)
{
	return bt_gatt_attr_read(conn, attr, buf, len, offset,
				 ftms_feature_val, sizeof(ftms_feature_val));
}

static ssize_t read_train_status(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				 void *buf, uint16_t len, uint16_t offset)
{
	uint8_t val[2] = { 0x00, (cur_spm > 0 || cur_watts > 0) ? 0x0D : 0x01 };
	return bt_gatt_attr_read(conn, attr, buf, len, offset, val, sizeof(val));
}

static void ftms_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	LOG_INF("FTMS CCCD handle=0x%04x value=0x%04x", attr ? attr->handle : 0, value);
}

static void cp_indicate_cb(struct bt_conn *conn, struct bt_gatt_indicate_params *params, uint8_t err)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(params);
	atomic_clear(&cp_ind_busy);
	if (err) {
		LOG_WRN("FTMS CP indicate err=%u", err);
	}
}

/* Forward declaration of GATT service for status notifications */
extern const struct bt_gatt_service_static z_ftms_std_svc;

static void notify_ftms_status(struct bt_conn *conn, const uint8_t *val, uint16_t len)
{
	if (!conn) {
		return;
	}
	const struct bt_gatt_attr *st_attr = pf_svc_find_attr(&z_ftms_std_svc, BT_UUID_FTMS_STATUS);
	if (st_attr && bt_gatt_is_subscribed(conn, st_attr, BT_GATT_CCC_NOTIFY)) {
		(void)bt_gatt_notify(conn, st_attr, val, len);
	}
}

static void notify_training_status(struct bt_conn *conn, uint8_t status_byte)
{
	if (!conn) {
		return;
	}
	const struct bt_gatt_attr *ts_attr = pf_svc_find_attr(&z_ftms_std_svc, BT_UUID_FTMS_TRAIN_STAT);
	if (ts_attr && bt_gatt_is_subscribed(conn, ts_attr, BT_GATT_CCC_NOTIFY)) {
		uint8_t val[2] = { 0x00, status_byte };
		(void)bt_gatt_notify(conn, ts_attr, val, sizeof(val));
	}
}

static void reset_local_session(void)
{
	have_baseline = false;
	session_start_ms = 0;
	cur_spm = 0;
	cur_strokes = 0;
	cur_meters = 0;
	cur_pace_sec = 0;
	cur_watts = 0;
	elapsed_sec = 0;
	watts_sum = 0;
	watts_samples = 0;
	started_notified = false;
}

static ssize_t on_write_ftms_cp(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);

	if (!is_ftms_conn(conn)) {
		return BT_GATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
	}
	if (len == 0) {
		return 0;
	}

	const uint8_t *d = buf;
	struct ftms_cp_req req = {
		.opcode = d[0],
		.param = (len >= 2) ? d[1] : 0x00,
	};
	LOG_INF("FTMS CP RX opcode=0x%02x param=0x%02x len=%u (Scheme B: local only)",
		req.opcode, req.param, len);
	(void)k_msgq_put(&ftms_cp_q, &req, K_NO_WAIT);
	return len;
}

static void flush_ftms_cp_tx(struct bt_conn *conn)
{
	struct ftms_cp_req req;
	const struct bt_gatt_attr *cp_attr = pf_svc_find_attr(&z_ftms_std_svc, BT_UUID_FTMS_CTRL_POINT);

	while (!atomic_get(&cp_ind_busy) && k_msgq_get(&ftms_cp_q, &req, K_NO_WAIT) == 0) {
		if (req.opcode == 0x01) {
			/* Reset (local FTMS session only — never disturbs rower/Chuandao/ErgData) */
			reset_local_session();
			uint8_t st = 0x01;
			notify_ftms_status(conn, &st, 1);
		} else if (req.opcode == 0x07) {
			/* Start or Resume (local) */
			uint8_t st = 0x04;
			notify_ftms_status(conn, &st, 1);
			notify_training_status(conn, 0x0D);
			started_notified = true;
		} else if (req.opcode == 0x08) {
			/* Stop (0x01) or Pause (0x02) — strictly local per Scheme B */
			uint8_t st[2] = { 0x02, (req.param == 0x02) ? 0x02 : 0x01 };
			notify_ftms_status(conn, st, sizeof(st));
			notify_training_status(conn, 0x01);
			if (req.param != 0x02) {
				reset_local_session();
			}
		}

		/* Standard FTMS Control Point Response: [0x80, RequestOpCode, Result=0x01 (Success)] */
		cp_rsp_buf[0] = 0x80;
		cp_rsp_buf[1] = req.opcode;
		cp_rsp_buf[2] = 0x01;

		if (cp_attr && bt_gatt_is_subscribed(conn, cp_attr, BT_GATT_CCC_INDICATE)) {
			if (!atomic_cas(&cp_ind_busy, 0, 1)) {
				return;
			}
			memset(&cp_ind_params, 0, sizeof(cp_ind_params));
			cp_ind_params.attr = cp_attr;
			cp_ind_params.func = cp_indicate_cb;
			cp_ind_params.data = cp_rsp_buf;
			cp_ind_params.len = sizeof(cp_rsp_buf);
			int err = bt_gatt_indicate(conn, &cp_ind_params);
			if (err) {
				atomic_clear(&cp_ind_busy);
				LOG_WRN("FTMS CP bt_gatt_indicate err=%d", err);
			}
			/* Wait for indication confirmation before popping next CP request */
			return;
		}
	}
}

/* 1. Standard Device Information Service (0x180A) for Identity 2 (sorted last via z_ prefix) */
BT_GATT_SERVICE_DEFINE(z_ftms_dis_svc,
	FTMS_PRIMARY_SERVICE(BT_UUID_DIS),
	BT_GATT_CHARACTERISTIC(BT_UUID_DIS_MANUFACTURER_NAME, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_str, NULL, (void *)ftms_mfg),
	BT_GATT_CHARACTERISTIC(BT_UUID_DIS_MODEL_NUMBER, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_str, NULL, (void *)ftms_model),
	BT_GATT_CHARACTERISTIC(BT_UUID_DIS_FIRMWARE_REVISION, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_str, NULL, (void *)ftms_fw),
);

/* 2. Standard Fitness Machine Service (0x1826) for Identity 2 (MyWhoosh / EXR / Kinomap) */
BT_GATT_SERVICE_DEFINE(z_ftms_std_svc,
	FTMS_PRIMARY_SERVICE(BT_UUID_FTMS_SVC),
	BT_GATT_CHARACTERISTIC(BT_UUID_FTMS_FEATURE,
			       BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ,
			       read_feature, NULL, NULL),
	BT_GATT_CHARACTERISTIC(BT_UUID_FTMS_ROWER_DATA,
			       BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE,
			       NULL, NULL, NULL),
	BT_GATT_CCC(ftms_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CHARACTERISTIC(BT_UUID_FTMS_TRAIN_STAT,
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_READ,
			       read_train_status, NULL, NULL),
	BT_GATT_CCC(ftms_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CHARACTERISTIC(BT_UUID_FTMS_CTRL_POINT,
			       BT_GATT_CHRC_WRITE | BT_GATT_CHRC_INDICATE,
			       BT_GATT_PERM_WRITE,
			       NULL, on_write_ftms_cp, NULL),
	BT_GATT_CCC(ftms_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CHARACTERISTIC(BT_UUID_FTMS_STATUS,
			       BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE,
			       NULL, NULL, NULL),
	BT_GATT_CCC(ftms_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

static uint8_t ftms_get_live_hr(uint32_t now_ms)
{
	if (cur_hr >= 30u && cur_hr <= 240u && last_hr_ms != 0u &&
	    (now_ms - last_hr_ms) < FTMS_HR_TIMEOUT_MS) {
		return cur_hr;
	}
	return 0u;
}

static void push_standard_rower_data(struct bt_conn *conn, uint32_t now_ms)
{
	const struct bt_gatt_attr *attr = pf_svc_find_attr(&z_ftms_std_svc, BT_UUID_FTMS_ROWER_DATA);
	if (!attr || !bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
		return;
	}

	/*
	 * 100% Bluetooth SIG Standard FTMS Rower Data (0x2AD1):
	 *   No HR (20B, Flags = 0x08FC):
	 *     Bit 0=0: Stroke Rate (1B, 0.5/min) + Stroke Count (2B)
	 *     Bit 2=1: Total Distance (3B, uint24, m)
	 *     Bit 3=1: Instantaneous Pace (2B, uint16, s/500m)
	 *     Bit 4=1: Average Pace (2B, uint16, s/500m)
	 *     Bit 5=1: Instantaneous Power (2B, sint16, W)
	 *     Bit 6=1: Average Power (2B, sint16, W)
	 *     Bit 7=1: Resistance Level (2B, sint16)
	 *     Bit 11=1: Elapsed Time (2B, uint16, s)
	 *   With HR & MTU >= 24 (21B, Flags = 0x0AFC): adds Bit 9 Heart Rate (1B) before Elapsed Time.
	 *   With HR & MTU < 24  (19B, Flags = 0x0A7C): omits Resistance Level so packet stays <= 20B.
	 */
	uint8_t pkt[21];
	uint16_t spm_half = (uint16_t)cur_spm * 2u;
	if (spm_half > 255u) {
		spm_half = 255u;
	}

	uint16_t avg_pace = cur_pace_sec;
	if (cur_meters >= 5u && elapsed_sec > 0) {
		uint32_t ap = ((uint32_t)elapsed_sec * 500u + cur_meters / 2u) / cur_meters;
		avg_pace = (uint16_t)(ap > 65535u ? 65535u : ap);
	}
	uint16_t avg_watts = watts_samples ? (uint16_t)(watts_sum / watts_samples) : cur_watts;
	uint8_t live_hr = ftms_get_live_hr(now_ms);
	uint16_t mtu = bt_gatt_get_mtu(conn);

	uint16_t flags = 0x08FC;
	bool include_resist = true;
	bool include_hr = (live_hr > 0u);
	if (include_hr) {
		flags |= 0x0200u; /* Bit 9: Heart Rate */
		if (mtu < 24u) {
			flags &= (uint16_t)~0x0080u; /* Drop Bit 7 Resistance to fit MTU=23 */
			include_resist = false;
		}
	}

	size_t off = 0;
	put_u16(pkt + off, flags);      off += 2;
	pkt[off++] = (uint8_t)spm_half;
	put_u16(pkt + off, cur_strokes); off += 2;
	put_u24(pkt + off, cur_meters);  off += 3;
	put_u16(pkt + off, cur_pace_sec); off += 2;
	put_u16(pkt + off, avg_pace);    off += 2;
	put_u16(pkt + off, cur_watts);   off += 2;
	put_u16(pkt + off, avg_watts);   off += 2;
	if (include_resist) {
		put_u16(pkt + off, (uint16_t)cur_resist); off += 2;
	}
	if (include_hr) {
		pkt[off++] = live_hr;
	}
	put_u16(pkt + off, elapsed_sec); off += 2;

	if (bt_gatt_notify(conn, attr, pkt, off) == 0) {
		++ftms_tx_ok;
	}

	if (!started_notified && (cur_spm > 0 || cur_watts > 0)) {
		uint8_t st = 0x04; /* Started or Resumed by the User */
		notify_ftms_status(conn, &st, 1);
		notify_training_status(conn, 0x0D);
		started_notified = true;
	}
}

void ftms_service_on_conn(struct bt_conn *conn, bool connected)
{
	k_msgq_purge(&ftms_cp_q);
	atomic_clear(&cp_ind_busy);
	if (connected) {
		ftms_conn = conn;
		reset_local_session();
		last_push_ms = 0;
	} else if (ftms_conn == conn) {
		ftms_conn = NULL;
	}
}

void ftms_service_on_global_stop(void)
{
	reset_local_session();
	struct bt_conn *conn = dual_adv_ref_conn(BLE_ID_FTMS);
	if (conn) {
		uint8_t st[2] = { 0x02, 0x01 }; /* Stopped by user */
		notify_ftms_status(conn, st, sizeof(st));
		notify_training_status(conn, 0x01); /* Idle */
		push_standard_rower_data(conn, k_uptime_get_32());
		LOG_INF("FTMS synced to global STOP (2ADA=02 01, 2AD3=Idle)");
		bt_conn_unref(conn);
	}
}

void ftms_service_on_hr(uint8_t bpm, uint32_t now_ms)
{
	if (bpm == 0u) {
		cur_hr = 0u;
		last_hr_ms = 0u;
	} else if (bpm >= 30u && bpm <= 240u) {
		cur_hr = bpm;
		last_hr_ms = now_ms;
	}
}

void ftms_service_on_row_frame(const uint8_t *p, uint8_t len, uint32_t now_ms)
{
	if (len < 19 || p[0] != 0xFE || (p[1] != 0x00 && p[1] != 0x02)) {
		return;
	}

	uint8_t spm = p[2];
	uint16_t raw_strokes = (uint16_t)(p[3] | (p[4] << 8));
	uint32_t raw_meters  = (uint32_t)p[6] | ((uint32_t)p[7] << 8) | ((uint32_t)p[8] << 16);
	uint16_t pace_sec    = (uint16_t)(p[9] | (p[10] << 8));
	int16_t  w           = (int16_t)(p[13] | (p[14] << 8));
	uint16_t drag        = (uint16_t)(p[17] | (p[18] << 8));

	if (!have_baseline ||
	    raw_strokes < stroke_baseline ||
	    raw_meters + 5u < meter_baseline) {
		meter_baseline = raw_meters;
		stroke_baseline = raw_strokes;
		have_baseline = true;
		session_start_ms = 0;
		elapsed_sec = 0;
		watts_sum = 0;
		watts_samples = 0;
		started_notified = false;
	}

	cur_spm = spm;
	cur_strokes = (uint16_t)(raw_strokes - stroke_baseline);
	cur_meters  = (raw_meters > meter_baseline) ? (raw_meters - meter_baseline) : 0;
	cur_pace_sec = (pace_sec >= 8u && pace_sec < 65535u) ? pace_sec : 0;
	cur_watts = (w > 0) ? (uint16_t)w : 0;
	if (drag > 0 && drag < 500) {
		cur_resist = (int16_t)((drag + 5u) / 10u);
		if (cur_resist < 1) {
			cur_resist = 1;
		}
	}

	if (cur_spm > 0 || cur_watts > 0) {
		if (session_start_ms == 0) {
			session_start_ms = now_ms;
		}
		elapsed_sec = (uint16_t)((now_ms - session_start_ms) / 1000u);
		if (cur_watts > 0) {
			watts_sum += cur_watts;
			++watts_samples;
		}
	}
}

void ftms_service_tick(uint32_t now_ms, bool rower_live)
{
	struct bt_conn *conn = dual_adv_ref_conn(BLE_ID_FTMS);
	if (!conn) {
		k_msgq_purge(&ftms_cp_q);
		return;
	}

	flush_ftms_cp_tx(conn);

	if (now_ms - last_push_ms < 500u) {
		bt_conn_unref(conn);
		return;
	}
	last_push_ms = now_ms;

	if (!rower_live) {
		cur_spm = 0;
		cur_watts = 0;
		cur_pace_sec = 0;
	}

	push_standard_rower_data(conn, now_ms);
	bt_conn_unref(conn);
}

uint32_t ftms_service_get_tx_ok(void)
{
	return ftms_tx_ok;
}
