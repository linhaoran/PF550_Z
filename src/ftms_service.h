#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <zephyr/bluetooth/conn.h>

/**
 * Notify standard FTMS service (Identity 2, e.g. MyWhoosh) of connect/disconnect.
 */
void ftms_service_on_conn(struct bt_conn *conn, bool connected);

/**
 * Feed raw PF-R550 0x2AD1 frame (0x00FE main frame) into standard FTMS rower engine.
 * Translates into 100% Bluetooth SIG standard 20-byte 0x2AD1 Rower Data (0.5 SPM units,
 * distance, pace, power, elapsed time) with zero proprietary PF-R550 frames.
 */
void ftms_service_on_row_frame(const uint8_t *p, uint8_t len, uint32_t now_ms);

/**
 * Feed live heart rate (bpm; 0 = invalid/disconnected) from physical rower console.
 */
void ftms_service_on_hr(uint8_t bpm, uint32_t now_ms);

/**
 * Global synchronized stop notification (from physical rower / Chuandao / ErgData).
 * FTMS Scheme B: pure follower — notifies Stopped (0x2ADA) & Idle (0x2AD3) and resets local session.
 */
void ftms_service_on_global_stop(void);

/**
 * Periodic tick (e.g. sends idle / heartbeat updates when connected).
 */
void ftms_service_tick(uint32_t now_ms, bool rower_live);

/**
 * Diagnostic counter: successful standard FTMS 0x2AD1 notifications sent.
 */
uint32_t ftms_service_get_tx_ok(void);
