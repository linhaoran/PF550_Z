#!/usr/bin/env python3
"""
PF550_Z Historical Training & Recovery Backfill / Initialization Script
-----------------------------------------------------------------------
Pulls maximum available historical training & wellness data from Intervals.icu
(multi-year chunked range fetch) and Garmin (full paginated activity archive +
rate-limit-safe resumable daily Body Battery / Sleep-stage / HRV backfill).

Outputs (all inside gitignored `logs/`):
  - `logs/wellness_history.json`  : Full merged multi-year daily wellness & activities
  - `logs/wellness_baseline.json` : Compact athlete baseline (30d/90d/365d stats + monthly rollups)
  - `logs/wellness_context.json`  : Latest 14-day rolling readiness snapshot (same schema as sync_wellness.py)

Safe & Resumable:
  - Reads credentials ONLY from gitignored `tools/.secrets.local.json` (never logs secrets).
  - Merges incrementally into existing `logs/wellness_history.json` so re-running skips
    already-fetched Garmin daily records and safely resumes after any network/rate-limit stop.

Usage:
  python tools/init_wellness_history.py [--years 3] [--garmin-wellness-days 90] [--source all|intervals|garmin]
"""

from __future__ import annotations

import argparse
import json
import math
import sys
import time
from datetime import date, datetime, timedelta
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import sync_wellness as sw  # noqa: E402


REPO_ROOT = SCRIPT_DIR.parent
DEFAULT_HISTORY = REPO_ROOT / "logs" / "wellness_history.json"
DEFAULT_BASELINE = REPO_ROOT / "logs" / "wellness_baseline.json"
DEFAULT_CONTEXT = REPO_ROOT / "logs" / "wellness_context.json"


def _percentile(vals: List[float], p: float) -> Optional[float]:
    clean = sorted(float(v) for v in vals if v is not None and math.isfinite(float(v)))
    if not clean:
        return None
    if len(clean) == 1:
        return round(clean[0], 2)
    idx = (len(clean) - 1) * (p / 100.0)
    lo = int(math.floor(idx))
    hi = min(len(clean) - 1, lo + 1)
    frac = idx - lo
    return round(clean[lo] + (clean[hi] - clean[lo]) * frac, 2)


def _load_existing_history(path: Path) -> Tuple[Dict[str, Dict[str, Any]], Dict[str, Dict[str, Any]]]:
    daily_map: Dict[str, Dict[str, Any]] = {}
    act_map: Dict[str, Dict[str, Any]] = {}
    if not path.exists():
        return daily_map, act_map
    try:
        obj = json.loads(path.read_text(encoding="utf-8"))
        for r in obj.get("daily_wellness") or []:
            d = str(r.get("date") or "")[:10]
            if d:
                daily_map[d] = dict(r)
        for a in obj.get("activities") or []:
            key = _activity_dedup_key(a)
            act_map[key] = dict(a)
    except Exception as exc:
        print(f"[WARN] Could not load existing history {path.name}: {exc}", file=sys.stderr)
    return daily_map, act_map


def _activity_dedup_key(a: Dict[str, Any]) -> str:
    aid = str(a.get("id") or "").strip()
    src = str(a.get("source") or "")
    if aid:
        return f"{src}:{aid}"
    return f"{a.get('date', '')}:{a.get('type', '')}:{int(round(float(a.get('moving_min') or 0)))}:{int(round(float(a.get('distance_m') or 0)))}"


def _merge_daily_row(base: Dict[str, Any], incoming: Dict[str, Any], prefer_garmin_phys: bool = False) -> Dict[str, Any]:
    row = dict(base)
    garmin_rich = {
        "body_battery_high", "body_battery_low", "body_battery_charged", "body_battery_drained",
        "body_battery_latest", "sleep_deep_h", "sleep_light_h", "sleep_rem_h", "nap_h", "stress_avg",
        "hrv_weekly_avg", "hrv_status", "hrv_balanced_range", "training_readiness",
        "training_readiness_level", "active_kcal", "total_kcal", "intensity_min",
    }
    for k, v in incoming.items():
        if v is None:
            continue
        if prefer_garmin_phys:
            if k in garmin_rich or row.get(k) is None:
                row[k] = v
        else:
            row[k] = v
    return row


def _merge_activities(act_map: Dict[str, Dict[str, Any]], incoming: List[Dict[str, Any]], is_secondary: bool = False) -> int:
    # Secondary source (e.g. Garmin when Intervals.icu already has same workout) deduplicates by date + rounded duration
    existing_sigs = {
        (str(a.get("date") or "")[:10], int(round(float(a.get("moving_min") or 0))))
        for a in act_map.values()
        if str(a.get("source") or "") == "intervals.icu"
    }
    added = 0
    for a in incoming:
        sig = (str(a.get("date") or "")[:10], int(round(float(a.get("moving_min") or 0))))
        if is_secondary and sig in existing_sigs:
            continue
        k = _activity_dedup_key(a)
        if k not in act_map:
            added += 1
        act_map[k] = dict(a)
    return added


# ============================================================================
# Chunked Multi-Year Intervals.icu Backfill
# ============================================================================
def backfill_intervals(
    cfg: Dict[str, Any],
    years: int,
    chunk_days: int,
    daily_map: Dict[str, Dict[str, Any]],
    act_map: Dict[str, Dict[str, Any]],
) -> Dict[str, Any]:
    api_key = str(cfg.get("api_key") or "").strip()
    if not api_key:
        return {"ok": False, "reason": "unconfigured (intervals.api_key is empty)"}

    end_d = date.today()
    min_d = end_d - timedelta(days=max(30, years * 366))
    cur_end = end_d
    chunks_ok = 0
    total_w = 0
    total_a = 0
    empty_streak = 0

    print(f"[init] Backfilling Intervals.icu up to {years}y ({min_d.isoformat()} .. {end_d.isoformat()}) in {chunk_days}d chunks...")
    while cur_end >= min_d:
        cur_start = max(min_d, cur_end - timedelta(days=chunk_days - 1))
        meta, iv_daily, iv_acts = sw.fetch_intervals(cfg, cur_start.isoformat(), cur_end.isoformat())
        if not meta.get("ok"):
            print(f"  [WARN] Intervals.icu chunk {cur_start}..{cur_end} failed: {meta.get('reason')}")
            if chunks_ok == 0:
                return meta
            break

        chunks_ok += 1
        for d, row in iv_daily.items():
            daily_map[d] = _merge_daily_row(daily_map.get(d, {"date": d}), row, prefer_garmin_phys=False)
        added_a = _merge_activities(act_map, iv_acts, is_secondary=False)
        w_cnt = len(iv_daily)
        a_cnt = len(iv_acts)
        total_w += w_cnt
        total_a += a_cnt
        print(f"  [intervals] {cur_start} .. {cur_end}: {w_cnt}d wellness, {a_cnt} activities (+{added_a} new)")

        # Early stop when walking past the athlete's account history (2 empty 180d chunks in a row)
        has_real_wellness = any(
            (r.get("ctl") or 0) > 0 or r.get("rhr") is not None or r.get("hrv") is not None or r.get("sleep_h") is not None or (r.get("steps") or 0) > 0
            for r in iv_daily.values()
        )
        if a_cnt == 0 and not has_real_wellness:
            empty_streak += 1
            if empty_streak >= 2:
                print(f"  [intervals] Reached start of account history (2 consecutive empty windows), stopping early.")
                break
        else:
            empty_streak = 0

        cur_end = cur_start - timedelta(days=1)
        time.sleep(0.15)

    return {"ok": True, "chunks": chunks_ok, "wellness_rows_fetched": total_w, "activities_fetched": total_a}


# ============================================================================
# Resumable Multi-Year Garmin Backfill (Activities + Rate-Safe Daily Wellness)
# ============================================================================
def backfill_garmin(
    cfg: Dict[str, Any],
    years: int,
    garmin_wellness_days: int,
    delay_sec: float,
    daily_map: Dict[str, Dict[str, Any]],
    act_map: Dict[str, Dict[str, Any]],
    save_checkpoint_fn=None,
) -> Dict[str, Any]:
    email = str(cfg.get("email") or "").strip()
    password = str(cfg.get("password") or "").strip()
    is_cn = bool(cfg.get("is_cn", False))
    token_dir = Path(cfg.get("token_dir") or (REPO_ROOT / "tools" / ".garth_tokens"))
    if not token_dir.is_absolute():
        token_dir = REPO_ROOT / token_dir
    api_key = str(cfg.get("api_key") or "").strip()
    base_url = str(cfg.get("base_url") or "").strip().rstrip("/")

    # Primary Mode: Official Garmin Connect Personal API (24h JWT, bulk 28d daily summaries + HRV + paginated activities + resumable daily sleep stages)
    if api_key:
        g_base = sw._garmin_personal_base(cfg)
        try:
            jwt = sw.garmin_personal_exchange_token(api_key, g_base)
            if not jwt:
                return {"ok": False, "mode": "garmin_personal_api", "reason": "empty JWT from token exchange"}
        except Exception as exc:
            return {"ok": False, "mode": "garmin_personal_api", "reason": f"token exchange error: {type(exc).__name__}"}

        hdrs = {"Authorization": f"Bearer {jwt}", "Accept": "application/json", "User-Agent": "PF550_Z-Coach/1.0"}
        end_d = date.today()
        min_d = end_d - timedelta(days=max(30, years * 366))

        # 1. Paginated full Garmin activity archive (100/page)
        print(f"[init] Backfilling Garmin Personal API activities back to {min_d.isoformat()}...")
        acts_fetched = 0
        acts_added = 0
        start_idx = 0
        page_size = 100
        while start_idx < 5000:
            try:
                batch = sw._http_get_json(f"{g_base}/activitylist-service/activities/search/activities?start={start_idx}&limit={page_size}", hdrs) or []
            except Exception as exc:
                print(f"  [WARN] Garmin activities page {start_idx} stopped: {type(exc).__name__}")
                break
            if not isinstance(batch, list) or not batch:
                break
            norm_batch = []
            oldest_in_batch = "9999-99-99"
            for a in batch:
                norm = sw._normalize_garmin_activity(a)
                d_str = norm["date"]
                if d_str and d_str < oldest_in_batch:
                    oldest_in_batch = d_str
                if d_str and d_str < min_d.isoformat():
                    continue
                norm_batch.append(norm)
            acts_fetched += len(norm_batch)
            acts_added += _merge_activities(act_map, norm_batch, is_secondary=True)
            print(f"  [garmin-acts] offset={start_idx}: {len(batch)} raw, oldest={oldest_in_batch} (+{acts_added} unique total)")
            if len(batch) < page_size or oldest_in_batch < min_d.isoformat():
                break
            start_idx += page_size
            time.sleep(0.15)

        # 2. Bulk 28-day chunked Daily Summaries (Body Battery + Stress + RHR + Steps) + HRV Summaries back up to `years`
        print(f"[init] Backfilling Garmin Personal API daily summaries & HRV (28d chunks, back to {min_d.isoformat()})...")
        cur_end = end_d
        summary_days = 0
        empty_chunks = 0
        while cur_end >= min_d:
            cur_start = max(min_d, cur_end - timedelta(days=27))
            gm_daily, _ = sw.fetch_garmin_personal_range(
                jwt, g_base, cur_start.isoformat(), cur_end.isoformat(),
                fetch_sleep_days=0, fetch_activities=False,
            )
            for d, row in gm_daily.items():
                daily_map[d] = _merge_daily_row(daily_map.get(d, {"date": d}), row, prefer_garmin_phys=True)
            cnt = len(gm_daily)
            summary_days += cnt
            has_data = any(
                (r.get("steps") or 0) > 0 or r.get("rhr") is not None or r.get("body_battery_high") is not None or r.get("hrv") is not None
                for r in gm_daily.values()
            )
            if not has_data:
                empty_chunks += 1
                if empty_chunks >= 3:
                    print(f"  [garmin-summary] Reached start of Garmin wellness history at {cur_start}, stopping early.")
                    break
            else:
                empty_chunks = 0
            cur_end = cur_start - timedelta(days=1)
            time.sleep(0.12)
        print(f"  [garmin-summary] Fetched {summary_days} daily summary/HRV rows.")
        if save_checkpoint_fn:
            save_checkpoint_fn()

        # 3. Resumable per-day Sleep Stages (deep/light/REM/score) for `garmin_wellness_days`
        print(f"[init] Backfilling Garmin daily sleep stages ({garmin_wellness_days}d, skips cached days)...")
        sleep_fetched = 0
        sleep_cached = 0
        consec_err = 0
        for offset in range(max(0, garmin_wellness_days)):
            d_str = (end_d - timedelta(days=offset)).isoformat()
            existing = daily_map.get(d_str) or {}
            if offset >= 2 and existing.get("sleep_deep_h") is not None:
                sleep_cached += 1
                continue
            try:
                sl = sw._http_get_json(f"{g_base}/sleep-service/sleep/dailySleep?date={d_str}", hdrs)
                sf = sw._extract_garmin_sleep_fields(sl)
                if sf:
                    daily_map[d_str] = _merge_daily_row(existing or {"date": d_str}, sf, prefer_garmin_phys=True)
                sleep_fetched += 1
                consec_err = 0
                if sleep_fetched % 20 == 0:
                    print(f"  [garmin-sleep] progress: {sleep_fetched} fetched, {sleep_cached} cached (at {d_str})")
                    if save_checkpoint_fn:
                        save_checkpoint_fn()
            except Exception:
                consec_err += 1
                if consec_err >= 8:
                    print(f"  [WARN] Stopping Garmin sleep backfill at {d_str} after 8 consecutive errors.")
                    break
            time.sleep(max(0.08, delay_sec * 0.5))

        return {
            "ok": True,
            "mode": "garmin_personal_api_cn" if is_cn else "garmin_personal_api",
            "activities_fetched": acts_fetched,
            "activities_added": acts_added,
            "summary_days_fetched": summary_days,
            "sleep_days_fetched": sleep_fetched,
            "sleep_days_cached": sleep_cached,
        }

    # Mode A: Garmin Connect via garminconnect/garth
    has_tokens = token_dir.exists() and any(token_dir.iterdir())
    if not ((email and password) or has_tokens):
        if api_key and not base_url:
            return {
                "ok": False,
                "reason": "garmin.api_key is set without garmin.base_url (fill garmin.base_url for custom API, or fill email+password for Garmin Connect)",
            }
        return {"ok": False, "reason": "unconfigured (garmin email/password and api_key are empty)"}

    try:
        from garminconnect import Garmin  # type: ignore
    except ImportError:
        return {
            "ok": False,
            "mode": "garminconnect",
            "reason": "optional package missing -> run: .\\tools\\.venv\\Scripts\\pip.exe install garminconnect",
        }

    try:
        client = Garmin(email=email or None, password=password or None, is_cn=is_cn)
        if has_tokens:
            try:
                client.login(str(token_dir))
            except Exception:
                if not (email and password):
                    raise
                client.login()
        else:
            client.login()
        token_dir.mkdir(parents=True, exist_ok=True)
        try:
            client.garth.dump(str(token_dir))
        except Exception:
            pass
    except Exception as exc:
        return {"ok": False, "mode": "garminconnect", "reason": f"login error: {type(exc).__name__}"}

    # 1. Paginated full activity archive (fast: 100 activities/page)
    end_d = date.today()
    min_act_d = (end_d - timedelta(days=max(30, years * 366))).isoformat()
    print(f"[init] Backfilling Garmin activities back to {min_act_d} (paginated 100/call)...")
    acts_fetched = 0
    acts_added = 0
    start_idx = 0
    page_size = 100
    while start_idx < 5000:
        try:
            batch = client.get_activities(start_idx, page_size) or []
        except Exception as exc:
            print(f"  [WARN] Garmin get_activities({start_idx}) stopped: {type(exc).__name__}")
            break
        if not batch:
            break
        norm_batch = []
        oldest_in_batch = "9999-99-99"
        for a in batch:
            d_str = str(a.get("startTimeLocal") or "")[:10]
            if d_str and d_str < oldest_in_batch:
                oldest_in_batch = d_str
            if d_str and d_str < min_act_d:
                continue
            at = a.get("activityType")
            tkey = at.get("typeKey") if isinstance(at, dict) else str(at or "Unknown")
            norm_batch.append({
                "id": str(a.get("activityId") or ""),
                "source": "garmin_connect",
                "date": d_str,
                "start_local": str(a.get("startTimeLocal") or ""),
                "type": str(tkey),
                "name": str(a.get("activityName") or ""),
                "moving_min": round((sw._num(a.get("duration")) or 0) / 60.0, 1),
                "distance_m": int(round(sw._num(a.get("distance")) or 0)),
                "avg_hr": sw._num(a.get("averageHR")),
                "max_hr": sw._num(a.get("maxHR")),
                "avg_watts": sw._num(a.get("avgPower")),
                "load": sw._num(a.get("activityTrainingLoad")),
                "calories": sw._num(a.get("calories")),
            })
        acts_fetched += len(norm_batch)
        acts_added += _merge_activities(act_map, norm_batch, is_secondary=True)
        print(f"  [garmin-acts] page offset={start_idx}: {len(batch)} raw, oldest={oldest_in_batch}")
        if len(batch) < page_size or oldest_in_batch < min_act_d:
            break
        start_idx += page_size
        time.sleep(max(0.15, delay_sec))

    # 2. Resumable daily Garmin rich physiology (Body Battery, Sleep Stages, Stress, HRV, Readiness)
    print(f"[init] Backfilling Garmin daily physiology ({garmin_wellness_days}d, skips cached days, delay={delay_sec}s)...")
    days_fetched = 0
    days_skipped = 0
    consecutive_errors = 0
    for offset in range(max(0, garmin_wellness_days)):
        d_str = (end_d - timedelta(days=offset)).isoformat()
        existing = daily_map.get(d_str) or {}
        # Skip already-backfilled historical days (always refresh today & yesterday)
        if offset >= 2 and existing.get("body_battery_high") is not None and existing.get("sleep_deep_h") is not None:
            days_skipped += 1
            continue

        rec: Dict[str, Any] = {"date": d_str}
        day_ok = False
        try:
            st = client.get_stats(d_str) or {}
            if isinstance(st, dict):
                day_ok = True
                rec["steps"] = int(st["totalSteps"]) if sw._num(st.get("totalSteps")) is not None else None
                rec["rhr"] = sw._num(st.get("restingHeartRate"))
                rec["stress_avg"] = sw._num(st.get("averageStressLevel"))
                rec["body_battery_high"] = sw._num(st.get("bodyBatteryHighestValue"))
                rec["body_battery_low"] = sw._num(st.get("bodyBatteryLowestValue"))
                rec["body_battery_charged"] = sw._num(st.get("bodyBatteryChargedValue"))
                rec["body_battery_drained"] = sw._num(st.get("bodyBatteryDrainedValue"))
                rec["active_kcal"] = sw._num(st.get("activeKilocalories"))
                mod_m = sw._num(st.get("moderateIntensityMinutes")) or 0
                vig_m = sw._num(st.get("vigorousIntensityMinutes")) or 0
                if mod_m or vig_m:
                    rec["intensity_min"] = int(mod_m + 2 * vig_m)
        except Exception:
            pass

        try:
            sl = client.get_sleep_data(d_str) or {}
            rec.update(sw._extract_garmin_sleep_fields(sl))
            day_ok = True
        except Exception:
            pass

        try:
            hrv_d = client.get_hrv_data(d_str) or {}
            hrv_sum = hrv_d.get("hrvSummary") if isinstance(hrv_d, dict) else None
            if isinstance(hrv_sum, dict):
                if sw._num(hrv_sum.get("lastNightAvg")) is not None:
                    rec["hrv"] = sw._num(hrv_sum.get("lastNightAvg"))
                if sw._num(hrv_sum.get("weeklyAvg")) is not None:
                    rec["hrv_weekly_avg"] = sw._num(hrv_sum.get("weeklyAvg"))
                if hrv_sum.get("status"):
                    rec["hrv_status"] = str(hrv_sum["status"])
        except Exception:
            pass

        try:
            tr = client.get_training_readiness(d_str)
            if isinstance(tr, list) and tr:
                tr = tr[0]
            if isinstance(tr, dict) and sw._num(tr.get("score")) is not None:
                rec["training_readiness"] = sw._num(tr.get("score"))
                if tr.get("level"):
                    rec["training_readiness_level"] = str(tr["level"])
        except Exception:
            pass

        if day_ok:
            consecutive_errors = 0
            clean_rec = {k: v for k, v in rec.items() if v is not None}
            daily_map[d_str] = _merge_daily_row(existing or {"date": d_str}, clean_rec, prefer_garmin_phys=True)
            days_fetched += 1
            if days_fetched % 15 == 0:
                print(f"  [garmin-day] progress: {days_fetched} fetched, {days_skipped} cached (at {d_str})")
                if save_checkpoint_fn:
                    save_checkpoint_fn()
        else:
            consecutive_errors += 1
            if consecutive_errors >= 5:
                print(f"  [WARN] 5 consecutive Garmin daily errors (rate limit or offline) at {d_str}; saving checkpoint and stopping.")
                break

        time.sleep(max(0.1, delay_sec))

    return {
        "ok": True,
        "mode": "garminconnect_cn" if is_cn else "garminconnect_global",
        "activities_fetched": acts_fetched,
        "activities_added": acts_added,
        "wellness_days_fetched": days_fetched,
        "wellness_days_cached": days_skipped,
    }


# ============================================================================
# Long-Term Athlete Baseline & Monthly Rollup Builder
# ============================================================================
def build_baseline_summary(
    daily_list: List[Dict[str, Any]],
    activities: List[Dict[str, Any]],
    sources_meta: Dict[str, Any],
) -> Dict[str, Any]:
    today_d = date.today()

    def window_stats(days_back: int) -> Dict[str, Any]:
        cutoff = (today_d - timedelta(days=days_back - 1)).isoformat()
        w_rows = [r for r in daily_list if (r.get("date") or "") >= cutoff]
        a_rows = [a for a in activities if (a.get("date") or "") >= cutoff]
        rhrs = [r["rhr"] for r in w_rows if r.get("rhr") is not None]
        hrvs = [r["hrv"] for r in w_rows if r.get("hrv") is not None]
        sleeps = [r["sleep_h"] for r in w_rows if r.get("sleep_h") is not None]
        steps = [r["steps"] for r in w_rows if r.get("steps") is not None]
        bbs = [r["body_battery_high"] for r in w_rows if r.get("body_battery_high") is not None]
        ctls = [r["ctl"] for r in w_rows if r.get("ctl") is not None]
        weights = [r["weight_kg"] for r in w_rows if r.get("weight_kg") is not None]

        by_sport: Dict[str, Dict[str, Any]] = {}
        tot_load = 0.0
        tot_min = 0.0
        tot_kcal = 0.0
        for a in a_rows:
            sp = str(a.get("type") or "Other")
            st = by_sport.setdefault(sp, {"count": 0, "minutes": 0.0, "distance_m": 0, "load": 0.0})
            st["count"] += 1
            st["minutes"] = round(st["minutes"] + float(a.get("moving_min") or 0), 1)
            st["distance_m"] += int(a.get("distance_m") or 0)
            st["load"] = round(st["load"] + float(a.get("load") or 0), 1)
            tot_load += float(a.get("load") or 0)
            tot_min += float(a.get("moving_min") or 0)
            tot_kcal += float(a.get("calories") or 0)

        return {
            "days": days_back,
            "wellness_days": len(w_rows),
            "activities_count": len(a_rows),
            "total_hours": round(tot_min / 60.0, 1),
            "total_load": round(tot_load, 1),
            "total_workout_kcal": int(round(tot_kcal)),
            "by_sport": by_sport,
            "rhr": {"median": _percentile(rhrs, 50), "p10": _percentile(rhrs, 10), "p90": _percentile(rhrs, 90)},
            "hrv": {"median": _percentile(hrvs, 50), "p25": _percentile(hrvs, 25), "p75": _percentile(hrvs, 75)},
            "sleep_h": {"avg": sw._avg(sleeps), "median": _percentile(sleeps, 50)},
            "steps": {"avg": int(round(sw._avg(steps))) if sw._avg(steps) is not None else None},
            "body_battery_high_avg": sw._avg(bbs),
            "ctl": {"latest": ctls[-1] if ctls else None, "peak": max(ctls) if ctls else None, "avg": sw._avg(ctls)},
            "weight_kg": {"first": weights[0] if weights else None, "latest": weights[-1] if weights else None, "min": min(weights) if weights else None, "max": max(weights) if weights else None},
        }

    # Monthly rollups (newest 24 months)
    months: Dict[str, Dict[str, Any]] = {}
    for r in daily_list:
        ym = str(r.get("date") or "")[:7]
        if len(ym) != 7:
            continue
        m = months.setdefault(ym, {"month": ym, "rhrs": [], "hrvs": [], "sleeps": [], "steps": [], "weights": [], "ctls": [], "acts": 0, "hours": 0.0, "load": 0.0, "kcal": 0.0, "rowing_m": 0})
        if r.get("rhr") is not None:
            m["rhrs"].append(r["rhr"])
        if r.get("hrv") is not None:
            m["hrvs"].append(r["hrv"])
        if r.get("sleep_h") is not None:
            m["sleeps"].append(r["sleep_h"])
        if r.get("steps") is not None:
            m["steps"].append(r["steps"])
        if r.get("weight_kg") is not None:
            m["weights"].append(r["weight_kg"])
        if r.get("ctl") is not None:
            m["ctls"].append(r["ctl"])

    for a in activities:
        ym = str(a.get("date") or "")[:7]
        if len(ym) != 7:
            continue
        m = months.setdefault(ym, {"month": ym, "rhrs": [], "hrvs": [], "sleeps": [], "steps": [], "weights": [], "ctls": [], "acts": 0, "hours": 0.0, "load": 0.0, "kcal": 0.0, "rowing_m": 0})
        m["acts"] += 1
        m["hours"] += float(a.get("moving_min") or 0) / 60.0
        m["load"] += float(a.get("load") or 0)
        m["kcal"] += float(a.get("calories") or 0)
        if "row" in str(a.get("type") or "").lower():
            m["rowing_m"] += int(a.get("distance_m") or 0)

    monthly_rollups = []
    for ym in sorted(months.keys(), reverse=True)[:24]:
        m = months[ym]
        monthly_rollups.append({
            "month": ym,
            "workouts": m["acts"],
            "hours": round(m["hours"], 1),
            "load": round(m["load"], 1),
            "workout_kcal": int(round(m["kcal"])),
            "rowing_m": m["rowing_m"],
            "ctl_end": m["ctls"][-1] if m["ctls"] else None,
            "avg_rhr": sw._avg(m["rhrs"]),
            "avg_hrv": sw._avg(m["hrvs"]),
            "avg_sleep_h": sw._avg(m["sleeps"]),
            "avg_steps": int(round(sw._avg(m["steps"]))) if sw._avg(m["steps"]) is not None else None,
            "avg_weight_kg": sw._avg(m["weights"]),
        })

    # Rowing-specific historical summary
    row_acts = [a for a in activities if "row" in str(a.get("type") or "").lower()]
    row_ef = [
        round(float(a["avg_watts"]) / float(a["avg_hr"]), 2)
        for a in row_acts
        if a.get("avg_watts") and a.get("avg_hr") and float(a["avg_hr"]) > 60
    ]

    first_d = min(
        [r["date"] for r in daily_list if r.get("date")] + [a["date"] for a in activities if a.get("date")],
        default=today_d.isoformat(),
    )
    last_d = max(
        [r["date"] for r in daily_list if r.get("date")] + [a["date"] for a in activities if a.get("date")],
        default=today_d.isoformat(),
    )

    return {
        "schema_version": "1.0",
        "generated_at": datetime.now().astimezone().isoformat(timespec="seconds"),
        "span": {
            "first_date": first_d,
            "last_date": last_d,
            "total_wellness_days": len(daily_list),
            "total_activities": len(activities),
        },
        "sources": sources_meta,
        "windows": {
            "d30": window_stats(30),
            "d90": window_stats(90),
            "d365": window_stats(365),
        },
        "rowing_history": {
            "sessions": len(row_acts),
            "total_distance_m": sum(int(a.get("distance_m") or 0) for a in row_acts),
            "longest_m": max((int(a.get("distance_m") or 0) for a in row_acts), default=0),
            "best_avg_watts": max((float(a["avg_watts"]) for a in row_acts if a.get("avg_watts")), default=None),
            "median_w_per_hr": _percentile(row_ef, 50),
            "p75_w_per_hr": _percentile(row_ef, 75),
        },
        "monthly_rollups": monthly_rollups,
    }


def print_baseline_summary(baseline_path: Path, explicit: bool = False) -> int:
    """Print cached multi-year wellness baseline (d30/d90/d365) offline without network/secrets."""
    candidates: List[Path] = [baseline_path]
    if not explicit:
        candidates.insert(0, Path(r"G:\我的云端硬盘\中转\划船机\wellness\wellness_baseline.json"))

    chosen: Optional[Path] = None
    best_ts = ""
    data: Optional[Dict[str, Any]] = None
    for p in candidates:
        if not p.is_file():
            continue
        try:
            obj = json.loads(p.read_text(encoding="utf-8-sig"))
        except Exception:
            continue
        if not isinstance(obj, dict):
            continue
        ts = str(obj.get("generated_at") or "")
        if chosen is None or ts > best_ts:
            chosen = p
            best_ts = ts
            data = obj

    if chosen is None or data is None:
        print(f"[ERR] No cached wellness_baseline.json found (checked: {', '.join(str(x) for x in candidates)})")
        return 1

    span = data.get("span") or {}
    s_start = span.get("first_date") or span.get("start") or "?"
    s_end = span.get("last_date") or span.get("end") or "?"
    extra_span = ""
    if span.get("total_wellness_days") or span.get("total_activities"):
        extra_span = f" ({span.get('total_wellness_days', '?')}d wellness, {span.get('total_activities', '?')} acts)"
    print(f"[baseline] Source: {chosen}")
    print(f"  Generated : {data.get('generated_at') or 'unknown'} | Span: {s_start} .. {s_end}{extra_span}")
    windows = data.get("windows") or {}
    print(f"  {'WIN':<5} {'HOURS':>6} {'ACTS':>5} {'RHR':>5} {'HRV':>5} {'SLEEP':>6} {'BB_HI':>6} {'STEPS':>7} {'CTL_PK':>7} {'WEIGHT':>13}")
    for key in ("d30", "d90", "d365"):
        w = windows.get(key)
        if not isinstance(w, dict):
            continue
        rhr_d = w.get("rhr")
        hrv_d = w.get("hrv")
        slp_d = w.get("sleep_h")
        stp_d = w.get("steps")
        ctl_d = w.get("ctl")
        wt_d = w.get("weight_kg")
        rhr = rhr_d.get("median") if isinstance(rhr_d, dict) else rhr_d
        hrv = hrv_d.get("median") if isinstance(hrv_d, dict) else hrv_d
        slp = (slp_d.get("avg") if slp_d.get("avg") is not None else slp_d.get("mean")) if isinstance(slp_d, dict) else slp_d
        stp = (stp_d.get("avg") if stp_d.get("avg") is not None else stp_d.get("mean")) if isinstance(stp_d, dict) else stp_d
        ctl_pk = (ctl_d.get("peak") if ctl_d.get("peak") is not None else ctl_d.get("max")) if isinstance(ctl_d, dict) else ctl_d
        if isinstance(wt_d, dict) and wt_d.get("first") is not None and wt_d.get("latest") is not None:
            wt_s = f"{wt_d['first']}->{wt_d['latest']}"
        elif isinstance(wt_d, dict) and wt_d.get("latest") is not None:
            wt_s = str(wt_d["latest"])
        else:
            wt_s = "-"
        bb = w.get("body_battery_high_avg")
        print(
            f"  {key:<5} {str(w.get('total_hours', '-')):>6} {str(w.get('activities_count', '-')):>5} "
            f"{str(rhr if rhr is not None else '-'):>5} {str(hrv if hrv is not None else '-'):>5} "
            f"{str(slp if slp is not None else '-'):>6} {str(bb if bb is not None else '-'):>6} "
            f"{str(round(stp) if isinstance(stp, (int, float)) else (stp if stp is not None else '-')):>7} "
            f"{str(ctl_pk if ctl_pk is not None else '-'):>7} {wt_s:>13}"
        )
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Initialize & backfill multi-year Intervals.icu + Garmin history for PF550_Z Coach")
    ap.add_argument("--years", type=int, default=3, help="How many years back to backfill (default: 3, max: 10)")
    ap.add_argument("--chunk-days", type=int, default=180, help="Intervals.icu window size in days (default: 180)")
    ap.add_argument("--garmin-wellness-days", type=int, default=90, help="Garmin per-day rich wellness backfill days (default: 90, resumable)")
    ap.add_argument("--delay", type=float, default=0.25, help="Polite delay between Garmin per-day requests in seconds (default: 0.25)")
    ap.add_argument("--source", choices=["all", "intervals", "garmin"], default="all", help="Which source(s) to backfill")
    ap.add_argument("--secrets", default=str(sw.DEFAULT_SECRETS), help="Path to local secrets JSON")
    ap.add_argument("--history-out", default=str(DEFAULT_HISTORY), help="Full history JSON path")
    ap.add_argument("--baseline-out", default=str(DEFAULT_BASELINE), help="Compact baseline JSON path")
    ap.add_argument("--context-out", default=str(DEFAULT_CONTEXT), help="Latest 14d context JSON path")
    ap.add_argument("--summary", action="store_true", help="Print cached d30/d90/d365 baseline summary offline and exit")
    args = ap.parse_args()

    if args.summary:
        explicit = Path(args.baseline_out).resolve() != Path(DEFAULT_BASELINE).resolve()
        return print_baseline_summary(Path(args.baseline_out), explicit=explicit)

    years = max(1, min(10, args.years))
    hist_path = Path(args.history_out)
    base_path = Path(args.baseline_out)
    ctx_path = Path(args.context_out)
    secrets = sw.load_secrets(Path(args.secrets))

    daily_map, act_map = _load_existing_history(hist_path)
    sources_meta: Dict[str, Any] = {
        "intervals": {"ok": False, "reason": "skipped"},
        "garmin": {"ok": False, "reason": "skipped"},
    }

    def save_checkpoint() -> None:
        daily_sorted = [daily_map[d] for d in sorted(daily_map.keys())]
        acts_sorted = sorted(act_map.values(), key=lambda a: (a.get("start_local") or a.get("date") or ""), reverse=True)
        hist_path.parent.mkdir(parents=True, exist_ok=True)
        hist_path.write_text(
            json.dumps({
                "schema_version": "1.0",
                "updated_at": datetime.now().astimezone().isoformat(timespec="seconds"),
                "sources": sources_meta,
                "daily_wellness": daily_sorted,
                "activities": acts_sorted,
            }, ensure_ascii=False, indent=2),
            encoding="utf-8",
        )

    if args.source in ("all", "intervals"):
        sources_meta["intervals"] = backfill_intervals(secrets["intervals"], years, max(30, args.chunk_days), daily_map, act_map)
        save_checkpoint()

    if args.source in ("all", "garmin"):
        sources_meta["garmin"] = backfill_garmin(
            secrets["garmin"],
            years,
            max(0, min(730, args.garmin_wellness_days)),
            max(0.05, args.delay),
            daily_map,
            act_map,
            save_checkpoint_fn=save_checkpoint,
        )
        save_checkpoint()

    daily_sorted = [daily_map[d] for d in sorted(daily_map.keys())]
    acts_sorted = sorted(act_map.values(), key=lambda a: (a.get("start_local") or a.get("date") or ""), reverse=True)

    baseline = build_baseline_summary(daily_sorted, acts_sorted, sources_meta)
    base_path.parent.mkdir(parents=True, exist_ok=True)
    base_path.write_text(json.dumps(baseline, ensure_ascii=False, indent=2), encoding="utf-8")

    # Also refresh 14-day rolling wellness_context.json directly from merged history
    newest = date.today().isoformat()
    oldest_14 = (date.today() - timedelta(days=13)).isoformat()
    d14 = {r["date"]: r for r in daily_sorted if (r.get("date") or "") >= oldest_14}
    a14 = [a for a in acts_sorted if (a.get("date") or "") >= oldest_14]
    ctx14 = sw.merge_and_summarize(14, oldest_14, newest, sources_meta["intervals"], d14, a14, sources_meta["garmin"], {}, [])
    ctx_path.write_text(json.dumps(ctx14, ensure_ascii=False, indent=2), encoding="utf-8")

    sp = baseline["span"]
    w90 = baseline["windows"]["d90"]
    print(f"\n[OK] Backfill complete: {sp['first_date']} .. {sp['last_date']} ({sp['total_wellness_days']}d wellness, {sp['total_activities']} activities)")
    print(f"  Full History : {hist_path}")
    print(f"  Baseline     : {base_path}")
    print(f"  14d Context  : {ctx_path}")
    print(
        f"  90d Baseline : workouts={w90['activities_count']} ({w90['total_hours']}h) | "
        f"RHR med={w90['rhr']['median']} | HRV med={w90['hrv']['median']} | "
        f"Sleep avg={w90['sleep_h']['avg']}h | Steps avg={w90['steps']['avg']} | Peak CTL={w90['ctl']['peak']}"
    )
    if not (sources_meta["intervals"].get("ok") or sources_meta["garmin"].get("ok")):
        print("[WARN] Neither source succeeded. Fill tools/.secrets.local.json and re-run.")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
