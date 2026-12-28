#pragma once

#include <stdint.h>
#include <stdbool.h>

enum status_led_mode {
	LED_MODE_BOOT = 0,       /* 0.5s solid soft glow on power-on */
	LED_MODE_SEARCH,         /* Smooth 3s breathing wave (0% <-> 3.5%): scanning for PF-R550 */
	LED_MODE_CONNECTING,     /* Fast crisp blink (120ms/120ms): connecting / discovering */
	LED_MODE_WAIT_DATA,      /* Double-blip / 1.2s on dark base: subscribed, awaiting first frame */
	LED_MODE_LIVE_IDLE,      /* Steady 3.2% soft glow: rower live + ANT+ active, 0 BLE apps */
	LED_MODE_CONN_1,         /* Dim 0.5% glow + 1 bright-soft 6% pulse / 2.4s: 1 BLE app */
	LED_MODE_CONN_2,         /* Dim 0.5% glow + 2 bright-soft 6% pulses / 2.4s: 2 BLE apps */
	LED_MODE_CONN_3,         /* Dim 0.5% glow + 3 bright-soft 6% pulses / 2.4s: 3 BLE apps */
	LED_MODE_GRACE,          /* Urgent 400ms/400ms blink (5%): rower lost, 10s grace countdown */
	LED_MODE_IDLE_SLEEP,     /* Silent standby (>5min no stroke): dark with tiny 1.5% blip / 5s */
	LED_MODE_ERROR,          /* Ultra-fast strobe (60ms/60ms at 8%): fatal / radio fault */
	LED_MODE_COUNT,
};

int  status_led_init(void);
void status_led_update(enum status_led_mode mode, uint32_t now_ms);
void status_led_set_override(int mode); /* -1 = auto, 0..LED_MODE_COUNT-1 = forced */
int  status_led_get_override(void);
void status_led_set_dim(uint8_t dim_mode); /* 0=normal, 1=night 20% dim, 2=night off (alerts only) */
uint8_t status_led_get_dim(void);
const char *status_led_mode_name(enum status_led_mode mode);
