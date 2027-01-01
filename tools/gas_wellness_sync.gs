/**
 * PF550_Z Cloud Auto-Sync & Private Online AI Coach for Google Drive (Google Apps Script)
 * ---------------------------------------------------------------------------------------
 * 1) 24/7 Cloud Wellness Sync:
 *    Periodically fetches Intervals.icu (CTL/ATL/TSB, cross-sport load, wellness)
 *    and Garmin Official Personal API (Body Battery, stress, HRV status, sleep stages,
 *    activities) directly in the cloud and updates `中转/划船机/wellness/`.
 * 2) Private Online AI Coach Web App (`doGet` + `CoachUI.html`):
 *    Deploy as Web App ("Execute as: Me", "Who has access: Only myself") to view all
 *    multi-sport dual-edition AI Coach reports in `中转/划船机/coach_reports/` privately
 *    on phone or PC with Google account login — zero public exposure!
 *
 * Setup (~3 minutes):
 *   1. Open https://script.google.com -> New Project -> rename to "PF550_Z Private Coach".
 *   2. Paste this entire file into Code.gs and save.
 *   3. Click "+" next to Files -> HTML -> name it `CoachUI` -> paste `tools/gas_coach_ui.html` and save.
 *   4. Go to Project Settings (gear icon) -> Script Properties -> Add properties:
 *        INTERVALS_API_KEY     = <your Intervals.icu API key>
 *        INTERVALS_ATHLETE_ID  = 0              (optional, "0" auto-resolves)
 *        GARMIN_API_KEY        = <your Garmin Connect Personal API Key>
 *        GARMIN_IS_CN          = false          (set "true" only for connect.garmin.cn)
 *        DRIVE_FOLDER_PATH     = 中转/划船机/wellness
 *        COACH_ROOT_FOLDER     = 中转/划船机            (optional)
 *        COACH_REPORTS_FOLDER  = 中转/划船机/coach_reports (optional)
 *        GEMINI_API_KEY        = <optional, enables 1-tap cloud Gemini AI review inside Coach UI>
 *   5. Run `testRunNow` once (grant Drive + External Request permissions), then run `setupDailyTrigger`.
 *   6. Click Deploy -> New deployment -> Web app:
 *        Execute as: Me
 *        Who has access: Only myself   <-- keeps all health & coach reports 100% private!
 *      Bookmark the Web App URL on your phone & PC.
 *
 * Security:
 *   - Credentials live ONLY in your private Script Properties.
 *   - This script NEVER logs API keys, JWT tokens, or account identifiers.
 */

const DEFAULT_DAYS = 14;
const DEFAULT_FOLDER_PATH = '中转/划船机/wellness';
const DEFAULT_COACH_ROOT_FOLDER = '中转/划船机';
const DEFAULT_COACH_REPORTS_FOLDER = '中转/划船机/coach_reports';
const DEFAULT_GEMINI_MODEL = 'gemini-flash-latest';
const FALLBACK_GEMINI_MODELS = ['gemini-flash-latest', 'gemini-flash-lite-latest'];
const DEFAULT_TZ = 'Asia/Shanghai';

function testRunNow() {
  syncWellnessDaily();
}

/**
 * Run once to install automatic twice-daily cloud triggers (07:30 & 21:30).
 */
function setupDailyTrigger() {
  const existing = ScriptApp.getProjectTriggers();
  for (let i = 0; i < existing.length; i++) {
    if (existing[i].getHandlerFunction() === 'syncWellnessDaily') {
      ScriptApp.deleteTrigger(existing[i]);
    }
  }
  ScriptApp.newTrigger('syncWellnessDaily').timeBased().everyDays(1).atHour(7).nearMinute(30).create();
  ScriptApp.newTrigger('syncWellnessDaily').timeBased().everyDays(1).atHour(21).nearMinute(30).create();
  Logger.log('[OK] Installed daily triggers for syncWellnessDaily at 07:30 and 21:30.');
}

/**
 * Main scheduled entry point.
 */
function syncWellnessDaily() {
  const props = PropertiesService.getScriptProperties();
  const tz = Session.getScriptTimeZone() || DEFAULT_TZ;
  const days = Math.max(1, Math.min(31, parseInt(props.getProperty('SYNC_DAYS') || String(DEFAULT_DAYS), 10) || DEFAULT_DAYS));
  const folderPath = (props.getProperty('DRIVE_FOLDER_PATH') || DEFAULT_FOLDER_PATH).trim();

  const now = new Date();
  const oldestDate = new Date(now.getTime() - (days - 1) * 86400000);
  const newest = fmtDate_(now, tz);
  const oldest = fmtDate_(oldestDate, tz);

  const ivCfg = {
    apiKey: (props.getProperty('INTERVALS_API_KEY') || '').trim(),
    athleteId: (props.getProperty('INTERVALS_ATHLETE_ID') || '0').trim() || '0',
  };
  const gmCfg = {
    apiKey: (props.getProperty('GARMIN_API_KEY') || '').trim(),
    isCn: String(props.getProperty('GARMIN_IS_CN') || 'false').toLowerCase() === 'true',
  };

  const ivRes = fetchIntervals_(ivCfg, oldest, newest);
  const gmRes = fetchGarminPersonal_(gmCfg, days, oldest, newest, tz);

  if (!ivRes.meta.ok && !gmRes.meta.ok) {
    throw new Error('Both Intervals.icu and Garmin failed: ' + JSON.stringify({ intervals: ivRes.meta, garmin: gmRes.meta }));
  }

  const ctx = mergeAndSummarize_(days, oldest, newest, tz, ivRes.meta, ivRes.daily, ivRes.acts, gmRes.meta, gmRes.daily, gmRes.acts);

  const folder = ensureFolderPath_(folderPath);
  upsertJsonFile_(folder, 'wellness_context.json', ctx);

  // If a multi-year wellness_history.json already exists in Drive (seeded from local wellness-init),
  // incrementally append today's 14d window and keep wellness_baseline.json fresh too!
  const histUpdated = updateHistoryAndBaselineIfPresent_(folder, ctx, now, tz);

  const rd = ctx.current_readiness;
  Logger.log(
    '[OK] Synced %s..%s | Intervals=%s Garmin=%s | CTL=%s ATL=%s TSB=%s RHR=%s HRV=%s Sleep=%sh BB=%s..%s Steps7d=%s | HistoryMerged=%s',
    oldest, newest,
    ivRes.meta.ok ? 'OK' : 'SKIP',
    gmRes.meta.ok ? 'OK' : 'SKIP',
    rd.ctl, rd.atl, rd.tsb, rd.latest_rhr, rd.latest_hrv, rd.latest_sleep_h,
    rd.latest_body_battery_low, rd.latest_body_battery_high, rd.avg_steps_7d,
    histUpdated
  );
}

// ============================================================================
// Source 1: Intervals.icu REST API v1
// ============================================================================
function fetchIntervals_(cfg, oldest, newest) {
  const daily = {};
  const acts = [];
  const meta = { ok: false, wellness_days: 0, activities_count: 0 };
  if (!cfg.apiKey) {
    meta.reason = 'unconfigured (INTERVALS_API_KEY empty)';
    return { meta, daily, acts };
  }

  const auth = 'Basic ' + Utilities.base64Encode('API_KEY:' + cfg.apiKey);
  const base = 'https://intervals.icu/api/v1/athlete/' + encodeURIComponent(cfg.athleteId);
  const headers = { Authorization: auth, Accept: 'application/json' };

  try {
    const wRows = httpGetJson_(base + '/wellness?oldest=' + oldest + '&newest=' + newest, headers);
    if (Array.isArray(wRows)) {
      wRows.forEach(function (row) {
        const day = String(row.id || '').slice(0, 10);
        if (!day) return;
        const ctl = num_(row.ctl);
        const atl = num_(row.atl);
        const sleepS = num_(row.sleepSecs);
        daily[day] = cleanObj_({
          date: day,
          ctl: ctl !== null ? round_(ctl, 1) : null,
          atl: atl !== null ? round_(atl, 1) : null,
          tsb: (ctl !== null && atl !== null) ? round_(ctl - atl, 1) : null,
          ramp_rate: num_(row.rampRate) !== null ? round_(num_(row.rampRate), 2) : null,
          rhr: num_(row.restingHR),
          hrv: num_(row.hrv),
          hrv_sdnn: num_(row.hrvSDNN),
          sleep_h: (sleepS !== null && sleepS > 0) ? round_(sleepS / 3600, 2) : null,
          sleep_score: num_(row.sleepScore),
          steps: num_(row.steps) !== null ? Math.round(num_(row.steps)) : null,
          weight_kg: num_(row.weight) !== null ? round_(num_(row.weight), 2) : null,
          fatigue_subj: num_(row.fatigue),
          soreness_subj: num_(row.soreness),
          stress_subj: num_(row.stress),
          kcal_consumed: num_(row.kcalConsumed),
        });
      });
      meta.wellness_days = Object.keys(daily).length;
    }

    const aRows = httpGetJson_(base + '/activities?oldest=' + oldest + '&newest=' + newest, headers);
    if (Array.isArray(aRows)) {
      aRows.forEach(function (a) {
        const day = String(a.start_date_local || a.start_date || '').slice(0, 10);
        if (!day) return;
        const mSec = num_(a.moving_time) || num_(a.elapsed_time) || 0;
        const dist = num_(a.distance) || 0;
        acts.push({
          id: String(a.id || ''),
          source: 'intervals.icu',
          date: day,
          start_local: String(a.start_date_local || ''),
          start_utc: String(a.start_date || ''),
          type: String(a.type || 'Unknown'),
          name: String(a.name || ''),
          moving_min: round_(mSec / 60, 1),
          distance_m: Math.round(dist),
          avg_hr: num_(a.average_heartrate),
          max_hr: num_(a.max_heartrate),
          avg_watts: num_(a.icu_average_watts) !== null ? num_(a.icu_average_watts) : num_(a.average_watts),
          load: num_(a.icu_training_load),
          intensity_pct: num_(a.icu_intensity),
          decoupling_pct: num_(a.decoupling) !== null ? round_(num_(a.decoupling), 2) : null,
          calories: num_(a.calories),
          hr_zone_secs: Array.isArray(a.icu_hr_zone_times) ? a.icu_hr_zone_times : null,
        });
      });
      meta.activities_count = acts.length;
    }
    meta.ok = true;
  } catch (e) {
    meta.reason = 'error: ' + (e && e.message ? e.message.slice(0, 120) : 'request failed');
  }
  return { meta, daily, acts };
}

// ============================================================================
// Source 2: Garmin Official Personal API (24h JWT exchange)
// ============================================================================
function fetchGarminPersonal_(cfg, days, oldest, newest, tz) {
  const daily = {};
  const acts = [];
  const meta = { ok: false, mode: cfg.isCn ? 'garmin_personal_api_cn' : 'garmin_personal_api', wellness_days: 0, activities_count: 0 };
  if (!cfg.apiKey) {
    meta.reason = 'unconfigured (GARMIN_API_KEY empty)';
    return { meta, daily, acts };
  }

  const base = cfg.isCn ? 'https://personal.connectapi.garmin.cn' : 'https://personal.connectapi.garmin.com';
  let jwt = '';
  try {
    const tokResp = UrlFetchApp.fetch(base + '/personalapitoken-service/personal-api/personal-api-key/token', {
      method: 'post',
      payload: '',
      headers: { Authorization: 'ApiKey ' + cfg.apiKey, Accept: '*/*' },
      muteHttpExceptions: true,
    });
    if (tokResp.getResponseCode() < 200 || tokResp.getResponseCode() >= 300) {
      meta.reason = 'token HTTP ' + tokResp.getResponseCode();
      return { meta, daily, acts };
    }
    const rawTok = tokResp.getContentText().trim();
    if (rawTok.indexOf('{') === 0) {
      const obj = JSON.parse(rawTok);
      jwt = String(obj.token || obj.access_token || obj.jwt || obj.accessToken || '').trim();
    } else {
      jwt = rawTok.replace(/^"|"$/g, '');
    }
    if (!jwt) {
      meta.reason = 'empty JWT';
      return { meta, daily, acts };
    }
  } catch (e) {
    meta.reason = 'token error';
    return { meta, daily, acts };
  }

  const headers = { Authorization: 'Bearer ' + jwt, Accept: 'application/json' };

  // 1. Bulk Daily Summaries (Body Battery + Stress + RHR + Steps + Active kcal + Intensity min)
  try {
    const ds = httpGetJson_(base + '/usersummary-service/v2/dailysummaries?startDate=' + oldest + '&endDate=' + newest, headers);
    const items = (ds && Array.isArray(ds.data)) ? ds.data : (Array.isArray(ds) ? ds : []);
    items.forEach(function (it) {
      const day = String(it.calendarDate || '').slice(0, 10);
      if (!day) return;
      const mv = it.movement || {};
      const cal = it.calories || {};
      const hr = it.heartRate || {};
      const im = it.intensityMinutes || {};
      const st = it.stress || {};
      const bb = it.bodyBattery || {};
      const modM = num_(im.moderate) || 0;
      const vigM = num_(im.vigorous) || 0;
      daily[day] = cleanObj_({
        date: day,
        steps: (mv.steps && num_(mv.steps.value) !== null) ? Math.round(num_(mv.steps.value)) : null,
        active_kcal: num_(cal.burnedActive),
        total_kcal: num_(cal.burnedTotal),
        rhr: num_(hr.restingValue),
        intensity_min: (modM || vigM) ? Math.round(modM + 2 * vigM) : null,
        stress_avg: (num_(st.avgLevel) !== null && num_(st.avgLevel) >= 0) ? num_(st.avgLevel) : null,
        body_battery_high: num_(bb.maxValue),
        body_battery_low: num_(bb.minValue),
        body_battery_charged: num_(bb.chargedValue),
        body_battery_drained: num_(bb.drainedValue),
        body_battery_latest: num_(bb.latestValue),
      });
    });
  } catch (e) {}

  // 2. Bulk HRV Summaries
  try {
    const hrvObj = httpGetJson_(base + '/hrv-service/hrv/daily/' + oldest + '/' + newest, headers);
    const hs = (hrvObj && Array.isArray(hrvObj.hrvSummaries)) ? hrvObj.hrvSummaries : [];
    hs.forEach(function (h) {
      const day = String(h.calendarDate || '').slice(0, 10);
      if (!day) return;
      if (!daily[day]) daily[day] = { date: day };
      if (num_(h.lastNightAvg) !== null) daily[day].hrv = num_(h.lastNightAvg);
      if (num_(h.weeklyAvg) !== null) daily[day].hrv_weekly_avg = num_(h.weeklyAvg);
      if (h.status) daily[day].hrv_status = String(h.status);
      if (h.baseline && num_(h.baseline.balancedLow) !== null && num_(h.baseline.balancedUpper) !== null) {
        daily[day].hrv_balanced_range = [Math.round(num_(h.baseline.balancedLow)), Math.round(num_(h.baseline.balancedUpper))];
      }
    });
  } catch (e) {}

  // 3. Daily Sleep Stages (deep / light / REM / score)
  const endD = new Date();
  const nSleep = Math.min(days, 14);
  for (let off = 0; off < nSleep; off++) {
    const dStr = fmtDate_(new Date(endD.getTime() - off * 86400000), tz);
    try {
      const sl = httpGetJson_(base + '/sleep-service/sleep/dailySleep?date=' + dStr, headers);
      const dto = (sl && sl.dailySleepDTO) ? sl.dailySleepDTO : sl;
      if (dto && typeof dto === 'object') {
        if (!daily[dStr]) daily[dStr] = { date: dStr };
        const totS = num_(dto.sleepTimeSeconds);
        const deepS = num_(dto.deepSleepSeconds);
        const lightS = num_(dto.lightSleepSeconds);
        const remS = num_(dto.remSleepSeconds);
        const napS = num_(dto.napTimeSeconds) !== null ? num_(dto.napTimeSeconds) : (sl ? num_(sl.napTimeSeconds) : null);
        if (totS && totS > 0) daily[dStr].sleep_h = round_(totS / 3600, 2);
        if (deepS !== null) daily[dStr].sleep_deep_h = round_(deepS / 3600, 2);
        if (lightS !== null) daily[dStr].sleep_light_h = round_(lightS / 3600, 2);
        if (remS !== null) daily[dStr].sleep_rem_h = round_(remS / 3600, 2);
        if (napS !== null && napS > 0) daily[dStr].nap_h = round_(napS / 3600, 2);
        if (dto.sleepScores && dto.sleepScores.overall && num_(dto.sleepScores.overall.value) !== null) {
          daily[dStr].sleep_score = num_(dto.sleepScores.overall.value);
        }
      }
    } catch (e) {}
  }

  // 4. Recent Activities
  try {
    const aRows = httpGetJson_(base + '/activitylist-service/activities/search/activities?start=0&limit=50', headers);
    if (Array.isArray(aRows)) {
      aRows.forEach(function (a) {
        const day = String(a.startTimeLocal || '').slice(0, 10);
        if (!day || day < oldest || day > newest) return;
        const at = a.activityType;
        const tkey = (at && typeof at === 'object') ? (at.typeKey || 'Unknown') : String(at || 'Unknown');
        acts.push({
          id: String(a.activityId || ''),
          source: 'garmin_personal_api',
          date: day,
          start_local: String(a.startTimeLocal || ''),
          start_utc: a.startTimeGMT ? String(a.startTimeGMT).replace(' ', 'T').replace(/Z?$/, 'Z') : '',
          type: String(tkey),
          name: String(a.activityName || ''),
          moving_min: round_((num_(a.movingDuration) || num_(a.duration) || 0) / 60, 1),
          distance_m: Math.round(num_(a.distance) || 0),
          avg_hr: num_(a.averageHR),
          max_hr: num_(a.maxHR),
          avg_watts: num_(a.avgPower),
          load: num_(a.activityTrainingLoad),
          calories: num_(a.calories),
        });
      });
    }
  } catch (e) {}

  meta.wellness_days = Object.keys(daily).length;
  meta.activities_count = acts.length;
  meta.ok = meta.wellness_days > 0 || meta.activities_count > 0;
  return { meta, daily, acts };
}

// ============================================================================
// Fusion, Readiness Summary & Optional History/Baseline Maintenance
// ============================================================================
const GARMIN_RICH_KEYS = {
  body_battery_high: 1, body_battery_low: 1, body_battery_charged: 1, body_battery_drained: 1,
  body_battery_latest: 1, sleep_deep_h: 1, sleep_light_h: 1, sleep_rem_h: 1, nap_h: 1, stress_avg: 1,
  hrv_weekly_avg: 1, hrv_status: 1, hrv_balanced_range: 1, training_readiness: 1,
  training_readiness_level: 1, active_kcal: 1, total_kcal: 1, intensity_min: 1,
};

function mergeDailyRow_(baseRow, incoming, preferGarminRich) {
  const row = Object.assign({}, baseRow);
  Object.keys(incoming || {}).forEach(function (k) {
    const v = incoming[k];
    if (v === null || v === undefined) return;
    if (preferGarminRich) {
      if (GARMIN_RICH_KEYS[k] || row[k] === null || row[k] === undefined) row[k] = v;
    } else {
      row[k] = v;
    }
  });
  return row;
}

function parseActUtcMs_(a) {
  if (!a || typeof a !== 'object') return NaN;
  const u = String(a.start_utc || '').trim();
  if (u && /(?:Z|[+-]\d{2}:?\d{2})$/i.test(u)) {
    const ms = Date.parse(u);
    if (isFinite(ms)) return ms;
  }
  return NaN;
}

function parseActLocalMs_(a) {
  if (!a || typeof a !== 'object') return NaN;
  const loc = String(a.start_local || '').trim().replace(' ', 'T');
  const m = loc.match(/^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2})/);
  if (m) {
    return Date.UTC(Number(m[1]), Number(m[2]) - 1, Number(m[3]), Number(m[4]), Number(m[5]));
  }
  return NaN;
}

function isDuplicateActivity_(a, b) {
  if (!a || !b) return false;
  if (String(a.date || '') !== String(b.date || '')) return false;
  if (classifyActivitySport_(a.type) !== classifyActivitySport_(b.type)) return false;
  const uA = parseActUtcMs_(a);
  const uB = parseActUtcMs_(b);
  if (isFinite(uA) && isFinite(uB)) {
    return Math.abs(uA - uB) <= 5 * 60 * 1000;
  }
  const lA = parseActLocalMs_(a);
  const lB = parseActLocalMs_(b);
  if (isFinite(lA) && isFinite(lB)) {
    return Math.abs(lA - lB) <= 5 * 60 * 1000;
  }
  return Math.abs(Number(a.moving_min || 0) - Number(b.moving_min || 0)) <= 2;
}

function mergeAndSummarize_(days, oldest, newest, tz, ivMeta, ivDaily, ivActs, gmMeta, gmDaily, gmActs) {
  const dateSet = {};
  Object.keys(ivDaily).forEach(function (d) { dateSet[d] = 1; });
  Object.keys(gmDaily).forEach(function (d) { dateSet[d] = 1; });
  const allDates = Object.keys(dateSet).sort();

  const mergedDaily = allDates.map(function (d) {
    let row = { date: d };
    if (ivDaily[d]) row = mergeDailyRow_(row, ivDaily[d], false);
    if (gmDaily[d]) row = mergeDailyRow_(row, gmDaily[d], true);
    return row;
  });

  const mergedActs = ivActs.slice();
  gmActs.forEach(function (ga) {
    let dup = false;
    for (let i = 0; i < mergedActs.length; i++) {
      if (isDuplicateActivity_(mergedActs[i], ga)) { dup = true; break; }
    }
    if (!dup) mergedActs.push(ga);
  });
  mergedActs.sort(function (a, b) {
    return String(b.start_local || b.date || '').localeCompare(String(a.start_local || a.date || ''));
  });

  function latestWith(key) {
    for (let i = mergedDaily.length - 1; i >= 0; i--) {
      if (mergedDaily[i][key] !== null && mergedDaily[i][key] !== undefined) return mergedDaily[i][key];
    }
    return null;
  }

  const last7 = mergedDaily.slice(-7);
  const cut7 = fmtDate_(new Date(new Date(newest + 'T12:00:00Z').getTime() - 6 * 86400000), tz);
  const acts7 = mergedActs.filter(function (a) { return (a.date || '') >= cut7; });
  const byType = {};
  let load7 = 0, kcal7 = 0;
  acts7.forEach(function (a) {
    const t = a.type || 'Other';
    byType[t] = (byType[t] || 0) + 1;
    load7 += Number(a.load || 0);
    kcal7 += Number(a.calories || 0);
  });

  const latestRhr = latestWith('rhr');
  const baseRhr = avg_(mergedDaily.map(function (r) { return r.rhr; }));
  const rhrDelta = (latestRhr !== null && baseRhr !== null) ? round_(latestRhr - baseRhr, 1) : null;

  const latestHrv = latestWith('hrv');
  const baseHrv = avg_(mergedDaily.map(function (r) { return r.hrv; }));
  const hrvDeltaPct = (latestHrv !== null && baseHrv) ? round_(((latestHrv - baseHrv) / baseHrv) * 100, 1) : null;

  const latestSleepH = latestWith('sleep_h');
  const latestNapH = mergedDaily.length ? (num_(mergedDaily[mergedDaily.length - 1].nap_h) || null) : null;
  const latestSleepTotalH = latestSleepH !== null ? round_(latestSleepH + (latestNapH || 0), 2) : null;
  const nap7Vals = last7.map(function (r) { return num_(r.nap_h); }).filter(function (v) { return v !== null && v > 0; });
  const nap7Days = nap7Vals.length;
  const nap7TotalH = round_(nap7Vals.reduce(function (acc, v) { return acc + v; }, 0), 2);
  const avgSleep7 = avg_(last7.map(function (r) { return r.sleep_h; }));
  const avgSteps7 = avg_(last7.map(function (r) { return r.steps; }));
  const ctl = latestWith('ctl'), atl = latestWith('atl'), tsb = latestWith('tsb');
  const bbHigh = latestWith('body_battery_high'), bbLow = latestWith('body_battery_low');

  const alerts = [];
  if (tsb !== null && tsb <= -15) alerts.push('短期疲劳偏高 (Form/TSB=' + tsb + ' <= -15)');
  if (rhrDelta !== null && rhrDelta >= 5) alerts.push('静息心率高于 14 天基线 +' + rhrDelta + ' bpm');
  if (hrvDeltaPct !== null && hrvDeltaPct <= -15) alerts.push('夜间 HRV 较基线下滑 ' + hrvDeltaPct + '%');
  if (latestSleepH !== null && latestSleepH < 6.5) {
    if (latestNapH !== null && latestNapH > 0) {
      if (latestSleepH + latestNapH < 7.0) {
        alerts.push('最近一晚睡眠不足 6.5h (' + latestSleepH + 'h，白天小睡 +' + latestNapH + 'h 合计 ' + round_(latestSleepH + latestNapH, 2) + 'h)');
      } else {
        alerts.push('最近一晚主睡眠不足 6.5h (' + latestSleepH + 'h，白天已小睡补觉 +' + latestNapH + 'h)');
      }
    } else {
      alerts.push('最近一晚睡眠不足 6.5h (' + latestSleepH + 'h)');
    }
  }
  if (bbHigh !== null && bbHigh < 60) alerts.push('Body Battery 最高充电仅 ' + bbHigh + ' (<60)');
  if (avgSteps7 !== null && avgSteps7 < 6000) alerts.push('近 7 天日均步数仅 ' + Math.round(avgSteps7) + ' 步（减脂期 NEAT 偏低）');

  return {
    schema_version: '1.0',
    synced_at: new Date().toISOString(),
    synced_by: 'google_apps_script',
    range: { oldest: oldest, newest: newest, days: days },
    sources: { intervals: ivMeta, garmin: gmMeta },
    current_readiness: {
      latest_date: mergedDaily.length ? mergedDaily[mergedDaily.length - 1].date : newest,
      ctl: ctl, atl: atl, tsb: tsb,
      ramp_rate: latestWith('ramp_rate'),
      load_7d: round_(load7, 1),
      workout_kcal_7d: Math.round(kcal7),
      workouts_7d_count: acts7.length,
      workouts_7d_by_type: byType,
      latest_rhr: latestRhr,
      baseline_rhr_14d: baseRhr,
      rhr_delta: rhrDelta,
      latest_hrv: latestHrv,
      baseline_hrv_14d: baseHrv,
      hrv_delta_pct: hrvDeltaPct,
      latest_hrv_status: latestWith('hrv_status'),
      latest_sleep_h: latestSleepH,
      latest_nap_h: latestNapH,
      latest_sleep_total_h: latestSleepTotalH,
      nap_7d_days: nap7Days,
      nap_7d_total_h: nap7TotalH,
      avg_sleep_7d_h: avgSleep7,
      latest_sleep_score: latestWith('sleep_score'),
      latest_deep_h: latestWith('sleep_deep_h'),
      latest_rem_h: latestWith('sleep_rem_h'),
      latest_body_battery_high: bbHigh,
      latest_body_battery_low: bbLow,
      latest_stress_avg: latestWith('stress_avg'),
      latest_training_readiness: latestWith('training_readiness'),
      avg_steps_7d: avgSteps7 !== null ? Math.round(avgSteps7) : null,
      latest_weight_kg: latestWith('weight_kg'),
      fatigue_alerts: alerts,
    },
    daily_wellness: mergedDaily,
    recent_activities: mergedActs,
  };
}

function updateHistoryAndBaselineIfPresent_(folder, ctx, now, tz) {
  const it = folder.getFilesByName('wellness_history.json');
  if (!it.hasNext()) return false;
  try {
    const file = it.next();
    const hist = JSON.parse(file.getBlob().getDataAsString('UTF-8'));
    const dMap = {};
    (hist.daily_wellness || []).forEach(function (r) { if (r.date) dMap[r.date] = r; });
    (ctx.daily_wellness || []).forEach(function (r) {
      if (!r.date) return;
      dMap[r.date] = mergeDailyRow_(dMap[r.date] || { date: r.date }, r, false);
    });
    const aMap = {};
    (hist.activities || []).forEach(function (a) { aMap[(a.source || '') + ':' + (a.id || a.date + a.moving_min)] = a; });
    (ctx.recent_activities || []).forEach(function (a) { aMap[(a.source || '') + ':' + (a.id || a.date + a.moving_min)] = a; });

    const dailySorted = Object.keys(dMap).sort().map(function (d) { return dMap[d]; });
    const actsSorted = Object.keys(aMap).map(function (k) { return aMap[k]; }).sort(function (a, b) {
      return String(b.start_local || b.date || '').localeCompare(String(a.start_local || a.date || ''));
    });

    hist.updated_at = ctx.synced_at;
    hist.sources = ctx.sources;
    hist.daily_wellness = dailySorted;
    hist.activities = actsSorted;
    file.setContent(JSON.stringify(hist));

    const baseline = buildBaseline_(dailySorted, actsSorted, ctx.sources, now, tz);
    upsertJsonFile_(folder, 'wellness_baseline.json', baseline);
    return true;
  } catch (e) {
    Logger.log('[WARN] Incremental history update skipped: ' + e);
    return false;
  }
}

function buildBaseline_(dailyList, activities, sources, now, tz) {
  function winStats(daysBack) {
    const cut = fmtDate_(new Date(now.getTime() - (daysBack - 1) * 86400000), tz);
    const wRows = dailyList.filter(function (r) { return (r.date || '') >= cut; });
    const aRows = activities.filter(function (a) { return (a.date || '') >= cut; });
    const rhrs = wRows.map(function (r) { return r.rhr; });
    const hrvs = wRows.map(function (r) { return r.hrv; });
    const sleeps = wRows.map(function (r) { return r.sleep_h; });
    const steps = wRows.map(function (r) { return r.steps; });
    const bbs = wRows.map(function (r) { return r.body_battery_high; });
    const ctls = wRows.map(function (r) { return r.ctl; }).filter(function (v) { return v !== null && v !== undefined; });
    const weights = wRows.map(function (r) { return r.weight_kg; }).filter(function (v) { return v !== null && v !== undefined; });

    const bySport = {};
    let totLoad = 0, totMin = 0, totKcal = 0;
    aRows.forEach(function (a) {
      const sp = String(a.type || 'Other');
      if (!bySport[sp]) bySport[sp] = { count: 0, minutes: 0, distance_m: 0, load: 0 };
      bySport[sp].count++;
      bySport[sp].minutes = round_(bySport[sp].minutes + Number(a.moving_min || 0), 1);
      bySport[sp].distance_m += Math.round(Number(a.distance_m || 0));
      bySport[sp].load = round_(bySport[sp].load + Number(a.load || 0), 1);
      totLoad += Number(a.load || 0);
      totMin += Number(a.moving_min || 0);
      totKcal += Number(a.calories || 0);
    });
    return {
      days: daysBack,
      wellness_days: wRows.length,
      activities_count: aRows.length,
      total_hours: round_(totMin / 60, 1),
      total_load: round_(totLoad, 1),
      total_workout_kcal: Math.round(totKcal),
      by_sport: bySport,
      rhr: { median: pct_(rhrs, 50), p10: pct_(rhrs, 10), p90: pct_(rhrs, 90) },
      hrv: { median: pct_(hrvs, 50), p25: pct_(hrvs, 25), p75: pct_(hrvs, 75) },
      sleep_h: { avg: avg_(sleeps), median: pct_(sleeps, 50) },
      steps: { avg: avg_(steps) !== null ? Math.round(avg_(steps)) : null },
      body_battery_high_avg: avg_(bbs),
      ctl: { latest: ctls.length ? ctls[ctls.length - 1] : null, peak: ctls.length ? Math.max.apply(null, ctls) : null, avg: avg_(ctls) },
      weight_kg: {
        first: weights.length ? weights[0] : null,
        latest: weights.length ? weights[weights.length - 1] : null,
        min: weights.length ? Math.min.apply(null, weights) : null,
        max: weights.length ? Math.max.apply(null, weights) : null,
      },
    };
  }

  // Monthly rollups (newest 24 months)
  const months = {};
  function getM(ym) {
    if (!months[ym]) months[ym] = { month: ym, rhrs: [], hrvs: [], sleeps: [], steps: [], weights: [], ctls: [], acts: 0, hours: 0, load: 0, kcal: 0, rowing_m: 0 };
    return months[ym];
  }
  dailyList.forEach(function (r) {
    const ym = String(r.date || '').slice(0, 7);
    if (ym.length !== 7) return;
    const m = getM(ym);
    if (r.rhr !== null && r.rhr !== undefined) m.rhrs.push(r.rhr);
    if (r.hrv !== null && r.hrv !== undefined) m.hrvs.push(r.hrv);
    if (r.sleep_h !== null && r.sleep_h !== undefined) m.sleeps.push(r.sleep_h);
    if (r.steps !== null && r.steps !== undefined) m.steps.push(r.steps);
    if (r.weight_kg !== null && r.weight_kg !== undefined) m.weights.push(r.weight_kg);
    if (r.ctl !== null && r.ctl !== undefined) m.ctls.push(r.ctl);
  });
  activities.forEach(function (a) {
    const ym = String(a.date || '').slice(0, 7);
    if (ym.length !== 7) return;
    const m = getM(ym);
    m.acts++;
    m.hours += Number(a.moving_min || 0) / 60;
    m.load += Number(a.load || 0);
    m.kcal += Number(a.calories || 0);
    if (String(a.type || '').toLowerCase().indexOf('row') >= 0) m.rowing_m += Math.round(Number(a.distance_m || 0));
  });
  const monthlyRollups = Object.keys(months).sort().reverse().slice(0, 24).map(function (ym) {
    const m = months[ym];
    return {
      month: ym,
      workouts: m.acts,
      hours: round_(m.hours, 1),
      load: round_(m.load, 1),
      workout_kcal: Math.round(m.kcal),
      rowing_m: m.rowing_m,
      ctl_end: m.ctls.length ? m.ctls[m.ctls.length - 1] : null,
      avg_rhr: avg_(m.rhrs),
      avg_hrv: avg_(m.hrvs),
      avg_sleep_h: avg_(m.sleeps),
      avg_steps: avg_(m.steps) !== null ? Math.round(avg_(m.steps)) : null,
      avg_weight_kg: avg_(m.weights),
    };
  });

  const rowActs = activities.filter(function (a) { return String(a.type || '').toLowerCase().indexOf('row') >= 0; });
  const rowEf = rowActs
    .filter(function (a) { return a.avg_watts && a.avg_hr && Number(a.avg_hr) > 60; })
    .map(function (a) { return round_(Number(a.avg_watts) / Number(a.avg_hr), 2); });
  const rowWatts = rowActs.map(function (a) { return a.avg_watts; }).filter(function (v) { return v !== null && v !== undefined; });
  const rowDists = rowActs.map(function (a) { return Math.round(Number(a.distance_m || 0)); });

  return {
    schema_version: '1.0',
    generated_at: now.toISOString(),
    span: {
      first_date: dailyList.length ? dailyList[0].date : fmtDate_(now, tz),
      last_date: dailyList.length ? dailyList[dailyList.length - 1].date : fmtDate_(now, tz),
      total_wellness_days: dailyList.length,
      total_activities: activities.length,
    },
    sources: sources,
    windows: { d30: winStats(30), d90: winStats(90), d365: winStats(365) },
    rowing_history: {
      sessions: rowActs.length,
      total_distance_m: rowDists.reduce(function (a, b) { return a + b; }, 0),
      longest_m: rowDists.length ? Math.max.apply(null, rowDists) : 0,
      best_avg_watts: rowWatts.length ? Math.max.apply(null, rowWatts) : null,
      median_w_per_hr: pct_(rowEf, 50),
      p75_w_per_hr: pct_(rowEf, 75),
    },
    monthly_rollups: monthlyRollups,
  };
}

// ============================================================================
// Helpers
// ============================================================================
function httpGetJson_(url, headers) {
  const resp = UrlFetchApp.fetch(url, { method: 'get', headers: headers, muteHttpExceptions: true });
  const code = resp.getResponseCode();
  if (code < 200 || code >= 300) throw new Error('HTTP ' + code);
  const txt = resp.getContentText().trim();
  return txt ? JSON.parse(txt) : null;
}

function ensureFolderPath_(pathStr) {
  const parts = String(pathStr || '').split(/[\\/]+/).filter(Boolean);
  let cur = DriveApp.getRootFolder();
  parts.forEach(function (name) {
    const it = cur.getFoldersByName(name);
    cur = it.hasNext() ? it.next() : cur.createFolder(name);
  });
  return cur;
}

function upsertJsonFile_(folder, fileName, obj) {
  const content = JSON.stringify(obj, null, 2);
  const it = folder.getFilesByName(fileName);
  if (it.hasNext()) {
    it.next().setContent(content);
  } else {
    folder.createFile(fileName, content, MimeType.PLAIN_TEXT);
  }
}

function fmtDate_(d, tz) { return Utilities.formatDate(d, tz, 'yyyy-MM-dd'); }
function num_(v) { if (v === null || v === undefined || typeof v === 'boolean' || v === '') return null; const n = Number(v); return isFinite(n) ? n : null; }
function round_(n, dec) { const f = Math.pow(10, dec); return Math.round(n * f) / f; }
function cleanObj_(o) { const r = {}; Object.keys(o).forEach(function (k) { if (o[k] !== null && o[k] !== undefined) r[k] = o[k]; }); return r; }
function avg_(arr) {
  const c = arr.filter(function (v) { return v !== null && v !== undefined && isFinite(Number(v)); }).map(Number);
  if (!c.length) return null;
  return round_(c.reduce(function (a, b) { return a + b; }, 0) / c.length, 2);
}
function pct_(arr, p) {
  const c = arr.filter(function (v) { return v !== null && v !== undefined && isFinite(Number(v)); }).map(Number).sort(function (a, b) { return a - b; });
  if (!c.length) return null;
  if (c.length === 1) return round_(c[0], 2);
  const idx = (c.length - 1) * (p / 100);
  const lo = Math.floor(idx), hi = Math.min(c.length - 1, lo + 1);
  return round_(c[lo] + (c[hi] - c[lo]) * (idx - lo), 2);
}

// ============================================================================
// Private Online AI Coach Web App (Google Drive + Apps Script, "Only myself")
// ============================================================================

function doGet() {
  try {
    return HtmlService.createHtmlOutputFromFile('CoachUI')
      .setTitle('PF550_Z 私人 AI 教练')
      .addMetaTag('viewport', 'width=device-width, initial-scale=1, maximum-scale=1');
  } catch (err) {
    const safeErr = String(err).replace(/[&<>]/g, function (c) { return { '&': '&amp;', '<': '&lt;', '>': '&gt;' }[c]; });
    const html =
      '<div style="font-family:sans-serif;padding:24px;max-width:640px;margin:auto;background:#0b111b;color:#e6edf7;border-radius:12px;">' +
      '<h2>PF550_Z 私人 AI 教练 — 尚未添加 CoachUI.html</h2>' +
      '<p>请在 Apps Script 编辑器左侧点击 <b>+</b> -> <b>HTML</b>，新建名为 <code>CoachUI</code> 的文件，将仓库中的 <code>tools/gas_coach_ui.html</code> 粘贴保存后重新部署。</p>' +
      '<p style="color:#94a3b8;font-size:12px;">Details: ' + safeErr + '</p></div>';
    return HtmlService.createHtmlOutput(html).setTitle('PF550_Z 私人 AI 教练');
  }
}

function getCoachFolders_() {
  const props = PropertiesService.getScriptProperties();
  const wellnessPath = (props.getProperty('DRIVE_FOLDER_PATH') || DEFAULT_FOLDER_PATH).trim();
  const rootPath = (props.getProperty('COACH_ROOT_FOLDER') || DEFAULT_COACH_ROOT_FOLDER).trim();
  const reportsPath = (props.getProperty('COACH_REPORTS_FOLDER') || DEFAULT_COACH_REPORTS_FOLDER).trim();
  return { wellnessPath: wellnessPath, rootPath: rootPath, reportsPath: reportsPath };
}

function findFolderPath_(pathStr) {
  const parts = String(pathStr || '').split(/[\\/]+/).filter(Boolean);
  let cur = DriveApp.getRootFolder();
  for (let i = 0; i < parts.length; i++) {
    const it = cur.getFoldersByName(parts[i]);
    if (!it.hasNext()) return null;
    cur = it.next();
  }
  return cur;
}

function findFolderCached_(pathStr) {
  const key = 'pf_dir_' + String(pathStr || '').trim();
  const cache = CacheService.getUserCache();
  try {
    const cachedId = cache.get(key);
    if (cachedId) {
      const f = DriveApp.getFolderById(cachedId);
      if (f && !f.isTrashed()) return f;
    }
  } catch (e) {
    // Cache miss or folder moved/deleted -> fall back to path walk
  }
  const folder = findFolderPath_(pathStr);
  if (folder) {
    try { cache.put(key, folder.getId(), 21600); } catch (e) {}
  }
  return folder;
}

function readJsonFileIfPresent_(folder, fileName) {
  if (!folder) return null;
  const it = folder.getFilesByName(fileName);
  if (!it.hasNext()) return null;
  try {
    const txt = it.next().getBlob().getDataAsString('UTF-8').trim();
    return txt ? JSON.parse(txt) : null;
  } catch (e) {
    return null;
  }
}

/**
 * Compute epoch ms for sorting a coach report strictly by real workout start time.
 */
function reportSortEpochMs_(r, tz) {
  if (!r || typeof r !== 'object') return 0;
  const tzOffset = Utilities.formatDate(new Date(), tz || DEFAULT_TZ, 'XXX') || '+08:00';
  const sa = String(r.started_at || '').trim();
  if (sa && /(?:Z|[+-]\d{2}:?\d{2})$/i.test(sa)) {
    const t = Date.parse(sa);
    if (!isNaN(t)) return t;
  }
  const ymd = String(r.date || '').trim().slice(0, 10);
  const sid = String(r.session_id || '');
  const isOverall = String(r.sport || '').toLowerCase() === 'overall' || /_ALL_/i.test(sid);
  if (isOverall && /^\d{4}-\d{2}-\d{2}$/.test(ymd)) {
    const tEnd = Date.parse(ymd + 'T23:59:59' + tzOffset);
    if (!isNaN(tEnd)) return tEnd;
    const tExp = Date.parse(String(r.exported_at || ''));
    if (!isNaN(tExp)) return tExp;
  }
  const tr = String(r.time_range || '').trim();
  if (/^\d{4}-\d{2}-\d{2}$/.test(ymd) && tr && !/[–~]/.test(tr) && !/\d{2}:\d{2}(?::\d{2})?\s*-\s*\d{2}:\d{2}/.test(tr)) {
    const mWall = tr.match(/^(\d{2}:\d{2})(?::(\d{2}))?(?:\s|\(|$)/);
    if (mWall) {
      const tWall = Date.parse(ymd + 'T' + mWall[1] + ':' + (mWall[2] || '00') + tzOffset);
      if (!isNaN(tWall)) return tWall;
    }
  }
  const tExp = Date.parse(String(r.exported_at || ''));
  if (!isNaN(tExp)) return tExp;
  if (/^\d{4}-\d{2}-\d{2}$/.test(ymd)) {
    const tDate = Date.parse(ymd + 'T00:00:00Z');
    if (!isNaN(tDate)) return tDate;
  }
  return 0;
}

/**
 * Compute epoch ms for sorting a raw Drive log strictly by real workout start time.
 */
function rawLogSortEpochMs_(item, tz) {
  if (!item || typeof item !== 'object') return 0;
  const tzOffset = Utilities.formatDate(new Date(), tz || DEFAULT_TZ, 'XXX') || '+08:00';
  const iso = String(item.started_at_iso || '').trim();
  if (iso) {
    const t = Date.parse(iso);
    if (!isNaN(t)) return t;
  }
  const sa = String(item.started_at || '').trim();
  const mSa = sa.match(/^(\d{4}-\d{2}-\d{2})[T ](\d{2}:\d{2})(?::(\d{2}))?/);
  if (mSa) {
    const hasTz = /(?:Z|[+-]\d{2}:?\d{2})$/i.test(sa);
    const t = Date.parse(hasTz ? sa : (mSa[1] + 'T' + mSa[2] + ':' + (mSa[3] || '00') + tzOffset));
    if (!isNaN(t)) return t;
  }
  const upd = String(item.updated_at_iso || '').trim();
  if (upd) {
    const t = Date.parse(upd);
    if (!isNaN(t)) return t;
  }
  return 0;
}

/**
 * Frontend RPC: load all private coach reports + wellness readiness + recent raw logs from Google Drive.
 * Fast path: reads compact `reports_bundle.json` in 1 Drive RPC and only fetches individual `report_*.json`
 * files that are newer than or missing from the bundle.
 */
function getCoachBootstrap() {
  const t0 = Date.now();
  const props = PropertiesService.getScriptProperties();
  const tz = Session.getScriptTimeZone() || DEFAULT_TZ;
  const dirs = getCoachFolders_();

  const wellnessFolder = findFolderCached_(dirs.wellnessPath);
  const reportsFolder = findFolderCached_(dirs.reportsPath);
  const rootFolder = findFolderCached_(dirs.rootPath);

  const wellnessContext = readJsonFileIfPresent_(wellnessFolder, 'wellness_context.json');

  const maxBootstrapReports = 60;
  let reports = [];
  let loadMode = 'scan';

  if (reportsFolder) {
    let bundleFile = null;
    const reportFiles = [];
    const it = reportsFolder.getFiles();
    while (it.hasNext()) {
      const f = it.next();
      const name = f.getName();
      if (name === 'reports_bundle.json') {
        bundleFile = f;
      } else if (/^report_.*\.json$/i.test(name)) {
        reportFiles.push({ file: f, name: name, mtime: f.getLastUpdated().getTime() });
      }
    }

    const bySessionId = {};
    const bundledFiles = {};
    let bundleMtime = 0;

    if (bundleFile) {
      try {
        bundleMtime = bundleFile.getLastUpdated().getTime();
        const bObj = JSON.parse(bundleFile.getBlob().getDataAsString('UTF-8'));
        const bReports = (bObj && Array.isArray(bObj.reports)) ? bObj.reports : [];
        const bFiles = (bObj && Array.isArray(bObj.files)) ? bObj.files : [];
        bFiles.forEach(function (fn) { bundledFiles[fn] = true; });
        bReports.forEach(function (rep) {
          if (rep && typeof rep === 'object' && rep.session_id) {
            bySessionId[String(rep.session_id)] = rep;
            bundledFiles['report_' + rep.session_id + '.json'] = true;
          }
        });
        loadMode = 'bundle';
      } catch (e) {
        bundleFile = null;
      }
    }

    // Incremental patch: only download individual report_*.json if bundle is missing, file not in bundle,
    // or file was modified >5s after bundle (e.g. cloud Gemini review or manual Drive upload).
    reportFiles.forEach(function (rf) {
      if (bundleFile && bundledFiles[rf.name] && rf.mtime <= bundleMtime + 5000) {
        return;
      }
      try {
        const rep = JSON.parse(rf.file.getBlob().getDataAsString('UTF-8'));
        if (rep && typeof rep === 'object') {
          rep._drive_file = rf.name;
          const sid = String(rep.session_id || rf.name);
          bySessionId[sid] = rep;
        }
      } catch (e) {}
    });

    reports = Object.keys(bySessionId).map(function (k) { return bySessionId[k]; });
  }

  reports.sort(function (a, b) {
    const diff = reportSortEpochMs_(b, tz) - reportSortEpochMs_(a, tz);
    return diff || String(b.session_id || b.date || '').localeCompare(String(a.session_id || a.date || ''));
  });
  const totalReportsCount = reports.length;
  const trimmedReports = reports.slice(0, maxBootstrapReports);

  const rawLogs = [];
  const agyQueueActivities = {};
  if (rootFolder) {
    const metaFileObj = readJsonFileIfPresent_(rootFolder, 'raw_logs_meta.json');
    const metaCache = (metaFileObj && metaFileObj.items && typeof metaFileObj.items === 'object') ? metaFileObj.items : {};
    let metaDirty = false;

    const queueObj = readJsonFileIfPresent_(rootFolder, 'agy_queue.json');
    const queueByFile = {};
    const queueBySid = {};
    if (queueObj && Array.isArray(queueObj.items)) {
      queueObj.items.forEach(function (qi) {
        if (!qi || typeof qi !== 'object') return;
        const qs = String(qi.status || '');
        if (qi.filename) queueByFile[String(qi.filename)] = qs;
        if (qi.session_id) {
          queueBySid[String(qi.session_id)] = qs;
          if (qi.kind === 'activity' || qi.kind === 'overall') agyQueueActivities[String(qi.session_id)] = qs;
        }
        if (qi.activity_id) agyQueueActivities[String(qi.activity_id)] = qs;
      });
    }

    const rawCandidates = [];
    const it = rootFolder.getFiles();
    while (it.hasNext()) {
      const f = it.next();
      const name = f.getName();
      if (!/^pf550_(ble|curves)_.*\.json$/i.test(name)) continue;
      rawCandidates.push({
        file: f,
        id: f.getId(),
        name: name,
        size_kb: Math.round(f.getSize() / 1024),
        mtime: f.getLastUpdated().getTime(),
        updated_at: Utilities.formatDate(f.getLastUpdated(), tz, 'yyyy-MM-dd HH:mm'),
        updated_at_iso: f.getLastUpdated().toISOString(),
      });
    }
    rawCandidates.sort(function (a, b) {
      return (b.mtime - a.mtime) || String(b.name).localeCompare(String(a.name));
    });

    // Prune stale entries from raw_logs_meta.json whose files no longer exist in Drive
    const liveIds = {};
    rawCandidates.forEach(function (rc) { liveIds[rc.id] = true; });
    Object.keys(metaCache).forEach(function (cid) {
      if (!liveIds[cid]) {
        delete metaCache[cid];
        metaDirty = true;
      }
    });

    rawCandidates.slice(0, 40).forEach(function (rc) {
      const cached = metaCache[rc.id];
      let meta = null;
      if (cached && cached.v === 4 && cached.mtime === rc.mtime && cached.summary) {
        meta = cached.summary;
      } else {
        try {
          const rawObj = JSON.parse(rc.file.getBlob().getDataAsString('UTF-8'));
          meta = summarizeRawLogObj_(rawObj, rc.name, rc.updated_at, tz);
          metaCache[rc.id] = { v: 4, mtime: rc.mtime, name: rc.name, summary: meta };
          metaDirty = true;
        } catch (e) {
          meta = summarizeRawLogObj_(null, rc.name, rc.updated_at, tz);
        }
      }

      const sid = meta && meta.session_id ? String(meta.session_id) : '';
      const matchedRep = findMatchedReport_(meta, rc.name, reports);
      const matchedSid = matchedRep ? String(matchedRep.session_id || '') : '';
      let reportStatus = 'pending';
      let aiEngine = '';
      if (matchedRep) {
        const hasEd = matchedRep.ai_coach_editions && (matchedRep.ai_coach_editions.standard || matchedRep.ai_coach_editions.strict);
        const hasAi = Boolean(matchedRep.ai_coach && typeof matchedRep.ai_coach === 'object' && Object.keys(matchedRep.ai_coach).length);
        if (hasEd || hasAi) {
          reportStatus = 'reviewed';
          const aiObj = (matchedRep.ai_coach_editions && (matchedRep.ai_coach_editions.standard || matchedRep.ai_coach_editions.strict)) || matchedRep.ai_coach || {};
          aiEngine = String(aiObj.engine || 'AI');
        } else {
          reportStatus = 'quant_only';
        }
      }
      const qStatus = queueByFile[rc.name] || (sid ? queueBySid[sid] : '') || (matchedSid ? queueBySid[matchedSid] : '') || '';

      rawLogs.push({
        name: rc.name,
        size_kb: rc.size_kb,
        updated_at: rc.updated_at,
        updated_at_iso: rc.updated_at_iso,
        session_id: sid,
        matched_session_id: matchedSid,
        started_at: meta.started_at || rc.updated_at,
        started_at_iso: meta.started_at_iso || '',
        started_date: meta.started_date || rc.updated_at.slice(0, 10),
        started_hm: meta.started_hm || rc.updated_at.slice(11, 16),
        clock_status: meta.clock_status || (/_unchecked\.json$/i.test(rc.name) ? 'unchecked' : (/_notime\.json$/i.test(rc.name) ? 'unsynced' : 'trusted')),
        distance_m: meta.distance_m || 0,
        duration_s: meta.duration_s || 0,
        duration_str: meta.duration_str || '',
        avg_watts: meta.avg_watts || 0,
        avg_pace_str: meta.avg_pace_str || '',
        avg_hr: meta.avg_hr || 0,
        avg_spm: meta.avg_spm || 0,
        stroke_count: meta.stroke_count || 0,
        rpe: meta.rpe !== undefined ? meta.rpe : null,
        user_note: meta.user_note || '',
        report_status: reportStatus,
        ai_engine: aiEngine,
        agy_queue_status: qStatus,
      });
    });

    rawLogs.sort(function (a, b) {
      const diff = rawLogSortEpochMs_(b, tz) - rawLogSortEpochMs_(a, tz);
      if (diff) return diff;
      const uDiff = (Date.parse(b.updated_at_iso || '') || 0) - (Date.parse(a.updated_at_iso || '') || 0);
      return uDiff || String(b.name || '').localeCompare(String(a.name || ''));
    });

    if (metaDirty) {
      try {
        upsertJsonFile_(rootFolder, 'raw_logs_meta.json', {
          updated_at: new Date().toISOString(),
          items: metaCache,
        });
      } catch (e) {}
    }
  }

  return {
    ok: true,
    load_mode: loadMode,
    load_ms: Date.now() - t0,
    loaded_at: new Date().toISOString(),
    folders: dirs,
    has_gemini_key: Boolean((props.getProperty('GEMINI_API_KEY') || '').trim()),
    gemini_model: (props.getProperty('GEMINI_MODEL') || DEFAULT_GEMINI_MODEL).trim() || DEFAULT_GEMINI_MODEL,
    wellness_context: wellnessContext,
    reports_total: totalReportsCount,
    reports: trimmedReports,
    raw_logs: rawLogs.slice(0, 15),
    agy_queue_activities: agyQueueActivities,
  };
}

/**
 * Frontend RPC: trigger an immediate cloud Intervals.icu + Garmin wellness sync.
 */
function syncWellnessNow() {
  syncWellnessDaily();
  const dirs = getCoachFolders_();
  const wellnessFolder = findFolderCached_(dirs.wellnessPath);
  return {
    ok: true,
    wellness_context: readJsonFileIfPresent_(wellnessFolder, 'wellness_context.json'),
  };
}

/**
 * Frontend RPC: upload a raw BLE log or report JSON directly into Google Drive
 * inside the Google-authenticated private Coach Web App.
 */
function uploadRowingLog(filename, contentText) {
  const safeName = String(filename || '').trim();
  const isReport = safeName.indexOf('..') < 0 && /^report_[a-zA-Z0-9._-]{3,100}\.json$/.test(safeName);
  const isRaw = safeName.indexOf('..') < 0 && /^pf550_[a-zA-Z0-9._-]{3,100}\.(json|csv|log)$/.test(safeName);
  if (!isReport && !isRaw) {
    throw new Error('不支持的文件名格式（仅支持 pf550_*.json/csv/log 或 report_*.json）');
  }
  const body = String(contentText || '');
  if (!body || body.length > 8 * 1024 * 1024) {
    throw new Error('文件内容为空或超过 8MB 上限');
  }
  if (/\.json$/i.test(safeName)) {
    try { JSON.parse(body); } catch (je) {
      throw new Error('上传的 JSON 文件格式无效');
    }
  }
  const dirs = getCoachFolders_();
  const targetPath = isReport ? dirs.reportsPath : dirs.rootPath;
  const folder = ensureFolderPath_(targetPath);
  const it = folder.getFilesByName(safeName);
  if (it.hasNext()) {
    it.next().setContent(body);
  } else {
    folder.createFile(safeName, body, MimeType.PLAIN_TEXT);
  }
  return { ok: true, folder: targetPath, filename: safeName, bytes: body.length, is_report: isReport };
}

/**
 * Frontend RPC: fetch per-stroke raw/pm5 force curves from the archived raw JSON
 * in Google Drive so the Private Coach UI can inspect every stroke interactively.
 */
function getRawRowingStrokes(rawFilename, sessionId) {
  const dirs = getCoachFolders_();
  const rootFolder = findFolderCached_(dirs.rootPath);
  if (!rootFolder) {
    return { ok: false, error: '未在 Drive 中找到划船机根目录：' + dirs.rootPath };
  }

  let file = null;
  const safeName = String(rawFilename || '').trim();
  if (safeName && safeName.indexOf('..') < 0 && /^pf550_[a-zA-Z0-9._-]+\.json$/i.test(safeName)) {
    const it = rootFolder.getFilesByName(safeName);
    if (it.hasNext()) file = it.next();
  }

  if (!file && sessionId) {
    const bk = extractBoardKey_(String(sessionId));
    if (bk) {
      const targetUpper = bk.toUpperCase();
      const itAll = rootFolder.getFiles();
      while (itAll.hasNext()) {
        const f = itAll.next();
        const nm = f.getName();
        if (!/^pf550_(ble|curves|board)_.*\.json$/i.test(nm)) continue;
        if (nm.toUpperCase().indexOf(targetUpper) >= 0) {
          file = f;
          break;
        }
      }
    }
  }

  if (!file) {
    return { ok: false, error: '未在 Drive 中找到对应原始曲线文件' };
  }

  let obj = null;
  try {
    obj = JSON.parse(file.getBlob().getDataAsString('UTF-8'));
  } catch (e) {
    return { ok: false, error: '原始曲线 JSON 解析失败：' + (e.message || e) };
  }

  const strokes = Array.isArray(obj) ? obj : (obj && Array.isArray(obj.strokes) ? obj.strokes : []);
  const curves = {};
  for (let i = 0; i < strokes.length; i++) {
    const s = strokes[i];
    if (!s || typeof s !== 'object') continue;
    const id = String(s.id != null ? s.id : (i + 1));
    const raw = Array.isArray(s.rawPts) ? s.rawPts.map(function (v) { return Math.round(Number(v) || 0); }) : [];
    const pm5 = (raw.length >= 2) ? [] : (Array.isArray(s.pm5Pts) ? s.pm5Pts.map(function (v) { return Math.round(Number(v) || 0); }) : []);
    curves[id] = {
      raw: raw,
      pm5: pm5,
      gap: Number(s.pm5Gap || 0),
      interp: Number(s.pm5Interp || 0),
    };
  }
  return {
    ok: true,
    filename: file.getName(),
    count: strokes.length,
    curves: curves,
  };
}

function compactObj_(obj, keys) {
  const out = {};
  if (!obj || typeof obj !== 'object') return out;
  keys.forEach(function (k) {
    const v = obj[k];
    if (v !== null && v !== undefined && v !== '') out[k] = v;
  });
  return out;
}

function compressRanges_(ids, maxRanges) {
  if (!Array.isArray(ids) || !ids.length) return [];
  const uniq = Array.from(new Set(ids)).sort(function (a, b) { return a - b; });
  const ranges = [];
  let start = uniq[0], prev = uniq[0];
  for (let i = 1; i < uniq.length; i++) {
    const cur = uniq[i];
    if (cur === prev + 1) { prev = cur; continue; }
    ranges.push(start === prev ? String(start) : (start + '-' + prev));
    start = cur; prev = cur;
  }
  ranges.push(start === prev ? String(start) : (start + '-' + prev));
  return ranges.slice(0, maxRanges || 15);
}

function auditRowingStrokes_(strokeSeries, featuredCurves) {
  const total = strokeSeries.length;
  const zeroIds = [];
  const activeWatts = [];
  const peakPosVals = [];
  const dipStreaks = [];
  const dipCandidates = [];
  let curStart = null, curEnd = null, curCount = 0, curMaxDip = 0;

  for (let i = 0; i < total; i++) {
    const st = strokeSeries[i];
    if (!st || typeof st !== 'object') continue;
    const sid = isFinite(Number(st.id)) ? Number(st.id) : (i + 1);
    const w = num_(st.w);
    if (w === null || w <= 0) {
      zeroIds.push(sid);
    } else {
      activeWatts.push(w);
      const pp = num_(st.peakPos);
      if (pp !== null && pp > 0) peakPosVals.push(pp);
    }
    const dip = num_(st.dip) || 0;
    if (dip > 0) {
      dipCandidates.push({
        id: sid, m: st.m, w: st.w, spm: st.spm, hr: st.hr,
        peakPos: st.peakPos, dip: round_(dip, 2), rms: st.rms,
      });
    }
    if (dip >= 3.0) {
      if (curStart === null) {
        curStart = sid; curEnd = sid; curCount = 1; curMaxDip = dip;
      } else {
        curEnd = sid; curCount++;
        if (dip > curMaxDip) curMaxDip = dip;
      }
    } else {
      if (curCount >= 3) {
        dipStreaks.push({ start_id: curStart, end_id: curEnd, count: curCount, max_dip_pct: round_(curMaxDip, 2) });
      }
      curStart = null; curEnd = null; curCount = 0; curMaxDip = 0;
    }
  }
  if (curCount >= 3) {
    dipStreaks.push({ start_id: curStart, end_id: curEnd, count: curCount, max_dip_pct: round_(curMaxDip, 2) });
  }
  dipStreaks.sort(function (a, b) {
    return (b.count - a.count) || (b.max_dip_pct - a.max_dip_pct) || (a.start_id - b.start_id);
  });
  dipCandidates.sort(function (a, b) { return (b.dip - a.dip) || (a.id - b.id); });

  const audit = {
    total_strokes: total,
    active_strokes: activeWatts.length,
    zero_watt_count: zeroIds.length,
    zero_watt_ranges: compressRanges_(zeroIds, 15),
  };
  if (activeWatts.length >= 2) {
    const meanW = activeWatts.reduce(function (a, b) { return a + b; }, 0) / activeWatts.length;
    const varW = activeWatts.reduce(function (a, b) { return a + Math.pow(b - meanW, 2); }, 0) / activeWatts.length;
    const stdW = Math.sqrt(varW);
    audit.active_watts_std = round_(stdW, 1);
    if (meanW > 0) audit.active_watts_cv_pct = round_((stdW / meanW) * 100, 1);
  }
  if (peakPosVals.length) {
    audit.peak_pos_p10_p50_p90 = [
      round_(pct_(peakPosVals, 10), 1),
      round_(pct_(peakPosVals, 50), 1),
      round_(pct_(peakPosVals, 90), 1),
    ];
  }
  if (dipStreaks.length) audit.dip_streaks = dipStreaks.slice(0, 8);
  if (dipCandidates.length) audit.worst_dip_strokes = dipCandidates.slice(0, 5);
  if (Array.isArray(featuredCurves) && featuredCurves.length) {
    const fcKeys = ['role', 'id', 'meters', 'watts', 'spm', 'hr', 'peak', 'ratio', 'peak_pos_pct', 'mid_rms_pct', 'max_dip_pct', 'max_dip_pos_pct', 'gap', 'interp'];
    audit.featured_strokes = featuredCurves
      .filter(function (fc) { return fc && typeof fc === 'object'; })
      .map(function (fc) { return compactObj_(fc, fcKeys); });
  }
  return audit;
}

function auditTimeSeries_(timeSeries) {
  const n = timeSeries.length;
  const audit = { samples: n };
  if (!n) return audit;
  const mid = Math.floor(n / 2);
  const first = timeSeries.slice(0, mid);
  const second = timeSeries.slice(mid);
  function avgKey(arr, k) {
    return avg_(arr.map(function (r) { return r && typeof r === 'object' ? num_(r[k]) : null; }));
  }
  const fhHr = avgKey(first, 'hr'), shHr = avgKey(second, 'hr');
  const fhW = avgKey(first, 'w'), shW = avgKey(second, 'w');
  if (fhHr !== null) audit.first_half_avg_hr = round_(fhHr, 1);
  if (shHr !== null) audit.second_half_avg_hr = round_(shHr, 1);
  if (fhW !== null) audit.first_half_avg_w = round_(fhW, 1);
  if (shW !== null) audit.second_half_avg_w = round_(shW, 1);

  const wVals = timeSeries.map(function (r) { return r && typeof r === 'object' ? num_(r.w) : null; }).filter(function (v) { return v !== null; });
  if (wVals.length) {
    const zW = wVals.filter(function (v) { return v <= 0; }).length;
    audit.zero_power_pct = round_((zW / wVals.length) * 100, 1);
    const activeW = wVals.filter(function (v) { return v > 0; });
    if (activeW.length >= 2) {
      const mW = activeW.reduce(function (a, b) { return a + b; }, 0) / activeW.length;
      const vW = activeW.reduce(function (a, b) { return a + Math.pow(b - mW, 2); }, 0) / activeW.length;
      audit.active_watts_std = round_(Math.sqrt(vW), 1);
    }
  }
  const cVals = timeSeries.map(function (r) { return r && typeof r === 'object' ? num_(r.cad) : null; }).filter(function (v) { return v !== null; });
  if (cVals.length) {
    const zC = cVals.filter(function (v) { return v <= 0; }).length;
    audit.zero_cadence_pct = round_((zC / cVals.length) * 100, 1);
  }
  return audit;
}

function auditOverallDaily_(timeSeries) {
  const rows = (Array.isArray(timeSeries) ? timeSeries : []).filter(function (r) {
    return r && typeof r === 'object';
  });
  const audit = { days: rows.length };
  if (!rows.length) return audit;

  const restDates = [];
  let multiSessionDays = 0;
  let peakLoadDay = null;
  let peakLoadVal = 0;
  let lowestHrvDay = null;
  let lowestHrvVal = null;
  let shortSleepDays = 0;
  let shortTotalSleepDays = 0;
  let napDays = 0;
  let totalNapH = 0;
  let minSleepDay = null;
  let minSleepVal = null;

  rows.forEach(function (r) {
    const dateStr = String(r.date || '');
    const loadVal = num_(r.load);
    const sports = Array.isArray(r.sports) ? r.sports : [];

    if ((loadVal === null || loadVal <= 0) && !sports.length) {
      if (dateStr) restDates.push(dateStr);
    }
    if (sports.length >= 2) multiSessionDays++;

    if (loadVal !== null && loadVal > 0 && loadVal > peakLoadVal) {
      peakLoadVal = loadVal;
      peakLoadDay = { date: dateStr, load: round_(loadVal, 1), sports: sports };
    }

    const hrvVal = num_(r.hrv);
    if (hrvVal !== null && hrvVal > 0) {
      if (lowestHrvVal === null || hrvVal < lowestHrvVal) {
        lowestHrvVal = hrvVal;
        const cand = { date: dateStr, hrv: round_(hrvVal, 1) };
        const rhrVal = num_(r.rhr);
        if (rhrVal !== null) cand.rhr = round_(rhrVal, 1);
        const bbVal = num_(r.bb_hi);
        if (bbVal !== null) cand.bb_hi = round_(bbVal, 1);
        lowestHrvDay = cand;
      }
    }

    const napVal = num_(r.nap_h);
    if (napVal !== null && napVal > 0) {
      napDays++;
      totalNapH += napVal;
    }

    const sleepVal = num_(r.sleep_h);
    if (sleepVal !== null && sleepVal > 0) {
      if (sleepVal < 7.0) shortSleepDays++;
      if ((sleepVal + (napVal || 0)) < 7.0) shortTotalSleepDays++;
      if (minSleepVal === null || sleepVal < minSleepVal) {
        minSleepVal = sleepVal;
        minSleepDay = { date: dateStr, sleep_h: round_(sleepVal, 2) };
      }
    }
  });

  audit.rest_days = restDates.length;
  if (restDates.length) audit.rest_dates = restDates;
  audit.multi_session_days = multiSessionDays;
  if (peakLoadDay !== null) audit.peak_load_day = peakLoadDay;
  if (lowestHrvDay !== null) audit.lowest_hrv_day = lowestHrvDay;
  audit.short_sleep_days = shortSleepDays;
  if (napDays > 0) {
    audit.nap_days = napDays;
    audit.total_nap_h = round_(totalNapH, 2);
    audit.short_total_sleep_days = shortTotalSleepDays;
  }
  if (minSleepDay !== null) audit.min_sleep_day = minSleepDay;
  return audit;
}

function buildCloudAiBrief_(rep, wellnessCtx, wellnessBase, indexObj) {
  const sport = String(rep.sport || 'rowing');
  const sid = String(rep.session_id || '');
  const brief = {
    schema_version: 'pf550_ai_brief_v1',
    session: compactObj_(rep, ['session_id', 'sport', 'sport_label', 'date', 'time_range', 'activity_name', 'data_source']),
  };
  if (!brief.session.sport) brief.session.sport = sport;
  if (rep.summary) brief.summary = rep.summary;
  ['biomechanics', 'sport_metrics', 'firmware_health', 'scores_baseline'].forEach(function (k) {
    if (rep[k] !== undefined && rep[k] !== null) brief[k] = rep[k];
  });
  if (Array.isArray(rep.splits) && rep.splits.length) brief.splits = rep.splits.slice(0, 24);

  if (sport === 'overall' && Array.isArray(rep.time_series) && rep.time_series.length) {
    const dtKeys = ['date', 'ctl', 'atl', 'tsb', 'hrv', 'rhr', 'sleep_h', 'nap_h', 'bb_hi', 'load', 'sports'];
    brief.daily_trend = rep.time_series.slice(-31).filter(function (row) {
      return row && typeof row === 'object';
    }).map(function (row) {
      return compactObj_(row, dtKeys);
    });
    brief.strict_audit = auditOverallDaily_(rep.time_series);
  } else if (Array.isArray(rep.stroke_series) && rep.stroke_series.length) {
    brief.strict_audit = auditRowingStrokes_(rep.stroke_series, rep.featured_curves);
  } else if (Array.isArray(rep.time_series) && rep.time_series.length) {
    brief.strict_audit = auditTimeSeries_(rep.time_series);
  }

  const wOut = {};
  if (wellnessCtx && typeof wellnessCtx === 'object') {
    if (wellnessCtx.synced_at) wOut.synced_at = wellnessCtx.synced_at;
    if (wellnessCtx.current_readiness) wOut.current_readiness = wellnessCtx.current_readiness;
    if (Array.isArray(wellnessCtx.recent_activities) && wellnessCtx.recent_activities.length) {
      const refStr = String(rep.date || '').slice(0, 10);
      const refMs = refStr ? Date.parse(refStr + 'T00:00:00Z') : NaN;
      const filtered = wellnessCtx.recent_activities.filter(function (a) {
        if (!a || typeof a !== 'object') return false;
        if (!isFinite(refMs) || !a.date) return true;
        const aMs = Date.parse(String(a.date).slice(0, 10) + 'T00:00:00Z');
        if (!isFinite(aMs)) return true;
        const d = (refMs - aMs) / 86400000;
        return d >= -1 && d <= 7;
      }).sort(function (a, b) {
        return String(b.start_local || b.date || '').localeCompare(String(a.start_local || a.date || ''));
      });
      const actKeys = ['date', 'type', 'name', 'moving_min', 'distance_m', 'avg_hr', 'avg_watts', 'load', 'calories'];
      if (filtered.length) {
        wOut.recent_7d_activities = filtered.slice(0, 10).map(function (a) {
          const row = compactObj_(a, actKeys);
          const lv = num_(row.load);
          if (lv !== null) row.load = round_(lv, 1);
          return row;
        });
      }
    }
  }
  if (wellnessBase && wellnessBase.windows && typeof wellnessBase.windows === 'object') {
    const bKeys = ['total_hours', 'total_load', 'rhr', 'hrv', 'sleep_h', 'steps', 'body_battery_high_avg', 'ctl', 'weight_kg'];
    const bOut = {};
    ['d30', 'd90'].forEach(function (wk) {
      if (wellnessBase.windows[wk] && typeof wellnessBase.windows[wk] === 'object') {
        const cw = compactObj_(wellnessBase.windows[wk], bKeys);
        if (Object.keys(cw).length) bOut[wk] = cw;
      }
    });
    if (Object.keys(bOut).length) wOut.baseline = bOut;
  }
  if (Object.keys(wOut).length) brief.wellness = wOut;

  if (indexObj && Array.isArray(indexObj.reports)) {
    const isOverall = sport === 'overall';
    const limit = isOverall ? 8 : 5;
    const hKeys = ['sport', 'date', 'session_id', 'distance_m', 'duration_str', 'avg_watts', 'avg_pace_str', 'avg_spm', 'avg_hr', 'watts_per_hr', 'smooth_rate_pct', 'training_load', 'overall_score', 'strict_score', 'headline'];
    const matches = [];
    for (let i = 0; i < indexObj.reports.length; i++) {
      const it = indexObj.reports[i];
      if (!it || typeof it !== 'object') continue;
      const iSp = String(it.sport || 'rowing');
      const iSid = String(it.session_id || '');
      if (iSid === sid) continue;
      if (!isOverall && iSp !== sport) continue;
      const row = compactObj_(it, hKeys);
      if (!row.sport) row.sport = iSp;
      matches.push(row);
      if (matches.length >= limit) break;
    }
    if (matches.length) brief.recent_same_sport = matches;
  }
  return brief;
}

function callGeminiWithRetry_(apiKey, candidateModels, prompt) {
  const seen = {};
  const models = [];
  candidateModels.forEach(function (m) {
    const clean = String(m || '').trim().replace(/^models\//i, '');
    if (clean && !seen[clean]) { seen[clean] = true; models.push(clean); }
  });

  const errors = [];
  let totalAttempts = 0;
  for (let mi = 0; mi < models.length; mi++) {
    const model = models[mi];
    const url = 'https://generativelanguage.googleapis.com/v1beta/models/' + encodeURIComponent(model) + ':generateContent?key=' + encodeURIComponent(apiKey);
    for (let attempt = 1; attempt <= 2; attempt++) {
      totalAttempts++;
      const resp = UrlFetchApp.fetch(url, {
        method: 'post',
        contentType: 'application/json',
        payload: JSON.stringify({
          contents: [{ parts: [{ text: prompt }] }],
          generationConfig: { responseMimeType: 'application/json', temperature: 0.35, maxOutputTokens: 8192 },
        }),
        muteHttpExceptions: true,
      });
      const code = resp.getResponseCode();
      const rawText = resp.getContentText() || '';
      if (code >= 200 && code < 300) {
        const body = JSON.parse(rawText);
        const cand0 = body && body.candidates && body.candidates[0] ? body.candidates[0] : null;
        const finishReason = cand0 && cand0.finishReason ? String(cand0.finishReason) : '';
        const parts = (cand0 && cand0.content && Array.isArray(cand0.content.parts)) ? cand0.content.parts : [];
        let text = parts
          .filter(function (p) { return p && !p.thought && p.text; })
          .map(function (p) { return String(p.text); })
          .join('')
          .trim();
        if (!text && parts.length) {
          text = parts
            .filter(function (p) { return p && p.text; })
            .map(function (p) { return String(p.text); })
            .join('')
            .trim();
        }
        if (!text) {
          errors.push(model + ': empty response' + (finishReason ? ' (' + finishReason + ')' : ''));
          break;
        }
        const cleanText = stripJsonFence_(text);
        try {
          const parsedObj = JSON.parse(cleanText);
          return { text: cleanText, parsed: parsedObj, model: model, attempts: totalAttempts };
        } catch (parseErr) {
          const tag = finishReason === 'MAX_TOKENS' ? 'MAX_TOKENS truncated JSON' : ('JSON parse error: ' + String(parseErr && parseErr.message || parseErr));
          errors.push(model + ' attempt ' + attempt + ': ' + tag);
          if (attempt < 2) {
            Utilities.sleep(1000);
            continue;
          }
          break;
        }
      }

      let detail = '';
      try {
        const errBody = JSON.parse(rawText);
        detail = (errBody && errBody.error && errBody.error.message) ? String(errBody.error.message) : '';
      } catch (e) {
        detail = rawText.replace(/\s+/g, ' ').trim();
      }
      if (detail.length > 180) detail = detail.slice(0, 180) + '...';
      errors.push('HTTP ' + code + ' (' + model + ')' + (detail ? ': ' + detail : ''));

      if ((code === 503 || code === 429) && mi < models.length - 1) {
        Utilities.sleep(1500);
        break;
      }
      if ((code === 503 || code === 429) && attempt < 2) {
        Utilities.sleep(2000);
        continue;
      }
      break;
    }
  }
  throw new Error('Gemini 失败 — ' + errors.join(' | '));
}

function getSportScoreKeys_(sport, scoresBaseline) {
  const map = {
    rowing: ['overall', 'catch', 'smoothness', 'pacing', 'efficiency'],
    cycling: ['overall', 'power_discipline', 'aerobic_efficiency', 'cadence_control', 'pacing'],
    running: ['overall', 'pacing', 'aerobic_efficiency', 'cadence_form', 'zone_discipline'],
    swimming: ['overall', 'efficiency', 'pacing', 'stroke_stability', 'density'],
    other: ['overall', 'zone_control', 'duration_volume', 'hr_stability', 'recovery_fit'],
    overall: ['overall', 'load_balance', 'recovery', 'polarization', 'consistency'],
  };
  const sp = String(sport || 'rowing');
  if (map[sp]) return map[sp];
  if (scoresBaseline && typeof scoresBaseline === 'object') {
    const ks = Object.keys(scoresBaseline);
    if (ks.length) return ks;
  }
  return map.rowing;
}

function stripJsonFence_(text) {
  let s = String(text || '').trim();
  if (s.indexOf('```') === 0) {
    const nl = s.indexOf('\n');
    if (nl >= 0) s = s.slice(nl + 1).trim();
    if (s.slice(-3) === '```') s = s.slice(0, -3).trim();
  }
  if (s && (s[0] !== '{' || s[s.length - 1] !== '}')) {
    const first = s.indexOf('{');
    const last = s.lastIndexOf('}');
    if (first >= 0 && last > first) {
      s = s.slice(first, last + 1).trim();
    }
  }
  return s;
}

function fmtPace_(sec) {
  if (!sec || !isFinite(sec) || sec <= 0) return '';
  const s = Math.round(sec);
  return Math.floor(s / 60) + ':' + ('0' + (s % 60)).slice(-2);
}

function fmtDur_(sec) {
  if (!sec || !isFinite(sec) || sec <= 0) return '';
  const s = Math.round(sec);
  const h = Math.floor(s / 3600);
  const m = Math.floor((s % 3600) / 60);
  const rem = s % 60;
  return h > 0 ? (h + ':' + ('0' + m).slice(-2) + ':' + ('0' + rem).slice(-2)) : (m + ':' + ('0' + rem).slice(-2));
}

function pad3_(n) {
  const s = String(Math.max(0, Math.floor(Number(n) || 0)));
  return s.length >= 3 ? s : ('000' + s).slice(-3);
}

function extractBoardKey_(str) {
  const m = String(str || '').match(/B(\d+)_S(\d+)/i);
  if (!m) return '';
  return 'B' + pad3_(m[1]) + '_S' + pad3_(m[2]);
}

function findMatchedReport_(meta, fileName, reportsList) {
  if (!Array.isArray(reportsList) || !reportsList.length) return null;
  const sid = meta && meta.session_id ? String(meta.session_id) : '';
  const bk = extractBoardKey_(sid || fileName);
  const dM = Number((meta && meta.distance_m) || 0);
  const sCnt = Number((meta && meta.stroke_count) || 0);
  const dtStr = String((meta && meta.started_date) || '');

  // Tier 1: exact session_id match
  if (sid) {
    for (let i = 0; i < reportsList.length; i++) {
      if (String(reportsList[i].session_id || '') === sid) return reportsList[i];
    }
  }
  // Tier 2: hardware monotonic Bxxx_Sxxx primary key match (guard with distance if both present)
  if (bk) {
    for (let i = 0; i < reportsList.length; i++) {
      const r = reportsList[i];
      const rBk = extractBoardKey_(r.session_id || (r.source_files && r.source_files.json));
      if (rBk !== bk) continue;
      const rDist = Number((r.summary && r.summary.distance_m) || 0);
      if (dM > 0 && rDist > 0 && Math.abs(dM - rDist) > 20) continue;
      return r;
    }
  }
  // Tier 3: exact source filename OR same-day rowing distance+strokes fingerprint
  for (let i = 0; i < reportsList.length; i++) {
    const r = reportsList[i];
    if (r.source_files && r.source_files.json && String(r.source_files.json) === String(fileName)) return r;
    if (String(r.sport || 'rowing') !== 'rowing') continue;
    const rDist = Number((r.summary && r.summary.distance_m) || 0);
    const rStrokes = Number((r.summary && r.summary.stroke_count) || 0);
    if (dtStr && String(r.date || '') === dtStr && dM > 0 && Math.abs(rDist - dM) <= 5 && sCnt > 0 && Math.abs(rStrokes - sCnt) <= 2) {
      return r;
    }
  }
  return null;
}

function parseStampFromFilename_(fileName) {
  const m = String(fileName || '').match(/(\d{4})(\d{2})(\d{2})_(\d{2})(\d{2})(\d{2})/);
  if (!m) return null;
  return {
    datePart: m[1] + m[2] + m[3],
    dateIso: m[1] + '-' + m[2] + '-' + m[3],
    hm: m[4] + ':' + m[5],
    full: m[1] + '-' + m[2] + '-' + m[3] + ' ' + m[4] + ':' + m[5],
  };
}

function summarizeRawLogObj_(rawObj, fileName, fallbackUpdatedAt, tz) {
  const fnStamp = parseStampFromFilename_(fileName);
  const fb = String(fallbackUpdatedAt || '');
  let startedDate = fnStamp ? fnStamp.dateIso : fb.slice(0, 10);
  let startedHm = fnStamp ? fnStamp.hm : fb.slice(11, 16);
  let startedAt = (startedDate && startedHm) ? (startedDate + ' ' + startedHm) : fb;
  let datePart = startedDate.replace(/-/g, '');

  const bs = (rawObj && rawObj.board_session && typeof rawObj.board_session === 'object') ? rawObj.board_session : {};
  const strokes = (rawObj && Array.isArray(rawObj.strokes)) ? rawObj.strokes : [];

  let expMs = NaN;
  const expStr = (rawObj && rawObj.exportedAt) ? String(rawObj.exportedAt).trim() : '';
  if (expStr && /(?:Z|[+-]\d{2}:?\d{2})$/i.test(expStr)) {
    const parsedExp = Date.parse(expStr);
    if (isFinite(parsedExp)) expMs = parsedExp;
  }

  let startedAtIso = '';
  let startEpoch = Number(bs.start_epoch_s || bs.started_at || 0);
  if (isFinite(startEpoch) && startEpoch >= 1700000000) {
    const refMs = isFinite(expMs) ? expMs : Date.now();
    if (startEpoch * 1000 > refMs + 5 * 60 * 1000) {
      const tzQhr = Number(bs.tz_qhr);
      const offSec = (isFinite(tzQhr) && tzQhr !== -128 && tzQhr !== -127) ? (tzQhr * 900) : (8 * 3600);
      if (offSec > 0 && (startEpoch - offSec) * 1000 <= refMs + 5 * 60 * 1000 && (startEpoch - offSec) >= 1700000000) {
        startEpoch = startEpoch - offSec;
      } else {
        const diffMs = startEpoch * 1000 - refMs;
        if (Math.abs(diffMs - 8 * 3600000) < 3 * 3600000) {
          startEpoch = startEpoch - 8 * 3600;
        } else {
          startEpoch = Math.round(refMs / 1000);
        }
      }
    }
    const dtObj = new Date(startEpoch * 1000);
    startedAtIso = dtObj.toISOString();
    startedDate = Utilities.formatDate(dtObj, tz || DEFAULT_TZ, 'yyyy-MM-dd');
    startedHm = Utilities.formatDate(dtObj, tz || DEFAULT_TZ, 'HH:mm');
    startedAt = startedDate + ' ' + startedHm;
    datePart = Utilities.formatDate(dtObj, tz || DEFAULT_TZ, 'yyyyMMdd');
  } else if (typeof bs.started_at === 'string' && /(?:Z|[+-]\d{2}:?\d{2})$/i.test(bs.started_at.trim())) {
    startedAtIso = bs.started_at.trim();
  } else if (isFinite(expMs)) {
    const dtObj = new Date(expMs);
    startedAtIso = dtObj.toISOString();
    startedDate = Utilities.formatDate(dtObj, tz || DEFAULT_TZ, 'yyyy-MM-dd');
    startedHm = Utilities.formatDate(dtObj, tz || DEFAULT_TZ, 'HH:mm');
    startedAt = startedDate + ' ' + startedHm;
    datePart = Utilities.formatDate(dtObj, tz || DEFAULT_TZ, 'yyyyMMdd');
  }

  let sessionId = '';
  if (bs.boot_seq !== undefined && bs.session_id !== undefined && Number(bs.session_id) > 0) {
    sessionId = datePart + '_B' + pad3_(bs.boot_seq) + '_S' + pad3_(bs.session_id);
  } else {
    const mBs = String(fileName || '').match(/B(\d+)_S(\d+)/i);
    if (mBs) {
      sessionId = datePart + '_B' + pad3_(mBs[1]) + '_S' + pad3_(mBs[2]);
    } else {
      sessionId = String(fileName || '').replace(/^pf550_(ble|curves)_/i, '').replace(/\.json$/i, '').slice(0, 48);
    }
  }

  const distM = num_(bs.meters) || (strokes.length ? (num_((strokes[strokes.length - 1].meta || {}).meters) || 0) : 0);
  const durS = num_(bs.duration_s) || 0;
  let avgWatts = num_(bs.avg_watts) || 0;
  let avgHr = num_(bs.avg_hr) || 0;
  const strokeCnt = num_(bs.strokes_total) || strokes.length || 0;

  let avgSpm = 0;
  if (strokes.length) {
    const spmArr = strokes.map(function (s) { return num_((s.meta || {}).spm); }).filter(function (v) { return v !== null && v > 0; });
    if (spmArr.length) avgSpm = round_(avg_(spmArr), 1);
    if (!avgWatts) {
      const wArr = strokes.map(function (s) { return num_((s.meta || {}).watts); }).filter(function (v) { return v !== null && v > 0; });
      if (wArr.length) avgWatts = Math.round(avg_(wArr));
    }
    if (!avgHr) {
      const hrArr = strokes.map(function (s) { return num_((s.meta || {}).hr); }).filter(function (v) { return v !== null && v > 0; });
      if (hrArr.length) avgHr = Math.round(avg_(hrArr));
    }
  }
  const paceSec = (distM > 0 && durS > 0) ? (durS / (distM / 500)) : 0;

  const fbObj = (rawObj && rawObj.user_feedback && typeof rawObj.user_feedback === 'object') ? rawObj.user_feedback : {};
  const rpe = num_(fbObj.rpe !== undefined ? fbObj.rpe : (rawObj && rawObj.rpe !== undefined ? rawObj.rpe : null));
  const userNote = String(fbObj.note || (rawObj && (rawObj.user_note || rawObj.note)) || '').trim();

  const clockStatus = String(
    bs.clock_status ||
    (Number(bs.tz_qhr) === -127 || /_unchecked\.json$/i.test(fileName) ? 'unchecked' :
      ((startEpoch >= 1700000000 || fnStamp) ? 'trusted' : 'unsynced'))
  );

  return {
    session_id: sessionId,
    clock_status: clockStatus,
    started_at: startedAt,
    started_at_iso: startedAtIso,
    started_date: startedDate,
    started_hm: startedHm,
    distance_m: Math.round(distM),
    duration_s: Math.round(durS),
    duration_str: fmtDur_(durS),
    avg_watts: Math.round(avgWatts),
    avg_pace_str: fmtPace_(paceSec),
    avg_hr: Math.round(avgHr),
    avg_spm: avgSpm,
    stroke_count: Math.round(strokeCnt),
    rpe: rpe,
    user_note: userNote,
  };
}

function analyzeStrokePts_(pts) {
  if (!Array.isArray(pts) || pts.length < 4) {
    return { peak: 0, ratio: 0, peak_pos_pct: 0, catch_50_pct: 0, max_dip_pct: 0, max_dip_pos_pct: 0, mid_rms_pct: 0 };
  }
  let peak = 0, peakIdx = 0, sum = 0;
  for (let i = 0; i < pts.length; i++) {
    const v = Number(pts[i]) || 0;
    sum += v;
    if (v > peak) { peak = v; peakIdx = i; }
  }
  const avg = sum / pts.length;
  const ratio = avg > 0 ? round_(peak / avg, 2) : 0;
  const denom = Math.max(1, pts.length - 1);
  const peakPosPct = round_((peakIdx / denom) * 100, 1);

  let catchIdx = 0;
  for (let i = 0; i < pts.length; i++) {
    if ((Number(pts[i]) || 0) >= peak * 0.5) { catchIdx = i; break; }
  }
  const catch50Pct = round_((catchIdx / denom) * 100, 1);

  // Mid-stroke dip scan across [10%, 90%]
  let runMax = 0, maxDip = 0, maxDipIdx = 0;
  const iLo = Math.floor(pts.length * 0.1), iHi = Math.ceil(pts.length * 0.9);
  for (let i = iLo; i < iHi; i++) {
    const v = Number(pts[i]) || 0;
    if (v > runMax) runMax = v;
    else if (peak > 0) {
      const dip = ((runMax - v) / peak) * 100;
      if (dip > maxDip) { maxDip = dip; maxDipIdx = i; }
    }
  }
  // Rough mid-segment smoothness RMS (2nd difference normalized by peak)
  let sqSum = 0, cnt = 0;
  for (let i = Math.max(1, iLo); i < Math.min(pts.length - 1, iHi); i++) {
    const d2 = ((Number(pts[i + 1]) || 0) - 2 * (Number(pts[i]) || 0) + (Number(pts[i - 1]) || 0)) / Math.max(1, peak);
    sqSum += d2 * d2; cnt++;
  }
  const rmsPct = cnt > 0 ? round_(Math.sqrt(sqSum / cnt) * 100, 2) : 0;

  return {
    peak: round_(peak, 1),
    ratio: ratio,
    peak_pos_pct: peakPosPct,
    catch_50_pct: catch50Pct,
    max_dip_pct: round_(maxDip, 2),
    max_dip_pos_pct: round_((maxDipIdx / denom) * 100, 1),
    mid_rms_pct: rmsPct,
  };
}

function extractRowingReportInGas_(rawObj, fileName, fallbackUpdatedAt, tz) {
  const sum = summarizeRawLogObj_(rawObj, fileName, fallbackUpdatedAt, tz);
  const bs = (rawObj && rawObj.board_session && typeof rawObj.board_session === 'object') ? rawObj.board_session : {};
  const strokes = (rawObj && Array.isArray(rawObj.strokes)) ? rawObj.strokes : [];

  const strokeSeries = [];
  const analyzed = [];
  let smoothCount = 0, deepDipCount = 0, slipCount = 0;
  const peakPosArr = [], ratioArr = [], catchArr = [], rmsArr = [], dragArr = [];

  for (let i = 0; i < strokes.length; i++) {
    const st = strokes[i] || {};
    const m = st.meta || {};
    const pts = Array.isArray(st.rawPts) ? st.rawPts : (Array.isArray(st.pm5Pts) ? st.pm5Pts : []);
    const a = analyzeStrokePts_(pts);
    const id = Number(st.id || (i + 1));
    const w = num_(m.watts) || 0;
    const spm = num_(m.spm) || 0;
    const hr = num_(m.hr) || 0;
    const pace = num_(m.pace) || 0;
    const meters = num_(m.meters) || 0;
    const drag = num_(m.drag) || num_(bs.drag) || 0;
    if (drag > 0) dragArr.push(drag);
    if (a.max_dip_pct < 1.5 && w > 0) smoothCount++;
    if (a.max_dip_pct >= 6.0) deepDipCount++;
    if (w > 0 && a.peak <= 0) slipCount++;
    if (w > 0) {
      peakPosArr.push(a.peak_pos_pct);
      ratioArr.push(a.ratio);
      catchArr.push(a.catch_50_pct);
      rmsArr.push(a.mid_rms_pct);
    }
    const row = {
      id: id, m: meters, w: w, spm: spm, pace: pace, hr: hr,
      peak: a.peak, ratio: a.ratio, peakPos: a.peak_pos_pct,
      dip: a.max_dip_pct, rms: a.mid_rms_pct,
      gap: num_(st.pm5Gap) || 0, interp: num_(st.pm5Interp) || 0,
    };
    strokeSeries.push(row);
    analyzed.push({ row: row, a: a, rawPts: pts, pm5Pts: Array.isArray(st.pm5Pts) ? st.pm5Pts : null });
  }

  // 500m splits
  const splits = [];
  const maxM = sum.distance_m || (strokeSeries.length ? strokeSeries[strokeSeries.length - 1].m : 0);
  if (maxM > 0 && strokeSeries.length) {
    const nSplits = Math.min(24, Math.max(1, Math.ceil(maxM / 500)));
    for (let si = 0; si < nSplits; si++) {
      const lo = si * 500, hi = (si + 1) * 500;
      const bucket = strokeSeries.filter(function (r) {
        return si === 0 ? (r.m >= lo && r.m <= hi) : (r.m > lo && r.m <= hi);
      });
      if (!bucket.length) continue;
      const bW = avg_(bucket.map(function (r) { return r.w > 0 ? r.w : null; })) || 0;
      const bHr = avg_(bucket.map(function (r) { return r.hr > 0 ? r.hr : null; })) || 0;
      const bPace = avg_(bucket.map(function (r) { return r.pace > 0 ? r.pace : null; })) || 0;
      const bSpm = avg_(bucket.map(function (r) { return r.spm > 0 ? r.spm : null; })) || 0;
      const dipCnt = bucket.filter(function (r) { return r.dip >= 1.5; }).length;
      splits.push({
        label: lo + '–' + Math.min(hi, maxM) + 'm',
        strokes: bucket.length,
        avg_spm: round_(bSpm, 1),
        avg_watts: round_(bW, 1),
        avg_pace_sec: round_(bPace, 1),
        avg_pace_str: fmtPace_(bPace),
        avg_hr: round_(bHr, 1),
        watts_per_hr: bHr > 0 ? round_(bW / bHr, 2) : 0,
        avg_peak: round_(avg_(bucket.map(function (r) { return r.peak; })) || 0, 1),
        avg_ratio: round_(avg_(bucket.map(function (r) { return r.ratio; })) || 0, 2),
        avg_peak_pos_pct: round_(avg_(bucket.map(function (r) { return r.peakPos; })) || 0, 1),
        dip_rate_pct: round_((dipCnt / bucket.length) * 100, 1),
        avg_dip_pct: round_(avg_(bucket.map(function (r) { return r.dip; })) || 0, 2),
        avg_mid_rms: round_(avg_(bucket.map(function (r) { return r.rms; })) || 0, 2),
      });
    }
  }

  const activeCnt = Math.max(1, strokeSeries.filter(function (r) { return r.w > 0; }).length);
  const smoothPct = round_((smoothCount / activeCnt) * 100, 1);
  const avgWatts = sum.avg_watts || 0;
  const avgHr = sum.avg_hr || 0;
  const wPerHr = avgHr > 0 ? round_(avgWatts / avgHr, 2) : 0;

  const sortedByDip = analyzed.filter(function (x) { return x.row.w > 0 && x.rawPts.length >= 4; }).slice();
  sortedByDip.sort(function (x, y) { return (x.a.max_dip_pct - y.a.max_dip_pct) || (x.a.mid_rms_pct - y.a.mid_rms_pct); });
  const best = sortedByDip.slice(0, 2).map(function (x) { return { role: 'exemplar', id: x.row.id, meters: x.row.m, watts: x.row.w, spm: x.row.spm, hr: x.row.hr, peak: x.a.peak, ratio: x.a.ratio, peak_pos_pct: x.a.peak_pos_pct, mid_rms_pct: x.a.mid_rms_pct, max_dip_pct: x.a.max_dip_pct, max_dip_pos_pct: x.a.max_dip_pos_pct, gap: x.row.gap, interp: x.row.interp, raw_pts: x.rawPts, pm5_pts: x.pm5Pts }; });
  const worst = sortedByDip.slice(-2).reverse().map(function (x) { return { role: 'issue', id: x.row.id, meters: x.row.m, watts: x.row.w, spm: x.row.spm, hr: x.row.hr, peak: x.a.peak, ratio: x.a.ratio, peak_pos_pct: x.a.peak_pos_pct, mid_rms_pct: x.a.mid_rms_pct, max_dip_pct: x.a.max_dip_pct, max_dip_pos_pct: x.a.max_dip_pos_pct, gap: x.row.gap, interp: x.row.interp, raw_pts: x.rawPts, pm5_pts: x.pm5Pts }; });

  const drops = (num_(bs.row_drops) || 0) + (num_(bs.aux_drops) || 0);
  const faultMask = num_(bs.fault_mask) || 0;
  const fwGrade = (faultMask === 0 && drops === 0) ? 'EXCELLENT' : (drops > 0 ? 'WARN' : 'FAIR');
  const baseCatch = Math.max(50, Math.min(98, Math.round(96 - (avg_(catchArr) || 8) * 0.7)));
  const baseSmooth = Math.max(45, Math.min(98, Math.round(55 + smoothPct * 0.43)));
  const baseEff = wPerHr > 0 ? Math.max(50, Math.min(96, Math.round(60 + wPerHr * 24))) : 78;
  const baseOverall = Math.round((baseCatch + baseSmooth + 82 + baseEff) / 4);

  return {
    schema_version: '1.0',
    sport: 'rowing',
    sport_label: '划船 Rowing',
    session_id: sum.session_id,
    date: sum.started_date,
    started_at: sum.started_at_iso || undefined,
    time_range: sum.started_hm ? (sum.started_hm + ' (+ ' + sum.duration_str + ')') : '',
    exported_at: new Date().toISOString(),
    source_files: { json: fileName, log: 'Cloud GAS Extract' },
    summary: {
      distance_m: sum.distance_m,
      duration_sec: sum.duration_s,
      duration_str: sum.duration_str,
      stroke_count: sum.stroke_count,
      avg_watts: avgWatts,
      max_watts: strokeSeries.reduce(function (mx, r) { return Math.max(mx, r.w || 0); }, 0),
      avg_pace_str: sum.avg_pace_str,
      best_pace_str: fmtPace_(strokeSeries.reduce(function (mn, r) { return (r.pace > 0 && r.pace < mn) ? r.pace : mn; }, 9999) === 9999 ? 0 : strokeSeries.reduce(function (mn, r) { return (r.pace > 0 && r.pace < mn) ? r.pace : mn; }, 9999)),
      avg_spm: sum.avg_spm,
      avg_drag: dragArr.length ? Math.round(avg_(dragArr)) : (num_(bs.drag) || 0),
      calories: num_(bs.calories) || 0,
      avg_hr: avgHr,
      max_hr: num_(bs.max_hr) || strokeSeries.reduce(function (mx, r) { return Math.max(mx, r.hr || 0); }, 0),
      watts_per_hr: wPerHr,
      rpe: sum.rpe,
      user_note: sum.user_note,
    },
    biomechanics: {
      smooth_rate_pct: smoothPct,
      deep_dip_strokes: deepDipCount,
      slip_strokes: slipCount,
      avg_peak_pos_pct: round_(avg_(peakPosArr) || 0, 1),
      avg_peak_avg_ratio: round_(avg_(ratioArr) || 0, 2),
      avg_catch_50_pct: round_(avg_(catchArr) || 0, 1),
      avg_mid_rms_pct: round_(avg_(rmsArr) || 0, 2),
    },
    splits: splits,
    firmware_health: {
      available: Boolean(bs && bs.fw_version),
      fw_version: bs.fw_version || '',
      boot_num: bs.boot_seq || 0,
      health_grade: fwGrade,
      active_links: Array.isArray(bs.active_links) ? bs.active_links : [],
      rx_frames_delta: num_(bs.rx_total) || 0,
      pf550_tx_max: num_(bs.tx_total) || 0,
      drop_rx: num_(bs.row_drops) || 0,
      drop_tx: num_(bs.aux_drops) || 0,
      gap_strokes: num_(bs.gap_strokes) || 0,
      interp_points: num_(bs.interp_points) || 0,
      fault_mask: faultMask,
    },
    featured_curves: best.concat(worst),
    stroke_series: strokeSeries,
    scores_baseline: { overall: baseOverall, catch: baseCatch, smoothness: baseSmooth, pacing: 82, efficiency: baseEff },
    ai_coach: null,
    ai_coach_editions: {},
  };
}

/**
 * Frontend RPC: 1-tap cloud extract (raw pf550_ble_*.json -> report_*.json) + Gemini dual-edition review.
 */
function analyzeRawLogInCloud(fileName) {
  const dirs = getCoachFolders_();
  const rootFolder = findFolderCached_(dirs.rootPath);
  const reportsFolder = ensureFolderPath_(dirs.reportsPath);
  const tz = Session.getScriptTimeZone() || DEFAULT_TZ;
  if (!rootFolder) throw new Error('未找到 Drive 目录: ' + dirs.rootPath);

  const it = rootFolder.getFilesByName(String(fileName || ''));
  if (!it.hasNext()) throw new Error('未在 Drive 中找到原始日志: ' + fileName);
  const f = it.next();
  const updatedAt = Utilities.formatDate(f.getLastUpdated(), tz, 'yyyy-MM-dd HH:mm');
  const rawObj = JSON.parse(f.getBlob().getDataAsString('UTF-8'));
  const rep = extractRowingReportInGas_(rawObj, f.getName(), updatedAt, tz);
  const repFileName = 'report_' + rep.session_id + '.json';

  // Preserve existing AI commentary if a report with the same session_id already exists
  const exIt = reportsFolder.getFilesByName(repFileName);
  if (exIt.hasNext()) {
    try {
      const existing = JSON.parse(exIt.next().getBlob().getDataAsString('UTF-8'));
      if (existing && existing.ai_coach && !rep.ai_coach) rep.ai_coach = existing.ai_coach;
      if (existing && existing.ai_coach_editions && typeof existing.ai_coach_editions === 'object') {
        rep.ai_coach_editions = existing.ai_coach_editions;
      }
    } catch (e) {}
  }
  upsertJsonFile_(reportsFolder, repFileName, rep);

  const gemRes = runCloudGeminiReview(rep.session_id, 'both');
  gemRes.session_id = rep.session_id;
  return gemRes;
}

function classifyActivitySport_(type) {
  const t = String(type || '').toLowerCase();
  if (/cycl|bik|ride|virtualride/.test(t)) return 'cycling';
  if (/run|trail|treadmill/.test(t)) return 'running';
  if (/swim/.test(t)) return 'swimming';
  if (/row/.test(t)) return 'rowing';
  return 'other';
}

function makeActivitySessionId_(sport, dateStr, actId) {
  const codeMap = { cycling: 'CYC', running: 'RUN', swimming: 'SWM', rowing: 'ROW', other: 'OTH' };
  const code = codeMap[sport] || 'OTH';
  const dCompact = String(dateStr || '').replace(/[^0-9]/g, '').slice(0, 8) || Utilities.formatDate(new Date(), DEFAULT_TZ, 'yyyyMMdd');
  const cleanId = String(actId || '').replace(/[^A-Za-z0-9]/g, '').slice(0, 14) || Utilities.formatDate(new Date(), DEFAULT_TZ, 'HHmmss');
  return dCompact + '_' + code + '_' + cleanId;
}

/**
 * Frontend RPC: 1-tap cloud review for a Garmin F255 / Intervals.icu activity
 * -> build report_*.json in Drive coach_reports/ + run Gemini dual-edition review.
 */
function analyzeActivityInCloud(act) {
  if (!act || typeof act !== 'object') throw new Error('缺少活动记录数据');
  const dirs = getCoachFolders_();
  const reportsFolder = ensureFolderPath_(dirs.reportsPath);
  const sport = classifyActivitySport_(act.type);
  const sportLabels = {
    cycling: '骑行 Cycling',
    running: '跑步 Running',
    swimming: '游泳 Swimming',
    rowing: '划船 Rowing',
    other: '其他 Other',
  };
  const actId = String(act.id || '').trim();
  const dateStr = String(act.date || String(act.start_local || '').slice(0, 10)).slice(0, 10);
  if (!dateStr) throw new Error('活动缺少日期字段');
  const sessionId = makeActivitySessionId_(sport, dateStr, actId);
  const startUtc = String(act.start_utc || '').trim();
  const startedAt = /(?:Z|[+-]\d{2}:?\d{2})$/i.test(startUtc) ? startUtc : '';
  const timeRange = String(act.start_local || '').slice(11, 16) || '';
  const distM = Math.round(num_(act.distance_m) || 0);
  const distKm = round_(distM / 1000, 2);
  const movingMin = num_(act.moving_min) || 0;
  const durS = round_(movingMin * 60, 1);
  const durStr = fmtDur_(durS);
  const avgHr = num_(act.avg_hr);
  const maxHr = num_(act.max_hr);
  const avgW = num_(act.avg_watts);
  const load = num_(act.load);
  const calories = num_(act.calories);
  const decPct = num_(act.decoupling_pct);
  const actName = String(act.name || '').trim() || (sportLabels[sport].split(' ')[0] + ' ' + (distKm > 0 ? distKm + 'km' : durStr));
  const avgSpeedKmh = (distM > 0 && durS > 0) ? round_((distM / 1000) / (durS / 3600), 1) : null;
  const paceKmS = (distM > 0 && durS > 0) ? (durS / (distM / 1000)) : 0;
  const pace100mS = (distM > 0 && durS > 0) ? (durS / (distM / 100)) : 0;
  const ef = (avgW && avgHr && avgHr > 60) ? round_(avgW / avgHr, 2) : null;

  let scoresBaseline = { overall: 78 };
  if (sport === 'cycling') scoresBaseline = { overall: 78, power_discipline: 78, aerobic_efficiency: ef ? Math.min(95, Math.round(55 + ef * 25)) : 75, cadence_control: 78, pacing: 78 };
  else if (sport === 'running') scoresBaseline = { overall: 78, pacing: 78, aerobic_efficiency: 78, cadence_form: 78, zone_discipline: 78 };
  else if (sport === 'swimming') scoresBaseline = { overall: 78, efficiency: 78, pacing: 78, stroke_stability: 78, density: 78 };
  else if (sport === 'rowing') scoresBaseline = { overall: 78, catch: 78, smoothness: 78, pacing: 78, efficiency: 78 };
  else scoresBaseline = { overall: 78, zone_control: 78, duration_volume: Math.min(95, Math.round(60 + movingMin * 0.6)), hr_stability: 78, recovery_fit: 80 };

  const rep = {
    schema_version: '2.0',
    sport: sport,
    sport_label: sportLabels[sport] || sportLabels.other,
    session_id: sessionId,
    date: dateStr,
    started_at: startedAt,
    time_range: timeRange,
    activity_name: actName,
    data_source: String(act.source || 'wellness_activity'),
    exported_at: new Date().toISOString(),
    summary: {
      activity_id: actId,
      activity_subtype: sport === 'other' ? String(act.type || 'Other') : undefined,
      distance_m: distM,
      distance_km: distKm,
      duration_sec: durS,
      duration_str: durStr,
      calories: calories !== null ? Math.round(calories) : null,
      avg_watts: avgW,
      avg_speed_kmh: avgSpeedKmh,
      avg_pace_str: sport === 'swimming' ? fmtPace_(pace100mS) : (sport === 'running' ? fmtPace_(paceKmS) : (sport === 'rowing' && distM > 0 && durS > 0 ? fmtPace_(durS / (distM / 500)) : '—')),
      avg_hr: avgHr,
      max_hr: maxHr,
      training_load: load !== null ? round_(load, 1) : null,
    },
    sport_metrics: {
      ef: ef,
      decoupling_pct: decPct,
      intensity_pct: num_(act.intensity_pct),
      tss: load !== null ? round_(load, 1) : null,
      hr_zone_secs: Array.isArray(act.hr_zone_secs) ? act.hr_zone_secs : null,
      data_granularity: 'activity_summary_only',
    },
    splits: [],
    time_series: [],
    scores_baseline: scoresBaseline,
    ai_coach: null,
    ai_coach_editions: {},
  };

  const repFileName = 'report_' + sessionId + '.json';
  const exIt = reportsFolder.getFilesByName(repFileName);
  if (exIt.hasNext()) {
    try {
      const existing = JSON.parse(exIt.next().getBlob().getDataAsString('UTF-8'));
      if (existing && existing.ai_coach && !rep.ai_coach) rep.ai_coach = existing.ai_coach;
      if (existing && existing.ai_coach_editions && typeof existing.ai_coach_editions === 'object') {
        rep.ai_coach_editions = existing.ai_coach_editions;
      }
    } catch (e) {}
  }
  upsertJsonFile_(reportsFolder, repFileName, rep);

  const gemRes = runCloudGeminiReview(rep.session_id, 'both');
  gemRes.session_id = rep.session_id;
  return gemRes;
}

/**
 * Frontend RPC: enqueue a raw log or external activity into Drive `agy_queue.json` for local AGY consumption.
 */
function enqueueAgyReview(fileName, sessionId, extraMeta) {
  const dirs = getCoachFolders_();
  const rootFolder = ensureFolderPath_(dirs.rootPath);
  const meta = (extraMeta && typeof extraMeta === 'object') ? extraMeta : null;
  const isActivity = Boolean(meta && meta.kind === 'activity');
  const isOverall = Boolean(meta && meta.kind === 'overall');
  const fname = String(fileName || '').trim();
  const actId = isActivity ? String(meta.activity_id || '').trim() : '';
  if (!isActivity && !isOverall && !fname) throw new Error('缺少文件名');
  if (isActivity && !actId && !sessionId) throw new Error('缺少活动 ID');
  if (isOverall && !sessionId) throw new Error('缺少综合复盘 session_id');

  const existing = readJsonFileIfPresent_(rootFolder, 'agy_queue.json') || { items: [] };
  const items = Array.isArray(existing.items) ? existing.items : [];
  const nowStr = new Date().toISOString();
  let found = false;
  for (let i = 0; i < items.length; i++) {
    const qi = items[i];
    if (!qi) continue;
    const match = isOverall
      ? (qi.kind === 'overall' && String(qi.session_id || '') === String(sessionId || ''))
      : isActivity
        ? (qi.kind === 'activity' && String(qi.activity_id || '') === actId && actId)
        : (String(qi.filename || '') === fname);
    if (match) {
      qi.status = 'pending';
      qi.queued_at = nowStr;
      if (sessionId) qi.session_id = String(sessionId);
      if (isOverall) {
        qi.days = Number(meta.days || qi.days || 14) || 14;
        qi.date = String(meta.date || qi.date || '');
        qi.name = String(meta.name || qi.name || '');
      } else if (isActivity) {
        qi.source = String(meta.source || qi.source || '');
        qi.sport = String(meta.sport || qi.sport || '');
        qi.date = String(meta.date || qi.date || '');
        qi.name = String(meta.name || qi.name || '');
      }
      found = true;
      break;
    }
  }
  if (!found) {
    if (isOverall) {
      items.unshift({
        kind: 'overall',
        filename: '',
        session_id: String(sessionId || ''),
        sport: 'overall',
        days: Number(meta.days || 14) || 14,
        date: String(meta.date || ''),
        name: String(meta.name || ''),
        queued_at: nowStr,
        status: 'pending',
      });
    } else if (isActivity) {
      items.unshift({
        kind: 'activity',
        activity_id: actId,
        filename: '',
        session_id: String(sessionId || ''),
        source: String(meta.source || ''),
        sport: String(meta.sport || ''),
        date: String(meta.date || ''),
        name: String(meta.name || ''),
        queued_at: nowStr,
        status: 'pending',
      });
    } else {
      items.unshift({
        filename: fname,
        session_id: String(sessionId || ''),
        queued_at: nowStr,
        status: 'pending',
      });
    }
  }
  const out = { updated_at: nowStr, items: items.slice(0, 50) };
  upsertJsonFile_(rootFolder, 'agy_queue.json', out);
  const pendingCnt = out.items.filter(function (x) { return x && x.status === 'pending'; }).length;
  return { ok: true, filename: fname, activity_id: actId, session_id: String(sessionId || ''), queue_count: pendingCnt };
}

/**
 * Frontend RPC (Optional): call Gemini API server-side (key stays in Script Properties)
 * using the compact pf550_ai_brief_v1 payload (strict_audit + wellness baseline + recent history),
 * returning BOTH standard and strict editions in a single request with retry/fallback.
 */
function runCloudGeminiReview(sessionId, editionMode) {
  const t0 = Date.now();
  const props = PropertiesService.getScriptProperties();
  const apiKey = (props.getProperty('GEMINI_API_KEY') || '').trim();
  if (!apiKey) {
    throw new Error('尚未在 Apps Script Properties 中配置 GEMINI_API_KEY');
  }
  const configuredModel = (props.getProperty('GEMINI_MODEL') || DEFAULT_GEMINI_MODEL).trim() || DEFAULT_GEMINI_MODEL;
  const candidateModels = [configuredModel].concat(FALLBACK_GEMINI_MODELS);

  const dirs = getCoachFolders_();
  const reportsFolder = ensureFolderPath_(dirs.reportsPath);
  const wellnessFolder = findFolderCached_(dirs.wellnessPath);
  const wellnessCtx = readJsonFileIfPresent_(wellnessFolder, 'wellness_context.json');
  const wellnessBase = readJsonFileIfPresent_(wellnessFolder, 'wellness_baseline.json');
  const indexObj = readJsonFileIfPresent_(reportsFolder, 'reports_index.json');

  // Locate target report file
  let targetFile = null;
  let rep = null;
  const it = reportsFolder.getFiles();
  while (it.hasNext()) {
    const f = it.next();
    if (!/^report_.*\.json$/i.test(f.getName())) continue;
    try {
      const obj = JSON.parse(f.getBlob().getDataAsString('UTF-8'));
      if (obj && String(obj.session_id) === String(sessionId)) {
        targetFile = f;
        rep = obj;
        break;
      }
    } catch (e) {}
  }
  if (!targetFile || !rep) {
    throw new Error('未在 Drive coach_reports 目录中找到报告: ' + sessionId);
  }

  const brief = buildCloudAiBrief_(rep, wellnessCtx, wellnessBase, indexObj);
  const briefStr = JSON.stringify(brief);
  const isBoth = !editionMode || editionMode === 'both';
  const singleMode = editionMode === 'strict' ? 'strict' : 'standard';

  if (!rep.ai_coach_editions || typeof rep.ai_coach_editions !== 'object') {
    rep.ai_coach_editions = {};
  }

  const sport = String(rep.sport || 'rowing');
  const scoreKeys = getSportScoreKeys_(sport, rep.scores_baseline);
  const scoreTplStd = {};
  const scoreTplStrict = {};
  scoreKeys.forEach(function (k) { scoreTplStd[k] = 85; scoreTplStrict[k] = 72; });
  const scoreTplStdStr = JSON.stringify(scoreTplStd);
  const scoreTplStrictStr = JSON.stringify(scoreTplStrict);

  const isSummaryOnly = Boolean(rep.sport_metrics && rep.sport_metrics.data_granularity === 'activity_summary_only');
  const evidenceRule4 = isSummaryOnly
    ? '4. 【摘要级活动限制】当前报告仅含活动汇总指标（data_granularity=activity_summary_only），无分段 splits 与逐秒流数据：strengths / focus_areas / next_session_drills 每条 40~90 字，必须严格基于现有汇总指标（时长/距离/均功或速度/心率/负荷/热量）、recent_same_sport 历史横向对比及 wellness 基线分析，严禁臆测或编造不存在的分段、踏频、GCT、VI 或 SWOLF 数值。\n'
    : '4. strengths / focus_areas / next_session_drills：每条 40~90 字，禁止空泛套话，必须引用 splits 具体分段与 strict_audit 精确证据（如划船引用具体桨号 #id、凹陷%、active_watts_cv_pct、peak_pos_p10_p50_p90、停桨或连坑区间；骑行引用 VI/Pw:Hr/空踩%；跑步引用 Pa:Hr/掉速%/步频/GCT；游泳引用 SWOLF/划次/游休密度）。\n';
  const evidenceRule5 = isSummaryOnly
    ? '5. pacing_analysis 与 biomechanics_analysis 各 60~110 字：坦诚说明缺乏逐秒/分段明细，围绕平均强度、负荷密度、与历史同项目对比及当前恢复状态给出客观判断，不得捏造分段演变。\n'
    : '5. pacing_analysis 与 biomechanics_analysis 各 80~140 字，给出分段演变、效率洼地、发力曲线/姿势分布与恢复状态的因果诊断。\n';

  const depthRules =
    '【深度与证据硬性要求】\n' +
    '1. 100% 严格基于下方 pf550_ai_brief_v1 精简 JSON 分析，严禁编造或臆测不存在的数字。\n' +
    '2. scores 必须完整输出全部 5 个维度键名（' + scoreKeys.join(' / ') + '），且 strict 评分必须显著严于 standard、不得打客套高分。\n' +
    '3. executive_summary：120~200 字，串联核心实测指标、recent_same_sport 历史横向对比，以及 wellness（HRV/RHR 相对 baseline.d30&d90、睡眠时长/质量、Body Battery、近 7 天跨项训练负荷）。\n' +
    evidenceRule4 +
    evidenceRule5 +
    '6. strict.next_session_drills 必须包含具体可执行的「Zone 1-2 主动恢复/减脂替代方案」（明确时长/心率区间/踏频或方式）以及明确的「纯休息触发红线」（如 HRV/RHR 较基线变化或睡眠门槛）。\n' +
    '7. 划船机必填 firmware_assessment（40~80 字，引用帧数、丢包、断连及插值桨数/点数）；非划船机可省略或简述设备完整度。\n';

  let prompt = '';
  if (isBoth) {
    prompt =
      '你是 PF550_Z 私人多运动耐力教练（覆盖划船机、骑行、跑步、游泳、力量/其他交叉训练及周期综合复盘）。\n' +
      depthRules +
      '一次请求同时输出 standard（专业温和、肯定进步、循序渐进处方）与 strict（竞技队内硬标准零客套审计，直指硬伤、波动、技术松懈与恢复负债）两个版本。\n' +
      '严格只输出单个合法 JSON（不要 Markdown 代码块，不要在 JSON 前后添加任何文字）：\n' +
      '{"standard":{"headline":"<=28字常规一句话总结","executive_summary":"120~200字总评","scores":' + scoreTplStdStr + ',"strengths":["亮点1（40~90字，带精确数据）","亮点2","亮点3"],"focus_areas":["改进点1（40~90字，带分段/桨号/百分比证据）","改进点2"],"next_session_drills":["可执行处方1（含时长/心率或功率/桨频目标）","处方2","处方3"],"pacing_analysis":"80~140字分段节奏与有氧效率分析","biomechanics_analysis":"80~140字技术与恢复关联分析","firmware_assessment":"40~80字固件与BLE健康审计"},"strict":{"headline":"<=28字直击硬伤总结","executive_summary":"120~200字零客套硬核诊断","scores":' + scoreTplStrictStr + ',"strengths":["客观过硬底子1（40~90字）","底子2"],"focus_areas":["硬伤1（40~90字，精确桨号/连坑/CV%/基线差值）","硬伤2","硬伤3"],"next_session_drills":["主动恢复与减脂替代方案（40~90字）","纯休息触发红线","下次考核硬指标红线"],"pacing_analysis":"80~140字配速纪律与效率基线审计","biomechanics_analysis":"80~140字技术短板与负荷风险审计","firmware_assessment":"40~80字固件链路与插值率审计"}}\n' +
      '数据:\n' + briefStr;
  } else {
    const style = singleMode === 'strict'
      ? '你是极其严格、数据严谨的竞技耐力教练（Strict 版）：零客套审计，直指硬伤、波动、技术松懈与恢复负债。'
      : '你是专业温和、数据驱动的私人耐力教练（Standard 版）：肯定进步、精准指出短板、结合恢复状态给出循序渐进的下一课方案。';
    const tplStr = singleMode === 'strict' ? scoreTplStrictStr : scoreTplStdStr;
    prompt =
      style + '\n' + depthRules +
      '严格只输出单个合法 JSON（不要 Markdown 代码块，不要在 JSON 前后添加任何文字）：\n' +
      '{"headline":"<=28字","executive_summary":"120~200字","scores":' + tplStr + ',"strengths":["亮点1（40~90字，带精确数据）","亮点2"],"focus_areas":["问题/硬伤1（40~90字，带精确证据）","问题2"],"next_session_drills":["可执行处方1（含时长/强度/目标指标）","处方2","处方3"],"pacing_analysis":"80~140字","biomechanics_analysis":"80~140字","firmware_assessment":"40~80字，非划船机可省略"}\n' +
      '数据:\n' + briefStr;
  }

  const res = callGeminiWithRetry_(apiKey, candidateModels, prompt);
  const parsed = res.parsed || JSON.parse(stripJsonFence_(res.text));
  const stamp = new Date().toISOString();

  if (isBoth && (parsed.standard || parsed.strict)) {
    if (parsed.standard && typeof parsed.standard === 'object') {
      parsed.standard.engine = 'Cloud Gemini (' + res.model + ')';
      parsed.standard.generated_at = stamp;
      rep.ai_coach_editions.standard = parsed.standard;
    }
    if (parsed.strict && typeof parsed.strict === 'object') {
      parsed.strict.engine = 'Cloud Gemini (' + res.model + ', Strict)';
      parsed.strict.generated_at = stamp;
      rep.ai_coach_editions.strict = parsed.strict;
    }
  } else {
    parsed.engine = singleMode === 'strict' ? ('Cloud Gemini (' + res.model + ', Strict)') : ('Cloud Gemini (' + res.model + ')');
    parsed.generated_at = stamp;
    rep.ai_coach_editions[singleMode] = parsed;
  }

  rep.ai_coach = rep.ai_coach_editions.standard || rep.ai_coach_editions.strict || rep.ai_coach;
  targetFile.setContent(JSON.stringify(rep, null, 2));
  return {
    ok: true,
    report: rep,
    elapsed_ms: Date.now() - t0,
    model_used: res.model,
    brief_kb: round_(briefStr.length / 1024, 1),
  };
}
