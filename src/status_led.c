#include "status_led.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/gpio.h>

LOG_MODULE_REGISTER(status_led, LOG_LEVEL_INF);

/* Hardware PWM 1 kHz (1000 us period) — multi-level soft-glow brightness (zero glare) */
#define LED_PWM_PERIOD_NS  PWM_MSEC(1)
#define DUTY_OFF_US         0u
#define DUTY_FLOOR_US       5u   /* 0.5% dim live floor */
#define DUTY_SLEEP_US      15u   /* 1.5% standby blip */
#define DUTY_SOFT_US       32u   /* 3.2% comfortable soft glow */
#define DUTY_GRACE_US      50u   /* 5.0% grace warning */
#define DUTY_PULSE_US      65u   /* 6.5% crisp counted pulse on 0.5% floor */
#define DUTY_ERR_US        80u   /* 8.0% fault strobe */

#if DT_NODE_EXISTS(DT_ALIAS(pwm_led0)) && IS_ENABLED(CONFIG_PWM)
static const struct pwm_dt_spec pwm_led = PWM_DT_SPEC_GET(DT_ALIAS(pwm_led0));
static bool use_pwm;
#endif

#if DT_NODE_EXISTS(DT_ALIAS(led0))
static const struct gpio_dt_spec gpio_led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
static bool use_gpio;
#endif

static enum status_led_mode cur_mode = LED_MODE_BOOT;
static uint32_t mode_start_ms;
static int override_mode = -1;
static uint8_t dim_mode = 0u; /* 0=normal, 1=night 20%, 2=night off except GRACE/ERROR */
static int32_t last_duty_us = -1;

static const char *const mode_names[LED_MODE_COUNT] = {
	[LED_MODE_BOOT]       = "BOOT",
	[LED_MODE_SEARCH]     = "SEARCH",
	[LED_MODE_CONNECTING] = "CONNECTING",
	[LED_MODE_WAIT_DATA]  = "WAIT_DATA",
	[LED_MODE_LIVE_IDLE]  = "LIVE_IDLE",
	[LED_MODE_CONN_1]     = "CONN_1",
	[LED_MODE_CONN_2]     = "CONN_2",
	[LED_MODE_CONN_3]     = "CONN_3",
	[LED_MODE_GRACE]      = "GRACE",
	[LED_MODE_IDLE_SLEEP] = "IDLE_SLEEP",
	[LED_MODE_ERROR]      = "ERROR",
};

const char *status_led_mode_name(enum status_led_mode mode)
{
	if (mode >= LED_MODE_COUNT) {
		return "UNKNOWN";
	}
	return mode_names[mode];
}

static void apply_duty_us(uint32_t duty_us)
{
	if ((int32_t)duty_us == last_duty_us) {
		return;
	}
	last_duty_us = (int32_t)duty_us;

#if DT_NODE_EXISTS(DT_ALIAS(pwm_led0)) && IS_ENABLED(CONFIG_PWM)
	if (use_pwm) {
		(void)pwm_set_dt(&pwm_led, LED_PWM_PERIOD_NS, PWM_USEC(duty_us));
		return;
	}
#endif
#if DT_NODE_EXISTS(DT_ALIAS(led0))
	if (use_gpio) {
		(void)gpio_pin_set_dt(&gpio_led, duty_us > DUTY_FLOOR_US ? 1 : 0);
	}
#endif
}

static uint32_t eval_duty_us(enum status_led_mode mode, uint32_t t)
{
	uint32_t cyc24 = t % 2400u;

	switch (mode) {
	case LED_MODE_BOOT:
		return (t < 500u) ? DUTY_SOFT_US : DUTY_OFF_US;

	case LED_MODE_SEARCH: {
		/* Smooth 3.0s breathing wave: 0 us -> 36 us -> 0 us */
		uint32_t p = t % 3000u;
		uint32_t tri = (p < 1500u) ? p : (3000u - p);
		/* Quadratic curve feels much smoother to human eye */
		return (tri * tri * 36u) / (1500u * 1500u);
	}

	case LED_MODE_CONNECTING:
		/* Fast crisp ON/OFF blink (120ms/120ms) */
		return ((t % 240u) < 120u) ? DUTY_SOFT_US : DUTY_OFF_US;

	case LED_MODE_WAIT_DATA: {
		/* Double-blip every 1.2s on dark base */
		uint32_t p = t % 1200u;
		bool on = (p < 90u) || (p >= 200u && p < 290u);
		return on ? DUTY_SOFT_US : DUTY_OFF_US;
	}

	case LED_MODE_LIVE_IDLE:
		/* Steady comfortable 3.2% soft glow */
		return DUTY_SOFT_US;

	case LED_MODE_CONN_1:
		/* Dim 0.5% live floor + 1 clear 6.5% flash every 2.4s */
		return (cyc24 < 220u) ? DUTY_PULSE_US : DUTY_FLOOR_US;

	case LED_MODE_CONN_2: {
		/* Dim 0.5% live floor + 2 clear 6.5% flashes every 2.4s */
		bool hi = (cyc24 < 200u) || (cyc24 >= 380u && cyc24 < 580u);
		return hi ? DUTY_PULSE_US : DUTY_FLOOR_US;
	}

	case LED_MODE_CONN_3: {
		/* Dim 0.5% live floor + 3 clear 6.5% flashes every 2.4s */
		bool hi = (cyc24 < 180u) ||
			  (cyc24 >= 340u && cyc24 < 520u) ||
			  (cyc24 >= 680u && cyc24 < 860u);
		return hi ? DUTY_PULSE_US : DUTY_FLOOR_US;
	}

	case LED_MODE_GRACE:
		/* Slow urgent 400ms/400ms blink during 10s grace countdown */
		return ((t % 800u) < 400u) ? DUTY_GRACE_US : DUTY_OFF_US;

	case LED_MODE_IDLE_SLEEP:
		/* Silent standby (>15min no stroke): dark with tiny 80ms dim blip every 5s */
		return ((t % 5000u) < 80u) ? DUTY_SLEEP_US : DUTY_OFF_US;

	case LED_MODE_ERROR:
		/* Ultra-fast strobe */
		return ((t % 120u) < 60u) ? DUTY_ERR_US : DUTY_OFF_US;

	default:
		return DUTY_OFF_US;
	}
}

int status_led_init(void)
{
	mode_start_ms = k_uptime_get_32();
	last_duty_us = -1;

#if DT_NODE_EXISTS(DT_ALIAS(pwm_led0)) && IS_ENABLED(CONFIG_PWM)
	if (pwm_is_ready_dt(&pwm_led)) {
		use_pwm = true;
		apply_duty_us(DUTY_SOFT_US);
		LOG_INF("Status LED initialized (PWM soft glow, high-contrast 11 modes)");
		return 0;
	}
	LOG_WRN("PWM LED not ready, falling back to GPIO");
#endif

#if DT_NODE_EXISTS(DT_ALIAS(led0))
	if (gpio_is_ready_dt(&gpio_led)) {
		gpio_pin_configure_dt(&gpio_led, GPIO_OUTPUT_INACTIVE);
		use_gpio = true;
		apply_duty_us(DUTY_SOFT_US);
		LOG_INF("Status LED initialized (GPIO fallback)");
		return 0;
	}
#endif
	return -ENODEV;
}

void status_led_update(enum status_led_mode mode, uint32_t now_ms)
{
	enum status_led_mode eff = (override_mode >= 0 && override_mode < LED_MODE_COUNT)
					   ? (enum status_led_mode)override_mode
					   : mode;
	if (eff != cur_mode) {
		cur_mode = eff;
		mode_start_ms = now_ms;
	}
	uint32_t duty = eval_duty_us(eff, now_ms - mode_start_ms);
	if (override_mode < 0) {
		if (dim_mode == 1u && duty > 0u) {
			duty = (duty + 4u) / 5u; /* ~20% soft night glow (min 1us) */
			if (duty == 0u) {
				duty = 1u;
			}
		} else if (dim_mode == 2u && eff != LED_MODE_ERROR && eff != LED_MODE_GRACE) {
			duty = 0u;
		}
	}
	apply_duty_us(duty);
}

void status_led_set_dim(uint8_t mode)
{
	dim_mode = (mode <= 2u) ? mode : 0u;
	last_duty_us = -1; /* Force immediate PWM refresh */
}

uint8_t status_led_get_dim(void)
{
	return dim_mode;
}

void status_led_set_override(int mode)
{
	if (mode < 0 || mode >= LED_MODE_COUNT) {
		override_mode = -1;
	} else {
		override_mode = mode;
	}
	mode_start_ms = k_uptime_get_32();
}

int status_led_get_override(void)
{
	return override_mode;
}
