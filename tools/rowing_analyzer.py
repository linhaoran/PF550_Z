#!/usr/bin/env python3
"""
PF550_Z Quantitative Rowing & Firmware Analyzer
-----------------------------------------------
Extracts deterministic biomechanical, pacing, heart-rate, and BLE/firmware
health metrics from Force Curve Lab exports (.json + optional .log) and
produces standardized Coach Report JSON files for tools/pf550_studio.html.

Usage:
  # Extract deterministic metrics JSON (ready for AGY / Gemini to add ai_coach):
  python tools/rowing_analyzer.py extract \
      --json path/to/pf550_curves_*.json \
      --log  path/to/pf550_serial_*.log \
      --out  tools/coach_reports/report_20261226_095450.json

  # Merge an ai_coach JSON file into a report and rebuild index + offline bundle:
  python tools/rowing_analyzer.py merge-ai \
      --report tools/coach_reports/report_20261226_095450.json \
      --ai     ai_coach_payload.json

  # Rebuild reports_index.json and reports_bundle.js from tools/coach_reports/:
  python tools/rowing_analyzer.py index --dir tools/coach_reports
"""

from __future__ import annotations

import argparse
import json
import math
import os
import re
import sys
from datetime import datetime, timedelta
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple


ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
STAT_RE = re.compile(
    r"STAT rower=(\S+) hr=(\d+) rx=(\d+) drop=(\d+)/(\d+) \| "
    r"PF550=(\S+) tx=(\d+) \| PM5=(\S+) csafe=(\d+) curves=(\d+) \| "
    r"FTMS=(\S+) tx=(\d+) \| ANT=(\S+) ticks=(\d+)"
)
TS_PREFIX_RE = re.compile(r"\[(\d{2}):(\d{2}):(\d{2})\.(\d{3}),\d+\]")
FC_FRAG_RE = re.compile(r"FC_FRAG t=(\d+) .*? off=(\d+) ")
FC_PM5_HDR_RE = re.compile(
    r"FC_PM5_HDR t=(\d+) stroke=(\d+) pts=(\d+) drive=(\d+) pos=(\d+) "
    r"peak=(\d+) avg=(\d+) pkts=(\d+) smooth=(\d+) frags=(\d+) "
    r"gap=(\d+)(?: interp=(\d+))? err=(\d+) sub=(\d+)"
)
SUMMARY_RE = re.compile(
    r"PM5 SUMMARY SENT \(m=(\d+) t=([\d.]+)s avgW=(\d+) avgSpm=(\d+) "
    r"cal=(\d+) avgHR=(\d+) maxHR=(\d+)\)"
)
SYNC_STOP_RE = re.compile(r"PM5 synced to global STOP \(summary queued: m=(\d+) t=([\d.]+)s\)")
BOOT_RE = re.compile(r"Booting My Application ([^\s*]+)")
FLIGHT_RE = re.compile(r"FlightLog ready: boot=#(\d+) next_sess=#(\d+)")
PM5_DBG_RE = re.compile(
    r"PM5 DBG .*? m=(\d+) spm=(\d+) pace=(\d+) W=(\d+) avgW=(\d+) hr=(\d+)"
)
BOARD_FAULT_BITS = [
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


def format_board_faults(mask: int) -> str:
    if mask == 0:
        return "OK"
    return "|".join(name for bit, name in BOARD_FAULT_BITS if mask & bit) or f"0x{mask:04x}"


def strip_ansi(line: str) -> str:
    return ANSI_RE.sub("", line).strip()


def avg(vals: List[float]) -> float:
    return sum(vals) / len(vals) if vals else 0.0


def fmt_pace(sec: float) -> str:
    if sec <= 0 or not math.isfinite(sec):
        return "—"
    total = int(round(sec))
    return f"{total // 60}:{total % 60:02d}"


def parse_serial_log(log_path: Optional[Path]) -> Dict[str, Any]:
    if not log_path or not log_path.exists():
        return {"available": False}

    text = log_path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()

    fw_version = ""
    boot_num: Optional[int] = None
    wrn_err_lines: List[str] = []
    disconnect_count = 0
    max_drop_rx = 0
    max_drop_tx = 0
    first_rx: Optional[int] = None
    last_rx = 0
    max_pf_tx = 0
    pm5_connected = False
    pf550_connected = False
    ftms_connected = False
    ant_open = False
    pm5_auto_ready = False
    summary_info: Dict[str, Any] = {}

    hr_by_t_ms: List[Tuple[int, int]] = []  # (uptime_ms, hr)
    hr_by_meters: List[Tuple[int, int]] = []  # (meters, hr)
    all_hr: List[int] = []

    frags_total = 0
    prev_frag_t: Optional[int] = None
    prev_off = -1
    max_dt = 0
    dt_bins = {"0-5ms": 0, "6-25ms": 0, "26-65ms": 0, "66-130ms": 0, ">130ms": 0}
    dt_total = 0

    hdrs_total = 0
    gap_strokes = 0
    max_gap = 0
    interp_strokes = 0
    interp_points = 0
    err_strokes = 0
    gap_details: List[Dict[str, Any]] = []

    for raw in lines:
        line = strip_ansi(raw)
        if not line:
            continue
        is_journal = bool(re.match(r"^\[B\d{3}\s", line))

        if not is_journal:
            bm = BOOT_RE.search(line)
            if bm:
                fw_version = bm.group(1)
            fm_boot = FLIGHT_RE.search(line)
            if fm_boot:
                boot_num = int(fm_boot.group(1))
            if re.search(r"<wrn>|<err>|FAULT", line, re.I):
                wrn_err_lines.append(line)
            if "DISCONNECTED" in line or "ROWER DISC" in line:
                disconnect_count += 1
            if "PM5 auto-returned to READY" in line:
                pm5_auto_ready = True

            sm_sum = SUMMARY_RE.search(line)
            if sm_sum:
                summary_info = {
                    "meters": int(sm_sum.group(1)),
                    "duration_sec": float(sm_sum.group(2)),
                    "avg_watts": int(sm_sum.group(3)),
                    "avg_spm": int(sm_sum.group(4)),
                    "calories": int(sm_sum.group(5)),
                    "avg_hr": int(sm_sum.group(6)),
                    "max_hr": int(sm_sum.group(7)),
                }
            elif not summary_info:
                sm_stop = SYNC_STOP_RE.search(line)
                if sm_stop:
                    summary_info = {
                        "meters": int(sm_stop.group(1)),
                        "duration_sec": float(sm_stop.group(2)),
                    }

            ts_ms: Optional[int] = None
            tm = TS_PREFIX_RE.search(line)
            if tm:
                ts_ms = (
                    (int(tm.group(1)) * 3600 + int(tm.group(2)) * 60 + int(tm.group(3))) * 1000
                    + int(tm.group(4))
                )

            sm_stat = STAT_RE.search(line)
            if sm_stat:
                hr = int(sm_stat.group(2))
                rx = int(sm_stat.group(3))
                d0, d1 = int(sm_stat.group(4)), int(sm_stat.group(5))
                if first_rx is None:
                    first_rx = rx
                last_rx = rx
                max_drop_rx = max(max_drop_rx, d0)
                max_drop_tx = max(max_drop_tx, d1)
                if sm_stat.group(6) == "CONN":
                    pf550_connected = True
                max_pf_tx = max(max_pf_tx, int(sm_stat.group(7)))
                if sm_stat.group(8) == "CONN":
                    pm5_connected = True
                if sm_stat.group(11) == "CONN":
                    ftms_connected = True
                if sm_stat.group(13) == "OPEN":
                    ant_open = True
                if hr > 0:
                    all_hr.append(hr)
                    if ts_ms is not None:
                        hr_by_t_ms.append((ts_ms, hr))

            dm = PM5_DBG_RE.search(line)
            if dm:
                m_val, hr_val = int(dm.group(1)), int(dm.group(6))
                if hr_val > 0:
                    all_hr.append(hr_val)
                    if m_val > 0:
                        hr_by_meters.append((m_val, hr_val))
                    if ts_ms is not None:
                        hr_by_t_ms.append((ts_ms, hr_val))

            fm = FC_FRAG_RE.search(line)
            if fm:
                frags_total += 1
                t_val, off_val = int(fm.group(1)), int(fm.group(2))
                if off_val > 0 and prev_frag_t is not None and off_val > prev_off:
                    dt = t_val - prev_frag_t
                    if 0 <= dt < 2000:
                        dt_total += 1
                        if dt > max_dt:
                            max_dt = dt
                        if dt <= 5:
                            dt_bins["0-5ms"] += 1
                        elif dt <= 25:
                            dt_bins["6-25ms"] += 1
                        elif dt <= 65:
                            dt_bins["26-65ms"] += 1
                        elif dt <= 130:
                            dt_bins["66-130ms"] += 1
                        else:
                            dt_bins[">130ms"] += 1
                prev_frag_t = t_val
                prev_off = off_val

            hm = FC_PM5_HDR_RE.search(line)
            if hm:
                hdrs_total += 1
                gap = int(hm.group(11))
                interp = int(hm.group(12) or 0)
                err = int(hm.group(13))
                if gap > 0:
                    gap_strokes += 1
                    max_gap = max(max_gap, gap)
                    gap_details.append({
                        "stroke": int(hm.group(2)),
                        "pts": int(hm.group(3)),
                        "gap": gap,
                        "interp": interp,
                        "err": err,
                    })
                if interp > 0:
                    interp_strokes += 1
                    interp_points += interp
                if err > 0:
                    err_strokes += 1

    active_links = ["Rower"]
    if pf550_connected:
        active_links.append("船道 PF-R550")
    if pm5_connected:
        active_links.append("ErgData PM5")
    if ftms_connected:
        active_links.append("FTMS")
    if ant_open:
        active_links.append("ANT+ FE-C")
    if all_hr:
        active_links.append("心率 HR")

    dt_gt_130_pct = round((dt_bins[">130ms"] / dt_total) * 100.0, 2) if dt_total else 0.0
    gap_rate_pct = round((gap_strokes / hdrs_total) * 100.0, 2) if hdrs_total else 0.0

    health_grade = "EXCELLENT"
    if disconnect_count > 0 or max_drop_rx > 0 or max_drop_tx > 0 or err_strokes > 0:
        health_grade = "WARN"
    elif gap_rate_pct > 10.0 or len(wrn_err_lines) > 0:
        health_grade = "FAIR"

    return {
        "available": True,
        "log_file": log_path.name,
        "total_lines": len(lines),
        "fw_version": fw_version or "v3.4.2+",
        "boot_num": boot_num,
        "health_grade": health_grade,
        "active_links": active_links,
        "rx_frames_delta": max(0, last_rx - (first_rx or 0)),
        "pf550_tx_max": max_pf_tx,
        "drop_rx": max_drop_rx,
        "drop_tx": max_drop_tx,
        "wrn_err_count": len(wrn_err_lines),
        "wrn_err_sample": wrn_err_lines[:5],
        "disconnects": disconnect_count,
        "pm5_auto_ready": pm5_auto_ready,
        "summary_from_log": summary_info,
        "total_frags": frags_total,
        "hdrs_total": hdrs_total,
        "gap_strokes": gap_strokes,
        "gap_rate_pct": gap_rate_pct,
        "max_gap": max_gap,
        "interp_strokes": interp_strokes,
        "interp_points": interp_points,
        "err_strokes": err_strokes,
        "gap_details": gap_details[:12],
        "max_dt_ms": max_dt,
        "dt_gt_130_pct": dt_gt_130_pct,
        "dt_bins": dt_bins,
        "hr_stats": {
            "min": min(all_hr) if all_hr else 0,
            "max": max(all_hr) if all_hr else 0,
            "avg": round(avg([float(x) for x in all_hr]), 1) if all_hr else 0.0,
        },
        "_hr_by_t_ms": hr_by_t_ms,
        "_hr_by_meters": hr_by_meters,
    }


def smooth_binomial(ys: List[float], passes: int = 6) -> List[float]:
    arr = [float(x) for x in ys]
    n = len(arr)
    if n < 3:
        return arr
    for _ in range(passes):
        nxt = arr[:]
        for i in range(1, n - 1):
            nxt[i] = (arr[i - 1] + 2.0 * arr[i] + arr[i + 1]) * 0.25
        arr = nxt
    return arr


def detect_valleys(ys: List[float]) -> List[Dict[str, float]]:
    n = len(ys)
    if n < 7:
        return []
    peak = max(ys)
    if peak <= 0:
        return []
    lo = max(1, int(n * 0.12))
    hi = min(n - 2, int(math.ceil(n * 0.88)))
    min_prom = max(peak * 0.01, 0.8)

    valleys: List[Dict[str, float]] = []
    i = lo
    while i <= hi:
        j = i
        while j + 1 <= hi and abs(ys[j + 1] - ys[i]) < 1e-6:
            j += 1
        mid_idx = (i + j) // 2
        if ys[i] < ys[i - 1] and ys[i] < ys[j + 1] and ys[i] >= peak * 0.2:
            l_peak = ys[mid_idx]
            r_peak = ys[mid_idx]
            for p in range(mid_idx - 1, lo - 2, -1):
                if ys[p] > l_peak:
                    l_peak = ys[p]
                if p < mid_idx - 1 and ys[p] < ys[p + 1] and l_peak > ys[mid_idx] + min_prom:
                    break
            for p in range(mid_idx + 1, hi + 2):
                if ys[p] > r_peak:
                    r_peak = ys[p]
                if p > mid_idx + 1 and ys[p] < ys[p - 1] and r_peak > ys[mid_idx] + min_prom:
                    break
            depth = min(l_peak, r_peak) - ys[mid_idx]
            if depth >= min_prom:
                valleys.append({
                    "idx": mid_idx,
                    "pos_pct": round((mid_idx / (n - 1)) * 100.0, 1),
                    "depth": round(depth, 1),
                    "depth_pct": round((depth / peak) * 100.0, 2),
                })
        i = j + 1
    return valleys


def lookup_hr(
    t0_ms: Optional[int],
    meters: int,
    hr_by_t_ms: List[Tuple[int, int]],
    hr_by_meters: List[Tuple[int, int]],
) -> int:
    if t0_ms and hr_by_t_ms:
        best_hr = 0
        best_diff = 15000  # within 15s
        for ts, hr in hr_by_t_ms:
            d = abs(ts - t0_ms)
            if d < best_diff:
                best_diff = d
                best_hr = hr
        if best_hr > 0:
            return best_hr
    if meters > 0 and hr_by_meters:
        best_hr = 0
        best_diff = 40
        for mv, hr in hr_by_meters:
            d = abs(mv - meters)
            if d < best_diff:
                best_diff = d
                best_hr = hr
        if best_hr > 0:
            return best_hr
    return 0


def parse_clock_seconds(hms: str) -> Optional[int]:
    m = re.match(r"^(\d{2}):(\d{2}):(\d{2})$", (hms or "").strip())
    if not m:
        return None
    return int(m.group(1)) * 3600 + int(m.group(2)) * 60 + int(m.group(3))


def extract_session_report(json_path: Path, log_path: Optional[Path] = None) -> Dict[str, Any]:
    raw_obj = json.loads(json_path.read_text(encoding="utf-8"))
    strokes = raw_obj.get("strokes", raw_obj) if isinstance(raw_obj, dict) else raw_obj
    exported_at = raw_obj.get("exportedAt", "") if isinstance(raw_obj, dict) else ""
    board_sess = raw_obj.get("board_session") if isinstance(raw_obj, dict) else None
    if not isinstance(board_sess, dict):
        board_sess = None

    log_info = parse_serial_log(log_path)
    hr_by_t_ms = log_info.pop("_hr_by_t_ms", []) if log_info.get("available") else []
    hr_by_meters = log_info.pop("_hr_by_meters", []) if log_info.get("available") else []

    # Infer session timestamp: board_session.started_at (native v3 RTC) -> filename -> exportedAt -> now()
    started_at_iso = (board_sess.get("started_at") or "") if board_sess else ""
    dt_started = None
    if started_at_iso:
        try:
            dt_started = datetime.fromisoformat(started_at_iso.replace("Z", "+00:00"))
        except Exception:
            dt_started = None

    # Defensive guard: legacy exports from Chuandao/rower local pseudo-epoch may have been
    # shifted forward by an extra local UTC offset (e.g. +08:00), landing after exportedAt.
    if dt_started is not None and dt_started.tzinfo is not None and exported_at:
        try:
            dt_exp = datetime.fromisoformat(exported_at.replace("Z", "+00:00"))
            if dt_exp.tzinfo is not None:
                offset = dt_started.utcoffset()
                if (
                    offset is not None
                    and offset >= timedelta(hours=1)
                    and dt_started > dt_exp + timedelta(minutes=5)
                ):
                    candidate = dt_started - offset
                    if (
                        candidate <= dt_exp + timedelta(minutes=5)
                        and (dt_started - dt_exp) < (offset + timedelta(hours=3))
                    ):
                        print(
                            f"[WARN] Corrected double-offset started_at: "
                            f"{dt_started.isoformat(timespec='seconds')} -> "
                            f"{candidate.isoformat(timespec='seconds')}"
                        )
                        dt_started = candidate
        except Exception:
            pass

    fn_match = re.search(r"(\d{8})_(\d{6})", json_path.name)
    if dt_started is not None:
        session_id = dt_started.strftime("%Y%m%d_%H%M%S")
        date_str = dt_started.strftime("%Y-%m-%d")
    elif fn_match:
        d_str, t_str = fn_match.group(1), fn_match.group(2)
        session_id = f"{d_str}_{t_str}"
        date_str = f"{d_str[:4]}-{d_str[4:6]}-{d_str[6:8]}"
    elif exported_at:
        try:
            dt_utc = datetime.fromisoformat(exported_at.replace("Z", "+00:00"))
            dt_loc = dt_utc.astimezone()
            session_id = dt_loc.strftime("%Y%m%d_%H%M%S")
            date_str = dt_loc.strftime("%Y-%m-%d")
        except Exception:
            now = datetime.now()
            session_id = now.strftime("%Y%m%d_%H%M%S")
            date_str = now.strftime("%Y-%m-%d")
    else:
        now = datetime.now()
        session_id = now.strftime("%Y%m%d_%H%M%S")
        date_str = now.strftime("%Y-%m-%d")

    if board_sess and board_sess.get("boot_seq") is not None and board_sess.get("session_id") is not None:
        boot_num = int(board_sess["boot_seq"])
        sess_num = int(board_sess["session_id"])
        session_id = f"{date_str.replace('-', '')}_B{boot_num:03d}_S{sess_num:03d}"

    stroke_records: List[Dict[str, Any]] = []
    dip_bins = [0] * 10  # 0-10%, 10-20%, ..., 90-100%

    for idx_s, s in enumerate(strokes, start=1):
        # For biomechanical analysis, use pm5Pts scaled back if gap interpolated, else rawPts
        raw_pts = s.get("rawPts") or []
        pm5_pts = s.get("pm5Pts") or []
        gap = int(s.get("pm5Gap") or 0)
        interp = int(s.get("pm5Interp") or 0)

        # If rawPts has 0-gaps (interpolated by firmware), use pm5Pts (converted to ~raw) for clean shape analysis
        if gap > 0 and pm5_pts and len(pm5_pts) >= 5:
            ys = [v / 2.24809 for v in pm5_pts]
        elif raw_pts and len(raw_pts) >= 5:
            ys = [float(v) for v in raw_pts]
        elif pm5_pts and len(pm5_pts) >= 5:
            ys = [v / 2.24809 for v in pm5_pts]
        else:
            continue

        n = len(ys)
        peak = max(ys)
        peak_idx = ys.index(peak)
        mean_f = avg(ys)
        ratio = peak / max(mean_f, 1.0)
        peak_pos_pct = (peak_idx / (n - 1)) * 100.0

        half_idx = next((i for i, v in enumerate(ys) if v >= peak * 0.5), 0)
        catch_to_50_pct = (half_idx / (n - 1)) * 100.0
        low_start_pts = 0
        for v in ys[:15]:
            if v < peak * 0.15:
                low_start_pts += 1
            else:
                break

        sm = smooth_binomial(ys, 6)
        m_lo, m_hi = int(n * 0.2), max(int(n * 0.2) + 1, int(math.ceil(n * 0.8)))
        mid_sq = [(ys[i] - sm[i]) ** 2 for i in range(m_lo, min(m_hi, n))]
        mid_rms_pct = (math.sqrt(avg(mid_sq)) / max(peak, 1.0)) * 100.0

        valleys = detect_valleys(ys)
        max_dip_pct = max((v["depth_pct"] for v in valleys), default=0.0)
        max_dip_pos = None
        if valleys:
            deepest = max(valleys, key=lambda v: v["depth_pct"])
            max_dip_pos = deepest["pos_pct"]
            for v in valleys:
                b = min(9, max(0, int(v["pos_pct"] // 10)))
                dip_bins[b] += 1

        meta = s.get("meta") or {}
        meters = int(meta.get("meters") or 0)
        spm = int(meta.get("spm") or 0)
        watts = int(meta.get("watts") or 0)
        pace = int(meta.get("pace") or 0)
        drag = int(meta.get("drag") or 0)
        drive_ms = int(s.get("pm5DriveMs") or s.get("driveMs") or 0)
        pos_trace = s.get("posTrace") or []
        max_pos = int(s.get("pm5MaxPos") or (max((p.get("pos", 0) for p in pos_trace), default=0)))
        hr = int(meta.get("hr") or 0) or lookup_hr(s.get("t0"), meters, hr_by_t_ms, hr_by_meters)

        stroke_records.append({
            "id": int(s.get("id") or idx_s),
            "time": s.get("capturedAt") or "",
            "m": meters,
            "spm": spm,
            "w": watts,
            "pace": pace,
            "drag": drag,
            "hr": hr,
            "n": n,
            "peak": round(peak, 1),
            "avg_f": round(mean_f, 1),
            "ratio": round(ratio, 2),
            "peak_pos_pct": round(peak_pos_pct, 1),
            "catch_50_pct": round(catch_to_50_pct, 1),
            "low_start_pts": low_start_pts,
            "mid_rms_pct": round(mid_rms_pct, 2),
            "valleys": len(valleys),
            "max_dip_pct": round(max_dip_pct, 2),
            "max_dip_pos_pct": max_dip_pos,
            "drive_ms": drive_ms,
            "max_pos": max_pos,
            "gap": gap,
            "interp": interp,
            "_raw_pts": raw_pts,
            "_pm5_pts": pm5_pts,
            "_norm_ys": ys,
            "_valleys": valleys,
        })

    if not stroke_records:
        raise ValueError(f"No valid strokes found in {json_path}")

    # Duration calculation
    log_sum = log_info.get("summary_from_log") or {}
    t_start = parse_clock_seconds(stroke_records[0]["time"])
    t_end = parse_clock_seconds(stroke_records[-1]["time"])
    wall_dur = float(t_end - t_start) if (t_start is not None and t_end is not None and t_end >= t_start) else 0.0
    duration_sec = float(
        log_sum.get("duration_sec")
        or (board_sess.get("duration_s") if board_sess else None)
        or wall_dur
        or 0.0
    )
    distance_m = int(
        log_sum.get("meters")
        or (board_sess.get("meters") if board_sess else None)
        or max(r["m"] for r in stroke_records)
    )

    valid_w = [r["w"] for r in stroke_records if r["w"] > 0]
    valid_spm = [r["spm"] for r in stroke_records if r["spm"] > 0]
    valid_pace = [r["pace"] for r in stroke_records if r["pace"] > 0]
    valid_drag = [r["drag"] for r in stroke_records if r["drag"] > 0]
    valid_hr = [r["hr"] for r in stroke_records if r["hr"] > 0]
    valid_drive = [r["drive_ms"] for r in stroke_records if 200 <= r["drive_ms"] <= 2000]
    valid_pos = [r["max_pos"] for r in stroke_records if r["max_pos"] > 0]

    avg_watts = round(
        float(
            log_sum.get("avg_watts")
            or (board_sess.get("avg_watts") if board_sess else None)
            or avg(valid_w)
        ),
        1,
    )
    avg_spm = round(avg(valid_spm), 1)
    avg_pace_sec = round((duration_sec / (distance_m / 500.0)), 1) if (distance_m > 0 and duration_sec > 0) else round(avg(valid_pace), 1)
    best_pace_sec = min(valid_pace) if valid_pace else 0
    avg_hr = round(
        float(
            log_sum.get("avg_hr")
            or (board_sess.get("avg_hr") if board_sess else None)
            or (avg(valid_hr) if valid_hr else (log_info.get("hr_stats", {}).get("avg", 0)))
        ),
        1,
    )
    max_hr = int(
        log_sum.get("max_hr")
        or (board_sess.get("max_hr") if board_sess else None)
        or (max(valid_hr) if valid_hr else (log_info.get("hr_stats", {}).get("max", 0)))
    )
    calories = int(log_sum.get("calories") or (board_sess.get("calories") if board_sess else 0) or 0)
    watts_per_hr = round(avg_watts / avg_hr, 2) if avg_hr > 0 else 0.0
    meters_per_stroke = round(distance_m / len(stroke_records), 2) if stroke_records else 0.0

    # Populate firmware_health from onboard COACH/BLE session header when no serial log is supplied
    source_log_name = log_path.name if (log_path and log_path.exists()) else None
    if not log_info.get("available") and board_sess:
        boot = int(board_sess.get("boot_seq") or 0)
        sid = int(board_sess.get("session_id") or 0)
        n_rec = max(1, len(stroke_records))
        gap_s = int(board_sess.get("gap_strokes") or 0)
        drop_rx = int(board_sess.get("row_drops") or 0)
        drop_tx = int(board_sess.get("aux_drops") or 0)
        drops = drop_rx + drop_tx
        faults = str(board_sess.get("faults") or format_board_faults(int(board_sess.get("fault_mask") or 0)))
        grade = "EXCELLENT" if (faults == "OK" and drops == 0) else ("WARN" if drops > 0 or "DISC" in faults else "FAIR")
        fw_ver = re.sub(r"^FW\s*:\s*", "", str(board_sess.get("fw_version") or "").strip()) or "v3.4.2 [COACH]"
        active_links = list(board_sess.get("active_links") or ["Rower"])
        if max_hr > 0 and not any(("HR" in str(x) or "心率" in str(x)) for x in active_links):
            active_links.append("心率 HR")
        log_info = {
            "available": True,
            "log_file": f"COACH-128K B{boot} S#{sid}",
            "fw_version": fw_ver,
            "boot_num": boot,
            "health_grade": grade,
            "active_links": active_links,
            "rx_frames_delta": int(board_sess.get("rx_total") or 0),
            "pf550_tx_max": int(board_sess.get("tx_total") or 0),
            "drop_rx": drop_rx,
            "drop_tx": drop_tx,
            "wrn_err_count": 0 if faults == "OK" else 1,
            "disconnects": 1 if "ROWER_DISC" in faults else 0,
            "pm5_auto_ready": int(board_sess.get("end_reason") or 0) == 0,
            "hdrs_total": n_rec,
            "gap_strokes": gap_s,
            "gap_rate_pct": round((gap_s / n_rec) * 100.0, 2),
            "interp_points": int(board_sess.get("interp_points") or 0),
            "dt_gt_130_pct": 0.0,
            "max_dt_ms": 0,
            "faults": faults,
        }
        if not source_log_name:
            source_log_name = f"nRF52840 Flash B{boot} S#{sid}"

    clean_cnt = sum(1 for r in stroke_records if r["max_dip_pct"] < 1.0)
    mild_cnt = sum(1 for r in stroke_records if 1.0 <= r["max_dip_pct"] < 3.0)
    mod_cnt = sum(1 for r in stroke_records if 3.0 <= r["max_dip_pct"] < 6.0)
    deep_cnt = sum(1 for r in stroke_records if r["max_dip_pct"] >= 6.0)
    dip_positions = [r["max_dip_pos_pct"] for r in stroke_records if r["max_dip_pos_pct"] is not None]

    # Build 500m (or 250m for <=1000m) splits
    split_step = 500 if distance_m >= 1500 else (250 if distance_m >= 750 else max(100, distance_m))
    splits: List[Dict[str, Any]] = []
    max_m_seen = max(r["m"] for r in stroke_records)
    s0 = 0
    while s0 < max(max_m_seen, 1):
        s1 = s0 + split_step
        seg = [r for r in stroke_records if s0 < r["m"] <= s1] if s0 > 0 else [r for r in stroke_records if r["m"] <= s1]
        if seg:
            seg_w = [r["w"] for r in seg if r["w"] > 0]
            seg_spm = [r["spm"] for r in seg if r["spm"] > 0]
            seg_pace = [r["pace"] for r in seg if r["pace"] > 0]
            seg_hr = [r["hr"] for r in seg if r["hr"] > 0]
            seg_dips = [r for r in seg if r["max_dip_pct"] >= 1.0]
            seg_avg_w = avg(seg_w)
            seg_avg_hr = avg(seg_hr)
            splits.append({
                "label": f"{s0}–{s1}m",
                "strokes": len(seg),
                "avg_spm": round(avg(seg_spm), 1),
                "avg_watts": round(seg_avg_w, 1),
                "avg_pace_sec": round(avg(seg_pace), 1),
                "avg_pace_str": fmt_pace(avg(seg_pace)),
                "avg_hr": round(seg_avg_hr, 1) if seg_hr else 0,
                "watts_per_hr": round(seg_avg_w / seg_avg_hr, 2) if seg_avg_hr > 0 else 0,
                "avg_peak": round(avg([r["peak"] for r in seg]), 0),
                "avg_ratio": round(avg([r["ratio"] for r in seg]), 2),
                "avg_peak_pos_pct": round(avg([r["peak_pos_pct"] for r in seg]), 1),
                "avg_catch_50_pct": round(avg([r["catch_50_pct"] for r in seg]), 1),
                "dip_rate_pct": round((len(seg_dips) / len(seg)) * 100.0, 1),
                "avg_dip_pct": round(avg([r["max_dip_pct"] for r in seg_dips]), 1) if seg_dips else 0.0,
                "avg_mid_rms": round(avg([r["mid_rms_pct"] for r in seg]), 2),
            })
        s0 = s1

    # Featured curves: 3 smoothest high-power exemplars, 4 deepest dips, up to 2 interpolated gaps
    w_thresh = avg_watts * 0.9 if avg_watts > 0 else 0
    exemplars = sorted(
        [r for r in stroke_records if r["w"] >= w_thresh and r["max_dip_pct"] < 1.0 and r["gap"] == 0],
        key=lambda r: (r["mid_rms_pct"], -r["w"]),
    )[:3]
    if not exemplars:
        exemplars = sorted(stroke_records, key=lambda r: r["mid_rms_pct"])[:3]

    issues = sorted(
        [r for r in stroke_records if r["max_dip_pct"] >= 1.0 and r["gap"] == 0],
        key=lambda r: -r["max_dip_pct"],
    )[:4]

    interps = sorted(
        [r for r in stroke_records if r["gap"] > 0],
        key=lambda r: -r["interp"],
    )[:2]

    def pack_curve(r: Dict[str, Any], role: str) -> Dict[str, Any]:
        return {
            "role": role,
            "id": r["id"],
            "meters": r["m"],
            "watts": r["w"],
            "spm": r["spm"],
            "hr": r["hr"],
            "peak": r["peak"],
            "ratio": r["ratio"],
            "peak_pos_pct": r["peak_pos_pct"],
            "mid_rms_pct": r["mid_rms_pct"],
            "max_dip_pct": r["max_dip_pct"],
            "max_dip_pos_pct": r["max_dip_pos_pct"],
            "gap": r["gap"],
            "interp": r["interp"],
            "raw_pts": r["_raw_pts"],
            "pm5_pts": r["_pm5_pts"],
            "valleys": r["_valleys"],
        }

    featured_curves = (
        [pack_curve(r, "exemplar") for r in exemplars]
        + [pack_curve(r, "issue") for r in issues]
        + [pack_curve(r, "interpolated") for r in interps]
    )

    # Compact stroke-by-stroke series for dashboard charts
    stroke_series = [
        {
            "id": r["id"],
            "m": r["m"],
            "w": r["w"],
            "spm": r["spm"],
            "pace": r["pace"],
            "hr": r["hr"],
            "peak": r["peak"],
            "ratio": r["ratio"],
            "peakPos": r["peak_pos_pct"],
            "dip": r["max_dip_pct"],
            "rms": r["mid_rms_pct"],
            "gap": r["gap"],
            "interp": r["interp"],
        }
        for r in stroke_records
    ]

    # Deterministic baseline sub-scores (AI coach can refine or explain them)
    smooth_rate = (clean_cnt / len(stroke_records)) * 100.0
    deep_rate = ((mod_cnt + deep_cnt) / len(stroke_records)) * 100.0
    slip_cnt = sum(1 for r in stroke_records if r["low_start_pts"] >= 3)
    catch_avg = avg([r["catch_50_pct"] for r in stroke_records])

    score_catch = int(round(max(50, min(100, 98 - slip_cnt * 4 - max(0.0, catch_avg - 9.0) * 2.5))))
    score_smooth = int(round(max(45, min(100, 62 + smooth_rate * 0.38 - deep_rate * 0.8))))
    # Pacing score: reward negative split / steady power
    if len(splits) >= 2:
        first_w, last_w = splits[0]["avg_watts"], splits[-1]["avg_watts"]
        if last_w >= first_w:
            score_pacing = int(round(min(98, 86 + min(12, (last_w - first_w) / 3.5))))
        else:
            drop_pct = (first_w - last_w) / max(first_w, 1.0) * 100.0
            score_pacing = int(round(max(55, 86 - drop_pct * 1.4)))
    else:
        score_pacing = 82
    score_efficiency = int(round(max(60, min(98, 72 + min(22, (meters_per_stroke - 7.5) * 4.5)))))
    overall_score = int(round(score_catch * 0.22 + score_smooth * 0.32 + score_pacing * 0.24 + score_efficiency * 0.22))

    return {
        "schema_version": "1.0",
        "sport": "rowing",
        "sport_label": "划船 Rowing",
        "session_id": session_id,
        "date": date_str,
        "started_at": dt_started.isoformat(timespec="seconds") if dt_started is not None else "",
        "time_range": f"{stroke_records[0]['time']} – {stroke_records[-1]['time']}",
        "exported_at": exported_at,
        "source_files": {
            "json": json_path.name,
            "log": source_log_name,
        },
        "summary": {
            "distance_m": distance_m,
            "duration_sec": round(duration_sec, 1),
            "duration_str": f"{int(duration_sec // 60)}:{int(round(duration_sec % 60)):02d}",
            "stroke_count": len(stroke_records),
            "calories": calories,
            "avg_watts": avg_watts,
            "max_watts": max(valid_w) if valid_w else 0,
            "avg_pace_sec": avg_pace_sec,
            "avg_pace_str": fmt_pace(avg_pace_sec),
            "best_pace_str": fmt_pace(best_pace_sec),
            "avg_spm": avg_spm,
            "min_spm": min(valid_spm) if valid_spm else 0,
            "max_spm": max(valid_spm) if valid_spm else 0,
            "avg_drag": round(avg(valid_drag), 1),
            "avg_hr": avg_hr,
            "max_hr": max_hr,
            "watts_per_hr": watts_per_hr,
            "meters_per_stroke": meters_per_stroke,
        },
        "biomechanics": {
            "avg_peak_raw": round(avg([r["peak"] for r in stroke_records]), 1),
            "max_peak_raw": round(max(r["peak"] for r in stroke_records), 1),
            "avg_peak_avg_ratio": round(avg([r["ratio"] for r in stroke_records]), 2),
            "avg_peak_pos_pct": round(avg([r["peak_pos_pct"] for r in stroke_records]), 1),
            "avg_catch_to_50_pct": round(catch_avg, 1),
            "slip_strokes": slip_cnt,
            "avg_drive_ms": int(round(avg(valid_drive))) if valid_drive else 0,
            "avg_max_pos": int(round(avg(valid_pos))) if valid_pos else 0,
            "avg_mid_rms_pct": round(avg([r["mid_rms_pct"] for r in stroke_records]), 2),
            "smooth_rate_pct": round(smooth_rate, 1),
            "dip_distribution": {
                "clean_lt1": clean_cnt,
                "mild_1_3": mild_cnt,
                "mod_3_6": mod_cnt,
                "deep_ge6": deep_cnt,
            },
            "avg_dip_pos_pct": round(avg(dip_positions), 1) if dip_positions else None,
            "dip_pos_histogram": dip_bins,
        },
        "splits": splits,
        "firmware_health": log_info,
        "featured_curves": featured_curves,
        "stroke_series": stroke_series,
        "scores_baseline": {
            "overall": overall_score,
            "catch": score_catch,
            "smoothness": score_smooth,
            "pacing": score_pacing,
            "efficiency": score_efficiency,
        },
        "ai_coach": None,
        "ai_coach_editions": {},
    }


def _infer_edition_key(ai_obj: Dict[str, Any]) -> str:
    eng = str((ai_obj or {}).get("engine") or "").lower()
    return "strict" if "strict" in eng else "standard"


def get_report_editions(rep: Dict[str, Any]) -> Dict[str, Dict[str, Any]]:
    editions: Dict[str, Dict[str, Any]] = {}
    raw_ed = rep.get("ai_coach_editions")
    if isinstance(raw_ed, dict):
        for k in ("standard", "strict"):
            if isinstance(raw_ed.get(k), dict):
                editions[k] = raw_ed[k]
    ai = rep.get("ai_coach")
    if isinstance(ai, dict) and ai:
        key = _infer_edition_key(ai)
        editions.setdefault(key, ai)
    return editions


def preserve_existing_ai(rep_path: Path, rep: Dict[str, Any]) -> bool:
    """Carry over existing ai_coach / ai_coach_editions when overwriting a report."""
    if not rep_path.is_file():
        return False
    try:
        existing = json.loads(rep_path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return False
    if not isinstance(existing, dict):
        return False

    preserved = False
    if existing.get("ai_coach") and not rep.get("ai_coach"):
        rep["ai_coach"] = existing["ai_coach"]
        preserved = True
    ex_ed = existing.get("ai_coach_editions")
    if isinstance(ex_ed, dict) and ex_ed and not rep.get("ai_coach_editions"):
        rep["ai_coach_editions"] = ex_ed
        preserved = True
    return preserved


def load_ai_json_payload(path: Path) -> Dict[str, Any]:
    """Load AI coach JSON payload safely (tolerates UTF-8 BOM and markdown code fences)."""
    raw = path.read_text(encoding="utf-8-sig").strip()
    if raw.startswith("```"):
        nl = raw.find("\n")
        if nl != -1:
            raw = raw[nl + 1 :].strip()
        if raw.endswith("```"):
            raw = raw[:-3].strip()
    obj = json.loads(raw)
    if not isinstance(obj, dict):
        raise ValueError(f"Expected JSON object in {path}, got {type(obj).__name__}")
    return obj


def rebuild_index(reports_dir: Path) -> Dict[str, Any]:
    reports_dir.mkdir(parents=True, exist_ok=True)
    report_files = sorted(reports_dir.glob("report_*.json"))
    entries = []
    full_reports = []

    for rf in report_files:
        try:
            rep = json.loads(rf.read_text(encoding="utf-8"))
        except Exception:
            continue
        full_reports.append(rep)
        sport = str(rep.get("sport") or "rowing")
        s = rep.get("summary", {})
        b = rep.get("biomechanics", {})
        fw = rep.get("firmware_health", {})
        editions = get_report_editions(rep)
        ai = editions.get("standard") or rep.get("ai_coach") or editions.get("strict") or {}
        scores = ai.get("scores") or rep.get("scores_baseline") or {}
        strict_ai = editions.get("strict") or {}
        strict_scores = strict_ai.get("scores") or {}
        entries.append({
            "file": rf.name,
            "sport": sport,
            "sport_label": rep.get("sport_label") or ("划船 Rowing" if sport == "rowing" else sport.title()),
            "activity_name": rep.get("activity_name") or "",
            "session_id": rep.get("session_id"),
            "date": rep.get("date"),
            "started_at": rep.get("started_at") or "",
            "time_range": rep.get("time_range"),
            "distance_m": s.get("distance_m", 0),
            "duration_str": s.get("duration_str", ""),
            "stroke_count": s.get("stroke_count", 0),
            "avg_watts": s.get("avg_watts") or 0,
            "avg_pace_str": s.get("avg_pace_str", "—"),
            "avg_spm": s.get("avg_spm", 0),
            "avg_hr": s.get("avg_hr") or 0,
            "watts_per_hr": s.get("watts_per_hr", 0),
            "smooth_rate_pct": b.get("smooth_rate_pct", 0),
            "training_load": s.get("training_load"),
            "overall_score": scores.get("overall", 0),
            "strict_score": strict_scores.get("overall") if strict_scores else None,
            "editions": list(editions.keys()),
            "ai_engine": ai.get("engine") or "quant-only",
            "headline": ai.get("headline") or "",
            "strict_headline": strict_ai.get("headline") or "",
            "fw_grade": fw.get("health_grade") or "N/A",
            "gap_strokes": fw.get("gap_strokes", 0),
        })

    def _report_sort_epoch(r: Dict[str, Any]) -> float:
        sa = str(r.get("started_at") or "").strip()
        if sa:
            try:
                dt = datetime.fromisoformat(sa.replace("Z", "+00:00"))
                if dt.tzinfo is None:
                    dt = dt.astimezone()
                return dt.timestamp()
            except ValueError:
                pass
        ymd = str(r.get("date") or "").strip()[:10]
        sid = str(r.get("session_id") or "")
        is_overall = str(r.get("sport") or "").lower() == "overall" or "_ALL_" in sid.upper()
        if is_overall and len(ymd) == 10:
            try:
                return datetime.fromisoformat(f"{ymd}T23:59:59").astimezone().timestamp()
            except ValueError:
                pass
        tr = str(r.get("time_range") or "").strip()
        if len(ymd) == 10 and tr and ("–" not in tr) and ("~" not in tr) and not re.search(r"\d{2}:\d{2}(?::\d{2})?\s*-\s*\d{2}:\d{2}", tr):
            m_wall = re.match(r"^(\d{2}:\d{2})(?::(\d{2}))?(?:\s|\(|$)", tr)
            if m_wall:
                try:
                    return datetime.fromisoformat(f"{ymd}T{m_wall.group(1)}:{m_wall.group(2) or '00'}").astimezone().timestamp()
                except ValueError:
                    pass
        exp = str(r.get("exported_at") or "").strip()
        if exp:
            try:
                dt = datetime.fromisoformat(exp.replace("Z", "+00:00"))
                if dt.tzinfo is None:
                    dt = dt.astimezone()
                return dt.timestamp()
            except ValueError:
                pass
        if len(ymd) == 10:
            try:
                return datetime.fromisoformat(f"{ymd}T00:00:00").astimezone().timestamp()
            except ValueError:
                pass
        return 0.0

    # Sort newest first by real workout timestamp (tie-break by session_id)
    entries.sort(key=lambda e: (_report_sort_epoch(e), e.get("session_id") or ""), reverse=True)
    full_reports.sort(key=lambda r: (_report_sort_epoch(r), r.get("session_id") or ""), reverse=True)

    index_obj = {
        "updated_at": datetime.now().astimezone().isoformat(timespec="seconds"),
        "count": len(entries),
        "reports": entries,
    }
    (reports_dir / "reports_index.json").write_text(
        json.dumps(index_obj, ensure_ascii=False, indent=2), encoding="utf-8"
    )
    # Also write an offline JS bundle so pf550_studio.html works even via file://
    bundle_js = (
        "// Auto-generated by tools/rowing_analyzer.py - offline report bundle\n"
        f"window.__COACH_REPORTS_INDEX__ = {json.dumps(index_obj, ensure_ascii=False)};\n"
        f"window.__COACH_REPORTS_DATA__ = {json.dumps(full_reports, ensure_ascii=False)};\n"
    )
    (reports_dir / "reports_bundle.js").write_text(bundle_js, encoding="utf-8")
    # Compact pure-JSON bundle so Google Apps Script reads all reports in 1 Drive RPC instead of N
    bundle_json_obj = {
        "updated_at": index_obj["updated_at"],
        "count": len(full_reports),
        "files": [e["file"] for e in entries],
        "reports": full_reports,
    }
    (reports_dir / "reports_bundle.json").write_text(
        json.dumps(bundle_json_obj, ensure_ascii=False, separators=(",", ":")),
        encoding="utf-8",
    )
    return index_obj


def mirror_reports_to_dir(reports_dir: Path, mirror_dir: Path) -> int:
    """Mirror report_*.json, reports_index.json, and reports_bundle.json to a target folder."""
    import shutil
    mirror_dir.mkdir(parents=True, exist_ok=True)
    copied = 0
    for src in sorted(reports_dir.glob("report_*.json")):
        shutil.copy2(src, mirror_dir / src.name)
        copied += 1
    for meta_name in ("reports_index.json", "reports_bundle.json"):
        meta_src = reports_dir / meta_name
        if meta_src.exists():
            shutil.copy2(meta_src, mirror_dir / meta_src.name)
    return copied


def _find_matching_serial_log(src_dir: Path, json_path: Path) -> Optional[Path]:
    """Match a pf550_curves_*.json with a nearby pf550_serial_*.log in src_dir."""
    if not json_path.name.lower().startswith("pf550_curves_"):
        return None
    m = re.search(r"(\d{8})_(\d{6})", json_path.name)
    logs = sorted(src_dir.glob("pf550_serial_*.log"))
    if not logs or not m:
        return None
    exact_stem = f"pf550_serial_{m.group(1)}_{m.group(2)}.log"
    for lp in logs:
        if lp.name == exact_stem:
            return lp
    try:
        dt_j = datetime.strptime(f"{m.group(1)}_{m.group(2)}", "%Y%m%d_%H%M%S")
    except ValueError:
        return None
    best_lp: Optional[Path] = None
    best_diff = 601.0
    for lp in logs:
        lm = re.search(r"(\d{8})_(\d{6})", lp.name)
        if not lm:
            continue
        try:
            dt_l = datetime.strptime(f"{lm.group(1)}_{lm.group(2)}", "%Y%m%d_%H%M%S")
        except ValueError:
            continue
        diff = abs((dt_l - dt_j).total_seconds())
        if diff < best_diff:
            best_diff = diff
            best_lp = lp
    return best_lp


def batch_extract_dir(
    src_dir: Path,
    out_dir: Path,
    briefs_dir: Optional[Path] = None,
    only_missing: bool = True,
    mirror_dir: Optional[Path] = None,
) -> Dict[str, Any]:
    """Scan src_dir for raw pf550_(ble|curves|board)_*.json exports and extract missing reports."""
    out_dir.mkdir(parents=True, exist_ok=True)
    if not src_dir.is_dir():
        return {"scanned": 0, "extracted": 0, "skipped": 0, "failed": 0, "extracted_ids": []}

    raw_files = [
        p
        for p in src_dir.iterdir()
        if p.is_file() and re.match(r"^pf550_(ble|curves|board)_.*\.json$", p.name, re.IGNORECASE)
    ]
    raw_files.sort(key=lambda p: (p.stat().st_mtime, p.name))

    cb_mod = None
    try:
        import importlib.util
        cb_path = Path(__file__).resolve().parent / "coach_brief.py"
        cb_spec = importlib.util.spec_from_file_location("coach_brief", cb_path)
        if cb_spec and cb_spec.loader:
            cb_mod = importlib.util.module_from_spec(cb_spec)
            cb_spec.loader.exec_module(cb_mod)
    except Exception:
        cb_mod = None

    extracted = 0
    skipped = 0
    failed = 0
    extracted_ids: List[str] = []

    for jp in raw_files:
        try:
            lp = _find_matching_serial_log(src_dir, jp)
            rep = extract_session_report(jp, lp)
            sid = str(rep["session_id"])
            out_path = out_dir / f"report_{sid}.json"
            if only_missing and out_path.is_file():
                skipped += 1
                continue
            ai_note = " (preserved existing AI review)" if preserve_existing_ai(out_path, rep) else ""
            out_path.write_text(json.dumps(rep, ensure_ascii=False, indent=2), encoding="utf-8")
            extracted += 1
            extracted_ids.append(sid)
            print(f"[OK] Extracted {sid} ({rep['summary']['distance_m']}m, {rep['summary']['stroke_count']} strokes) -> {out_path.name}{ai_note}")
            if cb_mod is not None:
                try:
                    bp_override = (Path(briefs_dir) / f"ai_brief_{sid}.json") if briefs_dir else None
                    bp = cb_mod.write_ai_brief_for_report(rep, out_path=bp_override)
                    print(f"[OK] Brief -> {bp.name} ({bp.stat().st_size / 1024:.1f} KB)")
                except Exception as exc:
                    print(f"[WRN] Skipped AI brief for {sid}: {exc}")
        except Exception as exc:
            failed += 1
            print(f"[WRN] Failed to extract {jp.name}: {exc}")

    if extracted > 0:
        idx = rebuild_index(out_dir)
        print(f"[OK] Rebuilt index ({idx['count']} reports)")
        if mirror_dir:
            n = mirror_reports_to_dir(out_dir, Path(mirror_dir))
            print(f"[OK] Mirrored {n} reports -> {mirror_dir}")

    print(
        f"[batch-extract] scanned={len(raw_files)} extracted={extracted} "
        f"skipped={skipped} failed={failed}"
    )
    return {
        "scanned": len(raw_files),
        "extracted": extracted,
        "skipped": skipped,
        "failed": failed,
        "extracted_ids": extracted_ids,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="PF550_Z Quantitative Rowing & Firmware Analyzer")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_ext = sub.add_parser("extract", help="Extract deterministic metrics JSON from .json + optional .log")
    p_ext.add_argument("--json", required=True, help="Path to pf550_(ble|curves|board)_*.json")
    p_ext.add_argument("--log", default="", help="Optional path to pf550_serial_*.log (auto-paired for pf550_curves_*.json)")
    p_ext.add_argument("--out", default="", help="Output report_*.json path (optional if --out-dir is set)")
    p_ext.add_argument("--out-dir", default="", help="Output directory; auto-names report_<session_id>.json")
    p_ext.add_argument("--rebuild-index", action="store_true", help="Also rebuild reports_index.json & bundle")

    p_m = sub.add_parser("merge-ai", help="Merge AI coach JSON block (single or dual standard+strict) into report_*.json")
    p_m.add_argument("--report", required=True, help="Target report_*.json")
    p_m.add_argument("--ai", required=True, help="Path to ai_coach JSON payload (single object or {standard, strict})")
    p_m.add_argument("--edition", choices=["auto", "standard", "strict"], default="auto", help="Target edition when --ai is a single-edition object")
    p_m.add_argument("--mirror-dir", default="", help="Optional target folder (e.g. Google Drive coach_reports/) to mirror updated reports")

    p_idx = sub.add_parser("index", help="Rebuild reports_index.json & reports_bundle.js")
    p_idx.add_argument("--dir", required=True, help="Directory containing report_*.json files")
    p_idx.add_argument("--mirror-dir", default="", help="Optional target folder (e.g. Google Drive coach_reports/) to mirror reports")

    p_batch = sub.add_parser("batch-extract", help="Scan a folder of raw pf550_*.json exports and extract missing reports")
    p_batch.add_argument("--src-dir", required=True, help="Source directory with pf550_(ble|curves|board)_*.json")
    p_batch.add_argument("--out-dir", required=True, help="Output coach_reports directory")
    p_batch.add_argument("--briefs-dir", default="", help="Optional override directory for ai_brief_*.json")
    p_batch.add_argument("--only-missing", action="store_true", help="Skip logs whose report_*.json already exists")
    p_batch.add_argument("--force", action="store_true", help="Re-extract even if report already exists (preserves AI review)")
    p_batch.add_argument("--mirror-dir", default="", help="Optional Google Drive coach_reports/ mirror folder")

    args = ap.parse_args()
    if args.cmd == "extract":
        if not args.out and not args.out_dir:
            ap.error("extract requires either --out or --out-dir")
        jp = Path(args.json)
        lp = Path(args.log) if args.log else _find_matching_serial_log(jp.parent, jp)
        rep = extract_session_report(jp, lp)
        out = Path(args.out) if args.out else (Path(args.out_dir) / f"report_{rep['session_id']}.json")
        out.parent.mkdir(parents=True, exist_ok=True)
        ai_note = " (preserved existing AI review)" if preserve_existing_ai(out, rep) else ""
        out.write_text(json.dumps(rep, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"[OK] Extracted {rep['session_id']} ({rep['summary']['distance_m']}m, {rep['summary']['stroke_count']} strokes) -> {out}{ai_note}")
        if args.rebuild_index:
            idx = rebuild_index(out.parent)
            print(f"[OK] Rebuilt index ({idx['count']} reports)")
        try:
            import importlib.util
            cb_path = Path(__file__).resolve().parent / "coach_brief.py"
            cb_spec = importlib.util.spec_from_file_location("coach_brief", cb_path)
            if cb_spec and cb_spec.loader:
                cb_mod = importlib.util.module_from_spec(cb_spec)
                cb_spec.loader.exec_module(cb_mod)
                brief_path = cb_mod.write_ai_brief_for_report(rep)
                print(f"[OK] Generated AI brief -> {brief_path} ({brief_path.stat().st_size / 1024:.1f} KB)")
        except Exception as exc:
            print(f"[WRN] Skipped AI brief generation: {exc}")
        return 0

    if args.cmd == "merge-ai":
        rp = Path(args.report)
        rep = json.loads(rp.read_text(encoding="utf-8"))
        ai_obj = load_ai_json_payload(Path(args.ai))
        editions = get_report_editions(rep)

        if isinstance(ai_obj, dict) and (isinstance(ai_obj.get("standard"), dict) or isinstance(ai_obj.get("strict"), dict)):
            if isinstance(ai_obj.get("standard"), dict):
                editions["standard"] = ai_obj["standard"]
            if isinstance(ai_obj.get("strict"), dict):
                editions["strict"] = ai_obj["strict"]
        elif isinstance(ai_obj, dict) and isinstance(ai_obj.get("editions"), dict):
            for k in ("standard", "strict"):
                if isinstance(ai_obj["editions"].get(k), dict):
                    editions[k] = ai_obj["editions"][k]
        else:
            ed_key = _infer_edition_key(ai_obj) if args.edition == "auto" else args.edition
            editions[ed_key] = ai_obj

        rep["ai_coach_editions"] = editions
        rep["ai_coach"] = editions.get("standard") or editions.get("strict") or ai_obj
        rp.write_text(json.dumps(rep, ensure_ascii=False, indent=2), encoding="utf-8")
        idx = rebuild_index(rp.parent)
        ed_str = "+".join(editions.keys())
        print(f"[OK] Merged ai_coach ({ed_str}) into {rp.name} and rebuilt index ({idx['count']} reports)")
        if args.mirror_dir:
            n = mirror_reports_to_dir(rp.parent, Path(args.mirror_dir))
            print(f"[OK] Mirrored {n} reports -> {args.mirror_dir}")
        return 0

    if args.cmd == "index":
        idx = rebuild_index(Path(args.dir))
        print(f"[OK] Rebuilt index ({idx['count']} reports) in {args.dir}")
        if args.mirror_dir:
            n = mirror_reports_to_dir(Path(args.dir), Path(args.mirror_dir))
            print(f"[OK] Mirrored {n} reports -> {args.mirror_dir}")
        return 0

    if args.cmd == "batch-extract":
        only_missing = False if args.force else (True if args.only_missing else True)
        res = batch_extract_dir(
            src_dir=Path(args.src_dir),
            out_dir=Path(args.out_dir),
            briefs_dir=Path(args.briefs_dir) if args.briefs_dir else None,
            only_missing=only_missing,
            mirror_dir=Path(args.mirror_dir) if args.mirror_dir else None,
        )
        return 1 if (res["failed"] > 0 and res["extracted"] == 0 and res["skipped"] == 0) else 0

    return 1


if __name__ == "__main__":
    sys.exit(main())
