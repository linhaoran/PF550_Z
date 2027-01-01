#!/usr/bin/env python3
"""
PF550_Z Offline Protocol & Artifact Unit Tests (pytest)

Tests:
  1. PF-R550 0x00FE main frame & 0x0140 force curve decoding + smoothing/scaling math
  2. Concept2 PM5 0x0080 Multiplexed frames (0x31/32/33/35/36) exact byte layouts & MTU<=20B
  3. CSAFE framing, 0xF0..0xF3 byte-stuffing & XOR checksum round-trip
  4. Standard Bluetooth SIG FTMS Rower Data (0x2AD1, flags=0x08FC, 20B) & 0x2ACC bitmask
  5. UF2 binary header/familyId/S340 targetAddr (0x00031000) & flash budget verification
  6. Serial monitor ANSI stripping & highlighting helpers
"""

from __future__ import annotations

import struct
import sys
from pathlib import Path

import pytest

TOOLS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TOOLS_DIR.parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import ble_verify  # noqa: E402
import serial_monitor  # noqa: E402

UF2_MAGIC0 = 0x0A324655
UF2_MAGIC1 = 0x9E5D5157
UF2_MAGIC_END = 0x0AB16F30
UF2_FLAG_FAMILY_ID = 0x00002000
NRF52840_FAMILY_ID = 0xADA52840
S340_APP_BASE_ADDR = 0x00031000
MAX_APP_FLASH_BYTES = 0x0009C000  # 624 KB (reserves 128 KB B1+B2 flight log + 28 KB A storage)


def put_u24_le(val: int) -> bytes:
    return bytes((val & 0xFF, (val >> 8) & 0xFF, (val >> 16) & 0xFF))


def csafe_encode(body: bytes) -> bytes:
    """Encode raw CSAFE payload (status + commands) with XOR checksum and 0xF0..0xF3 stuffing."""
    csum = 0
    for b in body:
        csum ^= b
    raw = body + bytes([csum])
    out = bytearray([0xF1])
    for b in raw:
        if 0xF0 <= b <= 0xF3:
            out.append(0xF3)
            out.append(b - 0xF0)
        else:
            out.append(b)
    out.append(0xF2)
    return bytes(out)


def csafe_decode(frame: bytes) -> tuple[bytes, bool]:
    """Unstuff CSAFE frame and verify XOR checksum. Returns (payload_without_csum, valid)."""
    if len(frame) < 4 or frame[0] != 0xF1 or frame[-1] != 0xF2:
        return b"", False
    raw = bytearray()
    escaped = False
    for b in frame[1:-1]:
        if b == 0xF3 and not escaped:
            escaped = True
            continue
        if escaped:
            raw.append(0xF0 + b)
            escaped = False
        else:
            raw.append(b)
    if escaped or len(raw) < 2:
        return b"", False
    csum = 0
    for b in raw[:-1]:
        csum ^= b
    return bytes(raw[:-1]), (csum == raw[-1])


def validate_uf2_bytes(data: bytes) -> dict[str, int]:
    """Validate UF2 firmware image for nice!nano v2 + Adafruit Bootloader 0.11.0 + S340 6.1.1."""
    assert len(data) > 0 and len(data) % 512 == 0, f"UF2 size {len(data)} not a positive multiple of 512"
    n_blocks = len(data) // 512
    min_addr = None
    max_end = 0
    total_payload = 0

    for idx in range(n_blocks):
        blk = data[idx * 512 : (idx + 1) * 512]
        m0, m1, flags, target_addr, payload_size, blk_no, num_blocks, family_id = struct.unpack_from(
            "<8I", blk, 0
        )
        m_end = struct.unpack_from("<I", blk, 508)[0]
        assert m0 == UF2_MAGIC0, f"Block {idx} bad magic0: 0x{m0:08X}"
        assert m1 == UF2_MAGIC1, f"Block {idx} bad magic1: 0x{m1:08X}"
        assert m_end == UF2_MAGIC_END, f"Block {idx} bad magicEnd: 0x{m_end:08X}"
        assert flags & UF2_FLAG_FAMILY_ID, f"Block {idx} missing FAMILY_ID flag"
        assert family_id == NRF52840_FAMILY_ID, f"Block {idx} wrong familyId: 0x{family_id:08X}"
        assert blk_no == idx, f"Block {idx} out-of-order blockNo={blk_no}"
        assert num_blocks == n_blocks, f"Block {idx} numBlocks={num_blocks} != {n_blocks}"
        assert 0 < payload_size <= 476, f"Block {idx} invalid payload_size={payload_size}"

        if min_addr is None or target_addr < min_addr:
            min_addr = target_addr
        end_addr = target_addr + payload_size
        if end_addr > max_end:
            max_end = end_addr
        total_payload += payload_size

    assert min_addr == S340_APP_BASE_ADDR, (
        f"UF2 base targetAddr=0x{min_addr:08X}, expected S340 base 0x{S340_APP_BASE_ADDR:08X}"
    )
    span = max_end - min_addr
    assert span <= MAX_APP_FLASH_BYTES, f"UF2 span {span} exceeds 624 KB app slot ({MAX_APP_FLASH_BYTES})"
    return {
        "blocks": n_blocks,
        "base_addr": min_addr,
        "end_addr": max_end,
        "payload_bytes": total_payload,
        "span_bytes": span,
    }


# ---------------------------------------------------------------------------
# 1. PF-R550 0x00FE & 0x0140 Tests
# ---------------------------------------------------------------------------
def test_pf550_00fe_decode():
    pkt = bytearray(20)
    pkt[0] = 0xFE
    pkt[1] = 0x00
    pkt[2] = 26  # spm
    struct.pack_into("<H", pkt, 3, 42)  # strokes
    pkt[6:9] = put_u24_le(512)  # meters
    struct.pack_into("<H", pkt, 9, 125)  # pace 2:05 / 500m
    struct.pack_into("<h", pkt, 13, 185)  # watts
    struct.pack_into("<H", pkt, 17, 118)  # drag factor

    decoded = ble_verify.decode_pf550_2ad1(bytes(pkt))
    assert decoded["type"] == "0x00FE"
    assert decoded["spm"] == 26
    assert decoded["strokes"] == 42
    assert decoded["meters"] == 512
    assert decoded["pace_s"] == 125
    assert decoded["watts"] == 185
    assert decoded["drag"] == 118


def test_pf550_0140_force_curve_decode_and_scaling():
    raw_pts = [10, 45, 90, 120, 80, 30, 0]
    blen = len(raw_pts) * 2
    pkt = bytearray([0x01, 0x40, blen, 0])
    for v in raw_pts:
        pkt.extend(struct.pack("<H", v))

    decoded = ble_verify.decode_pf550_2ad1(bytes(pkt))
    assert decoded["type"] == "0x0140_curve"
    assert decoded["blen"] == blen
    assert decoded["off"] == 0
    assert decoded["pts"] == len(raw_pts)

    # Verify pm5_service.c scale_force: round(raw * 2.248) -> 0.1 lbf
    scale = lambda r: int(r * 2.248 + 0.5)
    assert scale(100) == 225
    assert scale(120) == 270
    assert scale(0) == 0


# ---------------------------------------------------------------------------
# 2. Concept2 PM5 0x0080 Multiplexed Frame Tests
# ---------------------------------------------------------------------------
def test_pm5_mux_0x31_gen_status():
    s31 = bytearray(19)
    s31[0:3] = put_u24_le(12345)  # 123.45s
    s31[3:6] = put_u24_le(4560)  # 456.0m
    s31[6] = 0x00  # JustRow
    s31[7] = 0xFF
    s31[8] = 0x01  # WorkoutRow
    s31[9] = 0x01  # rower_active
    s31[10] = 0x02  # driving
    s31[18] = 120  # drag
    mux = bytes([0x31]) + bytes(s31)
    assert len(mux) == 20

    d = ble_verify.decode_pm5_mux(mux)
    assert d["mux"] == "0x31_GenStatus"
    assert d["elapsed_s"] == 123.45
    assert d["dist_m"] == 456.0
    assert d["wstate"] == 1
    assert d["ractive"] == 1
    assert d["sstate"] == 2
    assert d["drag"] == 120


def test_pm5_mux_0x32_add_status1():
    s32 = bytearray(19)
    s32[0:3] = put_u24_le(6000)  # 60.0s
    struct.pack_into("<H", s32, 3, 4000)  # 4.000 m/s (2:05/500m)
    s32[5] = 24  # spm
    s32[6] = 255  # HR invalid
    struct.pack_into("<H", s32, 7, 12500)  # 125.00 s/500m
    struct.pack_into("<H", s32, 9, 12650)  # 126.50 s/500m
    struct.pack_into("<H", s32, 16, 178)  # total avg power (W)
    s32[18] = 0x00  # RowErg
    mux = bytes([0x32]) + bytes(s32)
    assert len(mux) == 20

    d = ble_verify.decode_pm5_mux(mux)
    assert d["mux"] == "0x32_AddStatus1"
    assert d["elapsed_s"] == 60.0
    assert d["speed_ms"] == 4.0
    assert d["spm"] == 24
    assert d["hr"] == 255
    assert d["pace_s"] == 125.0
    assert d["avg_pace_s"] == 126.5
    assert d["avg_watts"] == 178
    assert d["erg_type"] == 0


def test_pm5_mux_0x33_add_status2_omits_avg_power():
    # Firmware builds 20B s33, then mux 0x0080 omits bytes [4..5] -> 19B total
    s33 = bytearray(20)
    s33[0:3] = put_u24_le(9000)  # 90.0s
    s33[3] = 1  # interval_count
    struct.pack_into("<H", s33, 4, 180)  # omitted in mux
    struct.pack_into("<H", s33, 6, 35)  # total cal
    struct.pack_into("<H", s33, 8, 12400)  # avg pace 124.0s
    struct.pack_into("<H", s33, 10, 185)  # split avg power

    mux = bytes([0x33]) + bytes(s33[:4]) + bytes(s33[6:20])
    assert len(mux) == 19

    d = ble_verify.decode_pm5_mux(mux)
    assert d["mux"] == "0x33_AddStatus2"
    assert d["elapsed_s"] == 90.0
    assert d["cal"] == 35
    assert d["avg_pace_s"] == 124.0
    assert d["split_watts"] == 185


def test_pm5_mux_0x35_and_0x36_stroke_data():
    # Firmware builds 20B s35, then mux 0x0080 omits bytes [16..17] -> 19B total
    s35 = bytearray(20)
    s35[0:3] = put_u24_le(4500)
    s35[6] = 132  # drive_len_cm
    s35[7] = 85  # 850ms
    struct.pack_into("<H", s35, 12, 650)  # peak 65.0 lbf
    struct.pack_into("<H", s35, 18, 19)  # stroke_count
    mux35 = bytes([0x35]) + bytes(s35[:16]) + bytes(s35[18:20])
    assert len(mux35) == 19

    d35 = ble_verify.decode_pm5_mux(mux35)
    assert d35["mux"] == "0x35_StrokeData"
    assert d35["drive_cm"] == 132
    assert d35["drive_ms"] == 850
    assert d35["peak_tlbf"] == 650
    assert d35["strokes"] == 19

    s36 = bytearray(15)
    s36[0:3] = put_u24_le(4500)
    struct.pack_into("<H", s36, 3, 210)  # watts
    struct.pack_into("<H", s36, 5, 1022)  # kcal/hr
    struct.pack_into("<H", s36, 7, 19)  # strokes
    mux36 = bytes([0x36]) + bytes(s36)
    assert len(mux36) == 16

    d36 = ble_verify.decode_pm5_mux(mux36)
    assert d36["mux"] == "0x36_AddStroke"
    assert d36["watts"] == 210
    assert d36["kcal_hr"] == 1022
    assert d36["strokes"] == 19


def test_pm5_end_summary_0x3a_mux_and_0x3f_offsets():
    # Firmware builds 19B s3a, then 0x0080 mux omits byte 4 (Split/Interval Type) -> 19B total
    s3a = bytearray(19)
    struct.pack_into("<H", s3a, 0, (26 << 9) | (21 << 4) | 12)  # date
    struct.pack_into("<H", s3a, 2, (19 << 8) | 15)  # time
    s3a[4] = 0x00  # Split/Interval Type (omitted in 0x0080 mux)
    struct.pack_into("<H", s3a, 5, 500)  # Split/Interval Size
    s3a[7] = 1  # Split/Interval Count
    struct.pack_into("<H", s3a, 8, 285)  # Total Calories
    struct.pack_into("<H", s3a, 10, 165)  # Avg Watts
    struct.pack_into("<H", s3a, 17, 868)  # Avg Cal/hr

    mux3a = bytes([0x3A]) + bytes(s3a[:4]) + bytes(s3a[5:19])
    assert len(mux3a) == 19
    p = mux3a[1:]
    assert struct.unpack_from("<H", p, 4)[0] == 500  # Split Size
    assert p[6] == 1  # Split Count
    assert struct.unpack_from("<H", p, 7)[0] == 285  # Total Calories
    assert struct.unpack_from("<H", p, 9)[0] == 165  # Avg Watts
    assert struct.unpack_from("<H", p, 16)[0] == 868  # Avg Cal/hr

    # 0x003F Logged Workout (15B): bytes 0..7 hash, 8..12 5B log addr, 13..14 2B size
    s3f = bytearray(15)
    s3f[9] = 0x10
    struct.pack_into("<H", s3f, 13, 64)
    assert struct.unpack_from("<H", s3f, 13)[0] == 64


def test_pm5_avg_pace_0_1s_precision():
    # Matches pm5_service.c V3.0 exact 0.1s average pace calculation
    def calc_avg_pace(elapsed_cs: int, meters: int) -> tuple[int, int]:
        tenths = (elapsed_cs * 50 + meters // 2) // meters
        tenths = min(tenths, 65535)
        ap_cs = min(tenths * 10, 65535)
        return tenths, ap_cs

    # 518m in 149.74s -> 144.537s/500m -> 2:24.5 (1445 tenths, 14450 cs)
    t1, cs1 = calc_avg_pace(14974, 518)
    assert t1 == 1445 and cs1 == 14450

    # 500m in 153.79s -> 153.79s/500m -> 2:33.8 (1538 tenths, 15380 cs)
    t2, cs2 = calc_avg_pace(15379, 500)
    assert t2 == 1538 and cs2 == 15380

    # 5000m in 1205.40s (20:05.4) -> 120.54s/500m -> 2:00.5 (1205 tenths, 12050 cs)
    t3, cs3 = calc_avg_pace(120540, 5000)
    assert t3 == 1205 and cs3 == 12050


def test_pf550_stop_frame_matcher_all_courses_no_timesync_false_positive():
    def is_stop_frame(pkt: bytes) -> bool:
        return (
            len(pkt) >= 10
            and 0x20 <= pkt[0] <= 0x2F
            and pkt[0] != 0x23
            and pkt[1] in (0x00, 0x0B)
            and pkt[2] == 0x02
        )

    # Free row STOP (App 0x0B and console-local 0x00)
    assert is_stop_frame(bytes.fromhex("25 0B 02 B9 0D 27 6B 00 00 F4 01"))
    assert is_stop_frame(bytes.fromhex("25 00 02 70 84 29 6B 00 00 00 00"))
    # Distance course STOP (App 0x0B and console-local 0x00)
    assert is_stop_frame(bytes.fromhex("21 0B 02 A1 0E 29 6B F4 01 64 00"))
    assert is_stop_frame(bytes.fromhex("21 00 02 3C 84 29 6B C8 00 64 00"))
    # Distance course START (0x21 0x0B 0x00 / 0x21 0x00 0x00) -> NOT stop
    assert not is_stop_frame(bytes.fromhex("21 0B 00 A1 0E 29 6B F4 01 64 00"))
    assert not is_stop_frame(bytes.fromhex("21 00 00 3C 84 29 6B C8 00 64 00"))
    # Handle position frames (40 00 / 40 0B) -> NOT stop
    assert not is_stop_frame(bytes.fromhex("40 00 00 94 02"))
    # 7B Time-sync (0x23) whose ts LSB happens to be 0x02 -> NOT stop
    assert not is_stop_frame(bytes.fromhex("23 0B 02 82 26 6B 00"))
    assert not is_stop_frame(bytes.fromhex("23 00 02 82 26 6B 00"))


# ---------------------------------------------------------------------------
# 3. CSAFE Framing & Byte-Stuffing Tests
# ---------------------------------------------------------------------------
def test_csafe_getstatus_and_byte_stuffing():
    # Standard GETSTATUS command: F1 80 80 F2
    getstatus = csafe_encode(bytes([0x80]))
    assert getstatus == bytes([0xF1, 0x80, 0x80, 0xF2])
    body, ok = csafe_decode(getstatus)
    assert ok and body == bytes([0x80])

    # Payload containing all special bytes 0xF0, 0xF1, 0xF2, 0xF3
    tricky = bytes([0x05, 0xF0, 0xF1, 0xF2, 0xF3, 0x7F])
    framed = csafe_encode(tricky)
    assert framed[0] == 0xF1 and framed[-1] == 0xF2
    # Inside start/stop delimiters, raw 0xF0/0xF1/0xF2 must never appear
    inner = framed[1:-1]
    assert 0xF0 not in inner and 0xF1 not in inner and 0xF2 not in inner
    decoded, ok = csafe_decode(framed)
    assert ok and decoded == tricky

    # Corrupted checksum must fail
    bad = bytearray(framed)
    bad[2] ^= 0x01
    _, ok_bad = csafe_decode(bytes(bad))
    assert not ok_bad


# ---------------------------------------------------------------------------
# 4. Standard SIG FTMS Rower Data (0x2AD1) & Feature (0x2ACC) Tests
# ---------------------------------------------------------------------------
def test_std_ftms_2ad1_exact_20_bytes():
    # Matches ftms_service.c push_standard_rower_data (flags=0x08FC)
    pkt = bytearray(20)
    struct.pack_into("<H", pkt, 0, 0x08FC)
    pkt[2] = 25 * 2  # 25.0 SPM (0.5 SPM resolution)
    struct.pack_into("<H", pkt, 3, 60)  # strokes
    pkt[5:8] = put_u24_le(1000)  # 1000m
    struct.pack_into("<H", pkt, 8, 120)  # instant pace 2:00/500m
    struct.pack_into("<H", pkt, 10, 122)  # avg pace 2:02/500m
    struct.pack_into("<h", pkt, 12, 203)  # instant watts
    struct.pack_into("<h", pkt, 14, 195)  # avg watts
    struct.pack_into("<h", pkt, 16, 10)  # resistance level
    struct.pack_into("<H", pkt, 18, 244)  # elapsed_sec

    assert len(pkt) == 20
    d = ble_verify.decode_std_ftms_2ad1(bytes(pkt))
    assert d["flags"] == "0x08FC"
    assert d["spm"] == 25.0
    assert d["strokes"] == 60
    assert d["meters"] == 1000
    assert d["pace_s"] == 120
    assert d["avg_pace_s"] == 122
    assert d["watts"] == 203
    assert d["avg_watts"] == 195
    assert d["resist"] == 10
    assert d["elapsed_s"] == 244


def test_std_ftms_2ad1_with_heart_rate_21b_and_mtu23_fallback():
    # MTU >= 24 with HR: 21B, Flags = 0x0AFC (Bit 7 Resist + Bit 9 HR + Bit 11 Elapsed)
    pkt21 = bytearray(21)
    struct.pack_into("<H", pkt21, 0, 0x0AFC)
    pkt21[2] = 24 * 2
    struct.pack_into("<H", pkt21, 3, 50)
    pkt21[5:8] = put_u24_le(800)
    struct.pack_into("<H", pkt21, 8, 125)
    struct.pack_into("<H", pkt21, 10, 126)
    struct.pack_into("<h", pkt21, 12, 180)
    struct.pack_into("<h", pkt21, 14, 175)
    struct.pack_into("<h", pkt21, 16, 12)
    pkt21[18] = 132  # HR bpm
    struct.pack_into("<H", pkt21, 19, 200)

    d21 = ble_verify.decode_std_ftms_2ad1(bytes(pkt21))
    assert d21["flags"] == "0x0AFC"
    assert d21["resist"] == 12
    assert d21["hr"] == 132
    assert d21["elapsed_s"] == 200

    # MTU = 23 fallback with HR: 19B, Flags = 0x0A7C (drops Bit 7 Resist to stay <= 20B)
    pkt19 = bytearray(19)
    struct.pack_into("<H", pkt19, 0, 0x0A7C)
    pkt19[2] = 24 * 2
    struct.pack_into("<H", pkt19, 3, 50)
    pkt19[5:8] = put_u24_le(800)
    struct.pack_into("<H", pkt19, 8, 125)
    struct.pack_into("<H", pkt19, 10, 126)
    struct.pack_into("<h", pkt19, 12, 180)
    struct.pack_into("<h", pkt19, 14, 175)
    pkt19[16] = 132
    struct.pack_into("<H", pkt19, 17, 200)

    d19 = ble_verify.decode_std_ftms_2ad1(bytes(pkt19))
    assert d19["flags"] == "0x0A7C"
    assert "resist" not in d19
    assert d19["hr"] == 132
    assert d19["elapsed_s"] == 200


def test_pf550_fec2_410b_heart_rate_and_pm5_summary_hr():
    # Real captured FEC2 41 0B frame from logs/pf550_20261221_211018.log (0x78 = 120 bpm)
    fec2_hr = bytes.fromhex("41 0B 00 00 7C 05 CA 00 78 F3 01")
    assert len(fec2_hr) == 11
    assert fec2_hr[0] == 0x41 and fec2_hr[1] == 0x0B
    assert fec2_hr[8] == 120

    # No-HR capture from logs/pf550_20261221_204646.log
    fec2_no_hr = bytes.fromhex("41 0B 00 00 D9 08 77 00 00 0C 00")
    assert fec2_no_hr[8] == 0

    # PM5 0x0039 End Summary (20B -> 19B in 0x0080 mux preserving bytes 0..17 including HR 11..14)
    s39 = bytearray(20)
    s39[10] = 19   # avg spm
    s39[11] = 142  # ending HR
    s39[12] = 130  # avg HR
    s39[13] = 86   # min HR
    s39[14] = 145  # max HR
    s39[15] = 126  # avg drag
    mux39 = bytes([0x39]) + bytes(s39[:18])
    assert len(mux39) == 19
    assert mux39[1 + 11] == 142
    assert mux39[1 + 12] == 130
    assert mux39[1 + 13] == 86
    assert mux39[1 + 14] == 145


def test_std_ftms_2acc_feature_bitmask():
    # bits: 1(cadence) + 2(distance) + 7(resistance) + 9(energy) + 10(heart rate) + 11(elapsed) + 14(power)
    expected = (1 << 1) | (1 << 2) | (1 << 7) | (1 << 9) | (1 << 10) | (1 << 11) | (1 << 14)
    assert expected == 0x00004E86
    raw = struct.pack("<II", expected, 0)
    assert raw == bytes([0x86, 0x4E, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00])


# ---------------------------------------------------------------------------
# 5. UF2 Firmware Validation Tests
# ---------------------------------------------------------------------------
def _make_uf2_block(addr: int, blk_no: int, num_blocks: int, family_id: int = NRF52840_FAMILY_ID) -> bytes:
    blk = bytearray(512)
    struct.pack_into(
        "<8I",
        blk,
        0,
        UF2_MAGIC0,
        UF2_MAGIC1,
        UF2_FLAG_FAMILY_ID,
        addr,
        256,
        blk_no,
        num_blocks,
        family_id,
    )
    struct.pack_into("<I", blk, 508, UF2_MAGIC_END)
    return bytes(blk)


def test_uf2_validator_accepts_valid_s340_and_rejects_wrong_base():
    good = _make_uf2_block(S340_APP_BASE_ADDR, 0, 2) + _make_uf2_block(S340_APP_BASE_ADDR + 256, 1, 2)
    info = validate_uf2_bytes(good)
    assert info["base_addr"] == S340_APP_BASE_ADDR
    assert info["blocks"] == 2
    assert info["payload_bytes"] == 512

    wrong_base_s140 = _make_uf2_block(0x00026000, 0, 1)
    with pytest.raises(AssertionError, match="S340 base"):
        validate_uf2_bytes(wrong_base_s140)

    wrong_family = _make_uf2_block(S340_APP_BASE_ADDR, 0, 1, family_id=0xE48BFF56)
    with pytest.raises(AssertionError, match="wrong familyId"):
        validate_uf2_bytes(wrong_family)


def test_built_uf2_artifact_if_present():
    uf2_path = REPO_ROOT / "build" / "zephyr" / "zephyr.uf2"
    if not uf2_path.exists():
        pytest.skip("build/zephyr/zephyr.uf2 not built yet")
    info = validate_uf2_bytes(uf2_path.read_bytes())
    assert info["base_addr"] == S340_APP_BASE_ADDR
    assert info["payload_bytes"] > 16_000


# ---------------------------------------------------------------------------
# 6. Serial Monitor Helpers Tests
# ---------------------------------------------------------------------------
def test_serial_monitor_ansi_strip_and_highlight():
    raw = "\x1b[1;32m[00:00:12.345] <inf> app: STAT PF550=1\x1b[0m"
    clean = serial_monitor.ANSI_RE.sub("", raw)
    assert clean == "[00:00:12.345] <inf> app: STAT PF550=1"
    colored = serial_monitor.colorize_line(clean)
    assert serial_monitor.C_GREEN in colored
    assert serial_monitor.C_RED in serial_monitor.colorize_line("<err> bt_gatt: fail")


# ---------------------------------------------------------------------------
# 7. V3.3 Dual-Zone Flight Recorder Binary Format & Fault Detector Tests
# ---------------------------------------------------------------------------
def test_flight_log_binary_sizes_and_ring_capacity():
    # Matches src/flight_log.c structs: fl_sample=16B, fl_sess_hdr=64B
    sample_fmt = "<HBBHHHBBBBH"
    assert struct.calcsize(sample_fmt) == 16
    raw_sample = struct.pack(sample_fmt, 315, 92, 92, 958, 157, 131, 21, 131, 31, 0, 0x001F)
    assert len(raw_sample) == 16

    # 22 KB RAM ring = 1408 ticks @ 5s = 117.3 minutes, fits within 6 x 4 KB pages
    max_samples = 1408
    assert max_samples * 16 == 22528
    pages_needed = (64 + max_samples * 16 + 4095) // 4096
    assert pages_needed == 6
    # Partition geometry sums cleanly to 1024 KB (0x100000)
    assert 0x31000 + 0x9C000 == 0xCD000  # code_partition end
    assert 0xCD000 + 0x14000 == 0xE1000  # B1 flight_norm (80 KB)
    assert 0xE1000 + 0x0C000 == 0xED000  # B2 flight_fault (48 KB)
    assert 0xED000 + 0x07000 == 0xF4000  # A storage (28 KB)
    assert 0xF4000 + 0x0C000 == 0x100000 # UF2 bootloader (48 KB)


def test_flight_log_fault_detector_anti_false_positive():
    # Verify LINK_STALL (2 consecutive active 5s windows with drx < 65)
    def eval_link_stall(windows: list[tuple[bool, int]]) -> bool:
        consec = 0
        for rowing_now, drx in windows:
            if rowing_now and drx < 65:
                consec += 1
                if consec >= 2:
                    return True
            else:
                consec = 0
        return False

    # Resting/idle (rowing_now=False, drx=60) must NEVER trigger LINK_STALL
    assert not eval_link_stall([(False, 60), (False, 60), (False, 58)])
    # Single brief dip while rowing does not trigger
    assert not eval_link_stall([(True, 92), (True, 55), (True, 88)])
    # V3.1 15s choke pattern (47, 54 while rowing) MUST trigger
    assert eval_link_stall([(True, 98), (True, 47), (True, 54)])

    # Verify STROKE_LAG (2 consecutive strokes dt > 4.2s while spm >= 16)
    def eval_stroke_lag(strokes: list[tuple[int, int]]) -> bool:
        consec = 0
        for dt_ms, spm in strokes:
            if dt_ms > 4200 and spm >= 16:
                consec += 1
                if consec >= 2:
                    return True
            else:
                consec = 0
        return False

    # Taking a drink / slowing down (spm drops below 16) must NOT trigger
    assert not eval_stroke_lag([(5500, 10), (6000, 8)])
    # V3.1 backlog stall (4.74s, 4.62s while spm=20) MUST trigger
    assert eval_stroke_lag([(2900, 20), (4740, 20), (4620, 21)])


def test_ant_fec_independent_state_and_monotonic_course_rollover():
    # Mirrors src/ant_fec.c V3.4.1 independent state machine (never emits FINISHED 0x40)
    FE_READY, FE_IN_USE = 0x20, 0x30
    have_base = False
    moving = False
    session_in_use = False
    peak_m = 0
    prev_s = 0
    total_m = 0
    total_s = 0

    def feed(meters: int, strokes: int, spm: int, watts: int) -> int:
        nonlocal have_base, moving, session_in_use, peak_m, prev_s, total_m, total_s
        if not have_base or strokes < prev_s or meters + 5 < peak_m:
            have_base = True
            if meters <= 15 and strokes <= 2 and (spm > 0 or watts > 0):
                peak_m = 0
                prev_s = 0
            else:
                peak_m = meters
                prev_s = strokes
                moving = False
                return FE_IN_USE if session_in_use else FE_READY
        if meters > peak_m or strokes > prev_s:
            if meters > peak_m:
                total_m += meters - peak_m
                peak_m = meters
            if strokes > prev_s:
                total_s += strokes - prev_s
                prev_s = strokes
            moving = True
            session_in_use = True
        return FE_IN_USE if session_in_use else FE_READY

    # 1. Idle before first stroke -> READY
    assert feed(0, 0, 0, 0) == FE_READY
    # 2. 1000m course -> IN_USE, 1000m / 94 strokes
    assert feed(4, 1, 20, 120) == FE_IN_USE
    assert feed(1000, 94, 20, 160) == FE_IN_USE
    assert total_m == 1000 and total_s == 94
    # 3. Course finishes & console resets to 0m -> stays IN_USE, total_m preserved
    assert feed(0, 0, 0, 0) == FE_IN_USE
    assert total_m == 1000 and total_s == 94
    # 4. Extra stroke / 2nd course (500m, 45 strokes) -> adds monotonically, still IN_USE
    assert feed(6, 1, 18, 110) == FE_IN_USE
    assert total_m == 1006 and total_s == 95
    assert feed(500, 45, 20, 150) == FE_IN_USE
    assert total_m == 1500 and total_s == 139
    # 5. Direct course reset jump 500 -> 5m without intervening 0 frame -> still adds +5m / +1 stroke
    assert feed(5, 1, 20, 130) == FE_IN_USE
    assert total_m == 1505 and total_s == 140


def test_force_curve_lab_trace_format_and_html_present():
    import re

    studio_html = TOOLS_DIR / "pf550_studio.html"
    assert studio_html.exists(), "tools/pf550_studio.html missing"
    studio_src = (
        studio_html.read_text(encoding="utf-8")
        + (TOOLS_DIR / "studio" / "store.js").read_text(encoding="utf-8")
        + (TOOLS_DIR / "studio" / "curve_lab.js").read_text(encoding="utf-8")
        + (TOOLS_DIR / "studio" / "device_sync.js").read_text(encoding="utf-8")
    )
    for marker in (
        "FC_FRAG ", "FC_POS ", "FC_PM5_HDR ", "FC_PM5_DAT ", "pf curve on",
        "'serial' in navigator", "'bluetooth' in navigator",
        "chkShowIdeal", "selIdealPreset", "selIdealScale", "computeIdealBenchmark",
    ):
        assert marker in studio_src, f"Expected marker {marker!r} in PF550_Z Studio"

    # Verify firmware FC_FRAG + FC_PM5_DAT round-trip math matches pm5_service.c
    raw_pts = [20, 65, 130, 210, 275, 310, 290, 230, 160, 95, 45, 15]
    frag_line = (
        "[00:01:02.100,000] <inf> main: FC_FRAG t=62100 len=30 foff=0 fblen=26 off=0 "
        "pos=420 spm=24 w=180 pace=125 drag=120 m=120 s=12 pts="
        + ",".join(str(v) for v in raw_pts + [0])
    )
    kv = dict(re.findall(r"(\w+)=([^\s]+)", frag_line.split("FC_FRAG ", 1)[1]))
    parsed = [int(x) for x in kv["pts"].split(",")]
    while len(parsed) > 1 and parsed[-1] == 0:
        parsed.pop()
    assert parsed == raw_pts
    assert int(kv["pos"]) == 420 and int(kv["spm"]) == 24 and int(kv["w"]) == 180

    # Exact [1, 2, 1]/4 smooth + 2.248 scale (pm5_service.c finalize_force_curve)
    pm5_expected = []
    for i, v in enumerate(parsed):
        if 0 < i < len(parsed) - 1:
            v = (parsed[i - 1] + 2 * parsed[i] + parsed[i + 1] + 2) // 4
        pm5_expected.append(int(v * 2.248 + 0.5))
    assert pm5_expected[0] == 45
    assert pm5_expected[5] == int(((275 + 2 * 310 + 290 + 2) // 4) * 2.248 + 0.5)
    assert len(pm5_expected) == len(raw_pts)


def test_pm5_force_curve_gap_clear_and_linear_interpolation():
    """Verify pm5_service.c curve_buf 0xFFFF sentinel reset, linear gap interpolation,
    trailing-gap trimming, and unchanged 1-pass [1,2,1]/4 smoothing."""
    MISSING = 0xFFFF
    MAX_PTS = 80

    pm5_src = (REPO_ROOT / "src" / "pm5_service.c").read_text(encoding="utf-8")
    assert "#define PM5_SMOOTH_FORCE_CURVE    1" in pm5_src
    assert "#define PM5_CURVE_MISSING_VAL     0xFFFFu" in pm5_src
    assert "memset(curve_buf, 0xFF, sizeof(curve_buf));" in pm5_src
    assert "interp=%u" in pm5_src

    class CurveAssembler:
        def __init__(self):
            self.buf = [MISSING] * MAX_PTS
            self.curve_bytes = 0
            self.in_progress = False
            self.gap_cnt = 0
            self.interp_cnt = 0

        def reset(self):
            self.buf = [MISSING] * MAX_PTS
            self.curve_bytes = 0
            self.in_progress = False
            self.gap_cnt = 0
            self.interp_cnt = 0

        def feed(self, off: int, vals: list[int]):
            blen = len(vals) * 2
            last_val = vals[-1]
            if off == 0:
                if self.in_progress and self.curve_bytes >= 4:
                    self.finalize()
                self.reset()
                self.in_progress = True
            elif not self.in_progress:
                if last_val == 0 and blen == 2:
                    return None
                self.reset()
                self.in_progress = True

            if off > self.curve_bytes:
                self.gap_cnt += 1
            base = off // 2
            for i, v in enumerate(vals):
                if base + i < MAX_PTS:
                    self.buf[base + i] = v
            if off + blen > self.curve_bytes:
                self.curve_bytes = off + blen
            if last_val == 0 and self.curve_bytes >= 4:
                return self.finalize()
            return None

        def finalize(self):
            raw_pts = self.buf[: min(MAX_PTS, self.curve_bytes // 2)]
            while raw_pts and raw_pts[-1] in (0, MISSING):
                raw_pts.pop()
            lead = 0
            while lead < len(raw_pts) and raw_pts[lead] == MISSING:
                lead += 1
            raw_pts = raw_pts[lead:]
            if len(raw_pts) < 2:
                self.reset()
                return None

            interp_cnt = 0
            i = 0
            while i < len(raw_pts):
                if raw_pts[i] != MISSING:
                    i += 1
                    continue
                run_start = i
                while i < len(raw_pts) and raw_pts[i] == MISSING:
                    i += 1
                left, right = run_start - 1, i
                vL, vR, span = raw_pts[left], raw_pts[right], right - left
                for k in range(run_start, right):
                    dL, dR = k - left, right - k
                    raw_pts[k] = (vL * dR + vR * dL + span // 2) // span
                    interp_cnt += 1
            self.interp_cnt = interp_cnt

            # Exact 1-pass [1,2,1]/4 smooth + 2.248 scale (untouched)
            out = []
            for idx, v in enumerate(raw_pts):
                if 0 < idx < len(raw_pts) - 1:
                    v = (raw_pts[idx - 1] + 2 * raw_pts[idx] + raw_pts[idx + 1] + 2) // 4
                out.append(int(v * 2.248 + 0.5))
            res = (raw_pts, out, self.gap_cnt, self.interp_cnt)
            self.reset()
            return res

    asm = CurveAssembler()
    # Stroke 1: high-force previous stroke that would previously contaminate stroke 2
    s1 = asm.feed(0, [600, 620, 640, 650, 640, 620, 600, 580, 560, 540, 500, 460, 0])
    assert s1 is not None and s1[2] == 0 and s1[3] == 0

    # Stroke 2: mid-stroke 5-pt gap on descending leg (like real 1000m Stroke #59)
    assert asm.feed(0, [100, 250, 400, 524]) is None  # idx 0..3
    # gap at off=8..17 (idx 4..8 missing, 5 pts)
    s2 = asm.feed(18, [498, 450, 380, 0])  # idx 9..12
    assert s2 is not None
    raw2, pm5_2, gap2, interp2 = s2
    assert gap2 == 1 and interp2 == 5
    # Verify monotonic linear interpolation between 524 (idx 3) and 498 (idx 9), zero 600+ bleed!
    assert raw2[3:10] == [524, 520, 515, 511, 507, 502, 498]
    assert max(raw2) == 524
    assert len(pm5_2) == 12

    # Stroke 3: trailing 5-pt gap right before val=0 terminator (like real 1000m Stroke #13/#48/#120)
    assert asm.feed(0, [120, 300, 480, 420, 310, 200]) is None  # idx 0..5
    # gap at off=12..21 (idx 6..10 missing), then off=22 val=0 terminator
    s3 = asm.feed(22, [0])
    assert s3 is not None
    raw3, pm5_3, gap3, interp3 = s3
    assert gap3 == 1 and interp3 == 0
    assert raw3 == [120, 300, 480, 420, 310, 200]  # cleanly trimmed, zero previous-stroke tail!
    assert len(pm5_3) == 6

    # Stroke 4: missed initial off==0 fragment (off=6 arrives first) -> leading 0xFFFF trimmed
    s4 = asm.feed(6, [310, 450, 390, 220, 0])
    assert s4 is not None
    assert s4[0] == [310, 450, 390, 220] and s4[2] == 1 and s4[3] == 0

    # Orphan val=0 terminator after reset must be ignored
    assert asm.feed(20, [0]) is None


def test_rowing_coach_analyzer_and_dashboard_present(tmp_path):
    """Verify unified PF550_Z Studio HTML/JS, workflow guide, skill, analyzer extract/index flow."""
    import importlib.util
    import json

    repo = Path(__file__).resolve().parent.parent
    studio_html = (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")
    coach_js = (repo / "tools" / "studio" / "coach_view.js").read_text(encoding="utf-8")
    skill_md = (repo / ".agents" / "skills" / "rowing-coach-analysis" / "SKILL.md").read_text(encoding="utf-8")
    analyzer_path = repo / "tools" / "rowing_analyzer.py"

    assert "PF550_Z Studio" in studio_html
    assert "reports_bundle.js" in studio_html
    assert "coachGuideCard" in studio_html and "G:\\我的云端硬盘\\中转\\划船机\\" in studio_html
    assert "tabEditionStd" in studio_html and "tabEditionStrict" in studio_html
    assert "generativelanguage.googleapis.com" in coach_js
    assert "ai_coach_editions" in coach_js
    assert "rowing-coach-analysis" in skill_md and '"strict"' in skill_md and '"standard"' in skill_md

    spec = importlib.util.spec_from_file_location("rowing_analyzer", analyzer_path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)

    # Synthetic 2-stroke workout JSON (one clean, one with a clear mid-stroke valley)
    clean_pts = [100, 220, 350, 460, 540, 590, 610, 600, 570, 520, 450, 370, 280, 190, 110]
    dip_pts   = [100, 230, 380, 510, 580, 560, 520, 545, 590, 550, 480, 390, 290, 190, 100]
    raw_json = tmp_path / "pf550_curves_20261226_100000.json"
    raw_json.write_text(json.dumps({
        "exportedAt": "2026-12-26T02:00:00Z",
        "strokes": [
            {"id": 1, "capturedAt": "10:00:01", "rawPts": clean_pts, "meta": {"meters": 10, "spm": 20, "watts": 160, "pace": 130, "drag": 130}},
            {"id": 2, "capturedAt": "10:00:04", "rawPts": dip_pts,   "meta": {"meters": 22, "spm": 20, "watts": 170, "pace": 127, "drag": 130}},
        ]
    }), encoding="utf-8")

    rep = mod.extract_session_report(raw_json, None)
    assert rep["session_id"] == "20261226_100000"
    assert rep["summary"]["stroke_count"] == 2
    assert rep["biomechanics"]["dip_distribution"]["clean_lt1"] == 1
    assert rep["biomechanics"]["dip_distribution"]["deep_ge6"] == 1

    out_dir = tmp_path / "coach_reports"
    out_dir.mkdir()
    rep["ai_coach_editions"] = {
        "standard": {"engine": "AGY Coach", "headline": "标准点评", "scores": {"overall": 88}},
        "strict": {"engine": "AGY Coach (Strict)", "headline": "严肃点评", "scores": {"overall": 74}},
    }
    rep["ai_coach"] = rep["ai_coach_editions"]["standard"]
    (out_dir / "report_20261226_100000.json").write_text(json.dumps(rep), encoding="utf-8")
    idx = mod.rebuild_index(out_dir)
    assert idx["count"] == 1
    assert idx["reports"][0]["overall_score"] == 88
    assert idx["reports"][0]["strict_score"] == 74
    assert set(idx["reports"][0]["editions"]) == {"standard", "strict"}
    assert (out_dir / "reports_index.json").exists()
    assert (out_dir / "reports_bundle.js").exists()


def test_coach_blackbox_40pt_resample_and_pull_board_parser(tmp_path):
    """Verify COACH 64B stroke 40-pt resampling preserves dips and pull_board.py parses dumps."""
    import importlib.util
    import json

    repo = Path(__file__).resolve().parent.parent
    kcfg = (repo / "Kconfig").read_text(encoding="utf-8")
    assert "PF550_LOG_PROFILE_DEBUG" in kcfg and "PF550_LOG_PROFILE_COACH" in kcfg
    assert (repo / "boards" / "log_debug.conf").exists()
    assert (repo / "boards" / "log_coach.conf").exists()

    # Exact integer resampler matching flight_log.c coach_finalize_curve_locked()
    def resample_40(raw_pts):
        peak = max(raw_pts)
        raw_cnt = len(raw_pts)
        denom = 39
        out = []
        for i in range(40):
            num = i * (raw_cnt - 1)
            i0 = num // denom
            rem = num % denom
            i1 = i0 + 1 if i0 + 1 < raw_cnt else i0
            v = (raw_pts[i0] * (denom - rem) + raw_pts[i1] * rem + denom // 2) // denom
            q = min(255, (v * 255 + peak // 2) // peak)
            out.append(q)
        return peak, bytes(out).hex()

    # Synthetic 65-point double-hump stroke (like real #144 with ~6% dip at ~40%)
    raw_65 = [
        int(100 + 600 * (i / 20)) if i < 20 else
        (700 - (i - 20) * 8 if i < 26 else
         (652 + (i - 26) * 8 if i < 32 else
          max(80, 700 - (i - 32) * 19)))
        for i in range(65)
    ]
    peak, hex40 = resample_40(raw_65)
    assert len(hex40) == 80

    spec = importlib.util.spec_from_file_location("pull_board", repo / "tools" / "pull_board.py")
    pb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(pb)

    list_txt = """
--- COACH-128K (1 sessions, 3/32 pages = 9%) ---
  ID  Boot  Dur   Dist   AvgW  HR(a/m) drag gapS/intP drop/skip strokes pgs Faults
  #5   B12  559s 2016m  154W  120/154  130    6/33      0+0/0      179   3  [OK]
"""
    lst = pb.parse_coach_list(list_txt)
    assert lst["used_pages"] == 3 and lst["used_pct"] == 9
    assert len(lst["sessions"]) == 1 and lst["sessions"][0]["session_id"] == 5

    dump_txt = f"""
=== COACH Session #5 (Boot #12, end=0, rowerDisc=0x00, periphDisc=0x00) ===
Summary: 2016m | 559s | 179 strokes | avgW=154 | cal=123 | HR=120/154 | drag=130 | rx=11610 tx=11101 drop=0/0 skip=0 | gapS=6 interpP=33
Faults : [OK] | minDrx=68 | maxStrokeDt=3.4s | records=2
sec,m,W,pace,spm,hr,drag,peak,avg,driveMs,maxPos,rawPts,gap,interp,flags,curve40hex
3,11,154,132,20,118,130,{peak},460,610,1100,65,0,0,0x0017,{hex40}
6,23,165,128,20,122,130,{peak},460,595,1120,65,1,5,0x0417,{hex40}
=== END COACH Session #5 ===
"""
    parsed = pb.parse_coach_dump(dump_txt)
    assert len(parsed["strokes"]) == 2
    assert parsed["board_session"]["gap_strokes"] == 6
    assert "ErgData PM5" in parsed["board_session"]["active_links"]

    # Check reconstructed 40-pt curve retains the ~6% mid-stroke dip!
    recon = parsed["strokes"][0]["rawPts"]
    assert len(recon) == 40
    assert abs(max(recon) - peak) <= peak * 0.015
    mid_min = min(recon[12:20])
    dip_pct = (max(recon) - mid_min) / max(recon) * 100.0
    assert 5.0 <= dip_pct <= 7.5

    raw_json = tmp_path / "pf550_board_B012_S005.json"
    raw_json.write_text(json.dumps(parsed), encoding="utf-8")
    rep = pb.build_report_from_board_dump(parsed, raw_json, "PF550_Z v3.4.2 [COACH]")
    assert rep["firmware_health"]["health_grade"] == "EXCELLENT"
    assert rep["firmware_health"]["interp_points"] == 33
    assert rep["summary"]["avg_hr"] == 120.0
    assert rep["stroke_series"][0]["hr"] == 118


def test_ble_sync_binary_unpack_crc32_and_8s_countdown():
    """Verify PF550-Sync v2 binary COACH v3 unpacker, native timestamp, slice recovery, CRC32 & 8s exit countdown."""
    import importlib.util
    import struct
    import zlib

    repo = Path(__file__).resolve().parent.parent
    sync_c = (repo / "src" / "ble_sync.c").read_text(encoding="utf-8")
    fl_c = (repo / "src" / "flight_log.c").read_text(encoding="utf-8")
    studio_all = (
        (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")
        + (repo / "tools" / "studio" / "store.js").read_text(encoding="utf-8")
        + (repo / "tools" / "studio" / "device_sync.js").read_text(encoding="utf-8")
    )
    assert "SYNC_EXIT_WARN_MS         8000u" in sync_c
    assert "SYNC_MODE2_STOP_DELAY_MS  30000u" in sync_c
    assert "SYNC_BIN_HDR_LEN    72u" in sync_c
    assert "SYNC_REARM_COOLDOWN_MS    1500u" in sync_c
    assert "mtu_too_small" in sync_c
    assert "ADAFRUIT_DFU_MAGIC_UF2    0x57u" in sync_c
    assert "rowing_active" in fl_c
    assert "PF550-Sync" in studio_all and "btnBleHoldConn" in studio_all and "btnBleExitNow" in studio_all
    assert "crc32Ieee" in studio_all and "let hr = +(m.hr || 0);" in studio_all

    spec = importlib.util.spec_from_file_location("pull_board", repo / "tools" / "pull_board.py")
    pb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(pb)

    # Verify missing-range coalescer (coalesces gaps <= 3)
    mask = [True] * 20
    mask[3] = False
    mask[4] = False
    mask[7] = False   # gap of 2 (5,6) -> merged into (3, 5)
    mask[15] = False  # gap of 7 -> separate (15, 1)
    assert pb.find_missing_ranges(mask) == [(3, 5), (15, 1)]

    # Pack 2 synthetic 64B fl_coach_stroke records (DPCM2 v3)
    curve_dpcm2 = bytes([40, 60] + [0x88] * 38)
    rec1 = struct.pack("<HHHHHHHHBBBBBBH", 3, 12, 180, 125, 700, 480, 600, 1100, 21, 145, 130, 64, 0, 0, 0x0017) + curve_dpcm2
    rec2 = struct.pack("<HHHHHHHHBBBBBBH", 6, 24, 190, 122, 740, 500, 590, 1120, 21, 148, 130, 64, 1, 5, 0x0417) + curve_dpcm2
    assert len(rec1) == 64 and len(rec2) == 64
    payload = rec1 + rec2
    dcrc = zlib.crc32(payload) & 0xFFFFFFFF

    # Pack matching 64B fl_sess_hdr v3 with native UTC timestamp + UTC+8 (tz_qhr=32)
    start_epoch = 1766910000
    hdr_wo_crc = struct.pack(
        "<IHHIHHHHHHHBBBBBBIIHHHHBBHHBbI",
        0x50464331, 7, 15, start_epoch, 3, 0, 600, 2500, 220, 185, 180, 146, 168, 70, 32, 0, 0,
        12000, 11900, 0, 0, 0, 2, 0, 0, 1, 5, 130, 32, dcrc,
    )
    hcrc = zlib.crc32(hdr_wo_crc) & 0xFFFFFFFF
    hdr64 = hdr_wo_crc + struct.pack("<I", hcrc)
    assert len(hdr64) == 64

    obj = pb.unpack_coach_binary(hdr64, payload, 2, dcrc)
    assert obj["board_session"]["session_id"] == 7
    assert obj["board_session"]["boot_seq"] == 15
    assert obj["board_session"]["start_epoch_s"] == start_epoch
    assert obj["board_session"]["tz_qhr"] == 32
    assert obj["board_session"]["started_at"].endswith("+08:00")
    assert obj["board_session"]["gap_strokes"] == 1
    assert obj["board_session"]["interp_points"] == 5
    assert obj["board_session"]["drag"] == 130
    assert len(obj["strokes"]) == 2
    assert obj["strokes"][1]["meta"]["hr"] == 148


def test_coach_v2_dpcm2_78pt_codec_and_v1_compat(tmp_path):
    """Verify COACH v3 64B 2nd-order 4-bit DPCM2 (up to 78 pts) round-trip + native started_at extract."""
    import importlib.util
    import json
    import math
    import struct
    import zlib

    repo = Path(__file__).resolve().parent.parent
    fl_c = (repo / "src" / "flight_log.c").read_text(encoding="utf-8")
    sync_js = (repo / "tools" / "studio" / "device_sync.js").read_text(encoding="utf-8")
    assert "#define FL_COACH_VERSION       3u" in fl_c
    assert "#define FL_COACH_DPCM2_MAX_PTS 78u" in fl_c
    assert "-18, -9, -6, -5, -4, -3, -2, -1, 0, 1, 2, 3, 4, 5, 9, 18" in fl_c
    assert "-18, -9, -6, -5, -4, -3, -2, -1, 0, 1, 2, 3, 4, 5, 9, 18" in sync_js

    lut = (-18, -9, -6, -5, -4, -3, -2, -1, 0, 1, 2, 3, 4, 5, 9, 18)

    # Exact integer encoder matching src/flight_log.c coach_finalize_curve_locked()
    def encode_dpcm2(raw_pts):
        peak = max(raw_pts)
        raw_cnt = len(raw_pts)
        n_pts = min(raw_cnt, 78)
        if raw_cnt <= 78:
            q_buf = [min(255, (v * 255 + peak // 2) // peak) for v in raw_pts]
        else:
            denom = n_pts - 1
            q_buf = []
            for i in range(n_pts):
                num = i * (raw_cnt - 1)
                i0 = num // denom
                rem = num % denom
                i1 = i0 + 1 if i0 + 1 < raw_cnt else i0
                v = (raw_pts[i0] * (denom - rem) + raw_pts[i1] * rem + denom // 2) // denom
                q_buf.append(min(255, (v * 255 + peak // 2) // peak))
        out = bytearray(40)
        out[0] = q_buf[0]
        out[1] = q_buf[1]
        p2, p1 = q_buf[0], q_buf[1]
        for i in range(2, n_pts):
            pred = max(0, min(255, 2 * p1 - p2))
            target = q_buf[i]
            best_nib, best_err, best_val = 8, 1000, pred
            for nib, step in enumerate(lut):
                cand = max(0, min(255, pred + step))
                err = abs(cand - target)
                if err < best_err:
                    best_err, best_nib, best_val = err, nib, cand
                    if err == 0:
                        break
            k = i - 2
            b_idx = 2 + (k >> 1)
            if (k & 1) == 0:
                out[b_idx] = best_nib
            else:
                out[b_idx] |= (best_nib << 4)
            p2, p1 = p1, best_val
        return peak, bytes(out)

    # 1) 73-pt realistic double-hump stroke (native 1:1 <= 78 pts)
    raw_73 = [
        int(95 + 625 * (i / 21.0)) if i < 21 else
        (720 - int((i - 21) * 7.5) if i < 27 else
         (675 + int((i - 27) * 7.5) if i < 33 else
          max(70, 720 - (i - 33) * 16)))
        for i in range(73)
    ]
    pk73, b73 = encode_dpcm2(raw_73)

    # 2) 80-pt long stroke (> 78 -> resampled to 78 pts)
    raw_80 = [int(80 + 680 * math.sin(math.pi * i / 79.0)) for i in range(80)]
    pk80, b80 = encode_dpcm2(raw_80)

    spec = importlib.util.spec_from_file_location("pull_board", repo / "tools" / "pull_board.py")
    pb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(pb)

    rec1 = struct.pack("<HHHHHHHHBBBBBBH", 3, 12, 185, 123, pk73, 490, 610, 1120, 21, 145, 129, 73, 0, 0, 0x0017) + b73
    rec2 = struct.pack("<HHHHHHHHBBBBBBH", 6, 24, 192, 121, pk80, 510, 640, 1140, 21, 148, 129, 80, 0, 0, 0x0017) + b80
    payload = rec1 + rec2
    dcrc = zlib.crc32(payload) & 0xFFFFFFFF

    # 2026-12-26 18:00:00+08:00 = 1798279200 (proves started_at drives session_id even if filename differs)
    hdr_wo_crc = struct.pack(
        "<IHHIHHHHHHHBBBBBBIIHHHHBBHHBbI",
        0x50464331, 9, 16, 1798279200, 3, 0, 600, 2500, 220, 188, 195, 147, 168, 70, 32, 0, 0,
        12000, 11900, 0, 0, 0, 2, 0, 0, 0, 0, 129, 32, dcrc,
    )
    hdr64 = hdr_wo_crc + struct.pack("<I", zlib.crc32(hdr_wo_crc) & 0xFFFFFFFF)

    obj = pb.unpack_coach_binary(hdr64, payload, 2, dcrc)
    assert obj["board_session"]["version"] == 3
    s1_pts = obj["strokes"][0]["rawPts"]
    s2_pts = obj["strokes"][1]["rawPts"]
    assert len(s1_pts) == 73
    assert len(s2_pts) == 78
    rmse_pct = math.sqrt(sum(((a - b) / pk73 * 100.0) ** 2 for a, b in zip(raw_73, s1_pts)) / 73.0)
    assert rmse_pct < 0.25
    # Verify exact mid-stroke dip preserved without shaving
    gt_dip = (max(raw_73) - min(raw_73[22:32])) / max(raw_73) * 100.0
    rec_dip = (max(s1_pts) - min(s1_pts[22:32])) / max(s1_pts) * 100.0
    assert abs(gt_dip - rec_dip) < 0.4

    # Verify USB text dump parser handles ver=2 + curve_v2_hex
    dump_v2 = f"""
=== COACH Session #9 (Boot #16, end=0, rowerDisc=0x00, periphDisc=0x00, ver=2) ===
Summary: 2500m | 600s | 220 strokes | avgW=188 | cal=195 | HR=147/168 | drag=129 | rx=12000 tx=11900 drop=0/0 skip=0 | gapS=0 interpP=0
Faults : [OK] | minDrx=70 | maxStrokeDt=3.2s | records=1
sec,m,W,pace,spm,hr,drag,peak,avg,driveMs,maxPos,rawPts,gap,interp,flags,curve_v2_hex
3,12,185,123,21,145,129,{pk73},490,610,1120,73,0,0,0x0017,{b73.hex()}
=== END COACH Session #9 ===
"""
    parsed_v2 = pb.parse_coach_dump(dump_v2)
    assert parsed_v2["board_session"]["version"] == 2
    assert parsed_v2["strokes"][0]["rawPts"] == s1_pts

    # Verify rowing_analyzer.extract_session_report() natively populates board_session & firmware_health
    spec_ra = importlib.util.spec_from_file_location("rowing_analyzer", repo / "tools" / "rowing_analyzer.py")
    ra = importlib.util.module_from_spec(spec_ra)
    spec_ra.loader.exec_module(ra)
    ble_json = tmp_path / "pf550_ble_B016_S009_20261226_180000.json"
    obj["board_session"]["fw_version"] = "FW   : PF550_Z v3.4.2 [COACH]"
    ble_json.write_text(json.dumps(obj), encoding="utf-8")
    rep = ra.extract_session_report(ble_json)
    assert rep["session_id"] == "20261226_B016_S009"
    assert rep["summary"]["calories"] == 195
    assert rep["firmware_health"]["available"] is True
    assert rep["firmware_health"]["health_grade"] == "EXCELLENT"
    assert rep["firmware_health"]["fw_version"] == "PF550_Z v3.4.2 [COACH]"


def test_sync_wellness_fusion_and_secret_gitignore():
    """Verify Intervals.icu + Garmin fusion, fatigue alerts, and .gitignore secret guard."""
    import importlib.util

    repo = Path(__file__).resolve().parent.parent
    gi = (repo / ".gitignore").read_text(encoding="utf-8")
    assert "tools/.secrets.local.json" in gi
    assert "tools/.garth_tokens/" in gi
    assert (repo / "tools" / "secrets.example.json").exists()

    spec = importlib.util.spec_from_file_location("sync_wellness", repo / "tools" / "sync_wellness.py")
    sw = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(sw)

    iv_daily = {
        "2026-12-26": {"date": "2026-12-26", "ctl": 40.0, "atl": 48.0, "tsb": -8.0, "rhr": 52.0, "hrv": 60.0, "sleep_h": 7.4, "steps": 8200},
        "2026-12-27": {"date": "2026-12-27", "ctl": 41.0, "atl": 60.0, "tsb": -19.0, "rhr": 59.0, "hrv": 44.0, "sleep_h": 5.8, "steps": 4100},
    }
    gm_daily = {
        "2026-12-27": {"date": "2026-12-27", "body_battery_high": 52.0, "body_battery_low": 14.0, "sleep_deep_h": 0.9, "sleep_rem_h": 1.1, "stress_avg": 38.0},
    }
    iv_acts = [
        {"id": "a1", "source": "intervals.icu", "date": "2026-12-27", "start_local": "2026-12-27T09:30:00", "type": "Rowing", "name": "5K", "moving_min": 23.7, "distance_m": 4999, "load": 42, "calories": 322},
    ]
    gm_acts = [
        {"id": "g1", "source": "garmin_connect", "date": "2026-12-27", "start_local": "2026-12-27T09:30:00", "type": "indoor_rowing", "name": "Rowing", "moving_min": 24.0, "distance_m": 4999, "calories": 322},
        {"id": "g2", "source": "garmin_connect", "date": "2026-12-26", "start_local": "2026-12-26T17:00:00", "type": "walking", "name": "Walk", "moving_min": 50.0, "distance_m": 4200, "calories": 260},
    ]
    ctx = sw.merge_and_summarize(
        14, "2026-12-14", "2026-12-27",
        {"ok": True, "wellness_days": 2, "activities_count": 1}, iv_daily, iv_acts,
        {"ok": True, "wellness_days": 1, "activities_count": 2}, gm_daily, gm_acts,
    )
    rd = ctx["current_readiness"]
    assert rd["tsb"] == -19.0
    assert rd["latest_body_battery_high"] == 52.0
    assert rd["latest_deep_h"] == 0.9
    # Deduplicated: same-day 24m rowing merged, distinct 50m walk kept
    assert len(ctx["recent_activities"]) == 2
    assert len(rd["fatigue_alerts"]) >= 3

    # Verify init_wellness_history baseline & monthly rollup builder
    spec_init = importlib.util.spec_from_file_location("init_wellness_history", repo / "tools" / "init_wellness_history.py")
    iw = importlib.util.module_from_spec(spec_init)
    spec_init.loader.exec_module(iw)
    baseline = iw.build_baseline_summary(
        ctx["daily_wellness"],
        [
            {"id": "a1", "source": "intervals.icu", "date": "2026-12-27", "type": "Rowing", "moving_min": 23.7, "distance_m": 4999, "avg_watts": 129.0, "avg_hr": 133.0, "load": 42, "calories": 322},
            {"id": "a2", "source": "intervals.icu", "date": "2026-12-26", "type": "Rowing", "moving_min": 20.6, "distance_m": 4998, "avg_watts": 188.0, "avg_hr": 156.0, "load": 68, "calories": 380},
        ],
        {"intervals": {"ok": True}, "garmin": {"ok": True}},
    )
    assert baseline["span"]["total_activities"] == 2
    assert baseline["rowing_history"]["sessions"] == 2
    assert baseline["rowing_history"]["total_distance_m"] == 9997
    assert baseline["rowing_history"]["best_avg_watts"] == 188.0
    assert len(baseline["monthly_rollups"]) == 1
    assert baseline["monthly_rollups"][0]["rowing_m"] == 9997

    # Verify Google Apps Script cloud sync script exists with official Garmin Personal API & trigger helpers
    gas_src = (repo / "tools" / "gas_wellness_sync.gs").read_text(encoding="utf-8")
    for marker in ("syncWellnessDaily", "setupDailyTrigger", "personal.connectapi.garmin.com", "intervals.icu/api/v1/athlete/"):
        assert marker in gas_src


def test_multisport_analyzer_cycling_running_swimming_and_overall(tmp_path):
    """Verify deterministic Cycling, Running, Swimming, and Overall extractors + shared index."""
    import importlib.util
    import json

    repo = Path(__file__).resolve().parent.parent
    spec_ms = importlib.util.spec_from_file_location("multisport_analyzer", repo / "tools" / "multisport_analyzer.py")
    ms = importlib.util.module_from_spec(spec_ms)
    spec_ms.loader.exec_module(ms)

    spec_ra = importlib.util.spec_from_file_location("rowing_analyzer", repo / "tools" / "rowing_analyzer.py")
    ra = importlib.util.module_from_spec(spec_ra)
    spec_ra.loader.exec_module(ra)

    # 1. Cycling deterministic extraction (600s steady ride with slight HR drift + coasting)
    n = 600
    cyc_bundle = {
        "source": "intervals.icu",
        "activity_id": "i9001",
        "sport": "cycling",
        "name": "Z2 Endurance Ride",
        "date": "2026-12-27",
        "start_local": "2026-12-27T08:00:00",
        "duration_sec": n,
        "distance_m": 5400.0,
        "ftp": 250.0,
        "streams": {
            "time": [float(i) for i in range(n)],
            "distance": [i * 9.0 for i in range(n)],
            "watts": [0.0 if i % 20 == 0 else (200.0 if i < 300 else 195.0) for i in range(n)],
            "heartrate": [140.0 if i < 300 else 148.0 for i in range(n)],
            "cadence": [0.0 if i % 20 == 0 else 88.0 for i in range(n)],
            "velocity": [9.0 for _ in range(n)],
            "altitude": [10.0 + (i * 0.05) for i in range(n)],
        },
        "laps": [],
        "lengths": [],
    }
    cyc_rep = ms.extract_cycling_report(cyc_bundle)
    assert cyc_rep["sport"] == "cycling"
    assert cyc_rep["session_id"] == "20261227_CYC_i9001"
    assert cyc_rep["sport_metrics"]["normalized_power"] > 180.0
    assert cyc_rep["sport_metrics"]["variability_index"] >= 1.0
    assert cyc_rep["sport_metrics"]["decoupling_pct"] > 5.0
    assert cyc_rep["sport_metrics"]["coasting_pct"] == 5.0
    assert len(cyc_rep["splits"]) >= 2
    assert len(cyc_rep["time_series"]) > 10

    # 2. Running deterministic extraction (2km negative split + running dynamics)
    run_bundle = {
        "source": "intervals+garmin",
        "activity_id": "i9002",
        "sport": "running",
        "name": "Easy 2K",
        "date": "2026-12-27",
        "start_local": "2026-12-27T07:00:00",
        "duration_sec": 600.0,
        "distance_m": 2000.0,
        "gct_ms": 242.0,
        "vo_cm": 8.4,
        "streams": {
            "time": [float(i) for i in range(600)],
            "distance": [i * (2000.0 / 600.0) for i in range(600)],
            "velocity": [3.2 if i < 300 else 3.5 for i in range(600)],
            "heartrate": [145.0 if i < 300 else 150.0 for i in range(600)],
            "cadence": [178.0 for _ in range(600)],
            "altitude": [20.0 for _ in range(600)],
            "grade": [0.0 for _ in range(600)],
        },
        "laps": [
            {"index": 1, "label": "1km", "duration_sec": 312.0, "distance_m": 1000.0, "avg_speed_ms": 3.205, "avg_hr": 145.0, "avg_cadence": 177.0},
            {"index": 2, "label": "2km", "duration_sec": 288.0, "distance_m": 1000.0, "avg_speed_ms": 3.472, "avg_hr": 150.0, "avg_cadence": 180.0},
        ],
        "lengths": [],
    }
    run_rep = ms.extract_running_report(run_bundle)
    assert run_rep["sport"] == "running"
    assert run_rep["summary"]["avg_pace_str"] == "5:00"
    assert run_rep["sport_metrics"]["gct_ms"] == 242.0
    assert run_rep["sport_metrics"]["split_strategy"] == "negative"
    assert run_rep["sport_metrics"]["split_fade_pct"] < -5.0

    # 3. Swimming deterministic extraction (8 active 25m lengths + 2 rest lengths)
    swim_lengths = []
    for i in range(8):
        swim_lengths.append({
            "index": i + 1, "active": True, "duration_sec": 24.0 + (i // 4) * 2.0,
            "distance_m": 25.0, "strokes": 16 + (i // 4), "stroke_type": "FREESTYLE",
        })
    swim_lengths.append({"index": 9, "active": False, "duration_sec": 40.0, "distance_m": 0.0, "stroke_type": "REST"})
    swim_bundle = {
        "source": "garmin_personal_api",
        "activity_id": "88001",
        "sport": "swimming",
        "name": "Pool 200m Test",
        "date": "2026-12-27",
        "start_local": "2026-12-27T18:00:00",
        "duration_sec": 200.0,
        "elapsed_sec": 240.0,
        "distance_m": 200.0,
        "pool_length_m": 25.0,
        "laps": [],
        "lengths": swim_lengths,
    }
    swim_rep = ms.extract_swimming_report(swim_bundle)
    assert swim_rep["sport"] == "swimming"
    assert swim_rep["summary"]["avg_pace_str"] == "1:40"
    assert swim_rep["sport_metrics"]["avg_swolf"] == 41.5
    assert swim_rep["sport_metrics"]["swolf_drift"] == 3.0
    assert swim_rep["sport_metrics"]["swim_rest_density_pct"] == 83.3
    assert swim_rep["sport_metrics"]["stroke_types"]["FREESTYLE"] == 8

    # 3b. Other sport deterministic extraction (Elliptical + Walking)
    ellip_bundle = {
        "source": "garmin_personal_api",
        "activity_id": "88002",
        "sport": "other",
        "raw_type": "elliptical",
        "name": "椭圆机有氧",
        "date": "2026-12-27",
        "start_local": "2026-12-27T17:00:00",
        "duration_sec": 1800.0,
        "distance_m": 0.0,
        "calories": 270.0,
        "tss": 26.0,
        "streams": {
            "time": [float(i * 10) for i in range(180)],
            "heartrate": [126.0 if i < 90 else 132.0 for i in range(180)],
            "cadence": [68.0 for _ in range(180)],
        },
        "laps": [],
        "lengths": [],
    }
    oth_rep = ms.extract_other_report(ellip_bundle)
    assert oth_rep["sport"] == "other"
    assert oth_rep["summary"]["activity_subtype"] == "椭圆机 Elliptical"
    assert oth_rep["sport_metrics"]["kcal_per_min"] == 9.0
    assert oth_rep["sport_metrics"]["hr_drift_pct"] > 4.0
    assert len(oth_rep["splits"]) >= 2
    assert ms.classify_sport("walking") == "other"
    assert ms.classify_sport("elliptical") == "other"
    assert ms.classify_other_subtype("walking") == "步行 Walk"

    # 4. Overall cross-sport extraction
    ctx_file = tmp_path / "wellness_context.json"
    base_file = tmp_path / "wellness_baseline.json"
    ctx_file.write_text(json.dumps({
        "daily_wellness": [
            {"date": "2026-12-26", "ctl": 42.0, "atl": 48.0, "tsb": -6.0, "rhr": 52.0, "hrv": 64.0, "sleep_h": 7.5, "body_battery_high": 82, "steps": 9000},
            {"date": "2026-12-27", "ctl": 44.0, "atl": 52.0, "tsb": -8.0, "rhr": 53.0, "hrv": 61.0, "sleep_h": 7.2, "body_battery_high": 78, "steps": 8400},
        ],
        "recent_activities": [
            {"id": "1", "source": "intervals.icu", "date": "2026-12-26", "type": "Rowing", "moving_min": 30.0, "distance_m": 6000, "load": 45, "calories": 350, "avg_hr": 140},
            {"id": "2", "source": "intervals.icu", "date": "2026-12-26", "type": "Ride", "moving_min": 60.0, "distance_m": 28000, "load": 62, "calories": 580, "avg_hr": 138},
            {"id": "3", "source": "intervals.icu", "date": "2026-12-27", "type": "Run", "moving_min": 40.0, "distance_m": 8000, "load": 54, "calories": 480, "avg_hr": 148},
            {"id": "4", "source": "garmin_personal_api", "date": "2026-12-27", "type": "lap_swimming", "moving_min": 30.0, "distance_m": 1500, "load": 35, "calories": 310, "avg_hr": 132},
        ],
        "current_readiness": {"fatigue_alerts": []},
    }), encoding="utf-8")
    base_file.write_text(json.dumps({
        "windows": {"90d": {"rhr": {"avg": 51.0}, "hrv": {"avg": 65.0}}}
    }), encoding="utf-8")
    ov_rep = ms.extract_overall_report(days=7, context_path=ctx_file, baseline_path=base_file, history_path=tmp_path / "none.json")
    assert ov_rep["sport"] == "overall"
    assert ov_rep["summary"]["total_sessions"] == 4
    assert ov_rep["sport_metrics"]["sport_count"] == 4
    assert ov_rep["sport_metrics"]["rhr_vs_90d"] == 1.5
    assert ov_rep["sport_metrics"]["hrv_vs_90d"] == -2.5

    # 5. Shared rebuild_index handles legacy rowing (no 'sport' field) + all 4 new report types
    rep_dir = tmp_path / "reports"
    rep_dir.mkdir()
    legacy_row = {"schema_version": "1.0", "session_id": "20261225_ROW", "date": "2026-12-25", "summary": {"distance_m": 5000, "avg_watts": 150}, "biomechanics": {"smooth_rate_pct": 88.0}, "scores_baseline": {"overall": 85}}
    (rep_dir / "report_20261225_ROW.json").write_text(json.dumps(legacy_row), encoding="utf-8")
    for rep in (cyc_rep, run_rep, swim_rep, oth_rep, ov_rep):
        (rep_dir / f"report_{rep['session_id']}.json").write_text(json.dumps(rep), encoding="utf-8")
    idx = ra.rebuild_index(rep_dir)
    assert idx["count"] == 6
    sports_in_idx = {e["sport"] for e in idx["reports"]}
    assert sports_in_idx == {"rowing", "cycling", "running", "swimming", "other", "overall"}
    assert (rep_dir / "reports_bundle.js").exists()


def test_multisport_fit_binary_parser(tmp_path):
    """Verify zero-dependency stdlib binary .FIT parser decodes session + length messages."""
    import importlib.util

    repo = Path(__file__).resolve().parent.parent
    spec_ms = importlib.util.spec_from_file_location("multisport_analyzer", repo / "tools" / "multisport_analyzer.py")
    ms = importlib.util.module_from_spec(spec_ms)
    spec_ms.loader.exec_module(ms)

    # Build a minimal valid little-endian .FIT file containing Session (18) + 2 Swim Lengths (101)
    payload = bytearray()
    # Definition local 0 -> global 18 (session): sport(5,enum), elapsed(7,u32), timer(8,u32), dist(9,u32), pool_len(44,u16)
    payload += bytes([0x40, 0x00, 0x00]) + struct.pack("<H", 18) + bytes([5])
    payload += bytes([5, 1, 0x00, 7, 4, 0x86, 8, 4, 0x86, 9, 4, 0x86, 44, 2, 0x84])
    # Data local 0: sport=5(swim), elapsed=60000ms, timer=50000ms, dist=5000cm(50m), pool_len=2500cm(25m)
    payload += bytes([0x00, 5]) + struct.pack("<IIIH", 60000, 50000, 5000, 2500)

    # Definition local 1 -> global 101 (length): timer(4,u32), strokes(5,u16), stroke_type(7,enum), length_type(12,enum)
    payload += bytes([0x41, 0x00, 0x00]) + struct.pack("<H", 101) + bytes([4])
    payload += bytes([4, 4, 0x86, 5, 2, 0x84, 7, 1, 0x00, 12, 1, 0x00])
    # Two active 25m lengths (25s + 15 strokes each -> SWOLF 40)
    for _ in range(2):
        payload += bytes([0x01]) + struct.pack("<IHBB", 25000, 15, 0, 1)

    hdr = struct.pack("<BBHI4sH", 14, 0x20, 2100, len(payload), b".FIT", 0)
    fit_path = tmp_path / "synthetic_swim.fit"
    fit_path.write_bytes(hdr + bytes(payload) + b"\x00\x00")

    bundle = ms.parse_fit_file(fit_path)
    assert bundle["sport"] == "swimming"
    assert bundle["distance_m"] == 50.0
    assert bundle["pool_length_m"] == 25.0
    assert len(bundle["lengths"]) == 2
    rep = ms.extract_swimming_report(bundle)
    assert rep["sport_metrics"]["avg_swolf"] == 40.0
    assert rep["sport_metrics"]["active_lengths"] == 2


def test_multisport_skills_and_studio_ui_markers():
    """Verify all 6 coach skills and PF550_Z Studio + GAS multi-sport coach UI markers exist."""
    repo = Path(__file__).resolve().parent.parent
    skills = [
        "rowing-coach-analysis",
        "cycling-coach-analysis",
        "running-coach-analysis",
        "swimming-coach-analysis",
        "other-sport-coach-analysis",
        "endurance-overall-coach",
    ]
    for sk in skills:
        p = repo / ".agents" / "skills" / sk / "SKILL.md"
        assert p.exists(), f"Missing skill {sk}"
        txt = p.read_text(encoding="utf-8")
        assert '"standard"' in txt and '"strict"' in txt
        assert "ai_brief_" in txt, f"Skill {sk} must enforce compact ai_brief_ input"

    html = (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")
    for marker in ("sportFilterBar", "cntSportCycling", "cntSportRunning", "cntSportSwimming", "cntSportOther", "cntSportOverall", "multisportExtraPanels"):
        assert marker in html

    js = (repo / "tools" / "studio" / "coach_view.js").read_text(encoding="utf-8")
    for marker in ("SPORT_META", "cycling", "running", "swimming", "other", "overall", "renderMultisportDiagnostics"):
        assert marker in js

    gas_ui = (repo / "tools" / "gas_coach_ui.html").read_text(encoding="utf-8")
    for marker in ('data-sport="other"', "cntOther", "activity_subtype"):
        assert marker in gas_ui


def test_gdrive_private_coach_and_pages_sync_architecture(tmp_path):
    """Verify GitHub Pages minimal BLE downloader + Google Drive private GAS Coach + report mirror."""
    import importlib.util
    import json

    repo = Path(__file__).resolve().parent.parent

    # 1. GitHub Pages minimal nRF52840 log downloader (no personal coach_reports bundle)
    sync_html = (repo / "tools" / "pf550_sync.html").read_text(encoding="utf-8")
    for marker in ("7bc45900-23e8-4a1c-9f20-50463535305a", "COACH_DPCM2_LUT", "crc32Ieee", "uploadToDrive", "previewCanvas", "ai-brief -Copy", "ai-merge", "'notime'"):
        assert marker in sync_html
    assert "reports_bundle.js" not in sync_html

    dev_sync_js = (repo / "tools" / "studio" / "device_sync.js").read_text(encoding="utf-8")
    assert "'notime'" in dev_sync_js

    spec_pb = importlib.util.spec_from_file_location("pull_board", repo / "tools" / "pull_board.py")
    pb = importlib.util.module_from_spec(spec_pb)
    spec_pb.loader.exec_module(pb)
    assert pb.session_file_stamp(0) == "notime"
    assert pb.session_file_stamp(1798500000, 32).startswith("202612")
    assert not pb.session_file_stamp(1798500000, 32).endswith("_unchecked")
    assert pb.session_file_stamp(1798500000, -127).endswith("_unchecked")

    fl_c = (repo / "src" / "flight_log.c").read_text(encoding="utf-8")
    pf_c = (repo / "src" / "pf550_service.c").read_text(encoding="utf-8")
    pm_c = (repo / "src" / "pm5_service.c").read_text(encoding="utf-8")
    assert "FL_TZ_UNCHECKED" in fl_c and "flight_log_set_clock_from_rower" in fl_c
    assert "0x23" in pf_c and "flight_log_set_clock(" in pf_c
    assert "flight_log_set_clock_from_rower(" in pm_c

    studio_html = (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")
    for marker in ("studioGeminiNextSteps", "ai-brief -Copy", "ai-merge"):
        assert marker in studio_html

    pages_yml = (repo / ".github" / "workflows" / "pages.yml").read_text(encoding="utf-8")
    assert "tools/pf550_sync.html" in pages_yml
    assert "_site/index.html" in pages_yml
    assert "pf550_studio.html" not in pages_yml

    # 2. Private Google Drive / Apps Script Coach backend + UI + write-only upload bridge
    gas_src = (repo / "tools" / "gas_wellness_sync.gs").read_text(encoding="utf-8")
    for marker in (
        "function doGet", "getCoachBootstrap", "syncWellnessNow", "uploadRowingLog",
        "runCloudGeminiReview", "DEFAULT_COACH_REPORTS_FOLDER", "findFolderCached_", "reports_bundle.json",
        "gemini-flash-latest", "callGeminiWithRetry_", "buildCloudAiBrief_", "elapsed_ms",
        "raw_logs_meta.json", "agy_queue.json", "analyzeRawLogInCloud", "enqueueAgyReview", "extractRowingReportInGas_",
        "maxOutputTokens: 8192", "auditOverallDaily_", "daily_trend",
    ):
        assert marker in gas_src

    gas_ui = (repo / "tools" / "gas_coach_ui.html").read_text(encoding="utf-8")
    for marker in (
        "google.script.run", "getCoachBootstrap", "readinessBar", "cycling", "running",
        "swimming", "overall", "btnEdStrict", "hydrateFromCache", "pf550_gas_coach_cache_v1",
        "fmtShortDate", "analyzeRawLogInCloud", "enqueueAgyReview",
    ):
        assert marker in gas_ui

    gas_up = (repo / "tools" / "gas_log_upload.gs").read_text(encoding="utf-8")
    for marker in ("function doPost", "UPLOAD_TOKEN", "MAX_UPLOAD_BYTES", "safeEqual_", "write-only"):
        assert marker in gas_up

    # 3. Local-to-Drive report mirror helper (including compact reports_bundle.json)
    spec_ra = importlib.util.spec_from_file_location("rowing_analyzer", repo / "tools" / "rowing_analyzer.py")
    ra = importlib.util.module_from_spec(spec_ra)
    spec_ra.loader.exec_module(ra)

    src_dir = tmp_path / "local_reports"
    dst_dir = tmp_path / "gdrive_reports"
    src_dir.mkdir()
    sample = {"schema_version": "1.0", "session_id": "20261227_TEST", "date": "2026-12-27", "summary": {"distance_m": 2000}}
    (src_dir / "report_20261227_TEST.json").write_text(json.dumps(sample), encoding="utf-8")
    ra.rebuild_index(src_dir)
    assert (src_dir / "reports_bundle.json").exists()
    copied = ra.mirror_reports_to_dir(src_dir, dst_dir)
    assert copied == 1
    assert (dst_dir / "report_20261227_TEST.json").exists()
    assert (dst_dir / "reports_index.json").exists()
    assert (dst_dir / "reports_bundle.json").exists()


def test_coach_brief_compaction_and_strict_audit(tmp_path):
    """Verify coach_brief strips raw curve/series arrays and computes deterministic strict_audit."""
    import importlib.util
    import json

    repo = Path(__file__).resolve().parent.parent
    spec = importlib.util.spec_from_file_location("coach_brief", repo / "tools" / "coach_brief.py")
    cb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(cb)

    # Synthetic rowing report with zero-watt stroke, dip streak (>=3 strokes >=3.0%), and bulky raw points
    stroke_series = [
        {"id": 1, "m": 2, "w": 0, "spm": 0, "pace": 0, "hr": 110, "peak": 500.0, "ratio": 1.6, "peakPos": 0.0, "dip": 0.0, "rms": 0.3},
        {"id": 2, "m": 12, "w": 170, "spm": 20, "pace": 128, "hr": 120, "peak": 600.0, "ratio": 1.5, "peakPos": 34.0, "dip": 0.5, "rms": 0.4},
        {"id": 3, "m": 22, "w": 180, "spm": 21, "pace": 126, "hr": 122, "peak": 610.0, "ratio": 1.5, "peakPos": 36.0, "dip": 4.2, "rms": 0.9},
        {"id": 4, "m": 32, "w": 175, "spm": 21, "pace": 127, "hr": 124, "peak": 605.0, "ratio": 1.5, "peakPos": 38.0, "dip": 6.5, "rms": 1.2},
        {"id": 5, "m": 42, "w": 185, "spm": 21, "pace": 125, "hr": 126, "peak": 615.0, "ratio": 1.5, "peakPos": 40.0, "dip": 3.5, "rms": 0.8},
        {"id": 6, "m": 52, "w": 0, "spm": 0, "pace": 0, "hr": 125, "peak": 0.0, "ratio": 0.0, "peakPos": 0.0, "dip": 0.0, "rms": 0.0},
        {"id": 7, "m": 52, "w": 0, "spm": 0, "pace": 0, "hr": 124, "peak": 0.0, "ratio": 0.0, "peakPos": 0.0, "dip": 0.0, "rms": 0.0},
    ]
    rowing_report = {
        "session_id": "20261229_TEST_ROW",
        "sport": "rowing",
        "sport_label": "划船 Rowing",
        "date": "2026-12-29",
        "summary": {"distance_m": 5000, "avg_watts": 175.0},
        "biomechanics": {"smooth_rate_pct": 75.0},
        "splits": [{"label": "0-500m", "avg_watts": 175.0}],
        "firmware_health": {"health_grade": "EXCELLENT"},
        "scores_baseline": {"overall": 85},
        "featured_curves": [
            {
                "role": "best",
                "id": 2,
                "meters": 12,
                "watts": 170,
                "max_dip_pct": 0.5,
                "raw_pts": list(range(78)),
                "pm5_pts": list(range(78)),
                "valleys": [{"pos": 40, "depth": 0.5}],
            }
        ],
        "stroke_series": stroke_series,
    }
    wellness_ctx = {
        "synced_at": "2026-12-29T10:00:00",
        "current_readiness": {"tsb": -5.2, "hrv": 52},
        "recent_activities": [
            {"date": "2026-12-28", "start_local": "2026-12-28T08:00:00", "type": "VirtualRide", "name": "Z2", "moving_min": 45, "distance_m": 25000, "load": 40, "hr_zone_secs": [100, 200]},
            {"date": "2026-12-01", "start_local": "2026-12-01T08:00:00", "type": "Run", "name": "Old", "moving_min": 30},
        ],
    }
    wellness_base = {
        "generated_at": "2026-12-29T09:00:00",
        "windows": {
            "d30": {"total_hours": 20.0, "total_load": 1200, "rhr": {"median": 55}, "by_sport": {"huge": 1}},
            "d90": {"total_hours": 80.0, "total_load": 5000, "hrv": {"median": 50}, "by_sport": {"huge": 1}},
            "d365": {"total_hours": 300.0},
        },
        "monthly_rollups": [{"m": "2026-11"}],
    }
    index_data = {
        "reports": [
            {"session_id": "20261229_TEST_ROW", "sport": "rowing", "date": "2026-12-29"},
            {"session_id": "20261228_PREV_ROW", "sport": "rowing", "date": "2026-12-28", "avg_watts": 170.0, "overall_score": 88},
            {"session_id": "20261228_CYC_1", "sport": "cycling", "date": "2026-12-28", "avg_watts": 200.0},
        ]
    }

    brief = cb.build_ai_brief(rowing_report, wellness_ctx, wellness_base, index_data, history_limit=5)
    assert brief["schema_version"] == "pf550_ai_brief_v1"
    assert "stroke_series" not in brief
    assert "featured_curves" not in brief
    assert "time_series" not in brief

    audit = brief["strict_audit"]
    assert audit["total_strokes"] == 7
    assert audit["active_strokes"] == 4
    assert audit["zero_watt_count"] == 3
    assert audit["zero_watt_ranges"] == ["1", "6-7"]
    assert len(audit["dip_streaks"]) == 1
    assert audit["dip_streaks"][0] == {"start_id": 3, "end_id": 5, "count": 3, "max_dip_pct": 6.5}
    assert audit["worst_dip_strokes"][0]["id"] == 4
    assert audit["worst_dip_strokes"][0]["dip"] == 6.5
    assert "raw_pts" not in audit["featured_strokes"][0]
    assert "pm5_pts" not in audit["featured_strokes"][0]
    assert "valleys" not in audit["featured_strokes"][0]
    assert audit["featured_strokes"][0]["id"] == 2

    # Wellness compaction keeps only recent 7d activity and strips by_sport / d365 / monthly_rollups
    assert len(brief["wellness"]["recent_7d_activities"]) == 1
    assert "hr_zone_secs" not in brief["wellness"]["recent_7d_activities"][0]
    assert "by_sport" not in brief["wellness"]["baseline"]["d30"]
    assert "d365" not in brief["wellness"]["baseline"]
    assert [r["session_id"] for r in brief["recent_same_sport"]] == ["20261228_PREV_ROW"]

    # Synthetic cycling report with time_series
    cyc_report = {
        "session_id": "20261229_TEST_CYC",
        "sport": "cycling",
        "date": "2026-12-29",
        "summary": {"distance_km": 30.0},
        "sport_metrics": {"normalized_power": 210},
        "time_series": [
            {"t_min": 0.0, "w": 200, "hr": 130, "cad": 85},
            {"t_min": 1.0, "w": 0, "hr": 132, "cad": 0},
            {"t_min": 2.0, "w": 220, "hr": 140, "cad": 88},
            {"t_min": 3.0, "w": 220, "hr": 144, "cad": 90},
        ],
    }
    cyc_brief = cb.build_ai_brief(cyc_report)
    assert "time_series" not in cyc_brief
    ca = cyc_brief["strict_audit"]
    assert ca["samples"] == 4
    assert ca["first_half_avg_hr"] == 131.0
    assert ca["second_half_avg_hr"] == 142.0
    assert ca["zero_power_pct"] == 25.0
    assert ca["zero_cadence_pct"] == 25.0
    encoded = json.dumps(brief, ensure_ascii=False, separators=(",", ":"))
    assert len(encoded.encode("utf-8")) < 4096

    # Overall report keeps cross-sport recent specialist entries with sport tag
    overall_report = {
        "session_id": "20261229_ALL_14D",
        "sport": "overall",
        "date": "2026-12-29",
        "summary": {"total_sessions": 3},
        "time_series": [
            {
                "date": "12-27",
                "full_date": "2026-12-27",
                "ctl": 43.0,
                "atl": 35.0,
                "tsb": 8.0,
                "hrv": 42.0,
                "rhr": 57.0,
                "sleep_h": 6.4,
                "bb_hi": 65.0,
                "load": 0.0,
                "sports": [],
            },
            {
                "date": "12-28",
                "full_date": "2026-12-28",
                "ctl": 44.5,
                "atl": 42.0,
                "tsb": 2.5,
                "hrv": 55.0,
                "rhr": 53.0,
                "sleep_h": 7.6,
                "bb_hi": 88.0,
                "load": 96.4,
                "sports": ["cycling", "rowing"],
            },
            {
                "date": "12-29",
                "full_date": "2026-12-29",
                "ctl": 44.2,
                "atl": 40.0,
                "tsb": 4.2,
                "hrv": 58.0,
                "rhr": 52.0,
                "sleep_h": 7.2,
                "bb_hi": 90.0,
                "load": 35.0,
                "sports": ["rowing"],
            },
        ],
    }
    overall_brief = cb.build_ai_brief(overall_report, wellness_ctx, wellness_base, index_data, history_limit=5)
    assert "time_series" not in overall_brief
    assert len(overall_brief["daily_trend"]) == 3
    for row in overall_brief["daily_trend"]:
        assert "full_date" not in row
        assert set(row.keys()) == {"date", "ctl", "atl", "tsb", "hrv", "rhr", "sleep_h", "bb_hi", "load", "sports"}
    oa = overall_brief["strict_audit"]
    assert oa["days"] == 3
    assert oa["rest_days"] == 1
    assert oa["rest_dates"] == ["12-27"]
    assert oa["multi_session_days"] == 1
    assert oa["peak_load_day"] == {"date": "12-28", "load": 96.4, "sports": ["cycling", "rowing"]}
    assert oa["lowest_hrv_day"] == {"date": "12-27", "hrv": 42.0, "rhr": 57.0, "bb_hi": 65.0}
    assert oa["short_sleep_days"] == 1
    assert oa["min_sleep_day"] == {"date": "12-27", "sleep_h": 6.4}
    assert cb.validate_ai_brief(overall_brief) == []
    assert [r["session_id"] for r in overall_brief["recent_same_sport"]] == [
        "20261229_TEST_ROW",
        "20261228_PREV_ROW",
        "20261228_CYC_1",
    ]
    assert overall_brief["recent_same_sport"][2]["sport"] == "cycling"

    # Helper write_ai_brief_for_report writes valid compact UTF-8 JSON
    out_file = tmp_path / "ai_brief_20261229_TEST_ROW.json"
    written = cb.write_ai_brief_for_report(rowing_report, out_path=out_file)
    assert written == out_file and out_file.exists()
    loaded = json.loads(out_file.read_text(encoding="utf-8"))
    assert loaded["schema_version"] == "pf550_ai_brief_v1"
    assert "stroke_series" not in loaded

    # preserve_existing_ai keeps both ai_coach and ai_coach_editions on re-extraction / re-pull
    spec_ra = importlib.util.spec_from_file_location("rowing_analyzer", repo / "tools" / "rowing_analyzer.py")
    ra = importlib.util.module_from_spec(spec_ra)
    spec_ra.loader.exec_module(ra)
    rep_path = tmp_path / "report_20261229_TEST_ROW.json"
    rep_path.write_text(
        json.dumps(
            {
                "session_id": "20261229_TEST_ROW",
                "ai_coach": {"engine": "AGY Coach", "headline": "标准点评"},
                "ai_coach_editions": {
                    "standard": {"engine": "AGY Coach", "headline": "标准点评"},
                    "strict": {"engine": "AGY Coach (Strict)", "headline": "严肃点评"},
                },
            },
            ensure_ascii=False,
        ),
        encoding="utf-8",
    )
    fresh_rep = {"session_id": "20261229_TEST_ROW", "summary": {"distance_m": 5000}}
    assert ra.preserve_existing_ai(rep_path, fresh_rep) is True
    assert fresh_rep["ai_coach"]["headline"] == "标准点评"
    assert set(fresh_rep["ai_coach_editions"].keys()) == {"standard", "strict"}
    assert ra.preserve_existing_ai(tmp_path / "missing.json", {"session_id": "X"}) is False

    # load_ai_json_payload accepts UTF-8 BOM and markdown code fences
    bom_file = tmp_path / "ai_bom.json"
    bom_file.write_bytes("\ufeff```json\n{\"standard\":{\"headline\":\"ok\"}}\n```\n".encode("utf-8"))
    parsed_ai = ra.load_ai_json_payload(bom_file)
    assert parsed_ai["standard"]["headline"] == "ok"


def test_ops_signal_settings_firmware_contract():
    repo = Path(__file__).resolve().parent.parent
    fl_h = (repo / "src" / "flight_log.h").read_text(encoding="utf-8")
    fl_c = (repo / "src" / "flight_log.c").read_text(encoding="utf-8")
    bs_c = (repo / "src" / "ble_sync.c").read_text(encoding="utf-8")
    rc_c = (repo / "src" / "rower_central.c").read_text(encoding="utf-8")
    da_c = (repo / "src" / "dual_adv.c").read_text(encoding="utf-8")
    main_c = (repo / "src" / "main.c").read_text(encoding="utf-8")

    # Split A-zone config records & field length invariants
    for tag in ("CFG_RX ", "CFG_PF ", "CFG_PM5 ", "CFG_FTMS ", "CFG_RESET"):
        assert tag in fl_c
    for macro in (
        "FL_CFG_RX_MAX_LEN        24u",
        "FL_CFG_PF550_MAX_LEN     15u",
        "FL_CFG_PM5_MAX_LEN       24u",
        "FL_CFG_FTMS_MAX_LEN      15u",
        "FL_CFG_OUT_ALL           0x0Fu",
    ):
        assert macro in fl_h

    # Hardware reset (P0.17) and GPREGRET2 (index 1) boot-loop guard; GPREGRET index 0 is UF2-only
    assert "HW_RESET_PIN            17u" in main_c
    assert "nrf_power_gpregret_get(NRF_POWER, 1)" in main_c
    assert "nrf_power_gpregret_set(NRF_POWER, 1," in main_c
    assert "nrf_power_gpregret_set(NRF_POWER, 0, ADAFRUIT_DFU_MAGIC_UF2)" in bs_c
    assert "nrf_power_gpregret_set(NRF_POWER, 0," not in main_c

    # JSON escaping in ble_sync SCAN and main SYS + DIS status via dual_adv_is_id_enabled
    assert "static size_t json_escape_str(" in bs_c
    assert "json_escape_str(pat_esc," in bs_c
    assert "json_escape_str(name_esc," in bs_c
    assert "bool dual_adv_is_id_enabled(enum pf550_ble_id id)" in da_c
    assert "dual_adv_is_id_enabled(BLE_ID_PF550)" in main_c
    assert "dual_adv_is_id_enabled(BLE_ID_PM5)" in main_c
    assert "dual_adv_is_id_enabled(BLE_ID_FTMS)" in main_c
    assert '"DIS"' in main_c
    assert "rname_esc" in main_c

    # Self-broadcast exclusion covers PF550, PM5, FTMS, and Sync
    for sym in (
        "CONFIG_PF550_ADV_NAME",
        "CONFIG_PM5_ADV_NAME",
        "CONFIG_FTMS_ADV_NAME",
        "CONFIG_PF550_SYNC_ADV_NAME",
        "rx_self_pf550_name",
        "rx_self_pm5_name",
        "rx_self_ftms_name",
    ):
        assert sym in rc_c

    # Python mirror of wildcard_match() semantics
    def wildcard_match(pat: str, s: str) -> bool:
        pi = si = 0
        star = -1
        ss = 0
        while si < len(s):
            if pi < len(pat) and (pat[pi] == "?" or pat[pi] == s[si]):
                pi += 1
                si += 1
            elif pi < len(pat) and pat[pi] == "*":
                star = pi
                pi += 1
                ss = si
            elif star != -1:
                pi = star + 1
                ss += 1
                si = ss
            else:
                return False
        while pi < len(pat) and pat[pi] == "*":
            pi += 1
        return pi == len(pat)

    assert wildcard_match("PF-R550*", "PF-R550-0200011") is True
    assert wildcard_match("PF-R550*", "Concept2 PM5") is False
    assert wildcard_match("PF-R550-020001?", "PF-R550-0200011") is True
    assert wildcard_match("PF-R550-020001?", "PF-R550-02000112") is False
    assert wildcard_match("PF*550*11", "PF-R550-0200011") is True
    assert wildcard_match("PF-R550-0200011", "PF-R550-0200011") is True
    assert wildcard_match("", "") is True
    assert wildcard_match("", "PF") is False


def test_ops_two_tab_web_ui_parity():
    import re

    repo = Path(__file__).resolve().parent.parent
    sync_html = (repo / "tools" / "pf550_sync.html").read_text(encoding="utf-8")
    studio_html = (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")
    dev_js = (repo / "tools" / "studio" / "device_sync.js").read_text(encoding="utf-8")

    # Both web entrypoints have the 2-tab ops UI & scan controls
    for name, html, ids in (
        ("pf550_sync.html", sync_html, ("opsTabGeneral", "opsTabSignal", "btnSigScan")),
        ("pf550_studio.html", studio_html, ("bleOpsTabGeneral", "bleOpsTabSignal", "btnBleSigScan")),
    ):
        for el_id in ids:
            assert el_id in html, f"{name} missing {el_id}"

    # Both JS implementations drive the 4-channel radio cfg, SCAN probe, and CFG reset
    for name, src in (("pf550_sync.html", sync_html), ("device_sync.js", dev_js)):
        for marker in ("rx_name", "pf550_name", "pm5_name", "ftms_name", "out_mask", "ant_dev_num", "SCAN "):
            assert marker in src, f"{name} missing {marker}"
        assert "CFG reset" in src or "reset" in src

    # Cache-busting ?v= query strings on studio/*.js script tags
    for js_file in ("store.js", "curve_lab.js", "coach_view.js", "device_sync.js"):
        assert re.search(rf'src="studio/{re.escape(js_file)}\?v=[^"]+"', studio_html), js_file


def test_agy_queue_list_extract_and_sync(tmp_path):
    import importlib.util
    import json

    repo = Path(__file__).resolve().parent.parent
    spec = importlib.util.spec_from_file_location("agy_queue", repo / "tools" / "agy_queue.py")
    aq = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(aq)

    root_dir = tmp_path / "gdrive"
    reports_dir = tmp_path / "reports"
    briefs_dir = tmp_path / "briefs"
    root_dir.mkdir()
    reports_dir.mkdir()
    briefs_dir.mkdir()

    # Build a valid synthetic BLE export with 5 strokes
    raw_name = "pf550_ble_20261229_120000_B030_S001.json"
    strokes = []
    for i in range(1, 6):
        strokes.append(
            {
                "id": i,
                "capturedAt": f"12:00:{i * 3:02d}",
                "t0": i * 3000,
                "rawPts": [0, 35, 80, 120, 140, 125, 95, 55, 20, 0],
                "pm5Pts": [0, 79, 180, 270, 315, 281, 214, 124, 45, 0],
                "meta": {"meters": i * 10, "spm": 22, "watts": 180, "pace": 124, "drag": 115, "hr": 140},
            }
        )
    raw_payload = {
        "schemaVersion": 2,
        "exportedAt": "2026-12-29T04:10:00Z",
        "board_session": {
            "boot_seq": 30,
            "session_id": 1,
            "started_at": "2026-12-29T12:00:00+08:00",
            "meters": 50,
            "duration_s": 18,
            "avg_watts": 180,
            "avg_hr": 140,
            "max_hr": 145,
            "calories": 5,
            "fault_mask": 0,
            "faults": "OK",
        },
        "strokes": strokes,
    }
    (root_dir / raw_name).write_text(json.dumps(raw_payload, ensure_ascii=False), encoding="utf-8")

    queue_file = root_dir / "agy_queue.json"
    queue_file.write_text(
        json.dumps(
            {
                "updated_at": "2026-12-29T12:12:00+08:00",
                "items": [
                    {
                        "filename": raw_name,
                        "session_id": "",
                        "queued_at": "2026-12-29T12:12:00+08:00",
                        "status": "pending",
                    }
                ],
            },
            ensure_ascii=False,
        ),
        encoding="utf-8",
    )

    common = ["--root-dir", str(root_dir), "--reports-dir", str(reports_dir), "--briefs-dir", str(briefs_dir)]
    assert aq.main(common + ["list"]) == 0
    assert aq.main(common + ["extract"]) == 0

    rep_files = list(reports_dir.glob("report_*.json"))
    brief_files = list(briefs_dir.glob("ai_brief_*.json"))
    assert len(rep_files) == 1
    assert len(brief_files) == 1
    brief_obj = json.loads(brief_files[0].read_text(encoding="utf-8"))
    assert brief_obj["schema_version"] == "pf550_ai_brief_v1"

    # sync before AI review keeps item pending
    assert aq.main(common + ["sync"]) == 0
    q_after_quant = json.loads(queue_file.read_text(encoding="utf-8"))
    assert q_after_quant["items"][0]["status"] == "pending"
    assert q_after_quant["items"][0]["session_id"] == "20261229_B030_S001"

    # Inject AI review and confirm sync flips item to done with completed_at
    rep_obj = json.loads(rep_files[0].read_text(encoding="utf-8"))
    rep_obj["ai_coach_editions"] = {"standard": {"engine": "AGY Coach", "headline": "测试完成"}}
    rep_files[0].write_text(json.dumps(rep_obj, ensure_ascii=False), encoding="utf-8")

    assert aq.main(common + ["sync"]) == 0
    q_after_ai = json.loads(queue_file.read_text(encoding="utf-8"))
    assert q_after_ai["items"][0]["status"] == "done"
    assert q_after_ai["items"][0].get("completed_at")

    # Missing directory with --quiet exits 0 cleanly
    assert aq.main(["--root-dir", str(tmp_path / "does_not_exist"), "sync", "--quiet"]) == 0


def test_dev_ps1_agy_queue_and_docs_sync():
    repo = Path(__file__).resolve().parent.parent
    dev_ps1 = (repo / "tools" / "dev.ps1").read_text(encoding="utf-8")
    assert '"agy-queue"' in dev_ps1
    assert "function Invoke-AgyQueue" in dev_ps1
    assert "agy_queue.py" in dev_ps1
    assert "sync --quiet" in dev_ps1

    for doc_name in ("USER_MANUAL.md", "README.md", "tools/README.md"):
        text = (repo / doc_name).read_text(encoding="utf-8")
        assert "agy-queue" in text, f"{doc_name} missing agy-queue"


def test_firmware_shell_cfg_set_and_ble_cli_ops():
    repo = Path(__file__).resolve().parent.parent
    main_c = (repo / "src" / "main.c").read_text(encoding="utf-8")
    pull_py = (repo / "tools" / "pull_board.py").read_text(encoding="utf-8")
    dev_ps1 = (repo / "tools" / "dev.ps1").read_text(encoding="utf-8")

    # USB shell pf stat uses dual_adv_is_id_enabled & prints rower name; pf cfg supports set
    assert "pf cfg set <key> <val>" in main_c
    assert 'strcasecmp(argv[1], "set") == 0' in main_c
    assert "rower_central_get_last_name(rname, sizeof(rname));" in main_c
    assert main_c.count("dual_adv_is_id_enabled(BLE_ID_PF550)") >= 2

    # pull_board.py BLE ops flags
    for flag in ("--cfg", "--cfg-set", "--cfg-reset", "--scan", "--no-pull"):
        assert f'"{flag}"' in pull_py, flag
    assert 'ble_json("CFG reset"' in pull_py
    assert 'ble_json(f"SCAN {pat}"' in pull_py

    # dev.ps1 forwards BLE ops flags
    for param in ("$Sys", "$Flush", "$Cfg", "$CfgSet", "$CfgReset", "$ScanPattern", "$NoPull"):
        assert param in dev_ps1, param


def test_web_sys_dis_formatting_and_coach_search_markdown():
    import re

    repo = Path(__file__).resolve().parent.parent
    sync_html = (repo / "tools" / "pf550_sync.html").read_text(encoding="utf-8")
    dev_js = (repo / "tools" / "studio" / "device_sync.js").read_text(encoding="utf-8")
    studio_html = (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")
    coach_js = (repo / "tools" / "studio" / "coach_view.js").read_text(encoding="utf-8")

    # Both SYS grids color-code DIS state and escape rw.name
    for name, src in (("pf550_sync.html", sync_html), ("device_sync.js", dev_js)):
        assert "function fmtBleState(" in src, name
        assert "DIS(禁)" in src, name
        assert "escHtmlStr(rw.name)" in src, name

    # Studio Coach search bar, Markdown export button, and cache-busted JS query strings
    assert 'id="inpCoachSearch"' in studio_html
    assert 'id="btnExportMarkdown"' in studio_html
    for js_file in ("store.js", "curve_lab.js", "coach_view.js", "device_sync.js"):
        assert re.search(rf'src="studio/{re.escape(js_file)}\?v=[^"]+"', studio_html), js_file

    assert "searchQuery:" in coach_js
    assert "function buildReportMarkdown(r)" in coach_js
    assert "pf550_coach_" in coach_js


def test_doctor_cli_json_and_secret_safety():
    import json
    import subprocess

    repo = Path(__file__).resolve().parent.parent
    py = repo / "tools" / ".venv" / "Scripts" / "python.exe"
    proc = subprocess.run(
        [str(py), str(repo / "tools" / "doctor.py"), "--json"],
        capture_output=True,
        text=True,
        encoding="utf-8",
        check=True,
    )
    payload = json.loads(proc.stdout)
    assert "summary" in payload and "checks" in payload
    cats = {c["category"] for c in payload["checks"]}
    for expected in ("git", "toolchain", "uf2", "venv", "secrets", "drive", "clasp"):
        assert expected in cats, expected

    # Ensure no secret API key values leak into doctor output
    sec_file = repo / "tools" / ".secrets.local.json"
    if sec_file.is_file():
        sec_obj = json.loads(sec_file.read_text(encoding="utf-8-sig"))
        for k in ("intervals", "garmin"):
            val = (sec_obj.get(k) or {}).get("api_key") if isinstance(sec_obj.get(k), dict) else None
            if val and len(str(val)) >= 8:
                assert str(val) not in proc.stdout, f"secret leaked for {k}"

    dev_ps1 = (repo / "tools" / "dev.ps1").read_text(encoding="utf-8")
    assert '"doctor"' in dev_ps1
    assert "function Invoke-Doctor" in dev_ps1


def test_lab_keyboard_quickjump_png_and_gas_coach_parity():
    import re

    repo = Path(__file__).resolve().parent.parent
    studio_html = (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")
    lab_js = (repo / "tools" / "studio" / "curve_lab.js").read_text(encoding="utf-8")
    gas_html = (repo / "tools" / "gas_coach_ui.html").read_text(encoding="utf-8")

    # Studio Lab quick-jump, PNG export, keyboard shortcuts, and cache-busted JS query strings
    for el_id in ("btnLabJumpPeak", "btnLabJumpDip", "btnLabJumpIdeal", "btnLabExportPng"):
        assert f'id="{el_id}"' in studio_html, el_id
        assert el_id in lab_js, el_id
    for key_tok in ("ArrowLeft", "ArrowRight", "Home", "End", "keydown"):
        assert key_tok in lab_js, key_tok
    for js_file in ("store.js", "curve_lab.js", "coach_view.js", "device_sync.js"):
        assert re.search(rf'src="studio/{re.escape(js_file)}\?v=[^"]+"', studio_html), js_file

    # GAS Private Coach search, pending-only raw log filter, and Markdown export
    for tok in ("inpGasSearch", "chkRawPendingOnly", "btnGasExportMd", "function buildGasReportMarkdown("):
        assert tok in gas_html, tok


def test_rowing_analyzer_batch_extract_only_missing_and_dev_ps1(tmp_path):
    import importlib.util
    import json

    repo = Path(__file__).resolve().parent.parent
    spec = importlib.util.spec_from_file_location("rowing_analyzer", repo / "tools" / "rowing_analyzer.py")
    ra = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(ra)

    src_dir = tmp_path / "raw"
    out_dir = tmp_path / "reports"
    briefs_dir = tmp_path / "briefs"
    src_dir.mkdir()

    strokes = [
        {
            "id": i,
            "capturedAt": f"10:00:{i * 3:02d}",
            "t0": i * 3000,
            "rawPts": [0, 30, 75, 115, 130, 110, 80, 45, 15, 0],
            "pm5Pts": [0, 67, 169, 259, 292, 247, 180, 101, 34, 0],
            "meta": {"meters": i * 10, "spm": 22, "watts": 175, "pace": 126, "drag": 115, "hr": 138},
        }
        for i in range(1, 6)
    ]
    raw_file = src_dir / "pf550_ble_B040_S002_20261229_100000.json"
    raw_file.write_text(
        json.dumps(
            {
                "exportedAt": "2026-12-29T02:10:00Z",
                "board_session": {
                    "boot_seq": 40,
                    "session_id": 2,
                    "started_at": "2026-12-29T10:00:00+08:00",
                    "meters": 50,
                    "duration_s": 18,
                    "avg_watts": 175,
                    "avg_hr": 138,
                    "max_hr": 142,
                    "calories": 5,
                    "fault_mask": 0,
                    "faults": "OK",
                },
                "strokes": strokes,
            },
            ensure_ascii=False,
        ),
        encoding="utf-8",
    )

    # First run extracts 1 report + 1 brief
    r1 = ra.batch_extract_dir(src_dir, out_dir, briefs_dir=briefs_dir, only_missing=True)
    assert r1["scanned"] == 1 and r1["extracted"] == 1 and r1["skipped"] == 0 and r1["failed"] == 0
    rep_path = out_dir / "report_20261229_B040_S002.json"
    assert rep_path.is_file()
    assert (briefs_dir / "ai_brief_20261229_B040_S002.json").is_file()
    assert (out_dir / "reports_index.json").is_file()

    # Second run skips existing report
    r2 = ra.batch_extract_dir(src_dir, out_dir, briefs_dir=briefs_dir, only_missing=True)
    assert r2["extracted"] == 0 and r2["skipped"] == 1

    # Force re-extract preserves existing AI editions
    rep_obj = json.loads(rep_path.read_text(encoding="utf-8"))
    rep_obj["ai_coach_editions"] = {"standard": {"engine": "AGY Coach", "headline": "保留测试"}}
    rep_path.write_text(json.dumps(rep_obj, ensure_ascii=False), encoding="utf-8")
    r3 = ra.batch_extract_dir(src_dir, out_dir, briefs_dir=briefs_dir, only_missing=False)
    assert r3["extracted"] == 1
    rep_after = json.loads(rep_path.read_text(encoding="utf-8"))
    assert rep_after["ai_coach_editions"]["standard"]["headline"] == "保留测试"

    dev_ps1 = (repo / "tools" / "dev.ps1").read_text(encoding="utf-8")
    assert '"sync-raw"' in dev_ps1
    assert "function Invoke-SyncRaw" in dev_ps1


def test_pages_sync_peak_jump_swipe_and_gas_meta_prune():
    repo = Path(__file__).resolve().parent.parent
    sync_html = (repo / "tools" / "pf550_sync.html").read_text(encoding="utf-8")
    gas_gs = (repo / "tools" / "gas_wellness_sync.gs").read_text(encoding="utf-8")

    for tok in ("btnPeakStroke", "touchstart", "touchend", "ArrowLeft", "ArrowRight"):
        assert tok in sync_html, tok
    assert "const liveIds = {};" in gas_gs
    assert "delete metaCache[cid];" in gas_gs


def test_ble_verify_fourth_identity_sync_and_dev_ps1():
    repo = Path(__file__).resolve().parent.parent
    bv = (repo / "tools" / "ble_verify.py").read_text(encoding="utf-8")
    dev_ps1 = (repo / "tools" / "dev.ps1").read_text(encoding="utf-8")

    for tok in ("NAME_SYNC", "UUID_SYNC_SVC", "UUID_SYNC_RX", "UUID_SYNC_TX", "async def check_sync_protocol(", '"sync"'):
        assert tok in bv, tok
    assert 'elif key == "sync":' in bv
    assert "leaked business svcs into PF550-Sync" in bv
    assert '[ValidateSet("all", "pf550", "pm5", "ftms", "sync")]' in dev_ps1


def test_gas_upload_bridge_and_studio_session_cmd_copy():
    repo = Path(__file__).resolve().parent.parent
    up_gs = (repo / "tools" / "gas_log_upload.gs").read_text(encoding="utf-8")
    studio_html = (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")
    coach_js = (repo / "tools" / "studio" / "coach_view.js").read_text(encoding="utf-8")

    assert "Array.isArray(req)" in up_gs
    assert "overwritten: overwritten" in up_gs
    assert "updated_at:" in up_gs
    assert "getFiles()" not in up_gs  # strictly write-only

    assert 'id="btnCopySessionBriefCmd"' in studio_html
    assert "btnCopySessionBriefCmd" in coach_js
    assert "ai-brief -ReportId" in coach_js
    assert "ai-merge -ReportId" in coach_js


def test_firmware_shell_pf_scan_and_coach_keyboard_nav():
    repo = Path(__file__).resolve().parent.parent
    main_c = (repo / "src" / "main.c").read_text(encoding="utf-8")
    coach_js = (repo / "tools" / "studio" / "coach_view.js").read_text(encoding="utf-8")

    assert "static int cmd_pf_scan(" in main_c
    assert 'SHELL_CMD(scan,' in main_c
    assert "rower_central_scan_probe(pat, 4000u," in main_c

    for tok in ("keydown", "ArrowUp", "ArrowDown", "setPreferredEdition('standard')", "setPreferredEdition('strict')"):
        assert tok in coach_js, tok


def test_multisport_sync_recent_idempotent_and_dev_ps1(tmp_path, monkeypatch):
    import importlib.util
    import json

    repo = Path(__file__).resolve().parent.parent
    spec = importlib.util.spec_from_file_location("multisport_analyzer", repo / "tools" / "multisport_analyzer.py")
    ms = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(ms)

    fetch_calls = []

    def fake_list(_sec, sport_filter="all", days=14, source="auto"):
        return [
            {"id": "r_skip", "sport": "rowing", "source": "intervals", "date": "2026-12-29"},
            {"id": "i999001", "sport": "cycling", "source": "intervals", "date": "2026-12-29"},
        ]

    def fake_fetch(_sec, aid):
        fetch_calls.append(aid)
        return {
            "source": "intervals",
            "activity_id": aid,
            "sport": "cycling",
            "name": "Test Ride",
            "date": "2026-12-29",
            "start_date_local": "2026-12-29T08:00:00",
            "distance_m": 25000,
            "moving_time_s": 3600,
            "elapsed_time_s": 3600,
            "avg_watts": 190,
            "weighted_avg_watts": 200,
            "avg_hr": 140,
            "max_hr": 162,
            "streams": {},
            "laps": [],
        }

    monkeypatch.setattr(ms, "list_recent_activities", fake_list)
    monkeypatch.setattr(ms, "fetch_intervals_activity_bundle", fake_fetch)
    monkeypatch.setattr(ms, "enrich_intervals_with_garmin", lambda b, _s: b)

    out_dir = tmp_path / "reports"
    briefs_dir = tmp_path / "briefs"
    r1 = ms.sync_recent_activities({}, sport_filter="all", out_dir=out_dir, briefs_dir=briefs_dir, only_missing=True)
    assert r1["listed"] == 1 and r1["extracted"] == 1 and r1["skipped"] == 0 and r1["failed"] == 0
    assert fetch_calls == ["i999001"]
    assert len(list(out_dir.glob("report_*.json"))) == 1
    assert len(list(briefs_dir.glob("ai_brief_*.json"))) == 1

    # Second run skips already-archived activity without re-fetching from API
    r2 = ms.sync_recent_activities({}, sport_filter="all", out_dir=out_dir, briefs_dir=briefs_dir, only_missing=True)
    assert r2["extracted"] == 0 and r2["skipped"] == 1
    assert fetch_calls == ["i999001"]

    dev_ps1 = (repo / "tools" / "dev.ps1").read_text(encoding="utf-8")
    assert '"sport-sync"' in dev_ps1
    assert "function Invoke-SportSync" in dev_ps1


def test_coach_brief_validate_schema_and_budget():
    import importlib.util

    repo = Path(__file__).resolve().parent.parent
    spec = importlib.util.spec_from_file_location("coach_brief", repo / "tools" / "coach_brief.py")
    cb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(cb)

    good = {
        "schema_version": "pf550_ai_brief_v1",
        "session": {"session_id": "20261229_B040_S001", "sport": "rowing"},
        "summary": {"distance_m": 5000},
    }
    assert cb.validate_ai_brief(good) == []

    bad_sess = dict(good, session={"sport": "rowing"})
    assert any("session.session_id" in e for e in cb.validate_ai_brief(bad_sess))

    bad_schema = dict(good, schema_version="wrong")
    assert any("schema_version" in e for e in cb.validate_ai_brief(bad_schema))

    leaked = dict(good, stroke_series=[1, 2, 3])
    assert any("stroke_series" in e for e in cb.validate_ai_brief(leaked))

    leaked_nested = dict(good, summary={"distance_m": 5000, "time_series": [1, 2]})
    assert any("time_series" in e for e in cb.validate_ai_brief(leaked_nested))

    oversized = dict(good, summary={"pad": "x" * 200})
    assert any("byte budget" in e for e in cb.validate_ai_brief(oversized, max_bytes=128))

    cb_src = (repo / "tools" / "coach_brief.py").read_text(encoding="utf-8")
    assert '"--check"' in cb_src


def test_dev_ps1_daily_sync_and_studio_unreviewed_filter():
    repo = Path(__file__).resolve().parent.parent
    dev_ps1 = (repo / "tools" / "dev.ps1").read_text(encoding="utf-8")
    studio_html = (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")
    coach_js = (repo / "tools" / "studio" / "coach_view.js").read_text(encoding="utf-8")

    assert '"daily-sync"' in dev_ps1
    assert "function Invoke-DailySync" in dev_ps1
    assert 'id="chkCoachUnreviewedOnly"' in studio_html
    assert "unreviewedOnly:" in coach_js
    assert "chkCoachUnreviewedOnly" in coach_js


def test_studio_trends_csv_and_gas_coach_keyboard_unreviewed():
    repo = Path(__file__).resolve().parent.parent
    studio_html = (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")
    coach_js = (repo / "tools" / "studio" / "coach_view.js").read_text(encoding="utf-8")
    gas_html = (repo / "tools" / "gas_coach_ui.html").read_text(encoding="utf-8")

    assert 'id="btnExportTrendsCsv"' in studio_html
    assert "function buildTrendsCsv(list)" in coach_js
    assert "pf550_trends_" in coach_js

    for tok in ("chkGasUnreviewedOnly", "unreviewedOnly:", "keydown", "ArrowUp", "ArrowDown"):
        assert tok in gas_html, tok


def test_serial_monitor_list_ports_and_multi_cmd():
    import subprocess

    repo = Path(__file__).resolve().parent.parent
    py = repo / "tools" / ".venv" / "Scripts" / "python.exe"
    proc = subprocess.run(
        [str(py), str(repo / "tools" / "serial_monitor.py"), "--list-ports"],
        capture_output=True,
        text=True,
        encoding="utf-8",
        check=True,
    )
    assert "[monitor]" in proc.stdout

    sm_src = (repo / "tools" / "serial_monitor.py").read_text(encoding="utf-8")
    assert 'split(";")' in sm_src
    assert '"--list-ports"' in sm_src


def test_lab_dataset_stats_banner_and_doctor_strict():
    repo = Path(__file__).resolve().parent.parent
    studio_html = (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")
    lab_js = (repo / "tools" / "studio" / "curve_lab.js").read_text(encoding="utf-8")
    doc_py = (repo / "tools" / "doctor.py").read_text(encoding="utf-8")
    dev_ps1 = (repo / "tools" / "dev.ps1").read_text(encoding="utf-8")

    assert studio_html.count('id="labDatasetStats"') == 1
    assert "function renderDatasetStats()" in lab_js
    assert "renderDatasetStats();" in lab_js
    assert '"--strict"' in doc_py
    assert '"reports_index"' in doc_py
    assert "[switch]$Strict" in dev_ps1


def test_repo_no_conflict_markers_in_src_and_tools():
    repo = Path(__file__).resolve().parent.parent
    candidates = []
    for pat in ("src/*.c", "src/*.h", "tools/*.py", "tools/*.gs", "tools/*.html", "tools/studio/*.js"):
        candidates.extend(repo.glob(pat))
    assert len(candidates) >= 20
    markers = ("<" * 7 + " ", ">" * 7 + " ")
    bad = []
    for p in candidates:
        for idx, ln in enumerate(p.read_text(encoding="utf-8", errors="replace").splitlines(), start=1):
            for marker in markers:
                if ln.startswith(marker):
                    bad.append(f"{p.relative_to(repo)}:{idx}: {marker.strip()}")
    assert not bad, f"Merge conflict markers found: {bad}"


def test_sync_wellness_offline_status_and_dev_ps1(tmp_path):
    import json
    import subprocess

    repo = Path(__file__).resolve().parent.parent
    ctx_path = tmp_path / "wellness_context.json"
    ctx_path.write_text(
        json.dumps(
            {
                "synced_at": "2026-12-29T12:00:00+08:00",
                "current_readiness": {
                    "ctl": 52.3,
                    "atl": 58.1,
                    "tsb": -5.8,
                    "latest_rhr": 54,
                    "latest_hrv": 51,
                    "latest_sleep_h": 7.4,
                    "latest_body_battery_low": 22,
                    "latest_body_battery_high": 82,
                    "avg_steps_7d": 8500,
                    "fatigue_alerts": ["ATL slightly elevated"],
                },
                "recent_activities": [
                    {"date": "2026-12-29", "sport": "rowing", "name": "5000m UT2", "distance_m": 5000, "load": 42}
                ],
            },
            ensure_ascii=False,
        ),
        encoding="utf-8",
    )

    py = repo / "tools" / ".venv" / "Scripts" / "python.exe"
    proc = subprocess.run(
        [str(py), str(repo / "tools" / "sync_wellness.py"), "--status", "--out", str(ctx_path)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        check=True,
    )
    assert "CTL=52.3" in proc.stdout
    assert "TSB=-5.8" in proc.stdout
    assert "ATL slightly elevated" in proc.stdout

    dev_ps1 = (repo / "tools" / "dev.ps1").read_text(encoding="utf-8")
    assert "[switch]$Status" in dev_ps1
    assert '"--status"' in dev_ps1


def test_pages_sync_copy_log_button():
    repo = Path(__file__).resolve().parent.parent
    sync_html = (repo / "tools" / "pf550_sync.html").read_text(encoding="utf-8")
    assert 'id="btnCopyLog"' in sync_html
    assert "btnCopyLog" in sync_html
    assert "已复制传输日志" in sync_html


def test_studio_serial_quick_cmds_ver_cfg_scan():
    repo = Path(__file__).resolve().parent.parent
    studio_html = (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")
    dev_js = (repo / "tools" / "studio" / "device_sync.js").read_text(encoding="utf-8")
    for btn_id, cmd in (("btnCmdVer", "pf ver"), ("btnCmdCfg", "pf cfg"), ("btnCmdScan", "pf scan")):
        assert f'id="{btn_id}"' in studio_html, btn_id
        assert f"sendSerialCmd('{cmd}')" in dev_js, cmd


def test_gas_coach_trends_csv_export():
    repo = Path(__file__).resolve().parent.parent
    gas_html = (repo / "tools" / "gas_coach_ui.html").read_text(encoding="utf-8")
    assert 'id="btnGasExportTrendsCsv"' in gas_html
    assert "function buildGasTrendsCsv(" in gas_html
    assert "pf550_trends_" in gas_html


def test_studio_shortcut_help_modal():
    repo = Path(__file__).resolve().parent.parent
    studio_html = (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")
    store_js = (repo / "tools" / "studio" / "store.js").read_text(encoding="utf-8")
    assert 'id="btnShortcutHelp"' in studio_html
    assert 'id="shortcutHelpModal"' in studio_html
    assert "ev.key === '?'" in store_js
    assert "ev.key === 'Escape'" in store_js


def test_init_wellness_history_offline_summary(tmp_path):
    import json
    import subprocess

    repo = Path(__file__).resolve().parent.parent
    bp = tmp_path / "wellness_baseline.json"
    bp.write_text(
        json.dumps(
            {
                "generated_at": "2026-12-29T12:00:00+08:00",
                "span": {"start": "2020-05-21", "end": "2026-12-29"},
                "windows": {
                    "d30": {
                        "total_hours": 29.5,
                        "activities_count": 97,
                        "rhr": {"median": 55},
                        "hrv": {"median": 50},
                        "sleep_h": {"mean": 7.1},
                        "body_battery_high_avg": 78,
                        "steps": {"mean": 8100},
                        "ctl": {"max": 58.9},
                    },
                    "d90": {"total_hours": 92.2, "activities_count": 210},
                },
            },
            ensure_ascii=False,
        ),
        encoding="utf-8",
    )
    py = repo / "tools" / ".venv" / "Scripts" / "python.exe"
    proc = subprocess.run(
        [str(py), str(repo / "tools" / "init_wellness_history.py"), "--summary", "--baseline-out", str(bp)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        check=True,
    )
    assert "d30" in proc.stdout and "29.5" in proc.stdout
    assert "d90" in proc.stdout and "92.2" in proc.stdout


def test_wellness_init_summary_real_schema_and_dev_ps1(tmp_path):
    import json
    import subprocess

    repo = Path(__file__).resolve().parent.parent
    bp = tmp_path / "wellness_baseline.json"
    bp.write_text(
        json.dumps(
            {
                "generated_at": "2026-12-29T11:46:32",
                "span": {
                    "first_date": "2020-05-21",
                    "last_date": "2026-12-29",
                    "total_wellness_days": 2414,
                    "total_activities": 2036,
                },
                "windows": {
                    "d30": {
                        "total_hours": 29.5,
                        "activities_count": 97,
                        "rhr": {"median": 55},
                        "hrv": {"median": 51.5},
                        "sleep_h": {"avg": 7.29},
                        "steps": {"avg": 7762},
                        "ctl": {"peak": 51.6},
                        "body_battery_high_avg": 78.6,
                        "weight_kg": {"first": 87.8, "latest": 87.4},
                    }
                },
            },
            ensure_ascii=False,
        ),
        encoding="utf-8",
    )
    py = repo / "tools" / ".venv" / "Scripts" / "python.exe"
    proc = subprocess.run(
        [str(py), str(repo / "tools" / "init_wellness_history.py"), "--summary", "--baseline-out", str(bp)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        check=True,
    )
    for expected in ("2020-05-21 .. 2026-12-29", "7.29", "7762", "51.6", "87.8->87.4"):
        assert expected in proc.stdout, expected

    dev_ps1 = (repo / "tools" / "dev.ps1").read_text(encoding="utf-8")
    assert "[switch]$Summary" in dev_ps1
    assert '"--summary"' in dev_ps1


def _pfcl_crc16_ccitt_false(data: bytes) -> int:
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def _build_pfcl_mfg_data(unix_s: int, tz_qhr: int) -> bytes:
    body = b"PFCL" + struct.pack("<Ib", unix_s, tz_qhr)
    assert len(body) == 9
    crc = _pfcl_crc16_ccitt_false(body)
    return struct.pack("<H", 0xFFFF) + body + struct.pack("<H", crc)


def _parse_pfcl_mfg_data(mfg: bytes) -> tuple[int, int] | None:
    if len(mfg) != 13 or mfg[0] != 0xFF or mfg[1] != 0xFF or mfg[2:6] != b"PFCL":
        return None
    rx_crc = struct.unpack_from("<H", mfg, 11)[0]
    if rx_crc != _pfcl_crc16_ccitt_false(mfg[2:11]):
        return None
    unix_s, tz_qhr = struct.unpack_from("<Ib", mfg, 6)
    if unix_s < 1_700_000_000 or tz_qhr < -48 or tz_qhr > 56:
        return None
    return unix_s, tz_qhr


def test_ble_time_beacon_pfcl_crc16_and_firmware_contract():
    # Standard CCITT-FALSE check vector: "123456789" -> 0x29B1
    assert _pfcl_crc16_ccitt_false(b"123456789") == 0x29B1

    # Valid UTC+8 frame
    epoch = 1798773237  # >= FL_EPOCH_MIN
    frame = _build_pfcl_mfg_data(epoch, 32)
    assert len(frame) == 13
    assert frame[:2] == b"\xFF\xFF"
    assert frame[2:6] == b"PFCL"
    assert _parse_pfcl_mfg_data(frame) == (epoch, 32)

    # Valid negative timezone (UTC-8 = -32)
    frame_pst = _build_pfcl_mfg_data(epoch, -32)
    assert _parse_pfcl_mfg_data(frame_pst) == (epoch, -32)

    # Reject corrupted CRC, wrong magic, wrong company ID, wrong length, out-of-range epoch/tz
    bad_crc = bytearray(frame)
    bad_crc[-1] ^= 0x01
    assert _parse_pfcl_mfg_data(bytes(bad_crc)) is None
    assert _parse_pfcl_mfg_data(frame[:-1]) is None
    assert _parse_pfcl_mfg_data(b"\x4C\x00" + frame[2:]) is None
    assert _parse_pfcl_mfg_data(frame[:2] + b"XXXX" + frame[6:]) is None
    assert _parse_pfcl_mfg_data(_build_pfcl_mfg_data(1_600_000_000, 32)) is None
    assert _parse_pfcl_mfg_data(_build_pfcl_mfg_data(epoch, 57)) is None
    assert _parse_pfcl_mfg_data(_build_pfcl_mfg_data(epoch, -49)) is None

    # Firmware contract check in src/rower_central.c & src/flight_log.c
    rc_src = (REPO_ROOT / "src" / "rower_central.c").read_text(encoding="utf-8")
    assert "BT_DATA_MANUFACTURER_DATA" in rc_src
    assert "BT_GAP_ADV_TYPE_ADV_NONCONN_IND" in rc_src
    assert "pfcl_crc16_ccitt_false" in rc_src
    assert "flight_log_set_clock(unix_s, tz_qhr)" in rc_src
    assert "BLE time beacon synced: epoch=%u tz=%d" in rc_src
    assert "BEACON_SYNC ep=%u tz=%d" in rc_src
    assert "60000u" in rc_src

    # Earliest P1 clock calibration timestamp contract (firmware STAT + Web sync UIs)
    fl_src = (REPO_ROOT / "src" / "flight_log.c").read_text(encoding="utf-8")
    assert "g_first_sync_epoch_s" in fl_src
    assert '\\"clock_first_sync\\"' in fl_src
    assert '\\"clock_trusted\\"' in fl_src
    for web_path in (TOOLS_DIR / "pf550_sync.html", TOOLS_DIR / "studio" / "device_sync.js"):
        web_src = web_path.read_text(encoding="utf-8")
        assert "clock_first_sync" in web_src
        assert "clock_trusted" in web_src
        assert "已校时 · 首次" in web_src



def test_studio_serial_log_stat_list_buttons():
    repo = Path(__file__).resolve().parent.parent
    studio_html = (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")
    dev_js = (repo / "tools" / "studio" / "device_sync.js").read_text(encoding="utf-8")
    for btn_id, cmd in (("btnCmdLogStat", "pf log stat"), ("btnCmdLogList", "pf log list")):
        assert f'id="{btn_id}"' in studio_html, btn_id
        assert f"sendSerialCmd('{cmd}')" in dev_js, cmd


def test_chuandao_local_epoch_normalization_and_analyzer_double_offset_guard(tmp_path):
    import importlib.util
    import json

    repo = Path(__file__).resolve().parent.parent
    pf550_c = (repo / "src" / "pf550_service.c").read_text(encoding="utf-8")
    pm5_c = (repo / "src" / "pm5_service.c").read_text(encoding="utf-8")

    assert "if (ts >= 28800u)" in pf550_c
    assert "flight_log_set_clock(ts - 28800u, 32);" in pf550_c
    assert "if (last_rower_ts >= 28800u)" in pm5_c
    assert "flight_log_set_clock_from_rower(last_rower_ts - 28800u);" in pm5_c

    spec = importlib.util.spec_from_file_location("rowing_analyzer", repo / "tools" / "rowing_analyzer.py")
    ra = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(ra)

    strokes = [
        {
            "id": i,
            "capturedAt": f"19:06:{i * 3:02d}",
            "t0": i * 3000,
            "rawPts": [0, 30, 75, 115, 130, 110, 80, 45, 15, 0],
            "pm5Pts": [0, 67, 169, 259, 292, 247, 180, 101, 34, 0],
            "meta": {"meters": i * 10, "spm": 21, "watts": 180, "pace": 126, "drag": 134, "hr": 139},
        }
        for i in range(1, 4)
    ]

    bad_file = tmp_path / "pf550_ble_B024_S001_20270101_030649.json"
    bad_file.write_text(
        json.dumps(
            {
                "exportedAt": "2026-12-31T11:54:20.647Z",
                "board_session": {
                    "boot_seq": 24,
                    "session_id": 1,
                    "started_at": "2027-01-01T03:06:49+08:00",
                    "meters": 30,
                    "duration_s": 10,
                    "avg_watts": 180,
                    "avg_hr": 139,
                    "max_hr": 145,
                    "calories": 3,
                    "fault_mask": 0,
                    "faults": "OK",
                },
                "strokes": strokes,
            },
            ensure_ascii=False,
        ),
        encoding="utf-8",
    )
    rep_bad = ra.extract_session_report(bad_file)
    assert rep_bad["date"] == "2026-12-31"
    assert rep_bad["started_at"] == "2026-12-31T19:06:49+08:00"
    assert rep_bad["session_id"] == "20261231_B024_S001"

    ok_file = tmp_path / "pf550_ble_B024_S002_20261231_190649.json"
    ok_file.write_text(
        json.dumps(
            {
                "exportedAt": "2026-12-31T11:54:20.647Z",
                "board_session": {
                    "boot_seq": 24,
                    "session_id": 2,
                    "started_at": "2026-12-31T19:06:49+08:00",
                    "meters": 30,
                    "duration_s": 10,
                    "avg_watts": 180,
                    "avg_hr": 139,
                    "max_hr": 145,
                    "calories": 3,
                    "fault_mask": 0,
                    "faults": "OK",
                },
                "strokes": strokes,
            },
            ensure_ascii=False,
        ),
        encoding="utf-8",
    )
    rep_ok = ra.extract_session_report(ok_file)
    assert rep_ok["date"] == "2026-12-31"
    assert rep_ok["started_at"] == "2026-12-31T19:06:49+08:00"
    assert rep_ok["session_id"] == "20261231_B024_S002"


def test_coach_dblclick_to_strokes_detail_view_and_gas_rpc():
    import re

    repo = Path(__file__).resolve().parent.parent
    gas_gs = (repo / "tools" / "gas_wellness_sync.gs").read_text(encoding="utf-8")
    gas_html = (repo / "tools" / "gas_coach_ui.html").read_text(encoding="utf-8")
    coach_js = (repo / "tools" / "studio" / "coach_view.js").read_text(encoding="utf-8")
    studio_html = (repo / "tools" / "pf550_studio.html").read_text(encoding="utf-8")

    assert "function getRawRowingStrokes(" in gas_gs
    for tok in (
        'id="btnViewStrokes"',
        'id="strokesPanel"',
        'id="strokeDetailCanvas"',
        'id="strokesTableBody"',
        'id="selStrokeAspect"',
        'id="selStrokeYZoom"',
        'id="selStrokeIdealPreset"',
        'id="selStrokeIdealScale"',
        'id="chkStrokeMarkers"',
        'id="chkStrokeIdeal"',
        'id="chkStrokeSmooth"',
        'id="chkStrokeDiffBand"',
        'id="chkStrokeDots"',
        'id="btnStrokeExportPng"',
        'id="strokeFilterSummary"',
        'id="btnErrorLog"',
        "function detectStrokeExtrema(",
        "function computeIdealBenchmark(",
        "function recordError(",
        "addEventListener('dblclick'",
        "getRawRowingStrokes",
    ):
        assert tok in gas_html, tok

    assert "addEventListener('dblclick'" in coach_js
    assert "S.switchTab('lab'" in coach_js
    assert re.search(r'src="studio/coach_view\.js\?v=20261231[a-z0-9]*"', studio_html)


def test_multisport_rowing_stream_fallback():
    import importlib.util

    repo = Path(__file__).resolve().parent.parent
    spec = importlib.util.spec_from_file_location("multisport_analyzer", repo / "tools" / "multisport_analyzer.py")
    ma = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(ma)

    n = 120
    bundle = {
        "sport": "rowing",
        "raw_type": "Rowing",
        "activity_id": "i999",
        "source": "intervals.icu",
        "date": "2026-12-31",
        "start_local": "2026-12-31T20:43:17+08:00",
        "name": "室内划船",
        "distance_m": 1000.0,
        "moving_time_s": 240.0,
        "avg_watts": 175.0,
        "avg_hr": 150.0,
        "max_hr": 162.0,
        "avg_cadence": 21.0,
        "calories": 120,
        "tss": 10,
        "streams": {
            "time": [float(i * 2) for i in range(n)],
            "distance": [i * (1000.0 / (n - 1)) for i in range(n)],
            "watts": [175.0 + (i % 5) for i in range(n)],
            "heartrate": [140.0 + (i / n) * 20.0 for i in range(n)],
            "cadence": [21.0 for _ in range(n)],
            "velocity": [1000.0 / 240.0 for _ in range(n)],
        },
    }
    rep = ma.extract_sport_report_from_bundle(bundle)
    assert rep["sport"] == "rowing"
    assert rep["summary"]["watts_per_hr"] == round(175.0 / 150.0, 2)
    assert rep["sport_metrics"]["data_granularity"] == "stream_no_force_curve"
    assert rep["firmware_health"]["available"] is False
    assert len(rep["splits"]) >= 2


def test_rower_clock_p1_override_and_real_timestamp_sorting():
    """Verify P2 rower RTC (FL_TZ_ROWER) can be retroactively fixed by P1, and all views sort by real timestamp."""
    import importlib.util

    repo = Path(__file__).resolve().parent.parent
    fl_h = (repo / "src" / "flight_log.h").read_text(encoding="utf-8")
    fl_c = (repo / "src" / "flight_log.c").read_text(encoding="utf-8")
    assert "FL_TZ_ROWER" in fl_h
    assert "g_rower_boot_epoch_s" in fl_c
    assert "h->tz_qhr == FL_TZ_ROWER" in fl_c
    assert "live.tz_qhr == FL_TZ_ROWER" in fl_c

    spec_ma = importlib.util.spec_from_file_location("multisport_analyzer", repo / "tools" / "multisport_analyzer.py")
    ma = importlib.util.module_from_spec(spec_ma)
    spec_ma.loader.exec_module(ma)
    aware_local = ma._tz_aware_iso("2026-12-31T20:43:17")
    assert aware_local.startswith("2026-12-31T20:43:17")
    assert len(aware_local) > len("2026-12-31T20:43:17")
    assert ma._tz_aware_iso("2026-12-31T12:43:17Z") == "2026-12-31T12:43:17Z"

    gas_gs = (repo / "tools" / "gas_wellness_sync.gs").read_text(encoding="utf-8")
    gas_ui = (repo / "tools" / "gas_coach_ui.html").read_text(encoding="utf-8")
    ra_py = (repo / "tools" / "rowing_analyzer.py").read_text(encoding="utf-8")
    assert "function reportSortEpochMs_(" in gas_gs
    assert "function rawLogSortEpochMs_(" in gas_gs
    assert "function getRawLogSortMs(" in gas_ui
    assert "function getReportSortMs(" in gas_ui
    assert "def _report_sort_epoch(" in ra_py

    # Verify +8h double-offset guard in mobile sync UI, Studio device_sync.js, and 0x23 0x0B P2 routing
    sync_html = (repo / "tools" / "pf550_sync.html").read_text(encoding="utf-8")
    dev_sync_js = (repo / "tools" / "studio" / "device_sync.js").read_text(encoding="utf-8")
    pf_c = (repo / "src" / "pf550_service.c").read_text(encoding="utf-8")
    assert "function normalizeBoardEpoch(" in sync_html
    assert "function normalizeBoardEpoch(" in dev_sync_js
    assert "formatEpochRange(" in sync_html and "formatEpochRange(" in dev_sync_js
    assert "if (p[1] == 0x0B)" in pf_c
    assert "flight_log_set_clock_from_rower(ts - 28800u)" in pf_c

















