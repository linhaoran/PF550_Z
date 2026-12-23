#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <zephyr/bluetooth/conn.h>

enum pf550_upstream_char {
	PF550_CHAR_CP_2AD9 = 0,
	PF550_CHAR_FD0A,
	PF550_CHAR_FEC1,
	PF550_CHAR_FEC5,
};

enum pf550_dis_field {
	PF550_DIS_MFG = 0,
	PF550_DIS_MODEL,
	PF550_DIS_HW,
	PF550_DIS_FW,
	PF550_DIS_SW,
	PF550_DIS_COUNT,
};

typedef void (*pf550_write_cb_t)(enum pf550_upstream_char ch,
				 const uint8_t *data, uint16_t len);

/**
 * Initialize PF-R550 GATT server callbacks.
 */
void pf550_service_init(pf550_write_cb_t write_cb);

/**
 * Notify PF-R550 service when Identity 0 client connects or disconnects
 * (resets in-flight TX backpressure counter).
 */
void pf550_service_on_conn(bool connected);

/**
 * Mirror real PF-R550 Device Information strings (0x180A) into local GATT DB.
 */
void pf550_service_set_dis(enum pf550_dis_field field, const uint8_t *data, uint16_t len);

/**
 * Push raw 0x2AD1 Rower Data notification to connected Chuandao (Identity 0) client.
 */
int pf550_service_notify_row_data(struct bt_conn *conn, const uint8_t *data, uint16_t len);

/**
 * Forward 0x2AD9 FTMS Control Point indication from real rower to Chuandao client.
 */
int pf550_service_indicate_cp(struct bt_conn *conn, const uint8_t *data, uint16_t len);

/**
 * Forward 0xFD09 notification from real rower to Chuandao client.
 */
int pf550_service_notify_fd09(struct bt_conn *conn, const uint8_t *data, uint16_t len);

/**
 * Forward FEC2 / FEC3 / FEC4 notifications from real rower to Chuandao client.
 */
int pf550_service_notify_fec2(struct bt_conn *conn, const uint8_t *data, uint16_t len);
int pf550_service_notify_fec3(struct bt_conn *conn, const uint8_t *data, uint16_t len);
int pf550_service_notify_fec4(struct bt_conn *conn, const uint8_t *data, uint16_t len);
bool pf550_service_is_fec2_subscribed(struct bt_conn *conn);

/**
 * Update battery level value and notify if subscribed.
 */
void pf550_service_set_battery(struct bt_conn *conn, uint8_t pct);

/**
 * Toggle verbose hex dump logging of mirrored traffic.
 */
void pf550_service_set_dump(bool enable);

/**
 * Total count of high-rate Chuandao notifications skipped due to TX backpressure.
 */
uint32_t pf550_service_get_tx_skips(void);
