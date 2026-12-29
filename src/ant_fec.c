#include "ant_fec.h"

#if IS_ENABLED(CONFIG_PF550_ENABLE_ANT) && IS_ENABLED(CONFIG_ANT)

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <ant_interface.h>
#include <ant_parameters.h>
#include <ant_host_init.h>

#if __has_include("ant_key_local.h")
#include "ant_key_local.h"
#else
#error "Missing src/ant_key_local.h with pf_ant_network_key[8]"
#endif

LOG_MODULE_REGISTER(ant_fec, LOG_LEVEL_INF);

#define ANT_FEC_CHANNEL       0
#define ANT_FEC_NETWORK       0
#define ANT_FEC_DEV_TYPE      17    /* Fitness Equipment (FE-C) */
#define ANT_FEC_TRANS_TYPE    5
#define ANT_FEC_RF_FREQ       57    /* 2457 MHz (ANT+) */
#define ANT_FEC_PERIOD        8192  /* 4 Hz (32768 / 8192) */

/* FE State bits (bits 4..6 of byte 7) */
#define FE_STATE_READY        0x20
#define FE_STATE_IN_USE       0x30
/* Intentionally never broadcast FE_STATE_FINISHED (0x40): ANT+ is fully independent of
 * rower/Chuandao/ErgData start/stop so Garmin watches never wipe distance on course end. */

static bool     ant_ready;
static bool     ant_open;
static bool     ant_closing;
static bool     ant_want_open;
static bool     ant_cfg_enabled = true;
static uint16_t ant_dev_num = CONFIG_PF550_ANT_DEVICE_NUM;
static bool     ant_id_dirty;

static struct k_spinlock ant_lock;

static uint32_t tx_ticks;
static uint32_t elapsed_ticks;
static uint32_t total_m;
static uint32_t total_s;
static uint32_t peak_m;
static uint16_t prev_s;
static bool     have_baseline;
static bool     moving;
static bool     session_in_use;

static uint8_t  cur_spm;
static uint16_t cur_pace_sec;
static uint16_t cur_watts;
static uint32_t last_main_ms;
static uint32_t last_motion_ms;

static void queue_next_page(void)
{
	uint32_t now = k_uptime_get_32();

	k_spinlock_key_t key = k_spin_lock(&ant_lock);
	uint32_t slot = tx_ticks % 132u;
	bool fresh = have_baseline && last_main_ms != 0 && (now - last_main_ms) < 2500u;
	bool active = fresh && moving &&
		      (now - last_motion_ms) < 5000u &&
		      (cur_pace_sec > 0 || cur_watts > 0 || cur_spm > 0);
	bool in_use = session_in_use;
	if (active) {
		++elapsed_ticks;
	}
	uint32_t snap_elapsed = elapsed_ticks;
	uint32_t snap_m = total_m;
	uint32_t snap_s = total_s;
	uint8_t  snap_spm = cur_spm;
	uint16_t snap_pace = cur_pace_sec;
	uint16_t snap_watts = cur_watts;
	k_spin_unlock(&ant_lock, key);

	/*
	 * ANT+ FE-C is fully independent of rower/Chuandao/ErgData start/stop:
	 *   - READY (0x20) only before the first stroke of an ANT+ channel session.
	 *   - Once rowing begins, stay continuously in IN_USE (0x30) (never FINISHED,
	 *     never drop back to READY on rest/course-end) while zeroing instantaneous
	 *     speed/power/spm during rest and monotonically preserving total_m/total_s.
	 */
	uint8_t mode = in_use ? FE_STATE_IN_USE : FE_STATE_READY;
	uint16_t speed = (active && snap_pace >= 8u && snap_pace < 65535u)
				 ? (uint16_t)((500000u + snap_pace / 2u) / snap_pace)
				 : 0;
	uint16_t power = active ? snap_watts : 0;

	/*
	 * Default: Page 16 (General FE Data, Rower = 22)
	 * CRITICAL: Always keep HR = 0xFF (Invalid) and HR Data Source = 00!
	 * Garmin watches (e.g. Forerunner 255) broadcast wrist HR to the PF-R550 console;
	 * echoing that HR back in ANT+ FE-C Page 16 causes the watch to prioritize the
	 * external FE-C HR over its own optical sensor, creating a feedback deadlock loop
	 * that freezes both the watch and console HR at the initial reading.
	 */
	uint8_t p[8] = {
		16,
		22,
		(uint8_t)(snap_elapsed & 0xFF),
		(uint8_t)(snap_m & 0xFF),
		(uint8_t)(speed & 0xFF),
		(uint8_t)(speed >> 8),
		0xFF, /* HR invalid: Garmin uses its own wrist/chest HRM */
		(uint8_t)(mode | 0x04), /* Distance enabled, HR source invalid */
	};

	if (slot == 64u || slot == 65u) {
		/* Page 80: Manufacturer's Identification (HW=1, Mfg=0x00FF, Model=550=0x0226) */
		static const uint8_t p80[8] = { 80, 0xFF, 0xFF, 1, 0xFF, 0x00, 0x26, 0x02 };
		memcpy(p, p80, sizeof(p));
	} else if (slot >= 130u) {
		/* Page 81: Product Information (SW=1.0, Serial=ant_dev_num) */
		uint32_t sn = ant_dev_num;
		p[0] = 81; p[1] = 0xFF; p[2] = 0xFF; p[3] = 10;
		p[4] = (uint8_t)(sn & 0xFF);
		p[5] = (uint8_t)((sn >> 8) & 0xFF);
		p[6] = (uint8_t)((sn >> 16) & 0xFF);
		p[7] = (uint8_t)((sn >> 24) & 0xFF);
	} else if ((slot % 66u) % 4u >= 2u) {
		/* Page 22: Specific Rower Data */
		p[0] = 22;
		p[1] = 0xFF;
		p[2] = 0xFF;
		p[3] = (uint8_t)(snap_s & 0xFF);
		p[4] = active ? snap_spm : 0;
		p[5] = (uint8_t)(power & 0xFF);
		p[6] = (uint8_t)(power >> 8);
		p[7] = (uint8_t)(mode | 0x01); /* Stroke count valid */
	}

	ant_err_t err = ant_broadcast_message_tx(ANT_FEC_CHANNEL, sizeof(p), p);
	if (err) {
		LOG_WRN("ANT broadcast tx err=0x%x", err);
	}
}

static void open_channel_now(void)
{
	k_spinlock_key_t key = k_spin_lock(&ant_lock);
	bool can_open = ant_ready && !ant_open && !ant_closing;
	if (can_open) {
		ant_open = true;
	}
	k_spin_unlock(&ant_lock, key);

	if (!can_open) {
		return;
	}
	queue_next_page();
	ant_err_t err = ant_channel_open(ANT_FEC_CHANNEL);
	if (err) {
		key = k_spin_lock(&ant_lock);
		ant_open = false;
		k_spin_unlock(&ant_lock, key);
		LOG_ERR("ant_channel_open failed: 0x%x", err);
		return;
	}
	LOG_INF("ANT+ FE-C Rower channel OPEN (dev=%u, 4Hz)", ant_dev_num);
}

static void ant_evt_handler(ant_evt_t *evt)
{
	if (!evt || evt->channel != ANT_FEC_CHANNEL) {
		return;
	}
	if (evt->event == EVENT_TX) {
		k_spinlock_key_t key = k_spin_lock(&ant_lock);
		bool is_open = ant_open;
		if (is_open) {
			++tx_ticks;
		}
		k_spin_unlock(&ant_lock, key);
		if (is_open) {
			queue_next_page();
		}
	} else if (evt->event == EVENT_CHANNEL_CLOSED) {
		k_spinlock_key_t key = k_spin_lock(&ant_lock);
		ant_open = false;
		ant_closing = false;
		bool apply_id = ant_id_dirty;
		uint16_t dev = ant_dev_num;
		ant_id_dirty = false;
		bool reopen = ant_want_open && ant_cfg_enabled;
		k_spin_unlock(&ant_lock, key);
		if (apply_id) {
			ant_err_t ierr = ant_channel_id_set(ANT_FEC_CHANNEL, dev, ANT_FEC_DEV_TYPE, ANT_FEC_TRANS_TYPE);
			if (ierr) {
				LOG_WRN("ant_channel_id_set(reopen dev=%u) err=0x%x", dev, ierr);
			} else {
				LOG_INF("ANT+ FE-C device number updated to %u", dev);
			}
		}
		LOG_INF("ANT+ FE-C channel CLOSED");
		if (reopen) {
			open_channel_now();
		}
	}
}

int ant_fec_init(void)
{
	ant_err_t err = ant_init();
	if (err) {
		LOG_ERR("ant_init failed: 0x%x", err);
		return -EIO;
	}
	LOG_INF("ANT Stack initialized: %s", ANT_VERSION_STRING);

	err = ant_cb_register(&ant_evt_handler);
	if (err) {
		LOG_ERR("ant_cb_register failed: 0x%x", err);
		return -EIO;
	}

	err = ant_network_address_set(ANT_FEC_NETWORK, pf_ant_network_key);
	if (err) {
		LOG_ERR("ant_network_address_set failed: 0x%x", err);
		return -EIO;
	}

	err = ant_channel_assign(ANT_FEC_CHANNEL, CHANNEL_TYPE_MASTER, ANT_FEC_NETWORK, 0);
	if (err) {
		LOG_ERR("ant_channel_assign failed: 0x%x", err);
		return -EIO;
	}

	err = ant_channel_id_set(ANT_FEC_CHANNEL, ant_dev_num, ANT_FEC_DEV_TYPE, ANT_FEC_TRANS_TYPE);
	if (err) {
		LOG_ERR("ant_channel_id_set failed: 0x%x", err);
		return -EIO;
	}

	err = ant_channel_period_set(ANT_FEC_CHANNEL, ANT_FEC_PERIOD);
	if (err) {
		LOG_ERR("ant_channel_period_set failed: 0x%x", err);
		return -EIO;
	}

	err = ant_channel_radio_freq_set(ANT_FEC_CHANNEL, ANT_FEC_RF_FREQ);
	if (err) {
		LOG_ERR("ant_channel_radio_freq_set failed: 0x%x", err);
		return -EIO;
	}

	ant_ready = true;
	LOG_INF("ANT+ FE-C Rower configured (dev=%u, type=%u, freq=24%02uMHz, enabled=%d)",
		ant_dev_num, ANT_FEC_DEV_TYPE, ANT_FEC_RF_FREQ, ant_cfg_enabled ? 1 : 0);
	return 0;
}

void ant_fec_apply_cfg(bool enabled, uint16_t dev_num)
{
	if (dev_num < 1u) {
		dev_num = CONFIG_PF550_ANT_DEVICE_NUM;
	}
	k_spinlock_key_t key = k_spin_lock(&ant_lock);
	bool dev_changed = (ant_dev_num != dev_num);
	ant_cfg_enabled = enabled;
	ant_dev_num = dev_num;
	bool ready = ant_ready;
	bool is_open = ant_open;
	bool is_closing = ant_closing;
	bool want = ant_want_open;
	if (!ready) {
		k_spin_unlock(&ant_lock, key);
		return;
	}
	if (is_open && (!enabled || dev_changed)) {
		if (dev_changed) {
			ant_id_dirty = true;
		}
		ant_closing = true;
		ant_open = false;
		k_spin_unlock(&ant_lock, key);
		ant_err_t cerr = ant_channel_close(ANT_FEC_CHANNEL);
		if (cerr) {
			LOG_WRN("ant_fec_apply_cfg close err=0x%x", cerr);
		}
		return;
	}
	if (is_closing) {
		if (dev_changed) {
			ant_id_dirty = true;
		}
		k_spin_unlock(&ant_lock, key);
		return;
	}
	k_spin_unlock(&ant_lock, key);

	if (dev_changed) {
		ant_err_t ierr = ant_channel_id_set(ANT_FEC_CHANNEL, dev_num, ANT_FEC_DEV_TYPE, ANT_FEC_TRANS_TYPE);
		if (ierr) {
			LOG_WRN("ant_channel_id_set(dev=%u) err=0x%x", dev_num, ierr);
		} else {
			LOG_INF("ANT+ FE-C device number updated to %u", dev_num);
		}
	}
	if (enabled && want) {
		open_channel_now();
	}
}

uint16_t ant_fec_get_dev_num(void)
{
	k_spinlock_key_t key = k_spin_lock(&ant_lock);
	uint16_t d = ant_dev_num;
	k_spin_unlock(&ant_lock, key);
	return d;
}

void ant_fec_set_enabled(bool enable)
{
	k_spinlock_key_t key = k_spin_lock(&ant_lock);
	ant_want_open = enable;
	bool eff = enable && ant_cfg_enabled;
	bool ready = ant_ready;
	bool do_close = (!eff && ready && ant_open && !ant_closing);
	if (do_close) {
		ant_closing = true;
		ant_open = false;
	}
	k_spin_unlock(&ant_lock, key);

	if (!ready) {
		return;
	}
	if (eff) {
		open_channel_now();
	} else if (do_close) {
		ant_err_t err = ant_channel_close(ANT_FEC_CHANNEL);
		if (err) {
			key = k_spin_lock(&ant_lock);
			ant_closing = false;
			ant_open = true;
			k_spin_unlock(&ant_lock, key);
			LOG_WRN("ant_channel_close err=0x%x", err);
		}
	}
}

bool ant_fec_is_open(void)
{
	k_spinlock_key_t key = k_spin_lock(&ant_lock);
	bool open = ant_open;
	k_spin_unlock(&ant_lock, key);
	return open;
}

void ant_fec_reset(void)
{
	k_spinlock_key_t key = k_spin_lock(&ant_lock);
	have_baseline = false;
	moving = false;
	session_in_use = false;
	cur_spm = 0;
	cur_pace_sec = 0;
	cur_watts = 0;
	last_main_ms = 0;
	last_motion_ms = 0;
	k_spin_unlock(&ant_lock, key);
}

void ant_fec_on_hr(uint8_t bpm, uint32_t now_ms)
{
	/* Intentionally unused in ANT+ FE-C Page 16 to avoid Garmin F255 HR loopback deadlock */
	ARG_UNUSED(bpm);
	ARG_UNUSED(now_ms);
}

void ant_fec_on_row_frame(const uint8_t *p, uint8_t len, uint32_t now_ms)
{
	if (len < 19 || p[0] != 0xFE || (p[1] != 0x00 && p[1] != 0x02)) {
		return;
	}

	uint8_t  spm     = p[2];
	uint16_t strokes = (uint16_t)(p[3] | (p[4] << 8));
	uint32_t meters  = (uint32_t)p[6] | ((uint32_t)p[7] << 8) | ((uint32_t)p[8] << 16);
	uint16_t pace    = (uint16_t)(p[9] | (p[10] << 8));
	int16_t  w       = (int16_t)(p[13] | (p[14] << 8));

	k_spinlock_key_t key = k_spin_lock(&ant_lock);
	cur_spm = spm;
	cur_pace_sec = pace;
	cur_watts = w > 0 ? (uint16_t)w : 0;
	last_main_ms = now_ms;

	if (!have_baseline || strokes < prev_s || meters + 5u < peak_m) {
		/*
		 * First frame or console course reset (e.g. 1000m -> 0m / 1000m -> 4m).
		 * NEVER clear total_m / total_s / session_in_use: seamlessly re-anchor
		 * peak_m/prev_s so multi-course or post-finish strokes add monotonically.
		 * If the console already jumped 0 -> 3..15m on the first active stroke,
		 * anchor at 0 so those initial meters/strokes are not dropped.
		 */
		have_baseline = true;
		if (meters <= 15u && strokes <= 2u && (spm > 0u || cur_watts > 0u)) {
			peak_m = 0u;
			prev_s = 0u;
		} else {
			peak_m = meters;
			prev_s = strokes;
			moving = false;
			k_spin_unlock(&ant_lock, key);
			return;
		}
	}

	if (meters > peak_m || strokes > prev_s) {
		if (meters > peak_m) {
			total_m += (meters - peak_m);
			peak_m = meters;
		}
		if (strokes > prev_s) {
			total_s += (uint32_t)(strokes - prev_s);
			prev_s = strokes;
		}
		last_motion_ms = now_ms;
		moving = true;
		session_in_use = true;
	}
	k_spin_unlock(&ant_lock, key);
}

uint32_t ant_fec_get_tx_ticks(void)
{
	k_spinlock_key_t key = k_spin_lock(&ant_lock);
	uint32_t t = tx_ticks;
	k_spin_unlock(&ant_lock, key);
	return t;
}

#endif /* CONFIG_PF550_ENABLE_ANT && CONFIG_ANT */
