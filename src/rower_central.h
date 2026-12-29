#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "pf550_service.h"

struct rower_scan_entry {
	char   name[32];
	int8_t rssi;
	char   addr[18];
	bool   connected;
};

typedef void (*rower_rx_cb_t)(const uint8_t *data, uint16_t len);
typedef void (*rower_battery_cb_t)(uint8_t pct);
typedef void (*rower_dis_cb_t)(enum pf550_dis_field field, const uint8_t *data, uint16_t len);
typedef void (*rower_state_cb_t)(bool subscribed);

struct rower_central_cbs {
	rower_rx_cb_t      on_2ad1;
	rower_rx_cb_t      on_2ad9;
	rower_rx_cb_t      on_fd09;
	rower_rx_cb_t      on_fec2;
	rower_rx_cb_t      on_fec3;
	rower_rx_cb_t      on_fec4;
	rower_battery_cb_t on_battery;
	rower_dis_cb_t     on_dis;
	rower_state_cb_t   on_state;
};

/**
 * Initialize and start BLE Central scanner for real PF-R550 rower.
 */
int rower_central_init(const struct rower_central_cbs *cbs);

/**
 * Update upstream Central match filter (0=wildcard with * / ?, 1=exact name).
 * Always excludes all configured downstream names (PF550/PM5/FTMS), defaults, and PF550-Sync.
 */
void rower_central_set_rx_filter(uint8_t mode, const char *pattern,
				 const char *self_pf550_name,
				 const char *self_pm5_name,
				 const char *self_ftms_name);

/**
 * Get the most recently matched/connected physical rower name (or empty string).
 */
void rower_central_get_last_name(char *out, size_t len);

/**
 * Perform a bounded active scan probe matching `pattern` (wildcards * / ?).
 * Returns deduplicated candidates sorted with connected device first, then RSSI descending.
 */
int rower_central_scan_probe(const char *pattern, uint32_t duration_ms,
			     struct rower_scan_entry *out, size_t max_out, size_t *count_out);

bool rower_central_is_connecting(void);
bool rower_central_is_subscribed(void);
bool rower_central_is_waiting_off(void);
uint32_t rower_central_get_scan_reports(void);
const char *rower_central_state_str(void);

/**
 * Disconnect current real rower connection (e.g. silence watchdog).
 */
void rower_central_disconnect(void);

/**
 * Enter true idle sleep: disconnect physical PF-R550 console so its own
 * auto-power-off can trigger, then passively watch until advertising stops
 * for >= 20s before returning to normal silent SCAN.
 */
void rower_central_enter_idle_sleep(void);

/**
 * Exit WAIT_OFF immediately and resume active scanning for PF-R550.
 */
void rower_central_exit_idle_sleep(void);

/**
 * Queue an upstream write to the real PF-R550 rower (FEC1 / FEC5 / 2AD9 / FD0A).
 */
int rower_central_write(enum pf550_upstream_char ch, const uint8_t *data, uint16_t len);

/**
 * Convenience wrapper for writing to FEC1.
 */
static inline int rower_central_write_fec1(const uint8_t *data, uint16_t len)
{
	return rower_central_write(PF550_CHAR_FEC1, data, len);
}
