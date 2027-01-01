#!/usr/bin/env python3
"""
PF550_Z Multi-Source Training & Recovery Sync (Intervals.icu + Garmin)
----------------------------------------------------------------------
Fetches the past N days of cross-sport activities, training load (CTL/ATL/TSB),
and daily recovery wellness (sleep, HRV, RHR, Body Battery, stress, steps) into
a local gitignored JSON snapshot (`logs/wellness_context.json`) for holistic
AI Rowing Coach & fat-loss analysis.

Security invariants:
  - Reads credentials ONLY from gitignored `tools/.secrets.local.json`
    (or env vars PF550_INTERVALS_API_KEY / PF550_GARMIN_*).
  - NEVER prints, logs, or writes API keys, passwords, emails, or tokens.

Usage:
  python tools/sync_wellness.py [--days 14] [--source all|intervals|garmin]
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import sys
import urllib.error
import urllib.parse
import urllib.request
from datetime import date, datetime, timedelta
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple


REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_SECRETS = REPO_ROOT / "tools" / ".secrets.local.json"
DEFAULT_OUT = REPO_ROOT / "logs" / "wellness_context.json"


def _avg(vals: List[float]) -> Optional[float]:
    clean = [float(v) for v in vals if v is not None]
    return round(sum(clean) / len(clean), 2) if clean else None


def _num(val: Any) -> Optional[float]:
    if val is None or isinstance(val, bool):
        return None
    try:
        return float(val)
    except (TypeError, ValueError):
        return None


def load_secrets(secrets_path: Path) -> Dict[str, Any]:
    data: Dict[str, Any] = {"intervals": {}, "garmin": {}}
    if secrets_path.exists():
        try:
            loaded = json.loads(secrets_path.read_text(encoding="utf-8"))
            if isinstance(loaded, dict):
                data["intervals"] = dict(loaded.get("intervals") or {})
                data["garmin"] = dict(loaded.get("garmin") or {})
        except Exception as exc:
            print(f"[WARN] Failed to parse {secrets_path.name}: {exc}", file=sys.stderr)

    # Environment variable overrides (optional)
    if os.environ.get("PF550_INTERVALS_API_KEY"):
        data["intervals"]["api_key"] = os.environ["PF550_INTERVALS_API_KEY"]
    if os.environ.get("PF550_INTERVALS_ATHLETE_ID"):
        data["intervals"]["athlete_id"] = os.environ["PF550_INTERVALS_ATHLETE_ID"]
    if os.environ.get("PF550_GARMIN_EMAIL"):
        data["garmin"]["email"] = os.environ["PF550_GARMIN_EMAIL"]
    if os.environ.get("PF550_GARMIN_PASSWORD"):
        data["garmin"]["password"] = os.environ["PF550_GARMIN_PASSWORD"]
    if os.environ.get("PF550_GARMIN_API_KEY"):
        data["garmin"]["api_key"] = os.environ["PF550_GARMIN_API_KEY"]
    if os.environ.get("PF550_GARMIN_BASE_URL"):
        data["garmin"]["base_url"] = os.environ["PF550_GARMIN_BASE_URL"]
    return data


def _http_get_json(url: str, headers: Dict[str, str], timeout: int = 20) -> Any:
    req = urllib.request.Request(url, headers=headers, method="GET")
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8", errors="replace"))


# ============================================================================
# Source 1: Intervals.icu REST API v1 (pure stdlib)
# ============================================================================
def fetch_intervals(cfg: Dict[str, Any], oldest: str, newest: str) -> Tuple[Dict[str, Any], Dict[str, Dict[str, Any]], List[Dict[str, Any]]]:
    api_key = str(cfg.get("api_key") or "").strip()
    athlete_id = str(cfg.get("athlete_id") or "0").strip() or "0"
    if not api_key:
        return {"ok": False, "reason": "unconfigured (intervals.api_key is empty)"}, {}, []

    token = base64.b64encode(f"API_KEY:{api_key}".encode("utf-8")).decode("ascii")
    headers = {
        "Authorization": f"Basic {token}",
        "Accept": "application/json",
        "User-Agent": "PF550_Z-Coach/1.0",
    }
    base = f"https://intervals.icu/api/v1/athlete/{urllib.parse.quote(athlete_id, safe='')}"

    daily: Dict[str, Dict[str, Any]] = {}
    activities: List[Dict[str, Any]] = []
    meta: Dict[str, Any] = {"ok": False, "wellness_days": 0, "activities_count": 0}

    try:
        # 1. Wellness (CTL/ATL/RampRate + synced Garmin RHR/HRV/Sleep/Steps/Weight)
        w_url = f"{base}/wellness?oldest={oldest}&newest={newest}"
        w_rows = _http_get_json(w_url, headers)
        if isinstance(w_rows, list):
            for row in w_rows:
                day = str(row.get("id") or "")[:10]
                if not day:
                    continue
                ctl = _num(row.get("ctl"))
                atl = _num(row.get("atl"))
                sleep_s = _num(row.get("sleepSecs"))
                daily[day] = {
                    "date": day,
                    "ctl": round(ctl, 1) if ctl is not None else None,
                    "atl": round(atl, 1) if atl is not None else None,
                    "tsb": round(ctl - atl, 1) if (ctl is not None and atl is not None) else None,
                    "ramp_rate": round(_num(row.get("rampRate")), 2) if _num(row.get("rampRate")) is not None else None,
                    "rhr": _num(row.get("restingHR")),
                    "hrv": _num(row.get("hrv")),
                    "hrv_sdnn": _num(row.get("hrvSDNN")),
                    "sleep_h": round(sleep_s / 3600.0, 2) if sleep_s is not None and sleep_s > 0 else None,
                    "sleep_score": _num(row.get("sleepScore")),
                    "steps": int(row["steps"]) if _num(row.get("steps")) is not None else None,
                    "weight_kg": round(_num(row.get("weight")), 2) if _num(row.get("weight")) is not None else None,
                    "fatigue_subj": _num(row.get("fatigue")),
                    "soreness_subj": _num(row.get("soreness")),
                    "stress_subj": _num(row.get("stress")),
                    "kcal_consumed": _num(row.get("kcalConsumed")),
                }
            meta["wellness_days"] = len(daily)

        # 2. All activities (Rowing, Running, Cycling, Strength, Walk, etc.)
        a_url = f"{base}/activities?oldest={oldest}&newest={newest}"
        a_rows = _http_get_json(a_url, headers)
        if isinstance(a_rows, list):
            for a in a_rows:
                day = str(a.get("start_date_local") or a.get("start_date") or "")[:10]
                if not day:
                    continue
                m_sec = _num(a.get("moving_time")) or _num(a.get("elapsed_time")) or 0
                dist = _num(a.get("distance")) or 0
                activities.append({
                    "id": str(a.get("id") or ""),
                    "source": "intervals.icu",
                    "date": day,
                    "start_local": str(a.get("start_date_local") or ""),
                    "start_utc": str(a.get("start_date") or ""),
                    "type": str(a.get("type") or "Unknown"),
                    "name": str(a.get("name") or ""),
                    "moving_min": round(m_sec / 60.0, 1),
                    "distance_m": int(round(dist)),
                    "avg_hr": _num(a.get("average_heartrate")),
                    "max_hr": _num(a.get("max_heartrate")),
                    "avg_watts": _num(a.get("icu_average_watts")) or _num(a.get("average_watts")),
                    "load": _num(a.get("icu_training_load")),
                    "intensity_pct": _num(a.get("icu_intensity")),
                    "decoupling_pct": round(_num(a.get("decoupling")), 2) if _num(a.get("decoupling")) is not None else None,
                    "calories": _num(a.get("calories")),
                    "hr_zone_secs": a.get("icu_hr_zone_times") if isinstance(a.get("icu_hr_zone_times"), list) else None,
                })
            meta["activities_count"] = len(activities)

        meta["ok"] = True
        return meta, daily, activities
    except urllib.error.HTTPError as exc:
        meta["reason"] = f"HTTP {exc.code} (check intervals.api_key / athlete_id)"
        return meta, daily, activities
    except Exception as exc:
        meta["reason"] = f"network/parse error: {type(exc).__name__}"
        return meta, daily, activities


# ============================================================================
# Source 2: Garmin Official Personal API (24h JWT exchange, pure stdlib)
#           + optional garminconnect fallback
# ============================================================================
def _garmin_personal_base(cfg: Dict[str, Any]) -> str:
    custom = str(cfg.get("base_url") or "").strip().rstrip("/")
    if custom:
        return custom
    return "https://personal.connectapi.garmin.cn" if cfg.get("is_cn") else "https://personal.connectapi.garmin.com"


def garmin_personal_exchange_token(api_key: str, base_url: str) -> str:
    req = urllib.request.Request(
        f"{base_url}/personalapitoken-service/personal-api/personal-api-key/token",
        method="POST",
        data=b"",
        headers={
            "Authorization": f"ApiKey {api_key}",
            "Accept": "*/*",
            "User-Agent": "PF550_Z-Coach/1.0",
        },
    )
    with urllib.request.urlopen(req, timeout=20) as resp:
        body = resp.read().decode("utf-8", errors="replace").strip()
    if body.startswith("{"):
        obj = json.loads(body)
        return str(obj.get("token") or obj.get("access_token") or obj.get("jwt") or obj.get("accessToken") or "").strip()
    return body.strip('"')


def _parse_garmin_v2_daily(item: Dict[str, Any]) -> Dict[str, Any]:
    day = str(item.get("calendarDate") or "")[:10]
    if not day:
        return {}
    rec: Dict[str, Any] = {"date": day}
    mv = item.get("movement") or {}
    steps_obj = mv.get("steps") if isinstance(mv, dict) else None
    if isinstance(steps_obj, dict) and _num(steps_obj.get("value")) is not None:
        rec["steps"] = int(steps_obj["value"])
    cal = item.get("calories") or {}
    if isinstance(cal, dict):
        if _num(cal.get("burnedActive")) is not None:
            rec["active_kcal"] = _num(cal.get("burnedActive"))
        if _num(cal.get("burnedTotal")) is not None:
            rec["total_kcal"] = _num(cal.get("burnedTotal"))
    hr = item.get("heartRate") or {}
    if isinstance(hr, dict) and _num(hr.get("restingValue")) is not None:
        rec["rhr"] = _num(hr.get("restingValue"))
    im = item.get("intensityMinutes") or {}
    if isinstance(im, dict):
        mod_m = _num(im.get("moderate")) or 0
        vig_m = _num(im.get("vigorous")) or 0
        if mod_m or vig_m:
            rec["intensity_min"] = int(mod_m + 2 * vig_m)
    st = item.get("stress") or {}
    if isinstance(st, dict) and _num(st.get("avgLevel")) is not None and _num(st.get("avgLevel")) >= 0:
        rec["stress_avg"] = _num(st.get("avgLevel"))
    bb = item.get("bodyBattery") or {}
    if isinstance(bb, dict):
        if _num(bb.get("maxValue")) is not None:
            rec["body_battery_high"] = _num(bb.get("maxValue"))
        if _num(bb.get("minValue")) is not None:
            rec["body_battery_low"] = _num(bb.get("minValue"))
        if _num(bb.get("chargedValue")) is not None:
            rec["body_battery_charged"] = _num(bb.get("chargedValue"))
        if _num(bb.get("drainedValue")) is not None:
            rec["body_battery_drained"] = _num(bb.get("drainedValue"))
        if _num(bb.get("latestValue")) is not None:
            rec["body_battery_latest"] = _num(bb.get("latestValue"))
    return rec


def _extract_garmin_sleep_fields(sleep_obj: Dict[str, Any]) -> Dict[str, Any]:
    dto = sleep_obj.get("dailySleepDTO") if isinstance(sleep_obj, dict) and isinstance(sleep_obj.get("dailySleepDTO"), dict) else sleep_obj
    if not isinstance(dto, dict):
        return {}
    out: Dict[str, Any] = {}
    tot_s = _num(dto.get("sleepTimeSeconds"))
    deep_s = _num(dto.get("deepSleepSeconds"))
    light_s = _num(dto.get("lightSleepSeconds"))
    rem_s = _num(dto.get("remSleepSeconds"))
    nap_s = _num(dto.get("napTimeSeconds"))
    if nap_s is None and isinstance(sleep_obj, dict):
        nap_s = _num(sleep_obj.get("napTimeSeconds"))
    if tot_s and tot_s > 0:
        out["sleep_h"] = round(tot_s / 3600.0, 2)
    if deep_s is not None:
        out["sleep_deep_h"] = round(deep_s / 3600.0, 2)
    if light_s is not None:
        out["sleep_light_h"] = round(light_s / 3600.0, 2)
    if rem_s is not None:
        out["sleep_rem_h"] = round(rem_s / 3600.0, 2)
    if nap_s is not None and nap_s > 0:
        out["nap_h"] = round(nap_s / 3600.0, 2)
    scores = dto.get("sleepScores")
    if isinstance(scores, dict):
        overall = scores.get("overall")
        if isinstance(overall, dict) and _num(overall.get("value")) is not None:
            out["sleep_score"] = _num(overall.get("value"))
    avg_hrv = _num(sleep_obj.get("avgOvernightHrv"))
    if avg_hrv is not None:
        out["hrv"] = avg_hrv
    return out


def _normalize_garmin_activity(a: Dict[str, Any], source: str = "garmin_personal_api") -> Dict[str, Any]:
    at = a.get("activityType")
    tkey = at.get("typeKey") if isinstance(at, dict) else str(at or a.get("type") or "Unknown")
    return {
        "id": str(a.get("activityId") or a.get("id") or ""),
        "source": source,
        "date": str(a.get("startTimeLocal") or a.get("date") or "")[:10],
        "start_local": str(a.get("startTimeLocal") or ""),
        "start_utc": (str(a.get("startTimeGMT")).replace(" ", "T").rstrip("Z") + "Z") if a.get("startTimeGMT") else "",
        "type": str(tkey),
        "name": str(a.get("activityName") or a.get("name") or ""),
        "moving_min": round((_num(a.get("movingDuration")) or _num(a.get("duration")) or 0) / 60.0, 1),
        "distance_m": int(round(_num(a.get("distance")) or 0)),
        "avg_hr": _num(a.get("averageHR") or a.get("avg_hr")),
        "max_hr": _num(a.get("maxHR") or a.get("max_hr")),
        "avg_watts": _num(a.get("avgPower")),
        "load": _num(a.get("activityTrainingLoad")),
        "calories": _num(a.get("calories")),
    }


def fetch_garmin_personal_range(
    jwt: str,
    base_url: str,
    oldest: str,
    newest: str,
    fetch_sleep_days: int = 14,
    fetch_activities: bool = True,
) -> Tuple[Dict[str, Dict[str, Any]], List[Dict[str, Any]]]:
    headers = {
        "Authorization": f"Bearer {jwt}",
        "Accept": "application/json",
        "User-Agent": "PF550_Z-Coach/1.0",
    }
    daily: Dict[str, Dict[str, Any]] = {}
    acts: List[Dict[str, Any]] = []

    # 1. Range Daily Summaries (Body Battery + Stress + RHR + Steps + Active kcal + Intensity min)
    try:
        ds = _http_get_json(f"{base_url}/usersummary-service/v2/dailysummaries?startDate={oldest}&endDate={newest}", headers)
        items = ds.get("data", []) if isinstance(ds, dict) else (ds if isinstance(ds, list) else [])
        for it in items:
            parsed = _parse_garmin_v2_daily(it)
            if parsed.get("date"):
                daily[parsed["date"]] = parsed
    except Exception:
        pass

    # 2. Range HRV Summaries (lastNightAvg, weeklyAvg, status, baseline)
    try:
        hrv_obj = _http_get_json(f"{base_url}/hrv-service/hrv/daily/{oldest}/{newest}", headers)
        hs = hrv_obj.get("hrvSummaries", []) if isinstance(hrv_obj, dict) else []
        for h in hs:
            day = str(h.get("calendarDate") or "")[:10]
            if not day:
                continue
            row = daily.setdefault(day, {"date": day})
            if _num(h.get("lastNightAvg")) is not None:
                row["hrv"] = _num(h.get("lastNightAvg"))
            if _num(h.get("weeklyAvg")) is not None:
                row["hrv_weekly_avg"] = _num(h.get("weeklyAvg"))
            if h.get("status"):
                row["hrv_status"] = str(h.get("status"))
            bl = h.get("baseline")
            if isinstance(bl, dict) and _num(bl.get("balancedLow")) is not None and _num(bl.get("balancedUpper")) is not None:
                row["hrv_balanced_range"] = [int(bl["balancedLow"]), int(bl["balancedUpper"])]
    except Exception:
        pass

    # 3. Daily Sleep Stages (deep / light / REM / score)
    if fetch_sleep_days > 0:
        end_d = date.fromisoformat(newest)
        start_d = date.fromisoformat(oldest)
        n_days = min(fetch_sleep_days, (end_d - start_d).days + 1)
        for offset in range(n_days):
            d_str = (end_d - timedelta(days=offset)).isoformat()
            try:
                sl = _http_get_json(f"{base_url}/sleep-service/sleep/dailySleep?date={d_str}", headers)
                sf = _extract_garmin_sleep_fields(sl)
                if sf:
                    daily.setdefault(d_str, {"date": d_str}).update(sf)
            except Exception:
                pass

    # 4. Recent activities (when requested)
    if fetch_activities:
        try:
            a_rows = _http_get_json(f"{base_url}/activitylist-service/activities/search/activities?start=0&limit=50", headers)
            if isinstance(a_rows, list):
                for a in a_rows:
                    norm = _normalize_garmin_activity(a)
                    if norm["date"] and oldest <= norm["date"] <= newest:
                        acts.append(norm)
        except Exception:
            pass

    return daily, acts


def fetch_garmin(cfg: Dict[str, Any], days: int, oldest: str, newest: str) -> Tuple[Dict[str, Any], Dict[str, Dict[str, Any]], List[Dict[str, Any]]]:
    email = str(cfg.get("email") or "").strip()
    password = str(cfg.get("password") or "").strip()
    is_cn = bool(cfg.get("is_cn", False))
    token_dir = Path(cfg.get("token_dir") or (REPO_ROOT / "tools" / ".garth_tokens"))
    if not token_dir.is_absolute():
        token_dir = REPO_ROOT / token_dir
    api_key = str(cfg.get("api_key") or "").strip()

    # Primary Mode: Official Garmin Connect Personal API Key (24h JWT exchange, zero third-party deps)
    if api_key:
        base_url = _garmin_personal_base(cfg)
        try:
            jwt = garmin_personal_exchange_token(api_key, base_url)
            if not jwt:
                return {"ok": False, "mode": "garmin_personal_api", "reason": "empty JWT from token exchange"}, {}, []
            daily, acts = fetch_garmin_personal_range(jwt, base_url, oldest, newest, fetch_sleep_days=min(days, 14), fetch_activities=True)
            return {
                "ok": True,
                "mode": "garmin_personal_api_cn" if is_cn else "garmin_personal_api",
                "wellness_days": len(daily),
                "activities_count": len(acts),
            }, daily, acts
        except urllib.error.HTTPError as exc:
            return {"ok": False, "mode": "garmin_personal_api", "reason": f"HTTP {exc.code} (check garmin.api_key / is_cn)"}, {}, []
        except Exception as exc:
            return {"ok": False, "mode": "garmin_personal_api", "reason": f"request error: {type(exc).__name__}"}, {}, []

    # Mode A: Direct Garmin Connect via optional garminconnect/garth
    has_tokens = token_dir.exists() and any(token_dir.iterdir())
    if email and password or has_tokens:
        try:
            from garminconnect import Garmin  # type: ignore
        except ImportError:
            return {
                "ok": False,
                "mode": "garminconnect",
                "reason": "optional package missing -> run: .\\tools\\.venv\\Scripts\\pip.exe install garminconnect",
            }, {}, []

        daily = {}
        acts = []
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

            end_d = date.fromisoformat(newest)
            fetch_days = min(days, 14)
            for offset in range(fetch_days):
                d_str = (end_d - timedelta(days=offset)).isoformat()
                rec: Dict[str, Any] = {"date": d_str}
                try:
                    st = client.get_stats(d_str) or {}
                    if isinstance(st, dict):
                        rec["steps"] = int(st["totalSteps"]) if _num(st.get("totalSteps")) is not None else None
                        rec["rhr"] = _num(st.get("restingHeartRate"))
                        rec["stress_avg"] = _num(st.get("averageStressLevel"))
                        rec["body_battery_high"] = _num(st.get("bodyBatteryHighestValue"))
                        rec["body_battery_low"] = _num(st.get("bodyBatteryLowestValue"))
                        rec["body_battery_charged"] = _num(st.get("bodyBatteryChargedValue"))
                        rec["body_battery_drained"] = _num(st.get("bodyBatteryDrainedValue"))
                        rec["active_kcal"] = _num(st.get("activeKilocalories"))
                        mod_m = _num(st.get("moderateIntensityMinutes")) or 0
                        vig_m = _num(st.get("vigorousIntensityMinutes")) or 0
                        if mod_m or vig_m:
                            rec["intensity_min"] = int(mod_m + 2 * vig_m)
                except Exception:
                    pass

                try:
                    sl = client.get_sleep_data(d_str) or {}
                    rec.update(_extract_garmin_sleep_fields(sl))
                except Exception:
                    pass

                try:
                    hrv_d = client.get_hrv_data(d_str) or {}
                    hrv_sum = hrv_d.get("hrvSummary") if isinstance(hrv_d, dict) else None
                    if isinstance(hrv_sum, dict):
                        if _num(hrv_sum.get("lastNightAvg")) is not None:
                            rec["hrv"] = _num(hrv_sum.get("lastNightAvg"))
                        if _num(hrv_sum.get("weeklyAvg")) is not None:
                            rec["hrv_weekly_avg"] = _num(hrv_sum.get("weeklyAvg"))
                        if hrv_sum.get("status"):
                            rec["hrv_status"] = str(hrv_sum["status"])
                except Exception:
                    pass

                try:
                    tr = client.get_training_readiness(d_str)
                    if isinstance(tr, list) and tr:
                        tr = tr[0]
                    if isinstance(tr, dict) and _num(tr.get("score")) is not None:
                        rec["training_readiness"] = _num(tr.get("score"))
                        if tr.get("level"):
                            rec["training_readiness_level"] = str(tr["level"])
                except Exception:
                    pass

                daily[d_str] = {k: v for k, v in rec.items() if v is not None}

            try:
                g_acts = client.get_activities_by_date(oldest, newest) or []
                for a in g_acts:
                    at = a.get("activityType")
                    tkey = at.get("typeKey") if isinstance(at, dict) else str(at or "Unknown")
                    acts.append({
                        "id": str(a.get("activityId") or ""),
                        "source": "garmin_connect",
                        "date": str(a.get("startTimeLocal") or "")[:10],
                        "start_local": str(a.get("startTimeLocal") or ""),
                        "start_utc": (str(a.get("startTimeGMT")).replace(" ", "T").rstrip("Z") + "Z") if a.get("startTimeGMT") else "",
                        "type": str(tkey),
                        "name": str(a.get("activityName") or ""),
                        "moving_min": round((_num(a.get("duration")) or 0) / 60.0, 1),
                        "distance_m": int(round(_num(a.get("distance")) or 0)),
                        "avg_hr": _num(a.get("averageHR")),
                        "max_hr": _num(a.get("maxHR")),
                        "avg_watts": _num(a.get("avgPower")),
                        "load": _num(a.get("activityTrainingLoad")),
                        "calories": _num(a.get("calories")),
                    })
            except Exception:
                pass

            return {
                "ok": True,
                "mode": "garminconnect_cn" if is_cn else "garminconnect_global",
                "wellness_days": len(daily),
                "activities_count": len(acts),
            }, daily, acts
        except Exception as exc:
            return {"ok": False, "mode": "garminconnect", "reason": f"login/fetch error: {type(exc).__name__}"}, {}, []

    if api_key and not base_url:
        return {
            "ok": False,
            "reason": "garmin.api_key is set without garmin.base_url (fill garmin.base_url for custom/proxy API, or fill email+password for Garmin Connect OAuth)",
        }, {}, []

    return {"ok": False, "reason": "unconfigured (garmin email/password and api_key are empty)"}, {}, []


# ============================================================================
# Fusion & Readiness Summary
# ============================================================================
def merge_and_summarize(
    days: int,
    oldest: str,
    newest: str,
    iv_meta: Dict[str, Any],
    iv_daily: Dict[str, Dict[str, Any]],
    iv_acts: List[Dict[str, Any]],
    gm_meta: Dict[str, Any],
    gm_daily: Dict[str, Dict[str, Any]],
    gm_acts: List[Dict[str, Any]],
) -> Dict[str, Any]:
    all_dates = sorted(set(iv_daily.keys()) | set(gm_daily.keys()))
    merged_daily: List[Dict[str, Any]] = []
    for d in all_dates:
        row: Dict[str, Any] = {"date": d}
        iv = iv_daily.get(d) or {}
        gm = gm_daily.get(d) or {}
        # Start with Intervals.icu (CTL/ATL/TSB + synced basics), then overlay Garmin rich physiology
        for k, v in iv.items():
            if v is not None:
                row[k] = v
        for k, v in gm.items():
            if v is None:
                continue
            # Prefer Garmin for Body Battery, sleep stages, stress, training readiness, and fill missing RHR/HRV/steps
            if k in ("body_battery_high", "body_battery_low", "body_battery_charged", "body_battery_drained",
                     "body_battery_latest", "sleep_deep_h", "sleep_light_h", "sleep_rem_h", "nap_h", "stress_avg",
                     "hrv_weekly_avg", "hrv_status", "hrv_balanced_range", "training_readiness",
                     "training_readiness_level", "active_kcal", "total_kcal", "intensity_min"):
                row[k] = v
            elif row.get(k) is None:
                row[k] = v
        merged_daily.append(row)

    # Deduplicate activities (prefer Intervals.icu when same date + sport + start time within 5min or duration within 2min)
    def _norm_sport(raw_type: Any) -> str:
        t = str(raw_type or "").lower()
        if any(k in t for k in ("cycl", "bik", "ride", "virtualride")):
            return "cycling"
        if any(k in t for k in ("run", "trail", "treadmill")):
            return "running"
        if "swim" in t:
            return "swimming"
        if "row" in t:
            return "rowing"
        return "other"

    def _parse_utc_epoch(a: Dict[str, Any]) -> Optional[float]:
        u = str(a.get("start_utc") or "").strip()
        if u:
            try:
                return datetime.fromisoformat(u.replace("Z", "+00:00")).timestamp()
            except Exception:
                pass
        return None

    def _parse_local_epoch(a: Dict[str, Any]) -> Optional[float]:
        loc = str(a.get("start_local") or "").strip().replace(" ", "T")
        if len(loc) >= 16:
            try:
                return datetime.strptime(loc[:16], "%Y-%m-%dT%H:%M").timestamp()
            except Exception:
                pass
        return None

    def _is_dup_act(a: Dict[str, Any], b: Dict[str, Any]) -> bool:
        if str(a.get("date") or "") != str(b.get("date") or ""):
            return False
        if _norm_sport(a.get("type")) != _norm_sport(b.get("type")):
            return False
        ua = _parse_utc_epoch(a)
        ub = _parse_utc_epoch(b)
        if ua is not None and ub is not None:
            return abs(ua - ub) <= 5 * 60
        la = _parse_local_epoch(a)
        lb = _parse_local_epoch(b)
        if la is not None and lb is not None:
            return abs(la - lb) <= 5 * 60
        return abs(float(a.get("moving_min") or 0) - float(b.get("moving_min") or 0)) <= 2.0

    merged_acts = list(iv_acts)
    for ga in gm_acts:
        if not any(_is_dup_act(ex, ga) for ex in merged_acts):
            merged_acts.append(ga)
    merged_acts.sort(key=lambda a: (a.get("start_local") or a.get("date") or ""), reverse=True)

    # Compute current readiness snapshot
    latest_with = lambda key: next((r[key] for r in reversed(merged_daily) if r.get(key) is not None), None)
    last7 = merged_daily[-7:]
    cutoff_7d = (date.fromisoformat(newest) - timedelta(days=6)).isoformat()
    acts_7d = [a for a in merged_acts if (a.get("date") or "") >= cutoff_7d]

    by_type: Dict[str, int] = {}
    load_7d = 0.0
    kcal_7d = 0.0
    for a in acts_7d:
        t = a.get("type") or "Other"
        by_type[t] = by_type.get(t, 0) + 1
        load_7d += float(a.get("load") or 0)
        kcal_7d += float(a.get("calories") or 0)

    latest_rhr = latest_with("rhr")
    base_rhr = _avg([r["rhr"] for r in merged_daily if r.get("rhr") is not None])
    rhr_delta = round(latest_rhr - base_rhr, 1) if (latest_rhr is not None and base_rhr is not None) else None

    latest_hrv = latest_with("hrv")
    base_hrv = _avg([r["hrv"] for r in merged_daily if r.get("hrv") is not None])
    hrv_delta_pct = round(((latest_hrv - base_hrv) / base_hrv) * 100.0, 1) if (latest_hrv is not None and base_hrv) else None

    latest_sleep_h = latest_with("sleep_h")
    latest_nap_h = merged_daily[-1].get("nap_h") if merged_daily else None
    latest_sleep_total_h = round(latest_sleep_h + (latest_nap_h or 0.0), 2) if latest_sleep_h is not None else None
    nap_7d_vals = [float(r["nap_h"]) for r in last7 if (r.get("nap_h") or 0) > 0]
    nap_7d_days = len(nap_7d_vals)
    nap_7d_total_h = round(sum(nap_7d_vals), 2)
    avg_sleep_7d = _avg([r["sleep_h"] for r in last7 if r.get("sleep_h") is not None])
    avg_steps_7d = _avg([r["steps"] for r in last7 if r.get("steps") is not None])

    ctl = latest_with("ctl")
    atl = latest_with("atl")
    tsb = latest_with("tsb")
    bb_high = latest_with("body_battery_high")
    bb_low = latest_with("body_battery_low")

    alerts: List[str] = []
    if tsb is not None and tsb <= -15:
        alerts.append(f"短期疲劳偏高 (Form/TSB={tsb:+.1f} <= -15)")
    if rhr_delta is not None and rhr_delta >= 5:
        alerts.append(f"静息心率高于 14 天基线 +{rhr_delta:.1f} bpm ({latest_rhr:.0f} vs {base_rhr:.1f})")
    if hrv_delta_pct is not None and hrv_delta_pct <= -15:
        alerts.append(f"夜间 HRV 较基线下滑 {hrv_delta_pct:.1f}% ({latest_hrv:.0f} vs {base_hrv:.1f})")
    if latest_sleep_h is not None and latest_sleep_h < 6.5:
        if latest_nap_h and latest_nap_h > 0:
            if latest_sleep_h + latest_nap_h < 7.0:
                alerts.append(f"最近一晚睡眠不足 6.5h ({latest_sleep_h:.1f}h，白天小睡 +{latest_nap_h:.1f}h 合计 {latest_sleep_h + latest_nap_h:.1f}h)")
            else:
                alerts.append(f"最近一晚主睡眠不足 6.5h ({latest_sleep_h:.1f}h，白天已小睡补觉 +{latest_nap_h:.1f}h)")
        else:
            alerts.append(f"最近一晚睡眠不足 6.5h ({latest_sleep_h:.1f}h)")
    if bb_high is not None and bb_high < 60:
        alerts.append(f"Body Battery 最高充电仅 {bb_high:.0f} (<60)，未充分恢复")
    if avg_steps_7d is not None and avg_steps_7d < 6000:
        alerts.append(f"近 7 天日均步数仅 {int(round(avg_steps_7d))} 步（减脂期 NEAT 偏低）")

    readiness = {
        "latest_date": merged_daily[-1]["date"] if merged_daily else newest,
        "ctl": ctl,
        "atl": atl,
        "tsb": tsb,
        "ramp_rate": latest_with("ramp_rate"),
        "load_7d": round(load_7d, 1),
        "workout_kcal_7d": int(round(kcal_7d)),
        "workouts_7d_count": len(acts_7d),
        "workouts_7d_by_type": by_type,
        "latest_rhr": latest_rhr,
        "baseline_rhr_14d": base_rhr,
        "rhr_delta": rhr_delta,
        "latest_hrv": latest_hrv,
        "baseline_hrv_14d": base_hrv,
        "hrv_delta_pct": hrv_delta_pct,
        "latest_hrv_status": latest_with("hrv_status"),
        "latest_sleep_h": latest_sleep_h,
        "latest_nap_h": latest_nap_h,
        "latest_sleep_total_h": latest_sleep_total_h,
        "nap_7d_days": nap_7d_days,
        "nap_7d_total_h": nap_7d_total_h,
        "avg_sleep_7d_h": avg_sleep_7d,
        "latest_sleep_score": latest_with("sleep_score"),
        "latest_deep_h": latest_with("sleep_deep_h"),
        "latest_rem_h": latest_with("sleep_rem_h"),
        "latest_body_battery_high": bb_high,
        "latest_body_battery_low": bb_low,
        "latest_stress_avg": latest_with("stress_avg"),
        "latest_training_readiness": latest_with("training_readiness"),
        "avg_steps_7d": int(round(avg_steps_7d)) if avg_steps_7d is not None else None,
        "latest_weight_kg": latest_with("weight_kg"),
        "fatigue_alerts": alerts,
    }

    return {
        "schema_version": "1.0",
        "synced_at": datetime.now().astimezone().isoformat(timespec="seconds"),
        "range": {"oldest": oldest, "newest": newest, "days": days},
        "sources": {"intervals": iv_meta, "garmin": gm_meta},
        "current_readiness": readiness,
        "daily_wellness": merged_daily,
        "recent_activities": merged_acts,
    }


def print_offline_status(out_path: Path, explicit_out: bool = False) -> int:
    """Print cached readiness & recent activities offline (never calls APIs or reads secrets)."""
    candidates: List[Path] = [out_path]
    if not explicit_out:
        gdrive_ctx = Path(r"G:\我的云端硬盘\中转\划船机\wellness\wellness_context.json")
        candidates.insert(0, gdrive_ctx)

    chosen: Optional[Path] = None
    best_ts = ""
    chosen_obj: Optional[Dict[str, Any]] = None
    for p in candidates:
        if not p.is_file():
            continue
        try:
            obj = json.loads(p.read_text(encoding="utf-8-sig"))
        except Exception:
            continue
        if not isinstance(obj, dict):
            continue
        ts = str(obj.get("synced_at") or obj.get("generated_at") or "")
        if chosen is None or ts > best_ts:
            chosen = p
            best_ts = ts
            chosen_obj = obj

    if chosen is None or chosen_obj is None:
        print(f"[ERR] No cached wellness_context.json found (checked: {', '.join(str(x) for x in candidates)})")
        return 1

    rd = chosen_obj.get("current_readiness") or {}
    print(f"[wellness-status] Source: {chosen}")
    print(f"  Synced at     : {chosen_obj.get('synced_at') or chosen_obj.get('generated_at') or 'unknown'}")
    if rd.get("ctl") is not None or rd.get("atl") is not None or rd.get("tsb") is not None:
        print(
            f"  Load          : CTL={rd.get('ctl')} ATL={rd.get('atl')} TSB={rd.get('tsb')}"
        )
    elif rd.get("load_7d") is not None:
        print(
            f"  Load (7d)     : load={rd.get('load_7d')} ({rd.get('workouts_7d_count', 0)} sessions, {rd.get('workout_kcal_7d', 0)} kcal)"
        )
    nap_suffix = f" (+{rd.get('latest_nap_h')}h nap)" if rd.get("latest_nap_h") else ""
    print(
        f"  Recovery      : RHR={rd.get('latest_rhr')} HRV={rd.get('latest_hrv')} "
        f"Sleep={rd.get('latest_sleep_h')}h{nap_suffix} BB={rd.get('latest_body_battery_low')}..{rd.get('latest_body_battery_high')} "
        f"Steps7d={rd.get('avg_steps_7d')}"
    )
    alerts = rd.get("fatigue_alerts") or []
    print("  Fatigue Alerts: " + (" ; ".join(str(a) for a in alerts) if alerts else "None"))

    acts = chosen_obj.get("recent_activities") or chosen_obj.get("activities") or []
    if isinstance(acts, list) and acts:
        print("  Recent (top 3):")
        for a in acts[:3]:
            if not isinstance(a, dict):
                continue
            sp = a.get("sport") or a.get("type") or "?"
            ld_v = a.get("load")
            ld_s = f"{float(ld_v):.1f}" if isinstance(ld_v, (int, float)) else "-"
            dist_v = int(round(float(a.get("distance_m") or 0)))
            dur_s = f" {a['moving_min']}m" if a.get("moving_min") else ""
            print(
                f"    - {a.get('date', '?')} [{sp}] {a.get('name', '')}{dur_s} dist={dist_v}m load={ld_s}"
            )
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Sync Intervals.icu & Garmin wellness/activity context for PF550_Z Coach")
    ap.add_argument("--days", type=int, default=14, help="Number of past days to fetch (default: 14)")
    ap.add_argument("--source", choices=["all", "intervals", "garmin"], default="all", help="Which source(s) to sync")
    ap.add_argument("--secrets", default=str(DEFAULT_SECRETS), help="Path to local secrets JSON")
    ap.add_argument("--out", default=str(DEFAULT_OUT), help="Output JSON path (default: logs/wellness_context.json)")
    ap.add_argument("--status", action="store_true", help="Print cached readiness snapshot offline without calling APIs")
    args = ap.parse_args()

    if args.status:
        explicit = Path(args.out).resolve() != Path(DEFAULT_OUT).resolve()
        return print_offline_status(Path(args.out), explicit_out=explicit)

    days = max(1, min(90, args.days))
    newest = date.today().isoformat()
    oldest = (date.today() - timedelta(days=days - 1)).isoformat()
    secrets = load_secrets(Path(args.secrets))

    iv_meta: Dict[str, Any] = {"ok": False, "reason": "skipped"}
    iv_daily: Dict[str, Dict[str, Any]] = {}
    iv_acts: List[Dict[str, Any]] = []
    if args.source in ("all", "intervals"):
        iv_meta, iv_daily, iv_acts = fetch_intervals(secrets["intervals"], oldest, newest)

    gm_meta: Dict[str, Any] = {"ok": False, "reason": "skipped"}
    gm_daily: Dict[str, Dict[str, Any]] = {}
    gm_acts: List[Dict[str, Any]] = []
    if args.source in ("all", "garmin"):
        gm_meta, gm_daily, gm_acts = fetch_garmin(secrets["garmin"], days, oldest, newest)

    ctx = merge_and_summarize(days, oldest, newest, iv_meta, iv_daily, iv_acts, gm_meta, gm_daily, gm_acts)
    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(ctx, ensure_ascii=False, indent=2), encoding="utf-8")

    print(f"[wellness] Range: {oldest} .. {newest} ({days}d) -> {out_path}")
    print(f"  Intervals.icu : {'OK' if iv_meta.get('ok') else 'SKIP/ERR'} ({iv_meta.get('wellness_days', 0)}d wellness, {iv_meta.get('activities_count', 0)} acts)" + (f" - {iv_meta['reason']}" if not iv_meta.get('ok') else ""))
    print(f"  Garmin        : {'OK' if gm_meta.get('ok') else 'SKIP/ERR'} ({gm_meta.get('wellness_days', 0)}d wellness, {gm_meta.get('activities_count', 0)} acts)" + (f" - {gm_meta['reason']}" if not gm_meta.get('ok') else ""))

    rd = ctx["current_readiness"]
    if iv_meta.get("ok") or gm_meta.get("ok"):
        print(
            f"  Readiness     : CTL={rd['ctl']} ATL={rd['atl']} TSB={rd['tsb']} | "
            f"RHR={rd['latest_rhr']} HRV={rd['latest_hrv']} Sleep={rd['latest_sleep_h']}h "
            f"BB={rd['latest_body_battery_low']}..{rd['latest_body_battery_high']} Steps7d={rd['avg_steps_7d']}"
        )
        if rd["fatigue_alerts"]:
            print("  Fatigue Alerts: " + " ; ".join(rd["fatigue_alerts"]))
        return 0
    print("[WARN] Neither source succeeded. Fill tools/.secrets.local.json and re-run.")
    return 1


if __name__ == "__main__":
    sys.exit(main())
