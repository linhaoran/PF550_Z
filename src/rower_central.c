#include "rower_central.h"
#include "app_config.h"
#include "flight_log.h"

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>

LOG_MODULE_REGISTER(rower_central, LOG_LEVEL_INF);

static struct rower_central_cbs user_cbs;
static struct bt_conn *rower_conn;
static struct k_spinlock rower_conn_lock;
static volatile bool scanning;
static volatile bool dialing;
static volatile bool subscribed_2ad1;
static volatile bool wait_console_off;
static volatile uint32_t last_rower_adv_ms;

#define ROWER_OFF_SILENCE_MS 20000u

static struct bt_conn *ref_rower_conn(void)
{
	k_spinlock_key_t key = k_spin_lock(&rower_conn_lock);
	struct bt_conn *c = rower_conn ? bt_conn_ref(rower_conn) : NULL;
	k_spin_unlock(&rower_conn_lock, key);
	return c;
}

/* Discovered service ranges */
static uint16_t ftms_start_h, ftms_end_h;
static uint16_t priv_start_h, priv_end_h, priv_max_val_h;
static uint16_t fd00_start_h, fd00_end_h;
static uint16_t bas_start_h,  bas_end_h;
static uint16_t dis_start_h,  dis_end_h;
static uint16_t gap_start_h,  gap_end_h;

/* Discovered characteristic handles + properties */
struct remote_chrc {
	uint16_t val_h;
	uint16_t ccc_h;
	uint8_t  props;
};

static struct remote_chrc ch_2ad1, ch_2ad9;
static struct remote_chrc ch_fec1, ch_fec2, ch_fec3, ch_fec4, ch_fec5;
static struct remote_chrc ch_fd09, ch_fd0a;
static struct remote_chrc ch_2a19;
static uint16_t dis_val_h[PF550_DIS_COUNT];
static uint16_t gap_ppcp_val_h;

static struct bt_gatt_discover_params disc_params;
static struct bt_gatt_read_params read_params;
static struct bt_gatt_subscribe_params sub_2ad1;
static struct bt_gatt_subscribe_params sub_fec2, sub_fec3, sub_fec4;
static struct bt_gatt_exchange_params mtu_params;

static struct k_work_delayable scan_restart_work;
static struct k_work_delayable dial_timeout_work;
static struct k_work_delayable disc_timeout_work;
static struct k_work_delayable scan_watchdog_work;
static struct k_work_delayable wait_off_check_work;
static volatile uint32_t scan_reports_total;
static uint32_t scan_reports_last_wd;

/* Runtime upstream match filter & bounded scan probe state */
#define ROWER_PROBE_MAX_ENTRIES 12u
static struct k_spinlock filter_lock;
static uint8_t rx_filter_mode; /* 0=wildcard, 1=exact */
static char rx_filter_pattern[25] = "PF-R550*";
static char rx_self_pf550_name[16] = CONFIG_PF550_ADV_NAME;
static char rx_self_pm5_name[25] = CONFIG_PM5_ADV_NAME;
static char rx_self_ftms_name[16] = CONFIG_FTMS_ADV_NAME;
static char last_rower_name[32];

static struct k_mutex probe_mutex;
static bool probe_mutex_inited;
static volatile bool probe_active;
static char probe_pattern[25];
static struct rower_scan_entry probe_entries[ROWER_PROBE_MAX_ENTRIES];
static size_t probe_count;

static bool wildcard_match(const char *pat, const char *str)
{
	if (!pat || !str) {
		return false;
	}
	const char *star = NULL;
	const char *ss = NULL;
	while (*str) {
		if (*pat == '?' || *pat == *str) {
			++pat;
			++str;
		} else if (*pat == '*') {
			star = pat++;
			ss = str;
		} else if (star) {
			pat = star + 1;
			str = ++ss;
		} else {
			return false;
		}
	}
	while (*pat == '*') {
		++pat;
	}
	return (*pat == '\0');
}

static bool is_self_adv_name_locked(const char *name)
{
	if (!name || name[0] == '\0') {
		return true;
	}
	if (strcmp(name, CONFIG_PF550_ADV_NAME) == 0 ||
	    strcmp(name, CONFIG_PM5_ADV_NAME) == 0 ||
	    strcmp(name, CONFIG_FTMS_ADV_NAME) == 0 ||
	    strcmp(name, CONFIG_PF550_SYNC_ADV_NAME) == 0 ||
	    strcmp(name, "PF-R550-RELAY") == 0) {
		return true;
	}
	if ((rx_self_pf550_name[0] != '\0' && strcmp(name, rx_self_pf550_name) == 0) ||
	    (rx_self_pm5_name[0] != '\0' && strcmp(name, rx_self_pm5_name) == 0) ||
	    (rx_self_ftms_name[0] != '\0' && strcmp(name, rx_self_ftms_name) == 0)) {
		return true;
	}
	return false;
}

static void record_probe_candidate(const char *name, int8_t rssi, const bt_addr_le_t *addr)
{
	char addr_short[18];
	bt_addr_le_to_str(addr, addr_short, sizeof(addr_short));
	/* Trim trailing " (random)" / " (public)" to fit 17B MAC string */
	char *sp = strchr(addr_short, ' ');
	if (sp) {
		*sp = '\0';
	}

	k_spinlock_key_t key = k_spin_lock(&filter_lock);
	for (size_t i = 0; i < probe_count; i++) {
		if (strcmp(probe_entries[i].name, name) == 0 &&
		    strcmp(probe_entries[i].addr, addr_short) == 0) {
			if (rssi > probe_entries[i].rssi) {
				probe_entries[i].rssi = rssi;
			}
			k_spin_unlock(&filter_lock, key);
			return;
		}
	}
	if (probe_count < ROWER_PROBE_MAX_ENTRIES) {
		struct rower_scan_entry *e = &probe_entries[probe_count++];
		memset(e, 0, sizeof(*e));
		strncpy(e->name, name, sizeof(e->name) - 1u);
		strncpy(e->addr, addr_short, sizeof(e->addr) - 1u);
		e->rssi = rssi;
		e->connected = false;
	} else {
		/* Replace weakest non-connected entry if stronger */
		size_t worst = ROWER_PROBE_MAX_ENTRIES;
		for (size_t i = 0; i < probe_count; i++) {
			if (probe_entries[i].connected) {
				continue;
			}
			if (worst == ROWER_PROBE_MAX_ENTRIES ||
			    probe_entries[i].rssi < probe_entries[worst].rssi) {
				worst = i;
			}
		}
		if (worst < ROWER_PROBE_MAX_ENTRIES && rssi > probe_entries[worst].rssi) {
			struct rower_scan_entry *e = &probe_entries[worst];
			memset(e, 0, sizeof(*e));
			strncpy(e->name, name, sizeof(e->name) - 1u);
			strncpy(e->addr, addr_short, sizeof(e->addr) - 1u);
			e->rssi = rssi;
			e->connected = false;
		}
	}
	k_spin_unlock(&filter_lock, key);
}

/* Serialized upstream write queue (prevents clobbering in-flight bt_gatt_write_params) */
struct upstream_tx_item {
	enum pf550_upstream_char ch;
	uint8_t len;
	uint8_t data[32];
};
K_MSGQ_DEFINE(upstream_tx_q, sizeof(struct upstream_tx_item), 16, 4);
static struct k_work upstream_tx_work;
static struct bt_gatt_write_params upstream_write_params;
static uint8_t upstream_write_buf[32];
static atomic_t upstream_write_busy = ATOMIC_INIT(0);

enum disc_stage {
	DISC_FTMS_SVC = 0,
	DISC_FTMS_CHARS,
	DISC_FTMS_CCCS,
	DISC_PRIV_SVC,
	DISC_PRIV_CHARS,
	DISC_PRIV_CCCS,
	DISC_FD00_SVC,
	DISC_FD00_CHARS,
	DISC_FD00_CCCS,
	DISC_BAS_SVC,
	DISC_BAS_CHARS,
	DISC_BAS_CCCS,
	DISC_DIS_SVC,
	DISC_DIS_CHARS,
	DISC_READ_DIS_0,
	DISC_READ_DIS_1,
	DISC_READ_DIS_2,
	DISC_READ_DIS_3,
	DISC_READ_DIS_4,
	DISC_READ_BAS,
	DISC_GAP_SVC,
	DISC_GAP_CHARS,
	DISC_READ_PPCP,
	DISC_DONE,
};
static enum disc_stage stage;

static void start_scan(void);
static void run_next_discovery(struct bt_conn *conn);

static void scan_restart_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	if (!rower_conn) {
		start_scan();
	}
}

static void dial_timeout_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	k_spinlock_key_t key = k_spin_lock(&rower_conn_lock);
	struct bt_conn *old = NULL;
	if (dialing && rower_conn) {
		old = rower_conn;
		rower_conn = NULL;
		dialing = false;
	}
	k_spin_unlock(&rower_conn_lock, key);

	if (old) {
		LOG_WRN("Dial timeout (10s); cancelling connect and restarting scan");
		bt_conn_disconnect(old, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		bt_conn_unref(old);
		k_work_reschedule(&scan_restart_work, K_MSEC(500));
	}
}

static void disc_timeout_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	struct bt_conn *c = ref_rower_conn();
	if (c) {
		if (!subscribed_2ad1) {
			LOG_WRN("Discovery timeout (15s at stage=%d); disconnecting to retry", (int)stage);
			flight_log_on_rower_disc_error("disc_timeout_15s");
			bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		}
		bt_conn_unref(c);
	}
}

static void scan_watchdog_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	if (!rower_conn && !dialing && !k_work_delayable_is_pending(&scan_restart_work)) {
		uint32_t cur = scan_reports_total;
		if (!scanning || cur == scan_reports_last_wd) {
			LOG_WRN("Scan watchdog: restarting BLE scan (scanning=%d wait_off=%d reports=%u)",
				scanning ? 1 : 0, wait_console_off ? 1 : 0, cur);
			int serr = bt_le_scan_stop();
			if (serr && serr != -EALREADY) {
				LOG_WRN("Scan watchdog: bt_le_scan_stop err=%d", serr);
			}
			scanning = false;
			k_work_reschedule(&scan_restart_work, K_MSEC(100));
		}
		scan_reports_last_wd = scan_reports_total;
	}
	k_work_reschedule(&scan_watchdog_work, K_SECONDS(15));
}

static void wait_off_check_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	if (!wait_console_off) {
		return;
	}
	if (rower_conn != NULL) {
		/* Still waiting for HCI disconnect complete */
		k_work_reschedule(&wait_off_check_work, K_SECONDS(1));
		return;
	}
	if (!scanning) {
		start_scan();
	}
	uint32_t now = k_uptime_get_32();
	if ((int32_t)(now - last_rower_adv_ms) >= (int32_t)ROWER_OFF_SILENCE_MS) {
		wait_console_off = false;
		LOG_INF("Physical PF-R550 confirmed OFF (>=20s adv silence) -> resuming silent SCAN");
		/* Switch from passive WAIT_OFF scan back to active scan for next power-on */
		(void)bt_le_scan_stop();
		scanning = false;
		start_scan();
		return;
	}
	k_work_reschedule(&wait_off_check_work, K_SECONDS(2));
}

static void assign_ccc_to_nearest(uint16_t ccc_h, struct remote_chrc **list, size_t count)
{
	struct remote_chrc *best = NULL;
	for (size_t i = 0; i < count; i++) {
		if (list[i]->val_h != 0 && list[i]->val_h < ccc_h) {
			if (!best || list[i]->val_h > best->val_h) {
				best = list[i];
			}
		}
	}
	if (best && best->ccc_h == 0) {
		best->ccc_h = ccc_h;
	}
}

/* ---------- Upstream Write Worker ---------- */
static void on_upstream_write_rsp(struct bt_conn *conn, uint8_t err,
				  struct bt_gatt_write_params *params)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(params);
	if (err) {
		LOG_WRN("Rower write_resp err=0x%02x", err);
	}
	atomic_clear(&upstream_write_busy);
	k_work_submit(&upstream_tx_work);
}

static const struct remote_chrc *resolve_upstream_chrc(enum pf550_upstream_char ch)
{
	switch (ch) {
	case PF550_CHAR_CP_2AD9: return &ch_2ad9;
	case PF550_CHAR_FD0A:    return &ch_fd0a;
	case PF550_CHAR_FEC1:    return &ch_fec1;
	case PF550_CHAR_FEC5:    return &ch_fec5;
	default:                 return NULL;
	}
}

static void upstream_tx_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	while (!atomic_get(&upstream_write_busy)) {
		struct bt_conn *c = ref_rower_conn();
		if (!c) {
			return;
		}
		struct upstream_tx_item item;
		if (k_msgq_get(&upstream_tx_q, &item, K_NO_WAIT) != 0) {
			bt_conn_unref(c);
			return;
		}
		const struct remote_chrc *rc = resolve_upstream_chrc(item.ch);
		if (!rc || !rc->val_h) {
			LOG_WRN("Rower write skipped: ch=%d not discovered", (int)item.ch);
			bt_conn_unref(c);
			continue;
		}
		if ((rc->props & BT_GATT_CHRC_WRITE_WITHOUT_RESP) &&
		    !(item.ch == PF550_CHAR_CP_2AD9)) {
			int err = bt_gatt_write_without_response(
				c, rc->val_h, item.data, item.len, false);
			if (err) {
				LOG_WRN("Rower write_wo_rsp ch=%d err=%d", (int)item.ch, err);
			}
			bt_conn_unref(c);
		} else {
			if (!atomic_cas(&upstream_write_busy, 0, 1)) {
				bt_conn_unref(c);
				return;
			}
			memcpy(upstream_write_buf, item.data, item.len);
			memset(&upstream_write_params, 0, sizeof(upstream_write_params));
			upstream_write_params.func = on_upstream_write_rsp;
			upstream_write_params.handle = rc->val_h;
			upstream_write_params.data = upstream_write_buf;
			upstream_write_params.length = item.len;
			int err = bt_gatt_write(c, &upstream_write_params);
			if (err) {
				LOG_WRN("Rower bt_gatt_write ch=%d err=%d", (int)item.ch, err);
				atomic_clear(&upstream_write_busy);
			}
			bt_conn_unref(c);
			return;
		}
	}
}

/* ---------- Notification Callbacks ---------- */
static uint8_t on_notify_2ad1(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			      const void *data, uint16_t length)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(params);
	if (!data) {
		LOG_WRN("2AD1 unsubscribed");
		subscribed_2ad1 = false;
		if (user_cbs.on_state) {
			user_cbs.on_state(false);
		}
		return BT_GATT_ITER_STOP;
	}
	if (user_cbs.on_2ad1 && length > 0) {
		user_cbs.on_2ad1(data, length);
	}
	return BT_GATT_ITER_CONTINUE;
}

static uint8_t on_notify_fec2(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			      const void *data, uint16_t length)
{
	ARG_UNUSED(conn); ARG_UNUSED(params);
	if (!data) { return BT_GATT_ITER_STOP; }
	if (user_cbs.on_fec2 && length > 0) { user_cbs.on_fec2(data, length); }
	return BT_GATT_ITER_CONTINUE;
}

static uint8_t on_notify_fec3(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			      const void *data, uint16_t length)
{
	ARG_UNUSED(conn); ARG_UNUSED(params);
	if (!data) { return BT_GATT_ITER_STOP; }
	if (user_cbs.on_fec3 && length > 0) { user_cbs.on_fec3(data, length); }
	return BT_GATT_ITER_CONTINUE;
}

static uint8_t on_notify_fec4(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			      const void *data, uint16_t length)
{
	ARG_UNUSED(conn); ARG_UNUSED(params);
	if (!data) { return BT_GATT_ITER_STOP; }
	if (user_cbs.on_fec4 && length > 0) { user_cbs.on_fec4(data, length); }
	return BT_GATT_ITER_CONTINUE;
}

/* ---------- Post-Subscribe MTU Exchange (matches proven PF550Light order) ---------- */
static void on_mtu_exchanged(struct bt_conn *conn, uint8_t err,
			     struct bt_gatt_exchange_params *params)
{
	ARG_UNUSED(params);
	LOG_INF("Rower MTU exchange %s (mtu=%u)", err ? "failed" : "OK", bt_gatt_get_mtu(conn));
}

/* ---------- DIS & Battery Read Callback ---------- */
static uint8_t on_read_cb(struct bt_conn *conn, uint8_t err,
			  struct bt_gatt_read_params *params,
			  const void *data, uint16_t length)
{
	ARG_UNUSED(params);
	if (!rower_conn || conn != rower_conn) {
		return BT_GATT_ITER_STOP;
	}
	if (!err && data && length > 0) {
		if (stage >= DISC_READ_DIS_0 && stage <= DISC_READ_DIS_4) {
			enum pf550_dis_field f = (enum pf550_dis_field)(stage - DISC_READ_DIS_0);
			if (user_cbs.on_dis) {
				user_cbs.on_dis(f, data, length);
			}
		} else if (stage == DISC_READ_BAS) {
			if (user_cbs.on_battery) {
				user_cbs.on_battery(((const uint8_t *)data)[0]);
			}
		} else if (stage == DISC_READ_PPCP && length >= 8u) {
			const uint8_t *b = data;
			uint16_t min_i = (uint16_t)(b[0] | (b[1] << 8));
			uint16_t max_i = (uint16_t)(b[2] | (b[3] << 8));
			uint16_t lat   = (uint16_t)(b[4] | (b[5] << 8));
			uint16_t to    = (uint16_t)(b[6] | (b[7] << 8));
			LOG_INF("Rower GAP PPCP (0x2A04): int=%u.%02u..%u.%02ums lat=%u to=%ums (raw=%u/%u/%u/%u)",
				(min_i * 125u) / 100u, (min_i * 125u) % 100u,
				(max_i * 125u) / 100u, (max_i * 125u) % 100u,
				lat, to * 10u, min_i, max_i, lat, to);
		}
	}
	stage++;
	run_next_discovery(conn);
	return BT_GATT_ITER_STOP;
}

/* ---------- Sequential Discovery State Machine (Default MTU=23 First) ---------- */
static uint8_t disc_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr,
		       struct bt_gatt_discover_params *params)
{
	ARG_UNUSED(params);
	if (!rower_conn || conn != rower_conn) {
		return BT_GATT_ITER_STOP;
	}
	if (!attr) {
		/* Ignore GATT discovery abort caused by early link loss (e.g. reason 0x3e) */
		struct bt_conn_info cinfo;
		if (bt_conn_get_info(conn, &cinfo) != 0 || cinfo.state != BT_CONN_STATE_CONNECTED) {
			return BT_GATT_ITER_STOP;
		}
		if (stage == DISC_PRIV_CCCS) {
			LOG_INF("Rower FEC0 handles: FEC1=0x%04x FEC2=0x%04x(ccc=0x%04x) "
				"FEC3=0x%04x(ccc=0x%04x) FEC4=0x%04x(ccc=0x%04x) FEC5=0x%04x",
				ch_fec1.val_h, ch_fec2.val_h, ch_fec2.ccc_h,
				ch_fec3.val_h, ch_fec3.ccc_h, ch_fec4.val_h, ch_fec4.ccc_h,
				ch_fec5.val_h);
		}
		stage++;
		run_next_discovery(conn);
		return BT_GATT_ITER_STOP;
	}

	switch (stage) {
	case DISC_FTMS_SVC: {
		struct bt_gatt_service_val *svc = attr->user_data;
		ftms_start_h = attr->handle;
		ftms_end_h = svc->end_handle;
		LOG_INF("Rower 0x1826: 0x%04x..0x%04x", ftms_start_h, ftms_end_h);
		stage = DISC_FTMS_CHARS;
		run_next_discovery(conn);
		return BT_GATT_ITER_STOP;
	}
	case DISC_FTMS_CHARS: {
		struct bt_gatt_chrc *c = attr->user_data;
		if (bt_uuid_cmp(c->uuid, BT_UUID_FTMS_ROWER_DATA) == 0) {
			ch_2ad1.val_h = c->value_handle; ch_2ad1.props = c->properties;
		} else if (bt_uuid_cmp(c->uuid, BT_UUID_FTMS_CTRL_POINT) == 0) {
			ch_2ad9.val_h = c->value_handle; ch_2ad9.props = c->properties;
		}
		return BT_GATT_ITER_CONTINUE;
	}
	case DISC_FTMS_CCCS: {
		struct remote_chrc *list[] = { &ch_2ad1, &ch_2ad9 };
		assign_ccc_to_nearest(attr->handle, list, ARRAY_SIZE(list));
		return BT_GATT_ITER_CONTINUE;
	}
	case DISC_PRIV_SVC: {
		struct bt_gatt_service_val *svc = attr->user_data;
		priv_start_h = attr->handle;
		priv_end_h = svc->end_handle;
		priv_max_val_h = 0;
		LOG_INF("Rower FEC0: 0x%04x..0x%04x", priv_start_h, priv_end_h);
		stage = DISC_PRIV_CHARS;
		run_next_discovery(conn);
		return BT_GATT_ITER_STOP;
	}
	case DISC_PRIV_CHARS: {
		struct bt_gatt_chrc *c = attr->user_data;
		char ustr[BT_UUID_STR_LEN];
		bt_uuid_to_str(c->uuid, ustr, sizeof(ustr));
		LOG_INF("Rower FEC0 char: uuid=%s val=0x%04x props=0x%02x",
			ustr, c->value_handle, c->properties);
		if (c->value_handle > priv_max_val_h) {
			priv_max_val_h = c->value_handle;
		}
		if (bt_uuid_cmp(c->uuid, BT_UUID_PF_FEC1) == 0) {
			ch_fec1.val_h = c->value_handle; ch_fec1.props = c->properties;
		} else if (bt_uuid_cmp(c->uuid, BT_UUID_PF_FEC2) == 0) {
			ch_fec2.val_h = c->value_handle; ch_fec2.props = c->properties;
		} else if (bt_uuid_cmp(c->uuid, BT_UUID_PF_FEC3) == 0) {
			ch_fec3.val_h = c->value_handle; ch_fec3.props = c->properties;
		} else if (bt_uuid_cmp(c->uuid, BT_UUID_PF_FEC4) == 0) {
			ch_fec4.val_h = c->value_handle; ch_fec4.props = c->properties;
		} else if (bt_uuid_cmp(c->uuid, BT_UUID_PF_FEC5) == 0) {
			ch_fec5.val_h = c->value_handle; ch_fec5.props = c->properties;
		}
		return BT_GATT_ITER_CONTINUE;
	}
	case DISC_PRIV_CCCS: {
		struct remote_chrc *list[] = { &ch_fec2, &ch_fec3, &ch_fec4 };
		assign_ccc_to_nearest(attr->handle, list, ARRAY_SIZE(list));
		return BT_GATT_ITER_CONTINUE;
	}
	case DISC_FD00_SVC: {
		struct bt_gatt_service_val *svc = attr->user_data;
		fd00_start_h = attr->handle;
		fd00_end_h = svc->end_handle;
		LOG_INF("Rower 0xFD00: 0x%04x..0x%04x", fd00_start_h, fd00_end_h);
		stage = DISC_FD00_CHARS;
		run_next_discovery(conn);
		return BT_GATT_ITER_STOP;
	}
	case DISC_FD00_CHARS: {
		struct bt_gatt_chrc *c = attr->user_data;
		if (bt_uuid_cmp(c->uuid, BT_UUID_PF_FD09) == 0) {
			ch_fd09.val_h = c->value_handle; ch_fd09.props = c->properties;
		} else if (bt_uuid_cmp(c->uuid, BT_UUID_PF_FD0A) == 0) {
			ch_fd0a.val_h = c->value_handle; ch_fd0a.props = c->properties;
		}
		return BT_GATT_ITER_CONTINUE;
	}
	case DISC_FD00_CCCS: {
		struct remote_chrc *list[] = { &ch_fd09 };
		assign_ccc_to_nearest(attr->handle, list, ARRAY_SIZE(list));
		return BT_GATT_ITER_CONTINUE;
	}
	case DISC_BAS_SVC: {
		struct bt_gatt_service_val *svc = attr->user_data;
		bas_start_h = attr->handle;
		bas_end_h = svc->end_handle;
		stage = DISC_BAS_CHARS;
		run_next_discovery(conn);
		return BT_GATT_ITER_STOP;
	}
	case DISC_BAS_CHARS: {
		struct bt_gatt_chrc *c = attr->user_data;
		if (bt_uuid_cmp(c->uuid, BT_UUID_BAS_BATTERY_LEVEL) == 0) {
			ch_2a19.val_h = c->value_handle; ch_2a19.props = c->properties;
		}
		return BT_GATT_ITER_CONTINUE;
	}
	case DISC_BAS_CCCS: {
		struct remote_chrc *list[] = { &ch_2a19 };
		assign_ccc_to_nearest(attr->handle, list, ARRAY_SIZE(list));
		return BT_GATT_ITER_CONTINUE;
	}
	case DISC_DIS_SVC: {
		struct bt_gatt_service_val *svc = attr->user_data;
		dis_start_h = attr->handle;
		dis_end_h = svc->end_handle;
		stage = DISC_DIS_CHARS;
		run_next_discovery(conn);
		return BT_GATT_ITER_STOP;
	}
	case DISC_DIS_CHARS: {
		struct bt_gatt_chrc *c = attr->user_data;
		if (bt_uuid_cmp(c->uuid, BT_UUID_DIS_MANUFACTURER_NAME) == 0) {
			dis_val_h[PF550_DIS_MFG] = c->value_handle;
		} else if (bt_uuid_cmp(c->uuid, BT_UUID_DIS_MODEL_NUMBER) == 0) {
			dis_val_h[PF550_DIS_MODEL] = c->value_handle;
		} else if (bt_uuid_cmp(c->uuid, BT_UUID_DIS_HARDWARE_REVISION) == 0) {
			dis_val_h[PF550_DIS_HW] = c->value_handle;
		} else if (bt_uuid_cmp(c->uuid, BT_UUID_DIS_FIRMWARE_REVISION) == 0) {
			dis_val_h[PF550_DIS_FW] = c->value_handle;
		} else if (bt_uuid_cmp(c->uuid, BT_UUID_DIS_SOFTWARE_REVISION) == 0) {
			dis_val_h[PF550_DIS_SW] = c->value_handle;
		}
		return BT_GATT_ITER_CONTINUE;
	}
	case DISC_GAP_SVC: {
		struct bt_gatt_service_val *svc = attr->user_data;
		gap_start_h = attr->handle;
		gap_end_h = svc->end_handle;
		stage = DISC_GAP_CHARS;
		run_next_discovery(conn);
		return BT_GATT_ITER_STOP;
	}
	case DISC_GAP_CHARS: {
		struct bt_gatt_chrc *c = attr->user_data;
		if (bt_uuid_cmp(c->uuid, BT_UUID_PF_GAP_PPCP) == 0) {
			gap_ppcp_val_h = c->value_handle;
		}
		return BT_GATT_ITER_CONTINUE;
	}
	default:
		return BT_GATT_ITER_STOP;
	}
}

static void try_subscribe(struct bt_conn *conn, struct bt_gatt_subscribe_params *sub,
			  const struct remote_chrc *rc, uint16_t ccc_val,
			  bt_gatt_notify_func_t cb, const char *label)
{
	if (!rc->val_h || !rc->ccc_h) {
		return;
	}
	memset(sub, 0, sizeof(*sub));
	sub->notify = cb;
	sub->value = ccc_val;
	sub->value_handle = rc->val_h;
	sub->ccc_handle = rc->ccc_h;
	int err = bt_gatt_subscribe(conn, sub);
	if (err) {
		LOG_WRN("Subscribe %s failed (err %d)", label, err);
	} else {
		LOG_INF("Subscribed rower %s (val=0x%04x ccc=0x%04x)", label, rc->val_h, rc->ccc_h);
	}
}

static void subscribe_all(struct bt_conn *conn)
{
	if (!rower_conn || conn != rower_conn) {
		return;
	}
	struct bt_conn_info cinfo;
	if (bt_conn_get_info(conn, &cinfo) != 0 || cinfo.state != BT_CONN_STATE_CONNECTED) {
		return;
	}
	if (!ch_2ad1.val_h || !ch_2ad1.ccc_h) {
		LOG_ERR("Rower missing 0x2AD1; disconnecting");
		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return;
	}

	memset(&sub_2ad1, 0, sizeof(sub_2ad1));
	sub_2ad1.notify = on_notify_2ad1;
	sub_2ad1.value = BT_GATT_CCC_NOTIFY;
	sub_2ad1.value_handle = ch_2ad1.val_h;
	sub_2ad1.ccc_handle = ch_2ad1.ccc_h;
	int err = bt_gatt_subscribe(conn, &sub_2ad1);
	if (err) {
		LOG_ERR("Subscribe 2AD1 failed (err %d)", err);
		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return;
	}
	subscribed_2ad1 = true;
	k_work_cancel_delayable(&disc_timeout_work);
	LOG_INF("Subscribed rower 0x2AD1 (val=0x%04x ccc=0x%04x)", ch_2ad1.val_h, ch_2ad1.ccc_h);

	/* Match official Chuandao App: subscribe ONLY to 2AD1 + FEC2/3/4 (battery read once in DISC_READ_BAS) */
	try_subscribe(conn, &sub_fec2, &ch_fec2, BT_GATT_CCC_NOTIFY,   on_notify_fec2, "FEC2");
	try_subscribe(conn, &sub_fec3, &ch_fec3, BT_GATT_CCC_NOTIFY,   on_notify_fec3, "FEC3");
	try_subscribe(conn, &sub_fec4, &ch_fec4, BT_GATT_CCC_NOTIFY,   on_notify_fec4, "FEC4");

	if (user_cbs.on_state) {
		user_cbs.on_state(true);
	}

	/*
	 * Keep the initial PPCP-compliant connection parameters (21.25ms, lat=0, to=4000ms):
	 *   - Strictly inside PF-R550 GAP PPCP (20..40ms, lat=0, to=4000ms).
	 *   - Prime interval (17 * 1.25ms) avoids harmonic phase-lock collisions with
	 *     15/30/45ms phone peripheral links and 250ms ANT+ FE-C in MPSL.
	 *   - lat=0 prevents 150-180ms skip stalls that back up PF-R550's SoftDevice TX queue.
	 */

	/* Request large MTU only if still below PF-R550 native 200B (console normally initiates 200B) */
	uint16_t cur_mtu = bt_gatt_get_mtu(conn);
	LOG_INF("Rower active MTU=%u", cur_mtu);
	flight_log_event(FL_EV_INF, "ROWER SUBSCRIBED MTU=%u", cur_mtu);
	if (cur_mtu < 180u) {
		mtu_params.func = on_mtu_exchanged;
		int merr = bt_gatt_exchange_mtu(conn, &mtu_params);
		if (merr && merr != -EALREADY) {
			LOG_WRN("Post-subscribe MTU exchange err=%d", merr);
		}
	}
}

static void run_next_discovery(struct bt_conn *conn)
{
	int err = 0;

	if (!rower_conn || conn != rower_conn) {
		return;
	}

	while (stage < DISC_DONE) {
		memset(&disc_params, 0, sizeof(disc_params));
		disc_params.func = disc_cb;

		switch (stage) {
		case DISC_FTMS_SVC:
			disc_params.uuid = BT_UUID_FTMS_SVC;
			disc_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
			disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
			disc_params.type = BT_GATT_DISCOVER_PRIMARY;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_FTMS_CHARS:
			if (!ftms_start_h) { stage = DISC_DONE; continue; }
			disc_params.start_handle = ftms_start_h + 1;
			disc_params.end_handle = ftms_end_h;
			disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_FTMS_CCCS:
			if (!ftms_start_h || (!ch_2ad1.val_h && !ch_2ad9.val_h)) {
				stage = DISC_PRIV_SVC; continue;
			}
			disc_params.uuid = BT_UUID_GATT_CCC;
			disc_params.start_handle = ftms_start_h + 1;
			disc_params.end_handle = ftms_end_h;
			disc_params.type = BT_GATT_DISCOVER_STD_CHAR_DESC;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_PRIV_SVC:
			disc_params.uuid = BT_UUID_PF_SVC;
			disc_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
			disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
			disc_params.type = BT_GATT_DISCOVER_PRIMARY;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_PRIV_CHARS:
			if (!priv_start_h) { stage = DISC_FD00_SVC; continue; }
			disc_params.start_handle = priv_start_h + 1;
			disc_params.end_handle = priv_end_h;
			disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_PRIV_CCCS: {
			if (!priv_start_h || !priv_max_val_h) { stage = DISC_FD00_SVC; continue; }
			/*
			 * Use ATT_READ_BY_TYPE (BT_GATT_DISCOVER_STD_CHAR_DESC) for UUID 0x2902:
			 * avoids PF-R550's ATT_FIND_INFORMATION quirk across 128-bit char values
			 * and finds FEC2/FEC3/FEC4 CCCDs in a single round-trip!
			 */
			uint16_t cap_end = (priv_max_val_h <= 0xFFFBu) ? (priv_max_val_h + 4u) : 0xFFFFu;
			if (cap_end > priv_end_h) {
				cap_end = priv_end_h;
			}
			disc_params.uuid = BT_UUID_GATT_CCC;
			disc_params.start_handle = priv_start_h + 1;
			disc_params.end_handle = cap_end;
			disc_params.type = BT_GATT_DISCOVER_STD_CHAR_DESC;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		}
		case DISC_FD00_SVC:
			disc_params.uuid = BT_UUID_PF_FD00_SVC;
			disc_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
			disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
			disc_params.type = BT_GATT_DISCOVER_PRIMARY;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_FD00_CHARS:
			if (!fd00_start_h) { stage = DISC_BAS_SVC; continue; }
			disc_params.start_handle = fd00_start_h + 1;
			disc_params.end_handle = fd00_end_h;
			disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_FD00_CCCS:
			if (!fd00_start_h || !ch_fd09.val_h) { stage = DISC_BAS_SVC; continue; }
			disc_params.uuid = BT_UUID_GATT_CCC;
			disc_params.start_handle = fd00_start_h + 1;
			disc_params.end_handle = fd00_end_h;
			disc_params.type = BT_GATT_DISCOVER_STD_CHAR_DESC;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_BAS_SVC:
			disc_params.uuid = BT_UUID_BAS;
			disc_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
			disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
			disc_params.type = BT_GATT_DISCOVER_PRIMARY;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_BAS_CHARS:
			if (!bas_start_h) { stage = DISC_DIS_SVC; continue; }
			disc_params.start_handle = bas_start_h + 1;
			disc_params.end_handle = bas_end_h;
			disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_BAS_CCCS:
			if (!bas_start_h || !ch_2a19.val_h) { stage = DISC_DIS_SVC; continue; }
			disc_params.uuid = BT_UUID_GATT_CCC;
			disc_params.start_handle = bas_start_h + 1;
			disc_params.end_handle = bas_end_h;
			disc_params.type = BT_GATT_DISCOVER_STD_CHAR_DESC;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_DIS_SVC:
			disc_params.uuid = BT_UUID_DIS;
			disc_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
			disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
			disc_params.type = BT_GATT_DISCOVER_PRIMARY;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_DIS_CHARS:
			if (!dis_start_h) { stage = DISC_READ_BAS; continue; }
			disc_params.start_handle = dis_start_h + 1;
			disc_params.end_handle = dis_end_h;
			disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_READ_DIS_0:
		case DISC_READ_DIS_1:
		case DISC_READ_DIS_2:
		case DISC_READ_DIS_3:
		case DISC_READ_DIS_4: {
			uint16_t h = dis_val_h[stage - DISC_READ_DIS_0];
			if (!h) { stage++; continue; }
			memset(&read_params, 0, sizeof(read_params));
			read_params.func = on_read_cb;
			read_params.handle_count = 1;
			read_params.single.handle = h;
			read_params.single.offset = 0;
			err = bt_gatt_read(conn, &read_params);
			goto dispatched;
		}
		case DISC_READ_BAS:
			if (!ch_2a19.val_h) { stage = DISC_GAP_SVC; continue; }
			memset(&read_params, 0, sizeof(read_params));
			read_params.func = on_read_cb;
			read_params.handle_count = 1;
			read_params.single.handle = ch_2a19.val_h;
			read_params.single.offset = 0;
			err = bt_gatt_read(conn, &read_params);
			goto dispatched;
		case DISC_GAP_SVC:
			disc_params.uuid = BT_UUID_PF_GAP_SVC;
			disc_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
			disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
			disc_params.type = BT_GATT_DISCOVER_PRIMARY;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_GAP_CHARS:
			if (!gap_start_h) { stage = DISC_DONE; continue; }
			disc_params.start_handle = gap_start_h + 1;
			disc_params.end_handle = gap_end_h;
			disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;
			err = bt_gatt_discover(conn, &disc_params);
			goto dispatched;
		case DISC_READ_PPCP:
			if (!gap_ppcp_val_h) {
				LOG_INF("Rower GAP PPCP (0x2A04): not present");
				stage = DISC_DONE;
				continue;
			}
			memset(&read_params, 0, sizeof(read_params));
			read_params.func = on_read_cb;
			read_params.handle_count = 1;
			read_params.single.handle = gap_ppcp_val_h;
			read_params.single.offset = 0;
			err = bt_gatt_read(conn, &read_params);
			goto dispatched;
		default:
			stage = DISC_DONE;
			continue;
		}
	}

dispatched:
	if (err) {
		LOG_ERR("GATT discover/read failed at stage %d (err %d)", stage, err);
		flight_log_on_rower_disc_error("gatt_disc_err");
		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return;
	}

	if (stage == DISC_DONE) {
		subscribe_all(conn);
	}
}

static void reset_discovered_handles(void)
{
	ftms_start_h = ftms_end_h = 0;
	priv_start_h = priv_end_h = priv_max_val_h = 0;
	fd00_start_h = fd00_end_h = 0;
	bas_start_h  = bas_end_h  = 0;
	dis_start_h  = dis_end_h  = 0;
	gap_start_h  = gap_end_h  = 0;
	gap_ppcp_val_h = 0;
	memset(&ch_2ad1, 0, sizeof(ch_2ad1));
	memset(&ch_2ad9, 0, sizeof(ch_2ad9));
	memset(&ch_fec1, 0, sizeof(ch_fec1));
	memset(&ch_fec2, 0, sizeof(ch_fec2));
	memset(&ch_fec3, 0, sizeof(ch_fec3));
	memset(&ch_fec4, 0, sizeof(ch_fec4));
	memset(&ch_fec5, 0, sizeof(ch_fec5));
	memset(&ch_fd09, 0, sizeof(ch_fd09));
	memset(&ch_fd0a, 0, sizeof(ch_fd0a));
	memset(&ch_2a19, 0, sizeof(ch_2a19));
	memset(dis_val_h, 0, sizeof(dis_val_h));
}

/* ---------- Central Connection & Scanning ---------- */
static void on_central_connected(struct bt_conn *conn, uint8_t err)
{
	if (conn != rower_conn) {
		return;
	}
	dialing = false;
	k_work_cancel_delayable(&dial_timeout_work);
	k_work_cancel_delayable(&disc_timeout_work);

	if (err) {
		LOG_ERR("Failed to connect to PF-R550 (err 0x%02x)", err);
		k_spinlock_key_t key = k_spin_lock(&rower_conn_lock);
		struct bt_conn *old = rower_conn;
		rower_conn = NULL;
		k_spin_unlock(&rower_conn_lock, key);
		if (old) {
			bt_conn_unref(old);
		}
		k_work_reschedule(&scan_restart_work, K_MSEC(1000));
		return;
	}

	struct bt_conn_info cinfo;
	if (bt_conn_get_info(conn, &cinfo) == 0) {
		LOG_INF("Connected to real PF-R550 rower! (int=%u.%02ums lat=%u to=%ums, PHY=%u/%u)",
			(cinfo.le.interval * 125u) / 100u, (cinfo.le.interval * 125u) % 100u,
			cinfo.le.latency, cinfo.le.timeout * 10u,
			cinfo.le.phy ? cinfo.le.phy->tx_phy : 1u,
			cinfo.le.phy ? cinfo.le.phy->rx_phy : 1u);
		flight_log_event(FL_EV_INF, "ROWER CONN int=%u.%02u lat=%u to=%u",
				 (cinfo.le.interval * 125u) / 100u,
				 (cinfo.le.interval * 125u) % 100u,
				 cinfo.le.latency, cinfo.le.timeout * 10u);
	} else {
		LOG_INF("Connected to real PF-R550 rower! Starting discovery (default MTU first)...");
	}
	reset_discovered_handles();
	subscribed_2ad1 = false;
	atomic_clear(&upstream_write_busy);
	k_msgq_purge(&upstream_tx_q);

	stage = DISC_FTMS_SVC;
	k_work_reschedule(&disc_timeout_work, K_SECONDS(15));
	run_next_discovery(conn);
}

static void on_central_disconnected(struct bt_conn *conn, uint8_t reason)
{
	k_spinlock_key_t key = k_spin_lock(&rower_conn_lock);
	struct bt_conn *old = NULL;
	if (conn == rower_conn) {
		old = rower_conn;
		rower_conn = NULL;
	}
	k_spin_unlock(&rower_conn_lock, key);
	if (!old) {
		return;
	}
	LOG_INF("Real PF-R550 disconnected (reason 0x%02x)", reason);
	flight_log_on_rower_disc(reason, wait_console_off, k_uptime_get_32());
	bool was_sub = subscribed_2ad1;
	subscribed_2ad1 = false;
	dialing = false;
	k_work_cancel_delayable(&dial_timeout_work);
	k_work_cancel_delayable(&disc_timeout_work);
	atomic_clear(&upstream_write_busy);
	k_msgq_purge(&upstream_tx_q);

	bt_conn_unref(old);

	if (was_sub && user_cbs.on_state) {
		user_cbs.on_state(false);
	}
	if (wait_console_off) {
		last_rower_adv_ms = k_uptime_get_32();
		k_work_reschedule(&scan_restart_work, K_MSEC(500));
		k_work_reschedule(&wait_off_check_work, K_SECONDS(2));
	} else {
		k_work_reschedule(&scan_restart_work, K_MSEC(1000));
	}
}

static bool on_central_le_param_req(struct bt_conn *conn, struct bt_le_conn_param *param)
{
	if (conn == rower_conn && param) {
		LOG_INF("Rower requested conn params: int=%u.%02u..%u.%02ums lat=%u to=%ums",
			(param->interval_min * 125u) / 100u, (param->interval_min * 125u) % 100u,
			(param->interval_max * 125u) / 100u, (param->interval_max * 125u) % 100u,
			param->latency, param->timeout * 10u);
	}
	return true;
}

static void on_central_le_param_updated(struct bt_conn *conn, uint16_t interval,
					uint16_t latency, uint16_t timeout)
{
	if (conn != rower_conn) {
		return;
	}
	LOG_INF("Rower conn params: int=%u.%02ums lat=%u to=%ums",
		(interval * 125u) / 100u, (interval * 125u) % 100u,
		latency, timeout * 10u);
}

#if IS_ENABLED(CONFIG_BT_USER_PHY_UPDATE)
static void on_central_le_phy_updated(struct bt_conn *conn,
				      struct bt_conn_le_phy_info *param)
{
	if (conn != rower_conn || !param) {
		return;
	}
	LOG_INF("Rower PHY updated: tx=%u rx=%u (1=1M 2=2M)", param->tx_phy, param->rx_phy);
	flight_log_event(FL_EV_INF, "ROWER PHY tx=%u rx=%u", param->tx_phy, param->rx_phy);
}
#endif

#if IS_ENABLED(CONFIG_BT_USER_DATA_LEN_UPDATE)
static void on_central_le_data_len_updated(struct bt_conn *conn,
					   struct bt_conn_le_data_len_info *info)
{
	if (conn != rower_conn || !info) {
		return;
	}
	LOG_INF("Rower DLE updated: tx=%uB/%uus rx=%uB/%uus",
		info->tx_max_len, info->tx_max_time,
		info->rx_max_len, info->rx_max_time);
	flight_log_event(FL_EV_INF, "ROWER DLE tx=%uB rx=%uB",
			 info->tx_max_len, info->rx_max_len);
}
#endif

BT_CONN_CB_DEFINE(rower_central_conn_cb) = {
	.connected = on_central_connected,
	.disconnected = on_central_disconnected,
	.le_param_req = on_central_le_param_req,
	.le_param_updated = on_central_le_param_updated,
#if IS_ENABLED(CONFIG_BT_USER_PHY_UPDATE)
	.le_phy_updated = on_central_le_phy_updated,
#endif
#if IS_ENABLED(CONFIG_BT_USER_DATA_LEN_UPDATE)
	.le_data_len_updated = on_central_le_data_len_updated,
#endif
};

#define PFCL_COMPANY_ID_LO   0xFFu
#define PFCL_COMPANY_ID_HI   0xFFu
#define PFCL_FRAME_LEN       13u
#define PFCL_CRC_COVER_LEN   9u
#define PFCL_SYNC_MIN_MS     60000u

static uint32_t last_beacon_sync_ms;
static bool beacon_synced_once;

static uint16_t pfcl_crc16_ccitt_false(const uint8_t *data, size_t len)
{
	uint16_t crc = 0xFFFFu;
	for (size_t i = 0; i < len; i++) {
		crc ^= (uint16_t)data[i] << 8;
		for (int b = 0; b < 8; b++) {
			if (crc & 0x8000u) {
				crc = (uint16_t)((crc << 1) ^ 0x1021u);
			} else {
				crc = (uint16_t)(crc << 1);
			}
		}
	}
	return crc;
}

static void pfcl_try_handle_beacon(const uint8_t *d, uint8_t len)
{
	if (len != PFCL_FRAME_LEN) {
		return;
	}
	if (d[0] != PFCL_COMPANY_ID_LO || d[1] != PFCL_COMPANY_ID_HI) {
		return;
	}
	if (memcmp(&d[2], "PFCL", 4) != 0) {
		return;
	}
	uint16_t rx_crc = (uint16_t)d[11] | ((uint16_t)d[12] << 8);
	uint16_t calc_crc = pfcl_crc16_ccitt_false(&d[2], PFCL_CRC_COVER_LEN);
	if (rx_crc != calc_crc) {
		return;
	}
	uint32_t unix_s = (uint32_t)d[6] |
			  ((uint32_t)d[7] << 8) |
			  ((uint32_t)d[8] << 16) |
			  ((uint32_t)d[9] << 24);
	int8_t tz_qhr = (int8_t)d[10];
	if (unix_s < FL_EPOCH_MIN || tz_qhr < -48 || tz_qhr > 56) {
		return;
	}
	uint32_t now_ms = k_uptime_get_32();
	if (beacon_synced_once && (uint32_t)(now_ms - last_beacon_sync_ms) < PFCL_SYNC_MIN_MS) {
		return;
	}
	if (flight_log_set_clock(unix_s, tz_qhr) == 0) {
		last_beacon_sync_ms = now_ms;
		if (!beacon_synced_once) {
			beacon_synced_once = true;
			LOG_INF("BLE time beacon synced: epoch=%u tz=%d", unix_s, (int)tz_qhr);
			flight_log_event(FL_EV_INF, "BEACON_SYNC ep=%u tz=%d", unix_s, (int)tz_qhr);
		}
	}
}

struct adv_name_ctx {
	char name[32];
	bool found;
	bool has_ftms_1826;
};

static bool parse_adv_name(struct bt_data *data, void *user_data)
{
	struct adv_name_ctx *ctx = user_data;
	if (data->type == BT_DATA_MANUFACTURER_DATA) {
		pfcl_try_handle_beacon(data->data, data->data_len);
	} else if (data->type == BT_DATA_NAME_COMPLETE || data->type == BT_DATA_NAME_SHORTENED) {
		size_t n = data->data_len < (sizeof(ctx->name) - 1) ? data->data_len : (sizeof(ctx->name) - 1);
		memcpy(ctx->name, data->data, n);
		ctx->name[n] = '\0';
		ctx->found = true;
	} else if (data->type == BT_DATA_UUID16_SOME || data->type == BT_DATA_UUID16_ALL) {
		for (uint8_t i = 0; i + 1u < data->data_len; i += 2u) {
			if (data->data[i] == 0x26u && data->data[i + 1u] == 0x18u) {
				ctx->has_ftms_1826 = true;
				break;
			}
		}
	} else if (data->type == BT_DATA_SVC_DATA16 && data->data_len >= 2u) {
		if (data->data[0] == 0x26u && data->data[1] == 0x18u) {
			ctx->has_ftms_1826 = true;
		}
	}
	return true;
}

static void scan_cb(const bt_addr_le_t *addr, int8_t rssi, uint8_t adv_type,
		    struct net_buf_simple *ad)
{
	++scan_reports_total;
	if (rower_conn) {
		return;
	}
	/* Allow non-connectable PFCL time beacons through bt_data_parse before filtering connectable rowers */
	bool is_connectable = (adv_type == BT_GAP_ADV_TYPE_ADV_IND ||
			       adv_type == BT_GAP_ADV_TYPE_ADV_DIRECT_IND ||
			       adv_type == BT_GAP_ADV_TYPE_SCAN_RSP);
	if (!is_connectable && adv_type != BT_GAP_ADV_TYPE_ADV_NONCONN_IND &&
	    adv_type != BT_GAP_ADV_TYPE_ADV_SCAN_IND) {
		return;
	}

	struct adv_name_ctx ctx = {0};
	bt_data_parse(ad, parse_adv_name, &ctx);

	if (!is_connectable) {
		return;
	}

	if (ctx.found && ctx.name[0] != '\0') {
		k_spinlock_key_t fkey = k_spin_lock(&filter_lock);
		bool is_self = is_self_adv_name_locked(ctx.name);
		bool is_probe = probe_active;
		uint8_t mode = rx_filter_mode;
		char pat_copy[25];
		strncpy(pat_copy, is_probe ? probe_pattern : rx_filter_pattern, sizeof(pat_copy) - 1u);
		pat_copy[sizeof(pat_copy) - 1u] = '\0';
		k_spin_unlock(&filter_lock, fkey);

		if (is_self) {
			return;
		}

		if (is_probe) {
			if (wildcard_match(pat_copy, ctx.name)) {
				record_probe_candidate(ctx.name, rssi, addr);
			}
			return;
		}

		bool matched = (mode == 1u)
				       ? (strcmp(ctx.name, pat_copy) == 0)
				       : wildcard_match(pat_copy, ctx.name);
		if (matched) {
			if (wait_console_off) {
				/* Console is still awake waiting for its own auto-off; do NOT reconnect! */
				last_rower_adv_ms = k_uptime_get_32();
				return;
			}
			fkey = k_spin_lock(&filter_lock);
			strncpy(last_rower_name, ctx.name, sizeof(last_rower_name) - 1u);
			last_rower_name[sizeof(last_rower_name) - 1u] = '\0';
			k_spin_unlock(&filter_lock, fkey);

			char addr_str[BT_ADDR_LE_STR_LEN];
			bt_addr_le_to_str(addr, addr_str, sizeof(addr_str));
			LOG_INF("Found real rower: %s (%s, RSSI %d)", ctx.name, addr_str, rssi);

			bt_le_scan_stop();
			scanning = false;
			dialing = true;

			/*
			 * Prime-number PPCP-compliant interval: 21.25ms (17 * 1.25ms, 47.1 Hz), lat=0, to=4000ms.
			 * Strictly inside PF-R550's GAP PPCP (20..40ms, lat=0, to=4000ms) and coprime with
			 * phone peripheral intervals (15/30/45ms) & ANT+ (250ms) to eliminate MPSL phase-lock stalls.
			 */
			struct bt_le_conn_param conn_param = BT_LE_CONN_PARAM_INIT(17, 17, 0, 400);
			struct bt_conn *new_conn = NULL;
			int err = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN,
						    &conn_param, &new_conn);
			if (err) {
				LOG_ERR("bt_conn_le_create failed (err %d)", err);
				dialing = false;
				k_work_reschedule(&scan_restart_work, K_MSEC(1000));
			} else {
				k_spinlock_key_t key = k_spin_lock(&rower_conn_lock);
				rower_conn = new_conn;
				k_spin_unlock(&rower_conn_lock, key);
				k_work_reschedule(&dial_timeout_work, K_SECONDS(10));
			}
			return;
		}
	}

	/* Minimal rate-limited scan diagnostic for unmatched PF* / FTMS 0x1826 / strong nearby adv */
	if (ctx.has_ftms_1826 ||
	    (ctx.found && (strncmp(ctx.name, "PF", 2) == 0 || rssi >= -60))) {
		static uint32_t last_diag_ms;
		uint32_t now = k_uptime_get_32();
		if (last_diag_ms == 0u || (now - last_diag_ms) >= 2000u) {
			last_diag_ms = now;
			char addr_str[BT_ADDR_LE_STR_LEN];
			bt_addr_le_to_str(addr, addr_str, sizeof(addr_str));
			LOG_WRN("SCAN_DIAG: type=%u rssi=%d ftms=%d addr=%s name=\"%s\"",
				adv_type, rssi, ctx.has_ftms_1826 ? 1 : 0, addr_str,
				ctx.found ? ctx.name : "");
		}
	}
}

static void start_scan(void)
{
	if (scanning || rower_conn) {
		return;
	}
	/* Use PASSIVE scan during WAIT_OFF (unless probe_active) so zero SCAN_REQ probes hit the console while powering down */
	bool want_active = !wait_console_off || probe_active;
	struct bt_le_scan_param scan_param = {
		.type = want_active ? BT_LE_SCAN_TYPE_ACTIVE : BT_LE_SCAN_TYPE_PASSIVE,
		.options = BT_LE_SCAN_OPT_NONE,
		.interval = BT_GAP_SCAN_FAST_INTERVAL,
		.window = BT_GAP_SCAN_FAST_WINDOW,
	};
	int err = bt_le_scan_start(&scan_param, scan_cb);
	if (err) {
		LOG_ERR("Scan start failed (err %d)", err);
		k_work_reschedule(&scan_restart_work, K_MSEC(1000));
		return;
	}
	scanning = true;
	LOG_INF("%s", wait_console_off
			      ? "Passive watch (WAIT_OFF): waiting for physical PF-R550 to power off..."
			      : "Scanning for real PF-R550 rower...");
}

int rower_central_init(const struct rower_central_cbs *cbs)
{
	if (cbs) {
		user_cbs = *cbs;
	}
	if (!probe_mutex_inited) {
		k_mutex_init(&probe_mutex);
		probe_mutex_inited = true;
	}
	k_work_init_delayable(&scan_restart_work, scan_restart_handler);
	k_work_init_delayable(&dial_timeout_work, dial_timeout_handler);
	k_work_init_delayable(&disc_timeout_work, disc_timeout_handler);
	k_work_init_delayable(&scan_watchdog_work, scan_watchdog_handler);
	k_work_init_delayable(&wait_off_check_work, wait_off_check_handler);
	k_work_init(&upstream_tx_work, upstream_tx_handler);
	start_scan();
	k_work_reschedule(&scan_watchdog_work, K_SECONDS(15));
	return 0;
}

void rower_central_set_rx_filter(uint8_t mode, const char *pattern,
				 const char *self_pf550_name,
				 const char *self_pm5_name,
				 const char *self_ftms_name)
{
	k_spinlock_key_t key = k_spin_lock(&filter_lock);
	rx_filter_mode = (mode == 1u) ? 1u : 0u;
	if (pattern && pattern[0] != '\0') {
		strncpy(rx_filter_pattern, pattern, sizeof(rx_filter_pattern) - 1u);
		rx_filter_pattern[sizeof(rx_filter_pattern) - 1u] = '\0';
	}
	if (self_pf550_name && self_pf550_name[0] != '\0') {
		strncpy(rx_self_pf550_name, self_pf550_name, sizeof(rx_self_pf550_name) - 1u);
		rx_self_pf550_name[sizeof(rx_self_pf550_name) - 1u] = '\0';
	}
	if (self_pm5_name && self_pm5_name[0] != '\0') {
		strncpy(rx_self_pm5_name, self_pm5_name, sizeof(rx_self_pm5_name) - 1u);
		rx_self_pm5_name[sizeof(rx_self_pm5_name) - 1u] = '\0';
	}
	if (self_ftms_name && self_ftms_name[0] != '\0') {
		strncpy(rx_self_ftms_name, self_ftms_name, sizeof(rx_self_ftms_name) - 1u);
		rx_self_ftms_name[sizeof(rx_self_ftms_name) - 1u] = '\0';
	}
	k_spin_unlock(&filter_lock, key);
	LOG_INF("Upstream RX filter updated: mode=%s pattern=\"%s\" self=\"%s\",\"%s\",\"%s\"",
		rx_filter_mode ? "EXACT" : "WILDCARD", rx_filter_pattern,
		rx_self_pf550_name, rx_self_pm5_name, rx_self_ftms_name);
}

void rower_central_get_last_name(char *out, size_t len)
{
	if (!out || len == 0u) {
		return;
	}
	k_spinlock_key_t key = k_spin_lock(&filter_lock);
	strncpy(out, last_rower_name, len - 1u);
	out[len - 1u] = '\0';
	k_spin_unlock(&filter_lock, key);
}

int rower_central_scan_probe(const char *pattern, uint32_t duration_ms,
			     struct rower_scan_entry *out, size_t max_out, size_t *count_out)
{
	if (!out || max_out == 0u || !count_out) {
		return -EINVAL;
	}
	*count_out = 0u;
	if (!probe_mutex_inited) {
		k_mutex_init(&probe_mutex);
		probe_mutex_inited = true;
	}
	if (k_mutex_lock(&probe_mutex, K_NO_WAIT) != 0) {
		return -EBUSY;
	}

	const char *use_pat = (pattern && pattern[0] != '\0') ? pattern : "PF-R550*";
	if (duration_ms < 500u) {
		duration_ms = 500u;
	} else if (duration_ms > 6000u) {
		duration_ms = 6000u;
	}

	k_spinlock_key_t key = k_spin_lock(&filter_lock);
	probe_count = 0u;
	strncpy(probe_pattern, use_pat, sizeof(probe_pattern) - 1u);
	probe_pattern[sizeof(probe_pattern) - 1u] = '\0';
	if (rower_conn != NULL && last_rower_name[0] != '\0' &&
	    wildcard_match(probe_pattern, last_rower_name)) {
		struct rower_scan_entry *e = &probe_entries[probe_count++];
		memset(e, 0, sizeof(*e));
		strncpy(e->name, last_rower_name, sizeof(e->name) - 1u);
		strncpy(e->addr, "CONNECTED", sizeof(e->addr) - 1u);
		e->rssi = 0;
		e->connected = true;
	}
	probe_active = true;
	k_spin_unlock(&filter_lock, key);

	bool was_wait_off = wait_console_off;
	bool started_here = false;
	if (rower_conn == NULL) {
		/* Switch to active scan during probe even if in WAIT_OFF */
		if (scanning && was_wait_off) {
			(void)bt_le_scan_stop();
			scanning = false;
		}
		if (!scanning) {
			start_scan();
			started_here = true;
		}
		uint32_t elapsed = 0u;
		while (elapsed < duration_ms) {
			if (rower_conn != NULL) {
				break;
			}
			k_msleep(100);
			elapsed += 100u;
		}
	}

	key = k_spin_lock(&filter_lock);
	probe_active = false;
	size_t n = probe_count;
	struct rower_scan_entry local[ROWER_PROBE_MAX_ENTRIES];
	if (n > 0u) {
		memcpy(local, probe_entries, n * sizeof(local[0]));
	}
	k_spin_unlock(&filter_lock, key);

	if (rower_conn == NULL && (was_wait_off || started_here)) {
		if (was_wait_off && scanning) {
			(void)bt_le_scan_stop();
			scanning = false;
			start_scan();
		}
	}

	/* Sort: connected first, then RSSI descending */
	for (size_t i = 0; i < n; i++) {
		for (size_t j = i + 1; j < n; j++) {
			bool swap = false;
			if (local[j].connected && !local[i].connected) {
				swap = true;
			} else if (local[j].connected == local[i].connected &&
				   local[j].rssi > local[i].rssi) {
				swap = true;
			}
			if (swap) {
				struct rower_scan_entry tmp = local[i];
				local[i] = local[j];
				local[j] = tmp;
			}
		}
	}

	size_t copy_n = (n < max_out) ? n : max_out;
	if (copy_n > 0u) {
		memcpy(out, local, copy_n * sizeof(out[0]));
	}
	*count_out = copy_n;
	k_mutex_unlock(&probe_mutex);
	return 0;
}

bool rower_central_is_connecting(void)
{
	return dialing || (rower_conn != NULL && !subscribed_2ad1);
}

bool rower_central_is_subscribed(void)
{
	return rower_conn != NULL && subscribed_2ad1;
}

bool rower_central_is_waiting_off(void)
{
	return wait_console_off;
}

uint32_t rower_central_get_scan_reports(void)
{
	return scan_reports_total;
}

const char *rower_central_state_str(void)
{
	if (wait_console_off) {
		return "WAIT_OFF";
	}
	if (rower_conn != NULL && subscribed_2ad1) {
		return "UP";
	}
	if (dialing) {
		return "DIAL";
	}
	if (rower_conn != NULL) {
		return "DISC";
	}
	return scanning ? "SCAN" : "IDLE";
}

void rower_central_disconnect(void)
{
	struct bt_conn *c = ref_rower_conn();
	if (c) {
		bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		bt_conn_unref(c);
	}
}

void rower_central_enter_idle_sleep(void)
{
	wait_console_off = true;
	last_rower_adv_ms = k_uptime_get_32();
	k_work_cancel_delayable(&scan_restart_work);
	k_work_cancel_delayable(&dial_timeout_work);
	k_work_cancel_delayable(&disc_timeout_work);

	LOG_INF("Idle sleep: disconnecting PF-R550 so console can auto-power-off (WAIT_OFF >=20s silence)");
	struct bt_conn *c = ref_rower_conn();
	if (c) {
		bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		bt_conn_unref(c);
		k_work_reschedule(&wait_off_check_work, K_SECONDS(2));
	} else {
		if (scanning) {
			(void)bt_le_scan_stop();
			scanning = false;
		}
		start_scan();
		k_work_reschedule(&wait_off_check_work, K_SECONDS(2));
	}
}

void rower_central_exit_idle_sleep(void)
{
	if (!wait_console_off) {
		return;
	}
	wait_console_off = false;
	k_work_cancel_delayable(&wait_off_check_work);
	LOG_INF("Exited WAIT_OFF manually -> resuming active PF-R550 scan");
	if (scanning) {
		(void)bt_le_scan_stop();
		scanning = false;
	}
	if (!rower_conn) {
		start_scan();
	}
}

int rower_central_write(enum pf550_upstream_char ch, const uint8_t *data, uint16_t len)
{
	if (!rower_conn || !data || len == 0 || len > sizeof(((struct upstream_tx_item *)0)->data)) {
		return -ENOTCONN;
	}
	struct upstream_tx_item item = {
		.ch = ch,
		.len = (uint8_t)len,
	};
	memcpy(item.data, data, len);
	int err = k_msgq_put(&upstream_tx_q, &item, K_NO_WAIT);
	if (err == 0) {
		k_work_submit(&upstream_tx_work);
	}
	return err;
}
