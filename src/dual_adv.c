#include "dual_adv.h"
#include "flight_log.h"

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>

LOG_MODULE_REGISTER(dual_adv, LOG_LEVEL_INF);

static struct bt_le_ext_adv *adv_sets[BLE_ID_COUNT];
static struct bt_conn *periph_conns[BLE_ID_COUNT];
static struct k_spinlock conn_lock;
static bool adv_running[BLE_ID_COUNT];
static bool adv_enabled;
static bool sync_adv_enabled;
static uint8_t out_enable_mask = 0x0Fu;
static dual_adv_conn_cb_t user_cb;

/* Mutable downstream advertising name buffers (persist across bt_le_ext_adv_set_data) */
static char adv_name_pf550[16] = CONFIG_PF550_ADV_NAME;
static char adv_name_pm5[25]   = CONFIG_PM5_ADV_NAME;
static char adv_name_ftms[16]  = CONFIG_FTMS_ADV_NAME;

static struct k_work_delayable adv_restart_work;
static struct k_work_delayable sync_adv_restart_work;
static struct k_work_delayable periph_param_work[BLE_ID_COUNT];

static const char *id_label(enum pf550_ble_id id)
{
	switch (id) {
	case BLE_ID_PF550: return "PF-R550";
	case BLE_ID_PM5:   return "PM5";
	case BLE_ID_FTMS:  return "FTMS";
	case BLE_ID_SYNC:  return "SYNC";
	default:           return "?";
	}
}

static void periph_param_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	enum pf550_ble_id id = (enum pf550_ble_id)(dwork - periph_param_work);
	if (id != BLE_ID_PM5 && id != BLE_ID_FTMS) {
		return;
	}
	struct bt_conn *c = dual_adv_ref_conn(id);
	if (!c) {
		return;
	}
	/*
	 * PM5 (ErgData) & FTMS (MyWhoosh) only need 2-4 Hz updates. Requesting 45..60ms
	 * (iOS-compliant 15ms span) keeps MPSL radio headroom clear for Central (21.25ms)
	 * and Chuandao passthrough.
	 */
	static const struct bt_le_conn_param low_rate_param = BT_LE_CONN_PARAM_INIT(36, 48, 0, 500);
	int err = bt_conn_le_param_update(c, &low_rate_param);
	if (err && err != -EALREADY) {
		LOG_WRN("Peripheral id=%d (%s) param update err=%d", id, id_label(id), err);
	}
	bt_conn_unref(c);
}

static const char *id_adv_name(enum pf550_ble_id id)
{
	switch (id) {
	case BLE_ID_PF550: return adv_name_pf550;
	case BLE_ID_PM5:   return adv_name_pm5;
	case BLE_ID_FTMS:  return adv_name_ftms;
	case BLE_ID_SYNC:  return CONFIG_PF550_SYNC_ADV_NAME;
	default:           return "?";
	}
}

/*
 * Identity 0: PF-R550-0200012 (Legacy ADV_IND <= 31 bytes)
 *   Flags (3B) + UUID16 0x1826 (4B) + Service Data 0x16 {26 18 01 10 00} (7B) + Name (2+N B, max N=15)
 */
static const uint8_t ftms_rower_svc_data[] = { 0x26, 0x18, 0x01, 0x10, 0x00 };

static struct bt_data pf550_ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID16_ALL, BT_UUID_16_ENCODE(0x1826)),
	BT_DATA(BT_DATA_SVC_DATA16, ftms_rower_svc_data, sizeof(ftms_rower_svc_data)),
	{ .type = BT_DATA_NAME_COMPLETE, .data_len = 0, .data = (const uint8_t *)adv_name_pf550 },
};

/*
 * Identity 1: PM5 430550012 Row
 *   AD: Flags (3B) + Concept2 Discovery 128-bit UUID ce060000-... (18B) = 21B
 *   SD: Complete Local Name (2+N B, max N=24)
 */
static const struct bt_data pm5_ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, C2_UUID_VAL(0x0000)),
};

static struct bt_data pm5_sd[] = {
	{ .type = BT_DATA_NAME_COMPLETE, .data_len = 0, .data = (const uint8_t *)adv_name_pm5 },
};

/*
 * Identity 2: PF550-FTMS-Row (Standard Bluetooth SIG FTMS Rower for MyWhoosh / EXR / Kinomap)
 *   AD: Flags (3B) + UUID16 0x1826 (4B) + Service Data 0x16 {26 18 01 10 00} (7B) + Name (2+N B, max N=15)
 */
static struct bt_data ftms_ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID16_ALL, BT_UUID_16_ENCODE(0x1826)),
	BT_DATA(BT_DATA_SVC_DATA16, ftms_rower_svc_data, sizeof(ftms_rower_svc_data)),
	{ .type = BT_DATA_NAME_COMPLETE, .data_len = 0, .data = (const uint8_t *)adv_name_ftms },
};

static void sync_adv_name_lens(void)
{
	size_t n0 = strlen(adv_name_pf550);
	size_t n1 = strlen(adv_name_pm5);
	size_t n2 = strlen(adv_name_ftms);
	pf550_ad[3].data = (const uint8_t *)adv_name_pf550;
	pf550_ad[3].data_len = (uint8_t)((n0 > 15u) ? 15u : n0);
	pm5_sd[0].data = (const uint8_t *)adv_name_pm5;
	pm5_sd[0].data_len = (uint8_t)((n1 > 24u) ? 24u : n1);
	ftms_ad[3].data = (const uint8_t *)adv_name_ftms;
	ftms_ad[3].data_len = (uint8_t)((n2 > 15u) ? 15u : n2);
}

/*
 * Identity 3: PF550-Sync (Idle / Post-Workout BLE Log & COACH Blackbox Sync)
 *   AD: Flags (3B) + 128-bit Sync Service UUID (18B) = 21B
 *   SD: Complete Local Name "PF550-Sync" (12B)
 */
static const struct bt_data sync_ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, PF_SYNC_UUID_VAL(0x0)),
};

static const struct bt_data sync_sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_PF550_SYNC_ADV_NAME, sizeof(CONFIG_PF550_SYNC_ADV_NAME) - 1),
};

static void start_adv_for(enum pf550_ble_id id)
{
	k_spinlock_key_t key = k_spin_lock(&conn_lock);
	bool connected = (periph_conns[id] != NULL);
	k_spin_unlock(&conn_lock, key);

	bool enabled = (id == BLE_ID_SYNC)
			       ? sync_adv_enabled
			       : (adv_enabled && ((out_enable_mask & BIT(id)) != 0u));
	if (!enabled || !adv_sets[id] || connected || adv_running[id]) {
		return;
	}

	int err = bt_le_ext_adv_start(adv_sets[id], BT_LE_EXT_ADV_START_DEFAULT);
	if (err) {
		LOG_ERR("Adv start failed for id=%d (err %d)", id, err);
		if (id == BLE_ID_SYNC) {
			k_work_reschedule(&sync_adv_restart_work, K_MSEC(500));
		} else {
			k_work_reschedule(&adv_restart_work, K_MSEC(500));
		}
		return;
	}

	adv_running[id] = true;
	LOG_INF("Advertising started: id=%d (%s)", id, id_adv_name(id));
}

static void stop_adv_for(enum pf550_ble_id id)
{
	if (!adv_sets[id] || !adv_running[id]) {
		return;
	}

	int err = bt_le_ext_adv_stop(adv_sets[id]);
	if (err) {
		LOG_WRN("Adv stop failed for id=%d (err %d)", id, err);
	}
	adv_running[id] = false;
}

static void adv_restart_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	if (!adv_enabled) {
		return;
	}
	for (int i = 0; i < BLE_ID_BIZ_COUNT; i++) {
		start_adv_for((enum pf550_ble_id)i);
	}
}

static void sync_adv_restart_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	if (!sync_adv_enabled) {
		return;
	}
	start_adv_for(BLE_ID_SYNC);
}

static void on_adv_connected(struct bt_le_ext_adv *adv,
			     struct bt_le_ext_adv_connected_info *info)
{
	enum pf550_ble_id id = BLE_ID_PF550;
	for (int i = 0; i < BLE_ID_COUNT; i++) {
		if (adv == adv_sets[i]) {
			id = (enum pf550_ble_id)i;
			break;
		}
	}

	char addr_str[BT_ADDR_LE_STR_LEN];

	adv_running[id] = false;
	k_spinlock_key_t key = k_spin_lock(&conn_lock);
	struct bt_conn *old = periph_conns[id];
	periph_conns[id] = bt_conn_ref(info->conn);
	k_spin_unlock(&conn_lock, key);
	if (old) {
		bt_conn_unref(old);
	}

	bt_addr_le_to_str(bt_conn_get_dst(info->conn), addr_str, sizeof(addr_str));
	struct bt_conn_info cinfo;
	if (bt_conn_get_info(info->conn, &cinfo) == 0) {
		LOG_INF("Peripheral CONNECTED on id=%d (%s) from %s (int=%u.%02ums lat=%u to=%ums)",
			id, id_label(id), addr_str,
			(cinfo.le.interval * 125u) / 100u, (cinfo.le.interval * 125u) % 100u,
			cinfo.le.latency, cinfo.le.timeout * 10u);
		flight_log_event(FL_EV_INF, "PERIPH id=%d(%s) CONN int=%u.%02u to=%u",
				 id, id_label(id),
				 (cinfo.le.interval * 125u) / 100u,
				 (cinfo.le.interval * 125u) % 100u,
				 cinfo.le.timeout * 10u);
	} else {
		LOG_INF("Peripheral CONNECTED on id=%d (%s) from %s", id, id_label(id), addr_str);
	}

	if (id == BLE_ID_PM5 || id == BLE_ID_FTMS) {
		k_work_reschedule(&periph_param_work[id], K_SECONDS(5));
	}

	if (user_cb) {
		user_cb(id, info->conn, true);
	}
}

static const struct bt_le_ext_adv_cb adv_cb = {
	.connected = on_adv_connected,
};

static void on_bt_disconnected(struct bt_conn *conn, uint8_t reason)
{
	for (int i = 0; i < BLE_ID_COUNT; i++) {
		k_spinlock_key_t key = k_spin_lock(&conn_lock);
		struct bt_conn *old = NULL;
		if (periph_conns[i] == conn) {
			old = periph_conns[i];
			periph_conns[i] = NULL;
		}
		k_spin_unlock(&conn_lock, key);

		if (old) {
			k_work_cancel_delayable(&periph_param_work[i]);
			LOG_INF("Peripheral DISCONNECTED on id=%d (%s), reason=0x%02x",
				i, id_label((enum pf550_ble_id)i), reason);
			if (i != BLE_ID_SYNC) {
				flight_log_on_periph_disc((uint8_t)i, reason, k_uptime_get_32());
			}
			if (user_cb) {
				user_cb((enum pf550_ble_id)i, old, false);
			}
			bt_conn_unref(old);
			if (i == BLE_ID_SYNC) {
				if (sync_adv_enabled) {
					k_work_reschedule(&sync_adv_restart_work, K_MSEC(250));
				}
			} else if (adv_enabled) {
				k_work_reschedule(&adv_restart_work, K_MSEC(200));
			}
			return;
		}
	}
}

static void on_bt_le_param_updated(struct bt_conn *conn, uint16_t interval,
				   uint16_t latency, uint16_t timeout)
{
	enum pf550_ble_id id;
	if (!dual_adv_is_peripheral(conn, &id)) {
		return;
	}
	LOG_INF("Peripheral id=%d (%s) conn params: int=%u.%02ums lat=%u to=%ums",
		id, id_label(id),
		(interval * 125u) / 100u, (interval * 125u) % 100u,
		latency, timeout * 10u);
	flight_log_event(FL_EV_INF, "PERIPH id=%d(%s) param=%u.%02u lat=%u to=%u",
			 id, id_label(id),
			 (interval * 125u) / 100u, (interval * 125u) % 100u,
			 latency, timeout * 10u);
}

#if IS_ENABLED(CONFIG_BT_USER_PHY_UPDATE)
static void on_bt_le_phy_updated(struct bt_conn *conn, struct bt_conn_le_phy_info *param)
{
	enum pf550_ble_id id;
	if (!param || !dual_adv_is_peripheral(conn, &id)) {
		return;
	}
	LOG_INF("Peripheral id=%d (%s) PHY updated: tx=%u rx=%u",
		id, id_label(id), param->tx_phy, param->rx_phy);
}
#endif

BT_CONN_CB_DEFINE(dual_adv_conn_cb) = {
	.disconnected = on_bt_disconnected,
	.le_param_updated = on_bt_le_param_updated,
#if IS_ENABLED(CONFIG_BT_USER_PHY_UPDATE)
	.le_phy_updated = on_bt_le_phy_updated,
#endif
};

static int create_adv_set(enum pf550_ble_id id,
			  const struct bt_data *ad, size_t ad_len,
			  const struct bt_data *sd, size_t sd_len)
{
	/*
	 * Crucial: Do NOT set BT_LE_ADV_OPT_EXT_ADV!
	 * Using Legacy connectable PDUs on independent identities guarantees
	 * iOS/Android/PC apps see standard BLE devices.
	 * BLE_ID_SYNC uses gentle 400-500ms slow advertising to keep idle radio quiet.
	 */
	struct bt_le_adv_param param = {
		.id = (uint8_t)id,
		.sid = (uint8_t)id,
		.secondary_max_skip = 0,
		.options = PF550_ADV_OPT_CONN | BT_LE_ADV_OPT_SCANNABLE,
		.interval_min = (id == BLE_ID_SYNC) ? 0x0280u : BT_GAP_ADV_FAST_INT_MIN_2, /* 400ms vs 100ms */
		.interval_max = (id == BLE_ID_SYNC) ? 0x0320u : BT_GAP_ADV_FAST_INT_MAX_2, /* 500ms vs 150ms */
		.peer = NULL,
	};

	int err = bt_le_ext_adv_create(&param, &adv_cb, &adv_sets[id]);
	if (err) {
		LOG_ERR("bt_le_ext_adv_create failed for id=%d (err %d)", id, err);
		return err;
	}

	err = bt_le_ext_adv_set_data(adv_sets[id], ad, ad_len, sd, sd_len);
	if (err) {
		LOG_ERR("bt_le_ext_adv_set_data failed for id=%d (err %d)", id, err);
		return err;
	}

	return 0;
}

int dual_adv_init(dual_adv_conn_cb_t cb)
{
	user_cb = cb;
	k_work_init_delayable(&adv_restart_work, adv_restart_handler);
	k_work_init_delayable(&sync_adv_restart_work, sync_adv_restart_handler);
	for (int i = 0; i < BLE_ID_COUNT; i++) {
		k_work_init_delayable(&periph_param_work[i], periph_param_handler);
	}

	/*
	 * Derive deterministic, distinct static random MAC addresses from
	 * the board's base identity.
	 */
	bt_addr_le_t addrs[CONFIG_BT_ID_MAX];
	size_t count = CONFIG_BT_ID_MAX;
	bt_id_get(addrs, &count);

	bt_addr_le_t base = addrs[0];
	base.type = BT_ADDR_LE_RANDOM;
	base.a.val[5] |= 0xC0;

	/* Reset ID 0 to a fresh deterministic MAC */
	bt_addr_le_t addr0 = base;
	addr0.a.val[0] ^= 0x11;
	int err = bt_id_reset(BT_ID_DEFAULT, &addr0, NULL);
	if (err < 0) {
		LOG_WRN("bt_id_reset(0) failed (err %d), keeping default ID 0", err);
	}

	/* Create ID 1 (PM5), ID 2 (Standard FTMS Rower), and ID 3 (BLE Sync) */
	static const uint8_t xor_mask[BLE_ID_COUNT] = { 0x11, 0x22, 0x33, 0x44 };
	for (int i = 1; i < BLE_ID_COUNT; i++) {
		bt_addr_le_t a = base;
		a.a.val[0] ^= xor_mask[i];
		int id = bt_id_create(&a, NULL);
		if (id < 0) {
			LOG_ERR("bt_id_create failed for slot %d (err %d)", i, id);
			return id;
		}
		LOG_INF("Created BLE identity id=%d", id);
	}

	/* Print all identities so user can verify distinct MAC addresses */
	count = CONFIG_BT_ID_MAX;
	bt_id_get(addrs, &count);
	for (size_t i = 0; i < count && i < BLE_ID_COUNT; i++) {
		char str[BT_ADDR_LE_STR_LEN];
		bt_addr_le_to_str(&addrs[i], str, sizeof(str));
		LOG_INF("BLE Identity %u (%s): %s",
			(unsigned)i, id_adv_name((enum pf550_ble_id)i), str);
	}

	sync_adv_name_lens();
	err = create_adv_set(BLE_ID_PF550, pf550_ad, ARRAY_SIZE(pf550_ad), NULL, 0);
	if (err) {
		return err;
	}

#if IS_ENABLED(CONFIG_PF550_ENABLE_PM5)
	err = create_adv_set(BLE_ID_PM5, pm5_ad, ARRAY_SIZE(pm5_ad), pm5_sd, ARRAY_SIZE(pm5_sd));
	if (err) {
		return err;
	}
#else
	LOG_INF("PM5 advertising & GATT disabled (CONFIG_PF550_ENABLE_PM5=n)");
#endif

	err = create_adv_set(BLE_ID_FTMS, ftms_ad, ARRAY_SIZE(ftms_ad), NULL, 0);
	if (err) {
		return err;
	}

	err = create_adv_set(BLE_ID_SYNC, sync_ad, ARRAY_SIZE(sync_ad), sync_sd, ARRAY_SIZE(sync_sd));
	if (err) {
		return err;
	}

	return 0;
}

void dual_adv_set_enabled(bool enable)
{
	adv_enabled = enable;
	if (enable) {
		k_work_reschedule(&adv_restart_work, K_NO_WAIT);
	} else {
		k_work_cancel_delayable(&adv_restart_work);
		for (int i = 0; i < BLE_ID_BIZ_COUNT; i++) {
			stop_adv_for((enum pf550_ble_id)i);
		}
	}
}

void dual_adv_apply_radio_cfg(uint8_t out_mask,
			      const char *pf550_name,
			      const char *pm5_name,
			      const char *ftms_name)
{
	out_enable_mask = out_mask & 0x0Fu;
	if (pf550_name && pf550_name[0] != '\0') {
		strncpy(adv_name_pf550, pf550_name, sizeof(adv_name_pf550) - 1u);
		adv_name_pf550[sizeof(adv_name_pf550) - 1u] = '\0';
	}
	if (pm5_name && pm5_name[0] != '\0') {
		strncpy(adv_name_pm5, pm5_name, sizeof(adv_name_pm5) - 1u);
		adv_name_pm5[sizeof(adv_name_pm5) - 1u] = '\0';
	}
	if (ftms_name && ftms_name[0] != '\0') {
		strncpy(adv_name_ftms, ftms_name, sizeof(adv_name_ftms) - 1u);
		adv_name_ftms[sizeof(adv_name_ftms) - 1u] = '\0';
	}
	sync_adv_name_lens();

	for (int i = 0; i < BLE_ID_BIZ_COUNT; i++) {
		enum pf550_ble_id id = (enum pf550_ble_id)i;
		if (!adv_sets[id]) {
			continue;
		}
		bool was_running = adv_running[id];
		if (was_running) {
			stop_adv_for(id);
		}
		int err = 0;
		if (id == BLE_ID_PF550) {
			err = bt_le_ext_adv_set_data(adv_sets[id], pf550_ad, ARRAY_SIZE(pf550_ad), NULL, 0);
		} else if (id == BLE_ID_PM5) {
#if IS_ENABLED(CONFIG_PF550_ENABLE_PM5)
			err = bt_le_ext_adv_set_data(adv_sets[id], pm5_ad, ARRAY_SIZE(pm5_ad), pm5_sd, ARRAY_SIZE(pm5_sd));
#endif
		} else if (id == BLE_ID_FTMS) {
			err = bt_le_ext_adv_set_data(adv_sets[id], ftms_ad, ARRAY_SIZE(ftms_ad), NULL, 0);
		}
		if (err) {
			LOG_WRN("Dynamic adv_set_data id=%d err=%d", id, err);
		}
		if ((out_enable_mask & BIT(id)) == 0u) {
			/* Ensure disabled identity is not advertising (keep existing conn clean or disconnect) */
			stop_adv_for(id);
		} else if (adv_enabled) {
			start_adv_for(id);
		}
	}
	LOG_INF("Downstream BLE cfg applied: mask=0x%x PF=\"%s\" PM5=\"%s\" FTMS=\"%s\"",
		out_enable_mask, adv_name_pf550, adv_name_pm5, adv_name_ftms);
}

bool dual_adv_is_id_enabled(enum pf550_ble_id id)
{
	if (id >= BLE_ID_COUNT) {
		return false;
	}
	if (id == BLE_ID_SYNC) {
		return true;
	}
	k_spinlock_key_t key = k_spin_lock(&conn_lock);
	bool en = (out_enable_mask & BIT(id)) != 0u;
	k_spin_unlock(&conn_lock, key);
	return en;
}

void dual_adv_sync_set_enabled(bool enable)
{
	sync_adv_enabled = enable;
	if (enable) {
		k_work_reschedule(&sync_adv_restart_work, K_NO_WAIT);
	} else {
		k_work_cancel_delayable(&sync_adv_restart_work);
		stop_adv_for(BLE_ID_SYNC);
	}
}

void dual_adv_sync_disconnect(void)
{
	struct bt_conn *c = dual_adv_ref_conn(BLE_ID_SYNC);
	if (c) {
		bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		bt_conn_unref(c);
	}
}

struct bt_conn *dual_adv_get_conn(enum pf550_ble_id id)
{
	if (id >= BLE_ID_COUNT) {
		return NULL;
	}
	return periph_conns[id];
}

struct bt_conn *dual_adv_ref_conn(enum pf550_ble_id id)
{
	if (id >= BLE_ID_COUNT) {
		return NULL;
	}
	k_spinlock_key_t key = k_spin_lock(&conn_lock);
	struct bt_conn *c = periph_conns[id] ? bt_conn_ref(periph_conns[id]) : NULL;
	k_spin_unlock(&conn_lock, key);
	return c;
}

bool dual_adv_is_peripheral(struct bt_conn *conn, enum pf550_ble_id *out_id)
{
	for (int i = 0; i < BLE_ID_COUNT; i++) {
		if (periph_conns[i] == conn) {
			if (out_id) {
				*out_id = (enum pf550_ble_id)i;
			}
			return true;
		}
	}
	return false;
}

void dual_adv_disconnect_all(void)
{
	for (int i = 0; i < BLE_ID_BIZ_COUNT; i++) {
		struct bt_conn *c = dual_adv_ref_conn((enum pf550_ble_id)i);
		if (c) {
			bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
			bt_conn_unref(c);
		}
	}
}
