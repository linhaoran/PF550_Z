#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#if IS_ENABLED(CONFIG_PF550_ENABLE_ANT) && IS_ENABLED(CONFIG_ANT)

int      ant_fec_init(void);
void     ant_fec_set_enabled(bool enable);
void     ant_fec_apply_cfg(bool enabled, uint16_t dev_num);
uint16_t ant_fec_get_dev_num(void);
bool     ant_fec_is_open(void);
void     ant_fec_reset(void);
void     ant_fec_on_row_frame(const uint8_t *p, uint8_t len, uint32_t now_ms);
void     ant_fec_on_hr(uint8_t bpm, uint32_t now_ms);
uint32_t ant_fec_get_tx_ticks(void);

#else

static inline int      ant_fec_init(void) { return 0; }
static inline void     ant_fec_set_enabled(bool enable) { ARG_UNUSED(enable); }
static inline void     ant_fec_apply_cfg(bool enabled, uint16_t dev_num)
{
	ARG_UNUSED(enabled); ARG_UNUSED(dev_num);
}
static inline uint16_t ant_fec_get_dev_num(void) { return 0u; }
static inline bool     ant_fec_is_open(void) { return false; }
static inline void ant_fec_reset(void) {}
static inline void ant_fec_on_row_frame(const uint8_t *p, uint8_t len, uint32_t now_ms)
{
	ARG_UNUSED(p); ARG_UNUSED(len); ARG_UNUSED(now_ms);
}
static inline void ant_fec_on_hr(uint8_t bpm, uint32_t now_ms)
{
	ARG_UNUSED(bpm); ARG_UNUSED(now_ms);
}
static inline uint32_t ant_fec_get_tx_ticks(void) { return 0; }

#endif
