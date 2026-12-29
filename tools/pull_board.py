#!/usr/bin/env python3
r"""
PF550_Z Offline COACH Blackbox USB Puller
-----------------------------------------
Connects to an nRF52840 board running PF550_Z [COACH] profile over USB serial,
displays 128 KB Flash usage, pulls stored per-stroke force-curve sessions via
`pf log dump <id>`, converts them to Force Curve Lab JSON + Coach Dashboard
reports, and rebuilds tools/coach_reports/reports_index.json & reports_bundle.js.

Usage:
  .\tools\dev.ps1 pull
  .\tools\dev.ps1 pull -SessionId 3
  python tools/pull_board.py --port COM14
"""

from __future__ import annotations

import argparse
import asyncio
import importlib.util
import json
import re
import struct
import sys
import time
import zlib
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

import serial
from serial.tools import list_ports

PF_SYNC_SVC_UUID = "7bc45900-23e8-4a1c-9f20-50463535305a"
PF_SYNC_RX_UUID  = "7bc45901-23e8-4a1c-9f20-50463535305a"
PF_SYNC_TX_UUID  = "7bc45902-23e8-4a1c-9f20-50463535305a"

SYNC_PKT_TEXT      = 0x01
SYNC_PKT_BIN_HDR   = 0x02
SYNC_PKT_BIN_DATA  = 0x03
SYNC_PKT_DONE      = 0x04
SYNC_PKT_EXIT_WARN = 0x05
SYNC_PKT_HELD_ACK  = 0x06

EXIT_REASON_NAMES = {
    1: "划船机表头上线",
    2: "新课程开始",
    3: "检测到拉桨动作",
}

FAULT_BITS = [
    (1 << 0, "ROWER_DISC"),
    (1 << 1, "SILENT_12S"),
    (1 << 2, "LINK_STALL"),
    (1 << 3, "STROKE_LAG"),
    (1 << 4, "Q_OVERFLOW"),
    (1 << 5, "MAIN_JITTER"),
    (1 << 6, "PERIPH_0x08"),
    (1 << 7, "HR_FROZEN"),
    (1 << 8, "MCU_RESET"),
]

ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
LIST_HDR_RE = re.compile(r"--- COACH-128K \((\d+) sessions, (\d+)/(\d+) pages = (\d+)%\) ---")
LIST_ROW_RE = re.compile(
    r"^\s*#(\d+)\s+B(\d+)\s+(\d+)s\s+(\d+)m\s+(\d+)W\s+(\d+)/(\d+)\s+(\d+)\s+(\d+)/(\d+)\s+"
    r"(\d+)\+(\d+)/(\d+)\s+(\d+)\s+(\d+)\s+\[([^\]]+)\]"
)
DEBUG_LIST_ROW_RE = re.compile(
    r"^\s*#(\d+)\s+B(\d+)\s+(\d+)s\s+(\d+)m\s+(\d+)W\s+(\d+)/(\d+)\s+(\d+)\s+([\d.]+)s\s+"
    r"(\d+)\+(\d+)/(\d+)\s+(\d+)\s+\[([^\]]+)\]"
)
DUMP_HDR_RE = re.compile(
    r"=== COACH Session #(\d+) \(Boot #(\d+), end=(\d+), rowerDisc=0x([0-9a-fA-F]+), "
    r"periphDisc=0x([0-9a-fA-F]+)(?:, ver=(\d+))?\) ==="
)
COACH_DPCM2_LUT = (-18, -9, -6, -5, -4, -3, -2, -1, 0, 1, 2, 3, 4, 5, 9, 18)
COACH_DPCM2_MAX_PTS = 78
DUMP_SUM_RE = re.compile(
    r"Summary:\s+(\d+)m \| (\d+)s \| (\d+) strokes \| avgW=(\d+) \| cal=(\d+) \| "
    r"HR=(\d+)/(\d+) \| drag=(\d+) \| rx=(\d+) tx=(\d+) drop=(\d+)/(\d+) skip=(\d+) \| "
    r"gapS=(\d+) interpP=(\d+)"
)
DUMP_FLT_RE = re.compile(
    r"Faults\s*:\s+\[([^\]]+)\] \| minDrx=(\d+) \| maxStrokeDt=([\d.]+)s \| records=(\d+)"
)
STROKE_ROW_RE = re.compile(
    r"^(\d+),(\d+),(\d+),(\d+),(\d+),(\d+),(\d+),(\d+),(\d+),(\d+),(\d+),(\d+),(\d+),(\d+),0x([0-9a-fA-F]+),([0-9a-fA-F]{80})$"
)

DEFAULT_VID = 0x2FE3


def strip_ansi(text: str) -> str:
    return ANSI_RE.sub("", text).replace("\r", "")


def find_zephyr_port(preferred: Optional[str] = None) -> Optional[str]:
    ports = list(list_ports.comports())
    if preferred:
        for p in ports:
            if p.device.upper() == preferred.upper():
                return p.device
        return None
    for p in ports:
        if p.vid == DEFAULT_VID:
            return p.device
    for p in ports:
        desc = f"{p.description or ''} {p.hwid or ''}".upper()
        if "VID:PID=2FE3" in desc or "VID_2FE3" in desc or "PF550" in desc:
            return p.device
    return None


def send_cmd(ser: serial.Serial, cmd: str, end_marker: Optional[str] = None, timeout_s: float = 4.0) -> str:
    ser.reset_input_buffer()
    ser.write((cmd + "\r\n").encode("utf-8"))
    ser.flush()
    buf = ""
    deadline = time.monotonic() + timeout_s
    last_rx = time.monotonic()
    while time.monotonic() < deadline:
        chunk = ser.read(ser.in_waiting or 1)
        if chunk:
            buf += strip_ansi(chunk.decode("utf-8", errors="replace"))
            last_rx = time.monotonic()
            if end_marker and end_marker in buf:
                time.sleep(0.08)
                rem = ser.read(ser.in_waiting or 0)
                if rem:
                    buf += strip_ansi(rem.decode("utf-8", errors="replace"))
                break
        else:
            if not end_marker and (time.monotonic() - last_rx) > 0.45 and buf:
                break
    return buf


def parse_coach_list(text: str) -> Dict[str, Any]:
    meta: Dict[str, Any] = {"sessions": [], "used_pages": 0, "total_pages": 32, "used_pct": 0}
    for raw in text.splitlines():
        line = strip_ansi(raw).strip()
        hm = LIST_HDR_RE.search(line)
        if hm:
            meta["used_pages"] = int(hm.group(2))
            meta["total_pages"] = int(hm.group(3))
            meta["used_pct"] = int(hm.group(4))
            continue
        rm = LIST_ROW_RE.match(line)
        if rm:
            meta["sessions"].append({
                "session_id": int(rm.group(1)),
                "boot_seq": int(rm.group(2)),
                "duration_s": int(rm.group(3)),
                "meters": int(rm.group(4)),
                "avg_watts": int(rm.group(5)),
                "avg_hr": int(rm.group(6)),
                "max_hr": int(rm.group(7)),
                "drag": int(rm.group(8)),
                "gap_strokes": int(rm.group(9)),
                "interp_points": int(rm.group(10)),
                "row_drops": int(rm.group(11)),
                "aux_drops": int(rm.group(12)),
                "pf550_skips": int(rm.group(13)),
                "strokes": int(rm.group(14)),
                "pages": int(rm.group(15)),
                "faults": rm.group(16),
            })
    return meta


def parse_debug_list(text: str) -> Dict[str, Any]:
    """Parse DEBUG profile B1/B2 session listing from `pf log list` / BLE `LIST`."""
    sessions: List[Dict[str, Any]] = []
    seen_ids = set()
    for raw in text.splitlines():
        line = strip_ansi(raw).strip()
        rm = DEBUG_LIST_ROW_RE.match(line)
        if rm:
            sid = int(rm.group(1))
            if sid in seen_ids:
                continue
            seen_ids.add(sid)
            sessions.append({
                "session_id": sid,
                "boot_seq": int(rm.group(2)),
                "duration_s": int(rm.group(3)),
                "meters": int(rm.group(4)),
                "avg_watts": int(rm.group(5)),
                "avg_hr": int(rm.group(6)),
                "max_hr": int(rm.group(7)),
                "min_drx": int(rm.group(8)),
                "max_stroke_dt_s": float(rm.group(9)),
                "row_drops": int(rm.group(10)),
                "aux_drops": int(rm.group(11)),
                "pf550_skips": int(rm.group(12)),
                "strokes": int(rm.group(13)),
                "faults": rm.group(14),
            })
    return {"sessions": sessions}


def decode_curve40(hex_str: str, peak_raw: int) -> List[int]:
    pts = []
    for i in range(0, 80, 2):
        q = int(hex_str[i:i + 2], 16)
        pts.append(int(round(peak_raw * q / 255.0)))
    return pts


def decode_curve_dpcm2(curve_bytes: bytes, peak_raw: int, raw_pts_cnt: int) -> List[int]:
    """Decode COACH v2 40-byte closed-loop 2nd-order 4-bit DPCM2 curve (up to 78 pts)."""
    n = min(raw_pts_cnt, COACH_DPCM2_MAX_PTS) if raw_pts_cnt >= 2 else COACH_DPCM2_MAX_PTS
    p2 = curve_bytes[0]
    p1 = curve_bytes[1]
    qs = [p2, p1]
    for k in range(n - 2):
        b = curve_bytes[2 + (k >> 1)]
        nib = ((b >> 4) & 0x0F) if (k & 1) else (b & 0x0F)
        pred = 2 * p1 - p2
        if pred < 0:
            pred = 0
        elif pred > 255:
            pred = 255
        cur = pred + COACH_DPCM2_LUT[nib]
        if cur < 0:
            cur = 0
        elif cur > 255:
            cur = 255
        qs.append(cur)
        p2, p1 = p1, cur
    return [int(round(peak_raw * q / 255.0)) for q in qs]


def parse_coach_dump(text: str, pull_time: Optional[datetime] = None) -> Dict[str, Any]:
    """Parse `pf log dump <id>` output from COACH firmware into Force Curve Lab JSON + board meta."""
    now = pull_time or datetime.now()
    header: Dict[str, Any] = {}
    strokes: List[Dict[str, Any]] = []
    any_flags = 0
    coach_ver = 1

    for raw in text.splitlines():
        line = strip_ansi(raw).strip()
        if not line:
            continue
        m = DUMP_HDR_RE.search(line)
        if m:
            coach_ver = int(m.group(6) or 1)
            header.update({
                "session_id": int(m.group(1)),
                "boot_seq": int(m.group(2)),
                "version": coach_ver,
                "end_reason": int(m.group(3)),
                "rower_disc_reason": int(m.group(4), 16),
                "periph_disc_reason": int(m.group(5), 16),
            })
            continue
        if line.endswith(",curve_v2_hex"):
            coach_ver = 2
            header["version"] = 2
            continue
        m = DUMP_SUM_RE.search(line)
        if m:
            header.update({
                "meters": int(m.group(1)),
                "duration_s": int(m.group(2)),
                "strokes_total": int(m.group(3)),
                "avg_watts": int(m.group(4)),
                "calories": int(m.group(5)),
                "avg_hr": int(m.group(6)),
                "max_hr": int(m.group(7)),
                "drag": int(m.group(8)),
                "rx_total": int(m.group(9)),
                "tx_total": int(m.group(10)),
                "row_drops": int(m.group(11)),
                "aux_drops": int(m.group(12)),
                "pf550_skips": int(m.group(13)),
                "gap_strokes": int(m.group(14)),
                "interp_points": int(m.group(15)),
            })
            continue
        m = DUMP_FLT_RE.search(line)
        if m:
            header.update({
                "faults": m.group(1),
                "min_drx": int(m.group(2)),
                "max_stroke_dt_s": float(m.group(3)),
                "records": int(m.group(4)),
            })
            continue
        m = STROKE_ROW_RE.match(line)
        if m:
            rel_sec = int(m.group(1))
            meters = int(m.group(2))
            watts = int(m.group(3))
            pace = int(m.group(4))
            spm = int(m.group(5))
            hr = int(m.group(6))
            drag = int(m.group(7))
            peak_raw = int(m.group(8))
            drive_ms = int(m.group(10))
            max_pos = int(m.group(11))
            raw_pts_cnt = int(m.group(12))
            gap_cnt = int(m.group(13))
            interp_cnt = int(m.group(14))
            flags = int(m.group(15), 16)
            curve_hex = m.group(16)
            any_flags |= flags

            if coach_ver >= 2:
                raw_pts = decode_curve_dpcm2(bytes.fromhex(curve_hex), peak_raw, raw_pts_cnt)
                src_label = f"nRF52840 COACH Flash (v2 {len(raw_pts)}pt)"
            else:
                raw_pts = decode_curve40(curve_hex, peak_raw)
                src_label = "nRF52840 COACH Flash (40pt)"
            t_label = (datetime(2000, 1, 1) + timedelta(seconds=rel_sec)).strftime("%H:%M:%S")
            strokes.append({
                "id": len(strokes) + 1,
                "source": src_label,
                "capturedAt": t_label,
                "driveMs": drive_ms,
                "pm5DriveMs": drive_ms,
                "pm5MaxPos": max_pos,
                "pm5Gap": gap_cnt,
                "pm5Interp": interp_cnt,
                "rawPts": raw_pts,
                "pm5Pts": None,
                "meta": {
                    "meters": meters,
                    "watts": watts,
                    "pace": pace,
                    "spm": spm,
                    "hr": hr,
                    "drag": drag,
                },
            })

    if not header.get("session_id") or not strokes:
        raise ValueError("No valid COACH session dump found in output")

    active_links = ["Rower"]
    if any_flags & (1 << 1):
        active_links.append("船道 PF-R550")
    if any_flags & (1 << 2):
        active_links.append("ErgData PM5")
    if any_flags & (1 << 3):
        active_links.append("FTMS")
    if any_flags & (1 << 4):
        active_links.append("ANT+ FE-C")
    if header.get("max_hr", 0) > 0:
        active_links.append("心率 HR")
    header["active_links"] = active_links

    return {
        "exportedAt": now.astimezone().isoformat(),
        "tool": "PF550_Z COACH Blackbox USB Puller",
        "board_session": header,
        "strokes": strokes,
    }


def load_analyzer_module():
    analyzer_path = Path(__file__).resolve().parent / "rowing_analyzer.py"
    spec = importlib.util.spec_from_file_location("rowing_analyzer", analyzer_path)
    mod = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(mod)
    return mod


def load_coach_brief_module():
    cb_path = Path(__file__).resolve().parent / "coach_brief.py"
    spec = importlib.util.spec_from_file_location("coach_brief", cb_path)
    mod = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(mod)
    return mod


def build_report_from_board_dump(dump_obj: Dict[str, Any], raw_json_path: Path, fw_ver: str) -> Dict[str, Any]:
    mod = load_analyzer_module()
    rep = mod.extract_session_report(raw_json_path, None)
    bs = dump_obj["board_session"]
    sid = bs["session_id"]
    boot = bs["boot_seq"]
    date_part = datetime.now().strftime("%Y%m%d")

    rep["session_id"] = f"{date_part}_B{boot:03d}_S{sid:03d}"
    rep["source_files"] = {"json": raw_json_path.name, "log": f"nRF52840 Flash B{boot} S#{sid}"}

    # Enrich summary & HR from onboard header + per-stroke HR
    s = rep["summary"]
    if bs.get("meters"):
        s["distance_m"] = bs["meters"]
    if bs.get("duration_s"):
        s["duration_sec"] = float(bs["duration_s"])
        s["duration_str"] = f"{bs['duration_s'] // 60}:{bs['duration_s'] % 60:02d}"
    if bs.get("avg_watts"):
        s["avg_watts"] = float(bs["avg_watts"])
    if bs.get("calories"):
        s["calories"] = bs["calories"]
    if bs.get("avg_hr"):
        s["avg_hr"] = float(bs["avg_hr"])
    if bs.get("max_hr"):
        s["max_hr"] = int(bs["max_hr"])
    if s["avg_hr"] > 0:
        s["watts_per_hr"] = round(s["avg_watts"] / s["avg_hr"], 2)

    # Also populate per-stroke HR in stroke_series (extract_session_report only pulls HR from .log)
    hr_by_id = {st["id"]: int((st.get("meta") or {}).get("hr") or 0) for st in dump_obj["strokes"]}
    for item in rep.get("stroke_series", []):
        if item.get("hr", 0) == 0 and hr_by_id.get(item["id"], 0) > 0:
            item["hr"] = hr_by_id[item["id"]]

    # Populate firmware_health directly from onboard session header!
    n_rec = max(1, len(dump_obj["strokes"]))
    gap_s = bs.get("gap_strokes", 0)
    drops = bs.get("row_drops", 0) + bs.get("aux_drops", 0)
    faults = bs.get("faults", "OK")
    grade = "EXCELLENT" if (faults == "OK" and drops == 0) else ("WARN" if drops > 0 or "DISC" in faults else "FAIR")
    rep["firmware_health"] = {
        "available": True,
        "log_file": f"COACH-128K B{boot} S#{sid}",
        "fw_version": fw_ver or "v3.4.2 [COACH]",
        "boot_num": boot,
        "health_grade": grade,
        "active_links": bs.get("active_links", ["Rower"]),
        "rx_frames_delta": bs.get("rx_total", 0),
        "pf550_tx_max": bs.get("tx_total", 0),
        "drop_rx": bs.get("row_drops", 0),
        "drop_tx": bs.get("aux_drops", 0),
        "wrn_err_count": 0 if faults == "OK" else 1,
        "disconnects": 1 if "ROWER_DISC" in faults else 0,
        "pm5_auto_ready": bs.get("end_reason", 0) == 0,
        "hdrs_total": n_rec,
        "gap_strokes": gap_s,
        "gap_rate_pct": round((gap_s / n_rec) * 100.0, 2),
        "interp_points": bs.get("interp_points", 0),
        "dt_gt_130_pct": 0.0,
        "max_dt_ms": 0,
        "faults": faults,
    }
    return rep


EPOCH_MIN = 1700000000


def format_fault_mask(mask: int) -> str:
    if mask == 0:
        return "OK"
    return "|".join(name for bit, name in FAULT_BITS if mask & bit) or f"0x{mask:04x}"


def epoch_to_iso(ts: int, tz_qhr: int) -> Optional[str]:
    if not ts or ts < EPOCH_MIN:
        return None
    if tz_qhr != -128:
        tz = timezone(timedelta(minutes=tz_qhr * 15))
    else:
        tz = datetime.now().astimezone().tzinfo or timezone.utc
    return datetime.fromtimestamp(ts, tz=tz).isoformat()


def find_missing_ranges(received_mask: List[bool], coalesce_gap: int = 3) -> List[Tuple[int, int]]:
    """Coalesce missing record indices into (start_idx, count) slices for targeted DUMP recovery."""
    raw: List[List[int]] = []
    i, n = 0, len(received_mask)
    while i < n:
        if received_mask[i]:
            i += 1
            continue
        s = i
        while i < n and not received_mask[i]:
            i += 1
        raw.append([s, i])
    merged: List[List[int]] = []
    for s, e in raw:
        if merged and s - merged[-1][1] <= coalesce_gap:
            merged[-1][1] = e
        else:
            merged.append([s, e])
    return [(s, e - s) for s, e in merged]


def session_file_stamp(start_epoch_s: int, tz_qhr: int = 32) -> str:
    """Return deterministic filename suffix from workout start time (or _unchecked / notime)."""
    if start_epoch_s >= EPOCH_MIN:
        base = datetime.fromtimestamp(start_epoch_s).strftime("%Y%m%d_%H%M%S")
        return f"{base}_unchecked" if int(tz_qhr) == -127 else base
    return "notime"


def unpack_sess_hdr64(hdr64: bytes) -> Dict[str, Any]:
    """Unpack 64-byte C struct fl_sess_hdr v3 (little-endian, native start_time & tz_qhr)."""
    if len(hdr64) != 64:
        raise ValueError(f"Expected 64B header, got {len(hdr64)}B")
    vals = struct.unpack("<IHHIHHHHHHHBBBBBBIIHHHHBBHHBbII", hdr64)
    (
        magic, session_id, boot_seq, start_time, version, fault_mask, duration_s, meters, strokes,
        avg_watts, cal, avg_hr, max_hr, min_drx, max_stroke_dt_ds, rower_disc, periph_disc,
        rx_total, tx_total, row_drops, aux_drops, pf550_skips, sample_count,
        samples_wrapped, end_reason, gap_strokes, interp_points, avg_drag, tz_qhr,
        data_crc32, hdr_crc32,
    ) = vals
    started_at = epoch_to_iso(start_time, tz_qhr)
    clock_status = "unchecked" if tz_qhr == -127 else ("trusted" if start_time >= EPOCH_MIN else "unsynced")
    return {
        "magic": magic,
        "session_id": session_id,
        "boot_seq": boot_seq,
        "start_epoch_s": start_time if start_time >= EPOCH_MIN else 0,
        "tz_qhr": tz_qhr,
        "clock_status": clock_status,
        "started_at": started_at,
        "version": version,
        "fault_mask": fault_mask,
        "faults": format_fault_mask(fault_mask),
        "duration_s": duration_s,
        "meters": meters,
        "strokes_total": strokes,
        "avg_watts": avg_watts,
        "calories": cal,
        "avg_hr": avg_hr,
        "max_hr": max_hr,
        "min_drx": min_drx,
        "max_stroke_dt_s": round(max_stroke_dt_ds / 10.0, 1),
        "rower_disc_reason": rower_disc,
        "periph_disc_reason": periph_disc,
        "rx_total": rx_total,
        "tx_total": tx_total,
        "row_drops": row_drops,
        "aux_drops": aux_drops,
        "pf550_skips": pf550_skips,
        "records": sample_count,
        "samples_wrapped": samples_wrapped,
        "end_reason": end_reason,
        "gap_strokes": gap_strokes,
        "interp_points": interp_points,
        "drag": avg_drag,
        "data_crc32": data_crc32,
        "hdr_crc32": hdr_crc32,
    }


def unpack_coach_binary(
    hdr64: bytes,
    rec_bytes: bytes,
    rec_count: int,
    stream_crc: Optional[int] = None,
    pull_time: Optional[datetime] = None,
) -> Dict[str, Any]:
    """Decode binary COACH v3 session (64B header + N * 64B fl_coach_stroke) into Force Curve Lab JSON."""
    now = pull_time or datetime.now()
    header = unpack_sess_hdr64(hdr64)
    expected_len = rec_count * 64
    if len(rec_bytes) != expected_len:
        raise ValueError(f"Record byte length mismatch: got {len(rec_bytes)}, expected {expected_len}")
    calc_crc = zlib.crc32(rec_bytes) & 0xFFFFFFFF
    if stream_crc is not None and calc_crc != stream_crc:
        raise ValueError(f"BLE stream CRC32 mismatch: calc=0x{calc_crc:08x}, expected=0x{stream_crc:08x}")
    if header["data_crc32"] and calc_crc != header["data_crc32"]:
        raise ValueError(f"Flash header CRC32 mismatch: calc=0x{calc_crc:08x}, hdr=0x{header['data_crc32']:08x}")

    strokes: List[Dict[str, Any]] = []
    any_flags = 0
    for i in range(rec_count):
        off = i * 64
        (
            rel_sec, meters, watts, pace_s, peak_raw, avg_raw, drive_ms, max_pos,
            spm, hr, drag, raw_pts_cnt, gap_cnt, interp_cnt, flags,
        ) = struct.unpack_from("<HHHHHHHHBBBBBBH", rec_bytes, off)
        curve_u8 = rec_bytes[off + 24 : off + 64]
        any_flags |= flags
        raw_pts = decode_curve_dpcm2(curve_u8, peak_raw, raw_pts_cnt)
        src_label = f"nRF52840 COACH BLE Sync (v3 {len(raw_pts)}pt)"
        t_label = (datetime(2000, 1, 1) + timedelta(seconds=rel_sec)).strftime("%H:%M:%S")
        strokes.append({
            "id": i + 1,
            "source": src_label,
            "capturedAt": t_label,
            "driveMs": drive_ms,
            "pm5DriveMs": drive_ms,
            "pm5MaxPos": max_pos,
            "pm5Gap": gap_cnt,
            "pm5Interp": interp_cnt,
            "rawPts": raw_pts,
            "pm5Pts": None,
            "meta": {
                "meters": meters,
                "watts": watts,
                "pace": pace_s,
                "spm": spm,
                "hr": hr,
                "drag": drag,
            },
        })

    active_links = ["Rower"]
    if any_flags & (1 << 1):
        active_links.append("船道 PF-R550")
    if any_flags & (1 << 2):
        active_links.append("ErgData PM5")
    if any_flags & (1 << 3):
        active_links.append("FTMS")
    if any_flags & (1 << 4):
        active_links.append("ANT+ FE-C")
    if header.get("max_hr", 0) > 0:
        active_links.append("心率 HR")
    header["active_links"] = active_links

    return {
        "exportedAt": now.astimezone().isoformat(),
        "tool": "PF550_Z COACH BLE Sync v2 Puller",
        "board_session": header,
        "strokes": strokes,
    }


def unpack_debug_binary_csv(hdr64: bytes, rec_bytes: bytes, rec_count: int) -> Tuple[Dict[str, Any], str]:
    header = unpack_sess_hdr64(hdr64)
    lines = ["sec,drx,dtx,m,W,pace,spm,hr,maxDt,qDrop,flags"]
    for i in range(rec_count):
        off = i * 16
        rel_sec, drx, dtx, meters, watts, pace_s, spm, hr, max_dt_ds, q_drops, flags = struct.unpack_from(
            "<HBBHHHBBBBH", rec_bytes, off
        )
        lines.append(
            f"{rel_sec},{drx},{dtx},{meters},{watts},{pace_s},{spm},{hr},"
            f"{max_dt_ds // 10}.{max_dt_ds % 10},{q_drops},0x{flags:04x}"
        )
    return header, "\n".join(lines) + "\n"


async def run_ble_pull(args, raw_dir: Path, reports_dir: Path) -> int:
    from bleak import BleakClient, BleakScanner

    print(f"[ble-pull] Scanning for PF550-Sync (timeout={args.scan_timeout}s)...")
    dev = await BleakScanner.find_device_by_filter(
        lambda d, ad: (d.name and "PF550-Sync" in d.name)
        or (PF_SYNC_SVC_UUID in [u.lower() for u in (ad.service_uuids or [])]),
        timeout=args.scan_timeout,
    )
    if not dev:
        print("[ERR] 未扫描到 PF550-Sync！请确认板子已通电且处于非运动日志模式（无表头待机 / 课后30s / 停桨60s）。")
        return 1

    print(f"[ble-pull] Found {dev.name or 'PF550-Sync'} ({dev.address}), connecting...")

    text_chunks: List[bytes] = []
    bin_hdr_info: Dict[str, Any] = {}
    bin_records: Dict[int, bytes] = {}
    done_event = asyncio.Event()
    done_result: Dict[str, Any] = {}
    warn_state: Dict[str, Any] = {"active": False, "answered": False}
    loop = asyncio.get_running_loop()

    async def send_fast_ctrl(client: BleakClient, cmd: str) -> None:
        try:
            await client.write_gatt_char(PF_SYNC_RX_UUID, (cmd + "\n").encode("utf-8"), response=False)
        except Exception:
            pass

    async def prompt_exit_choice(client: BleakClient, reason: int, remain: int) -> None:
        r_name = EXIT_REASON_NAMES.get(reason, f"原因#{reason}")
        if args.auto_hold:
            print(f"\n[ble-pull] 检测到「{r_name}」，已启用 -AutoHold 自动保持连接直至拉取完成...")
            warn_state["answered"] = True
            await send_fast_ctrl(client, "HOLD")
            return

        print(f"\n[!] 检测到「{r_name}」，日志传输连接即将在 {remain}s 内断开！按 [K] 保持连接 / [D] 立即断开：")
        deadline = time.monotonic() + remain
        choice = ""
        try:
            import msvcrt
            while time.monotonic() < deadline and not warn_state["answered"]:
                if msvcrt.kbhit():
                    ch = msvcrt.getwch().lower()
                    if ch in ("k", "d"):
                        choice = ch
                        break
                await asyncio.sleep(0.08)
        except Exception:
            await asyncio.sleep(0.1)

        if choice == "k":
            warn_state["answered"] = True
            print("[ble-pull] -> 已选择【保持连接】，继续拉取...")
            await send_fast_ctrl(client, "HOLD")
        elif choice == "d":
            warn_state["answered"] = True
            print("[ble-pull] -> 已选择【立即断开】。")
            await send_fast_ctrl(client, "BYE")
            done_event.set()

    async with BleakClient(dev, timeout=15.0) as client:
        def on_notify(_sender: int, data: bytearray) -> None:
            if not data:
                return
            ptype = data[0]
            if ptype == SYNC_PKT_TEXT:
                text_chunks.append(bytes(data[1:]))
            elif ptype == SYNC_PKT_BIN_HDR and len(data) >= 72:
                bin_hdr_info["is_coach"] = data[1]
                bin_hdr_info["rec_size"] = data[2]
                bin_hdr_info["slice_cnt"] = struct.unpack_from("<H", data, 3)[0]
                bin_hdr_info["start_idx"] = struct.unpack_from("<H", data, 5)[0]
                bin_hdr_info["flags"] = data[7]
                bin_hdr_info["hdr64"] = bytes(data[8:72])
            elif ptype == SYNC_PKT_BIN_DATA and len(data) >= 3:
                start_idx = struct.unpack_from("<H", data, 1)[0]
                bin_records[start_idx] = bytes(data[3:])
            elif ptype == SYNC_PKT_DONE and len(data) >= 7:
                done_result["cmd_id"] = chr(data[1])
                done_result["status"] = data[2]
                done_result["crc32"] = struct.unpack_from("<I", data, 3)[0]
                done_event.set()
            elif ptype == SYNC_PKT_EXIT_WARN and len(data) >= 3:
                rsn, rem = data[1], data[2]
                if not warn_state["active"]:
                    warn_state["active"] = True
                    loop.create_task(prompt_exit_choice(client, rsn, rem))
                elif not warn_state["answered"]:
                    print(f"    ... 日志传输连接即将在 {rem}s 内断开 ([K]保持 / [D]断开)")
            elif ptype == SYNC_PKT_HELD_ACK and len(data) >= 4:
                ttl = struct.unpack_from("<H", data, 2)[0]
                print(f"[ble-pull] 板子已确认进入 HELD 保持态（安全上限 {ttl}s）")

        await client.start_notify(PF_SYNC_TX_UUID, on_notify)
        await asyncio.sleep(0.15)

        async def ble_cmd(cmd: str, timeout_s: float = 12.0) -> Tuple[int, int, str]:
            text_chunks.clear()
            bin_hdr_info.clear()
            bin_records.clear()
            done_result.clear()
            done_event.clear()
            await client.write_gatt_char(PF_SYNC_RX_UUID, (cmd + "\n").encode("utf-8"), response=False)
            await asyncio.wait_for(done_event.wait(), timeout=timeout_s)
            txt = b"".join(text_chunks).decode("utf-8", errors="replace")
            return done_result.get("status", 1), done_result.get("crc32", 0), txt

        async def ble_json(cmd: str, timeout_s: float = 10.0) -> Tuple[int, Optional[Dict[str, Any]], str]:
            st_c, _, txt = await ble_cmd(cmd, timeout_s)
            try:
                return st_c, json.loads(txt.strip()), txt
            except Exception:
                return st_c, None, txt

        _, ver_j, ver_txt = await ble_json("VER", 5.0)
        if not ver_j:
            print(f"[ERR] Unexpected non-JSON VER response (firmware needs PF550-Sync v2): {ver_txt.strip()}")
            return 1
        fw_ver = f"v{ver_j.get('fw')} [{ver_j.get('profile')}]"
        caps = set(ver_j.get("caps") or [])
        print(
            f"[ble-pull] FW: PF550_Z {fw_ver} (git={ver_j.get('git')}, hw={ver_j.get('hw_id')}, "
            f"mtu={ver_j.get('mtu')}B, proto=v{ver_j.get('proto')})"
        )

        # Auto silent wall-clock sync
        if "time" in caps:
            now_loc = datetime.now().astimezone()
            tz_qhr = int(round((now_loc.utcoffset().total_seconds() if now_loc.utcoffset() else 0) / 900.0))
            st_t, _, _ = await ble_json(f"TIME {int(now_loc.timestamp())} {tz_qhr}", 5.0)
            if st_t == 0:
                print(f"[ble-pull] Clock synced -> {now_loc.strftime('%Y-%m-%d %H:%M:%S')} (tz_qhr={tz_qhr})")

        if args.sys:
            _, sys_j, sys_txt = await ble_json("SYS", 5.0)
            print("[ble-pull] SYS snapshot:")
            print(json.dumps(sys_j, ensure_ascii=False, indent=2) if sys_j else sys_txt.strip())

        if args.flush:
            st_f, fl_j, fl_txt = await ble_json("FLUSH", 12.0)
            print(f"[ble-pull] FLUSH (status={st_f}): {json.dumps(fl_j, ensure_ascii=False) if fl_j else fl_txt.strip()}")

        if args.cfg_reset:
            if "cfg" not in caps:
                print("[WRN] Firmware does not advertise 'cfg' capability; trying CFG reset anyway...")
            st_r, r_j, r_txt = await ble_json("CFG reset", 6.0)
            print(f"[ble-pull] CFG reset (status={st_r}): {json.dumps(r_j, ensure_ascii=False) if r_j else r_txt.strip()}")

        if args.cfg_set:
            if "cfg" not in caps:
                print("[WRN] Firmware does not advertise 'cfg' capability; trying CFG set anyway...")
            st_cs, cs_j, cs_txt = await ble_json(f"CFG {args.cfg_set.strip()}", 6.0)
            print(f"[ble-pull] CFG set (status={st_cs}): {json.dumps(cs_j, ensure_ascii=False) if cs_j else cs_txt.strip()}")

        if args.cfg:
            if "cfg" not in caps:
                print("[WRN] Firmware does not advertise 'cfg' capability; trying CFG read anyway...")
            st_cg, cg_j, cg_txt = await ble_json("CFG", 6.0)
            print(f"[ble-pull] CFG (status={st_cg}):")
            print(json.dumps(cg_j, ensure_ascii=False, indent=2) if cg_j else cg_txt.strip())

        if args.scan:
            if "scan" not in caps:
                print("[WRN] Firmware does not advertise 'scan' capability; skipping SCAN.")
            else:
                pat = args.scan.strip() or "PF-R550*"
                print(f"[ble-pull] Probing upstream consoles matching \"{pat}\" (~4s)...")
                st_sc, sc_j, sc_txt = await ble_json(f"SCAN {pat}", 12.0)
                if st_sc == 0 and isinstance(sc_j, dict):
                    devs = sc_j.get("devices") or []
                    print(f"[ble-pull] SCAN found {len(devs)} console(s):")
                    print(f"  {'CONN':<5} {'RSSI':>5}  {'ADDR':<17}  NAME")
                    for d in devs:
                        mark = "yes" if d.get("connected") else "-"
                        print(f"  {mark:<5} {d.get('rssi', 0):>5}  {d.get('addr', '-'):<17}  {d.get('name', '-')}")
                else:
                    print(f"[ble-pull] SCAN failed (status={st_sc}): {sc_txt.strip()}")

        if args.boot_uf2:
            st_b, b_j, b_txt = await ble_json("BOOT UF2 CONFIRM", 5.0)
            print(f"[ble-pull] BOOT UF2 (status={st_b}): {json.dumps(b_j, ensure_ascii=False) if b_j else b_txt.strip()}")
            return 0 if st_b == 0 else 1

        if args.no_pull:
            if args.events > 0:
                _, _, ev_txt = await ble_cmd(f"EVENTS {args.events}", 15.0)
                ev_path = raw_dir / f"pf550_events_ble_{datetime.now().strftime('%Y%m%d_%H%M%S')}.log"
                ev_path.write_text(ev_txt, encoding="utf-8")
                print(f"[OK]  Saved A-zone events -> {ev_path}")
                print(ev_txt.rstrip())
            await send_fast_ctrl(client, "BYE")
            await asyncio.sleep(0.1)
            return 0

        _, stat_j, _ = await ble_json("STAT", 5.0)
        if stat_j:
            bz = stat_j.get("b_zone") or {}
            rm = stat_j.get("ram") or {}
            print(f"[ble-pull] STAT: B={bz} | RAM active={rm.get('active')} cnt={rm.get('cnt')}/{rm.get('max')}")

        if args.events > 0:
            _, _, ev_txt = await ble_cmd(f"EVENTS {args.events}", 15.0)
            ev_path = raw_dir / f"pf550_events_ble_{datetime.now().strftime('%Y%m%d_%H%M%S')}.log"
            ev_path.write_text(ev_txt, encoding="utf-8")
            print(f"[OK]  Saved A-zone events -> {ev_path}")
            print(ev_txt.rstrip())

        _, list_j, list_txt = await ble_json("LIST", 10.0)
        sessions = (list_j or {}).get("sessions") or []
        is_debug_board = (list_j or {}).get("mode") == "DEBUG"
        if sessions:
            used_pg = (list_j or {}).get("used_pg", 0)
            tot_pg = (list_j or {}).get("total_pg", 32)
            print(f"[ble-pull] {(list_j or {}).get('mode')}-128K Flash: {len(sessions)} sessions, {used_pg}/{tot_pg} pages")
            targets = [s for s in sessions if args.session == 0 or s["id"] == args.session]
            mod = load_analyzer_module()
            pulled = 0
            pulled_reps: List[Dict[str, Any]] = []
            for s in targets:
                sid = int(s["id"])
                boot = int(s["boot"])
                t0 = time.monotonic()
                unit = "ticks" if is_debug_board else "strokes"
                print(f"[ble-pull] Pulling binary Session #{sid} ({s['m']}m, {s['strokes']} {unit})...")
                status, crc32_val, _ = await ble_cmd(f"DUMP {sid}", max(12.0, s["strokes"] * 0.04 + 6.0))
                if status != 0 or not bin_hdr_info:
                    print(f"[ERR] Failed to pull Session #{sid} (status={status})")
                    continue
                hdr_parsed = unpack_sess_hdr64(bin_hdr_info["hdr64"])
                rec_cnt = hdr_parsed["records"]
                rec_sz = bin_hdr_info["rec_size"]
                ordered = bytearray(rec_cnt * rec_sz)
                got_mask = [False] * rec_cnt

                def _patch_map(rmap: Dict[int, bytes]) -> None:
                    for idx_k, chunk in rmap.items():
                        pos = idx_k * rec_sz
                        if idx_k >= rec_cnt or pos + len(chunk) > len(ordered):
                            continue
                        ordered[pos : pos + len(chunk)] = chunk
                        for k in range(len(chunk) // rec_sz):
                            if idx_k + k < rec_cnt:
                                got_mask[idx_k + k] = True

                _patch_map(bin_records)
                for rnd in range(1, 3):
                    missing = find_missing_ranges(got_mask)
                    if not missing:
                        break
                    print(f"[ble-pull] Round {rnd} slice recovery for #{sid}: {missing}")
                    for st_i, cnt_i in missing:
                        ps, _, _ = await ble_cmd(f"DUMP {sid} {st_i} {cnt_i}", 12.0)
                        if ps == 0 and bin_hdr_info:
                            _patch_map(bin_records)

                elapsed = time.monotonic() - t0
                stamp = session_file_stamp(hdr_parsed["start_epoch_s"], hdr_parsed["tz_qhr"])
                if bin_hdr_info["is_coach"] == 1:
                    dump_obj = unpack_coach_binary(bin_hdr_info["hdr64"], bytes(ordered), rec_cnt, None)
                    raw_path = raw_dir / f"pf550_ble_B{boot:03d}_S{sid:03d}_{stamp}.json"
                    raw_path.write_text(json.dumps(dump_obj, ensure_ascii=False, indent=2), encoding="utf-8")
                    rep = build_report_from_board_dump(dump_obj, raw_path, fw_ver)
                    rep_path = reports_dir / f"report_{rep['session_id']}.json"
                    ai_note = " (preserved existing AI review)" if mod.preserve_existing_ai(rep_path, rep) else ""
                    rep_path.write_text(json.dumps(rep, ensure_ascii=False, indent=2), encoding="utf-8")
                    pulled += 1
                    pulled_reps.append(rep)
                    print(f"[OK]  Pulled in {elapsed:.2f}s (CRC32 OK) -> {rep_path.name}{ai_note}")
                else:
                    calc_crc = zlib.crc32(bytes(ordered)) & 0xFFFFFFFF
                    exp_crc = hdr_parsed["data_crc32"] or crc32_val
                    if exp_crc and calc_crc != exp_crc:
                        print(f"[ERR] DEBUG Session #{sid} CRC32 mismatch (got=0x{calc_crc:08X}, expected=0x{exp_crc:08X})")
                        continue
                    hdr, csv_txt = unpack_debug_binary_csv(bin_hdr_info["hdr64"], bytes(ordered), rec_cnt)
                    csv_path = raw_dir / f"pf550_debug_B{hdr['boot_seq']:03d}_S{sid:03d}_{stamp}.csv"
                    csv_path.write_text(csv_txt, encoding="utf-8")
                    print(f"[OK]  Pulled DEBUG session in {elapsed:.2f}s (CRC32 OK) -> {csv_path.name}")

            if pulled > 0:
                idx = mod.rebuild_index(reports_dir)
                print(f"[OK]  BLE pulled {pulled} session(s), dashboard index updated ({idx['count']} total reports).")
                try:
                    cb_mod = load_coach_brief_module()
                    for rep in pulled_reps:
                        brief_path = cb_mod.write_ai_brief_for_report(rep)
                        print(f"[OK]  AI brief -> {brief_path} ({brief_path.stat().st_size / 1024:.1f} KB)")
                    last_sid = pulled_reps[-1]["session_id"]
                    print("[NEXT] 0 AGY 额度 · Gemini App 3 步复盘：")
                    print(f"       1) 复制精简包到剪贴板: .\\tools\\dev.ps1 ai-brief -ReportId {last_sid} -Copy")
                    print("       2) 贴进 Gemini Skill 并复制它返回的 JSON")
                    print(f"       3) 一键回写看板并同步 Drive: .\\tools\\dev.ps1 ai-merge -ReportId {last_sid}")
                except Exception as exc:
                    print(f"[WRN] Skipped AI brief generation: {exc}")
        else:
            print("[ble-pull] No offline sessions stored on board.")

        if args.clear:
            st_c, _, clr_txt = await ble_cmd(f"CLEAR {args.clear}", 8.0)
            print(f"[ble-pull] CLEAR {args.clear} (status={st_c}): {clr_txt.strip()}")

        await send_fast_ctrl(client, "BYE")
        await asyncio.sleep(0.1)
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Pull offline COACH/DEBUG sessions from PF550_Z nRF52840 (USB or BLE)")
    ap.add_argument("--ble", action="store_true", help="Pull wirelessly over BLE from PF550-Sync v2 (no USB needed)")
    ap.add_argument("--scan-timeout", type=float, default=8.0, help="BLE scan timeout in seconds (default 8)")
    ap.add_argument("--events", type=int, default=0, help="Also pull latest N A-zone event journal lines (BLE)")
    ap.add_argument("--sys", action="store_true", help="Print live wireless SYS radio/battery snapshot (BLE)")
    ap.add_argument("--cfg", action="store_true", help="Read and print persisted CFG JSON over BLE")
    ap.add_argument("--cfg-set", default="", help="Update a persisted CFG key over BLE, e.g. \"led_dim 1\"")
    ap.add_argument("--cfg-reset", action="store_true", help="Reset persisted CFG to defaults over BLE (keeps logs)")
    ap.add_argument("--scan", default="", help="Run bounded ~4s upstream SCAN probe matching pattern (BLE)")
    ap.add_argument("--no-pull", action="store_true", help="Skip LIST/DUMP session pulling after ops commands (BLE)")
    ap.add_argument("--flush", action="store_true", help="Flush idle RAM session to Flash before listing/pulling (BLE)")
    ap.add_argument("--boot-uf2", action="store_true", help="Reboot board into nice!nano v2 USB UF2 bootloader (BLE)")
    ap.add_argument("--auto-hold", action="store_true", help="Auto-send HOLD if rowing starts mid-transfer (BLE)")
    ap.add_argument("--clear", default="", help="Optional partition to clear after pull (coach|events|all)")
    ap.add_argument("--port", default="", help="COM port (auto-detect VID=0x2FE3 if omitted)")
    ap.add_argument("--session", type=int, default=0, help="Pull only a specific session ID (0 = all)")
    ap.add_argument("--out-dir", default="", help="Output directory for raw pulled files (default logs/pulled)")
    args = ap.parse_args()

    tools_dir = Path(__file__).resolve().parent
    repo_root = tools_dir.parent
    raw_dir = Path(args.out_dir) if args.out_dir else (repo_root / "logs" / "pulled")
    reports_dir = tools_dir / "coach_reports"
    raw_dir.mkdir(parents=True, exist_ok=True)
    reports_dir.mkdir(parents=True, exist_ok=True)

    if args.ble:
        return asyncio.run(run_ble_pull(args, raw_dir, reports_dir))

    port = find_zephyr_port(args.port or None)
    if not port:
        print("[ERR] No PF550_Z USB serial port found (VID=0x2FE3). Plug in the nRF52840 board or use --ble.")
        return 1

    print(f"[pull] Connecting to {port} (115200 8N1)...")
    with serial.Serial(port, 115200, timeout=0.1) as ser:
        time.sleep(0.25)
        ver_out = send_cmd(ser, "pf ver", timeout_s=2.0)
        fw_ver = ""
        for ln in ver_out.splitlines():
            if "FW" in ln and "PF550_Z" in ln:
                fw_ver = ln.strip()
                print(f"[pull] {fw_ver}")
                break
        if "[COACH]" not in ver_out:
            print("[WRN] Connected board does not report [COACH] profile in `pf ver`!")
            print("      Build & flash COACH profile with: .\\tools\\dev.ps1 build -LogProfile coach")

        stat_out = send_cmd(ser, "pf log stat", timeout_s=2.0)
        for ln in stat_out.splitlines():
            if "Zone" in ln or "RAM" in ln:
                print(f"[pull] {ln.strip()}")

        list_out = send_cmd(ser, "pf log list", timeout_s=2.5)
        listing = parse_coach_list(list_out)
        sessions = listing["sessions"]
        print(
            f"[pull] COACH-128K Flash: {len(sessions)} sessions, "
            f"{listing['used_pages']}/{listing['total_pages']} pages ({listing['used_pct']}%)"
        )
        if not sessions:
            print("[pull] No offline COACH sessions stored on board yet.")
            return 0

        targets = [s for s in sessions if args.session == 0 or s["session_id"] == args.session]
        if not targets:
            print(f"[ERR] Session #{args.session} not found on board.")
            return 1

        mod = load_analyzer_module()
        pulled = 0
        pulled_reps: List[Dict[str, Any]] = []
        for s in targets:
            sid = s["session_id"]
            boot = s["boot_seq"]
            print(f"[pull] Pulling Session #{sid} (Boot #{boot}, {s['meters']}m, {s['strokes']} strokes, {s['pages']} pgs)...")
            dump_out = send_cmd(
                ser,
                f"pf log dump {sid}",
                end_marker=f"=== END COACH Session #{sid} ===",
                timeout_s=max(6.0, s["strokes"] * 0.04 + 3.0),
            )
            dump_obj = parse_coach_dump(dump_out)
            bs_obj = dump_obj.get("board_session") or {}
            start_epoch_s = int(bs_obj.get("start_epoch_s") or 0)
            tz_qhr_val = int(bs_obj.get("tz_qhr", -128))
            stamp = session_file_stamp(start_epoch_s, tz_qhr_val)
            raw_path = raw_dir / f"pf550_board_B{boot:03d}_S{sid:03d}_{stamp}.json"
            raw_path.write_text(json.dumps(dump_obj, ensure_ascii=False, indent=2), encoding="utf-8")

            rep = build_report_from_board_dump(dump_obj, raw_path, fw_ver)
            rep_path = reports_dir / f"report_{rep['session_id']}.json"
            ai_note = " (preserved existing AI review)" if mod.preserve_existing_ai(rep_path, rep) else ""
            rep_path.write_text(json.dumps(rep, ensure_ascii=False, indent=2), encoding="utf-8")
            pulled += 1
            pulled_reps.append(rep)
            print(f"[OK]  Saved {raw_path.name} -> {rep_path.name}{ai_note}")

        idx = mod.rebuild_index(reports_dir)
        print(f"[OK]  Pulled {pulled} session(s) and updated dashboard index ({idx['count']} total reports).")
        try:
            cb_mod = load_coach_brief_module()
            for rep in pulled_reps:
                brief_path = cb_mod.write_ai_brief_for_report(rep)
                print(f"[OK]  AI brief -> {brief_path} ({brief_path.stat().st_size / 1024:.1f} KB)")
            if pulled_reps:
                last_sid = pulled_reps[-1]["session_id"]
                print("[NEXT] 0 AGY 额度 · Gemini App 3 步复盘：")
                print(f"       1) 复制精简包到剪贴板: .\\tools\\dev.ps1 ai-brief -ReportId {last_sid} -Copy")
                print("       2) 贴进 Gemini Skill 并复制它返回的 JSON")
                print(f"       3) 一键回写看板并同步 Drive: .\\tools\\dev.ps1 ai-merge -ReportId {last_sid}")
        except Exception as exc:
            print(f"[WRN] Skipped AI brief generation: {exc}")
        print("      Open dashboard: .\\tools\\dev.ps1 coach")
    return 0


if __name__ == "__main__":
    sys.exit(main())
