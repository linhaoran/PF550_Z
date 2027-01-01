#!/usr/bin/env python3
"""
PF550_Z Multi-Sport Quantitative Analyzer (Cycling / Running / Swimming / Overall)
----------------------------------------------------------------------------------
Extends the PF550_Z AI Coach platform beyond rowing to Cycling, Running, Swimming,
and Holistic Cross-Sport ("Overall") reviews with 100% pure Python stdlib:

  1. Direct Intervals.icu REST API v1 per-activity metadata, intervals & streams
  2. Direct Garmin Connect Official Personal API activity detail, splits & swimming lengths
  3. Zero-dependency binary Garmin .FIT file parser (session, lap, record, length)
  4. Holistic cross-sport & recovery synthesis from wellness_context / wellness_history / baseline
  5. Shared Coach Report JSON schema & index/bundle builder compatible with PF550_Z Studio (#coach)

Security invariants:
  - Reads credentials ONLY from gitignored `tools/.secrets.local.json` (or PF550_* env vars).
  - NEVER prints, logs, or embeds API keys, JWT tokens, passwords, or emails.

Usage:
  # List recent multi-sport activities from Intervals.icu / Garmin / local wellness archive
  python tools/multisport_analyzer.py list --sport all --days 30

  # Extract latest cycling / running / swimming workout automatically from APIs
  python tools/multisport_analyzer.py extract --sport cycling --latest --out tools/coach_reports/report_auto.json
  python tools/multisport_analyzer.py extract --sport running --activity-id i123456 --out tools/coach_reports/report_run.json
  python tools/multisport_analyzer.py extract --sport swimming --fit path/to/swim.fit --out tools/coach_reports/report_swim.json

  # Extract holistic multi-sport period review (default 14 days)
  python tools/multisport_analyzer.py extract-overall --days 14 --out tools/coach_reports/report_overall.json

  # Merge dual-edition AI Coach JSON (standard + strict) and rebuild index + offline bundle
  python tools/multisport_analyzer.py merge-ai --report tools/coach_reports/report_*.json --ai ai_coach.json
"""

from __future__ import annotations

import argparse
import base64
import json
import math
import os
import re
import struct
import sys
import urllib.error
import urllib.parse
import urllib.request
from datetime import date, datetime, timedelta, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple


SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import rowing_analyzer as ra  # noqa: E402
import sync_wellness as sw  # noqa: E402


DEFAULT_REPORTS_DIR = SCRIPT_DIR / "coach_reports"
DEFAULT_GDRIVE_WELLNESS = Path(r"G:\我的云端硬盘\中转\划船机\wellness")
DEFAULT_LOCAL_LOGS = REPO_ROOT / "logs"

SPORT_LABELS = {
    "rowing": "划船 Rowing",
    "cycling": "骑行 Cycling",
    "running": "跑步 Running",
    "swimming": "游泳 Swimming",
    "other": "其他运动 Other",
    "overall": "综合复盘 Overall",
}

SPORT_PREFIX = {
    "rowing": "ROW",
    "cycling": "CYC",
    "running": "RUN",
    "swimming": "SWIM",
    "other": "OTH",
    "overall": "ALL",
}


# ============================================================================
# Math & Formatting Helpers
# ============================================================================
def _num(val: Any) -> Optional[float]:
    if val is None or isinstance(val, bool):
        return None
    try:
        f = float(val)
        return f if math.isfinite(f) else None
    except (TypeError, ValueError):
        return None


def _avg(vals: List[float]) -> Optional[float]:
    clean = [float(v) for v in vals if v is not None and math.isfinite(float(v))]
    return sum(clean) / len(clean) if clean else None


def _std(vals: List[float]) -> float:
    clean = [float(v) for v in vals if v is not None and math.isfinite(float(v))]
    if len(clean) < 2:
        return 0.0
    m = sum(clean) / len(clean)
    return math.sqrt(sum((x - m) ** 2 for x in clean) / len(clean))


def _clamp(v: float, lo: float, hi: float) -> float:
    return max(lo, min(hi, v))


def fmt_duration(sec: float) -> str:
    if not sec or sec <= 0 or not math.isfinite(sec):
        return "0:00"
    total = int(round(sec))
    h, rem = divmod(total, 3600)
    m, s = divmod(rem, 60)
    if h > 0:
        return f"{h}:{m:02d}:{s:02d}"
    return f"{m}:{s:02d}"


def fmt_pace_unit(sec: Optional[float]) -> str:
    if sec is None or sec <= 0 or not math.isfinite(sec):
        return "—"
    total = int(round(sec))
    return f"{total // 60}:{total % 60:02d}"


def classify_sport(raw_type: Any) -> str:
    s = str(raw_type or "").strip().lower()
    if any(k in s for k in ("ride", "cycl", "bik", "gravel", "mtb", "spin", "virtualride", "indoor_cycling")):
        return "cycling"
    if any(k in s for k in ("run", "jog", "treadmill", "trail_run", "track_run")):
        return "running"
    if any(k in s for k in ("swim", "pool", "open_water")):
        return "swimming"
    if any(k in s for k in ("row", "erg", "kayak", "canoe")):
        return "rowing"
    return "other"


def classify_other_subtype(raw_type: Any, name: str = "") -> str:
    s = f"{raw_type or ''} {name or ''}".strip().lower()
    if any(k in s for k in ("elliptical", "cross_trainer", "椭圆")):
        return "椭圆机 Elliptical"
    if any(k in s for k in ("hike", "hiking", "徒步", "登山", "mountaineer")):
        return "徒步 Hike"
    if any(k in s for k in ("walk", "stroll", "步行", "健走", "快走", "散步")):
        return "步行 Walk"
    if any(k in s for k in ("stair", "stepper", "floor_climb", "爬楼", "踏步")):
        return "爬楼/踏步机 Stair"
    if any(k in s for k in ("strength", "weight", "gym", "core", "力量", "器械", "举铁")):
        return "力量训练 Strength"
    if any(k in s for k in ("hiit", "crossfit", "cardio", "aerobic", "有氧", "跳绳", "jump_rope")):
        return "有氧/HIIT Cardio"
    if any(k in s for k in ("yoga", "pilates", "stretch", "mobility", "瑜伽", "拉伸")):
        return "瑜伽/拉伸 Mobility"
    if any(k in s for k in ("badminton", "tennis", "basketball", "football", "soccer", "ski", "球", "滑雪")):
        return "球类/户外 Sport"
    return "其他运动 Other"


def compute_normalized_power(watts: List[float], sample_sec: float = 1.0) -> Optional[float]:
    """Standard Coggan 30s rolling-average 4th-power Normalized Power (NP)."""
    clean = [max(0.0, float(w)) for w in watts if w is not None and math.isfinite(float(w))]
    if len(clean) < 10:
        return round(_avg(clean), 1) if clean else None
    win = max(1, int(round(30.0 / max(0.5, sample_sec))))
    if len(clean) < win:
        return round(_avg(clean), 1)
    # Prefix sum for O(N) rolling 30s mean
    ps = [0.0] * (len(clean) + 1)
    for i, w in enumerate(clean):
        ps[i + 1] = ps[i] + w
    roll4_sum = 0.0
    cnt = 0
    for i in range(win, len(clean) + 1):
        avg30 = (ps[i] - ps[i - win]) / win
        roll4_sum += avg30 ** 4
        cnt += 1
    if cnt <= 0:
        return None
    return round((roll4_sum / cnt) ** 0.25, 1)


def compute_aerobic_decoupling(
    output_vals: List[Optional[float]],
    hr_vals: List[Optional[float]],
) -> Optional[float]:
    """First-half vs second-half aerobic decoupling %: ((EF1 - EF2) / EF1) * 100."""
    pairs = [
        (float(o), float(h))
        for o, h in zip(output_vals, hr_vals)
        if o is not None and h is not None and o > 0 and h > 40
    ]
    if len(pairs) < 20:
        return None
    mid = len(pairs) // 2
    ef1 = (_avg([p[0] for p in pairs[:mid]]) or 0.0) / max(1.0, _avg([p[1] for p in pairs[:mid]]) or 1.0)
    ef2 = (_avg([p[0] for p in pairs[mid:]]) or 0.0) / max(1.0, _avg([p[1] for p in pairs[mid:]]) or 1.0)
    if ef1 <= 0:
        return None
    return round(((ef1 - ef2) / ef1) * 100.0, 2)


def minetti_grade_factor(grade_frac: float) -> float:
    """Minetti energy cost ratio for running Grade Adjusted Pace (GAP)."""
    g = _clamp(grade_frac, -0.35, 0.35)
    c_flat = 3.6
    c_g = 155.4 * (g ** 5) - 30.4 * (g ** 4) - 43.3 * (g ** 3) + 46.3 * (g ** 2) + 19.5 * g + 3.6
    return max(0.55, c_g / c_flat)


def downsample_indices(n: int, max_pts: int = 120) -> List[int]:
    if n <= 0:
        return []
    if n <= max_pts:
        return list(range(n))
    step = (n - 1) / float(max_pts - 1)
    return sorted({int(round(i * step)) for i in range(max_pts)})


def _zone_pcts_from_secs(zone_secs: Optional[List[Any]]) -> List[float]:
    if not isinstance(zone_secs, list) or not zone_secs:
        return []
    nums = [max(0.0, _num(x) or 0.0) for x in zone_secs]
    tot = sum(nums)
    if tot <= 0:
        return []
    return [round((x / tot) * 100.0, 1) for x in nums]


def _estimate_hr_zone_pcts(hr_vals: List[float], max_hr: float) -> List[float]:
    clean = [h for h in hr_vals if h > 40]
    if not clean or max_hr < 120:
        return []
    ref = max(max_hr, 175.0)
    bins = [0, 0, 0, 0, 0]
    for h in clean:
        r = h / ref
        if r < 0.65:
            bins[0] += 1
        elif r < 0.75:
            bins[1] += 1
        elif r < 0.84:
            bins[2] += 1
        elif r < 0.92:
            bins[3] += 1
        else:
            bins[4] += 1
    tot = float(len(clean))
    return [round((b / tot) * 100.0, 1) for b in bins]


# ============================================================================
# Pure-Python Stdlib Binary Garmin .FIT Parser (Session / Lap / Record / Length)
# ============================================================================
_FIT_BASE_TYPES: Dict[int, Tuple[str, int, Any]] = {
    0x00: ("B", 1, 0xFF),          # enum
    0x01: ("b", 1, 0x7F),          # sint8
    0x02: ("B", 1, 0xFF),          # uint8
    0x83: ("h", 2, 0x7FFF),        # sint16
    0x84: ("H", 2, 0xFFFF),        # uint16
    0x85: ("i", 4, 0x7FFFFFFF),    # sint32
    0x86: ("I", 4, 0xFFFFFFFF),    # uint32
    0x07: ("s", 1, None),          # string
    0x88: ("f", 4, None),          # float32
    0x89: ("d", 8, None),          # float64
    0x0A: ("B", 1, 0x00),          # uint8z
    0x8B: ("H", 2, 0x0000),        # uint16z
    0x8C: ("I", 4, 0x00000000),    # uint32z
    0x0D: ("B", 1, 0xFF),          # byte
    0x8E: ("q", 8, 0x7FFFFFFFFFFFFFFF),
    0x8F: ("Q", 8, 0xFFFFFFFFFFFFFFFF),
    0x90: ("Q", 8, 0x0000000000000000),
}

_FIT_SPORT_ENUM = {
    0: "other",
    1: "running",
    2: "cycling",
    4: "other",   # fitness_equipment (elliptical / stair stepper / etc.)
    5: "swimming",
    10: "other",  # training / strength
    11: "other",  # walking
    15: "rowing",
    17: "other",  # hiking
}

_FIT_SWIM_STROKE_ENUM = {
    0: "FREESTYLE",
    1: "BACKSTROKE",
    2: "BREASTSTROKE",
    3: "BUTTERFLY",
    4: "DRILL",
    5: "MIXED",
    6: "IM",
}

_FIT_EPOCH = datetime(1989, 12, 31, 0, 0, 0, tzinfo=timezone.utc)


def _decode_fit_field(raw: bytes, base_type: int, endian: str) -> Any:
    spec = _FIT_BASE_TYPES.get(base_type)
    if not spec:
        return None
    fmt_char, unit_size, invalid = spec
    if fmt_char == "s":
        return raw.split(b"\x00", 1)[0].decode("utf-8", errors="replace").strip() or None
    if len(raw) < unit_size:
        return None
    if len(raw) == unit_size:
        val = struct.unpack(endian + fmt_char, raw)[0]
        if isinstance(val, float) and not math.isfinite(val):
            return None
        if invalid is not None and val == invalid:
            return None
        return val
    # Array field: return first valid scalar or list
    cnt = len(raw) // unit_size
    vals = struct.unpack(endian + fmt_char * cnt, raw[: cnt * unit_size])
    clean = [v for v in vals if v != invalid and not (isinstance(v, float) and not math.isfinite(v))]
    return clean if clean else None


def parse_fit_file(fit_path: Path) -> Dict[str, Any]:
    """Minimal zero-dependency Garmin .FIT binary parser covering Session, Lap, Record, and Length."""
    data = fit_path.read_bytes()
    if len(data) < 14:
        raise ValueError(f"FIT file too small: {fit_path.name}")
    hdr_size = data[0]
    if hdr_size < 12 or data[8:12] != b".FIT":
        raise ValueError(f"Not a valid .FIT header: {fit_path.name}")
    data_size = struct.unpack_from("<I", data, 4)[0]
    pos = hdr_size
    end = min(len(data), hdr_size + data_size)

    local_defs: Dict[int, Dict[str, Any]] = {}
    sessions: List[Dict[int, Any]] = []
    laps: List[Dict[int, Any]] = []
    records: List[Dict[int, Any]] = []
    lengths: List[Dict[int, Any]] = []
    last_ts: Optional[int] = None

    while pos < end:
        rec_hdr = data[pos]
        pos += 1

        if rec_hdr & 0x80:
            # Compressed timestamp data message
            local_num = (rec_hdr >> 5) & 0x03
            time_offset = rec_hdr & 0x1F
            defn = local_defs.get(local_num)
            if not defn:
                break
            if last_ts is not None:
                if time_offset >= (last_ts & 0x1F):
                    ts = (last_ts & ~0x1F) + time_offset
                else:
                    ts = (last_ts & ~0x1F) + time_offset + 0x20
                last_ts = ts
            else:
                ts = None
            row: Dict[int, Any] = {}
            if ts is not None:
                row[253] = ts
            for fnum, fsize, btype in defn["fields"]:
                if pos + fsize > end:
                    pos = end
                    break
                val = _decode_fit_field(data[pos : pos + fsize], btype, defn["endian"])
                pos += fsize
                if val is not None:
                    row[fnum] = val
            pos += defn["dev_size"]
            gnum = defn["global_num"]
            if gnum == 18:
                sessions.append(row)
            elif gnum == 19:
                laps.append(row)
            elif gnum == 20:
                records.append(row)
            elif gnum == 101:
                lengths.append(row)
            continue

        is_def = bool(rec_hdr & 0x40)
        has_dev = bool(rec_hdr & 0x20)
        local_num = rec_hdr & 0x0F

        if is_def:
            if pos + 5 > end:
                break
            arch = data[pos + 1]
            endian = ">" if arch else "<"
            global_num = struct.unpack_from(endian + "H", data, pos + 2)[0]
            n_fields = data[pos + 4]
            pos += 5
            fields: List[Tuple[int, int, int]] = []
            for _ in range(n_fields):
                if pos + 3 > end:
                    break
                fields.append((data[pos], data[pos + 1], data[pos + 2]))
                pos += 3
            dev_size = 0
            if has_dev and pos < end:
                n_dev = data[pos]
                pos += 1
                for _ in range(n_dev):
                    if pos + 3 > end:
                        break
                    dev_size += data[pos + 1]
                    pos += 3
            local_defs[local_num] = {
                "global_num": global_num,
                "endian": endian,
                "fields": fields,
                "dev_size": dev_size,
            }
        else:
            defn = local_defs.get(local_num)
            if not defn:
                break
            row = {}
            for fnum, fsize, btype in defn["fields"]:
                if pos + fsize > end:
                    pos = end
                    break
                val = _decode_fit_field(data[pos : pos + fsize], btype, defn["endian"])
                pos += fsize
                if val is not None:
                    row[fnum] = val
            pos += defn["dev_size"]
            if 253 in row and isinstance(row[253], int):
                last_ts = row[253]
            gnum = defn["global_num"]
            if gnum == 18:
                sessions.append(row)
            elif gnum == 19:
                laps.append(row)
            elif gnum == 20:
                records.append(row)
            elif gnum == 101:
                lengths.append(row)

    return _fit_rows_to_bundle(fit_path, sessions, laps, records, lengths)


def _fit_ts_iso(fit_sec: Optional[int]) -> str:
    if fit_sec is None:
        return ""
    try:
        dt = _FIT_EPOCH + timedelta(seconds=int(fit_sec))
        return dt.astimezone().isoformat(timespec="seconds")
    except Exception:
        return ""


def _fit_rows_to_bundle(
    fit_path: Path,
    sessions: List[Dict[int, Any]],
    laps: List[Dict[int, Any]],
    records: List[Dict[int, Any]],
    lengths: List[Dict[int, Any]],
) -> Dict[str, Any]:
    sess = sessions[-1] if sessions else {}
    sport_enum = sess.get(5)
    sport = _FIT_SPORT_ENUM.get(sport_enum, "other") if isinstance(sport_enum, int) else "other"

    start_iso = _fit_ts_iso(sess.get(2) or (records[0].get(253) if records else None))
    end_iso = _fit_ts_iso(sess.get(253) or (records[-1].get(253) if records else None))
    date_str = start_iso[:10] if start_iso else datetime.fromtimestamp(fit_path.stat().st_mtime).strftime("%Y-%m-%d")

    elapsed_s = (_num(sess.get(7)) or 0.0) / 1000.0
    moving_s = (_num(sess.get(8)) or elapsed_s * 1000.0) / 1000.0
    dist_m = (_num(sess.get(9)) or 0.0) / 100.0
    calories = _num(sess.get(11))
    avg_hr = _num(sess.get(16))
    max_hr = _num(sess.get(17))
    avg_cad = _num(sess.get(18))
    max_cad = _num(sess.get(19))
    avg_w = _num(sess.get(20))
    max_w = _num(sess.get(21))
    elev_gain = _num(sess.get(22))
    np_w = _num(sess.get(34))
    tss = _num(sess.get(35))
    if_val = (_num(sess.get(36)) / 1000.0) if _num(sess.get(36)) is not None else None
    pool_len = (_num(sess.get(44)) / 100.0) if _num(sess.get(44)) is not None else None
    avg_spd = (_num(sess.get(124)) or _num(sess.get(14)) or 0.0) / 1000.0
    max_spd = (_num(sess.get(125)) or _num(sess.get(15)) or 0.0) / 1000.0

    # Parse second-by-second records
    t0 = records[0].get(253) if records else None
    streams: Dict[str, List[Optional[float]]] = {
        "time": [],
        "distance": [],
        "watts": [],
        "heartrate": [],
        "cadence": [],
        "velocity": [],
        "altitude": [],
        "gct_ms": [],
        "vo_mm": [],
        "step_length_mm": [],
    }
    for r in records:
        ts = r.get(253)
        t_rel = float(ts - t0) if (ts is not None and t0 is not None) else float(len(streams["time"]))
        d_m = (_num(r.get(5)) / 100.0) if _num(r.get(5)) is not None else None
        spd = (_num(r.get(73)) if _num(r.get(73)) is not None else _num(r.get(6)))
        spd_ms = (spd / 1000.0) if spd is not None else None
        alt_raw = _num(r.get(78)) if _num(r.get(78)) is not None else _num(r.get(2))
        alt_m = (alt_raw / 5.0 - 500.0) if alt_raw is not None else None
        cad = _num(r.get(4))
        frac_cad = _num(r.get(53))
        if cad is not None and frac_cad is not None:
            cad = cad + frac_cad / 128.0
        # FIT running cadence is single-foot (rpm); double when <120 for running
        if sport == "running" and cad is not None and 40 <= cad <= 115:
            cad = cad * 2.0
        vo = (_num(r.get(39)) / 10.0) if _num(r.get(39)) is not None else None  # mm
        gct = (_num(r.get(41)) / 10.0) if _num(r.get(41)) is not None else None  # ms
        sl = (_num(r.get(85)) / 10.0) if _num(r.get(85)) is not None else None  # mm

        streams["time"].append(t_rel)
        streams["distance"].append(d_m)
        streams["watts"].append(_num(r.get(7)))
        streams["heartrate"].append(_num(r.get(3)))
        streams["cadence"].append(cad)
        streams["velocity"].append(spd_ms)
        streams["altitude"].append(alt_m)
        streams["gct_ms"].append(gct)
        streams["vo_mm"].append(vo)
        streams["step_length_mm"].append(sl)

    if sport == "running" and avg_cad is not None and 40 <= avg_cad <= 115:
        avg_cad *= 2.0
    if sport == "running" and max_cad is not None and 40 <= max_cad <= 115:
        max_cad *= 2.0

    # Parse laps
    norm_laps: List[Dict[str, Any]] = []
    for idx, lp in enumerate(laps, 1):
        lp_t = (_num(lp.get(8)) or _num(lp.get(7)) or 0.0) / 1000.0
        lp_d = (_num(lp.get(9)) or 0.0) / 100.0
        lp_spd = (_num(lp.get(110)) or _num(lp.get(13)) or 0.0) / 1000.0
        if lp_spd <= 0 and lp_t > 0 and lp_d > 0:
            lp_spd = lp_d / lp_t
        lp_cad = _num(lp.get(17))
        if sport == "running" and lp_cad is not None and 40 <= lp_cad <= 115:
            lp_cad *= 2.0
        norm_laps.append({
            "index": idx,
            "label": f"Lap {idx}",
            "duration_sec": round(lp_t, 1),
            "distance_m": round(lp_d, 1),
            "avg_watts": _num(lp.get(19)),
            "normalized_power": _num(lp.get(33)),
            "avg_hr": _num(lp.get(15)),
            "max_hr": _num(lp.get(16)),
            "avg_cadence": round(lp_cad, 1) if lp_cad is not None else None,
            "avg_speed_ms": round(lp_spd, 3) if lp_spd > 0 else None,
            "elevation_gain_m": _num(lp.get(21)),
            "total_strokes": _num(lp.get(10)),
            "swim_stroke": _FIT_SWIM_STROKE_ENUM.get(lp.get(38)) if isinstance(lp.get(38), int) else None,
        })

    # Parse swimming lengths (FIT global message 101)
    norm_lengths: List[Dict[str, Any]] = []
    for idx, ln in enumerate(lengths, 1):
        # field 12: length_type (0=idle/rest, 1=active)
        ltype = ln.get(12)
        active = True if (ltype is None or ltype == 1) else False
        ln_t = (_num(ln.get(4)) or _num(ln.get(3)) or 0.0) / 1000.0
        strokes = _num(ln.get(5))
        stroke_code = ln.get(7)
        stroke_name = _FIT_SWIM_STROKE_ENUM.get(stroke_code, "FREESTYLE") if isinstance(stroke_code, int) else "FREESTYLE"
        norm_lengths.append({
            "index": idx,
            "active": active,
            "duration_sec": round(ln_t, 2),
            "distance_m": pool_len if (active and pool_len) else 0.0,
            "strokes": int(strokes) if strokes is not None else None,
            "stroke_rate_spm": _num(ln.get(6)),
            "stroke_type": stroke_name if active else "REST",
        })

    return {
        "source": "fit_file",
        "source_file": fit_path.name,
        "activity_id": re.sub(r"[^A-Za-z0-9_-]", "", fit_path.stem)[:24],
        "sport": sport,
        "name": fit_path.stem,
        "date": date_str,
        "start_local": start_iso,
        "end_local": end_iso,
        "duration_sec": moving_s or elapsed_s,
        "elapsed_sec": elapsed_s or moving_s,
        "distance_m": dist_m,
        "calories": calories,
        "avg_hr": avg_hr,
        "max_hr": max_hr,
        "avg_watts": avg_w,
        "max_watts": max_w,
        "normalized_power": np_w,
        "tss": tss,
        "intensity_factor": if_val,
        "avg_cadence": avg_cad,
        "max_cadence": max_cad,
        "avg_speed_ms": avg_spd if avg_spd > 0 else (dist_m / moving_s if moving_s > 0 else None),
        "max_speed_ms": max_spd if max_spd > 0 else None,
        "elevation_gain_m": elev_gain,
        "pool_length_m": pool_len,
        "streams": streams,
        "laps": norm_laps,
        "lengths": norm_lengths,
    }


# ============================================================================
# Direct API Fetchers: Intervals.icu + Garmin Official Personal API
# ============================================================================
def _intervals_headers(cfg: Dict[str, Any]) -> Tuple[Optional[str], Dict[str, str]]:
    api_key = str(cfg.get("api_key") or "").strip()
    athlete_id = str(cfg.get("athlete_id") or "0").strip() or "0"
    if not api_key:
        return None, {}
    token = base64.b64encode(f"API_KEY:{api_key}".encode("utf-8")).decode("ascii")
    headers = {
        "Authorization": f"Basic {token}",
        "Accept": "application/json",
        "User-Agent": "PF550_Z-Coach/2.0",
    }
    base = f"https://intervals.icu/api/v1/athlete/{urllib.parse.quote(athlete_id, safe='')}"
    return base, headers


def _http_get_json_safe(url: str, headers: Dict[str, str], timeout: int = 25) -> Any:
    req = urllib.request.Request(url, headers=headers, method="GET")
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8", errors="replace"))


def _dedup_activities(rows: List[Dict[str, Any]], drop_micro: bool = False) -> List[Dict[str, Any]]:
    """Deduplicate activities across Intervals.icu, Garmin, history, and context snapshots."""
    # Sort so intervals.icu records are processed first (richer HR zones & unified load), then garmin
    def _prio(a: Dict[str, Any]) -> Tuple[int, str, str]:
        src = str(a.get("source") or "").lower()
        p = 0 if "intervals" in src else 1
        return (p, str(a.get("date") or ""), str(a.get("id") or ""))

    kept: List[Dict[str, Any]] = []
    seen_ids = set()

    for raw in sorted(rows, key=_prio):
        a = dict(raw)
        m_min = float(a.get("moving_min") or 0.0)
        dist_m = float(a.get("distance_m") or 0.0)
        if drop_micro and m_min < 1.0 and dist_m < 100.0:
            continue

        aid = str(a.get("id") or "").strip()
        src = str(a.get("source") or "").lower()
        if aid and (src, aid) in seen_ids:
            continue

        d_str = str(a.get("date") or "")[:10]
        sp = classify_sport(a.get("type"))
        matched_idx = None
        for idx, ex in enumerate(kept):
            if str(ex.get("date") or "")[:10] != d_str:
                continue
            if classify_sport(ex.get("type")) != sp:
                continue
            ex_m = float(ex.get("moving_min") or 0.0)
            ex_d = float(ex.get("distance_m") or 0.0)
            tol_m = max(1.5, max(m_min, ex_m) * 0.08)
            dur_close = abs(m_min - ex_m) <= tol_m
            dist_close = (
                dist_m <= 0 or ex_d <= 0
                or abs(dist_m - ex_d) <= max(120.0, max(dist_m, ex_d) * 0.05)
            )
            # Same source + different id -> genuinely separate workout on same day unless identical start_local
            ex_src = str(ex.get("source") or "").lower()
            ex_id = str(ex.get("id") or "").strip()
            same_src_diff_id = (
                src == ex_src and aid and ex_id and aid != ex_id
                and str(a.get("start_local") or "")[:16] != str(ex.get("start_local") or "")[:16]
            )
            if same_src_diff_id:
                continue
            if dur_close and dist_close:
                matched_idx = idx
                break

        if matched_idx is not None:
            # Enrich existing primary record with any missing fields (e.g. avg_watts from Garmin)
            ex = kept[matched_idx]
            for k in ("avg_watts", "avg_hr", "max_hr", "calories", "hr_zone_secs", "decoupling_pct"):
                if ex.get(k) is None and a.get(k) is not None:
                    ex[k] = a[k]
            if aid:
                seen_ids.add((src, aid))
            continue

        if aid:
            seen_ids.add((src, aid))
        kept.append(a)

    return kept


def list_recent_activities(
    secrets: Dict[str, Any],
    sport_filter: str = "all",
    days: int = 30,
    source: str = "auto",
) -> List[Dict[str, Any]]:
    end_d = date.today()
    start_d = end_d - timedelta(days=max(1, days - 1))
    oldest, newest = start_d.isoformat(), end_d.isoformat()

    acts: List[Dict[str, Any]] = []
    if source in ("auto", "intervals"):
        meta_iv, _, iv_acts = sw.fetch_intervals(secrets.get("intervals") or {}, oldest, newest)
        if meta_iv.get("ok"):
            acts.extend(iv_acts)

    if source in ("auto", "garmin"):
        gm_cfg = secrets.get("garmin") or {}
        if gm_cfg.get("api_key"):
            try:
                base_url = sw._garmin_personal_base(gm_cfg)
                jwt = sw.garmin_personal_exchange_token(str(gm_cfg["api_key"]).strip(), base_url)
                if jwt:
                    _, gm_acts = sw.fetch_garmin_personal_range(
                        jwt, base_url, oldest, newest, fetch_sleep_days=0, fetch_activities=True
                    )
                    acts.extend(gm_acts)
            except Exception:
                pass

    # Fallback to local wellness files if APIs unreachable/unconfigured
    if not acts:
        for cand in (
            DEFAULT_GDRIVE_WELLNESS / "wellness_context.json",
            DEFAULT_LOCAL_LOGS / "wellness_context.json",
            DEFAULT_GDRIVE_WELLNESS / "wellness_history.json",
            DEFAULT_LOCAL_LOGS / "wellness_history.json",
        ):
            if cand.exists():
                try:
                    obj = json.loads(cand.read_text(encoding="utf-8"))
                    rows = obj.get("recent_activities") or obj.get("activities") or []
                    acts = [a for a in rows if oldest <= str(a.get("date") or "") <= newest]
                    if acts:
                        break
                except Exception:
                    pass

    if source == "auto":
        acts = _dedup_activities(acts, drop_micro=False)

    out: List[Dict[str, Any]] = []
    for a in acts:
        sp = classify_sport(a.get("type"))
        if sport_filter != "all" and sp != sport_filter:
            continue
        item = dict(a)
        item["sport"] = sp
        out.append(item)

    out.sort(key=lambda x: str(x.get("start_local") or x.get("date") or ""), reverse=True)
    return out


def fetch_intervals_activity_bundle(secrets: Dict[str, Any], activity_id: str) -> Dict[str, Any]:
    """Fetch full Intervals.icu activity metadata, intervals/laps, and streams."""
    _, headers = _intervals_headers(secrets.get("intervals") or {})
    if not headers:
        raise RuntimeError("Intervals.icu API key is not configured in tools/.secrets.local.json")

    aid = urllib.parse.quote(str(activity_id), safe="")
    detail = _http_get_json_safe(f"https://intervals.icu/api/v1/activity/{aid}", headers)
    if not isinstance(detail, dict):
        raise RuntimeError(f"Unexpected Intervals.icu response for activity {activity_id}")

    intervals_raw: List[Dict[str, Any]] = []
    try:
        iv_obj = _http_get_json_safe(f"https://intervals.icu/api/v1/activity/{aid}/intervals", headers)
        if isinstance(iv_obj, dict) and isinstance(iv_obj.get("icu_intervals"), list):
            intervals_raw = iv_obj["icu_intervals"]
        elif isinstance(iv_obj, list):
            intervals_raw = iv_obj
    except Exception:
        pass

    stream_types = "time,distance,watts,heartrate,cadence,velocity_smooth,altitude,grade_smooth"
    streams: Dict[str, List[Optional[float]]] = {
        "time": [], "distance": [], "watts": [], "heartrate": [],
        "cadence": [], "velocity": [], "altitude": [], "grade": [],
    }
    try:
        st_rows = _http_get_json_safe(
            f"https://intervals.icu/api/v1/activity/{aid}/streams?types={stream_types}",
            headers,
        )
        if isinstance(st_rows, list):
            for st in st_rows:
                tname = str(st.get("type") or "")
                arr = st.get("data")
                if not isinstance(arr, list):
                    continue
                if tname == "velocity_smooth":
                    streams["velocity"] = [_num(v) for v in arr]
                elif tname == "grade_smooth":
                    streams["grade"] = [_num(v) for v in arr]
                elif tname in streams:
                    streams[tname] = [_num(v) for v in arr]
        elif isinstance(st_rows, dict):
            for k_src, k_dst in (
                ("time", "time"), ("distance", "distance"), ("watts", "watts"),
                ("heartrate", "heartrate"), ("cadence", "cadence"),
                ("velocity_smooth", "velocity"), ("altitude", "altitude"), ("grade_smooth", "grade"),
            ):
                if isinstance(st_rows.get(k_src), list):
                    streams[k_dst] = [_num(v) for v in st_rows[k_src]]
    except Exception:
        pass

    sport = classify_sport(detail.get("type"))
    # Normalize running cadence (Intervals sometimes reports single-leg rpm ~85-95 or full spm ~170-190)
    avg_cad = _num(detail.get("average_cadence"))
    if sport == "running" and avg_cad is not None and 40 <= avg_cad <= 115:
        avg_cad *= 2.0
    if sport == "running" and streams["cadence"]:
        pos_cads = [c for c in streams["cadence"] if c is not None and c > 20]
        if pos_cads and (_avg(pos_cads) or 0) <= 115:
            streams["cadence"] = [(c * 2.0 if c is not None else None) for c in streams["cadence"]]

    moving_s = _num(detail.get("moving_time")) or _num(detail.get("elapsed_time")) or 0.0
    elapsed_s = _num(detail.get("elapsed_time")) or moving_s
    dist_m = _num(detail.get("distance")) or 0.0

    norm_laps: List[Dict[str, Any]] = []
    for idx, iv in enumerate(intervals_raw, 1):
        iv_t = _num(iv.get("moving_time")) or _num(iv.get("elapsed_time")) or 0.0
        iv_d = _num(iv.get("distance")) or 0.0
        iv_spd = _num(iv.get("average_speed")) or (iv_d / iv_t if iv_t > 0 and iv_d > 0 else None)
        iv_cad = _num(iv.get("average_cadence"))
        if sport == "running" and iv_cad is not None and 40 <= iv_cad <= 115:
            iv_cad *= 2.0
        norm_laps.append({
            "index": idx,
            "label": str(iv.get("label") or iv.get("type") or f"段 {idx}"),
            "duration_sec": round(iv_t, 1),
            "distance_m": round(iv_d, 1),
            "avg_watts": _num(iv.get("average_watts")),
            "normalized_power": _num(iv.get("weighted_average_watts")),
            "avg_hr": _num(iv.get("average_heartrate")),
            "max_hr": _num(iv.get("max_heartrate")),
            "avg_cadence": round(iv_cad, 1) if iv_cad is not None else None,
            "avg_speed_ms": round(iv_spd, 3) if iv_spd else None,
            "elevation_gain_m": _num(iv.get("total_elevation_gain")),
            "decoupling_pct": _num(iv.get("decoupling")),
        })

    start_local = str(detail.get("start_date_local") or detail.get("start_date") or "")
    date_str = start_local[:10] if len(start_local) >= 10 else date.today().isoformat()

    return {
        "source": "intervals.icu",
        "activity_id": str(detail.get("id") or activity_id),
        "sport": sport,
        "raw_type": str(detail.get("type") or ""),
        "name": str(detail.get("name") or ""),
        "date": date_str,
        "start_local": start_local,
        "start_date": str(detail.get("start_date") or ""),
        "duration_sec": moving_s,
        "elapsed_sec": elapsed_s,
        "distance_m": dist_m,
        "calories": _num(detail.get("calories")),
        "avg_hr": _num(detail.get("average_heartrate")),
        "max_hr": _num(detail.get("max_heartrate")),
        "avg_watts": _num(detail.get("icu_average_watts")) or _num(detail.get("average_watts")),
        "max_watts": _num(detail.get("max_watts")),
        "normalized_power": _num(detail.get("icu_weighted_avg_watts")) or _num(detail.get("weighted_average_watts")),
        "variability_index": _num(detail.get("icu_variability_index")),
        "intensity_factor": (_num(detail.get("icu_intensity")) / 100.0) if _num(detail.get("icu_intensity")) is not None else None,
        "tss": _num(detail.get("icu_training_load")),
        "ftp": _num(detail.get("icu_ftp")),
        "decoupling_pct": _num(detail.get("decoupling")),
        "avg_cadence": avg_cad,
        "max_cadence": _num(detail.get("max_cadence")),
        "avg_speed_ms": _num(detail.get("average_speed")) or (dist_m / moving_s if moving_s > 0 else None),
        "max_speed_ms": _num(detail.get("max_speed")),
        "gap_ms": _num(detail.get("gap")),
        "elevation_gain_m": _num(detail.get("total_elevation_gain")),
        "avg_stride_m": _num(detail.get("average_stride")),
        "lr_balance": _num(detail.get("avg_lr_balance")),
        "pool_length_m": _num(detail.get("pool_length")),
        "hr_zone_secs": detail.get("icu_hr_zone_times") if isinstance(detail.get("icu_hr_zone_times"), list) else None,
        "power_zone_secs": detail.get("icu_zone_times") if isinstance(detail.get("icu_zone_times"), list) else None,
        "streams": streams,
        "laps": norm_laps,
        "lengths": [],
    }


def fetch_garmin_activity_bundle(secrets: Dict[str, Any], activity_id: str) -> Dict[str, Any]:
    """Fetch Garmin Official Personal API activity detail + splits (laps/lengths/running dynamics)."""
    gm_cfg = secrets.get("garmin") or {}
    api_key = str(gm_cfg.get("api_key") or "").strip()
    if not api_key:
        raise RuntimeError("Garmin Personal API key is not configured in tools/.secrets.local.json")

    base_url = sw._garmin_personal_base(gm_cfg)
    jwt = sw.garmin_personal_exchange_token(api_key, base_url)
    if not jwt:
        raise RuntimeError("Garmin token exchange returned empty JWT")
    headers = {
        "Authorization": f"Bearer {jwt}",
        "Accept": "application/json",
        "User-Agent": "PF550_Z-Coach/2.0",
    }
    aid = urllib.parse.quote(str(activity_id), safe="")
    detail = _http_get_json_safe(f"{base_url}/activity-service/activity/{aid}", headers)
    if not isinstance(detail, dict):
        raise RuntimeError(f"Unexpected Garmin response for activity {activity_id}")

    splits_obj: Dict[str, Any] = {}
    try:
        sp = _http_get_json_safe(f"{base_url}/activity-service/activity/{aid}/splits", headers)
        if isinstance(sp, dict):
            splits_obj = sp
    except Exception:
        pass

    sd = detail.get("summaryDTO") if isinstance(detail.get("summaryDTO"), dict) else detail
    at = detail.get("activityTypeDTO") or detail.get("activityType") or {}
    tkey = at.get("typeKey") if isinstance(at, dict) else str(at)
    sport = classify_sport(tkey)

    start_local = str(sd.get("startTimeLocal") or detail.get("startTimeLocal") or "")
    start_gmt_raw = str(sd.get("startTimeGMT") or detail.get("startTimeGMT") or "").strip()
    start_date_gmt = ""
    if start_gmt_raw:
        m_gmt = re.match(r"^(\d{4}-\d{2}-\d{2})[T ](\d{2}:\d{2}:\d{2})", start_gmt_raw)
        if m_gmt:
            start_date_gmt = f"{m_gmt.group(1)}T{m_gmt.group(2)}Z"
    date_str = start_local[:10] if len(start_local) >= 10 else date.today().isoformat()
    moving_s = _num(sd.get("movingDuration")) or _num(sd.get("duration")) or 0.0
    elapsed_s = _num(sd.get("elapsedDuration")) or _num(sd.get("duration")) or moving_s
    dist_m = _num(sd.get("distance")) or 0.0

    # Parse laps & nested swimming lengths from Garmin /splits
    norm_laps: List[Dict[str, Any]] = []
    norm_lengths: List[Dict[str, Any]] = []
    lap_dtos = splits_obj.get("lapDTOs") if isinstance(splits_obj.get("lapDTOs"), list) else []
    len_idx = 0
    for idx, lp in enumerate(lap_dtos, 1):
        lp_t = _num(lp.get("movingDuration")) or _num(lp.get("duration")) or 0.0
        lp_d = _num(lp.get("distance")) or 0.0
        lp_spd = _num(lp.get("averageSpeed")) or (lp_d / lp_t if lp_t > 0 and lp_d > 0 else None)
        norm_laps.append({
            "index": idx,
            "label": f"Lap {idx}",
            "duration_sec": round(lp_t, 1),
            "distance_m": round(lp_d, 1),
            "avg_watts": _num(lp.get("averagePower")),
            "normalized_power": _num(lp.get("normalizedPower")),
            "avg_hr": _num(lp.get("averageHR")),
            "max_hr": _num(lp.get("maxHR")),
            "avg_cadence": _num(lp.get("averageRunCadence")) or _num(lp.get("averageBikeCadence")) or _num(lp.get("averageSwimCadence")),
            "avg_speed_ms": round(lp_spd, 3) if lp_spd else None,
            "elevation_gain_m": _num(lp.get("elevationGain")),
            "gct_ms": _num(lp.get("groundContactTime")),
            "vo_cm": (_num(lp.get("verticalOscillation")) / 10.0) if (_num(lp.get("verticalOscillation")) or 0) > 25 else _num(lp.get("verticalOscillation")),
            "stride_m": (_num(lp.get("strideLength")) / 100.0) if (_num(lp.get("strideLength")) or 0) > 10 else _num(lp.get("strideLength")),
            "swolf": _num(lp.get("averageSWOLF")),
            "total_strokes": _num(lp.get("totalNumberOfStrokes")),
            "swim_stroke": str(lp.get("swimStroke") or "") or None,
        })
        for ln in (lp.get("lengthDTOs") or []):
            len_idx += 1
            ln_d = _num(ln.get("distance")) or 0.0
            ln_t = _num(ln.get("duration")) or 0.0
            st_cnt = _num(ln.get("totalNumberOfStrokes"))
            st_type = str(ln.get("swimStroke") or ("REST" if ln_d <= 0 else "FREESTYLE"))
            norm_lengths.append({
                "index": len_idx,
                "active": ln_d > 0,
                "duration_sec": round(ln_t, 2),
                "distance_m": round(ln_d, 1),
                "strokes": int(st_cnt) if st_cnt is not None else None,
                "swolf": _num(ln.get("averageSWOLF")) or ((ln_t + st_cnt) if (ln_d > 0 and st_cnt is not None) else None),
                "stroke_type": st_type,
                "avg_hr": _num(ln.get("averageHR")),
            })

    vo_raw = _num(sd.get("verticalOscillation"))
    vo_cm = (vo_raw / 10.0) if (vo_raw is not None and vo_raw > 25) else vo_raw
    stride_raw = _num(sd.get("strideLength"))
    stride_m = (stride_raw / 100.0) if (stride_raw is not None and stride_raw > 10) else stride_raw

    return {
        "source": "garmin_personal_api",
        "activity_id": str(detail.get("activityId") or activity_id),
        "sport": sport,
        "raw_type": str(tkey),
        "name": str(detail.get("activityName") or ""),
        "date": date_str,
        "start_local": start_local,
        "start_date": start_date_gmt,
        "duration_sec": moving_s,
        "elapsed_sec": elapsed_s,
        "distance_m": dist_m,
        "calories": _num(sd.get("calories")),
        "avg_hr": _num(sd.get("averageHR")),
        "max_hr": _num(sd.get("maxHR")),
        "avg_watts": _num(sd.get("averagePower")),
        "max_watts": _num(sd.get("maxPower")),
        "normalized_power": _num(sd.get("normalizedPower")),
        "tss": _num(sd.get("trainingStressScore")) or _num(sd.get("activityTrainingLoad")),
        "intensity_factor": _num(sd.get("intensityFactor")),
        "avg_cadence": _num(sd.get("averageRunCadence")) or _num(sd.get("averageBikeCadence")) or _num(sd.get("averageSwimCadence")),
        "max_cadence": _num(sd.get("maxRunCadence")) or _num(sd.get("maxBikeCadence")),
        "avg_speed_ms": _num(sd.get("averageSpeed")) or (dist_m / moving_s if moving_s > 0 else None),
        "max_speed_ms": _num(sd.get("maxSpeed")),
        "elevation_gain_m": _num(sd.get("elevationGain")),
        "gct_ms": _num(sd.get("groundContactTime")),
        "vo_cm": round(vo_cm, 2) if vo_cm is not None else None,
        "vr_pct": _num(sd.get("verticalRatio")),
        "avg_stride_m": round(stride_m, 2) if stride_m is not None else None,
        "pool_length_m": _num(sd.get("poolLength")) or _num(detail.get("poolLength")),
        "avg_swolf": _num(sd.get("averageSWOLF")),
        "total_strokes": _num(sd.get("totalNumberOfStrokes")),
        "streams": {},
        "laps": norm_laps,
        "lengths": norm_lengths,
    }


def enrich_intervals_with_garmin(
    iv_bundle: Dict[str, Any],
    secrets: Dict[str, Any],
) -> Dict[str, Any]:
    """If Garmin Personal API is configured, enrich an Intervals bundle with Garmin lengths & running dynamics."""
    gm_cfg = secrets.get("garmin") or {}
    if not str(gm_cfg.get("api_key") or "").strip():
        return iv_bundle
    try:
        base_url = sw._garmin_personal_base(gm_cfg)
        jwt = sw.garmin_personal_exchange_token(str(gm_cfg["api_key"]).strip(), base_url)
        if not jwt:
            return iv_bundle
        d_str = iv_bundle["date"]
        _, gm_acts = sw.fetch_garmin_personal_range(jwt, base_url, d_str, d_str, fetch_sleep_days=0, fetch_activities=True)
        target_min = float(iv_bundle.get("duration_sec") or 0) / 60.0
        match_id = None
        for ga in gm_acts:
            if ga.get("date") == d_str and classify_sport(ga.get("type")) == iv_bundle.get("sport"):
                if abs(float(ga.get("moving_min") or 0) - target_min) <= max(5.0, target_min * 0.2):
                    match_id = ga.get("id")
                    break
        if not match_id:
            return iv_bundle
        gm_b = fetch_garmin_activity_bundle(secrets, str(match_id))
        merged = dict(iv_bundle)
        merged["source"] = "intervals+garmin"
        for k in ("gct_ms", "vo_cm", "vr_pct", "avg_stride_m", "avg_swolf", "pool_length_m", "total_strokes"):
            if merged.get(k) is None and gm_b.get(k) is not None:
                merged[k] = gm_b[k]
        if not merged.get("lengths") and gm_b.get("lengths"):
            merged["lengths"] = gm_b["lengths"]
        if not merged.get("laps") and gm_b.get("laps"):
            merged["laps"] = gm_b["laps"]
        return merged
    except Exception:
        return iv_bundle


# ============================================================================
# Deterministic Sport-Specific Extractors
# ============================================================================
def _tz_aware_iso(val: Optional[str]) -> str:
    s = str(val or "").strip()
    if not s:
        return ""
    if re.search(r"(?:Z|[+-]\d{2}:?\d{2})$", s, re.IGNORECASE):
        return s
    m = re.match(r"^(\d{4}-\d{2}-\d{2})[T ](\d{2}:\d{2}(?::\d{2})?)", s)
    if m:
        try:
            dt = datetime.fromisoformat(f"{m.group(1)}T{m.group(2)}")
            return dt.astimezone().isoformat(timespec="seconds")
        except ValueError:
            pass
    return ""


def _make_session_id(sport: str, date_str: str, act_id: str) -> str:
    d_compact = re.sub(r"[^0-9]", "", date_str)[:8] or datetime.now().strftime("%Y%m%d")
    tag = SPORT_PREFIX.get(sport, "SPT")
    clean_id = re.sub(r"[^A-Za-z0-9]", "", str(act_id or ""))[:14] or datetime.now().strftime("%H%M%S")
    return f"{d_compact}_{tag}_{clean_id}"


def _build_stream_splits(
    streams: Dict[str, List[Optional[float]]],
    chunk_dist_m: float,
    sport: str,
) -> List[Dict[str, Any]]:
    dist_arr = streams.get("distance") or []
    time_arr = streams.get("time") or []
    w_arr = streams.get("watts") or []
    hr_arr = streams.get("heartrate") or []
    cad_arr = streams.get("cadence") or []
    vel_arr = streams.get("velocity") or []
    alt_arr = streams.get("altitude") or []
    n = len(time_arr)
    if n < 5 or len(dist_arr) < 5:
        return []
    max_d = max((d for d in dist_arr if d is not None), default=0.0)
    if max_d < chunk_dist_m * 0.5:
        return []

    splits: List[Dict[str, Any]] = []
    cur_bucket = 1
    seg_indices: List[int] = []

    def _flush(b_idx: int, idxs: List[int]) -> None:
        if len(idxs) < 2:
            return
        i0, i1 = idxs[0], idxs[-1]
        t0, t1 = time_arr[i0] or 0.0, time_arr[i1] or 0.0
        d0, d1 = dist_arr[i0] or 0.0, dist_arr[i1] or 0.0
        dt = max(1.0, t1 - t0)
        dd = max(0.0, d1 - d0)
        ws = [w_arr[i] for i in idxs if i < len(w_arr) and w_arr[i] is not None]
        hrs = [hr_arr[i] for i in idxs if i < len(hr_arr) and hr_arr[i] is not None and hr_arr[i] > 40]
        cads = [cad_arr[i] for i in idxs if i < len(cad_arr) and cad_arr[i] is not None and cad_arr[i] > 0]
        vels = [vel_arr[i] for i in idxs if i < len(vel_arr) and vel_arr[i] is not None and vel_arr[i] > 0.2]
        alts = [alt_arr[i] for i in idxs if i < len(alt_arr) and alt_arr[i] is not None]
        elev_g = 0.0
        for a, b in zip(alts, alts[1:]):
            if b > a:
                elev_g += b - a
        spd = dd / dt if dd > 50 else (_avg(vels) or 0.0)
        label = f"{int(round(chunk_dist_m / 1000.0 * b_idx))}km" if chunk_dist_m >= 1000 else f"{int(chunk_dist_m * b_idx)}m"
        splits.append({
            "index": b_idx,
            "label": label,
            "duration_sec": round(dt, 1),
            "distance_m": round(dd, 1),
            "avg_watts": round(_avg(ws), 1) if ws else None,
            "normalized_power": compute_normalized_power(ws) if (sport == "cycling" and len(ws) >= 15) else None,
            "avg_hr": round(_avg(hrs), 1) if hrs else None,
            "max_hr": round(max(hrs), 1) if hrs else None,
            "avg_cadence": round(_avg(cads), 1) if cads else None,
            "avg_speed_ms": round(spd, 3) if spd > 0 else None,
            "elevation_gain_m": round(elev_g, 1) if alts else None,
        })

    for i in range(n):
        d = dist_arr[i]
        if d is None:
            continue
        seg_indices.append(i)
        if d >= cur_bucket * chunk_dist_m:
            _flush(cur_bucket, seg_indices)
            cur_bucket += 1
            seg_indices = [i]
    if len(seg_indices) >= 5:
        _flush(cur_bucket, seg_indices)
    return splits


def extract_cycling_report(bundle: Dict[str, Any]) -> Dict[str, Any]:
    streams = bundle.get("streams") or {}
    w_raw = [w for w in (streams.get("watts") or []) if w is not None]
    hr_raw = [h for h in (streams.get("heartrate") or []) if h is not None and h > 40]
    cad_raw = [c for c in (streams.get("cadence") or []) if c is not None]
    cad_pos = [c for c in cad_raw if c > 15]
    vel_raw = [v for v in (streams.get("velocity") or []) if v is not None and v >= 0]
    alt_raw = [a for a in (streams.get("altitude") or []) if a is not None]

    dur_s = float(bundle.get("duration_sec") or 0.0)
    if dur_s <= 0 and streams.get("time"):
        t_clean = [t for t in streams["time"] if t is not None]
        dur_s = (t_clean[-1] - t_clean[0]) if len(t_clean) >= 2 else 0.0
    dist_m = float(bundle.get("distance_m") or 0.0)
    if dist_m <= 0 and streams.get("distance"):
        d_clean = [d for d in streams["distance"] if d is not None]
        dist_m = d_clean[-1] if d_clean else 0.0

    avg_w = _num(bundle.get("avg_watts")) or (round(_avg(w_raw), 1) if w_raw else None)
    max_w = _num(bundle.get("max_watts")) or (round(max(w_raw), 1) if w_raw else None)
    np_w = _num(bundle.get("normalized_power")) or (compute_normalized_power(w_raw) if w_raw else avg_w)
    vi = _num(bundle.get("variability_index"))
    if vi is None and np_w and avg_w and avg_w > 0:
        vi = np_w / avg_w
    vi = round(vi, 3) if vi is not None else None

    avg_hr = _num(bundle.get("avg_hr")) or (round(_avg(hr_raw), 1) if hr_raw else None)
    max_hr = _num(bundle.get("max_hr")) or (round(max(hr_raw), 1) if hr_raw else None)
    ef = round((np_w or avg_w) / avg_hr, 2) if ((np_w or avg_w) and avg_hr and avg_hr > 40) else None
    decoupling = _num(bundle.get("decoupling_pct"))
    if decoupling is None and streams.get("watts") and streams.get("heartrate"):
        decoupling = compute_aerobic_decoupling(streams["watts"], streams["heartrate"])
    decoupling = round(decoupling, 2) if decoupling is not None else None

    avg_cad = _num(bundle.get("avg_cadence")) or (round(_avg(cad_pos), 1) if cad_pos else None)
    max_cad = _num(bundle.get("max_cadence")) or (round(max(cad_pos), 1) if cad_pos else None)
    cad_std = round(_std(cad_pos), 1) if len(cad_pos) >= 5 else None
    coasting_pct = None
    if len(w_raw) >= 10:
        coasting_pct = round(sum(1 for w in w_raw if w < 10) / len(w_raw) * 100.0, 1)
    elif len(cad_raw) >= 10:
        coasting_pct = round(sum(1 for c in cad_raw if c < 15) / len(cad_raw) * 100.0, 1)

    avg_spd_ms = _num(bundle.get("avg_speed_ms")) or (dist_m / dur_s if dur_s > 0 else (_avg(vel_raw) or 0.0))
    avg_spd_kmh = round(avg_spd_ms * 3.6, 1) if avg_spd_ms else 0.0
    max_spd_ms = _num(bundle.get("max_speed_ms")) or (max(vel_raw) if vel_raw else 0.0)
    max_spd_kmh = round(max_spd_ms * 3.6, 1) if max_spd_ms else 0.0

    elev_gain = _num(bundle.get("elevation_gain_m"))
    if elev_gain is None and len(alt_raw) >= 2:
        elev_gain = round(sum(max(0.0, b - a) for a, b in zip(alt_raw, alt_raw[1:])), 1)

    if_val = _num(bundle.get("intensity_factor"))
    ftp = _num(bundle.get("ftp"))
    if if_val is None and np_w and ftp and ftp > 50:
        if_val = round(np_w / ftp, 3)
    tss = _num(bundle.get("tss"))
    if tss is None and if_val and dur_s > 0:
        tss = round((dur_s * (np_w or avg_w or 0) * if_val) / (max(1.0, ftp or 200.0) * 36.0), 1)

    hr_zone_pcts = _zone_pcts_from_secs(bundle.get("hr_zone_secs"))
    if not hr_zone_pcts and hr_raw:
        hr_zone_pcts = _estimate_hr_zone_pcts(hr_raw, max_hr or 185.0)
    power_zone_pcts = _zone_pcts_from_secs(bundle.get("power_zone_secs"))

    # Splits: use API/FIT laps if >= 2, else auto-chunk every 5km (or 10km for >50km rides)
    raw_laps = bundle.get("laps") or []
    if len(raw_laps) < 2 and streams.get("distance"):
        chunk_m = 10000.0 if dist_m >= 50000 else (5000.0 if dist_m >= 12000 else 2000.0)
        raw_laps = _build_stream_splits(streams, chunk_m, "cycling")
    splits: List[Dict[str, Any]] = []
    for sp in raw_laps:
        sp_w = _num(sp.get("avg_watts"))
        sp_np = _num(sp.get("normalized_power")) or sp_w
        sp_hr = _num(sp.get("avg_hr"))
        sp_spd = _num(sp.get("avg_speed_ms"))
        splits.append({
            "label": sp.get("label") or f"段 {sp.get('index', len(splits) + 1)}",
            "distance_km": round(float(sp.get("distance_m") or 0) / 1000.0, 2),
            "duration_str": fmt_duration(float(sp.get("duration_sec") or 0)),
            "avg_speed_kmh": round(sp_spd * 3.6, 1) if sp_spd else None,
            "avg_watts": round(sp_w, 1) if sp_w is not None else None,
            "np": round(sp_np, 1) if sp_np is not None else None,
            "vi": round(sp_np / sp_w, 2) if (sp_np and sp_w and sp_w > 0) else None,
            "avg_hr": round(sp_hr, 1) if sp_hr is not None else None,
            "ef": round((sp_np or sp_w) / sp_hr, 2) if ((sp_np or sp_w) and sp_hr and sp_hr > 40) else None,
            "avg_cadence": _num(sp.get("avg_cadence")),
            "elevation_gain_m": _num(sp.get("elevation_gain_m")),
        })

    # Downsampled time series for chart
    t_arr = streams.get("time") or []
    idxs = downsample_indices(len(t_arr), 120)
    time_series: List[Dict[str, Any]] = []
    for i in idxs:
        d_val = streams["distance"][i] if i < len(streams.get("distance") or []) else None
        w_val = streams["watts"][i] if i < len(streams.get("watts") or []) else None
        hr_val = streams["heartrate"][i] if i < len(streams.get("heartrate") or []) else None
        c_val = streams["cadence"][i] if i < len(streams.get("cadence") or []) else None
        v_val = streams["velocity"][i] if i < len(streams.get("velocity") or []) else None
        a_val = streams["altitude"][i] if i < len(streams.get("altitude") or []) else None
        time_series.append({
            "t_min": round((t_arr[i] or 0.0) / 60.0, 1),
            "d_km": round((d_val or 0.0) / 1000.0, 2) if d_val is not None else None,
            "w": round(w_val) if w_val is not None else None,
            "hr": round(hr_val) if hr_val is not None else None,
            "cad": round(c_val) if c_val is not None else None,
            "spd": round(v_val * 3.6, 1) if v_val is not None else None,
            "elev": round(a_val, 1) if a_val is not None else None,
        })

    # Deterministic baseline scores
    sc_power = 84
    if vi is not None:
        sc_power = int(round(_clamp(100 - max(0.0, vi - 1.04) * 140.0, 50, 98)))
    sc_eff = 82
    if decoupling is not None:
        sc_eff = int(round(_clamp(96 - max(0.0, abs(decoupling) - 2.0) * 3.5, 48, 98)))
    sc_cad = 84
    if avg_cad is not None:
        pen_cad = abs(avg_cad - 86.0) * 0.7 + max(0.0, (coasting_pct or 0.0) - 10.0) * 1.1
        sc_cad = int(round(_clamp(95 - pen_cad, 52, 98)))
    sc_pacing = 84
    valid_sp_w = [s["avg_watts"] for s in splits if s.get("avg_watts") and s["avg_watts"] > 20]
    if len(valid_sp_w) >= 2:
        drop = (valid_sp_w[0] - valid_sp_w[-1]) / max(1.0, valid_sp_w[0]) * 100.0
        sc_pacing = int(round(_clamp(92 - max(0.0, drop) * 1.4, 52, 98)))
    overall = int(round(sc_power * 0.28 + sc_eff * 0.28 + sc_cad * 0.20 + sc_pacing * 0.24))

    session_id = _make_session_id("cycling", bundle["date"], bundle.get("activity_id") or "")
    return {
        "schema_version": "2.0",
        "sport": "cycling",
        "sport_label": SPORT_LABELS["cycling"],
        "session_id": session_id,
        "date": bundle["date"],
        "started_at": _tz_aware_iso(bundle.get("start_date") or bundle.get("start_local")),
        "time_range": (bundle.get("start_local") or "")[11:16] or "",
        "activity_name": bundle.get("name") or f"骑行 {round(dist_m / 1000.0, 1)}km",
        "data_source": bundle.get("source") or "api",
        "exported_at": datetime.now().astimezone().isoformat(timespec="seconds"),
        "summary": {
            "distance_m": int(round(dist_m)),
            "distance_km": round(dist_m / 1000.0, 2),
            "duration_sec": round(dur_s, 1),
            "duration_str": fmt_duration(dur_s),
            "calories": int(round(bundle["calories"])) if bundle.get("calories") else None,
            "avg_watts": round(avg_w, 1) if avg_w is not None else None,
            "max_watts": round(max_w, 1) if max_w is not None else None,
            "normalized_power": round(np_w, 1) if np_w is not None else None,
            "avg_speed_kmh": avg_spd_kmh,
            "max_speed_kmh": max_spd_kmh,
            "avg_hr": round(avg_hr, 1) if avg_hr is not None else None,
            "max_hr": int(round(max_hr)) if max_hr is not None else None,
            "avg_cadence": round(avg_cad, 1) if avg_cad is not None else None,
            "training_load": round(tss, 1) if tss is not None else None,
        },
        "sport_metrics": {
            "normalized_power": round(np_w, 1) if np_w is not None else None,
            "variability_index": vi,
            "intensity_factor": round(if_val, 3) if if_val is not None else None,
            "tss": round(tss, 1) if tss is not None else None,
            "ftp": round(ftp, 1) if ftp is not None else None,
            "ef": ef,
            "decoupling_pct": decoupling,
            "avg_cadence": round(avg_cad, 1) if avg_cad is not None else None,
            "max_cadence": round(max_cad, 1) if max_cad is not None else None,
            "cadence_std": cad_std,
            "coasting_pct": coasting_pct,
            "elevation_gain_m": round(elev_gain, 1) if elev_gain is not None else None,
            "lr_balance": bundle.get("lr_balance"),
            "hr_zone_pcts": hr_zone_pcts,
            "power_zone_pcts": power_zone_pcts,
        },
        "splits": splits,
        "time_series": time_series,
        "scores_baseline": {
            "overall": overall,
            "power_discipline": sc_power,
            "aerobic_efficiency": sc_eff,
            "cadence_control": sc_cad,
            "pacing": sc_pacing,
        },
        "ai_coach": None,
        "ai_coach_editions": {},
    }


def extract_running_report(bundle: Dict[str, Any]) -> Dict[str, Any]:
    streams = bundle.get("streams") or {}
    hr_raw = [h for h in (streams.get("heartrate") or []) if h is not None and h > 40]
    cad_raw = [c for c in (streams.get("cadence") or []) if c is not None and c > 80]
    vel_raw = [v for v in (streams.get("velocity") or []) if v is not None and v > 0.5]
    alt_raw = [a for a in (streams.get("altitude") or []) if a is not None]
    w_raw = [w for w in (streams.get("watts") or []) if w is not None and w > 0]
    gct_raw = [g for g in (streams.get("gct_ms") or []) if g is not None and 120 <= g <= 450]
    vo_raw = [v / 10.0 for v in (streams.get("vo_mm") or []) if v is not None and 20 <= v <= 200]
    sl_raw = [s / 1000.0 for s in (streams.get("step_length_mm") or []) if s is not None and 300 <= s <= 2500]

    dur_s = float(bundle.get("duration_sec") or 0.0)
    if dur_s <= 0 and streams.get("time"):
        t_clean = [t for t in streams["time"] if t is not None]
        dur_s = (t_clean[-1] - t_clean[0]) if len(t_clean) >= 2 else 0.0
    dist_m = float(bundle.get("distance_m") or 0.0)
    if dist_m <= 0 and streams.get("distance"):
        d_clean = [d for d in streams["distance"] if d is not None]
        dist_m = d_clean[-1] if d_clean else 0.0

    avg_spd = _num(bundle.get("avg_speed_ms")) or (dist_m / dur_s if dur_s > 0 else (_avg(vel_raw) or 0.0))
    avg_pace_s = (1000.0 / avg_spd) if avg_spd and avg_spd > 0.3 else None
    max_spd = _num(bundle.get("max_speed_ms")) or (max(vel_raw) if vel_raw else None)
    best_pace_s = (1000.0 / max_spd) if max_spd and max_spd > 0.5 else None

    # Grade Adjusted Pace (GAP)
    gap_ms = _num(bundle.get("gap_ms"))
    if gap_ms is None and vel_raw and streams.get("grade"):
        gap_spds = []
        for v, g in zip(streams.get("velocity") or [], streams.get("grade") or []):
            if v is not None and v > 0.5 and g is not None:
                gap_spds.append(v * minetti_grade_factor(g / 100.0))
        if gap_spds:
            gap_ms = _avg(gap_spds)
    gap_pace_s = (1000.0 / gap_ms) if (gap_ms and gap_ms > 0.3) else avg_pace_s

    avg_hr = _num(bundle.get("avg_hr")) or (round(_avg(hr_raw), 1) if hr_raw else None)
    max_hr = _num(bundle.get("max_hr")) or (round(max(hr_raw), 1) if hr_raw else None)
    avg_cad = _num(bundle.get("avg_cadence")) or (round(_avg(cad_raw), 1) if cad_raw else None)
    cad_std = round(_std(cad_raw), 1) if len(cad_raw) >= 5 else None

    avg_stride_m = _num(bundle.get("avg_stride_m")) or (round(_avg(sl_raw), 2) if sl_raw else None)
    if avg_stride_m is None and avg_spd and avg_cad and avg_cad > 80:
        avg_stride_m = round((avg_spd * 60.0) / avg_cad, 2)

    ef_speed_hr = round((avg_spd * 60.0) / avg_hr, 2) if (avg_spd and avg_hr and avg_hr > 40) else None
    decoupling = _num(bundle.get("decoupling_pct"))
    if decoupling is None and streams.get("velocity") and streams.get("heartrate"):
        decoupling = compute_aerobic_decoupling(streams["velocity"], streams["heartrate"])
    decoupling = round(decoupling, 2) if decoupling is not None else None

    elev_gain = _num(bundle.get("elevation_gain_m"))
    if elev_gain is None and len(alt_raw) >= 2:
        elev_gain = round(sum(max(0.0, b - a) for a, b in zip(alt_raw, alt_raw[1:])), 1)

    gct_ms = _num(bundle.get("gct_ms")) or (round(_avg(gct_raw), 1) if gct_raw else None)
    vo_cm = _num(bundle.get("vo_cm")) or (round(_avg(vo_raw), 2) if vo_raw else None)
    vr_pct = _num(bundle.get("vr_pct"))
    if vr_pct is None and vo_cm and avg_stride_m and avg_stride_m > 0.3:
        vr_pct = round((vo_cm / (avg_stride_m * 100.0)) * 100.0, 1)
    avg_run_w = _num(bundle.get("avg_watts")) or (round(_avg(w_raw), 1) if w_raw else None)

    hr_zone_pcts = _zone_pcts_from_secs(bundle.get("hr_zone_secs"))
    if not hr_zone_pcts and hr_raw:
        hr_zone_pcts = _estimate_hr_zone_pcts(hr_raw, max_hr or 190.0)

    # Splits: prefer 1km stream splits if available and laps are sparse, else use API/FIT laps
    raw_laps = bundle.get("laps") or []
    if len(raw_laps) < 2 and streams.get("distance"):
        raw_laps = _build_stream_splits(streams, 1000.0, "running")
    splits: List[Dict[str, Any]] = []
    for sp in raw_laps:
        sp_spd = _num(sp.get("avg_speed_ms"))
        sp_pace = (1000.0 / sp_spd) if (sp_spd and sp_spd > 0.3) else None
        sp_hr = _num(sp.get("avg_hr"))
        sp_ef = round((sp_spd * 60.0) / sp_hr, 2) if (sp_spd and sp_hr and sp_hr > 40) else None
        splits.append({
            "label": sp.get("label") or f"第{sp.get('index', len(splits) + 1)}km",
            "distance_km": round(float(sp.get("distance_m") or 0) / 1000.0, 2),
            "duration_str": fmt_duration(float(sp.get("duration_sec") or 0)),
            "pace_sec_km": round(sp_pace, 1) if sp_pace else None,
            "pace_str": fmt_pace_unit(sp_pace),
            "avg_hr": round(sp_hr, 1) if sp_hr is not None else None,
            "ef": sp_ef,
            "avg_cadence": _num(sp.get("avg_cadence")),
            "elevation_gain_m": _num(sp.get("elevation_gain_m")),
            "gct_ms": _num(sp.get("gct_ms")),
        })

    # Split strategy (first half vs second half pace)
    valid_paces = [s["pace_sec_km"] for s in splits if s.get("pace_sec_km")]
    split_fade_pct = None
    split_strategy = "even"
    if len(valid_paces) >= 2:
        mid = len(valid_paces) // 2
        p1 = _avg(valid_paces[:mid]) or 0.0
        p2 = _avg(valid_paces[mid:]) or 0.0
        if p1 > 0:
            split_fade_pct = round(((p2 - p1) / p1) * 100.0, 2)  # positive = slowed down
            if split_fade_pct <= -1.5:
                split_strategy = "negative"
            elif split_fade_pct >= 2.5:
                split_strategy = "positive_fade"
            else:
                split_strategy = "even"

    # Downsampled time series
    t_arr = streams.get("time") or []
    idxs = downsample_indices(len(t_arr), 120)
    time_series: List[Dict[str, Any]] = []
    for i in idxs:
        d_val = streams["distance"][i] if i < len(streams.get("distance") or []) else None
        v_val = streams["velocity"][i] if i < len(streams.get("velocity") or []) else None
        hr_val = streams["heartrate"][i] if i < len(streams.get("heartrate") or []) else None
        c_val = streams["cadence"][i] if i < len(streams.get("cadence") or []) else None
        a_val = streams["altitude"][i] if i < len(streams.get("altitude") or []) else None
        p_sec = round(1000.0 / v_val, 1) if (v_val is not None and v_val > 0.5) else None
        time_series.append({
            "t_min": round((t_arr[i] or 0.0) / 60.0, 1),
            "d_km": round((d_val or 0.0) / 1000.0, 2) if d_val is not None else None,
            "pace_s": p_sec,
            "hr": round(hr_val) if hr_val is not None else None,
            "cad": round(c_val) if c_val is not None else None,
            "elev": round(a_val, 1) if a_val is not None else None,
        })

    # Baseline scores
    sc_pacing = 86
    if split_fade_pct is not None:
        if split_fade_pct <= 0:
            sc_pacing = int(round(_clamp(92 + min(6.0, abs(split_fade_pct)), 75, 98)))
        else:
            sc_pacing = int(round(_clamp(90 - split_fade_pct * 3.2, 50, 95)))
    sc_eff = 82
    if decoupling is not None:
        sc_eff = int(round(_clamp(96 - max(0.0, abs(decoupling) - 2.0) * 3.4, 48, 98)))
    sc_form = 82
    if avg_cad is not None:
        pen = max(0.0, 174.0 - avg_cad) * 1.1
        if gct_ms is not None:
            pen += max(0.0, gct_ms - 255.0) * 0.25
        sc_form = int(round(_clamp(94 - pen, 52, 98)))
    sc_zone = 84
    if len(hr_zone_pcts) >= 5:
        z3_grey = hr_zone_pcts[2]
        sc_zone = int(round(_clamp(94 - max(0.0, z3_grey - 30.0) * 0.6, 55, 96)))
    overall = int(round(sc_pacing * 0.28 + sc_eff * 0.30 + sc_form * 0.22 + sc_zone * 0.20))

    session_id = _make_session_id("running", bundle["date"], bundle.get("activity_id") or "")
    return {
        "schema_version": "2.0",
        "sport": "running",
        "sport_label": SPORT_LABELS["running"],
        "session_id": session_id,
        "date": bundle["date"],
        "started_at": _tz_aware_iso(bundle.get("start_date") or bundle.get("start_local")),
        "time_range": (bundle.get("start_local") or "")[11:16] or "",
        "activity_name": bundle.get("name") or f"跑步 {round(dist_m / 1000.0, 2)}km",
        "data_source": bundle.get("source") or "api",
        "exported_at": datetime.now().astimezone().isoformat(timespec="seconds"),
        "summary": {
            "distance_m": int(round(dist_m)),
            "distance_km": round(dist_m / 1000.0, 2),
            "duration_sec": round(dur_s, 1),
            "duration_str": fmt_duration(dur_s),
            "calories": int(round(bundle["calories"])) if bundle.get("calories") else None,
            "avg_pace_sec_km": round(avg_pace_s, 1) if avg_pace_s else None,
            "avg_pace_str": fmt_pace_unit(avg_pace_s),
            "best_pace_str": fmt_pace_unit(best_pace_s),
            "gap_str": fmt_pace_unit(gap_pace_s),
            "avg_hr": round(avg_hr, 1) if avg_hr is not None else None,
            "max_hr": int(round(max_hr)) if max_hr is not None else None,
            "avg_cadence_spm": round(avg_cad, 1) if avg_cad is not None else None,
            "training_load": round(_num(bundle.get("tss")), 1) if _num(bundle.get("tss")) is not None else None,
        },
        "sport_metrics": {
            "avg_pace_sec_km": round(avg_pace_s, 1) if avg_pace_s else None,
            "gap_sec_km": round(gap_pace_s, 1) if gap_pace_s else None,
            "gap_str": fmt_pace_unit(gap_pace_s),
            "ef_speed_hr": ef_speed_hr,
            "decoupling_pct": decoupling,
            "avg_cadence_spm": round(avg_cad, 1) if avg_cad is not None else None,
            "cadence_std": cad_std,
            "avg_stride_m": avg_stride_m,
            "gct_ms": gct_ms,
            "vo_cm": vo_cm,
            "vr_pct": vr_pct,
            "avg_run_power": avg_run_w,
            "elevation_gain_m": round(elev_gain, 1) if elev_gain is not None else None,
            "split_strategy": split_strategy,
            "split_fade_pct": split_fade_pct,
            "hr_zone_pcts": hr_zone_pcts,
        },
        "splits": splits,
        "time_series": time_series,
        "scores_baseline": {
            "overall": overall,
            "pacing": sc_pacing,
            "aerobic_efficiency": sc_eff,
            "cadence_form": sc_form,
            "zone_discipline": sc_zone,
        },
        "ai_coach": None,
        "ai_coach_editions": {},
    }


def extract_swimming_report(bundle: Dict[str, Any]) -> Dict[str, Any]:
    lengths = bundle.get("lengths") or []
    active_lengths = [ln for ln in lengths if ln.get("active", True) and (ln.get("duration_sec") or 0) > 1]
    rest_lengths = [ln for ln in lengths if not ln.get("active", True)]

    pool_len = _num(bundle.get("pool_length_m"))
    if pool_len is None and active_lengths:
        d_vals = [ln["distance_m"] for ln in active_lengths if (ln.get("distance_m") or 0) >= 15]
        pool_len = round(_avg(d_vals), 1) if d_vals else 25.0

    dist_m = float(bundle.get("distance_m") or 0.0)
    if dist_m <= 0 and active_lengths:
        dist_m = sum(float(ln.get("distance_m") or pool_len or 25.0) for ln in active_lengths)

    moving_s = float(bundle.get("duration_sec") or 0.0)
    if active_lengths:
        active_sum_s = sum(float(ln.get("duration_sec") or 0.0) for ln in active_lengths)
        if active_sum_s > 0 and (moving_s <= 0 or active_sum_s <= moving_s * 1.05):
            moving_s = active_sum_s
    elapsed_s = float(bundle.get("elapsed_sec") or moving_s)
    if rest_lengths:
        rest_sum_s = sum(float(ln.get("duration_sec") or 0.0) for ln in rest_lengths)
        elapsed_s = max(elapsed_s, moving_s + rest_sum_s)
    rest_s = max(0.0, elapsed_s - moving_s)
    density_pct = round((moving_s / elapsed_s) * 100.0, 1) if elapsed_s > 0 else 100.0

    pace_100m_s = (moving_s / dist_m * 100.0) if (dist_m > 0 and moving_s > 0) else None

    # Per-length SWOLF, strokes, stroke type breakdown
    swolfs: List[float] = []
    strokes_per_len: List[float] = []
    len_paces: List[float] = []
    stroke_counts_by_type: Dict[str, int] = {}
    len_series: List[Dict[str, Any]] = []
    cum_m = 0.0
    for idx, ln in enumerate(active_lengths, 1):
        ld = float(ln.get("distance_m") or pool_len or 25.0)
        lt = float(ln.get("duration_sec") or 0.0)
        st = _num(ln.get("strokes"))
        swolf = _num(ln.get("swolf"))
        if swolf is None and st is not None and lt > 0:
            swolf = round(lt + st, 1)
        p100 = round(lt / ld * 100.0, 1) if (ld > 0 and lt > 0) else None
        if swolf is not None:
            swolfs.append(swolf)
        if st is not None and st > 0:
            strokes_per_len.append(st)
        if p100 is not None:
            len_paces.append(p100)
        stype = str(ln.get("stroke_type") or "FREESTYLE").upper()
        stroke_counts_by_type[stype] = stroke_counts_by_type.get(stype, 0) + 1
        cum_m += ld
        len_series.append({
            "idx": idx,
            "d_m": int(round(cum_m)),
            "pace_100m": p100,
            "swolf": round(swolf, 1) if swolf is not None else None,
            "strokes": int(st) if st is not None else None,
            "hr": round(_num(ln.get("avg_hr"))) if _num(ln.get("avg_hr")) else None,
            "stroke_type": stype,
        })

    avg_swolf = _num(bundle.get("avg_swolf")) or (round(_avg(swolfs), 1) if swolfs else None)
    best_swolf = round(min(swolfs), 1) if swolfs else None
    total_strokes = _num(bundle.get("total_strokes")) or (sum(strokes_per_len) if strokes_per_len else None)
    avg_spl = round(_avg(strokes_per_len), 1) if strokes_per_len else None
    dps_m = round(dist_m / total_strokes, 2) if (dist_m > 0 and total_strokes and total_strokes > 0) else (
        round((pool_len or 25.0) / avg_spl, 2) if (avg_spl and avg_spl > 0) else None
    )
    avg_spm = _num(bundle.get("avg_cadence"))
    if avg_spm is None and total_strokes and moving_s > 0:
        avg_spm = round(total_strokes / (moving_s / 60.0), 1)

    best_pace_100m_s = min(len_paces) if len_paces else None

    # Pace / SWOLF fade (first half vs second half)
    fade_pct = None
    swolf_drift = None
    if len(len_paces) >= 4:
        mid = len(len_paces) // 2
        p1, p2 = _avg(len_paces[:mid]) or 0.0, _avg(len_paces[mid:]) or 0.0
        if p1 > 0:
            fade_pct = round(((p2 - p1) / p1) * 100.0, 2)
    if len(swolfs) >= 4:
        mid = len(swolfs) // 2
        swolf_drift = round((_avg(swolfs[mid:]) or 0.0) - (_avg(swolfs[:mid]) or 0.0), 2)

    # Splits: use laps if available, else aggregate every 4 active lengths (typically 100m or 200m)
    splits: List[Dict[str, Any]] = []
    raw_laps = [lp for lp in (bundle.get("laps") or []) if (lp.get("distance_m") or 0) > 0]
    if raw_laps:
        for lp in raw_laps:
            ld = float(lp.get("distance_m") or 0)
            lt = float(lp.get("duration_sec") or 0)
            p100 = (lt / ld * 100.0) if (ld > 0 and lt > 0) else None
            st_tot = _num(lp.get("total_strokes"))
            splits.append({
                "label": lp.get("label") or f"组 {len(splits) + 1}",
                "distance_m": int(round(ld)),
                "duration_str": fmt_duration(lt),
                "pace_100m_s": round(p100, 1) if p100 else None,
                "pace_str": fmt_pace_unit(p100),
                "swolf": _num(lp.get("swolf")),
                "strokes": int(st_tot) if st_tot is not None else None,
                "dps_m": round(ld / st_tot, 2) if (st_tot and st_tot > 0) else None,
                "avg_hr": _num(lp.get("avg_hr")),
                "stroke_type": lp.get("swim_stroke") or "—",
            })
    elif active_lengths:
        group_sz = 4 if (pool_len or 25.0) <= 25.0 else 2
        for g_start in range(0, len(active_lengths), group_sz):
            grp = active_lengths[g_start : g_start + group_sz]
            gd = sum(float(x.get("distance_m") or pool_len or 25.0) for x in grp)
            gt = sum(float(x.get("duration_sec") or 0.0) for x in grp)
            gst = [x["strokes"] for x in grp if x.get("strokes")]
            gsw = [x["swolf"] for x in grp if x.get("swolf")]
            p100 = (gt / gd * 100.0) if (gd > 0 and gt > 0) else None
            splits.append({
                "label": f"{int(round(g_start * (pool_len or 25)))}-{int(round(g_start * (pool_len or 25) + gd))}m",
                "distance_m": int(round(gd)),
                "duration_str": fmt_duration(gt),
                "pace_100m_s": round(p100, 1) if p100 else None,
                "pace_str": fmt_pace_unit(p100),
                "swolf": round(_avg(gsw), 1) if gsw else None,
                "strokes": int(sum(gst)) if gst else None,
                "dps_m": round(gd / sum(gst), 2) if (gst and sum(gst) > 0) else None,
                "avg_hr": None,
                "stroke_type": grp[0].get("stroke_type") or "FREESTYLE",
            })

    # Fallback time_series from splits if no per-length data
    if not len_series and splits:
        cum = 0
        for idx, sp in enumerate(splits, 1):
            cum += int(sp.get("distance_m") or 0)
            len_series.append({
                "idx": idx,
                "d_m": cum,
                "pace_100m": sp.get("pace_100m_s"),
                "swolf": sp.get("swolf"),
                "strokes": sp.get("strokes"),
                "hr": round(sp["avg_hr"]) if sp.get("avg_hr") else None,
                "stroke_type": sp.get("stroke_type") or "—",
            })

    avg_hr = _num(bundle.get("avg_hr"))
    max_hr = _num(bundle.get("max_hr"))

    # Baseline scores
    sc_eff = 82
    if avg_swolf is not None:
        # 25m pool benchmark: ~34-42 is solid amateur; scale for 50m pool
        ref_swolf = 38.0 if (pool_len or 25.0) <= 30.0 else 76.0
        sc_eff = int(round(_clamp(92 - max(0.0, avg_swolf - ref_swolf) * 1.6, 52, 98)))
    sc_pacing = 84
    if fade_pct is not None:
        sc_pacing = int(round(_clamp(92 - max(0.0, fade_pct) * 2.5, 50, 98)))
    sc_stab = 84
    if len(strokes_per_len) >= 4:
        spl_std = _std(strokes_per_len)
        sc_stab = int(round(_clamp(95 - spl_std * 4.5, 52, 98)))
    sc_density = int(round(_clamp(60 + density_pct * 0.38, 50, 98)))
    overall = int(round(sc_eff * 0.32 + sc_pacing * 0.26 + sc_stab * 0.22 + sc_density * 0.20))

    session_id = _make_session_id("swimming", bundle["date"], bundle.get("activity_id") or "")
    return {
        "schema_version": "2.0",
        "sport": "swimming",
        "sport_label": SPORT_LABELS["swimming"],
        "session_id": session_id,
        "date": bundle["date"],
        "started_at": _tz_aware_iso(bundle.get("start_date") or bundle.get("start_local")),
        "time_range": (bundle.get("start_local") or "")[11:16] or "",
        "activity_name": bundle.get("name") or f"游泳 {int(round(dist_m))}m",
        "data_source": bundle.get("source") or "api",
        "exported_at": datetime.now().astimezone().isoformat(timespec="seconds"),
        "summary": {
            "distance_m": int(round(dist_m)),
            "duration_sec": round(moving_s, 1),
            "duration_str": fmt_duration(moving_s),
            "elapsed_str": fmt_duration(elapsed_s),
            "calories": int(round(bundle["calories"])) if bundle.get("calories") else None,
            "avg_pace_100m_s": round(pace_100m_s, 1) if pace_100m_s else None,
            "avg_pace_str": fmt_pace_unit(pace_100m_s),
            "best_pace_str": fmt_pace_unit(best_pace_100m_s),
            "avg_swolf": avg_swolf,
            "avg_hr": round(avg_hr, 1) if avg_hr is not None else None,
            "max_hr": int(round(max_hr)) if max_hr is not None else None,
            "training_load": round(_num(bundle.get("tss")), 1) if _num(bundle.get("tss")) is not None else None,
        },
        "sport_metrics": {
            "pool_length_m": pool_len,
            "active_lengths": len(active_lengths),
            "total_strokes": int(round(total_strokes)) if total_strokes is not None else None,
            "avg_swolf": avg_swolf,
            "best_swolf": best_swolf,
            "swolf_drift": swolf_drift,
            "avg_strokes_per_length": avg_spl,
            "avg_stroke_rate_spm": avg_spm,
            "dps_m": dps_m,
            "moving_sec": round(moving_s, 1),
            "elapsed_sec": round(elapsed_s, 1),
            "rest_sec": round(rest_s, 1),
            "swim_rest_density_pct": density_pct,
            "fade_pct": fade_pct,
            "stroke_types": stroke_counts_by_type,
        },
        "splits": splits,
        "time_series": len_series,
        "scores_baseline": {
            "overall": overall,
            "efficiency": sc_eff,
            "pacing": sc_pacing,
            "stroke_stability": sc_stab,
            "density": sc_density,
        },
        "ai_coach": None,
        "ai_coach_editions": {},
    }


# ============================================================================
# Holistic Multi-Sport ("Overall") Period Extractor
# ============================================================================
def _pick_freshest_file(filename: str) -> Optional[Path]:
    cands = [DEFAULT_GDRIVE_WELLNESS / filename, DEFAULT_LOCAL_LOGS / filename]
    existing = [p for p in cands if p.exists()]
    if not existing:
        return None
    if len(existing) == 1:
        return existing[0]
    best_p = existing[0]
    best_ts = ""
    for p in existing:
        ts = ""
        try:
            obj = json.loads(p.read_text(encoding="utf-8"))
            ts = str(obj.get("synced_at") or obj.get("generated_at") or "")
        except Exception:
            pass
        if not ts:
            ts = datetime.fromtimestamp(p.stat().st_mtime).isoformat()
        if ts > best_ts:
            best_ts = ts
            best_p = p
    return best_p


def extract_overall_report(
    days: int = 14,
    context_path: Optional[Path] = None,
    baseline_path: Optional[Path] = None,
    history_path: Optional[Path] = None,
    end_date_str: Optional[str] = None,
) -> Dict[str, Any]:
    ctx_p = context_path or _pick_freshest_file("wellness_context.json")
    hist_p = history_path or _pick_freshest_file("wellness_history.json")
    base_p = baseline_path or _pick_freshest_file("wellness_baseline.json")

    ctx_obj = json.loads(ctx_p.read_text(encoding="utf-8")) if (ctx_p and ctx_p.exists()) else {}
    hist_obj = json.loads(hist_p.read_text(encoding="utf-8")) if (hist_p and hist_p.exists()) else {}
    base_obj = json.loads(base_p.read_text(encoding="utf-8")) if (base_p and base_p.exists()) else {}

    # Merge daily_wellness & activities (prefer context for recent overlap, history for deeper window)
    daily_map: Dict[str, Dict[str, Any]] = {}
    for row in (hist_obj.get("daily_wellness") or []):
        if row.get("date"):
            daily_map[str(row["date"])[:10]] = dict(row)
    for row in (ctx_obj.get("daily_wellness") or []):
        if row.get("date"):
            d = str(row["date"])[:10]
            merged = dict(daily_map.get(d, {}))
            merged.update({k: v for k, v in row.items() if v is not None})
            daily_map[d] = merged

    raw_acts: List[Dict[str, Any]] = []
    for src_rows in (ctx_obj.get("recent_activities") or [], hist_obj.get("activities") or []):
        for a in src_rows:
            raw_acts.append(dict(a))

    all_dates = sorted(daily_map.keys())
    if end_date_str:
        end_d = date.fromisoformat(end_date_str)
    elif all_dates:
        end_d = date.fromisoformat(all_dates[-1])
    else:
        end_d = date.today()
    start_d = end_d - timedelta(days=max(1, days - 1))
    start_s, end_s = start_d.isoformat(), end_d.isoformat()

    win_daily = [daily_map[d] for d in sorted(daily_map.keys()) if start_s <= d <= end_s]
    win_acts = _dedup_activities(
        [a for a in raw_acts if start_s <= str(a.get("date") or "")[:10] <= end_s],
        drop_micro=True,
    )
    win_acts.sort(key=lambda x: str(x.get("start_local") or x.get("date") or ""))

    # Sport breakdown
    breakdown: Dict[str, Dict[str, Any]] = {}
    total_min = 0.0
    total_dist_m = 0.0
    total_load = 0.0
    total_kcal = 0.0
    active_dates = set()
    zone_agg = [0.0, 0.0, 0.0, 0.0, 0.0]

    for a in win_acts:
        sp = classify_sport(a.get("type"))
        m = float(a.get("moving_min") or 0.0)
        dm = float(a.get("distance_m") or 0.0)
        ld = float(a.get("load") or 0.0)
        kc = float(a.get("calories") or 0.0)
        total_min += m
        total_dist_m += dm
        total_load += ld
        total_kcal += kc
        if a.get("date"):
            active_dates.add(str(a["date"])[:10])
        b = breakdown.setdefault(sp, {
            "sport": sp,
            "label": SPORT_LABELS.get(sp, sp.title()),
            "sessions": 0,
            "duration_min": 0.0,
            "distance_m": 0,
            "load": 0.0,
            "calories": 0,
            "hrs": [],
        })
        b["sessions"] += 1
        b["duration_min"] = round(b["duration_min"] + m, 1)
        b["distance_m"] += int(round(dm))
        b["load"] = round(b["load"] + ld, 1)
        b["calories"] += int(round(kc))
        if _num(a.get("avg_hr")):
            b["hrs"].append(float(a["avg_hr"]))
        hz = a.get("hr_zone_secs")
        if isinstance(hz, list):
            for zi in range(min(5, len(hz))):
                zone_agg[zi] += max(0.0, _num(hz[zi]) or 0.0)

    splits: List[Dict[str, Any]] = []
    for sp, b in sorted(breakdown.items(), key=lambda kv: kv[1]["duration_min"], reverse=True):
        share_pct = round((b["duration_min"] / total_min) * 100.0, 1) if total_min > 0 else 0.0
        splits.append({
            "sport": sp,
            "label": b["label"],
            "sessions": b["sessions"],
            "duration_h": round(b["duration_min"] / 60.0, 2),
            "duration_str": fmt_duration(b["duration_min"] * 60.0),
            "share_pct": share_pct,
            "distance_km": round(b["distance_m"] / 1000.0, 2),
            "load": b["load"],
            "avg_hr": round(_avg(b["hrs"]), 1) if b["hrs"] else None,
            "calories": b["calories"],
        })

    # Readiness & recovery statistics
    ctls = [_num(r.get("ctl")) for r in win_daily if _num(r.get("ctl")) is not None]
    atls = [_num(r.get("atl")) for r in win_daily if _num(r.get("atl")) is not None]
    tsbs = [_num(r.get("tsb")) for r in win_daily if _num(r.get("tsb")) is not None]
    rhrs = [_num(r.get("rhr")) for r in win_daily if _num(r.get("rhr")) is not None]
    hrvs = [_num(r.get("hrv")) for r in win_daily if _num(r.get("hrv")) is not None]
    sleeps = [_num(r.get("sleep_h")) for r in win_daily if _num(r.get("sleep_h")) is not None]
    naps = [_num(r.get("nap_h")) for r in win_daily if (_num(r.get("nap_h")) or 0) > 0]
    nap_days = len(naps)
    total_nap_h = round(sum(naps), 2)
    total_sleeps = [
        _num(r.get("sleep_h")) + (_num(r.get("nap_h")) or 0.0)
        for r in win_daily
        if _num(r.get("sleep_h")) is not None
    ]
    deeps = [_num(r.get("sleep_deep_h")) for r in win_daily if _num(r.get("sleep_deep_h")) is not None]
    rems = [_num(r.get("sleep_rem_h")) for r in win_daily if _num(r.get("sleep_rem_h")) is not None]
    bbs = [_num(r.get("body_battery_high")) for r in win_daily if _num(r.get("body_battery_high")) is not None]
    steps = [_num(r.get("steps")) for r in win_daily if _num(r.get("steps")) is not None]

    latest_ctl = ctls[-1] if ctls else None
    ctl_delta = round(ctls[-1] - ctls[0], 1) if len(ctls) >= 2 else None
    latest_atl = atls[-1] if atls else None
    latest_tsb = tsbs[-1] if tsbs else None
    avg_rhr = round(_avg(rhrs), 1) if rhrs else None
    avg_hrv = round(_avg(hrvs), 1) if hrvs else None
    avg_sleep_h = round(_avg(sleeps), 2) if sleeps else None
    avg_sleep_total_h = round(_avg(total_sleeps), 2) if total_sleeps else None
    avg_deep_h = round(_avg(deeps), 2) if deeps else None
    avg_rem_h = round(_avg(rems), 2) if rems else None
    avg_bb_hi = round(_avg(bbs), 1) if bbs else None
    avg_steps = int(round(_avg(steps))) if steps else None

    # Compare against 90d personal baseline if available (supports d90 / 90d & median / avg schemas)
    wins = base_obj.get("windows") or {}
    w90 = wins.get("d90") or wins.get("90d") or {}
    rhr_b = w90.get("rhr") or {}
    hrv_b = w90.get("hrv") or {}
    base_rhr = _num(rhr_b.get("median")) if _num(rhr_b.get("median")) is not None else _num(rhr_b.get("avg"))
    base_hrv = _num(hrv_b.get("median")) if _num(hrv_b.get("median")) is not None else _num(hrv_b.get("avg"))
    rhr_delta = round(avg_rhr - base_rhr, 1) if (avg_rhr is not None and base_rhr is not None) else None
    hrv_delta = round(avg_hrv - base_hrv, 1) if (avg_hrv is not None and base_hrv is not None) else None

    hr_zone_pcts = _zone_pcts_from_secs(zone_agg) if sum(zone_agg) > 0 else []
    fatigue_alerts = list((ctx_obj.get("current_readiness") or {}).get("fatigue_alerts") or [])

    # Daily progression series (CTL / ATL / TSB / HRV / Load)
    load_by_day: Dict[str, float] = {}
    sports_by_day: Dict[str, List[str]] = {}
    for a in win_acts:
        d = str(a.get("date") or "")[:10]
        if not d:
            continue
        load_by_day[d] = round(load_by_day.get(d, 0.0) + float(a.get("load") or 0.0), 1)
        sports_by_day.setdefault(d, []).append(classify_sport(a.get("type")))

    time_series: List[Dict[str, Any]] = []
    for r in win_daily:
        d = str(r.get("date") or "")[:10]
        time_series.append({
            "date": d[5:],
            "full_date": d,
            "ctl": _num(r.get("ctl")),
            "atl": _num(r.get("atl")),
            "tsb": _num(r.get("tsb")),
            "hrv": _num(r.get("hrv")),
            "rhr": _num(r.get("rhr")),
            "sleep_h": _num(r.get("sleep_h")),
            "nap_h": _num(r.get("nap_h")),
            "bb_hi": _num(r.get("body_battery_high")),
            "load": load_by_day.get(d, 0.0),
            "sports": sports_by_day.get(d, []),
        })

    # Baseline holistic scores
    sc_load = 84
    if latest_tsb is not None:
        if -15 <= latest_tsb <= 5:
            sc_load = 90
        elif latest_tsb < -20:
            sc_load = int(round(_clamp(72 - abs(latest_tsb + 20) * 1.5, 45, 72)))
        elif latest_tsb > 15:
            sc_load = 76
    sc_rec = 84
    eff_sleep_h = avg_sleep_total_h if avg_sleep_total_h is not None else avg_sleep_h
    if eff_sleep_h is not None:
        sc_rec = int(round(_clamp(90 - max(0.0, 7.2 - eff_sleep_h) * 10.0, 50, 95)))
    if hrv_delta is not None and hrv_delta < -5:
        sc_rec = int(round(_clamp(sc_rec - abs(hrv_delta) * 0.8, 45, 95)))
    sc_pol = 82
    if len(hr_zone_pcts) >= 5:
        easy_pct = hr_zone_pcts[0] + hr_zone_pcts[1]
        z3_pct = hr_zone_pcts[2]
        sc_pol = int(round(_clamp(82 + (easy_pct - 60.0) * 0.35 - max(0.0, z3_pct - 25.0) * 0.7, 50, 96)))
    consistency_ratio = len(active_dates) / float(max(1, days))
    sc_cons = int(round(_clamp(58 + consistency_ratio * 48.0, 50, 98)))
    overall = int(round(sc_load * 0.28 + sc_rec * 0.28 + sc_pol * 0.22 + sc_cons * 0.22))

    session_id = _make_session_id("overall", end_s, f"{days}D")
    return {
        "schema_version": "2.0",
        "sport": "overall",
        "sport_label": SPORT_LABELS["overall"],
        "session_id": session_id,
        "date": end_s,
        "time_range": f"{start_s[5:]} ~ {end_s[5:]} ({days}天)",
        "activity_name": f"{days}天多项目全景耐力与恢复复盘",
        "data_source": "wellness_synthesis",
        "exported_at": datetime.now().astimezone().isoformat(timespec="seconds"),
        "summary": {
            "window_days": days,
            "date_range": f"{start_s} ~ {end_s}",
            "total_sessions": len(win_acts),
            "active_days": len(active_dates),
            "distance_m": int(round(total_dist_m)),
            "distance_km": round(total_dist_m / 1000.0, 1),
            "duration_sec": round(total_min * 60.0, 1),
            "duration_str": fmt_duration(total_min * 60.0),
            "total_hours": round(total_min / 60.0, 1),
            "training_load": round(total_load, 1),
            "calories": int(round(total_kcal)),
            "ctl": latest_ctl,
            "atl": latest_atl,
            "tsb": latest_tsb,
        },
        "sport_metrics": {
            "window_days": days,
            "ctl": latest_ctl,
            "ctl_delta": ctl_delta,
            "atl": latest_atl,
            "tsb": latest_tsb,
            "avg_rhr": avg_rhr,
            "rhr_vs_90d": rhr_delta,
            "avg_hrv": avg_hrv,
            "hrv_vs_90d": hrv_delta,
            "avg_sleep_h": avg_sleep_h,
            "nap_days": nap_days,
            "total_nap_h": total_nap_h,
            "avg_sleep_total_h": avg_sleep_total_h,
            "avg_deep_h": avg_deep_h,
            "avg_rem_h": avg_rem_h,
            "avg_body_battery_high": avg_bb_hi,
            "avg_steps": avg_steps,
            "hr_zone_pcts": hr_zone_pcts,
            "fatigue_alerts": fatigue_alerts,
            "sport_count": len(splits),
        },
        "splits": splits,
        "time_series": time_series,
        "scores_baseline": {
            "overall": overall,
            "load_balance": sc_load,
            "recovery": sc_rec,
            "polarization": sc_pol,
            "consistency": sc_cons,
        },
        "ai_coach": None,
        "ai_coach_editions": {},
    }


def _build_time_splits(
    streams: Dict[str, List[Optional[float]]],
    chunk_sec: float = 600.0,
) -> List[Dict[str, Any]]:
    time_arr = streams.get("time") or []
    dist_arr = streams.get("distance") or []
    w_arr = streams.get("watts") or []
    hr_arr = streams.get("heartrate") or []
    cad_arr = streams.get("cadence") or []
    vel_arr = streams.get("velocity") or []
    alt_arr = streams.get("altitude") or []
    n = len(time_arr)
    if n < 5:
        return []
    t_max = max((t for t in time_arr if t is not None), default=0.0)
    if t_max < 120.0:
        return []
    step_s = 300.0 if t_max < 1200.0 else chunk_sec

    splits: List[Dict[str, Any]] = []
    cur_bucket = 1
    seg_indices: List[int] = []

    def _flush(b_idx: int, idxs: List[int]) -> None:
        if len(idxs) < 2:
            return
        i0, i1 = idxs[0], idxs[-1]
        t0, t1 = time_arr[i0] or 0.0, time_arr[i1] or 0.0
        dt = max(1.0, t1 - t0)
        d0 = dist_arr[i0] if (i0 < len(dist_arr) and dist_arr[i0] is not None) else 0.0
        d1 = dist_arr[i1] if (i1 < len(dist_arr) and dist_arr[i1] is not None) else d0
        dd = max(0.0, d1 - d0)
        ws = [w_arr[i] for i in idxs if i < len(w_arr) and w_arr[i] is not None and w_arr[i] > 0]
        hrs = [hr_arr[i] for i in idxs if i < len(hr_arr) and hr_arr[i] is not None and hr_arr[i] > 40]
        cads = [cad_arr[i] for i in idxs if i < len(cad_arr) and cad_arr[i] is not None and cad_arr[i] > 0]
        vels = [vel_arr[i] for i in idxs if i < len(vel_arr) and vel_arr[i] is not None and vel_arr[i] > 0.1]
        alts = [alt_arr[i] for i in idxs if i < len(alt_arr) and alt_arr[i] is not None]
        elev_g = sum(max(0.0, b - a) for a, b in zip(alts, alts[1:])) if len(alts) >= 2 else None
        spd = dd / dt if dd > 30 else (_avg(vels) or 0.0)
        mins = int(round(step_s / 60.0))
        splits.append({
            "index": b_idx,
            "label": f"{(b_idx - 1) * mins}-{b_idx * mins}分",
            "duration_sec": round(dt, 1),
            "distance_m": round(dd, 1),
            "avg_watts": round(_avg(ws), 1) if ws else None,
            "avg_hr": round(_avg(hrs), 1) if hrs else None,
            "max_hr": round(max(hrs), 1) if hrs else None,
            "avg_cadence": round(_avg(cads), 1) if cads else None,
            "avg_speed_ms": round(spd, 3) if spd > 0 else None,
            "elevation_gain_m": round(elev_g, 1) if elev_g is not None else None,
        })

    for i in range(n):
        t = time_arr[i]
        if t is None:
            continue
        seg_indices.append(i)
        if t >= cur_bucket * step_s:
            _flush(cur_bucket, seg_indices)
            cur_bucket += 1
            seg_indices = [i]
    if len(seg_indices) >= 5:
        _flush(cur_bucket, seg_indices)
    return splits


def extract_other_report(bundle: Dict[str, Any]) -> Dict[str, Any]:
    """Deterministic extractor for Walking, Hiking, Elliptical, Strength, Stair Stepper, HIIT, Yoga, etc."""
    streams = bundle.get("streams") or {}
    hr_raw = [h for h in (streams.get("heartrate") or []) if h is not None and h > 40]
    w_raw = [w for w in (streams.get("watts") or []) if w is not None and w > 0]
    cad_raw = [c for c in (streams.get("cadence") or []) if c is not None and c > 10]
    vel_raw = [v for v in (streams.get("velocity") or []) if v is not None and v > 0.1]
    alt_raw = [a for a in (streams.get("altitude") or []) if a is not None]

    dur_s = float(bundle.get("duration_sec") or 0.0)
    if dur_s <= 0 and streams.get("time"):
        t_clean = [t for t in streams["time"] if t is not None]
        dur_s = (t_clean[-1] - t_clean[0]) if len(t_clean) >= 2 else 0.0
    dist_m = float(bundle.get("distance_m") or 0.0)
    if dist_m <= 0 and streams.get("distance"):
        d_clean = [d for d in streams["distance"] if d is not None]
        dist_m = d_clean[-1] if d_clean else 0.0

    raw_type = str(bundle.get("raw_type") or bundle.get("type") or "Other")
    subtype = classify_other_subtype(raw_type, str(bundle.get("name") or ""))

    avg_hr = _num(bundle.get("avg_hr")) or (round(_avg(hr_raw), 1) if hr_raw else None)
    max_hr = _num(bundle.get("max_hr")) or (round(max(hr_raw), 1) if hr_raw else None)
    avg_w = _num(bundle.get("avg_watts")) or (round(_avg(w_raw), 1) if w_raw else None)
    avg_cad = _num(bundle.get("avg_cadence")) or (round(_avg(cad_raw), 1) if cad_raw else None)

    avg_spd_ms = _num(bundle.get("avg_speed_ms")) or (dist_m / dur_s if (dur_s > 0 and dist_m > 0) else (_avg(vel_raw) or 0.0))
    avg_spd_kmh = round(avg_spd_ms * 3.6, 1) if avg_spd_ms and avg_spd_ms > 0 else None
    avg_pace_s = (1000.0 / avg_spd_ms) if (avg_spd_ms and avg_spd_ms > 0.25 and dist_m >= 200) else None

    elev_gain = _num(bundle.get("elevation_gain_m"))
    if elev_gain is None and len(alt_raw) >= 2:
        elev_gain = round(sum(max(0.0, b - a) for a, b in zip(alt_raw, alt_raw[1:])), 1)

    hr_drift_pct = None
    if len(hr_raw) >= 20:
        mid = len(hr_raw) // 2
        h1, h2 = _avg(hr_raw[:mid]) or 0.0, _avg(hr_raw[mid:]) or 0.0
        if h1 > 40:
            hr_drift_pct = round(((h2 - h1) / h1) * 100.0, 2)

    hr_zone_pcts = _zone_pcts_from_secs(bundle.get("hr_zone_secs"))
    if not hr_zone_pcts and hr_raw:
        hr_zone_pcts = _estimate_hr_zone_pcts(hr_raw, max_hr or 185.0)
    aerobic_z12_pct = round(hr_zone_pcts[0] + hr_zone_pcts[1], 1) if len(hr_zone_pcts) >= 2 else None

    calories = _num(bundle.get("calories"))
    kcal_per_min = round(calories / (dur_s / 60.0), 1) if (calories and dur_s > 60) else None
    tss = _num(bundle.get("tss"))

    raw_laps = bundle.get("laps") or []
    if len(raw_laps) < 2:
        if dist_m >= 1500 and streams.get("distance"):
            raw_laps = _build_stream_splits(streams, 1000.0, "other")
        elif streams.get("time"):
            raw_laps = _build_time_splits(streams, 600.0)

    splits: List[Dict[str, Any]] = []
    for sp in raw_laps:
        sp_spd = _num(sp.get("avg_speed_ms"))
        sp_pace = (1000.0 / sp_spd) if (sp_spd and sp_spd > 0.25) else None
        splits.append({
            "label": sp.get("label") or f"段 {sp.get('index', len(splits) + 1)}",
            "distance_km": round(float(sp.get("distance_m") or 0) / 1000.0, 2),
            "duration_str": fmt_duration(float(sp.get("duration_sec") or 0)),
            "pace_str": fmt_pace_unit(sp_pace),
            "avg_speed_kmh": round(sp_spd * 3.6, 1) if sp_spd else None,
            "avg_watts": _num(sp.get("avg_watts")),
            "avg_hr": _num(sp.get("avg_hr")),
            "avg_cadence": _num(sp.get("avg_cadence")),
            "elevation_gain_m": _num(sp.get("elevation_gain_m")),
        })

    t_arr = streams.get("time") or []
    idxs = downsample_indices(len(t_arr), 120)
    time_series: List[Dict[str, Any]] = []
    for i in idxs:
        d_val = streams["distance"][i] if i < len(streams.get("distance") or []) else None
        hr_val = streams["heartrate"][i] if i < len(streams.get("heartrate") or []) else None
        w_val = streams["watts"][i] if i < len(streams.get("watts") or []) else None
        c_val = streams["cadence"][i] if i < len(streams.get("cadence") or []) else None
        v_val = streams["velocity"][i] if i < len(streams.get("velocity") or []) else None
        a_val = streams["altitude"][i] if i < len(streams.get("altitude") or []) else None
        time_series.append({
            "t_min": round((t_arr[i] or 0.0) / 60.0, 1),
            "d_km": round((d_val or 0.0) / 1000.0, 2) if d_val is not None else None,
            "hr": round(hr_val) if hr_val is not None else None,
            "w": round(w_val) if w_val is not None else None,
            "cad": round(c_val) if c_val is not None else None,
            "spd": round(v_val * 3.6, 1) if v_val is not None else None,
            "elev": round(a_val, 1) if a_val is not None else None,
        })

    # Baseline scores for cross-training / active recovery
    sc_zone = 85
    if aerobic_z12_pct is not None:
        sc_zone = int(round(_clamp(72 + aerobic_z12_pct * 0.24, 55, 96)))
    dur_min = dur_s / 60.0
    sc_vol = int(round(_clamp(65 + min(30.0, dur_min * 0.65), 55, 96)))
    sc_hr = 85
    if hr_drift_pct is not None:
        sc_hr = int(round(_clamp(94 - max(0.0, abs(hr_drift_pct) - 3.0) * 2.2, 55, 96)))
    sc_rec = 86 if (avg_hr is None or avg_hr <= 135) else int(round(_clamp(92 - (avg_hr - 135) * 0.8, 60, 92)))
    overall = int(round(sc_zone * 0.28 + sc_vol * 0.24 + sc_hr * 0.24 + sc_rec * 0.24))

    session_id = _make_session_id("other", bundle["date"], bundle.get("activity_id") or "")
    return {
        "schema_version": "2.0",
        "sport": "other",
        "sport_label": SPORT_LABELS["other"],
        "session_id": session_id,
        "date": bundle["date"],
        "started_at": _tz_aware_iso(bundle.get("start_date") or bundle.get("start_local")),
        "time_range": (bundle.get("start_local") or "")[11:16] or "",
        "activity_name": bundle.get("name") or f"{subtype} {fmt_duration(dur_s)}",
        "data_source": bundle.get("source") or "api",
        "exported_at": datetime.now().astimezone().isoformat(timespec="seconds"),
        "summary": {
            "activity_subtype": subtype,
            "distance_m": int(round(dist_m)),
            "distance_km": round(dist_m / 1000.0, 2),
            "duration_sec": round(dur_s, 1),
            "duration_str": fmt_duration(dur_s),
            "calories": int(round(calories)) if calories is not None else None,
            "avg_speed_kmh": avg_spd_kmh,
            "avg_pace_sec_km": round(avg_pace_s, 1) if avg_pace_s else None,
            "avg_pace_str": fmt_pace_unit(avg_pace_s),
            "avg_watts": round(avg_w, 1) if avg_w is not None else None,
            "avg_hr": round(avg_hr, 1) if avg_hr is not None else None,
            "max_hr": int(round(max_hr)) if max_hr is not None else None,
            "avg_cadence": round(avg_cad, 1) if avg_cad is not None else None,
            "training_load": round(tss, 1) if tss is not None else None,
        },
        "sport_metrics": {
            "activity_subtype": subtype,
            "raw_type": raw_type,
            "avg_speed_kmh": avg_spd_kmh,
            "avg_pace_str": fmt_pace_unit(avg_pace_s),
            "elevation_gain_m": round(elev_gain, 1) if elev_gain is not None else None,
            "avg_watts": round(avg_w, 1) if avg_w is not None else None,
            "avg_cadence": round(avg_cad, 1) if avg_cad is not None else None,
            "hr_drift_pct": hr_drift_pct,
            "aerobic_z12_pct": aerobic_z12_pct,
            "kcal_per_min": kcal_per_min,
            "hr_zone_pcts": hr_zone_pcts,
        },
        "splits": splits,
        "time_series": time_series,
        "scores_baseline": {
            "overall": overall,
            "zone_control": sc_zone,
            "duration_volume": sc_vol,
            "hr_stability": sc_hr,
            "recovery_fit": sc_rec,
        },
        "ai_coach": None,
        "ai_coach_editions": {},
    }


def extract_rowing_stream_report(bundle: Dict[str, Any]) -> Dict[str, Any]:
    """Build a rowing report from Intervals.icu / Garmin streams when board force curves are absent."""
    streams = bundle.get("streams") or {}
    t_raw = [x for x in (streams.get("time") or []) if x is not None]
    w_raw = [x for x in (streams.get("watts") or []) if x is not None and x > 0]
    hr_raw = [x for x in (streams.get("heartrate") or []) if x is not None and x > 40]
    cad_raw = [x for x in (streams.get("cadence") or []) if x is not None and x > 0]
    vel_raw = [x for x in (streams.get("velocity") or []) if x is not None and x > 0.3]

    dist_m = float(_num(bundle.get("distance_m")) or 0.0)
    if dist_m <= 0 and streams.get("distance"):
        ds = [d for d in streams["distance"] if d is not None]
        if ds:
            dist_m = float(max(ds))

    dur_s = float(_num(bundle.get("moving_time_s")) or _num(bundle.get("duration_s")) or (t_raw[-1] if t_raw else 0.0))
    if dur_s <= 0:
        dur_s = 1.0

    avg_w = _num(bundle.get("avg_watts"))
    if avg_w is None:
        avg_w = _avg(w_raw)
    max_w = _num(bundle.get("max_watts")) or (max(w_raw) if w_raw else None)

    avg_hr = _num(bundle.get("avg_hr"))
    if avg_hr is None:
        avg_hr = _avg(hr_raw)
    max_hr = _num(bundle.get("max_hr")) or (max(hr_raw) if hr_raw else None)

    avg_spm = _num(bundle.get("avg_cadence"))
    if avg_spm is None:
        avg_spm = _avg(cad_raw)

    avg_mps = (dist_m / dur_s) if (dist_m > 0 and dur_s > 0) else (_avg(vel_raw) or 0.0)
    avg_pace_sec = (500.0 / avg_mps) if avg_mps > 0.5 else ((500.0 * (2.8 / max(1.0, avg_w)) ** (1.0 / 3.0)) if (avg_w and avg_w > 0) else None)
    best_vel = max(vel_raw) if vel_raw else None
    best_pace_sec = (500.0 / best_vel) if (best_vel and best_vel > 0.5) else None

    def _fmt_row_pace(sec: Optional[float]) -> str:
        if not sec or not math.isfinite(sec) or sec <= 0:
            return "—"
        t = int(round(sec))
        return f"{t // 60}:{t % 60:02d}"

    watts_per_hr = round(avg_w / avg_hr, 2) if (avg_w and avg_hr and avg_hr > 40) else None
    stroke_count = int(round((avg_spm or 0.0) * (dur_s / 60.0))) if avg_spm else None
    meters_per_stroke = round(dist_m / stroke_count, 2) if (dist_m > 0 and stroke_count and stroke_count > 0) else None

    power_cv_pct = None
    if len(w_raw) >= 10 and avg_w and avg_w > 10:
        mean_w = sum(w_raw) / len(w_raw)
        var_w = sum((x - mean_w) ** 2 for x in w_raw) / len(w_raw)
        power_cv_pct = round((math.sqrt(var_w) / mean_w) * 100.0, 1)

    hr_drift_pct = None
    if len(hr_raw) >= 20:
        mid = len(hr_raw) // 2
        h1, h2 = _avg(hr_raw[:mid]) or 0.0, _avg(hr_raw[mid:]) or 0.0
        if h1 > 40:
            hr_drift_pct = round(((h2 - h1) / h1) * 100.0, 2)

    calories = _num(bundle.get("calories"))
    tss = _num(bundle.get("tss"))

    raw_laps = _build_stream_splits(streams, 500.0, "rowing")
    splits: List[Dict[str, Any]] = []
    for sp in raw_laps:
        sp_spd = _num(sp.get("avg_speed_ms"))
        sp_w = _num(sp.get("avg_watts"))
        sp_hr = _num(sp.get("avg_hr"))
        sp_p = (500.0 / sp_spd) if (sp_spd and sp_spd > 0.5) else None
        sp_eff = round(sp_w / sp_hr, 2) if (sp_w and sp_hr and sp_hr > 40) else None
        d_end = int(sp["index"] * 500)
        d_start = d_end - 500
        splits.append({
            "label": f"{d_start}–{d_end}m",
            "distance_m": sp.get("distance_m"),
            "duration_sec": sp.get("duration_sec"),
            "avg_spm": sp.get("avg_cadence"),
            "avg_watts": sp_w,
            "avg_pace_sec": round(sp_p, 1) if sp_p else None,
            "avg_pace_str": _fmt_row_pace(sp_p),
            "avg_hr": sp_hr,
            "watts_per_hr": sp_eff,
        })

    t_arr = streams.get("time") or []
    idxs = downsample_indices(len(t_arr), 120)
    time_series: List[Dict[str, Any]] = []
    for i in idxs:
        d_val = streams["distance"][i] if i < len(streams.get("distance") or []) else None
        w_val = streams["watts"][i] if i < len(streams.get("watts") or []) else None
        hr_val = streams["heartrate"][i] if i < len(streams.get("heartrate") or []) else None
        c_val = streams["cadence"][i] if i < len(streams.get("cadence") or []) else None
        v_val = streams["velocity"][i] if i < len(streams.get("velocity") or []) else None
        p_val = (500.0 / v_val) if (v_val and v_val > 0.5) else None
        time_series.append({
            "t_s": round(t_arr[i] or 0.0, 1),
            "m": round(d_val) if d_val is not None else None,
            "w": round(w_val) if w_val is not None else None,
            "hr": round(hr_val) if hr_val is not None else None,
            "spm": round(c_val, 1) if c_val is not None else None,
            "pace": round(p_val, 1) if p_val is not None else None,
        })

    sc_pacing = 80
    if power_cv_pct is not None:
        sc_pacing = int(round(_clamp(94 - max(0.0, power_cv_pct - 4.0) * 1.6, 55, 95)))
    sc_eff = 78
    if watts_per_hr is not None:
        sc_eff = int(round(_clamp(65 + (watts_per_hr - 0.85) * 45.0, 55, 95)))
    overall = int(round(sc_pacing * 0.5 + sc_eff * 0.5))

    session_id = _make_session_id("rowing", bundle["date"], bundle.get("activity_id") or "")
    start_iso = _tz_aware_iso(bundle.get("start_date") or bundle.get("start_local"))
    return {
        "schema_version": "2.0",
        "sport": "rowing",
        "sport_label": SPORT_LABELS["rowing"],
        "session_id": session_id,
        "date": bundle["date"],
        "started_at": start_iso,
        "time_range": (bundle.get("start_local") or start_iso or "")[11:16] or "",
        "activity_name": bundle.get("name") or f"室内划船 {int(round(dist_m))}m",
        "data_source": bundle.get("source") or "intervals.icu",
        "exported_at": datetime.now().astimezone().isoformat(timespec="seconds"),
        "summary": {
            "distance_m": int(round(dist_m)),
            "duration_sec": round(dur_s, 1),
            "duration_str": fmt_duration(dur_s),
            "stroke_count": stroke_count,
            "calories": int(round(calories)) if calories is not None else None,
            "avg_watts": round(avg_w, 1) if avg_w is not None else None,
            "max_watts": int(round(max_w)) if max_w is not None else None,
            "avg_pace_sec": round(avg_pace_sec, 1) if avg_pace_sec else None,
            "avg_pace_str": _fmt_row_pace(avg_pace_sec),
            "best_pace_str": _fmt_row_pace(best_pace_sec),
            "avg_spm": round(avg_spm, 1) if avg_spm is not None else None,
            "avg_hr": round(avg_hr, 1) if avg_hr is not None else None,
            "max_hr": int(round(max_hr)) if max_hr is not None else None,
            "watts_per_hr": watts_per_hr,
            "meters_per_stroke": meters_per_stroke,
            "training_load": round(tss, 1) if tss is not None else None,
        },
        "biomechanics": {},
        "firmware_health": {
            "available": False,
            "health_grade": "N/A",
            "note": "Intervals.icu / Garmin stream fallback (no board force curves)",
        },
        "sport_metrics": {
            "data_granularity": "stream_no_force_curve",
            "hr_drift_pct": hr_drift_pct,
            "ef": watts_per_hr,
            "power_cv_pct": power_cv_pct,
        },
        "splits": splits,
        "time_series": time_series,
        "scores_baseline": {
            "overall": overall,
            "catch": None,
            "smoothness": None,
            "pacing": sc_pacing,
            "efficiency": sc_eff,
        },
        "ai_coach": None,
        "ai_coach_editions": {},
    }


def extract_sport_report_from_bundle(bundle: Dict[str, Any], force_sport: Optional[str] = None) -> Dict[str, Any]:
    sp = force_sport or bundle.get("sport") or classify_sport(bundle.get("raw_type"))
    if sp == "cycling":
        return extract_cycling_report(bundle)
    if sp == "running":
        return extract_running_report(bundle)
    if sp == "swimming":
        return extract_swimming_report(bundle)
    if sp == "other":
        return extract_other_report(bundle)
    if sp == "rowing":
        return extract_rowing_stream_report(bundle)
    raise ValueError(f"Unsupported sport '{sp}'")


# ============================================================================
# CLI Entry Point
def sync_recent_activities(
    secrets: Dict[str, Any],
    sport_filter: str = "all",
    days: int = 14,
    source: str = "auto",
    out_dir: Path = DEFAULT_REPORTS_DIR,
    briefs_dir: Optional[Path] = None,
    only_missing: bool = True,
    limit: int = 15,
    mirror_dir: Optional[Path] = None,
) -> Dict[str, Any]:
    """Batch-fetch missing non-rowing activities into report_*.json + compact ai_brief_*.json."""
    out_dir.mkdir(parents=True, exist_ok=True)
    acts = list_recent_activities(secrets, sport_filter=sport_filter, days=days, source=source)
    if sport_filter == "all":
        acts = [a for a in acts if str(a.get("sport") or "").lower() != "rowing"]
    acts = acts[: max(1, int(limit))]

    existing_ids: set[str] = set()
    existing_sids: set[str] = set()
    for p in out_dir.glob("report_*.json"):
        try:
            obj = json.loads(p.read_text(encoding="utf-8-sig"))
        except Exception:
            continue
        if not isinstance(obj, dict):
            continue
        if obj.get("activity_id"):
            existing_ids.add(str(obj["activity_id"]).strip())
        if obj.get("session_id"):
            existing_sids.add(str(obj["session_id"]).strip())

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

    for a in acts:
        aid = str(a.get("id") or "").strip()
        if not aid:
            continue
        already = (aid in existing_ids) or any(aid in sid for sid in existing_sids)
        if only_missing and already:
            skipped += 1
            continue
        try:
            src_name = str(a.get("source") or source)
            if "garmin" in src_name.lower() or (source == "garmin") or (aid.isdigit() and not aid.startswith("i")):
                bundle = fetch_garmin_activity_bundle(secrets, aid)
            else:
                bundle = fetch_intervals_activity_bundle(secrets, aid)
                if source == "auto":
                    bundle = enrich_intervals_with_garmin(bundle, secrets)
            sp = str(a.get("sport") or "").lower()
            force_sp = None if (sport_filter == "all" or not sp) else sport_filter
            rep = extract_sport_report_from_bundle(bundle, force_sport=force_sp)
            sid = str(rep["session_id"])
            out_path = out_dir / f"report_{sid}.json"
            if only_missing and out_path.is_file():
                skipped += 1
                continue
            ai_note = " (preserved existing AI review)" if ra.preserve_existing_ai(out_path, rep) else ""
            out_path.write_text(json.dumps(rep, ensure_ascii=False, indent=2), encoding="utf-8")
            existing_ids.add(aid)
            existing_sids.add(sid)
            extracted += 1
            extracted_ids.append(sid)
            print(f"[OK] Synced {rep['sport']} {sid} -> {out_path.name}{ai_note}")
            if cb_mod is not None:
                try:
                    bp_override = (Path(briefs_dir) / f"ai_brief_{sid}.json") if briefs_dir else None
                    bp = cb_mod.write_ai_brief_for_report(rep, out_path=bp_override)
                    print(f"[OK] Brief -> {bp.name} ({bp.stat().st_size / 1024:.1f} KB)")
                except Exception as exc:
                    print(f"[WRN] Skipped AI brief for {sid}: {exc}")
        except Exception as exc:
            failed += 1
            print(f"[WRN] Failed to sync activity {aid}: {exc}")

    if extracted > 0:
        idx = ra.rebuild_index(out_dir)
        print(f"[OK] Rebuilt index ({idx['count']} reports)")
        if mirror_dir:
            n = ra.mirror_reports_to_dir(out_dir, Path(mirror_dir))
            print(f"[OK] Mirrored {n} reports -> {mirror_dir}")

    print(f"[sport-sync] listed={len(acts)} extracted={extracted} skipped={skipped} failed={failed}")
    return {
        "listed": len(acts),
        "extracted": extracted,
        "skipped": skipped,
        "failed": failed,
        "extracted_ids": extracted_ids,
    }


# ============================================================================
def main() -> int:
    ap = argparse.ArgumentParser(description="PF550_Z Multi-Sport Quantitative Coach Analyzer")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_ls = sub.add_parser("list", help="List recent activities across Intervals.icu / Garmin")
    p_ls.add_argument("--sport", choices=["all", "cycling", "running", "swimming", "rowing", "other"], default="all")
    p_ls.add_argument("--days", type=int, default=30)
    p_ls.add_argument("--source", choices=["auto", "intervals", "garmin"], default="auto")
    p_ls.add_argument("--json", action="store_true", help="Output machine-readable JSON")

    p_ex = sub.add_parser("extract", help="Extract deterministic metrics for a cycling/running/swimming/other workout")
    p_ex.add_argument("--sport", choices=["auto", "cycling", "running", "swimming", "rowing", "other"], default="auto")
    p_ex.add_argument("--source", choices=["auto", "intervals", "garmin"], default="auto")
    p_ex.add_argument("--activity-id", default="", help="Specific Intervals.icu (e.g. i123456) or Garmin activity ID")
    p_ex.add_argument("--latest", action="store_true", help="Automatically select the latest matching activity")
    p_ex.add_argument("--days", type=int, default=30, help="Lookback window when using --latest")
    p_ex.add_argument("--fit", default="", help="Optional local .FIT file path (offline zero-dep parser)")
    p_ex.add_argument("--out", default="", help="Output report_*.json path (default: tools/coach_reports/report_<SESSION_ID>.json)")
    p_ex.add_argument("--rebuild-index", action="store_true", help="Also rebuild reports_index.json & reports_bundle.js")

    p_ov = sub.add_parser("extract-overall", help="Extract holistic cross-sport period review from wellness + activities")
    p_ov.add_argument("--days", type=int, default=14)
    p_ov.add_argument("--end-date", default="", help="Optional YYYY-MM-DD end date (default: latest wellness date)")
    p_ov.add_argument("--out", default="", help="Output report_*.json path")
    p_ov.add_argument("--rebuild-index", action="store_true")

    p_mg = sub.add_parser("merge-ai", help="Merge dual-edition AI Coach JSON into report and rebuild index")
    p_mg.add_argument("--report", required=True)
    p_mg.add_argument("--ai", required=True)
    p_mg.add_argument("--edition", choices=["auto", "standard", "strict"], default="auto")

    p_sr = sub.add_parser("sync-recent", help="Batch-extract missing recent non-rowing activities into coach_reports/")
    p_sr.add_argument("--sport", choices=["all", "cycling", "running", "swimming", "other"], default="all")
    p_sr.add_argument("--days", type=int, default=14)
    p_sr.add_argument("--source", choices=["auto", "intervals", "garmin"], default="auto")
    p_sr.add_argument("--limit", type=int, default=15)
    p_sr.add_argument("--out-dir", default="")
    p_sr.add_argument("--briefs-dir", default="")
    p_sr.add_argument("--force", action="store_true")
    p_sr.add_argument("--mirror-dir", default="")

    args = ap.parse_args()
    secrets = sw.load_secrets(sw.DEFAULT_SECRETS)

    if args.cmd == "list":
        acts = list_recent_activities(secrets, sport_filter=args.sport, days=args.days, source=args.source)
        if args.json:
            print(json.dumps(acts, ensure_ascii=False, indent=2))
            return 0
        if not acts:
            print(f"[INFO] No {args.sport} activities found in the last {args.days} days.")
            return 0
        print(f"Found {len(acts)} activities (sport={args.sport}, days={args.days}):")
        for a in acts:
            dist_km = (float(a.get("distance_m") or 0) / 1000.0)
            extra = []
            if a.get("avg_watts"):
                extra.append(f"{round(float(a['avg_watts']))}W")
            if a.get("avg_hr"):
                extra.append(f"HR {round(float(a['avg_hr']))}")
            if a.get("load"):
                extra.append(f"Load {round(float(a['load']))}")
            ex_str = (" | " + ", ".join(extra)) if extra else ""
            print(
                f"  [{a.get('sport','?'):8s}] {a.get('date','')}  id={a.get('id',''):14s} "
                f"({a.get('source','')})  {dist_km:5.2f}km  {a.get('moving_min',0):5.1f}m{ex_str}  {a.get('name','')}"
            )
        return 0

    if args.cmd == "extract":
        bundle: Dict[str, Any]
        if args.fit:
            bundle = parse_fit_file(Path(args.fit))
        else:
            aid = args.activity_id.strip()
            src = args.source
            if not aid:
                if not args.latest:
                    ap.error("Provide --fit <file>, --activity-id <id>, or --latest")
                if args.sport == "auto":
                    ap.error("--latest requires --sport cycling|running|swimming|other")
                acts = list_recent_activities(secrets, sport_filter=args.sport, days=args.days, source=src)
                if not acts:
                    print(f"[ERR] No recent {args.sport} activity found in last {args.days} days.", file=sys.stderr)
                    return 2
                chosen = acts[0]
                aid = str(chosen.get("id") or "")
                if src == "auto":
                    src = "garmin" if "garmin" in str(chosen.get("source") or "") else "intervals"

            if src == "garmin" or (src == "auto" and aid.isdigit() and not aid.startswith("i")):
                bundle = fetch_garmin_activity_bundle(secrets, aid)
            else:
                bundle = fetch_intervals_activity_bundle(secrets, aid)
                if args.source == "auto":
                    bundle = enrich_intervals_with_garmin(bundle, secrets)

        force_sp = None if args.sport == "auto" else args.sport
        rep = extract_sport_report_from_bundle(bundle, force_sport=force_sp)
        out = Path(args.out) if args.out else (DEFAULT_REPORTS_DIR / f"report_{rep['session_id']}.json")
        out.parent.mkdir(parents=True, exist_ok=True)
        ai_note = " (preserved existing AI review)" if ra.preserve_existing_ai(out, rep) else ""
        out.write_text(json.dumps(rep, ensure_ascii=False, indent=2), encoding="utf-8")
        print(
            f"[OK] Extracted {rep['sport']} {rep['session_id']} "
            f"({rep['summary'].get('distance_m', 0)}m, {rep['summary'].get('duration_str', '')}, "
            f"baseline={rep['scores_baseline'].get('overall')}) -> {out}{ai_note}"
        )
        if args.rebuild_index:
            idx = ra.rebuild_index(out.parent)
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

    if args.cmd == "extract-overall":
        rep = extract_overall_report(days=args.days, end_date_str=args.end_date or None)
        out = Path(args.out) if args.out else (DEFAULT_REPORTS_DIR / f"report_{rep['session_id']}.json")
        out.parent.mkdir(parents=True, exist_ok=True)
        ai_note = " (preserved existing AI review)" if ra.preserve_existing_ai(out, rep) else ""
        out.write_text(json.dumps(rep, ensure_ascii=False, indent=2), encoding="utf-8")
        print(
            f"[OK] Extracted overall {rep['session_id']} "
            f"({rep['summary']['total_sessions']} sessions, {rep['summary']['total_hours']}h, "
            f"TSB={rep['summary'].get('tsb')}) -> {out}{ai_note}"
        )
        if args.rebuild_index:
            idx = ra.rebuild_index(out.parent)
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
        ai_obj = ra.load_ai_json_payload(Path(args.ai))
        editions = ra.get_report_editions(rep)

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
            ed_key = ra._infer_edition_key(ai_obj) if args.edition == "auto" else args.edition
            editions[ed_key] = ai_obj

        rep["ai_coach_editions"] = editions
        rep["ai_coach"] = editions.get("standard") or editions.get("strict") or ai_obj
        rp.write_text(json.dumps(rep, ensure_ascii=False, indent=2), encoding="utf-8")
        idx = ra.rebuild_index(rp.parent)
        ed_str = "+".join(editions.keys())
        print(f"[OK] Merged ai_coach ({ed_str}) into {rp.name} and rebuilt index ({idx['count']} reports)")
        return 0

    if args.cmd == "sync-recent":
        res = sync_recent_activities(
            secrets,
            sport_filter=args.sport,
            days=args.days,
            source=args.source,
            out_dir=Path(args.out_dir) if args.out_dir else DEFAULT_REPORTS_DIR,
            briefs_dir=Path(args.briefs_dir) if args.briefs_dir else None,
            only_missing=not args.force,
            limit=args.limit,
            mirror_dir=Path(args.mirror_dir) if args.mirror_dir else None,
        )
        return 1 if (res["failed"] > 0 and res["extracted"] == 0 and res["skipped"] == 0) else 0

    return 1


if __name__ == "__main__":
    sys.exit(main())
