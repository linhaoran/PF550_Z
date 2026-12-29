#include "ble_sync.h"
#include "app_config.h"
#include "pf550_ver_info.h"
#include "dual_adv.h"
#include "flight_log.h"
#include "rower_central.h"
#include "status_led.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/reboot.h>
#include <hal/nrf_power.h>

LOG_MODULE_REGISTER(ble_sync, LOG_LEVEL_INF);

/* ---------- Protocol Frame Types (PF550-Sync v2, TX Notify -> Client) ---------- */
#define SYNC_PKT_TEXT       0x01u /* [type][utf8 JSON or event line...] */
#define SYNC_PKT_BIN_HDR    0x02u /* [type][is_coach:1][rec_size:1][slice_cnt:2LE][start_idx:2LE][flags:1][hdr64:64] = 72B */
#define SYNC_PKT_BIN_DATA   0x03u /* [type][abs_idx:2LE][N * rec_size bytes...] */
#define SYNC_PKT_DONE       0x04u /* [type][cmd_id:1][status:1][crc32:4LE] */
#define SYNC_PKT_EXIT_WARN  0x05u /* [type][reason:1][remain_sec:1] */
#define SYNC_PKT_HELD_ACK   0x06u /* [type][held:1][ttl_sec:2LE] */

#define SYNC_BIN_HDR_LEN    72u

/* Status codes in SYNC_PKT_DONE */
#define SYNC_ST_OK          0u
#define SYNC_ST_ERR         1u
#define SYNC_ST_NOT_FOUND   2u
#define SYNC_ST_BUSY        3u
#define SYNC_ST_IO_FAIL     4u
#define SYNC_ST_MTU_SMALL   5u
#define SYNC_ST_FORBIDDEN   6u

/* ---------- State Machine Timings ---------- */
#define SYNC_MODE1_BOOT_DELAY_MS  15000u  /* 15s clean-radio boot window for instant rower discovery */
#define SYNC_MODE2_STOP_DELAY_MS  30000u  /* 30s post-workout stop -> enter sync */
#define SYNC_EXIT_WARN_MS         8000u   /* 8s exit countdown when connected */
#define SYNC_HELD_IDLE_MS         60000u  /* 60s idle timeout while held */
#define SYNC_HELD_HARD_CAP_MS     120000u /* 120s hard safety cap while held */
#define SYNC_REARM_COOLDOWN_MS    1500u   /* cooldown after disconnect before re-advertising */

/* Adafruit nRF52 Bootloader GPREGRET magic for USB UF2 mass-storage mode */
#define ADAFRUIT_DFU_MAGIC_UF2    0x57u

struct sync_cmd_msg {
	char text[96];
};
K_MSGQ_DEFINE(sync_cmd_q, sizeof(struct sync_cmd_msg), 8, 4);

K_THREAD_STACK_DEFINE(sync_wq_stack, 2560);
static struct k_work_q sync_wq;
static struct k_work sync_cmd_work;
static struct k_work_delayable sync_reboot_dwork;
static bool pending_boot_uf2;

static struct ble_sync_ops g_ops;
static uint32_t sync_mode3_idle_ms = 60000u;

static struct k_spinlock sync_lock;
static enum ble_sync_state cur_state = SYNC_STATE_OFF;
static uint8_t  entry_mode; /* 1=offline idle, 2=post-stop 30s, 3=idle delay */
static uint8_t  warn_reason;
static uint32_t warn_deadline_ms;
static uint8_t  warn_last_sec_sent;
static uint32_t held_start_ms;
static uint32_t held_last_io_ms;
static uint32_t rearm_after_ms;
static uint32_t last_seen_start_ms;
static uint32_t last_seen_act_ms;

static atomic_t flag_hold_req   = ATOMIC_INIT(0);
static atomic_t flag_bye_req    = ATOMIC_INIT(0);
static atomic_t flag_abort_tx   = ATOMIC_INIT(0);
static atomic_t flag_rower_busy = ATOMIC_INIT(0);
static atomic_t flag_rower_sub  = ATOMIC_INIT(0);

static uint8_t sync_text_buf[1536];
static uint8_t sync_pkt_buf[200];

static struct bt_gatt_exchange_params sync_mtu_params;

/* ---------- Strict BLE Identity 3 Isolation ---------- */
static bool is_sync_conn(struct bt_conn *conn)
{
	struct bt_conn_info info;
	return conn && bt_conn_get_info(conn, &info) == 0 && info.id == BLE_ID_SYNC;
}

static ssize_t read_sync_primary_service(struct bt_conn *conn,
					 const struct bt_gatt_attr *attr,
					 void *buf, uint16_t len, uint16_t offset)
{
	if (!is_sync_conn(conn)) {
		return BT_GATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
	}
	return bt_gatt_attr_read_service(conn, attr, buf, len, offset);
}

#define SYNC_PRIMARY_SERVICE(_service) \
	BT_GATT_ATTRIBUTE(BT_UUID_GATT_PRIMARY, BT_GATT_PERM_READ, \
			  read_sync_primary_service, NULL, (void *)_service)

static void sync_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	LOG_INF("BLE Sync TX CCCD value=0x%04x", value);
}

static ssize_t on_rx_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			   const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);
	if (!is_sync_conn(conn) || !buf || len == 0u) {
		return len;
	}

	struct sync_cmd_msg msg;
	uint16_t copy_len = (len >= sizeof(msg.text)) ? (sizeof(msg.text) - 1u) : len;
	memcpy(msg.text, buf, copy_len);
	msg.text[copy_len] = '\0';

	while (copy_len > 0u &&
	       (msg.text[copy_len - 1u] == '\r' || msg.text[copy_len - 1u] == '\n' ||
		msg.text[copy_len - 1u] == ' ')) {
		msg.text[--copy_len] = '\0';
	}
	if (copy_len == 0u) {
		return len;
	}

	k_spinlock_key_t key = k_spin_lock(&sync_lock);
	held_last_io_ms = k_uptime_get_32();
	k_spin_unlock(&sync_lock, key);

	if (strncasecmp(msg.text, "HOLD", 4) == 0) {
		atomic_set(&flag_hold_req, 1);
		return len;
	}
	if (strncasecmp(msg.text, "BYE", 3) == 0) {
		atomic_set(&flag_bye_req, 1);
		atomic_set(&flag_abort_tx, 1);
		return len;
	}

	if (k_msgq_put(&sync_cmd_q, &msg, K_NO_WAIT) == 0) {
		k_work_submit_to_queue(&sync_wq, &sync_cmd_work);
	}
	return len;
}

BT_GATT_SERVICE_DEFINE(pf550_sync_svc,
	SYNC_PRIMARY_SERVICE(BT_UUID_PF_SYNC_SVC),
	BT_GATT_CHARACTERISTIC(BT_UUID_PF_SYNC_RX,
			       BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_WRITE, NULL, on_rx_write, NULL),
	BT_GATT_CHARACTERISTIC(BT_UUID_PF_SYNC_TX,
			       BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(sync_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

/* ---------- Low-Level TX Notification Helpers ---------- */
static uint16_t get_conn_max_payload(struct bt_conn *conn)
{
	uint16_t mtu = bt_gatt_get_mtu(conn);
	if (mtu < 23u) {
		mtu = 23u;
	}
	uint16_t pay = (uint16_t)(mtu - 3u);
	return (pay > sizeof(sync_pkt_buf)) ? (uint16_t)sizeof(sync_pkt_buf) : pay;
}

static int sync_notify_raw(struct bt_conn *conn, const uint8_t *data, uint16_t len)
{
	if (!conn || !data || len == 0u) {
		return -EINVAL;
	}
	const struct bt_gatt_attr *tx = pf_svc_find_attr(&pf550_sync_svc, BT_UUID_PF_SYNC_TX);
	if (!tx || !bt_gatt_is_subscribed(conn, tx, BT_GATT_CCC_NOTIFY)) {
		return -EACCES;
	}

	for (int attempt = 0; attempt < 25; attempt++) {
		if (atomic_get(&flag_abort_tx)) {
			return -ECANCELED;
		}
		int err = bt_gatt_notify(conn, tx, data, len);
		if (err == 0) {
			return 0;
		}
		if (err == -ENOMEM || err == -EAGAIN || err == -EBUSY) {
			k_msleep(12);
			continue;
		}
		return err;
	}
	return -ETIMEDOUT;
}

static void sync_pause_if_rower_busy(void)
{
	uint32_t waited = 0u;
	while (atomic_get(&flag_rower_busy) && !atomic_get(&flag_abort_tx) && waited < 6000u) {
		k_msleep(25);
		waited += 25u;
	}
}

static int sync_send_text_chunks(struct bt_conn *conn, const char *text, size_t len)
{
	uint16_t max_pay = get_conn_max_payload(conn);
	uint16_t chunk_cap = (max_pay > 1u) ? (uint16_t)(max_pay - 1u) : 19u;
	size_t off = 0u;
	uint32_t sent_pkts = 0u;

	while (off < len) {
		sync_pause_if_rower_busy();
		size_t take = len - off;
		if (take > chunk_cap) {
			take = chunk_cap;
		}
		sync_pkt_buf[0] = SYNC_PKT_TEXT;
		memcpy(sync_pkt_buf + 1u, text + off, take);
		int err = sync_notify_raw(conn, sync_pkt_buf, (uint16_t)(1u + take));
		if (err != 0) {
			return err;
		}
		off += take;
		++sent_pkts;
		if (atomic_get(&flag_rower_sub)) {
			if ((sent_pkts % 2u) == 0u) {
				k_msleep(15);
			}
		} else if ((sent_pkts % 4u) == 0u) {
			k_msleep(6);
		}
	}
	return 0;
}

static void sync_send_done(struct bt_conn *conn, uint8_t cmd_id, uint8_t status, uint32_t crc32_val)
{
	uint8_t pkt[7];
	pkt[0] = SYNC_PKT_DONE;
	pkt[1] = cmd_id;
	pkt[2] = status;
	pkt[3] = (uint8_t)(crc32_val & 0xFFu);
	pkt[4] = (uint8_t)((crc32_val >> 8) & 0xFFu);
	pkt[5] = (uint8_t)((crc32_val >> 16) & 0xFFu);
	pkt[6] = (uint8_t)((crc32_val >> 24) & 0xFFu);
	(void)sync_notify_raw(conn, pkt, sizeof(pkt));
}

static void sync_send_json_reply(struct bt_conn *conn, uint8_t cmd_id, uint8_t status,
				 const char *json, size_t len)
{
	uint32_t crc = len ? crc32_ieee((const uint8_t *)json, len) : 0u;
	int err = len ? sync_send_text_chunks(conn, json, len) : 0;
	sync_send_done(conn, cmd_id, (err != 0 && status == SYNC_ST_OK) ? SYNC_ST_IO_FAIL : status, crc);
}

static void sync_send_exit_warn(uint8_t reason, uint8_t remain_sec)
{
	struct bt_conn *conn = dual_adv_ref_conn(BLE_ID_SYNC);
	if (!conn) {
		return;
	}
	uint8_t pkt[3] = { SYNC_PKT_EXIT_WARN, reason, remain_sec };
	const struct bt_gatt_attr *tx = pf_svc_find_attr(&pf550_sync_svc, BT_UUID_PF_SYNC_TX);
	if (tx && bt_gatt_is_subscribed(conn, tx, BT_GATT_CCC_NOTIFY)) {
		(void)bt_gatt_notify(conn, tx, pkt, sizeof(pkt));
	}
	bt_conn_unref(conn);
}

static void sync_send_held_ack(uint8_t held, uint16_t ttl_sec)
{
	struct bt_conn *conn = dual_adv_ref_conn(BLE_ID_SYNC);
	if (!conn) {
		return;
	}
	uint8_t pkt[4] = {
		SYNC_PKT_HELD_ACK,
		held,
		(uint8_t)(ttl_sec & 0xFFu),
		(uint8_t)((ttl_sec >> 8) & 0xFFu),
	};
	const struct bt_gatt_attr *tx = pf_svc_find_attr(&pf550_sync_svc, BT_UUID_PF_SYNC_TX);
	if (tx && bt_gatt_is_subscribed(conn, tx, BT_GATT_CCC_NOTIFY)) {
		(void)bt_gatt_notify(conn, tx, pkt, sizeof(pkt));
	}
	bt_conn_unref(conn);
}

/* ---------- Streaming Callback (LIST JSON & EVENTS lines) ---------- */
struct stream_ctx {
	struct bt_conn *conn;
	uint32_t crc;
};

static bool sync_stream_cb(const char *chunk, void *user_ctx)
{
	struct stream_ctx *sc = (struct stream_ctx *)user_ctx;
	if (atomic_get(&flag_abort_tx)) {
		return false;
	}
	size_t n = strlen(chunk);
	sc->crc = crc32_ieee_update(sc->crc, (const uint8_t *)chunk, n);
	return sync_send_text_chunks(sc->conn, chunk, n) == 0;
}

static void format_hw_id_local(char out[17])
{
	strcpy(out, "UNKNOWN");
#if IS_ENABLED(CONFIG_HWINFO)
	uint8_t id[8];
	if (hwinfo_get_device_id(id, sizeof(id)) == (ssize_t)sizeof(id)) {
		snprintf(out, 17, "%02X%02X%02X%02X%02X%02X%02X%02X",
			 id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7]);
	}
#endif
}

static inline size_t clamp_snprintk_len(int n, size_t cap)
{
	if (n <= 0 || cap == 0u) {
		return 0u;
	}
	return ((size_t)n >= cap) ? (cap - 1u) : (size_t)n;
}

static size_t json_escape_str(char *dst, size_t dst_sz, const char *src)
{
	if (!dst || dst_sz == 0u) {
		return 0u;
	}
	if (!src) {
		dst[0] = '\0';
		return 0u;
	}
	size_t out = 0u;
	while (*src && out + 1u < dst_sz) {
		unsigned char c = (unsigned char)*src++;
		if (c == '"' || c == '\\') {
			if (out + 2u >= dst_sz) {
				break;
			}
			dst[out++] = '\\';
			dst[out++] = (char)c;
		} else if (c < 0x20u || c >= 0x7Fu) {
			dst[out++] = '?';
		} else {
			dst[out++] = (char)c;
		}
	}
	dst[out] = '\0';
	return out;
}

static void sync_reboot_work_cb(struct k_work *work)
{
	ARG_UNUSED(work);
	if (pending_boot_uf2) {
		nrf_power_gpregret_set(NRF_POWER, 0, ADAFRUIT_DFU_MAGIC_UF2);
	}
	sys_reboot(SYS_REBOOT_COLD);
}

/* ---------- Command Worker (Lowest-Priority Workqueue) ---------- */
static void handle_one_cmd(struct bt_conn *conn, const char *cmd)
{
	/* 1. VER (JSON + capabilities) */
	if (strncasecmp(cmd, "VER", 3) == 0) {
		char hw_id[17];
		format_hw_id_local(hw_id);
		const char *caps =
			"\"time\",\"sys\",\"flush\",\"wake\",\"cfg\",\"led\",\"dump_range\",\"reboot\",\"scan\""
#if IS_ENABLED(CONFIG_PF550_SYNC_ALLOW_UF2)
			",\"uf2\""
#endif
#if IS_ENABLED(CONFIG_PF550_SYNC_ALLOW_SIM)
			",\"sim\""
#endif
			;
		int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
				 "{\"fw\":\"%s\",\"profile\":\"%s\",\"git\":\"%s\",\"branch\":\"%s\","
				 "\"built\":\"%s\",\"hw_id\":\"%s\",\"proto\":2,\"mtu\":%u,"
				 "\"sync_state\":\"%s\",\"caps\":[%s]}\n",
				 PF550_FW_VERSION, PF550_LOG_PROFILE_NAME,
				 PF550_GIT_SHA, PF550_GIT_BRANCH, PF550_BUILD_TIME,
				 hw_id, bt_gatt_get_mtu(conn),
				 ble_sync_state_name(ble_sync_get_state()), caps);
		sync_send_json_reply(conn, 'V', SYNC_ST_OK, (const char *)sync_text_buf,
				     clamp_snprintk_len(n, sizeof(sync_text_buf)));
		return;
	}

	/* 2. STAT (JSON storage & RAM watermark) */
	if (strncasecmp(cmd, "STAT", 4) == 0) {
		int n = flight_log_sync_format_stat_json((char *)sync_text_buf, sizeof(sync_text_buf));
		if (n < 0) {
			sync_send_done(conn, 'S', SYNC_ST_ERR, 0u);
			return;
		}
		sync_send_json_reply(conn, 'S', SYNC_ST_OK, (const char *)sync_text_buf, (size_t)n);
		return;
	}

	/* 3. LIST (Streaming JSON session array) */
	if (strncasecmp(cmd, "LIST", 4) == 0) {
		struct stream_ctx sc = { .conn = conn, .crc = 0u };
		int err = flight_log_sync_iter_list_json(sync_stream_cb, &sc);
		sync_send_done(conn, 'L', err ? SYNC_ST_IO_FAIL : SYNC_ST_OK, sc.crc);
		return;
	}

	/* 4. SYS (Wireless system & radio snapshot JSON) */
	if (strncasecmp(cmd, "SYS", 3) == 0) {
		if (!g_ops.format_sys_json) {
			int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
					 "{\"ok\":false,\"err\":\"unavailable\"}\n");
			sync_send_json_reply(conn, 'Y', SYNC_ST_ERR, (const char *)sync_text_buf,
					     clamp_snprintk_len(n, sizeof(sync_text_buf)));
			return;
		}
		int n = g_ops.format_sys_json((char *)sync_text_buf, sizeof(sync_text_buf));
		if (n < 0) {
			sync_send_done(conn, 'Y', SYNC_ST_ERR, 0u);
			return;
		}
		sync_send_json_reply(conn, 'Y', SYNC_ST_OK, (const char *)sync_text_buf, (size_t)n);
		return;
	}

	/* 5. TIME <unix_s> [tz_qhr] */
	if (strncasecmp(cmd, "TIME", 4) == 0) {
		const char *arg = cmd + 4;
		while (*arg == ' ') {
			++arg;
		}
		char *end1 = NULL;
		unsigned long ep_ul = strtoul(arg, &end1, 10);
		int tz_i = 32; /* Default UTC+8 if omitted */
		if (end1 && end1 != arg) {
			while (*end1 == ' ') {
				++end1;
			}
			if (*end1 != '\0') {
				tz_i = (int)strtol(end1, NULL, 10);
			}
		}
		if (!end1 || end1 == arg || flight_log_set_clock((uint32_t)ep_ul, (int8_t)tz_i) != 0) {
			int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
					 "{\"ok\":false,\"err\":\"invalid_time\"}\n");
			sync_send_json_reply(conn, 'T', SYNC_ST_ERR, (const char *)sync_text_buf,
					     clamp_snprintk_len(n, sizeof(sync_text_buf)));
			return;
		}
		int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
				 "{\"ok\":true,\"epoch\":%lu,\"tz\":%d}\n", ep_ul, tz_i);
		sync_send_json_reply(conn, 'T', SYNC_ST_OK, (const char *)sync_text_buf,
				     clamp_snprintk_len(n, sizeof(sync_text_buf)));
		return;
	}

	/* 6. EVENTS [N] */
	if (strncasecmp(cmd, "EVENTS", 6) == 0) {
		size_t max_n = 50u;
		const char *arg = cmd + 6;
		while (*arg == ' ') {
			++arg;
		}
		if (*arg != '\0') {
			int v = atoi(arg);
			max_n = (v > 0) ? (size_t)v : 0u;
		}
		struct stream_ctx sc = { .conn = conn, .crc = 0u };
		int err = flight_log_sync_iter_events(max_n, sync_stream_cb, &sc);
		sync_send_done(conn, 'E', err ? SYNC_ST_IO_FAIL : SYNC_ST_OK, sc.crc);
		return;
	}

	/* 7. DUMP <id> [start_idx] [count] */
	if (strncasecmp(cmd, "DUMP", 4) == 0) {
		const char *arg = cmd + 4;
		while (*arg == ' ') {
			++arg;
		}
		char *p1 = NULL, *p2 = NULL, *p3 = NULL;
		unsigned int sid = (unsigned int)strtoul(arg, &p1, 10);
		unsigned int req_start = 0u, req_cnt = 0u;
		int np = (p1 && p1 != arg) ? 1 : 0;
		if (np == 1) {
			while (*p1 == ' ') {
				++p1;
			}
			if (*p1 != '\0') {
				req_start = (unsigned int)strtoul(p1, &p2, 10);
				if (p2 && p2 != p1) {
					np = 2;
					while (*p2 == ' ') {
						++p2;
					}
					if (*p2 != '\0') {
						req_cnt = (unsigned int)strtoul(p2, &p3, 10);
						if (p3 && p3 != p2) {
							np = 3;
						}
					}
				}
			}
		}
		struct fl_sync_sess_info info;
		if (np < 1 || sid == 0u || flight_log_sync_find_session(sid, &info) != 0) {
			int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
					 "{\"ok\":false,\"err\":\"not_found\",\"sid\":%u}\n", sid);
			sync_send_json_reply(conn, 'D', SYNC_ST_NOT_FOUND, (const char *)sync_text_buf,
					     clamp_snprintk_len(n, sizeof(sync_text_buf)));
			return;
		}

		uint16_t start_idx = 0u;
		uint16_t slice_cnt = info.rec_count;
		if (np >= 2) {
			if (req_start >= info.rec_count) {
				int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
						 "{\"ok\":false,\"err\":\"range_out_of_bounds\"}\n");
				sync_send_json_reply(conn, 'D', SYNC_ST_ERR, (const char *)sync_text_buf,
						     clamp_snprintk_len(n, sizeof(sync_text_buf)));
				return;
			}
			start_idx = (uint16_t)req_start;
			uint16_t avail = (uint16_t)(info.rec_count - start_idx);
			if (np >= 3 && req_cnt > 0u && req_cnt < avail) {
				slice_cnt = (uint16_t)req_cnt;
			} else {
				slice_cnt = avail;
			}
		}

		/* Ensure ATT MTU exchange has settled (>= 75B) for 72B binary header */
		uint16_t max_pay = get_conn_max_payload(conn);
		for (int w = 0; w < 20 && max_pay < SYNC_BIN_HDR_LEN && !atomic_get(&flag_abort_tx); w++) {
			k_msleep(25);
			max_pay = get_conn_max_payload(conn);
		}
		if (max_pay < SYNC_BIN_HDR_LEN) {
			int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
					 "{\"ok\":false,\"err\":\"mtu_too_small\",\"mtu\":%u}\n",
					 bt_gatt_get_mtu(conn));
			sync_send_json_reply(conn, 'D', SYNC_ST_MTU_SMALL, (const char *)sync_text_buf,
					     clamp_snprintk_len(n, sizeof(sync_text_buf)));
			return;
		}

		bool is_slice = (start_idx > 0u || slice_cnt < info.rec_count);
		uint8_t hdr_flags = (is_slice ? 0x01u : 0x00u) |
				    (flight_log_get_clock(NULL, NULL) ? 0x02u : 0x00u);

		/* 72B Binary Header Frame */
		sync_pkt_buf[0] = SYNC_PKT_BIN_HDR;
		sync_pkt_buf[1] = info.is_coach;
		sync_pkt_buf[2] = info.rec_size;
		sync_pkt_buf[3] = (uint8_t)(slice_cnt & 0xFFu);
		sync_pkt_buf[4] = (uint8_t)((slice_cnt >> 8) & 0xFFu);
		sync_pkt_buf[5] = (uint8_t)(start_idx & 0xFFu);
		sync_pkt_buf[6] = (uint8_t)((start_idx >> 8) & 0xFFu);
		sync_pkt_buf[7] = hdr_flags;
		memcpy(sync_pkt_buf + 8u, info.hdr_raw, 64u);
		int err = sync_notify_raw(conn, sync_pkt_buf, SYNC_BIN_HDR_LEN);
		if (err != 0) {
			sync_send_done(conn, 'D', SYNC_ST_IO_FAIL, 0u);
			return;
		}

		uint16_t batch = (max_pay >= (uint16_t)(3u + info.rec_size))
					 ? (uint16_t)((max_pay - 3u) / info.rec_size)
					 : 1u;
		if (batch == 0u) {
			batch = 1u;
		}

		uint32_t dcrc = 0u;
		uint16_t end_idx = (uint16_t)(start_idx + slice_cnt);
		uint16_t idx = start_idx;
		uint32_t sent_pkts = 0u;
		while (idx < end_idx) {
			if (atomic_get(&flag_abort_tx)) {
				err = -ECANCELED;
				break;
			}
			sync_pause_if_rower_busy();

			uint16_t take = (uint16_t)(end_idx - idx);
			if (take > batch) {
				take = batch;
			}
			uint16_t payload_bytes = (uint16_t)(take * info.rec_size);
			sync_pkt_buf[0] = SYNC_PKT_BIN_DATA;
			sync_pkt_buf[1] = (uint8_t)(idx & 0xFFu);
			sync_pkt_buf[2] = (uint8_t)((idx >> 8) & 0xFFu);

			err = flight_log_sync_read_records(&info, idx, take, sync_pkt_buf + 3u);
			if (err != 0) {
				break;
			}
			dcrc = crc32_ieee_update(dcrc, sync_pkt_buf + 3u, payload_bytes);

			err = sync_notify_raw(conn, sync_pkt_buf, (uint16_t)(3u + payload_bytes));
			if (err != 0) {
				break;
			}
			idx += take;
			++sent_pkts;

			k_spinlock_key_t key = k_spin_lock(&sync_lock);
			held_last_io_ms = k_uptime_get_32();
			k_spin_unlock(&sync_lock, key);

			if (atomic_get(&flag_rower_sub)) {
				if ((sent_pkts % 2u) == 0u) {
					k_msleep(15);
				}
			} else if ((sent_pkts % 4u) == 0u) {
				k_msleep(6);
			}
		}

		sync_send_done(conn, 'D', err ? SYNC_ST_IO_FAIL : SYNC_ST_OK, dcrc);
		return;
	}

	/* 8. FLUSH (Safe immediate RAM->Flash flush when not actively rowing) */
	if (strncasecmp(cmd, "FLUSH", 5) == 0) {
		int err = flight_log_sync_flush_now((char *)sync_text_buf, sizeof(sync_text_buf));
		uint8_t st = (err == 0) ? SYNC_ST_OK : ((err == -EBUSY) ? SYNC_ST_BUSY : SYNC_ST_ERR);
		sync_send_json_reply(conn, 'F', st, (const char *)sync_text_buf,
				     strlen((const char *)sync_text_buf));
		return;
	}

	/* 9. WAKE (Clear idle sleep / WAIT_OFF and resume scanning) */
	if (strncasecmp(cmd, "WAKE", 4) == 0) {
		if (g_ops.wake_rower) {
			g_ops.wake_rower();
		}
		int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf), "{\"ok\":true}\n");
		sync_send_json_reply(conn, 'W', SYNC_ST_OK, (const char *)sync_text_buf,
				     clamp_snprintk_len(n, sizeof(sync_text_buf)));
		return;
	}

	/* 10. CFG [reset | key val...] */
	if (strncasecmp(cmd, "CFG", 3) == 0) {
		struct fl_persisted_cfg cfg;
		flight_log_get_cfg(&cfg);
		const char *arg = cmd + 3;
		while (*arg == ' ') {
			++arg;
		}
		if (strcasecmp(arg, "reset") == 0) {
			(void)flight_log_reset_cfg();
			flight_log_get_cfg(&cfg);
			ble_sync_set_idle_delay_s(cfg.sync_idle_s);
			if (g_ops.apply_cfg) {
				g_ops.apply_cfg(&cfg);
			}
		} else if (*arg != '\0') {
			char kbuf[24];
			size_t ki = 0u;
			while (*arg && *arg != ' ' && ki < sizeof(kbuf) - 1u) {
				kbuf[ki++] = *arg++;
			}
			kbuf[ki] = '\0';
			while (*arg == ' ') {
				++arg;
			}
			if (ki == 0u || *arg == '\0') {
				int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
						 "{\"ok\":false,\"err\":\"usage_cfg_key_val\"}\n");
				sync_send_json_reply(conn, 'G', SYNC_ST_ERR, (const char *)sync_text_buf,
						     clamp_snprintk_len(n, sizeof(sync_text_buf)));
				return;
			}
			bool matched = true;
			if (strcasecmp(kbuf, "rx_name") == 0) {
				if (strlen(arg) > FL_CFG_RX_MAX_LEN) {
					matched = false;
				} else {
					strncpy(cfg.rx_name, arg, FL_CFG_RX_MAX_LEN);
					cfg.rx_name[FL_CFG_RX_MAX_LEN] = '\0';
				}
			} else if (strcasecmp(kbuf, "pf550_name") == 0) {
				if (strlen(arg) > FL_CFG_PF550_MAX_LEN) {
					matched = false;
				} else {
					strncpy(cfg.pf550_name, arg, FL_CFG_PF550_MAX_LEN);
					cfg.pf550_name[FL_CFG_PF550_MAX_LEN] = '\0';
				}
			} else if (strcasecmp(kbuf, "pm5_name") == 0) {
				if (strlen(arg) > FL_CFG_PM5_MAX_LEN) {
					matched = false;
				} else {
					strncpy(cfg.pm5_name, arg, FL_CFG_PM5_MAX_LEN);
					cfg.pm5_name[FL_CFG_PM5_MAX_LEN] = '\0';
				}
			} else if (strcasecmp(kbuf, "ftms_name") == 0) {
				if (strlen(arg) > FL_CFG_FTMS_MAX_LEN) {
					matched = false;
				} else {
					strncpy(cfg.ftms_name, arg, FL_CFG_FTMS_MAX_LEN);
					cfg.ftms_name[FL_CFG_FTMS_MAX_LEN] = '\0';
				}
			} else {
				char *vend = NULL;
				int val = (int)strtol(arg, &vend, 10);
				if (!vend || vend == arg) {
					matched = false;
				} else if (strcasecmp(kbuf, "idle_timeout") == 0) {
					cfg.idle_timeout_s = (uint16_t)val;
					if (val != 0 && (val < 60 || val > 3600)) {
						matched = false;
					}
				} else if (strcasecmp(kbuf, "led_dim") == 0) {
					cfg.led_dim = (uint8_t)val;
					if (val < 0 || val > 2) {
						matched = false;
					}
				} else if (strcasecmp(kbuf, "sync_idle_s") == 0) {
					cfg.sync_idle_s = (uint16_t)val;
					if (val < 30 || val > 300) {
						matched = false;
					}
				} else if (strcasecmp(kbuf, "rx_mode") == 0) {
					cfg.rx_mode = (uint8_t)val;
					if (val < 0 || val > 1) {
						matched = false;
					}
				} else if (strcasecmp(kbuf, "out_mask") == 0) {
					cfg.out_enable_mask = (uint8_t)val;
					if (val < 0 || val > (int)FL_CFG_OUT_ALL) {
						matched = false;
					}
				} else if (strcasecmp(kbuf, "ant_dev_num") == 0) {
					cfg.ant_dev_num = (uint16_t)val;
					if (val < 1 || val > 65535) {
						matched = false;
					}
				} else {
					matched = false;
				}
			}
			if (!matched || flight_log_save_cfg(&cfg) != 0) {
				int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
						 "{\"ok\":false,\"err\":\"invalid_cfg\"}\n");
				sync_send_json_reply(conn, 'G', SYNC_ST_ERR, (const char *)sync_text_buf,
						     clamp_snprintk_len(n, sizeof(sync_text_buf)));
				return;
			}
			ble_sync_set_idle_delay_s(cfg.sync_idle_s);
			if (g_ops.apply_cfg) {
				g_ops.apply_cfg(&cfg);
			}
		}
		int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
				 "{\"ok\":true,\"idle_timeout\":%u,\"led_dim\":%u,\"sync_idle_s\":%u,"
				 "\"rx_mode\":%u,\"rx_name\":\"%s\",\"out_mask\":%u,"
				 "\"pf550_name\":\"%s\",\"pm5_name\":\"%s\",\"ftms_name\":\"%s\","
				 "\"ant_dev_num\":%u}\n",
				 cfg.idle_timeout_s, cfg.led_dim, cfg.sync_idle_s,
				 cfg.rx_mode, cfg.rx_name, cfg.out_enable_mask,
				 cfg.pf550_name, cfg.pm5_name, cfg.ftms_name,
				 cfg.ant_dev_num);
		sync_send_json_reply(conn, 'G', SYNC_ST_OK, (const char *)sync_text_buf,
				     clamp_snprintk_len(n, sizeof(sync_text_buf)));
		return;
	}

	/* 10b. SCAN [pattern] (bounded 4s upstream rower scan probe) */
	if (strncasecmp(cmd, "SCAN", 4) == 0) {
		const char *arg = cmd + 4;
		while (*arg == ' ') {
			++arg;
		}
		char pat[FL_CFG_RX_MAX_LEN + 1];
		if (*arg != '\0') {
			size_t pl = strlen(arg);
			if (pl > FL_CFG_RX_MAX_LEN) {
				pl = FL_CFG_RX_MAX_LEN;
			}
			memcpy(pat, arg, pl);
			pat[pl] = '\0';
		} else {
			strcpy(pat, "PF-R550*");
		}
		struct rower_scan_entry entries[12];
		size_t cnt = 0u;
		int err = rower_central_scan_probe(pat, 4000u, entries, ARRAY_SIZE(entries), &cnt);
		if (err != 0) {
			int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
					 "{\"ok\":false,\"err\":\"%s\"}\n",
					 (err == -EBUSY) ? "scan_busy" : "scan_failed");
			sync_send_json_reply(conn, 'N', (err == -EBUSY) ? SYNC_ST_BUSY : SYNC_ST_ERR,
					     (const char *)sync_text_buf,
					     clamp_snprintk_len(n, sizeof(sync_text_buf)));
			return;
		}
		char pat_esc[FL_CFG_RX_MAX_LEN * 2u + 1u];
		(void)json_escape_str(pat_esc, sizeof(pat_esc), pat);
		size_t pos = 0u;
		pos += clamp_snprintk_len(
			snprintk((char *)sync_text_buf + pos, sizeof(sync_text_buf) - pos,
				 "{\"ok\":true,\"pattern\":\"%s\",\"devices\":[", pat_esc),
			sizeof(sync_text_buf) - pos);
		for (size_t i = 0; i < cnt && pos < sizeof(sync_text_buf) - 120u; i++) {
			char name_esc[sizeof(entries[i].name) * 2u + 1u];
			(void)json_escape_str(name_esc, sizeof(name_esc), entries[i].name);
			pos += clamp_snprintk_len(
				snprintk((char *)sync_text_buf + pos, sizeof(sync_text_buf) - pos,
					 "%s{\"name\":\"%s\",\"rssi\":%d,\"addr\":\"%s\",\"connected\":%s}",
					 i ? "," : "",
					 name_esc, entries[i].rssi, entries[i].addr,
					 entries[i].connected ? "true" : "false"),
				sizeof(sync_text_buf) - pos);
		}
		pos += clamp_snprintk_len(
			snprintk((char *)sync_text_buf + pos, sizeof(sync_text_buf) - pos, "]}\n"),
			sizeof(sync_text_buf) - pos);
		sync_send_json_reply(conn, 'N', SYNC_ST_OK, (const char *)sync_text_buf, pos);
		return;
	}

	/* 11. LED <0..10|auto> */
	if (strncasecmp(cmd, "LED", 3) == 0) {
		const char *arg = cmd + 3;
		while (*arg == ' ') {
			++arg;
		}
		if (strcasecmp(arg, "auto") == 0) {
			status_led_set_override(-1);
		} else if (*arg >= '0' && *arg <= '9') {
			int m = atoi(arg);
			if (m < 0 || m >= LED_MODE_COUNT) {
				int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
						 "{\"ok\":false,\"err\":\"invalid_led_mode\"}\n");
				sync_send_json_reply(conn, 'I', SYNC_ST_ERR, (const char *)sync_text_buf,
						     clamp_snprintk_len(n, sizeof(sync_text_buf)));
				return;
			}
			status_led_set_override(m);
		} else {
			int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
					 "{\"ok\":false,\"err\":\"usage_led_mode\"}\n");
			sync_send_json_reply(conn, 'I', SYNC_ST_ERR, (const char *)sync_text_buf,
					     clamp_snprintk_len(n, sizeof(sync_text_buf)));
			return;
		}
		int ov = status_led_get_override();
		int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
				 "{\"ok\":true,\"override\":%d,\"dim\":%u}\n",
				 ov, status_led_get_dim());
		sync_send_json_reply(conn, 'I', SYNC_ST_OK, (const char *)sync_text_buf,
				     clamp_snprintk_len(n, sizeof(sync_text_buf)));
		return;
	}

	/* 12. SIM <on|off|stop> (DEBUG/DEV only) */
	if (strncasecmp(cmd, "SIM", 3) == 0) {
#if IS_ENABLED(CONFIG_PF550_SYNC_ALLOW_SIM)
		const char *arg = cmd + 3;
		while (*arg == ' ') {
			++arg;
		}
		if (!g_ops.sim_ctrl || g_ops.sim_ctrl(arg) != 0) {
			int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
					 "{\"ok\":false,\"err\":\"usage_sim_on_off_stop\"}\n");
			sync_send_json_reply(conn, 'M', SYNC_ST_ERR, (const char *)sync_text_buf,
					     clamp_snprintk_len(n, sizeof(sync_text_buf)));
			return;
		}
		int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
				 "{\"ok\":true,\"sim\":\"%s\"}\n", arg);
		sync_send_json_reply(conn, 'M', SYNC_ST_OK, (const char *)sync_text_buf,
				     clamp_snprintk_len(n, sizeof(sync_text_buf)));
#else
		int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
				 "{\"ok\":false,\"err\":\"disabled_in_coach\"}\n");
		sync_send_json_reply(conn, 'M', SYNC_ST_FORBIDDEN, (const char *)sync_text_buf,
				     clamp_snprintk_len(n, sizeof(sync_text_buf)));
#endif
		return;
	}

	/* 13. CLEAR <target> */
	if (strncasecmp(cmd, "CLEAR", 5) == 0) {
		const char *arg = cmd + 5;
		while (*arg == ' ') {
			++arg;
		}
		int err = flight_log_sync_clear(arg, (char *)sync_text_buf, sizeof(sync_text_buf));
		if (err == 0 && (strcmp(arg, "all") == 0 || strcmp(arg, "events") == 0)) {
			struct fl_persisted_cfg cfg;
			flight_log_get_cfg(&cfg);
			ble_sync_set_idle_delay_s(cfg.sync_idle_s);
			if (g_ops.apply_cfg) {
				g_ops.apply_cfg(&cfg);
			}
		}
		uint8_t st = (err == 0) ? SYNC_ST_OK : ((err == -EBUSY) ? SYNC_ST_BUSY : SYNC_ST_ERR);
		sync_send_json_reply(conn, 'C', st, (const char *)sync_text_buf,
				     strlen((const char *)sync_text_buf));
		return;
	}

	/* 14. REBOOT CONFIRM */
	if (strncasecmp(cmd, "REBOOT", 6) == 0) {
		const char *arg = cmd + 6;
		while (*arg == ' ') {
			++arg;
		}
		if (strcasecmp(arg, "CONFIRM") != 0) {
			int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
					 "{\"ok\":false,\"err\":\"confirm_required\"}\n");
			sync_send_json_reply(conn, 'R', SYNC_ST_FORBIDDEN, (const char *)sync_text_buf,
					     clamp_snprintk_len(n, sizeof(sync_text_buf)));
			return;
		}
		if (flight_log_is_active() || flight_log_is_flushing()) {
			int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
					 "{\"ok\":false,\"err\":\"busy_rowing_or_flushing\"}\n");
			sync_send_json_reply(conn, 'R', SYNC_ST_BUSY, (const char *)sync_text_buf,
					     clamp_snprintk_len(n, sizeof(sync_text_buf)));
			return;
		}
		flight_log_event(FL_EV_WRN, "BLE_SYNC: REBOOT requested");
		flight_log_request_flush(false, 0u);
		pending_boot_uf2 = false;
		int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
				 "{\"ok\":true,\"mode\":\"REBOOT\",\"delay_ms\":300}\n");
		sync_send_json_reply(conn, 'R', SYNC_ST_OK, (const char *)sync_text_buf,
				     clamp_snprintk_len(n, sizeof(sync_text_buf)));
		k_work_schedule_for_queue(&sync_wq, &sync_reboot_dwork, K_MSEC(300));
		return;
	}

	/* 15. BOOT UF2 CONFIRM */
	if (strncasecmp(cmd, "BOOT", 4) == 0) {
#if IS_ENABLED(CONFIG_PF550_SYNC_ALLOW_UF2)
		const char *arg = cmd + 4;
		while (*arg == ' ') {
			++arg;
		}
		if (strcasecmp(arg, "UF2 CONFIRM") != 0) {
			int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
					 "{\"ok\":false,\"err\":\"confirm_required\"}\n");
			sync_send_json_reply(conn, 'B', SYNC_ST_FORBIDDEN, (const char *)sync_text_buf,
					     clamp_snprintk_len(n, sizeof(sync_text_buf)));
			return;
		}
		if (flight_log_is_active() || flight_log_is_flushing()) {
			int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
					 "{\"ok\":false,\"err\":\"busy_rowing_or_flushing\"}\n");
			sync_send_json_reply(conn, 'B', SYNC_ST_BUSY, (const char *)sync_text_buf,
					     clamp_snprintk_len(n, sizeof(sync_text_buf)));
			return;
		}
		flight_log_event(FL_EV_WRN, "BLE_SYNC: BOOT UF2 requested");
		flight_log_request_flush(false, 0u);
		pending_boot_uf2 = true;
		int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
				 "{\"ok\":true,\"mode\":\"UF2\",\"delay_ms\":300}\n");
		sync_send_json_reply(conn, 'B', SYNC_ST_OK, (const char *)sync_text_buf,
				     clamp_snprintk_len(n, sizeof(sync_text_buf)));
		k_work_schedule_for_queue(&sync_wq, &sync_reboot_dwork, K_MSEC(300));
#else
		int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
				 "{\"ok\":false,\"err\":\"uf2_disabled\"}\n");
		sync_send_json_reply(conn, 'B', SYNC_ST_FORBIDDEN, (const char *)sync_text_buf,
				     clamp_snprintk_len(n, sizeof(sync_text_buf)));
#endif
		return;
	}

	int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
			 "{\"ok\":false,\"err\":\"unknown_cmd\",\"cmd\":\"%s\"}\n", cmd);
	sync_send_json_reply(conn, '?', SYNC_ST_ERR, (const char *)sync_text_buf,
			     clamp_snprintk_len(n, sizeof(sync_text_buf)));
}

static void sync_cmd_worker(struct k_work *work)
{
	ARG_UNUSED(work);
	struct sync_cmd_msg msg;
	while (k_msgq_get(&sync_cmd_q, &msg, K_NO_WAIT) == 0) {
		struct bt_conn *conn = dual_adv_ref_conn(BLE_ID_SYNC);
		if (!conn) {
			continue;
		}
		atomic_clear(&flag_abort_tx);
		handle_one_cmd(conn, msg.text);
		bt_conn_unref(conn);
	}
}

static void sync_mtu_exchange_cb(struct bt_conn *conn, uint8_t err,
				 struct bt_gatt_exchange_params *params)
{
	ARG_UNUSED(params);
	if (err) {
		LOG_WRN("BLE Sync MTU exchange err=%u", err);
	} else {
		LOG_INF("BLE Sync MTU exchange OK (mtu=%u)", bt_gatt_get_mtu(conn));
	}
}

/* ---------- Public API & 5-State Lifecycle State Machine ---------- */
void ble_sync_init(const struct ble_sync_ops *ops)
{
	if (ops) {
		g_ops = *ops;
	}
	k_work_queue_init(&sync_wq);
	k_work_queue_start(&sync_wq, sync_wq_stack, K_THREAD_STACK_SIZEOF(sync_wq_stack),
			   K_LOWEST_APPLICATION_THREAD_PRIO, NULL);
	k_thread_name_set(&sync_wq.thread, "ble_sync_wq");
	k_work_init(&sync_cmd_work, sync_cmd_worker);
	k_work_init_delayable(&sync_reboot_dwork, sync_reboot_work_cb);
	sync_mtu_params.func = sync_mtu_exchange_cb;
}

void ble_sync_set_idle_delay_s(uint16_t sec)
{
	if (sec >= 30u && sec <= 300u) {
		sync_mode3_idle_ms = (uint32_t)sec * 1000u;
	}
}

void ble_sync_on_conn(struct bt_conn *conn, bool connected)
{
	uint32_t now = k_uptime_get_32();
	if (connected) {
		atomic_clear(&flag_hold_req);
		atomic_clear(&flag_bye_req);
		atomic_clear(&flag_abort_tx);
		k_spinlock_key_t key = k_spin_lock(&sync_lock);
		cur_state = SYNC_STATE_CONNECTED;
		held_last_io_ms = now;
		uint8_t em = entry_mode;
		k_spin_unlock(&sync_lock, key);
		if (conn) {
			(void)bt_gatt_exchange_mtu(conn, &sync_mtu_params);
		}
		LOG_WRN("BLE Sync CONNECTED (mode=%u)", em);
	} else {
		atomic_set(&flag_abort_tx, 1);
		atomic_clear(&flag_hold_req);
		atomic_clear(&flag_bye_req);
		k_msgq_purge(&sync_cmd_q);
		k_spinlock_key_t key = k_spin_lock(&sync_lock);
		cur_state = SYNC_STATE_OFF;
		entry_mode = 0u;
		rearm_after_ms = now + SYNC_REARM_COOLDOWN_MS;
		k_spin_unlock(&sync_lock, key);
		dual_adv_sync_set_enabled(false);
		LOG_WRN("BLE Sync DISCONNECTED");
	}
}

void ble_sync_tick(const struct ble_sync_tick_ctx *ctx)
{
	if (!ctx) {
		return;
	}
	uint32_t now = ctx->now_ms;
	atomic_set(&flag_rower_busy, ctx->rower_conn_busy ? 1 : 0);
	atomic_set(&flag_rower_sub, ctx->rower_sub ? 1 : 0);

	uint8_t want_mode = 0u;
	if (!ctx->flash_busy && !ctx->rower_conn_busy && !ctx->grace_active && !ctx->wait_off) {
		if (!ctx->rower_sub) {
			if (!ctx->sim_active && now >= SYNC_MODE1_BOOT_DELAY_MS) {
				want_mode = 1u;
			}
		} else {
			uint32_t idle_ref = (ctx->last_activity_ms != 0u)
						    ? ctx->last_activity_ms
						    : ctx->rower_sub_since_ms;
			uint32_t act_age = idle_ref ? (now - idle_ref) : 0u;
			uint32_t stop_age = ctx->last_stop_ms ? (now - ctx->last_stop_ms) : 0u;
			if (ctx->stop_since_act && stop_age >= SYNC_MODE2_STOP_DELAY_MS &&
			    act_age >= SYNC_MODE2_STOP_DELAY_MS) {
				want_mode = 2u;
			} else if (!ctx->stop_since_act && idle_ref != 0u &&
				   act_age >= sync_mode3_idle_ms) {
				want_mode = 3u;
			}
		}
	}

	bool got_hold = atomic_cas(&flag_hold_req, 1, 0);
	bool got_bye  = atomic_cas(&flag_bye_req, 1, 0);

	k_spinlock_key_t key = k_spin_lock(&sync_lock);
	enum ble_sync_state st = cur_state;
	uint8_t  em = entry_mode;
	uint32_t h_start = held_start_ms;
	uint32_t h_io = held_last_io_ms;
	uint32_t w_dead = warn_deadline_ms;
	uint8_t  w_last = warn_last_sec_sent;
	uint8_t  w_rsn = warn_reason;
	uint32_t rearm_at = rearm_after_ms;
	uint32_t seen_start = last_seen_start_ms;
	uint32_t seen_act = last_seen_act_ms;
	k_spin_unlock(&sync_lock, key);

	uint8_t exit_reason = SYNC_EXIT_NONE;
	bool new_start = (ctx->last_start_ms != 0u && ctx->last_start_ms != seen_start);
	bool new_act   = (ctx->last_activity_ms != 0u && ctx->last_activity_ms != seen_act &&
			  (now - ctx->last_activity_ms) < 5000u);

	if (em == 1u) {
		if (ctx->rower_conn_busy || ctx->rower_sub || ctx->sim_active) {
			exit_reason = SYNC_EXIT_ROWER_ONLINE;
		}
	} else if (em == 2u || em == 3u) {
		if (new_start) {
			exit_reason = SYNC_EXIT_WORKOUT_START;
		} else if (new_act) {
			exit_reason = SYNC_EXIT_ROWING_ACTIVE;
		}
	}

	switch (st) {
	case SYNC_STATE_OFF:
		if (want_mode != 0u &&
		    dual_adv_get_conn(BLE_ID_SYNC) == NULL &&
		    (rearm_at == 0u || (int32_t)(now - rearm_at) >= 0)) {
			bool entered = false;
			k_spinlock_key_t k = k_spin_lock(&sync_lock);
			if (cur_state == SYNC_STATE_OFF) {
				cur_state = SYNC_STATE_ADV;
				entry_mode = want_mode;
				last_seen_start_ms = ctx->last_start_ms;
				last_seen_act_ms = ctx->last_activity_ms;
				entered = true;
			}
			k_spin_unlock(&sync_lock, k);
			if (entered) {
				dual_adv_sync_set_enabled(true);
				LOG_WRN("BLE Sync ADV ON (mode=%u: %s)", want_mode,
					want_mode == 1u ? "offline-idle" :
					(want_mode == 2u ? "post-stop-30s" : "no-stroke-idle"));
			}
		}
		break;

	case SYNC_STATE_ADV:
		if (want_mode == 0u || exit_reason != SYNC_EXIT_NONE) {
			bool exited = false;
			k_spinlock_key_t k = k_spin_lock(&sync_lock);
			if (cur_state == SYNC_STATE_ADV) {
				cur_state = SYNC_STATE_OFF;
				entry_mode = 0u;
				exited = true;
			}
			k_spin_unlock(&sync_lock, k);
			if (exited) {
				dual_adv_sync_set_enabled(false);
				LOG_WRN("BLE Sync ADV OFF (instant exit reason=%u)", exit_reason);
			}
		}
		break;

	case SYNC_STATE_CONNECTED:
		if (got_bye) {
			bool exited = false;
			k_spinlock_key_t k = k_spin_lock(&sync_lock);
			if (cur_state == SYNC_STATE_CONNECTED) {
				cur_state = SYNC_STATE_OFF;
				entry_mode = 0u;
				rearm_after_ms = now + SYNC_REARM_COOLDOWN_MS;
				exited = true;
			}
			k_spin_unlock(&sync_lock, k);
			if (exited) {
				dual_adv_sync_set_enabled(false);
				dual_adv_sync_disconnect();
			}
		} else if (got_hold) {
			bool held = false;
			k_spinlock_key_t k = k_spin_lock(&sync_lock);
			if (cur_state == SYNC_STATE_CONNECTED) {
				cur_state = SYNC_STATE_HELD;
				held_start_ms = now;
				held_last_io_ms = now;
				held = true;
			}
			k_spin_unlock(&sync_lock, k);
			if (held) {
				sync_send_held_ack(1u, (uint16_t)(SYNC_HELD_HARD_CAP_MS / 1000u));
				LOG_WRN("BLE Sync -> HELD by client");
			}
		} else if (exit_reason != SYNC_EXIT_NONE) {
			uint8_t init_sec = (uint8_t)(SYNC_EXIT_WARN_MS / 1000u);
			bool warned = false;
			k_spinlock_key_t k = k_spin_lock(&sync_lock);
			if (cur_state == SYNC_STATE_CONNECTED) {
				cur_state = SYNC_STATE_EXIT_WARN;
				warn_reason = exit_reason;
				warn_deadline_ms = now + SYNC_EXIT_WARN_MS;
				warn_last_sec_sent = init_sec;
				warned = true;
			}
			k_spin_unlock(&sync_lock, k);
			if (warned) {
				dual_adv_sync_set_enabled(false);
				sync_send_exit_warn(exit_reason, init_sec);
				LOG_WRN("BLE Sync -> EXIT_WARN (%us countdown, reason=%u)", init_sec, exit_reason);
			}
		}
		break;

	case SYNC_STATE_EXIT_WARN:
		if (got_bye || (int32_t)(now - w_dead) >= 0) {
			atomic_set(&flag_abort_tx, 1);
			bool exited = false;
			k_spinlock_key_t k = k_spin_lock(&sync_lock);
			if (cur_state == SYNC_STATE_EXIT_WARN) {
				cur_state = SYNC_STATE_OFF;
				entry_mode = 0u;
				rearm_after_ms = now + SYNC_REARM_COOLDOWN_MS;
				exited = true;
			}
			k_spin_unlock(&sync_lock, k);
			if (exited) {
				dual_adv_sync_set_enabled(false);
				dual_adv_sync_disconnect();
				LOG_WRN("BLE Sync EXIT_WARN expired/BYE -> disconnected (business links untouched)");
			}
		} else if (got_hold) {
			bool held = false;
			k_spinlock_key_t k = k_spin_lock(&sync_lock);
			if (cur_state == SYNC_STATE_EXIT_WARN) {
				cur_state = SYNC_STATE_HELD;
				held_start_ms = now;
				held_last_io_ms = now;
				held = true;
			}
			k_spin_unlock(&sync_lock, k);
			if (held) {
				sync_send_held_ack(1u, (uint16_t)(SYNC_HELD_HARD_CAP_MS / 1000u));
				LOG_WRN("BLE Sync EXIT_WARN -> HELD (user kept connection)");
			}
		} else {
			uint32_t rem_ms = w_dead - now;
			uint8_t rem_sec = (uint8_t)((rem_ms + 999u) / 1000u);
			if (rem_sec > 0u && rem_sec < w_last) {
				bool send_tick = false;
				k_spinlock_key_t k = k_spin_lock(&sync_lock);
				if (cur_state == SYNC_STATE_EXIT_WARN) {
					warn_last_sec_sent = rem_sec;
					send_tick = true;
				}
				k_spin_unlock(&sync_lock, k);
				if (send_tick) {
					sync_send_exit_warn(w_rsn, rem_sec);
				}
			}
		}
		break;

	case SYNC_STATE_HELD:
		if (got_bye ||
		    (now - h_io) >= SYNC_HELD_IDLE_MS ||
		    (now - h_start) >= SYNC_HELD_HARD_CAP_MS) {
			atomic_set(&flag_abort_tx, 1);
			bool exited = false;
			k_spinlock_key_t k = k_spin_lock(&sync_lock);
			if (cur_state == SYNC_STATE_HELD) {
				cur_state = SYNC_STATE_OFF;
				entry_mode = 0u;
				rearm_after_ms = now + SYNC_REARM_COOLDOWN_MS;
				exited = true;
			}
			k_spin_unlock(&sync_lock, k);
			if (exited) {
				dual_adv_sync_set_enabled(false);
				dual_adv_sync_disconnect();
				LOG_WRN("BLE Sync HELD ended (bye=%d idle=%us total=%us) -> disconnected",
					got_bye ? 1 : 0, (unsigned)((now - h_io) / 1000u),
					(unsigned)((now - h_start) / 1000u));
			}
		} else if (got_hold) {
			bool renewed = false;
			k_spinlock_key_t k = k_spin_lock(&sync_lock);
			if (cur_state == SYNC_STATE_HELD) {
				held_last_io_ms = now;
				renewed = true;
			}
			k_spin_unlock(&sync_lock, k);
			if (renewed) {
				uint32_t left = (h_start + SYNC_HELD_HARD_CAP_MS > now)
							? ((h_start + SYNC_HELD_HARD_CAP_MS - now) / 1000u)
							: 0u;
				sync_send_held_ack(1u, (uint16_t)left);
			}
		}
		break;
	}
}

bool ble_sync_is_connected(void)
{
	k_spinlock_key_t key = k_spin_lock(&sync_lock);
	enum ble_sync_state st = cur_state;
	k_spin_unlock(&sync_lock, key);
	return st == SYNC_STATE_CONNECTED || st == SYNC_STATE_EXIT_WARN || st == SYNC_STATE_HELD;
}

enum ble_sync_state ble_sync_get_state(void)
{
	k_spinlock_key_t key = k_spin_lock(&sync_lock);
	enum ble_sync_state st = cur_state;
	k_spin_unlock(&sync_lock, key);
	return st;
}

const char *ble_sync_state_name(enum ble_sync_state st)
{
	switch (st) {
	case SYNC_STATE_OFF:       return "OFF";
	case SYNC_STATE_ADV:       return "ADV";
	case SYNC_STATE_CONNECTED: return "CONN";
	case SYNC_STATE_EXIT_WARN: return "WARN";
	case SYNC_STATE_HELD:      return "HELD";
	default:                   return "?";
	}
}
