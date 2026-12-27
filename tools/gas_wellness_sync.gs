/**
 * PF550_Z Cloud Auto-Sync for Google Drive (Google Apps Script)
 * -------------------------------------------------------------
 * Periodically fetches Intervals.icu (CTL/ATL/TSB, cross-sport load, wellness)
 * and Garmin Official Personal API (Body Battery, stress, HRV status, sleep stages,
 * activities) directly in the cloud (24/7, no PC needed) and updates JSON files in
 * your Google Drive folder (`中转/划船机/wellness/` by default).
 *
 * Setup (takes ~2 minutes):
 *   1. Open https://script.google.com -> New Project -> rename to "PF550_Z Wellness Sync".
 *   2. Paste this entire file into Code.gs and click Save.
 *   3. Go to Project Settings (gear icon) -> Script Properties -> Add properties:
 *        INTERVALS_API_KEY     = <your Intervals.icu API key>
 *        INTERVALS_ATHLETE_ID  = 0              (optional, "0" auto-resolves)
 *        GARMIN_API_KEY        = <your Garmin Connect Personal API Key>
 *        GARMIN_IS_CN          = false          (set "true" only for connect.garmin.cn)
 *        DRIVE_FOLDER_PATH     = 中转/划船机/wellness
 *   4. Back in Editor, select `testRunNow` and click Run (grant Drive + External Request permissions once).
 *   5. Select `setupDailyTrigger` and click Run once -> auto-syncs daily at 07:30 & 21:30.
 *
 * Security:
 *   - Credentials live ONLY in your private Script Properties.
 *   - This script NEVER logs API keys, JWT tokens, or account identifiers.
 */

const DEFAULT_DAYS = 14;
const DEFAULT_FOLDER_PATH = '中转/划船机/wellness';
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
        if (totS && totS > 0) daily[dStr].sleep_h = round_(totS / 3600, 2);
        if (deepS !== null) daily[dStr].sleep_deep_h = round_(deepS / 3600, 2);
        if (lightS !== null) daily[dStr].sleep_light_h = round_(lightS / 3600, 2);
        if (remS !== null) daily[dStr].sleep_rem_h = round_(remS / 3600, 2);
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
  body_battery_latest: 1, sleep_deep_h: 1, sleep_light_h: 1, sleep_rem_h: 1, stress_avg: 1,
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
  const seen = {};
  ivActs.forEach(function (a) { seen[a.date + '|' + Math.round(a.moving_min || 0)] = 1; });
  gmActs.forEach(function (ga) {
    const sig = ga.date + '|' + Math.round(ga.moving_min || 0);
    if (!seen[sig]) {
      mergedActs.push(ga);
      seen[sig] = 1;
    }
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
  const avgSleep7 = avg_(last7.map(function (r) { return r.sleep_h; }));
  const avgSteps7 = avg_(last7.map(function (r) { return r.steps; }));
  const ctl = latestWith('ctl'), atl = latestWith('atl'), tsb = latestWith('tsb');
  const bbHigh = latestWith('body_battery_high'), bbLow = latestWith('body_battery_low');

  const alerts = [];
  if (tsb !== null && tsb <= -15) alerts.push('短期疲劳偏高 (Form/TSB=' + tsb + ' <= -15)');
  if (rhrDelta !== null && rhrDelta >= 5) alerts.push('静息心率高于 14 天基线 +' + rhrDelta + ' bpm');
  if (hrvDeltaPct !== null && hrvDeltaPct <= -15) alerts.push('夜间 HRV 较基线下滑 ' + hrvDeltaPct + '%');
  if (latestSleepH !== null && latestSleepH < 6.5) alerts.push('最近一晚睡眠不足 6.5h (' + latestSleepH + 'h)');
  if (bbHigh !== null && bbHigh < 60) alerts.push('Body Battery 最高充电仅 ' + bbHigh + ' (<60)');
  if (avgSteps7 !== null && avgSteps7 < 6000) alerts.push('近 7 天日均步数仅 ' + Math.round(avgSteps7) + ' 步（减脂期 NEAT 偏低）');

  return {
    schema_version: '1.0',
    synced_at: Utilities.formatDate(new Date(), tz, "yyyy-MM-dd'T'HH:mm:ss"),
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
    generated_at: Utilities.formatDate(now, tz, "yyyy-MM-dd'T'HH:mm:ss"),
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
