#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>

#if __has_include("pf550_version.h")
#include "pf550_version.h"
#endif

#ifndef PF550_FW_VERSION
#define PF550_FW_VERSION "dev"
#endif
#ifndef PF550_GIT_SHA
#define PF550_GIT_SHA "unknown"
#endif
#ifndef PF550_GIT_BRANCH
#define PF550_GIT_BRANCH "unknown"
#endif
#ifndef PF550_BUILD_TIME
#define PF550_BUILD_TIME "unknown"
#endif

/**
 * Strictly find a characteristic value attribute inside a specific static GATT service.
 * Avoids Zephyr's bt_gatt_find_by_uuid(svc.attrs, ...) trap where passing attrs[0]
 * (BT_UUID_GATT_PRIMARY) falls back to a global 0x0000..0xFFFF search and collides
 * when multiple identities expose the same UUID (e.g. 0x2AD1 / 0x2AD9).
 */
static inline const struct bt_gatt_attr *
pf_svc_find_attr(const struct bt_gatt_service_static *svc, const struct bt_uuid *uuid)
{
	if (!svc || !uuid) {
		return NULL;
	}
	for (size_t i = 0; i < svc->attr_count; i++) {
		if (bt_uuid_cmp(svc->attrs[i].uuid, uuid) == 0) {
			return &svc->attrs[i];
		}
	}
	return NULL;
}

/* Compatibility macro across NCS v2.6-v2.8 (BT_LE_ADV_OPT_CONNECTABLE) and v2.9+ (BT_LE_ADV_OPT_CONN) */
#if defined(BT_LE_ADV_OPT_CONN)
#define PF550_ADV_OPT_CONN BT_LE_ADV_OPT_CONN
#else
#define PF550_ADV_OPT_CONN BT_LE_ADV_OPT_CONNECTABLE
#endif

/* Maximum payload length for PF-R550 0x2AD1 frames (MTU 64 => 61 bytes payload) */
#define PF550_MAX_ROW_FRAME_LEN 64

/* BLE Identity indices */
enum pf550_ble_id {
	BLE_ID_PF550     = 0,
	BLE_ID_PM5       = 1,
	BLE_ID_FTMS      = 2,
	BLE_ID_BIZ_COUNT = 3, /* Business identities controlled by rower relay_active */
	BLE_ID_SYNC      = 3, /* On-demand BLE log/coach sync identity (idle/post-workout) */
	BLE_ID_COUNT     = 4,
};

/* Queued 0x2AD1 frame from real PF-R550 rower (or simulator) */
struct row_frame {
	uint32_t when_ms;
	uint8_t  len;
	uint8_t  data[PF550_MAX_ROW_FRAME_LEN];
};

/* ---------- PF-R550 Private 128-bit UUIDs (7bc4fecX-034b-469e-9150-241de1ec037d) ---------- */
#define PF_UUID_VAL(suffix) \
	BT_UUID_128_ENCODE(0x7bc4fec0 | (suffix), 0x034b, 0x469e, 0x9150, 0x241de1ec037d)

#define BT_UUID_PF_SVC   BT_UUID_DECLARE_128(PF_UUID_VAL(0x0))
#define BT_UUID_PF_FEC1  BT_UUID_DECLARE_128(PF_UUID_VAL(0x1))
#define BT_UUID_PF_FEC2  BT_UUID_DECLARE_128(PF_UUID_VAL(0x2))
#define BT_UUID_PF_FEC3  BT_UUID_DECLARE_128(PF_UUID_VAL(0x3))
#define BT_UUID_PF_FEC4  BT_UUID_DECLARE_128(PF_UUID_VAL(0x4))
#define BT_UUID_PF_FEC5  BT_UUID_DECLARE_128(PF_UUID_VAL(0x5))

/* ---------- PF550_Z On-Demand BLE Sync UUIDs (7bc4590X-23e8-4a1c-9f20-50463535305a) ---------- */
#define PF_SYNC_UUID_VAL(suffix) \
	BT_UUID_128_ENCODE(0x7bc45900 | (suffix), 0x23e8, 0x4a1c, 0x9f20, 0x50463535305a)

#define BT_UUID_PF_SYNC_SVC  BT_UUID_DECLARE_128(PF_SYNC_UUID_VAL(0x0))
#define BT_UUID_PF_SYNC_RX   BT_UUID_DECLARE_128(PF_SYNC_UUID_VAL(0x1))
#define BT_UUID_PF_SYNC_TX   BT_UUID_DECLARE_128(PF_SYNC_UUID_VAL(0x2))

/* ---------- Standard 16-bit GAP, FTMS & Auxiliary UUIDs ---------- */
#define BT_UUID_PF_GAP_SVC       BT_UUID_DECLARE_16(0x1800)
#define BT_UUID_PF_GAP_PPCP      BT_UUID_DECLARE_16(0x2A04)
#define BT_UUID_FTMS_SVC         BT_UUID_DECLARE_16(0x1826)
#define BT_UUID_FTMS_FEATURE     BT_UUID_DECLARE_16(0x2ACC)
#define BT_UUID_FTMS_ROWER_DATA  BT_UUID_DECLARE_16(0x2AD1)
#define BT_UUID_FTMS_TRAIN_STAT  BT_UUID_DECLARE_16(0x2AD3)
#define BT_UUID_FTMS_CTRL_POINT  BT_UUID_DECLARE_16(0x2AD9)
#define BT_UUID_FTMS_STATUS      BT_UUID_DECLARE_16(0x2ADA)

#define BT_UUID_PF_FD00_SVC      BT_UUID_DECLARE_16(0xFD00)
#define BT_UUID_PF_FD09          BT_UUID_DECLARE_16(0xFD09)
#define BT_UUID_PF_FD0A          BT_UUID_DECLARE_16(0xFD0A)

/* ---------- Concept2 PM5 128-bit UUIDs (ce06XXXX-43e5-11e4-916c-0800200c9a66) ---------- */
#define C2_UUID_VAL(short16) \
	BT_UUID_128_ENCODE(0xce060000 | (short16), 0x43e5, 0x11e4, 0x916c, 0x0800200c9a66)

#define BT_UUID_C2_DISC_SVC     BT_UUID_DECLARE_128(C2_UUID_VAL(0x0000))
#define BT_UUID_C2_INFO_SVC     BT_UUID_DECLARE_128(C2_UUID_VAL(0x0010))
#define BT_UUID_C2_CTRL_SVC     BT_UUID_DECLARE_128(C2_UUID_VAL(0x0020))
#define BT_UUID_C2_ROW_SVC      BT_UUID_DECLARE_128(C2_UUID_VAL(0x0030))

#define BT_UUID_C2_MODEL        BT_UUID_DECLARE_128(C2_UUID_VAL(0x0011))
#define BT_UUID_C2_SERIAL       BT_UUID_DECLARE_128(C2_UUID_VAL(0x0012))
#define BT_UUID_C2_HW_REV       BT_UUID_DECLARE_128(C2_UUID_VAL(0x0013))
#define BT_UUID_C2_FW_REV       BT_UUID_DECLARE_128(C2_UUID_VAL(0x0014))
#define BT_UUID_C2_MFG          BT_UUID_DECLARE_128(C2_UUID_VAL(0x0015))
#define BT_UUID_C2_ERG_TYPE     BT_UUID_DECLARE_128(C2_UUID_VAL(0x0016))

#define BT_UUID_C2_CSAFE_RX     BT_UUID_DECLARE_128(C2_UUID_VAL(0x0021))
#define BT_UUID_C2_CSAFE_TX     BT_UUID_DECLARE_128(C2_UUID_VAL(0x0022))

#define BT_UUID_C2_GEN_STATUS   BT_UUID_DECLARE_128(C2_UUID_VAL(0x0031))
#define BT_UUID_C2_ADD_STATUS1  BT_UUID_DECLARE_128(C2_UUID_VAL(0x0032))
#define BT_UUID_C2_ADD_STATUS2  BT_UUID_DECLARE_128(C2_UUID_VAL(0x0033))
#define BT_UUID_C2_SAMPLE_RATE  BT_UUID_DECLARE_128(C2_UUID_VAL(0x0034))
#define BT_UUID_C2_STROKE_DATA  BT_UUID_DECLARE_128(C2_UUID_VAL(0x0035))
#define BT_UUID_C2_ADD_STROKE   BT_UUID_DECLARE_128(C2_UUID_VAL(0x0036))
#define BT_UUID_C2_SPLIT_DATA   BT_UUID_DECLARE_128(C2_UUID_VAL(0x0037))
#define BT_UUID_C2_ADD_SPLIT    BT_UUID_DECLARE_128(C2_UUID_VAL(0x0038))
#define BT_UUID_C2_END_SUMMARY  BT_UUID_DECLARE_128(C2_UUID_VAL(0x0039))
#define BT_UUID_C2_END_ADDSUM   BT_UUID_DECLARE_128(C2_UUID_VAL(0x003A))
#define BT_UUID_C2_HR_BELT      BT_UUID_DECLARE_128(C2_UUID_VAL(0x003B))
#define BT_UUID_C2_END_ADDSUM2  BT_UUID_DECLARE_128(C2_UUID_VAL(0x003C))
#define BT_UUID_C2_FORCE_CURVE  BT_UUID_DECLARE_128(C2_UUID_VAL(0x003D))
#define BT_UUID_C2_ADD_STATUS3  BT_UUID_DECLARE_128(C2_UUID_VAL(0x003E))
#define BT_UUID_C2_LOGGED_WORK  BT_UUID_DECLARE_128(C2_UUID_VAL(0x003F))
#define BT_UUID_C2_MULTIPLEX    BT_UUID_DECLARE_128(C2_UUID_VAL(0x0080))
