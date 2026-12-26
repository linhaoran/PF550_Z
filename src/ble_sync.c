#include "ble_sync.h"
#include "app_config.h"
#include "pf550_ver_info.h"
#include "dual_adv.h"
#include "flight_log.h"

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

LOG_MODULE_REGISTER(ble_sync, LOG_LEVEL_INF);

/* ---------- Protocol Frame Types (TX Notify -> PC/Web Client) ---------- */
#define SYNC_PKT_TEXT       0x01u /* [type][utf8 bytes...] */
#define SYNC_PKT_BIN_HDR    0x02u /* [type][is_coach:1][rec_size:1][rec_cnt:2LE][hdr64:64] */
#define SYNC_PKT_BIN_DATA   0x03u /* [type][start_idx:2LE][N * rec_size bytes...] */
#define SYNC_PKT_DONE       0x04u /* [type][cmd_id:1][status:1][crc32:4LE] */
#define SYNC_PKT_EXIT_WARN  0x05u /* [type][reason:1][remain_sec:1] */
#define SYNC_PKT_HELD_ACK   0x06u /* [type][held:1][ttl_sec:2LE] */

/* ---------- State Machine Timings ---------- */
#define SYNC_MODE2_STOP_DELAY_MS  30000u  /* 30s post-workout stop -> enter sync */
#define SYNC_MODE3_IDLE_DELAY_MS  60000u  /* 60s no-stroke idle -> enter sync */
#define SYNC_EXIT_WARN_MS         8000u   /* 8s exit countdown when connected */
#define SYNC_HELD_IDLE_MS         60000u  /* 60s idle timeout while held */
#define SYNC_HELD_HARD_CAP_MS     120000u /* 120s hard safety cap while held */
#define SYNC_REARM_COOLDOWN_MS    1500u   /* cooldown after disconnect before re-advertising */

struct sync_cmd_msg {
	char text[48];
};
K_MSGQ_DEFINE(sync_cmd_q, sizeof(struct sync_cmd_msg), 8, 4);

K_THREAD_STACK_DEFINE(sync_wq_stack, 2560);
static struct k_work_q sync_wq;
static struct k_work sync_cmd_work;

static struct k_spinlock sync_lock;
static enum ble_sync_state cur_state = SYNC_STATE_OFF;
static uint8_t  entry_mode; /* 1=offline idle, 2=post-stop 30s, 3=idle 60s */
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

	/* Trim trailing CR/LF/spaces */
	while (copy_len > 0u &&
	       (msg.text[copy_len - 1u] == '\r' || msg.text[copy_len - 1u] == '\n' ||
		msg.text[copy_len - 1u] == ' ')) {
		msg.text[--copy_len] = '\0';
	}
	if (copy_len == 0u) {
		return len;
	}

	/* Refresh held I/O timestamp immediately */
	k_spinlock_key_t key = k_spin_lock(&sync_lock);
	held_last_io_ms = k_uptime_get_32();
	k_spin_unlock(&sync_lock, key);

	/* Fast-path HOLD / BYE so they preempt an active DUMP stream immediately */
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

	/* Retry briefly on -ENOMEM / -ENOTCONN backpressure without starving business links */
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
	/* Yield cleanly during physical rower's sensitive ~3s GATT discovery window */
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

/* ---------- Events Iterator Callback ---------- */
struct ev_stream_ctx {
	struct bt_conn *conn;
	uint32_t crc;
	uint32_t lines;
};

static bool sync_ev_line_cb(const char *line, void *user_ctx)
{
	struct ev_stream_ctx *ec = (struct ev_stream_ctx *)user_ctx;
	if (atomic_get(&flag_abort_tx)) {
		return false;
	}
	size_t n = strlen(line);
	ec->crc = crc32_ieee_update(ec->crc, (const uint8_t *)line, n);
	if (sync_send_text_chunks(ec->conn, line, n) != 0) {
		return false;
	}
	++ec->lines;
	return true;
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

/* ---------- Command Worker (Lowest-Priority Workqueue) ---------- */
static void handle_one_cmd(struct bt_conn *conn, const char *cmd)
{
	if (strncasecmp(cmd, "VER", 3) == 0) {
		char hw_id[17];
		format_hw_id_local(hw_id);
		int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
				 "FW   : PF550_Z v%s [%s] (git=%s, branch=%s, built=%s)\n"
				 "HW-ID: %s\n"
				 "SYNC : state=%s mtu=%u\n",
				 PF550_FW_VERSION, PF550_LOG_PROFILE_NAME,
				 PF550_GIT_SHA, PF550_GIT_BRANCH, PF550_BUILD_TIME,
				 hw_id, ble_sync_state_name(ble_sync_get_state()), bt_gatt_get_mtu(conn));
		size_t out_n = clamp_snprintk_len(n, sizeof(sync_text_buf));
		uint32_t crc = crc32_ieee(sync_text_buf, out_n);
		int err = sync_send_text_chunks(conn, (const char *)sync_text_buf, out_n);
		sync_send_done(conn, 'V', err ? 1u : 0u, crc);
		return;
	}

	if (strncasecmp(cmd, "STAT", 4) == 0) {
		int n = flight_log_sync_format_stat((char *)sync_text_buf, sizeof(sync_text_buf));
		if (n < 0) {
			sync_send_done(conn, 'S', 1u, 0u);
			return;
		}
		size_t out_n = clamp_snprintk_len(n, sizeof(sync_text_buf));
		uint32_t crc = crc32_ieee(sync_text_buf, out_n);
		int err = sync_send_text_chunks(conn, (const char *)sync_text_buf, out_n);
		sync_send_done(conn, 'S', err ? 1u : 0u, crc);
		return;
	}

	if (strncasecmp(cmd, "LIST", 4) == 0) {
		int n = flight_log_sync_format_list((char *)sync_text_buf, sizeof(sync_text_buf));
		if (n < 0) {
			sync_send_done(conn, 'L', 1u, 0u);
			return;
		}
		size_t out_n = clamp_snprintk_len(n, sizeof(sync_text_buf));
		uint32_t crc = crc32_ieee(sync_text_buf, out_n);
		int err = sync_send_text_chunks(conn, (const char *)sync_text_buf, out_n);
		sync_send_done(conn, 'L', err ? 1u : 0u, crc);
		return;
	}

	if (strncasecmp(cmd, "EVENTS", 6) == 0) {
		size_t max_n = 50u;
		const char *arg = cmd + 6;
		while (*arg == ' ') {
			++arg;
		}
		if (*arg != '\0') {
			int v = atoi(arg);
			if (v > 0) {
				max_n = (size_t)v;
			}
		}
		struct ev_stream_ctx ec = { .conn = conn, .crc = 0u, .lines = 0u };
		int err = flight_log_sync_iter_events(max_n, sync_ev_line_cb, &ec);
		sync_send_done(conn, 'E', err ? 1u : 0u, ec.crc);
		return;
	}

	if (strncasecmp(cmd, "DUMP", 4) == 0) {
		const char *arg = cmd + 4;
		while (*arg == ' ') {
			++arg;
		}
		uint32_t sid = (uint32_t)atoi(arg);
		struct fl_sync_sess_info info;
		if (sid == 0u || flight_log_sync_find_session(sid, &info) != 0) {
			int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
					 "ERR: session #%u not found\n", sid);
			(void)sync_send_text_chunks(conn, (const char *)sync_text_buf,
						    clamp_snprintk_len(n, sizeof(sync_text_buf)));
			sync_send_done(conn, 'D', 2u, 0u);
			return;
		}

		/* Ensure ATT MTU exchange has settled (>= 72B) before sending 69B binary header */
		uint16_t max_pay = get_conn_max_payload(conn);
		for (int w = 0; w < 20 && max_pay < 69u && !atomic_get(&flag_abort_tx); w++) {
			k_msleep(25);
			max_pay = get_conn_max_payload(conn);
		}
		if (max_pay < 69u) {
			int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
					 "ERR: ATT MTU too small (%uB, need >=72B) for binary DUMP\n",
					 bt_gatt_get_mtu(conn));
			(void)sync_send_text_chunks(conn, (const char *)sync_text_buf,
						    clamp_snprintk_len(n, sizeof(sync_text_buf)));
			sync_send_done(conn, 'D', 5u, 0u);
			return;
		}

		/* Send binary header frame: [0x02][is_coach][rec_size][rec_cnt LE][hdr64] = 69B */
		sync_pkt_buf[0] = SYNC_PKT_BIN_HDR;
		sync_pkt_buf[1] = info.is_coach;
		sync_pkt_buf[2] = info.rec_size;
		sync_pkt_buf[3] = (uint8_t)(info.rec_count & 0xFFu);
		sync_pkt_buf[4] = (uint8_t)((info.rec_count >> 8) & 0xFFu);
		memcpy(sync_pkt_buf + 5u, info.hdr_raw, 64u);
		int err = sync_notify_raw(conn, sync_pkt_buf, 69u);
		if (err != 0) {
			sync_send_done(conn, 'D', 3u, 0u);
			return;
		}

		/* Stream binary records packed cleanly into MTU (e.g. 3 x 64B = 192B + 3B = 195B) */
		uint16_t batch = (max_pay >= (uint16_t)(3u + info.rec_size))
					 ? (uint16_t)((max_pay - 3u) / info.rec_size)
					 : 1u;
		if (batch == 0u) {
			batch = 1u;
		}

		uint32_t dcrc = 0u;
		uint16_t idx = 0u;
		uint32_t sent_pkts = 0u;
		while (idx < info.rec_count) {
			if (atomic_get(&flag_abort_tx)) {
				err = -ECANCELED;
				break;
			}
			sync_pause_if_rower_busy();

			uint16_t take = info.rec_count - idx;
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

			/* Refresh held I/O timestamp during active streaming */
			k_spinlock_key_t key = k_spin_lock(&sync_lock);
			held_last_io_ms = k_uptime_get_32();
			k_spin_unlock(&sync_lock, key);

			/* Pacing: ultra-gentle when rowing concurrently, fast when idle */
			if (atomic_get(&flag_rower_sub)) {
				if ((sent_pkts % 2u) == 0u) {
					k_msleep(15);
				}
			} else if ((sent_pkts % 4u) == 0u) {
				k_msleep(6);
			}
		}

		sync_send_done(conn, 'D', err ? 4u : 0u, dcrc);
		return;
	}

	if (strncasecmp(cmd, "CLEAR", 5) == 0) {
		const char *arg = cmd + 5;
		while (*arg == ' ') {
			++arg;
		}
		int err = flight_log_sync_clear(arg, (char *)sync_text_buf, sizeof(sync_text_buf));
		size_t n = strlen((const char *)sync_text_buf);
		uint32_t crc = crc32_ieee(sync_text_buf, n);
		if (n > 0u) {
			(void)sync_send_text_chunks(conn, (const char *)sync_text_buf, n);
		}
		sync_send_done(conn, 'C', err ? 1u : 0u, crc);
		return;
	}

	int n = snprintk((char *)sync_text_buf, sizeof(sync_text_buf),
			 "ERR: unknown cmd '%s' (VER|STAT|LIST|EVENTS|DUMP <id>|CLEAR <t>|HOLD|BYE)\n",
			 cmd);
	(void)sync_send_text_chunks(conn, (const char *)sync_text_buf, (size_t)n);
	sync_send_done(conn, '?', 1u, 0u);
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
void ble_sync_init(void)
{
	k_work_queue_init(&sync_wq);
	k_work_queue_start(&sync_wq, sync_wq_stack, K_THREAD_STACK_SIZEOF(sync_wq_stack),
			   K_LOWEST_APPLICATION_THREAD_PRIO, NULL);
	k_thread_name_set(&sync_wq.thread, "ble_sync_wq");
	k_work_init(&sync_cmd_work, sync_cmd_worker);
	sync_mtu_params.func = sync_mtu_exchange_cb;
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
		/* Ensure adv stays off until cooldown elapses and entry conditions hold */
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

	/* Compute desired entry mode (1=offline idle, 2=post-stop 30s, 3=no-stroke 60s) */
	uint8_t want_mode = 0u;
	if (!ctx->flash_busy && !ctx->rower_conn_busy && !ctx->grace_active && !ctx->wait_off) {
		if (!ctx->rower_sub) {
			if (!ctx->sim_active) {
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
				   act_age >= SYNC_MODE3_IDLE_DELAY_MS) {
				want_mode = 3u;
			}
		}
	}

	/* Consume fast-path HOLD / BYE requests */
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

	/* Compute explicit exit trigger reason from synchronized snapshot */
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
					(want_mode == 2u ? "post-stop-30s" : "no-stroke-60s"));
			}
		}
		break;

	case SYNC_STATE_ADV:
		if (want_mode == 0u || exit_reason != SYNC_EXIT_NONE) {
			/* Not connected -> 0ms instant stop (CAS prevents clobbering concurrent connect) */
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
			/* Client explicitly renewed hold */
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
