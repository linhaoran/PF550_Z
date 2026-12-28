#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/bluetooth/conn.h>
#include "flight_log.h"

enum ble_sync_state {
	SYNC_STATE_OFF = 0,
	SYNC_STATE_ADV,
	SYNC_STATE_CONNECTED,
	SYNC_STATE_EXIT_WARN,
	SYNC_STATE_HELD,
};

enum ble_sync_exit_reason {
	SYNC_EXIT_NONE          = 0,
	SYNC_EXIT_ROWER_ONLINE  = 1, /* Mode 1: physical rower waking / connecting */
	SYNC_EXIT_WORKOUT_START = 2, /* Mode 2/3: new workout START frame received */
	SYNC_EXIT_ROWING_ACTIVE = 3, /* Mode 2/3: rowing stroke / force activity detected */
};

struct ble_sync_tick_ctx {
	uint32_t now_ms;
	bool     rower_sub;
	bool     rower_conn_busy;
	bool     grace_active;
	bool     wait_off;
	bool     flash_busy;
	bool     sim_active;         /* sim_enabled && !sim_paused */
	bool     stop_since_act;     /* true after GLOBAL STOP until next START or rowing activity */
	uint32_t last_stop_ms;
	uint32_t last_activity_ms;   /* refreshed on rowing activity AND on START frame */
	uint32_t last_start_ms;      /* timestamp of most recent START frame */
	uint32_t rower_sub_since_ms; /* timestamp when physical rower became subscribed */
};

/* Callbacks into main.c for wireless SYS / WAKE / CFG / SIM control */
struct ble_sync_ops {
	int  (*format_sys_json)(char *buf, size_t len);
	void (*wake_rower)(void);
	void (*apply_cfg)(const struct fl_persisted_cfg *cfg);
	int  (*sim_ctrl)(const char *action); /* "on" | "off" | "stop" */
};

void ble_sync_init(const struct ble_sync_ops *ops);
void ble_sync_set_idle_delay_s(uint16_t sec);
void ble_sync_on_conn(struct bt_conn *conn, bool connected);
void ble_sync_tick(const struct ble_sync_tick_ctx *ctx);

bool ble_sync_is_connected(void);
enum ble_sync_state ble_sync_get_state(void);
const char *ble_sync_state_name(enum ble_sync_state st);
