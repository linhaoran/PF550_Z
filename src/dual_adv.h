#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/bluetooth/conn.h>
#include "app_config.h"

typedef void (*dual_adv_conn_cb_t)(enum pf550_ble_id id, struct bt_conn *conn, bool connected);

/**
 * Initialize two independent BLE static identities (ID 0: PF-R550, ID 1: PM5)
 * and create two Legacy-compatible connectable advertising sets.
 * Must be called after bt_enable().
 */
int dual_adv_init(dual_adv_conn_cb_t cb);

/**
 * Enable or disable both peripheral advertising sets.
 */
void dual_adv_set_enabled(bool enable);

/**
 * Dynamically apply downstream BLE enable bitmask (bits 0..2: PF550, PM5, FTMS)
 * and advertising local names. Safe to call before dual_adv_init() or at runtime.
 * Never affects BLE_ID_SYNC.
 */
void dual_adv_apply_radio_cfg(uint8_t out_mask,
			      const char *pf550_name,
			      const char *pm5_name,
			      const char *ftms_name);

/**
 * Check whether a given BLE identity is enabled by runtime radio config.
 * Always returns true for BLE_ID_SYNC and false for out-of-range IDs.
 */
bool dual_adv_is_id_enabled(enum pf550_ble_id id);

/**
 * Get the currently connected peripheral bt_conn for the given identity (or NULL).
 * For presence checks only; use dual_adv_ref_conn() when passing to GATT TX APIs.
 */
struct bt_conn *dual_adv_get_conn(enum pf550_ble_id id);

/**
 * Thread-safely obtain a referenced bt_conn for the given identity (or NULL).
 * Caller MUST call bt_conn_unref() when non-NULL.
 */
struct bt_conn *dual_adv_ref_conn(enum pf550_ble_id id);

/**
 * Check if a given bt_conn belongs to one of the two peripheral identities.
 */
bool dual_adv_is_peripheral(struct bt_conn *conn, enum pf550_ble_id *out_id);

/**
 * Disconnect business peripheral clients (PF550/PM5/FTMS; never touches BLE_ID_SYNC).
 */
void dual_adv_disconnect_all(void);

/**
 * Independently enable/disable the 4th BLE Sync advertising set (ID 3: PF550-Sync).
 */
void dual_adv_sync_set_enabled(bool enable);

/**
 * Disconnect ONLY the BLE Sync peripheral client (ID 3), keeping all business links intact.
 */
void dual_adv_sync_disconnect(void);
