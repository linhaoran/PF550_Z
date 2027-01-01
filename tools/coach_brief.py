#!/usr/bin/env python3
"""Generate compact, AI-ready JSON briefs from PF550_Z coach reports.

Strips bulky chart arrays (`stroke_series`, `raw_pts`, `pm5_pts`, `valleys`,
`time_series`) and replaces them with deterministic `strict_audit` summaries,
freshest wellness readiness/baselines, and recent same-sport history.

Typical size reduction: ~150-220 KB raw -> ~5-8 KB brief (~96% smaller).
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import math
import statistics
import subprocess
import sys
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
REPORTS_DIR = REPO_ROOT / "tools" / "coach_reports"
LOGS_DIR = REPO_ROOT / "logs"
GDRIVE_WELLNESS_DIR = Path(r"G:\我的云端硬盘\中转\划船机\wellness")

FEATURED_META_KEYS = (
    "role",
    "id",
    "meters",
    "watts",
    "spm",
    "hr",
    "peak",
    "ratio",
    "peak_pos_pct",
    "mid_rms_pct",
    "max_dip_pct",
    "max_dip_pos_pct",
    "gap",
    "interp",
)

BASELINE_KEEP_KEYS = (
    "total_hours",
    "total_load",
    "rhr",
    "hrv",
    "sleep_h",
    "steps",
    "body_battery_high_avg",
    "ctl",
    "weight_kg",
)

ACTIVITY_KEEP_KEYS = (
    "date",
    "type",
    "name",
    "moving_min",
    "distance_m",
    "avg_hr",
    "avg_watts",
    "load",
    "calories",
)

HISTORY_KEEP_KEYS = (
    "sport",
    "date",
    "session_id",
    "distance_m",
    "duration_str",
    "avg_watts",
    "avg_pace_str",
    "avg_spm",
    "avg_hr",
    "watts_per_hr",
    "smooth_rate_pct",
    "training_load",
    "overall_score",
    "strict_score",
    "headline",
)

SESSION_KEEP_KEYS = (
    "session_id",
    "sport",
    "sport_label",
    "date",
    "time_range",
    "activity_name",
    "data_source",
)

DAILY_TREND_KEEP_KEYS = (
    "date",
    "ctl",
    "atl",
    "tsb",
    "hrv",
    "rhr",
    "sleep_h",
    "nap_h",
    "bb_hi",
    "load",
    "sports",
)


def _compact_dict(d: dict[str, Any], keys: tuple[str, ...]) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for k in keys:
        v = d.get(k)
        if v is None or v == "":
            continue
        out[k] = v
    return out


def _safe_load_json(path: Path) -> dict[str, Any] | None:
    try:
        if not path.is_file():
            return None
        with path.open("r", encoding="utf-8") as fh:
            data = json.load(fh)
        return data if isinstance(data, dict) else None
    except (OSError, ValueError):
        return None


def _safe_size(path: Path | None) -> int:
    if path is None:
        return 0
    try:
        return path.stat().st_size if path.is_file() else 0
    except OSError:
        return 0


def _pick_freshest_json(
    candidates: list[Path], ts_key: str
) -> tuple[dict[str, Any] | None, Path | None]:
    best_data: dict[str, Any] | None = None
    best_path: Path | None = None
    best_ts = ""
    for cand in candidates:
        data = _safe_load_json(cand)
        if data is None:
            continue
        ts = str(data.get(ts_key) or "")
        if best_data is None or ts > best_ts:
            best_data = data
            best_path = cand
            best_ts = ts
    return best_data, best_path


def _num(val: Any) -> float | None:
    if val is None or isinstance(val, bool):
        return None
    try:
        f = float(val)
    except (TypeError, ValueError):
        return None
    return f if math.isfinite(f) else None


def _percentile(sorted_vals: list[float], pct: float) -> float | None:
    if not sorted_vals:
        return None
    if len(sorted_vals) == 1:
        return round(sorted_vals[0], 1)
    idx = (len(sorted_vals) - 1) * (pct / 100.0)
    lo = int(math.floor(idx))
    hi = min(len(sorted_vals) - 1, lo + 1)
    val = sorted_vals[lo] + (sorted_vals[hi] - sorted_vals[lo]) * (idx - lo)
    return round(val, 1)


def _compress_ranges(ids: list[int], max_ranges: int = 15) -> list[str]:
    if not ids:
        return []
    uniq = sorted(set(ids))
    ranges: list[str] = []
    start = prev = uniq[0]
    for cur in uniq[1:]:
        if cur == prev + 1:
            prev = cur
            continue
        ranges.append(str(start) if start == prev else f"{start}-{prev}")
        start = prev = cur
    ranges.append(str(start) if start == prev else f"{start}-{prev}")
    return ranges[:max_ranges]


def _audit_rowing_strokes(
    stroke_series: list[dict[str, Any]],
    featured_curves: list[dict[str, Any]] | None,
) -> dict[str, Any]:
    total = len(stroke_series)
    zero_ids: list[int] = []
    active_watts: list[float] = []
    peak_pos_vals: list[float] = []

    # Track contiguous dip streaks (dip >= 3.0%, length >= 3)
    dip_streaks: list[dict[str, Any]] = []
    cur_start: int | None = None
    cur_end: int | None = None
    cur_count = 0
    cur_max_dip = 0.0

    dip_candidates: list[dict[str, Any]] = []

    for idx, st in enumerate(stroke_series, start=1):
        if not isinstance(st, dict):
            continue
        sid_raw = st.get("id", idx)
        try:
            sid = int(sid_raw)
        except (TypeError, ValueError):
            sid = idx

        w = _num(st.get("w"))
        if w is None or w <= 0:
            zero_ids.append(sid)
        else:
            active_watts.append(w)
            pp = _num(st.get("peakPos"))
            if pp is not None and pp > 0:
                peak_pos_vals.append(pp)

        dip = _num(st.get("dip")) or 0.0
        if dip > 0:
            dip_candidates.append(
                {
                    "id": sid,
                    "m": st.get("m"),
                    "w": st.get("w"),
                    "spm": st.get("spm"),
                    "hr": st.get("hr"),
                    "peakPos": st.get("peakPos"),
                    "dip": round(dip, 2),
                    "rms": st.get("rms"),
                }
            )

        if dip >= 3.0:
            if cur_start is None:
                cur_start = sid
                cur_end = sid
                cur_count = 1
                cur_max_dip = dip
            else:
                cur_end = sid
                cur_count += 1
                if dip > cur_max_dip:
                    cur_max_dip = dip
        else:
            if cur_count >= 3 and cur_start is not None and cur_end is not None:
                dip_streaks.append(
                    {
                        "start_id": cur_start,
                        "end_id": cur_end,
                        "count": cur_count,
                        "max_dip_pct": round(cur_max_dip, 2),
                    }
                )
            cur_start = None
            cur_end = None
            cur_count = 0
            cur_max_dip = 0.0

    if cur_count >= 3 and cur_start is not None and cur_end is not None:
        dip_streaks.append(
            {
                "start_id": cur_start,
                "end_id": cur_end,
                "count": cur_count,
                "max_dip_pct": round(cur_max_dip, 2),
            }
        )

    dip_streaks.sort(key=lambda x: (-x["count"], -x["max_dip_pct"], x["start_id"]))
    dip_candidates.sort(key=lambda x: (-x["dip"], x["id"]))

    active_watts_std: float | None = None
    active_watts_cv_pct: float | None = None
    if len(active_watts) >= 2:
        mean_w = statistics.fmean(active_watts)
        std_w = statistics.pstdev(active_watts)
        active_watts_std = round(std_w, 1)
        if mean_w > 0:
            active_watts_cv_pct = round((std_w / mean_w) * 100.0, 1)

    peak_pos_vals.sort()
    p10_50_90: list[float] | None = None
    if peak_pos_vals:
        p10 = _percentile(peak_pos_vals, 10)
        p50 = _percentile(peak_pos_vals, 50)
        p90 = _percentile(peak_pos_vals, 90)
        if p10 is not None and p50 is not None and p90 is not None:
            p10_50_90 = [p10, p50, p90]

    audit: dict[str, Any] = {
        "total_strokes": total,
        "active_strokes": len(active_watts),
        "zero_watt_count": len(zero_ids),
        "zero_watt_ranges": _compress_ranges(zero_ids, max_ranges=15),
    }
    if active_watts_std is not None:
        audit["active_watts_std"] = active_watts_std
    if active_watts_cv_pct is not None:
        audit["active_watts_cv_pct"] = active_watts_cv_pct
    if p10_50_90 is not None:
        audit["peak_pos_p10_p50_p90"] = p10_50_90
    if dip_streaks:
        audit["dip_streaks"] = dip_streaks[:8]
    if dip_candidates:
        audit["worst_dip_strokes"] = dip_candidates[:5]

    if isinstance(featured_curves, list) and featured_curves:
        compact_featured = [
            _compact_dict(fc, FEATURED_META_KEYS)
            for fc in featured_curves
            if isinstance(fc, dict)
        ]
        if compact_featured:
            audit["featured_strokes"] = compact_featured

    return audit


def _audit_time_series(time_series: list[dict[str, Any]]) -> dict[str, Any]:
    n = len(time_series)
    audit: dict[str, Any] = {"samples": n}
    if n == 0:
        return audit

    mid = n // 2
    first_half = time_series[:mid]
    second_half = time_series[mid:]

    def _avg_field(rows: list[dict[str, Any]], key: str) -> float | None:
        vals = [_num(r.get(key)) for r in rows if isinstance(r, dict)]
        clean = [v for v in vals if v is not None]
        if not clean:
            return None
        return round(statistics.fmean(clean), 1)

    fh_hr = _avg_field(first_half, "hr")
    sh_hr = _avg_field(second_half, "hr")
    if fh_hr is not None:
        audit["first_half_avg_hr"] = fh_hr
    if sh_hr is not None:
        audit["second_half_avg_hr"] = sh_hr

    fh_w = _avg_field(first_half, "w")
    sh_w = _avg_field(second_half, "w")
    if fh_w is not None:
        audit["first_half_avg_w"] = fh_w
    if sh_w is not None:
        audit["second_half_avg_w"] = sh_w

    w_vals = [_num(r.get("w")) for r in time_series if isinstance(r, dict)]
    w_present = [v for v in w_vals if v is not None]
    if w_present:
        zero_w = sum(1 for v in w_present if v <= 0)
        audit["zero_power_pct"] = round((zero_w / len(w_present)) * 100.0, 1)
        active_w = [v for v in w_present if v > 0]
        if len(active_w) >= 2:
            audit["active_watts_std"] = round(statistics.pstdev(active_w), 1)

    cad_vals = [_num(r.get("cad")) for r in time_series if isinstance(r, dict)]
    cad_present = [v for v in cad_vals if v is not None]
    if cad_present:
        zero_c = sum(1 for v in cad_present if v <= 0)
        audit["zero_cadence_pct"] = round((zero_c / len(cad_present)) * 100.0, 1)

    return audit


def _audit_overall_daily(time_series: list[dict[str, Any]]) -> dict[str, Any]:
    rows = [r for r in time_series if isinstance(r, dict)]
    audit: dict[str, Any] = {"days": len(rows)}
    if not rows:
        return audit

    rest_dates: list[str] = []
    multi_session_days = 0
    peak_load_day: dict[str, Any] | None = None
    peak_load_val = 0.0
    lowest_hrv_day: dict[str, Any] | None = None
    lowest_hrv_val: float | None = None
    short_sleep_days = 0
    short_total_sleep_days = 0
    nap_days = 0
    total_nap_h = 0.0
    min_sleep_day: dict[str, Any] | None = None
    min_sleep_val: float | None = None

    for r in rows:
        date_str = str(r.get("date") or "")
        load_val = _num(r.get("load"))
        sports = r.get("sports") if isinstance(r.get("sports"), list) else []

        if (load_val is None or load_val <= 0) and not sports:
            if date_str:
                rest_dates.append(date_str)
        if len(sports) >= 2:
            multi_session_days += 1

        if load_val is not None and load_val > 0 and load_val > peak_load_val:
            peak_load_val = load_val
            peak_load_day = {
                "date": date_str,
                "load": round(load_val, 1),
                "sports": sports,
            }

        hrv_val = _num(r.get("hrv"))
        if hrv_val is not None and hrv_val > 0:
            if lowest_hrv_val is None or hrv_val < lowest_hrv_val:
                lowest_hrv_val = hrv_val
                cand: dict[str, Any] = {"date": date_str, "hrv": round(hrv_val, 1)}
                rhr_val = _num(r.get("rhr"))
                if rhr_val is not None:
                    cand["rhr"] = round(rhr_val, 1)
                bb_val = _num(r.get("bb_hi"))
                if bb_val is not None:
                    cand["bb_hi"] = round(bb_val, 1)
                lowest_hrv_day = cand

        nap_val = _num(r.get("nap_h"))
        if nap_val is not None and nap_val > 0:
            nap_days += 1
            total_nap_h += nap_val

        sleep_val = _num(r.get("sleep_h"))
        if sleep_val is not None and sleep_val > 0:
            if sleep_val < 7.0:
                short_sleep_days += 1
            if (sleep_val + (nap_val or 0.0)) < 7.0:
                short_total_sleep_days += 1
            if min_sleep_val is None or sleep_val < min_sleep_val:
                min_sleep_val = sleep_val
                min_sleep_day = {"date": date_str, "sleep_h": round(sleep_val, 2)}

    audit["rest_days"] = len(rest_dates)
    if rest_dates:
        audit["rest_dates"] = rest_dates
    audit["multi_session_days"] = multi_session_days
    if peak_load_day is not None:
        audit["peak_load_day"] = peak_load_day
    if lowest_hrv_day is not None:
        audit["lowest_hrv_day"] = lowest_hrv_day
    audit["short_sleep_days"] = short_sleep_days
    if nap_days > 0:
        audit["nap_days"] = nap_days
        audit["total_nap_h"] = round(total_nap_h, 2)
        audit["short_total_sleep_days"] = short_total_sleep_days
    if min_sleep_day is not None:
        audit["min_sleep_day"] = min_sleep_day

    return audit


def _parse_iso_date(val: Any) -> dt.date | None:
    if not val:
        return None
    s = str(val)[:10]
    try:
        return dt.date.fromisoformat(s)
    except ValueError:
        return None


def _compact_wellness(
    report_date_str: str | None,
    wellness_ctx: dict[str, Any] | None,
    wellness_base: dict[str, Any] | None,
) -> dict[str, Any] | None:
    if not wellness_ctx and not wellness_base:
        return None

    out: dict[str, Any] = {}
    if wellness_ctx:
        if wellness_ctx.get("synced_at"):
            out["synced_at"] = wellness_ctx["synced_at"]
        if wellness_ctx.get("current_readiness") is not None:
            out["current_readiness"] = wellness_ctx["current_readiness"]

        acts = wellness_ctx.get("recent_activities")
        if isinstance(acts, list) and acts:
            ref_date = _parse_iso_date(report_date_str)
            if ref_date is None:
                parsed_dates = [_parse_iso_date(a.get("date")) for a in acts if isinstance(a, dict)]
                valid_dates = [d for d in parsed_dates if d is not None]
                ref_date = max(valid_dates) if valid_dates else None

            filtered: list[dict[str, Any]] = []
            for a in acts:
                if not isinstance(a, dict):
                    continue
                if ref_date is not None:
                    ad = _parse_iso_date(a.get("date"))
                    if ad is not None:
                        delta = (ref_date - ad).days
                        if delta < -1 or delta > 7:
                            continue
                filtered.append(a)

            filtered.sort(key=lambda x: str(x.get("start_local") or x.get("date") or ""), reverse=True)
            compact_acts: list[dict[str, Any]] = []
            for a in filtered[:10]:
                ca = _compact_dict(a, ACTIVITY_KEEP_KEYS)
                load_val = _num(ca.get("load"))
                if load_val is not None:
                    ca["load"] = round(load_val, 1)
                compact_acts.append(ca)
            if compact_acts:
                out["recent_7d_activities"] = compact_acts

    if wellness_base and isinstance(wellness_base.get("windows"), dict):
        windows = wellness_base["windows"]
        base_out: dict[str, Any] = {}
        for wk in ("d30", "d90"):
            wdata = windows.get(wk)
            if isinstance(wdata, dict):
                cw = _compact_dict(wdata, BASELINE_KEEP_KEYS)
                if cw:
                    base_out[wk] = cw
        if base_out:
            out["baseline"] = base_out

    return out or None


def _compact_recent_history(
    index_data: dict[str, Any] | None,
    target_sport: str,
    target_session_id: str,
    limit: int,
) -> list[dict[str, Any]]:
    if not index_data or limit <= 0:
        return []
    reports = index_data.get("reports")
    if not isinstance(reports, list):
        return []

    is_overall = target_sport == "overall"
    eff_limit = max(limit, 8) if is_overall else limit
    matches: list[dict[str, Any]] = []
    for item in reports:
        if not isinstance(item, dict):
            continue
        sp = str(item.get("sport") or "rowing")
        sid = str(item.get("session_id") or "")
        if sid == target_session_id:
            continue
        if not is_overall and sp != target_sport:
            continue
        entry = _compact_dict(item, HISTORY_KEEP_KEYS)
        if "sport" not in entry:
            entry["sport"] = sp
        matches.append(entry)
        if len(matches) >= eff_limit:
            break
    return matches


def build_ai_brief(
    report: dict[str, Any],
    wellness_ctx: dict[str, Any] | None = None,
    wellness_base: dict[str, Any] | None = None,
    index_data: dict[str, Any] | None = None,
    history_limit: int = 5,
) -> dict[str, Any]:
    """Build a compact AI-ready coach brief dict from a full report dict."""
    session = _compact_dict(report, SESSION_KEEP_KEYS)
    target_sport = str(report.get("sport") or "rowing")
    target_session_id = str(report.get("session_id") or "")
    if "sport" not in session:
        session["sport"] = target_sport

    brief: dict[str, Any] = {
        "schema_version": "pf550_ai_brief_v1",
        "session": session,
    }

    if report.get("summary") is not None:
        brief["summary"] = report["summary"]
    for key in ("biomechanics", "sport_metrics", "firmware_health", "scores_baseline"):
        val = report.get(key)
        if val is not None:
            brief[key] = val

    splits = report.get("splits")
    if isinstance(splits, list) and splits:
        brief["splits"] = splits[:24]

    stroke_series = report.get("stroke_series")
    time_series = report.get("time_series")
    if target_sport == "overall" and isinstance(time_series, list) and time_series:
        brief["daily_trend"] = [
            _compact_dict(row, DAILY_TREND_KEEP_KEYS)
            for row in time_series[-31:]
            if isinstance(row, dict)
        ]
        brief["strict_audit"] = _audit_overall_daily(time_series)
    elif isinstance(stroke_series, list) and stroke_series:
        featured = report.get("featured_curves") if isinstance(report.get("featured_curves"), list) else None
        brief["strict_audit"] = _audit_rowing_strokes(stroke_series, featured)
    elif isinstance(time_series, list) and time_series:
        brief["strict_audit"] = _audit_time_series(time_series)

    wellness = _compact_wellness(report.get("date"), wellness_ctx, wellness_base)
    if wellness:
        brief["wellness"] = wellness

    recent = _compact_recent_history(index_data, target_sport, target_session_id, history_limit)
    if recent:
        brief["recent_same_sport"] = recent

    return brief


_FORBIDDEN_RAW_KEYS = (
    "stroke_series",
    "raw_pts",
    "pm5_pts",
    "valleys",
    "time_series",
    "samples",
)


def validate_ai_brief(brief: dict[str, Any], max_bytes: int = 24576) -> list[str]:
    """Validate compact AI brief schema, absence of raw arrays, and byte budget."""
    issues: list[str] = []
    if not isinstance(brief, dict):
        return ["brief must be a JSON object"]
    if brief.get("schema_version") != "pf550_ai_brief_v1":
        issues.append(f"unexpected schema_version: {brief.get('schema_version')!r}")
    sess = brief.get("session")
    if not isinstance(sess, dict):
        issues.append("missing required object: session")
    else:
        for req in ("session_id", "sport"):
            if not sess.get(req):
                issues.append(f"missing required key: session.{req}")
    if not brief.get("summary"):
        issues.append("missing required key: summary")
    for bad in _FORBIDDEN_RAW_KEYS:
        if bad in brief:
            issues.append(f"forbidden raw array key at top level: {bad}")
        for sub_name in ("summary", "biomechanics"):
            sub = brief.get(sub_name)
            if isinstance(sub, dict) and bad in sub:
                issues.append(f"forbidden raw array key in {sub_name}: {bad}")
    size_bytes = len(json.dumps(brief, ensure_ascii=False, separators=(",", ":")).encode("utf-8"))
    if size_bytes > max_bytes:
        issues.append(f"brief exceeds byte budget: {size_bytes} > {max_bytes}")
    return issues


def write_ai_brief_for_report(
    report: dict[str, Any],
    out_path: Path | None = None,
    history_limit: int = 5,
    pretty: bool = False,
) -> Path:
    """Build and write a compact AI-ready brief JSON for a report dict."""
    wellness_ctx, _ = _pick_freshest_json(
        [
            GDRIVE_WELLNESS_DIR / "wellness_context.json",
            LOGS_DIR / "wellness_context.json",
        ],
        "synced_at",
    )
    wellness_base, _ = _pick_freshest_json(
        [
            GDRIVE_WELLNESS_DIR / "wellness_baseline.json",
            LOGS_DIR / "wellness_baseline.json",
        ],
        "generated_at",
    )
    index_data = _safe_load_json(REPORTS_DIR / "reports_index.json")

    brief = build_ai_brief(
        report,
        wellness_ctx=wellness_ctx,
        wellness_base=wellness_base,
        index_data=index_data,
        history_limit=max(0, history_limit),
    )

    session_id = str(report.get("session_id") or "unknown")
    target = Path(out_path) if out_path else (LOGS_DIR / f"ai_brief_{session_id}.json")
    target.parent.mkdir(parents=True, exist_ok=True)
    if pretty:
        payload = json.dumps(brief, ensure_ascii=False, indent=2)
    else:
        payload = json.dumps(brief, ensure_ascii=False, separators=(",", ":"))
    target.write_text(payload, encoding="utf-8")
    return target


def _resolve_report_path(
    report_arg: str | None,
    session_id_arg: str | None,
    sport_filter: str,
) -> Path:
    if report_arg:
        p = Path(report_arg)
        if not p.is_file():
            raise FileNotFoundError(f"Report file not found: {p}")
        return p

    if session_id_arg:
        sid = session_id_arg.strip()
        if sid.startswith("report_") and sid.endswith(".json"):
            cand = REPORTS_DIR / sid
        else:
            cand = REPORTS_DIR / f"report_{sid}.json"
        if not cand.is_file():
            raise FileNotFoundError(f"Report file not found for session_id '{sid}': {cand}")
        return cand

    if not REPORTS_DIR.is_dir():
        raise FileNotFoundError(f"Reports directory not found: {REPORTS_DIR}")

    files = sorted(
        REPORTS_DIR.glob("report_*.json"),
        key=lambda p: p.stat().st_mtime,
        reverse=True,
    )
    if not files:
        raise FileNotFoundError(f"No report_*.json files found in {REPORTS_DIR}")

    if sport_filter == "all":
        return files[0]

    for cand in files:
        data = _safe_load_json(cand)
        if data is None:
            continue
        sp = str(data.get("sport") or "rowing")
        if sp == sport_filter:
            return cand

    raise FileNotFoundError(f"No report found matching sport '{sport_filter}' in {REPORTS_DIR}")


def _copy_file_to_clipboard(path: Path) -> None:
    if sys.platform == "win32":
        ps_cmd = f"Set-Clipboard -Value (Get-Content -LiteralPath '{str(path).replace(chr(39), chr(39)*2)}' -Raw -Encoding UTF8)"
        subprocess.run(
            ["powershell", "-NoProfile", "-Command", ps_cmd],
            check=True,
        )
    elif sys.platform == "darwin":
        text = path.read_text(encoding="utf-8")
        subprocess.run(["pbcopy"], input=text.encode("utf-8"), check=True)
    else:
        text = path.read_text(encoding="utf-8")
        subprocess.run(["xclip", "-selection", "clipboard"], input=text.encode("utf-8"), check=True)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Generate a compact AI-ready coach brief JSON from a PF550_Z report."
    )
    parser.add_argument("--report", help="Explicit path to a report_*.json file")
    parser.add_argument("--session-id", help="Match tools/coach_reports/report_<id>.json")
    parser.add_argument(
        "--sport",
        default="all",
        choices=("all", "rowing", "cycling", "running", "swimming", "other", "overall"),
        help="Filter report sport when using --latest (default: all)",
    )
    parser.add_argument(
        "--latest",
        action="store_true",
        help="Pick the newest matching report_*.json (default if no --report/--session-id)",
    )
    parser.add_argument(
        "--out",
        help="Output file path (default: logs/ai_brief_<session_id>.json)",
    )
    parser.add_argument(
        "--history",
        type=int,
        default=5,
        help="Max recent same-sport sessions from reports_index.json (default: 5)",
    )
    parser.add_argument(
        "--pretty",
        action="store_true",
        help="Pretty-print JSON with indent=2 (default: compact separators)",
    )
    parser.add_argument(
        "--copy",
        action="store_true",
        help="Copy generated JSON to clipboard (UTF-8 safe on Windows)",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Validate generated brief schema, absence of raw arrays, and byte budget",
    )
    args = parser.parse_args(argv)

    report_path = _resolve_report_path(args.report, args.session_id, args.sport)
    report_data = _safe_load_json(report_path)
    if report_data is None:
        print(f"[ERR] Failed to parse report JSON: {report_path}", file=sys.stderr)
        return 1

    wellness_ctx, wellness_ctx_path = _pick_freshest_json(
        [
            GDRIVE_WELLNESS_DIR / "wellness_context.json",
            LOGS_DIR / "wellness_context.json",
        ],
        "synced_at",
    )
    wellness_base, wellness_base_path = _pick_freshest_json(
        [
            GDRIVE_WELLNESS_DIR / "wellness_baseline.json",
            LOGS_DIR / "wellness_baseline.json",
        ],
        "generated_at",
    )
    index_path = REPORTS_DIR / "reports_index.json"
    index_data = _safe_load_json(index_path)

    brief = build_ai_brief(
        report_data,
        wellness_ctx=wellness_ctx,
        wellness_base=wellness_base,
        index_data=index_data,
        history_limit=max(0, args.history),
    )

    session_id = str(report_data.get("session_id") or report_path.stem.removeprefix("report_"))
    out_path = Path(args.out) if args.out else (LOGS_DIR / f"ai_brief_{session_id}.json")
    out_path.parent.mkdir(parents=True, exist_ok=True)

    if args.pretty:
        payload = json.dumps(brief, ensure_ascii=False, indent=2)
    else:
        payload = json.dumps(brief, ensure_ascii=False, separators=(",", ":"))

    out_path.write_text(payload, encoding="utf-8")

    if args.copy:
        try:
            _copy_file_to_clipboard(out_path)
            copied_note = " (copied to clipboard)"
        except Exception as exc:
            copied_note = f" (clipboard copy failed: {exc})"
    else:
        copied_note = ""

    raw_bytes = (
        _safe_size(report_path)
        + _safe_size(wellness_ctx_path)
        + _safe_size(wellness_base_path)
        + _safe_size(index_path)
    )
    brief_bytes = out_path.stat().st_size
    reduction_pct = ((1.0 - (brief_bytes / raw_bytes)) * 100.0) if raw_bytes > 0 else 0.0
    approx_tokens = int(round(len(payload) / 3.5))

    print(f"[OK]  Source report : {report_path.name} ({_safe_size(report_path) / 1024:.1f} KB)")
    if wellness_ctx_path:
        print(f"      Wellness ctx  : {wellness_ctx_path} ({_safe_size(wellness_ctx_path) / 1024:.1f} KB)")
    if wellness_base_path:
        print(f"      Wellness base : {wellness_base_path} ({_safe_size(wellness_base_path) / 1024:.1f} KB)")
    print(
        f"[OK]  Brief output  : {out_path} ({brief_bytes / 1024:.1f} KB, ~{approx_tokens} tokens){copied_note}"
    )
    print(
        f"      Total raw     : {raw_bytes / 1024:.1f} KB -> {brief_bytes / 1024:.1f} KB "
        f"({reduction_pct:.1f}% reduction)"
    )
    if args.check:
        issues = validate_ai_brief(brief)
        if issues:
            for msg in issues:
                print(f"[ERR] Brief validation: {msg}", file=sys.stderr)
            return 2
        print(f"[OK]  Brief schema/budget check passed ({brief_bytes} B <= 24576 B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
