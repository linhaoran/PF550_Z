#include "pf550_service.h"
#include "app_config.h"
#include "dual_adv.h"
#include "flight_log.h"

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/bluetooth/gatt.h>

LOG_MODULE_REGISTER(pf550_svc, LOG_LEVEL_INF);

static pf550_write_cb_t upstream_write_cb;
static uint8_t battery_pct = 100;
static bool dump_enabled;

/* Mirrored Device Information strings (populated live from physical PF-R550 console) */
#define DIS_MAX_LEN 32
static char dis_bufs[PF550_DIS_COUNT][DIS_MAX_LEN] = {
	[PF550_DIS_MFG]   = "Powerfun",
	[PF550_DIS_MODEL] = "PF-R550",
	[PF550_DIS_HW]    = "1.0",
	[PF550_DIS_FW]    = "1.0.0",
	[PF550_DIS_SW]    = "1.0.0",
};

static uint8_t cp_ind_buf[32];
static struct bt_gatt_indicate_params cp_ind_params;
static atomic_t cp_ind_busy = ATOMIC_INIT(0);

/* Non-blocking TX backpressure guard for high-rate Chuandao notifications */
#define PF550_MAX_TX_INFLIGHT 16
static atomic_t tx_inflight = ATOMIC_INIT(0);
static atomic_t tx_conn_gen = ATOMIC_INIT(0);
static atomic_t tx_skip_count = ATOMIC_INIT(0);

static void on_tx_notify_done(struct bt_conn *conn, void *user_data)
{
	ARG_UNUSED(conn);
	if ((atomic_val_t)POINTER_TO_UINT(user_data) == atomic_get(&tx_conn_gen)) {
		atomic_val_t cur = atomic_get(&tx_inflight);
		while (cur > 0 && !atomic_cas(&tx_inflight, cur, cur - 1)) {
			cur = atomic_get(&tx_inflight);
		}
	}
}

static int notify_guarded(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			  const uint8_t *data, uint16_t len, bool droppable)
{
	if (droppable && atomic_get(&tx_inflight) >= PF550_MAX_TX_INFLIGHT) {
		atomic_inc(&tx_skip_count);
		return -ENOBUFS;
	}
	atomic_val_t gen = atomic_get(&tx_conn_gen);
	atomic_inc(&tx_inflight);

	struct bt_gatt_notify_params params = {
		.attr = attr,
		.data = data,
		.len = len,
		.func = on_tx_notify_done,
		.user_data = UINT_TO_POINTER((unsigned int)gen),
	};
	int err = bt_gatt_notify_cb(conn, &params);
	if (err) {
		on_tx_notify_done(conn, UINT_TO_POINTER((unsigned int)gen));
	}
	return err;
}

static ssize_t read_dis_str(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			    void *buf, uint16_t len, uint16_t offset)
{
	const char *s = attr->user_data;
	return bt_gatt_attr_read(conn, attr, buf, len, offset, s, strlen(s));
}

static ssize_t read_battery(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			    void *buf, uint16_t len, uint16_t offset)
{
	return bt_gatt_attr_read(conn, attr, buf, len, offset, &battery_pct, sizeof(battery_pct));
}

#define PF550_CCC_CB(name) \
	static void ccc_##name(const struct bt_gatt_attr *attr, uint16_t value) \
	{ \
		ARG_UNUSED(attr); \
		LOG_INF("PF-R550 CCCD " #name "=0x%04x", value); \
	}

PF550_CCC_CB(2a19)
PF550_CCC_CB(2ad1)
PF550_CCC_CB(2ad9)
PF550_CCC_CB(fd09)
PF550_CCC_CB(fec2)
PF550_CCC_CB(fec3)
PF550_CCC_CB(fec4)

static void log_hex(const char *tag, const uint8_t *buf, uint16_t len)
{
	char hex[72];
	size_t pos = 0;
	for (uint16_t i = 0; i < len && pos + 3 < sizeof(hex); i++) {
		pos += snprintk(hex + pos, sizeof(hex) - pos, "%02X ", buf[i]);
	}
	LOG_INF("%s len=%u: %s", tag, len, hex);
}

static bool is_pf550_conn(struct bt_conn *conn)
{
	struct bt_conn_info info;
	return conn && bt_conn_get_info(conn, &info) == 0 && info.id == BLE_ID_PF550;
}

static ssize_t on_write_cp(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			   const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);
	if (!is_pf550_conn(conn)) {
		return BT_GATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
	}
	log_hex("PF-R550 RX 2AD9", buf, len);
	if (upstream_write_cb && len > 0) {
		upstream_write_cb(PF550_CHAR_CP_2AD9, buf, len);
	}
	return len;
}

static ssize_t on_write_fd0a(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			     const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);
	if (!is_pf550_conn(conn)) {
		return BT_GATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
	}
	log_hex("PF-R550 RX FD0A", buf, len);
	if (upstream_write_cb && len > 0) {
		upstream_write_cb(PF550_CHAR_FD0A, buf, len);
	}
	return len;
}

static ssize_t on_write_fec1(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			     const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);
	if (!is_pf550_conn(conn)) {
		return BT_GATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
	}
	log_hex("PF-R550 RX FEC1", buf, len);
	/* Time-sync frames from Chuandao App: 7B frame 0x23 <0x00|0x0B> <local_ts_le4> ...
	 * Note: Chuandao App / rower protocol transmits CST (UTC+8) local seconds as a pseudo-epoch
	 * (true_utc + 28800), so normalize back to standard UTC.
	 *   - 0x23 0x00: P1 trusted phone wall-clock sync -> flight_log_set_clock()
	 *   - 0x23 0x0B: workout-end echo of rower console RTC (may drift!) -> P2 flight_log_set_clock_from_rower()
	 *     so a subsequent PF550-Sync TIME command can retroactively correct it. */
	if (buf && len >= 6) {
		const uint8_t *p = (const uint8_t *)buf;
		if (p[0] == 0x23 && (p[1] == 0x00 || p[1] == 0x0B)) {
			uint32_t ts = (uint32_t)p[2] | ((uint32_t)p[3] << 8) |
				      ((uint32_t)p[4] << 16) | ((uint32_t)p[5] << 24);
			if (ts >= 28800u) {
				if (p[1] == 0x0B) {
					(void)flight_log_set_clock_from_rower(ts - 28800u);
				} else {
					(void)flight_log_set_clock(ts - 28800u, 32);
				}
			}
		}
	}
	if (upstream_write_cb && len > 0) {
		upstream_write_cb(PF550_CHAR_FEC1, buf, len);
	}
	return len;
}

static ssize_t on_write_fec5(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			     const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);
	if (!is_pf550_conn(conn)) {
		return BT_GATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
	}
	log_hex("PF-R550 RX FEC5", buf, len);
	if (upstream_write_cb && len > 0) {
		upstream_write_cb(PF550_CHAR_FEC5, buf, len);
	}
	return len;
}

static ssize_t read_pf550_primary_service(struct bt_conn *conn,
					  const struct bt_gatt_attr *attr,
					  void *buf, uint16_t len, uint16_t offset)
{
	if (!is_pf550_conn(conn)) {
		return BT_GATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
	}
	return bt_gatt_attr_read_service(conn, attr, buf, len, offset);
}

#define PF550_PRIMARY_SERVICE(_service) \
	BT_GATT_ATTRIBUTE(BT_UUID_GATT_PRIMARY, BT_GATT_PERM_READ, \
			  read_pf550_primary_service, NULL, (void *)_service)

/* 1. Battery Service (0x180F) */
BT_GATT_SERVICE_DEFINE(pf550_bas_svc,
	PF550_PRIMARY_SERVICE(BT_UUID_BAS),
	BT_GATT_CHARACTERISTIC(BT_UUID_BAS_BATTERY_LEVEL,
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_READ,
			       read_battery, NULL, &battery_pct),
	BT_GATT_CCC(ccc_2a19, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

/* 2. Device Information Service (0x180A) */
BT_GATT_SERVICE_DEFINE(pf550_dis_svc,
	PF550_PRIMARY_SERVICE(BT_UUID_DIS),
	BT_GATT_CHARACTERISTIC(BT_UUID_DIS_MANUFACTURER_NAME, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_dis_str, NULL, dis_bufs[PF550_DIS_MFG]),
	BT_GATT_CHARACTERISTIC(BT_UUID_DIS_MODEL_NUMBER, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_dis_str, NULL, dis_bufs[PF550_DIS_MODEL]),
	BT_GATT_CHARACTERISTIC(BT_UUID_DIS_HARDWARE_REVISION, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_dis_str, NULL, dis_bufs[PF550_DIS_HW]),
	BT_GATT_CHARACTERISTIC(BT_UUID_DIS_FIRMWARE_REVISION, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_dis_str, NULL, dis_bufs[PF550_DIS_FW]),
	BT_GATT_CHARACTERISTIC(BT_UUID_DIS_SOFTWARE_REVISION, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_dis_str, NULL, dis_bufs[PF550_DIS_SW]),
);

/* 3. Fitness Machine Service (0x1826) */
BT_GATT_SERVICE_DEFINE(pf550_ftms_svc,
	PF550_PRIMARY_SERVICE(BT_UUID_FTMS_SVC),
	BT_GATT_CHARACTERISTIC(BT_UUID_FTMS_ROWER_DATA,
			       BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE,
			       NULL, NULL, NULL),
	BT_GATT_CCC(ccc_2ad1, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CHARACTERISTIC(BT_UUID_FTMS_CTRL_POINT,
			       BT_GATT_CHRC_WRITE | BT_GATT_CHRC_INDICATE,
			       BT_GATT_PERM_WRITE,
			       NULL, on_write_cp, NULL),
	BT_GATT_CCC(ccc_2ad9, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

/* 4. Auxiliary Service (0xFD00) */
BT_GATT_SERVICE_DEFINE(pf550_fd00_svc,
	PF550_PRIMARY_SERVICE(BT_UUID_PF_FD00_SVC),
	BT_GATT_CHARACTERISTIC(BT_UUID_PF_FD09,
			       BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE,
			       NULL, NULL, NULL),
	BT_GATT_CCC(ccc_fd09, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CHARACTERISTIC(BT_UUID_PF_FD0A,
			       BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_WRITE,
			       NULL, on_write_fd0a, NULL),
);

/* 5. PF-R550 Private Control Service (7bc4fec0-034b-469e-9150-241de1ec037d) */
BT_GATT_SERVICE_DEFINE(pf550_priv_svc,
	PF550_PRIMARY_SERVICE(BT_UUID_PF_SVC),
	BT_GATT_CHARACTERISTIC(BT_UUID_PF_FEC1,
			       BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_WRITE,
			       NULL, on_write_fec1, NULL),
	BT_GATT_CHARACTERISTIC(BT_UUID_PF_FEC2,
			       BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE,
			       NULL, NULL, NULL),
	BT_GATT_CCC(ccc_fec2, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CHARACTERISTIC(BT_UUID_PF_FEC3,
			       BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE,
			       NULL, NULL, NULL),
	BT_GATT_CCC(ccc_fec3, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CHARACTERISTIC(BT_UUID_PF_FEC4,
			       BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE,
			       NULL, NULL, NULL),
	BT_GATT_CCC(ccc_fec4, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CHARACTERISTIC(BT_UUID_PF_FEC5,
			       BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_WRITE,
			       NULL, on_write_fec5, NULL),
);

void pf550_service_init(pf550_write_cb_t write_cb)
{
	upstream_write_cb = write_cb;
}

void pf550_service_on_conn(bool connected)
{
	ARG_UNUSED(connected);
	atomic_inc(&tx_conn_gen);
	atomic_set(&tx_inflight, 0);
	atomic_clear(&cp_ind_busy);
}

void pf550_service_set_dis(enum pf550_dis_field field, const uint8_t *data, uint16_t len)
{
	if (field >= PF550_DIS_COUNT || !data || len == 0) {
		return;
	}
	uint16_t n = len >= DIS_MAX_LEN ? (DIS_MAX_LEN - 1) : len;
	memcpy(dis_bufs[field], data, n);
	dis_bufs[field][n] = '\0';
	LOG_INF("Mirrored DIS[%u] = \"%s\"", (unsigned)field, dis_bufs[field]);
}

int pf550_service_notify_row_data(struct bt_conn *conn, const uint8_t *data, uint16_t len)
{
	if (!conn || !data || len == 0) {
		return -EINVAL;
	}
	const struct bt_gatt_attr *attr = pf_svc_find_attr(&pf550_ftms_svc, BT_UUID_FTMS_ROWER_DATA);
	if (!attr || !bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
		return -EACCES;
	}
	uint16_t mtu = bt_gatt_get_mtu(conn);
	if (len + 3 > mtu) {
		static uint32_t last_mtu_log;
		uint32_t now = k_uptime_get_32();
		if (now - last_mtu_log > 5000u) {
			last_mtu_log = now;
			LOG_WRN("PF-R550 2AD1 drop: len=%u+3 > mtu=%u", len, mtu);
		}
		return -EMSGSIZE;
	}
	if (dump_enabled) {
		log_hex("PF-R550 TX 2AD1", data, len);
	}
	int err = notify_guarded(conn, attr, data, len, true);
	if (err && err != -ENOBUFS) {
		LOG_WRN("PF-R550 2AD1 notify err=%d (len=%u mtu=%u)", err, len, mtu);
	}
	return err;
}

static void on_cp_indicate_done(struct bt_conn *conn, struct bt_gatt_indicate_params *params,
				uint8_t err)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(params);
	atomic_clear(&cp_ind_busy);
	if (err) {
		LOG_WRN("PF-R550 2AD9 indicate err=%u", err);
	}
}

int pf550_service_indicate_cp(struct bt_conn *conn, const uint8_t *data, uint16_t len)
{
	if (!conn || !data || len == 0 || len > sizeof(cp_ind_buf)) {
		return -EINVAL;
	}
	const struct bt_gatt_attr *attr = pf_svc_find_attr(&pf550_ftms_svc, BT_UUID_FTMS_CTRL_POINT);
	if (!attr || !bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_INDICATE)) {
		return 0;
	}
	if (!atomic_cas(&cp_ind_busy, 0, 1)) {
		return -EBUSY;
	}
	memcpy(cp_ind_buf, data, len);
	memset(&cp_ind_params, 0, sizeof(cp_ind_params));
	cp_ind_params.attr = attr;
	cp_ind_params.func = on_cp_indicate_done;
	cp_ind_params.data = cp_ind_buf;
	cp_ind_params.len = len;
	int err = bt_gatt_indicate(conn, &cp_ind_params);
	if (err) {
		atomic_clear(&cp_ind_busy);
	}
	return err;
}

static int notify_svc_char(struct bt_conn *conn, const struct bt_gatt_service_static *svc,
			   const struct bt_uuid *uuid, const char *tag,
			   const uint8_t *data, uint16_t len, bool droppable)
{
	if (!conn || !data || len == 0) {
		return -EINVAL;
	}
	const struct bt_gatt_attr *attr = pf_svc_find_attr(svc, uuid);
	if (!attr || !bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
		return 0;
	}
	uint16_t mtu = bt_gatt_get_mtu(conn);
	if (len + 3u > mtu) {
		return -EMSGSIZE;
	}
	if (dump_enabled) {
		log_hex(tag, data, len);
	}
	return notify_guarded(conn, attr, data, len, droppable);
}

int pf550_service_notify_fd09(struct bt_conn *conn, const uint8_t *data, uint16_t len)
{
	return notify_svc_char(conn, &pf550_fd00_svc, BT_UUID_PF_FD09, "PF-R550 TX FD09", data, len, false);
}

int pf550_service_notify_fec2(struct bt_conn *conn, const uint8_t *data, uint16_t len)
{
	/* High-rate handle-position frames (0x40 xx) are droppable under Chuandao stall;
	 * workout START/STOP (0x20..0x2F) and stroke summary (0x41) are always delivered. */
	bool droppable = (data && len >= 1 && data[0] == 0x40);
	return notify_svc_char(conn, &pf550_priv_svc, BT_UUID_PF_FEC2, "PF-R550 TX FEC2", data, len, droppable);
}

int pf550_service_notify_fec3(struct bt_conn *conn, const uint8_t *data, uint16_t len)
{
	/* FEC3 carries end-of-workout summary records (2 frames); never drop under backpressure */
	return notify_svc_char(conn, &pf550_priv_svc, BT_UUID_PF_FEC3, "PF-R550 TX FEC3", data, len, false);
}

int pf550_service_notify_fec4(struct bt_conn *conn, const uint8_t *data, uint16_t len)
{
	return notify_svc_char(conn, &pf550_priv_svc, BT_UUID_PF_FEC4, "PF-R550 TX FEC4", data, len, false);
}

bool pf550_service_is_fec2_subscribed(struct bt_conn *conn)
{
	if (!conn) {
		return false;
	}
	const struct bt_gatt_attr *attr = pf_svc_find_attr(&pf550_priv_svc, BT_UUID_PF_FEC2);
	return attr && bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY);
}

void pf550_service_set_battery(struct bt_conn *conn, uint8_t pct)
{
	battery_pct = pct;
	if (!conn) {
		return;
	}
	const struct bt_gatt_attr *attr = pf_svc_find_attr(&pf550_bas_svc, BT_UUID_BAS_BATTERY_LEVEL);
	if (attr && bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
		(void)bt_gatt_notify(conn, attr, &battery_pct, sizeof(battery_pct));
	}
}

void pf550_service_set_dump(bool enable)
{
	dump_enabled = enable;
}

uint32_t pf550_service_get_tx_skips(void)
{
	return (uint32_t)atomic_get(&tx_skip_count);
}
