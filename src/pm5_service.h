#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <zephyr/bluetooth/conn.h>

#if IS_ENABLED(CONFIG_PF550_ENABLE_PM5)

/**
 * Notify PM5 service that an ErgData peripheral client connected or disconnected.
 */
void pm5_service_on_conn(struct bt_conn *conn, bool connected);

/**
 * Reset PM5 workout session state.
 */
void pm5_service_reset_workout(bool clear_program);

/**
 * Feed raw PF-R550 0x2AD1 frame (0x00FE main, 0x0180 summary, 0x0140 force curve).
 */
void pm5_service_on_row_frame(const uint8_t *p, uint8_t len, uint32_t now_ms);

/**
 * Feed raw PF-R550 private FEC2 frame (0x400B drive pos, 0x250B start/stop + timestamp).
 */
void pm5_service_on_fec2_frame(const uint8_t *p, uint8_t len);

/**
 * Feed live heart rate (bpm; 0 = invalid/disconnected) from physical rower console.
 */
void pm5_service_on_hr(uint8_t bpm, uint32_t now_ms);

/**
 * Trigger PM5 end-of-workout summary & Ready state from a global synchronized STOP
 * (e.g. physical rower console STOP or Chuandao FEC1 STOP).
 */
void pm5_service_on_global_stop(uint32_t now_ms);

/**
 * Periodic PM5 notification pump (call from main loop).
 */
void pm5_service_tick(uint32_t now_ms, bool rower_live);

/**
 * If ErgData sent a stop command via CSAFE SET_SCREENSTATE, fills out_cmd[11]
 * with a PF-R550 FEC1 STOP frame (25 0B 02 ...) and returns true.
 */
bool pm5_service_take_rower_stop_request(uint8_t out_cmd[11], uint32_t now_ms);

/**
 * Diagnostic & lifecycle helpers.
 */
bool pm5_service_has_unsaved_workout(void);
bool pm5_service_is_summary_busy(void);
uint32_t pm5_service_get_curves_sent(void);
uint32_t pm5_service_get_csafe_rx(void);

/**
 * Toggle force curve diagnostic trace (emits FC_PM5_HDR / FC_PM5_DAT over USB log).
 */
void pm5_service_set_curve_log(bool enable);
bool pm5_service_get_curve_log(void);

#else

static inline void pm5_service_on_conn(struct bt_conn *conn, bool connected)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(connected);
}
static inline void pm5_service_reset_workout(bool clear_program)
{
	ARG_UNUSED(clear_program);
}
static inline void pm5_service_on_row_frame(const uint8_t *p, uint8_t len, uint32_t now_ms)
{
	ARG_UNUSED(p);
	ARG_UNUSED(len);
	ARG_UNUSED(now_ms);
}
static inline void pm5_service_on_fec2_frame(const uint8_t *p, uint8_t len)
{
	ARG_UNUSED(p);
	ARG_UNUSED(len);
}
static inline void pm5_service_on_hr(uint8_t bpm, uint32_t now_ms)
{
	ARG_UNUSED(bpm);
	ARG_UNUSED(now_ms);
}
static inline void pm5_service_on_global_stop(uint32_t now_ms)
{
	ARG_UNUSED(now_ms);
}
static inline void pm5_service_tick(uint32_t now_ms, bool rower_live)
{
	ARG_UNUSED(now_ms);
	ARG_UNUSED(rower_live);
}
static inline bool pm5_service_take_rower_stop_request(uint8_t out_cmd[11], uint32_t now_ms)
{
	ARG_UNUSED(out_cmd);
	ARG_UNUSED(now_ms);
	return false;
}
static inline bool pm5_service_has_unsaved_workout(void) { return false; }
static inline bool pm5_service_is_summary_busy(void) { return false; }
static inline uint32_t pm5_service_get_curves_sent(void) { return 0; }
static inline uint32_t pm5_service_get_csafe_rx(void) { return 0; }
static inline void pm5_service_set_curve_log(bool enable) { ARG_UNUSED(enable); }
static inline bool pm5_service_get_curve_log(void) { return false; }

#endif
