/* PF550_Z Studio — Tab 2: Device & Log Capture (BLE PF550-Sync + USB Serial + BLE Live Bypass) */
(() => {
  'use strict';
  const S = window.PFStudio;
  const $ = S.$;

  // --- BLE UUIDs ---
  const PF_SYNC_SVC = '7bc45900-23e8-4a1c-9f20-50463535305a';
  const PF_SYNC_RX  = '7bc45901-23e8-4a1c-9f20-50463535305a';
  const PF_SYNC_TX  = '7bc45902-23e8-4a1c-9f20-50463535305a';
  const EXIT_RSN_MAP = { 1: '检测到划船机表头上线', 2: '检测到新课程开始', 3: '检测到拉桨动作' };

  const FAULT_BITS = [
    [0, 'ROWER_DISC',   '划船中表头意外断连'],
    [1, 'ROWER_SILENT', '12s 2AD1 静默看门狗触发'],
    [2, 'LINK_STALL',   '连续低接收率 (drx<65)'],
    [3, 'STROKE_LAG',   '桨间延迟 >4.2s'],
    [4, 'Q_OVERFLOW',   '队列丢包/跳帧溢出'],
    [5, 'MAIN_JITTER',  '主循环 5s 周期抖动'],
    [6, 'PERIPH_0X08',  '外设 0x08 超时/GATT 错误'],
    [7, 'HR_FROZEN',    '心率疑似冻结'],
    [8, 'MCU_RESET',    'MCU 异常复位/WDT'],
  ];
  const DEFAULT_BOARD_ALIASES = {
    '0B7464E802311687': { role: 'DEV', label: 'DEV 开发板' },
  };
  const QUICK_TAGS = ['轻松有氧', '间歇高强度', '空腹训练', '背靠背疲劳', '技术磨合', '传感器测试'];
  const LS_SYNC_HISTORY = 'pf550_studio_ble_history_v1';
  const LS_BOARD_ALIAS  = 'pf550_sync_board_aliases_v1';

  const UUID_FTMS_SVC = 0x1826;
  const UUID_2AD1     = 0x2AD1;
  const UUID_PF_SVC   = '7bc4fec0-034b-469e-9150-241de1ec037d';
  const UUID_PF_FEC2  = '7bc4fec2-034b-469e-9150-241de1ec037d';
  const UUID_C2_ROW   = 'ce060030-43e5-11e4-916c-0800200c9a66';
  const UUID_C2_3D    = 'ce06003d-43e5-11e4-916c-0800200c9a66';
  const UUID_C2_80    = 'ce060080-43e5-11e4-916c-0800200c9a66';

  const EPOCH_MIN = 1700000000;
  // --- Shared Device State ---
  const bleSync = {
    dev: null, rx: null, tx: null,
    verInfo: null, statInfo: null, sysInfo: null,
    fwVer: '', profile: '', hwId: '', caps: new Set(),
    sessions: [], isDebugBoard: false,
    textChunks: [], binHdr: null, binRecs: new Map(), binRecsReceived: 0, binBytesReceived: 0,
    pullT0: 0, activePullSid: null,
    pendingResolve: null, pendingReject: null, busy: false,
    lastEventsText: '',
    lastPulled: null, // { key, datasetId, reportId, rawObj, rawFilename, strokes, feedback }
    confirmAction: null,
  };

  function normalizeBoardEpoch(ts, tzQhr, refSec = Math.floor(Date.now() / 1000)) {
    if (!ts || ts < EPOCH_MIN) return { ts: 0, corrected: false };
    const offSec = (tzQhr != null && tzQhr !== -128 && tzQhr !== -127)
      ? (tzQhr * 900)
      : (-new Date().getTimezoneOffset() * 60);
    if (offSec > 0 && ts > refSec + 300 && (ts - offSec) <= refSec + 300 && (ts - offSec) >= EPOCH_MIN) {
      return { ts: ts - offSec, corrected: true };
    }
    return { ts, corrected: false };
  }

  function formatEpochShort(ts) {
    if (!ts || ts < EPOCH_MIN) return '';
    const d = new Date(ts * 1000);
    const p = n => String(n).padStart(2, '0');
    return `${p(d.getMonth() + 1)}-${p(d.getDate())} ${p(d.getHours())}:${p(d.getMinutes())}`;
  }

  function formatEpochRange(ts, durS) {
    const startStr = formatEpochShort(ts);
    if (!startStr || !durS || durS <= 0) return startStr;
    const endD = new Date((ts + Number(durS)) * 1000);
    const p = n => String(n).padStart(2, '0');
    return `${startStr}–${p(endD.getHours())}:${p(endD.getMinutes())}`;
  }
  function epochToIsoWithTz(ts, tzQhr) {
    if (!ts || ts < EPOCH_MIN) return null;
    const offMin = (tzQhr != null && tzQhr !== -128) ? (tzQhr * 15) : -new Date().getTimezoneOffset();
    const d = new Date(ts * 1000 + offMin * 60000);
    const p = n => String(n).padStart(2, '0');
    const sign = offMin >= 0 ? '+' : '-';
    const absM = Math.abs(offMin);
    return `${d.getUTCFullYear()}-${p(d.getUTCMonth() + 1)}-${p(d.getUTCDate())}T${p(d.getUTCHours())}:${p(d.getUTCMinutes())}:${p(d.getUTCSeconds())}${sign}${p(Math.floor(absM / 60))}:${p(absM % 60)}`;
  }
  function tsStampFromDate(d) {
    const p = n => String(n).padStart(2, '0');
    return `${d.getFullYear()}${p(d.getMonth() + 1)}${p(d.getDate())}_${p(d.getHours())}${p(d.getMinutes())}${p(d.getSeconds())}`;
  }
  function faultNamesShort(mask) {
    if (!mask) return 'OK';
    return FAULT_BITS.filter(([b]) => mask & (1 << b)).map(([, c]) => c).join('|') || `0x${mask.toString(16)}`;
  }
  function findMissingRanges(bitmap) {
    const raw = [];
    let i = 0;
    while (i < bitmap.length) {
      if (bitmap[i]) { i++; continue; }
      const s = i;
      while (i < bitmap.length && !bitmap[i]) i++;
      raw.push([s, i]);
    }
    const merged = [];
    for (const [s, e] of raw) {
      if (merged.length && s - merged[merged.length - 1][1] <= 3) merged[merged.length - 1][1] = e;
      else merged.push([s, e]);
    }
    return merged.map(([s, e]) => ({ start: s, count: e - s }));
  }

  function loadJsonLs(key, fb) {
    try { return JSON.parse(localStorage.getItem(key) || 'null') || fb; } catch { return fb; }
  }
  function saveJsonLs(key, v) {
    try { localStorage.setItem(key, JSON.stringify(v)); } catch {}
  }
  function sessionKey(hwId, s) { return `${hwId || 'UNK'}:B${s.boot}:S${s.id}:${s.m}:${s.strokes}`; }
  function getSyncHistory() { return loadJsonLs(LS_SYNC_HISTORY, {}); }
  function markSyncHistory(key, patch) {
    const h = getSyncHistory();
    h[key] = { ...(h[key] || {}), ...patch };
    saveJsonLs(LS_SYNC_HISTORY, h);
  }
  function getBoardAlias(hwId) {
    if (!hwId || hwId === 'UNKNOWN') return null;
    const saved = loadJsonLs(LS_BOARD_ALIAS, {});
    return saved[hwId] || DEFAULT_BOARD_ALIASES[hwId] || null;
  }
  function setBoardAlias(hwId, role, label) {
    const saved = loadJsonLs(LS_BOARD_ALIAS, {});
    saved[hwId] = { role, label };
    saveJsonLs(LS_BOARD_ALIAS, saved);
  }
  function decodeFaultMask(mask) {
    const out = [];
    for (const [bit, code, desc] of FAULT_BITS) if (mask & (1 << bit)) out.push(`${code}(${desc})`);
    return out;
  }
  function decodeResetCause(hexStr) {
    const v = parseInt(hexStr, 16) || 0;
    if (v === 0) return 'POR/正常上电';
    const tags = [];
    if (v & 0x01) tags.push('PIN复位');
    if (v & 0x02) tags.push('WDT看门狗');
    if (v & 0x04) tags.push('软件复位');
    if (v & 0x08) tags.push('CPU锁死');
    if (v & 0x10000) tags.push('休眠唤醒');
    return tags.length ? tags.join('+') : `0x${v.toString(16)}`;
  }

  const live = {
    serRaw: null, serPm5: null, serPos: [], serPosT0: 0,
    blePfRaw: null, blePfMeta: { spm: 0, watts: 0, pace: 0, drag: 120, meters: 0, strokes: 0, pos: 0 },
    blePfPosTrace: [], blePfDriveT0: 0,
    blePm5Chunks: null,
    serialPort: null, serialReader: null, serialWriter: null, serialKeepReading: false,
    blePfDev: null, blePm5Dev: null,
  };

  // --- Terminal & Logging ---
  const termEl = $('serialTerm');
  let termLines = 0;
  const rawLogLines = [];
  const MAX_RAW_LOG_LINES = 50000;

  function appendTerminal(line, cls = '') {
    rawLogLines.push(line);
    if (rawLogLines.length > MAX_RAW_LOG_LINES) rawLogLines.shift();
    const div = document.createElement('div');
    if (!cls) {
      if (line.includes('FC_FRAG') || line.includes('FC_POS')) cls = 'ln-fc';
      else if (line.includes('FC_PM5')) cls = 'ln-pm5';
      else if (line.includes('<err>') || line.includes('<wrn>')) cls = 'ln-err';
    }
    if (cls) div.className = cls;
    div.textContent = line;
    termEl.appendChild(div);
    termLines++;
    if (termLines > 400) { termEl.removeChild(termEl.firstChild); termLines--; }
    termEl.scrollTop = termEl.scrollHeight;
  }

  function logBle(msg) {
    const el = $('bleSyncLog');
    el.textContent += (el.textContent ? '\n' : '') + msg;
    el.scrollTop = el.scrollHeight;
  }

  function getNewSessions() {
    const hist = getSyncHistory();
    return bleSync.sessions.filter(s => {
      const rec = hist[sessionKey(bleSync.hwId, s)];
      return !(rec && (rec.exportedAt || rec.pulledAt));
    });
  }

  function updatePullNewBtn() {
    const conn = !!(bleSync.dev && bleSync.dev.gatt && bleSync.dev.gatt.connected);
    const cnt = conn ? getNewSessions().length : 0;
    const btn = $('btnBlePullNew');
    if (!btn) return;
    btn.disabled = !conn || cnt === 0;
    btn.textContent = !conn ? '⚡ 拉取新场次' : (cnt === 0 ? '✅ 无新场次' : `⚡ 拉取 ${cnt} 场新记录`);
  }

  function updateAllBadges() {
    // Sync BLE
    const syncConn = !!(bleSync.dev && bleSync.dev.gatt && bleSync.dev.gatt.connected);
    $('bleSyncStateBadge').textContent = syncConn ? `已连接 (${bleSync.dev.name || 'PF550-Sync'})` : '未连接';
    $('bleSyncStateBadge').className = 'pill ' + (syncConn ? 'ok' : '');
    $('hdrSyncPill').textContent = syncConn ? '📡 Sync BLE: 已连' : '📡 Sync BLE: 未连';
    $('hdrSyncPill').className = 'pill clickable ' + (syncConn ? 'ok' : '');
    $('btnBleConnect').disabled = syncConn;
    $('btnBleRefresh').disabled = !syncConn;
    $('btnBlePullAll').disabled = !syncConn || !bleSync.sessions.length;
    $('btnBleEvents').disabled = !syncConn;
    $('btnBleDisconnect').disabled = !syncConn;
    $('btnBleExportEvents').disabled = !bleSync.lastEventsText;
    if ($('selBleClearTarget')) $('selBleClearTarget').disabled = !syncConn;
    if ($('btnBleClearStorage')) $('btnBleClearStorage').disabled = !syncConn;
    if ($('btnBleFlushQuick')) $('btnBleFlushQuick').disabled = !syncConn;
    updatePullNewBtn();

    // USB Serial
    const serConn = !!live.serialPort;
    $('serialBadge').textContent = serConn ? '串口: 已连接' : '串口: 未连接';
    $('serialBadge').className = 'badge ' + (serConn ? 'ok' : '');
    $('btnSerial').textContent = serConn ? '🔌 断开 USB 串口' : '🔌 连接 USB 串口';
    $('btnSerial').className = serConn ? 'connected' : 'primary';
    $('btnLabSerial').textContent = serConn ? '🔌 断开串口' : '🔌 连接串口实时抓包';
    $('btnLabSerial').className = serConn ? 'connected' : 'primary';
    $('hdrSerialPill').textContent = serConn ? '🔌 串口: 已连' : '🔌 串口: 未连';
    $('hdrSerialPill').className = 'pill clickable ' + (serConn ? 'ok' : '');

    // BLE Live Bypass
    const pfConn = !!(live.blePfDev && live.blePfDev.gatt.connected);
    const pmConn = !!(live.blePm5Dev && live.blePm5Dev.gatt.connected);
    $('blePfBadge').textContent = pfConn ? `PF-R550: ${live.blePfDev.name}` : 'PF-R550: 未连';
    $('blePfBadge').className = 'badge ' + (pfConn ? 'ok' : '');
    $('btnBlePf').textContent = pfConn ? '📡 断开 BLE PF-R550' : '📡 连接 BLE PF-R550 (方案1)';
    $('btnBlePf').className = pfConn ? 'connected' : '';

    $('blePm5Badge').textContent = pmConn ? `PM5: ${live.blePm5Dev.name}` : 'PM5: 未连';
    $('blePm5Badge').className = 'badge ' + (pmConn ? 'ok' : '');
    $('btnBlePm5').textContent = pmConn ? '📡 断开 BLE PM5' : '📡 连接 BLE PM5 (方案2)';
    $('btnBlePm5').className = pmConn ? 'connected' : '';

    const parts = [];
    if (pfConn) parts.push('PF-R550');
    if (pmConn) parts.push('PM5');
    $('hdrBleLivePill').textContent = parts.length ? `BLE实时: ${parts.join('+')}` : 'BLE实时: 未连';
    $('hdrBleLivePill').className = 'pill clickable ' + (parts.length ? 'ok' : '');
  }

  // ============================================================================
  // 1. Web Bluetooth PF550-Sync (Wireless 128KB COACH / DEBUG Pull + 8s Countdown)
  // ============================================================================
  const COACH_DPCM2_LUT = [-18, -9, -6, -5, -4, -3, -2, -1, 0, 1, 2, 3, 4, 5, 9, 18];
  const COACH_DPCM2_MAX_PTS = 78;

  function decodeCoachCurveDPCM2(dv, curveOff, peak, rawPtsCnt) {
    const n = rawPtsCnt >= 2 ? Math.min(rawPtsCnt, COACH_DPCM2_MAX_PTS) : COACH_DPCM2_MAX_PTS;
    let p2 = dv.getUint8(curveOff);
    let p1 = dv.getUint8(curveOff + 1);
    const qs = [p2, p1];
    for (let k = 0; k < n - 2; k++) {
      const b = dv.getUint8(curveOff + 2 + (k >> 1));
      const nib = (k & 1) ? ((b >> 4) & 0x0F) : (b & 0x0F);
      let pred = 2 * p1 - p2;
      if (pred < 0) pred = 0; else if (pred > 255) pred = 255;
      let cur = pred + COACH_DPCM2_LUT[nib];
      if (cur < 0) cur = 0; else if (cur > 255) cur = 255;
      qs.push(cur);
      p2 = p1; p1 = cur;
    }
    return qs.map(q => Math.round(peak * q / 255));
  }

  function decodeSessHdr64v3(dv) {
    const u32 = o => dv.getUint32(o, true), u16 = o => dv.getUint16(o, true), u8 = o => dv.getUint8(o), i8 = o => dv.getInt8(o);
    return {
      magic: u32(0), session_id: u16(4), boot_seq: u16(6), start_time: u32(8),
      version: u16(12), fault_mask: u16(14), duration_s: u16(16), meters: u16(18),
      strokes_total: u16(20), avg_watts: u16(22), calories: u16(24),
      avg_hr: u8(26), max_hr: u8(27), min_drx: u8(28), max_stroke_dt_ds: u8(29),
      rower_disc: u8(30), periph_disc: u8(31),
      rx_total: u32(32), tx_total: u32(36),
      row_drops: u16(40), aux_drops: u16(42), pf550_skips: u16(44), records: u16(46),
      samples_wrapped: u8(48), end_reason: u8(49),
      gap_strokes: u16(50), interp_points: u16(52), drag: u8(54), tz_qhr: i8(55),
      data_crc32: u32(56), hdr_crc32: u32(60),
    };
  }

  function setBlePullProgress(visible, title = '', pct = 0, meta = '') {
    const card = $('blePullProgressCard');
    if (!card) return;
    card.classList.toggle('hidden', !visible);
    if (visible) {
      $('blePullProgTitle').textContent = title;
      $('blePullProgMeta').textContent = meta;
      $('blePullProgBar').style.width = `${Math.max(0, Math.min(100, pct))}%`;
    }
  }

  function renderBoardBadge() {
    const el = $('bleBoardRoleBadge');
    if (!el) return;
    if (!bleSync.hwId) { el.classList.add('hidden'); return; }
    const alias = getBoardAlias(bleSync.hwId);
    el.classList.remove('hidden');
    if (alias) {
      el.textContent = alias.label;
      el.className = 'pill ' + (alias.role === 'DEV' ? 'warn' : (alias.role === 'PROD' ? 'ok' : 'info'));
    } else {
      el.textContent = `板子 ${bleSync.hwId.slice(-6)}`;
      el.className = 'pill info';
    }
  }

  function renderDevicePanel() {
    const panel = $('bleDevPanel');
    const v = bleSync.verInfo, st = bleSync.statInfo;
    if (!panel || !v || !st) { if (panel) panel.classList.add('hidden'); return; }
    panel.classList.remove('hidden');

    $('bleDevProfilePill').textContent = `${v.profile} v${v.fw} · ${v.git}`;
    $('bleDevProfilePill').className = 'pill ' + (v.profile === 'DEBUG' ? 'warn' : 'info');
    $('bleDevHwIdPill').textContent = `HW-ID: ${v.hw_id}`;
    $('bleDevMtuPill').textContent = `MTU ${v.mtu}B`;
    $('bleDevMtuPill').className = 'pill ' + (v.mtu >= 180 ? 'ok' : (v.mtu >= 75 ? 'info' : 'warn'));
    if ($('bleDevClockPill')) {
      const clkPill = $('bleDevClockPill');
      const firstEp = Number(st.clock_first_sync || 0);
      if (st.clock_synced) {
        if (firstEp >= 1700000000) {
          const d = new Date(firstEp * 1000);
          const now = new Date();
          const sameDay = d.getFullYear() === now.getFullYear() && d.getMonth() === now.getMonth() && d.getDate() === now.getDate();
          const p2 = n => String(n).padStart(2, '0');
          const tStr = sameDay
            ? `${p2(d.getHours())}:${p2(d.getMinutes())}:${p2(d.getSeconds())}`
            : `${p2(d.getMonth() + 1)}-${p2(d.getDate())} ${p2(d.getHours())}:${p2(d.getMinutes())}:${p2(d.getSeconds())}`;
          clkPill.textContent = `🕒 已校时 · 首次 ${tStr}`;
          clkPill.title = `本次开机最早精准校时：${d.toLocaleString()}`;
          clkPill.className = 'pill ok';
        } else if (st.clock_trusted === false) {
          clkPill.textContent = '🕒 仅表头时钟 (未精准校时)';
          clkPill.title = '当前仅同步了划船机表头 P2 时钟，尚未收到 P1 精准校时';
          clkPill.className = 'pill warn';
        } else {
          clkPill.textContent = '🕒 已校时';
          clkPill.title = '当前时钟已校准';
          clkPill.className = 'pill ok';
        }
      } else {
        clkPill.textContent = '🕒 未校时';
        clkPill.title = '本次开机尚未完成时钟校准';
        clkPill.className = 'pill warn';
      }
    }
    const rTxt = decodeResetCause(Number(st.reset_cause || 0).toString(16));
    $('bleDevResetPill').textContent = `复位: ${rTxt}`;
    $('bleDevResetPill').className = 'pill ' + (/WDT|锁死/.test(rTxt) ? 'err' : '');

    const bar = $('bleStorageBar'), bz = st.b_zone || {};
    if (bz.mode === 'COACH') {
      const pct = bz.total_pg ? Math.round((bz.pg / bz.total_pg) * 100) : 0;
      const remPg = Math.max(0, bz.total_pg - bz.pg);
      $('bleStorageLabel').textContent = `B 区 COACH-128K（${bz.sessions} 场）`;
      $('bleStoragePct').textContent = `${bz.pg}/${bz.total_pg}p (${pct}%)`;
      bar.style.width = `${Math.min(100, pct)}%`;
      bar.className = 'ble-bar-fill ' + (pct >= 90 ? 'err' : (pct >= 70 ? 'warn' : ''));
      $('bleStorageSub').textContent = remPg > 0
        ? `剩余 ${remPg} 页 · 约可再录 ${remPg * 63} 桨 (~${Math.round(remPg * 63 / 22)} 分钟)`
        : '已满，新场次将自动环形覆盖最旧记录';
    } else {
      const used = (bz.b1_pg || 0) + (bz.b2_pg || 0), tot = (bz.b1_total || 20) + (bz.b2_total || 12);
      const pct = tot ? Math.round((used / tot) * 100) : 0;
      $('bleStorageLabel').textContent = 'B1/B2 DEBUG-128K';
      $('bleStoragePct').textContent = `${used}/${tot}p (${pct}%)`;
      bar.style.width = `${Math.min(100, pct)}%`;
      bar.className = 'ble-bar-fill ' + (pct >= 90 ? 'err' : (pct >= 70 ? 'warn' : ''));
      $('bleStorageSub').textContent = `B1 ${bz.b1_sess || 0} 场 (${bz.b1_pg || 0}/${bz.b1_total || 20}p) · B2 ${bz.b2_sess || 0} 场 (${bz.b2_pg || 0}/${bz.b2_total || 12}p)`;
    }

    const r = st.ram || {}, az = st.a_zone || {};
    const rPct = r.max ? Math.round((r.cnt / r.max) * 100) : 0;
    $('bleRamStatus').textContent = r.active ? `暂存 ${r.cnt}/${r.max}` : `空闲 (${r.cnt}/${r.max})`;
    $('bleRamBar').style.width = `${Math.min(100, rPct)}%`;
    $('bleRamBar').className = 'ble-bar-fill ' + (r.fmask ? 'warn' : '');
    const fStr = faultNamesShort(r.fmask || 0);
    $('bleRamSub').textContent = `A区页 ${az.pg}/${az.total_pg} · 丢弃 ${az.drops || 0} · ${fStr === 'OK' ? '健康 OK' : `告警 [${fStr}]`}`;
    if ($('btnBleFlushQuick')) $('btnBleFlushQuick').classList.toggle('hidden', !(r.cnt > 0));
  }

  function escHtmlStr(s) {
    return String(s ?? '').replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;').replace(/"/g, '&quot;');
  }

  function fmtBleState(st) {
    const v = String(st || '—').toUpperCase();
    if (v === 'CONN') return '<span style="color:#86efac;">CONN</span>';
    if (v === 'ADV') return '<span style="color:#7dd3fc;">ADV</span>';
    if (v === 'DIS') return '<span style="color:#94a3b8;text-decoration:line-through;">DIS(禁)</span>';
    return `<span style="color:#64748b;">${escHtmlStr(v)}</span>`;
  }

  function renderBleSysGrid() {
    const el = $('bleSysGrid');
    const s = bleSync.sysInfo;
    if (!el || !s) { if (el) el.classList.add('hidden'); return; }
    el.classList.remove('hidden');
    const rw = s.rower || {}, bl = s.ble || {}, ant = s.ant || {}, ld = s.led || {};
    const batColor = rw.bat > 0 && rw.bat < 20 ? '#fda4af' : '#86efac';
    const dimLbl = ['正常', '夜间20%', '夜间熄灭'][ld.dim] || '正常';
    const rwName = rw.name ? ` · ${escHtmlStr(rw.name)}` : '';
    el.innerHTML = [
      ['表头 / 电量', `${escHtmlStr(rw.state || '—')} · <span style="color:${batColor}">🔋${rw.bat || 0}%</span>`, `RX ${rw.rx || 0} · 丢包 ${rw.drop_r || 0}/${rw.drop_a || 0}${rwName}`],
      ['三路业务 BLE', `船道:${fmtBleState(bl.pf550)} · PM5:${fmtBleState(bl.pm5)}`, `FTMS:${fmtBleState(bl.ftms)} · 曲线 ${bl.curves || 0}`],
      ['ANT+ FE-C', `${ant.open ? 'OPEN' : 'OFF'} (#${ant.dev || 55000})`, `发包 ${ant.ticks || 0} ticks`],
      ['休眠 &amp; 灯效', `空闲 ${rw.idle_s || 0}/${rw.timeout_s || 0}s`, `LED ${escHtmlStr(ld.mode)} · ${dimLbl}`],
    ].map(([k, v, sub]) => `<div style="background:rgba(16,23,35,0.85); border:1px solid var(--border); border-radius:7px; padding:6px 8px; font-size:11px;"><div class="muted">${k}</div><div style="font-weight:700; margin:2px 0;">${v}</div><div class="muted">${sub}</div></div>`).join('');
  }

  function updateClearTargetOptions() {
    const sel = $('selBleClearTarget');
    if (!sel) return;
    if (bleSync.isDebugBoard || bleSync.profile === 'DEBUG') {
      sel.innerHTML = `
        <option value="events">仅清空 A 区事件 (events)</option>
        <option value="normal">仅清空 B1 正常场次 (normal)</option>
        <option value="fault">仅清空 B2 异常保护区 (fault)</option>
        <option value="all">清空全部 A+B1+B2 (all)</option>`;
    } else {
      sel.innerHTML = `
        <option value="events">仅清空 A 区事件 (events)</option>
        <option value="coach">仅清空 B 区黑匣子 (coach)</option>
        <option value="all">清空全部 A+B 区 (all)</option>`;
    }
  }

  async function bleSendFast(cmd) {
    if (!bleSync.rx) return;
    const data = new TextEncoder().encode(cmd + '\n');
    try { await bleSync.rx.writeValueWithoutResponse(data); } catch { await bleSync.rx.writeValue(data); }
  }

  function bleExecCmd(cmd, timeoutMs = 15000) {
    if (bleSync.busy) return Promise.reject(new Error('上一条蓝牙指令正在执行，请稍候'));
    bleSync.busy = true;
    return new Promise(async (resolve, reject) => {
      bleSync.textChunks = [];
      bleSync.binHdr = null;
      bleSync.binRecs = new Map();
      bleSync.binRecsReceived = 0;
      bleSync.binBytesReceived = 0;
      const finish = (fn, arg) => {
        clearTimeout(timer);
        bleSync.pendingResolve = null;
        bleSync.pendingReject = null;
        bleSync.busy = false;
        fn(arg);
      };
      const timer = setTimeout(() => finish(reject, new Error(`指令 ${cmd} 超时`)), timeoutMs);
      bleSync.pendingResolve = res => finish(resolve, res);
      bleSync.pendingReject = err => finish(reject, err);
      try { await bleSendFast(cmd); } catch (e) { finish(reject, e); }
    });
  }

  async function bleExecJson(cmd, timeoutMs = 10000) {
    const res = await bleExecCmd(cmd, timeoutMs);
    let json = null;
    try { json = JSON.parse(res.text.trim()); } catch {}
    return { ...res, json };
  }

  function onBleNotify(ev) {
    const dv = ev.target.value;
    if (!dv || dv.byteLength < 1) return;
    const ptype = dv.getUint8(0);
    if (ptype === 0x01) {
      bleSync.textChunks.push(new Uint8Array(dv.buffer, dv.byteOffset + 1, dv.byteLength - 1));
    } else if (ptype === 0x02 && dv.byteLength >= 72) {
      bleSync.binHdr = {
        isCoach: dv.getUint8(1), recSize: dv.getUint8(2),
        sliceCnt: dv.getUint16(3, true), startIdx: dv.getUint16(5, true), flags: dv.getUint8(7),
        hdrDv: new DataView(dv.buffer.slice(dv.byteOffset + 8, dv.byteOffset + 72)),
      };
      if (bleSync.activePullSid != null) {
        const tag = (bleSync.binHdr.flags & 1) ? `补包 [${bleSync.binHdr.startIdx}+${bleSync.binHdr.sliceCnt}]` : `0 / ${bleSync.binHdr.sliceCnt} 条`;
        setBlePullProgress(true, `正在拉取 Session #${bleSync.activePullSid} ...`, 2, tag);
      }
    } else if (ptype === 0x03 && dv.byteLength >= 3) {
      const idx = dv.getUint16(1, true);
      const chunk = new Uint8Array(dv.buffer.slice(dv.byteOffset + 3, dv.byteOffset + dv.byteLength));
      if (!bleSync.binRecs.has(idx) && bleSync.binHdr && bleSync.binHdr.recSize > 0) {
        bleSync.binRecsReceived += Math.floor(chunk.length / bleSync.binHdr.recSize);
        bleSync.binBytesReceived += chunk.length;
      }
      bleSync.binRecs.set(idx, chunk);
      if (bleSync.binHdr && bleSync.binHdr.sliceCnt > 0 && bleSync.activePullSid != null) {
        const pct = Math.min(99, Math.round((bleSync.binRecsReceived / bleSync.binHdr.sliceCnt) * 100));
        const dtS = Math.max(0.05, (performance.now() - bleSync.pullT0) / 1000);
        const kbps = (bleSync.binBytesReceived / 1024 / dtS).toFixed(1);
        setBlePullProgress(true, `正在拉取 Session #${bleSync.activePullSid} ...`, pct,
          `${bleSync.binRecsReceived}/${bleSync.binHdr.sliceCnt} (${pct}%) · ${kbps} KB/s`);
      }
    } else if (ptype === 0x04 && dv.byteLength >= 7) {
      const status = dv.getUint8(2), crc32 = dv.getUint32(3, true);
      const totalLen = bleSync.textChunks.reduce((a, b) => a + b.length, 0);
      const merged = new Uint8Array(totalLen);
      let pos = 0;
      for (const c of bleSync.textChunks) { merged.set(c, pos); pos += c.length; }
      const text = new TextDecoder().decode(merged);
      const cb = bleSync.pendingResolve;
      if (cb) cb({ status, crc32, text, binHdr: bleSync.binHdr, binRecs: bleSync.binRecs });
    } else if (ptype === 0x05 && dv.byteLength >= 3) {
      const rsn = dv.getUint8(1), rem = dv.getUint8(2);
      const rTxt = EXIT_RSN_MAP[rsn] || `原因#${rsn}`;
      $('bleExitWarnText').textContent = `${rTxt}，日志传输连接即将在 ${rem}s 内断开。`;
      $('bleExitWarnBanner').classList.remove('hidden');
      logBle(`[!] ${rTxt} -> 日志传输连接即将在 ${rem}s 内断开`);
    } else if (ptype === 0x06 && dv.byteLength >= 4) {
      const ttl = dv.getUint16(2, true);
      $('bleExitWarnBanner').classList.add('hidden');
      logBle(`[OK] 板子已确认进入保持连接态（安全上限 ${ttl}s）`);
      S.showToast(`已保持蓝牙连接（安全上限 ${ttl}s）`);
    }
  }

  function renderSessionTable() {
    const body = $('bleSessBody');
    if (!bleSync.sessions.length) {
      body.innerHTML = `<tr><td colspan="10" class="muted" style="text-align:center; padding:12px;">板载存储暂无离线场次</td></tr>`;
      updateAllBadges();
      return;
    }
    const hist = getSyncHistory();
    body.innerHTML = bleSync.sessions.map(s => {
      const rec = hist[sessionKey(bleSync.hwId, s)];
      let stBadge = '<span class="pill info">新场次</span>';
      let isNew = true;
      if (rec && rec.exportedAt) { stBadge = '<span class="pill ok">✓ 已导出</span>'; isNew = false; }
      else if (rec && rec.pulledAt) { stBadge = '<span class="pill ok">已拉取</span>'; isNew = false; }
      const normTs = normalizeBoardEpoch(s.ts, s.tz).ts;
      const timeStr = formatEpochShort(normTs);
      const timeBootCell = timeStr ? `<b>${timeStr}</b> <span class="muted">B${s.boot}</span>` : `B${s.boot}`;
      const fStr = faultNamesShort(s.fmask || 0);
      const pgFaultCell = fStr !== 'OK'
        ? `${s.pgs}p <span class="pill warn" title="${fStr}">⚠ ${fStr}</span>`
        : `${s.pgs}p <span class="muted">OK</span>`;
      return `
        <tr class="${isNew ? 'row-new' : ''}">
          <td><b>#${s.id}</b></td><td>${timeBootCell}</td><td>${stBadge}</td><td>${s.m}m</td><td>${Math.floor(s.dur / 60)}:${String(s.dur % 60).padStart(2, '0')}</td>
          <td>${s.w}W</td><td>${s.hr_a}/${s.hr_m}</td><td>${s.strokes}</td><td>${pgFaultCell}</td>
          <td><button class="ble-pull-one ${isNew ? 'primary' : ''}" data-sid="${s.id}" style="padding:3px 9px;">拉取</button></td>
        </tr>`;
    }).join('');
    body.querySelectorAll('.ble-pull-one').forEach(btn => {
      btn.onclick = () => blePullOneSession(Number(btn.dataset.sid)).catch(e => logBle(`[ERR] ${e.message}`));
    });
    updateAllBadges();
  }

  async function bleRefreshList(syncTimeFirst = false) {
    const v = await bleExecJson('VER', 6000);
    if (!v.json) throw new Error('固件不是 PF550-Sync v2 JSON 协议，请刷入最新固件');
    bleSync.verInfo = v.json;
    bleSync.fwVer = `v${v.json.fw} [${v.json.profile}]`;
    bleSync.profile = (v.json.profile || '').toUpperCase();
    bleSync.hwId = (v.json.hw_id || '').toUpperCase();
    bleSync.caps = new Set(v.json.caps || []);
    if ($('bleOpsSimRow')) $('bleOpsSimRow').classList.toggle('hidden', !bleSync.caps.has('sim'));
    renderBoardBadge();
    logBle(`[VER] PF550_Z v${v.json.fw} [${v.json.profile}] git=${v.json.git} hw=${bleSync.hwId} mtu=${v.json.mtu}B`);

    if (syncTimeFirst && bleSync.caps.has('time')) {
      const ep = Math.floor(Date.now() / 1000);
      const tz = Math.round(-new Date().getTimezoneOffset() / 15);
      const tm = await bleExecJson(`TIME ${ep} ${tz}`, 5000);
      if (tm.status === 0) logBle(`[TIME] 自动校时成功 (${new Date(ep * 1000).toLocaleString()}, UTC${tz >= 0 ? '+' : ''}${tz / 4})`);
    }

    const st = await bleExecJson('STAT', 6000);
    bleSync.statInfo = st.json;
    renderDevicePanel();

    const ls = await bleExecJson('LIST', 10000);
    if (ls.json) {
      bleSync.isDebugBoard = ls.json.mode === 'DEBUG';
      bleSync.sessions = ls.json.sessions || [];
    } else {
      bleSync.sessions = [];
    }
    updateClearTargetOptions();
    renderSessionTable();
  }

  function initBleRpeControls() {
    const rpeWrap = $('bleRpeBtns'), tagWrap = $('bleTagBtns');
    if (!rpeWrap || !tagWrap) return;
    rpeWrap.innerHTML = Array.from({ length: 10 }, (_, i) =>
      `<span class="ble-chip rpe-chip" data-rpe="${i + 1}">${i + 1}</span>`
    ).join('');
    rpeWrap.querySelectorAll('.rpe-chip').forEach(el => {
      el.onclick = () => {
        if (!bleSync.lastPulled) return;
        const v = Number(el.dataset.rpe);
        const fb = bleSync.lastPulled.feedback;
        fb.rpe = fb.rpe === v ? null : v;
        syncBleRpe();
      };
    });
    tagWrap.innerHTML = QUICK_TAGS.map(t => `<span class="ble-chip tag-chip" data-tag="${t}">${t}</span>`).join('');
    tagWrap.querySelectorAll('.tag-chip').forEach(el => {
      el.onclick = () => {
        if (!bleSync.lastPulled) return;
        const tag = el.dataset.tag;
        const tags = bleSync.lastPulled.feedback.tags;
        const idx = tags.indexOf(tag);
        if (idx >= 0) tags.splice(idx, 1); else tags.push(tag);
        syncBleRpe();
      };
    });
    $('inpBleUserNote').oninput = () => {
      if (!bleSync.lastPulled) return;
      bleSync.lastPulled.feedback.note = $('inpBleUserNote').value.trim();
      syncBleRpe();
    };
  }

  function syncBleRpe() {
    const lp = bleSync.lastPulled;
    if (!lp) return;
    const fb = lp.feedback;
    if (fb.rpe || fb.tags.length || fb.note) {
      lp.rawObj.user_feedback = { rpe: fb.rpe, tags: fb.tags.slice(), note: fb.note, updated_at: new Date().toISOString() };
    } else {
      delete lp.rawObj.user_feedback;
    }
    $('bleRpeBtns').querySelectorAll('.rpe-chip').forEach(el => el.classList.toggle('active', Number(el.dataset.rpe) === fb.rpe));
    $('bleTagBtns').querySelectorAll('.tag-chip').forEach(el => el.classList.toggle('active', fb.tags.includes(el.dataset.tag)));
    if ($('inpBleUserNote').value !== fb.note) $('inpBleUserNote').value = fb.note;
    const parts = [];
    if (fb.rpe) parts.push(`RPE ${fb.rpe}/10`);
    if (fb.tags.length) parts.push(fb.tags.join(' · '));
    if (fb.note) parts.push('含备注');
    $('bleRpeSummaryTag').textContent = parts.length ? parts.join(' | ') : '未填写';
  }

  function renderBleEventsViewer() {
    const viewer = $('bleEventsViewer');
    const bar = $('bleEvFilterBar');
    if (!viewer) return;
    if (!bleSync.lastEventsText) {
      viewer.classList.add('hidden');
      if (bar) bar.classList.add('hidden');
      return;
    }
    viewer.classList.remove('hidden');
    if (bar) bar.classList.remove('hidden');
    const lvl = $('selBleEventLvl').value;
    const q = $('inpBleEventSearch').value.trim().toLowerCase();
    const lines = bleSync.lastEventsText.split(/\r?\n/).filter(Boolean);
    const filtered = lines.filter(ln => {
      const isFlt = /\[FLT\]|FAULT/i.test(ln);
      const isErr = /\[ERR\]|<err>/i.test(ln);
      const isWrn = /\[WRN\]|<wrn>/i.test(ln);
      if (lvl === 'ERR' && !(isErr || isFlt)) return false;
      if (lvl === 'WARN' && !(isWrn || isErr || isFlt)) return false;
      if (q && !ln.toLowerCase().includes(q)) return false;
      return true;
    });
    if (!filtered.length) {
      viewer.innerHTML = '<div class="muted" style="padding:6px;">当前筛选条件下无匹配事件</div>';
      return;
    }
    viewer.innerHTML = filtered.map(ln => {
      let cls = '';
      if (/\[FLT\]|FAULT/i.test(ln)) cls = 'flt';
      else if (/\[ERR\]|<err>/i.test(ln)) cls = 'err';
      else if (/\[WRN\]|<wrn>/i.test(ln)) cls = 'wrn';
      const safe = ln.replace(/[&<>]/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;' }[c]));
      return `<div class="ble-ev-ln ${cls}">${safe}</div>`;
    }).join('');
    viewer.scrollTop = viewer.scrollHeight;
  }

  async function blePullOneSession(sid, attempt = 1) {
    bleSync.activePullSid = sid;
    bleSync.pullT0 = performance.now();
    setBlePullProgress(true, `正在拉取 Session #${sid}${attempt > 1 ? ` (重试 #${attempt})` : ''} ...`, 1, '等待 72B 数据头...');
    logBle(`[pull] 正在无线拉取 Session #${sid}${attempt > 1 ? ` (全量重试 #${attempt})` : ''} ...`);
    let res;
    try { res = await bleExecCmd(`DUMP ${sid}`, 25000); }
    catch (e) { setBlePullProgress(false); bleSync.activePullSid = null; throw e; }
    if (res.status !== 0 || !res.binHdr) {
      setBlePullProgress(false); bleSync.activePullSid = null;
      logBle(`[ERR] 拉取 #${sid} 失败 (status=${res.status}) ${res.text.trim()}`);
      return;
    }
    const { isCoach, recSize, hdrDv } = res.binHdr;
    const hdr = decodeSessHdr64v3(hdrDv);
    const recCount = hdr.records;
    const ordered = new Uint8Array(recCount * recSize);
    const gotBitmap = new Uint8Array(recCount);

    const patchRecs = recsMap => {
      for (const [absIdx, chunk] of recsMap.entries()) {
        const off = absIdx * recSize;
        if (absIdx >= recCount || off + chunk.length > ordered.length) continue;
        ordered.set(chunk, off);
        const cnt = Math.floor(chunk.length / recSize);
        for (let k = 0; k < cnt && absIdx + k < recCount; k++) gotBitmap[absIdx + k] = 1;
      }
    };
    patchRecs(res.binRecs);

    for (let round = 1; round <= 2; round++) {
      const missing = findMissingRanges(gotBitmap);
      if (!missing.length) break;
      const missTotal = missing.reduce((a, r) => a + r.count, 0);
      logBle(`[patch] Session #${sid} 第 ${round} 轮精准补包：缺失 ${missTotal} 条（${missing.length} 区间）`);
      for (const rg of missing) {
        const pr = await bleExecCmd(`DUMP ${sid} ${rg.start} ${rg.count}`, 15000);
        if (pr.status === 0 && pr.binHdr) patchRecs(pr.binRecs);
      }
    }

    const stillMissing = findMissingRanges(gotBitmap).length;
    const calcCrc = recCount > 0 ? S.crc32Ieee(ordered) : 0;
    const crcOk = (recCount === 0) || (hdr.data_crc32 ? calcCrc === (hdr.data_crc32 >>> 0) : calcCrc === (res.crc32 >>> 0));
    if (stillMissing > 0 || !crcOk) {
      logBle(`[WARN] Session #${sid} 校验未过 (缺区间=${stillMissing}, calc=0x${calcCrc.toString(16)}, hdr=0x${(hdr.data_crc32 >>> 0).toString(16)})`);
      if (attempt < 2) {
        await new Promise(r => setTimeout(r, 350));
        return blePullOneSession(sid, attempt + 1);
      }
      setBlePullProgress(false); bleSync.activePullSid = null;
      S.showToast(`Session #${sid} 校验失败，请重试`);
      return;
    }
    const dt = ((performance.now() - bleSync.pullT0) / 1000).toFixed(2);
    setBlePullProgress(true, `Session #${sid} 拉取完成 (CRC32 OK)`, 100, `${recCount} 条 · ${dt}s`);
    setTimeout(() => { if (bleSync.activePullSid === sid) { setBlePullProgress(false); bleSync.activePullSid = null; } }, 1200);

    const norm = normalizeBoardEpoch(hdr.start_time, hdr.tz_qhr);
    const startedIso = epochToIsoWithTz(norm.ts, hdr.tz_qhr);
    const isUnchecked = (norm.ts >= EPOCH_MIN && hdr.tz_qhr === -127);
    const clockStatus = isUnchecked ? 'unchecked' : (norm.ts >= EPOCH_MIN ? 'trusted' : 'unsynced');
    const fileDateObj = (norm.ts >= EPOCH_MIN) ? new Date(norm.ts * 1000) : new Date();
    const fileStamp = (norm.ts >= EPOCH_MIN)
      ? (tsStampFromDate(fileDateObj) + (isUnchecked ? '_unchecked' : ''))
      : 'notime';
    if (norm.corrected) {
      logBle(`[TIME] 检测到旧版 +UTC 偏移，已自动纠偏为 ${formatEpochShort(norm.ts)}`);
    }
    const sKey = sessionKey(bleSync.hwId, { boot: hdr.boot_seq, id: sid, m: hdr.meters, strokes: recCount });
    if (isCoach !== 1) {
      const dv = new DataView(ordered.buffer);
      const rows = ['rel_s,drx,dtx,meters,watts,pace,spm,hr,max_dt_s,q_drops,flags'];
      for (let i = 0; i < recCount; i++) {
        const o = i * recSize;
        if (o + 16 <= ordered.length) {
          const dtDs = dv.getUint8(o + 12);
          rows.push([
            dv.getUint16(o, true), dv.getUint8(o + 2), dv.getUint8(o + 3),
            dv.getUint16(o + 4, true), dv.getUint16(o + 6, true), dv.getUint16(o + 8, true),
            dv.getUint8(o + 10), dv.getUint8(o + 11),
            `${Math.floor(dtDs / 10)}.${dtDs % 10}`, dv.getUint8(o + 13), `0x${dv.getUint16(o + 14, true).toString(16)}`
          ].join(','));
        }
      }
      const csvName = `pf550_debug_B${String(hdr.boot_seq).padStart(3, '0')}_S${String(sid).padStart(3, '0')}_${fileStamp}.csv`;
      S.downloadBlob(new Blob([rows.join('\n') + '\n'], { type: 'text/csv;charset=utf-8' }), csvName);
      markSyncHistory(sKey, { pulledAt: new Date().toISOString(), exportedAt: new Date().toISOString() });
      renderSessionTable();
      logBle(`[OK] 已拉取 DEBUG 场次 #${sid} (${recCount} ticks, CRC32 OK, ${dt}s) -> ${csvName}`);
      return;
    }

    const dv = new DataView(ordered.buffer);
    const strokes = [];
    let anyFlags = 0;
    for (let i = 0; i < recCount; i++) {
      const o = i * 64;
      const peak = dv.getUint16(o + 8, true);
      const rawPtsCnt = dv.getUint8(o + 19);
      anyFlags |= dv.getUint16(o + 22, true);
      const rawPts = decodeCoachCurveDPCM2(dv, o + 24, peak, rawPtsCnt);
      const relSec = dv.getUint16(o, true);
      const ts = `${String(Math.floor(relSec / 3600)).padStart(2, '0')}:${String(Math.floor((relSec % 3600) / 60)).padStart(2, '0')}:${String(relSec % 60).padStart(2, '0')}`;
      strokes.push({
        id: i + 1, source: `PF550-Sync v2 BLE (B${hdr.boot_seq} #${sid} v3 ${rawPts.length}pt)`, tag: '正常拉桨',
        capturedAt: ts, rawPts, pm5Pts: null,
        pm5DriveMs: dv.getUint16(o + 12, true), pm5MaxPos: dv.getUint16(o + 14, true),
        pm5Gap: dv.getUint8(o + 20), pm5Interp: dv.getUint8(o + 21),
        frags: [], posTrace: [],
        meta: {
          meters: dv.getUint16(o + 2, true), watts: dv.getUint16(o + 4, true),
          pace: dv.getUint16(o + 6, true), spm: dv.getUint8(o + 16),
          hr: dv.getUint8(o + 17), drag: dv.getUint8(o + 18)
        }
      });
    }

    const activeLinks = ['Rower'];
    if (anyFlags & 0x02) activeLinks.push('PF-R550 船道');
    if (anyFlags & 0x04) activeLinks.push('ErgData PM5');
    if (anyFlags & 0x08) activeLinks.push('FTMS');
    if (anyFlags & 0x10) activeLinks.push('ANT+ FE-C');
    if (hdr.max_hr > 0) activeLinks.push('心率 HR');

    const datePart = `${fileDateObj.getFullYear()}${String(fileDateObj.getMonth() + 1).padStart(2, '0')}${String(fileDateObj.getDate()).padStart(2, '0')}`;
    const rawFilename = `pf550_ble_B${String(hdr.boot_seq).padStart(3, '0')}_S${String(sid).padStart(3, '0')}_${fileStamp}.json`;
    const rawObj = {
      exportedAt: new Date().toISOString(),
      tool: 'PF550_Z Studio (BLE PF550-Sync v2)',
      board_session: {
        session_id: hdr.session_id, boot_seq: hdr.boot_seq, version: hdr.version, end_reason: hdr.end_reason,
        hw_id: bleSync.hwId || undefined,
        started_at: startedIso || undefined,
        clock_status: clockStatus,
        start_epoch_s: norm.ts >= EPOCH_MIN ? norm.ts : 0,
        tz_qhr: hdr.tz_qhr,
        meters: hdr.meters, duration_s: hdr.duration_s, strokes_total: hdr.strokes_total,
        avg_watts: hdr.avg_watts, calories: hdr.calories, avg_hr: hdr.avg_hr, max_hr: hdr.max_hr,
        drag: hdr.drag, rx_total: hdr.rx_total, tx_total: hdr.tx_total,
        row_drops: hdr.row_drops, aux_drops: hdr.aux_drops, pf550_skips: hdr.pf550_skips,
        gap_strokes: hdr.gap_strokes, interp_points: hdr.interp_points,
        fault_mask: hdr.fault_mask, active_links: activeLinks, fw_version: bleSync.fwVer,
      },
      strokes,
    };

    const rep = S.extractLocalReportFromRaw(rawObj, rawFilename);
    rep.session_id = `${datePart}_B${String(hdr.boot_seq).padStart(3, '0')}_S${String(hdr.session_id).padStart(3, '0')}`;
    if (startedIso) rep.date = startedIso.slice(0, 10);
    rep.summary.distance_m = hdr.meters || rep.summary.distance_m;
    rep.summary.duration_sec = hdr.duration_s;
    rep.summary.duration_str = `${Math.floor(hdr.duration_s / 60)}:${String(hdr.duration_s % 60).padStart(2, '0')}`;
    if (hdr.avg_watts) rep.summary.avg_watts = hdr.avg_watts;
    if (hdr.calories) rep.summary.calories = hdr.calories;
    if (hdr.avg_hr) rep.summary.avg_hr = hdr.avg_hr;
    if (hdr.max_hr) rep.summary.max_hr = hdr.max_hr;
    if (rep.summary.avg_hr > 0) rep.summary.watts_per_hr = +(rep.summary.avg_watts / rep.summary.avg_hr).toFixed(2);
    rep.firmware_health = {
      available: true, fw_version: bleSync.fwVer, health_grade: hdr.fault_mask === 0 ? 'EXCELLENT' : 'WARN',
      active_links: activeLinks, rx_frames_delta: hdr.rx_total,
      drop_rx: hdr.row_drops, drop_tx: hdr.aux_drops, wrn_err_count: hdr.fault_mask ? 1 : 0,
      disconnects: (hdr.fault_mask & 1) ? 1 : 0, pm5_auto_ready: hdr.end_reason === 0,
      hdrs_total: recCount, gap_strokes: hdr.gap_strokes,
      gap_rate_pct: +(hdr.gap_strokes / Math.max(1, recCount) * 100).toFixed(2),
      interp_points: hdr.interp_points, dt_gt_130_pct: 0, max_dt_ms: 0
    };

    const dsId = `ble_B${hdr.boot_seq}_S${sid}`;
    S.upsertDataset({
      id: dsId,
      label: `📡 板载 B${hdr.boot_seq} #${sid} (${hdr.meters}m • ${recCount} 桨)`,
      strokes,
      rawExport: rawObj,
      reportId: rep.session_id,
    }, true);
    S.upsertReport(rep, true);

    bleSync.lastPulled = {
      key: sKey, datasetId: dsId, reportId: rep.session_id, rawObj, rawFilename, strokes,
      feedback: { rpe: null, tags: [], note: '' },
    };
    markSyncHistory(sKey, { pulledAt: new Date().toISOString() });
    renderSessionTable();

    const startBadge = formatEpochRange(norm.ts, hdr.duration_s);
    $('blePulledSummary').textContent = `✅ Session #${sid} (${startBadge ? startBadge + ' · ' : ''}${hdr.meters}m, ${recCount} 桨, CRC32 OK, ${dt}s) 已同步至实验室与复盘看板`;
    const faults = decodeFaultMask(hdr.fault_mask);
    if ($('blePulledHealthPill')) {
      $('blePulledHealthPill').textContent = faults.length === 0 ? 'CRC32 OK · 固件优' : `CRC32 OK · ${faults.length} 项告警`;
      $('blePulledHealthPill').className = 'pill ' + (faults.length === 0 ? 'ok' : 'warn');
    }
    if ($('blePulledFaultDetail')) {
      if (faults.length > 0) {
        $('blePulledFaultDetail').textContent = `⚠️ 本场触发固件告警 (0x${hdr.fault_mask.toString(16)})：${faults.join('；')}`;
        $('blePulledFaultDetail').classList.remove('hidden');
      } else {
        $('blePulledFaultDetail').classList.add('hidden');
      }
    }
    syncBleRpe();
    $('blePulledActions').classList.remove('hidden');
    logBle(`[OK] Session #${sid} (${hdr.meters}m, ${recCount} 桨, CRC32 OK) 无线拉取完成 (${dt}s)`);
    S.showToast(`无线拉取成功：#${sid} (${hdr.meters}m, ${dt}s)`);
  }

  // ============================================================================
  // 2. USB Web Serial + Live 0x0140 / 0x003D Assembly + BLE Live Bypass
  // ============================================================================
  function stripAnsi(s) { return s.replace(/\x1b\[[0-9;]*[A-Za-z]/g, '').replace(/\r/g, ''); }
  function parseKV(str) {
    const out = {}, re = /(\w+)=([^\s]+)/g;
    let m;
    while ((m = re.exec(str)) !== null) out[m[1]] = m[2];
    return out;
  }

  function finalizeRawBuffer(ctxKey, reason) {
    const cur = live[ctxKey];
    if (!cur) return;
    live[ctxKey] = null;
    const cnt = Math.min(S.PM5_MAX_PTS, Math.floor(cur.bytesLen / 2));
    const pts = [];
    for (let i = 0; i < cnt; i++) pts.push(cur.buf[i] === null ? 0 : cur.buf[i]);
    while (pts.length > 1 && pts[pts.length - 1] === 0) pts.pop();
    if (pts.length < 2) return;
    const posTrace = ctxKey === 'blePfRaw' ? live.blePfPosTrace.slice() : [];
    if (ctxKey === 'blePfRaw') live.blePfPosTrace = [];
    S.lab.addLiveStroke({
      source: cur.source, wallMs: cur.wallMs, t0: cur.t0,
      driveMs: Math.max(0, cur.lastT - cur.t0), reason,
      rawPts: pts, pm5Pts: null, pm5Source: null,
      frags: cur.frags, posTrace, meta: cur.meta,
    });
  }

  function feedRawFragment(ctxKey, frag) {
    const startNew = (frag.foff === 0 && frag.off === 0);
    if (startNew && live[ctxKey] && live[ctxKey].bytesLen >= 4) finalizeRawBuffer(ctxKey, 'next_off0');
    if (!live[ctxKey] || startNew) {
      live[ctxKey] = {
        source: ctxKey === 'serRaw' ? 'USB串口 (0x0140)' : 'BLE PF-R550 (0x0140)',
        wallMs: Date.now(), t0: frag.t, lastT: frag.t,
        buf: new Array(S.PM5_MAX_PTS).fill(null), bytesLen: 0,
        frags: [], posTrace: [], meta: frag.meta || {},
      };
    }
    const cur = live[ctxKey];
    const dt = frag.t - cur.lastT;
    cur.lastT = frag.t;
    cur.meta = { ...cur.meta, ...(frag.meta || {}) };

    let status = 'OK';
    if (frag.off > cur.bytesLen) status = `GAP(+${frag.off - cur.bytesLen}B)`;
    else if (frag.off < cur.bytesLen) status = `OVERLAP(${frag.off}<${cur.bytesLen})`;
    if (frag.pts.slice(0, -1).some(v => v === 0)) status = status === 'OK' ? 'MID-ZERO' : `${status}+MID-ZERO`;

    const baseIdx = Math.floor(frag.off / 2);
    for (let i = 0; i < frag.pts.length; i++) {
      const idx = baseIdx + i;
      if (idx < S.PM5_MAX_PTS) cur.buf[idx] = frag.pts[i];
    }
    const endBytes = frag.off + frag.pts.length * 2;
    if (endBytes > cur.bytesLen) cur.bytesLen = endBytes;
    cur.frags.push({ dt, off: frag.off, foff: frag.foff, blen: frag.fblen, npts: frag.pts.length, pos: frag.pos, first: frag.pts[0], last: frag.pts[frag.pts.length - 1], status });
    if (frag.pts[frag.pts.length - 1] === 0 && cur.bytesLen >= 4) finalizeRawBuffer(ctxKey, 'zero_term');
  }

  function tryAttachPm5ToLatestStroke(pm5Obj) {
    if (live.serRaw && live.serRaw.bytesLen >= 4) finalizeRawBuffer('serRaw', 'pm5_timeout');
    const now = Date.now();
    const arr = S.getDataset('live').strokes;
    for (let i = arr.length - 1; i >= Math.max(0, arr.length - 3); i--) {
      const st = arr[i];
      if (!st.pm5Pts && Math.abs(now - (st.wallMs || 0)) < 3500) {
        st.pm5Pts = pm5Obj.pts; st.pm5Source = pm5Obj.source;
        st.pm5DriveMs = pm5Obj.driveMs; st.pm5MaxPos = pm5Obj.maxPos;
        st.pm5Gap = pm5Obj.gap || 0; st.pm5Interp = pm5Obj.interp || 0;
        st.pm5Err = pm5Obj.err || 0; st.pm5Sub = pm5Obj.sub || '';
        st.analysis = S.analyzeStroke(st);
        if (S.activeDatasetId === 'live') S.lab.renderAllLab();
        return true;
      }
    }
    S.lab.addLiveStroke({
      source: pm5Obj.source || 'PM5 BLE', wallMs: now, rawPts: null, pm5Pts: pm5Obj.pts,
      pm5Source: pm5Obj.source || 'PM5 BLE', pm5DriveMs: pm5Obj.driveMs || 0, pm5MaxPos: pm5Obj.maxPos || 0,
      pm5Gap: pm5Obj.gap || 0, pm5Interp: pm5Obj.interp || 0, pm5Err: pm5Obj.err || 0,
      frags: [], posTrace: [], meta: pm5Obj.meta || {},
    });
    return false;
  }

  function processSerialLine(rawLine, isImport = false) {
    const line = stripAnsi(rawLine).trim();
    if (!line) return;
    if (!isImport) appendTerminal(line);

    let idx = line.indexOf('FC_FRAG ');
    if (idx >= 0) {
      const kv = parseKV(line.slice(idx + 8));
      const pts = (kv.pts || '').split(',').filter(Boolean).map(Number).filter(Number.isFinite);
      if (pts.length) {
        feedRawFragment('serRaw', {
          t: Number(kv.t) || 0, len: Number(kv.len) || 0, foff: Number(kv.foff) || 0,
          fblen: Number(kv.fblen) || pts.length * 2, off: Number(kv.off) || 0, pos: Number(kv.pos) || 0,
          pts, meta: { spm: Number(kv.spm) || 0, watts: Number(kv.w) || 0, pace: Number(kv.pace) || 0, drag: Number(kv.drag) || 0, meters: Number(kv.m) || 0, strokes: Number(kv.s) || 0 }
        });
      }
      return;
    }

    idx = line.indexOf('FC_POS ');
    if (idx >= 0) {
      const kv = parseKV(line.slice(idx + 7));
      const t0 = Number(kv.t0) || 0, startIdx = Number(kv.idx) || 0;
      if (startIdx === 0) { live.serPos = []; live.serPosT0 = t0; }
      for (const pr of (kv.pairs || '').split(',').filter(Boolean)) {
        const [dtS, vS] = pr.split(':');
        const dt = Number(dtS), v = Number(vS);
        if (Number.isFinite(dt) && Number.isFinite(v)) live.serPos.push({ dt, pos: v });
      }
      const arr = S.getDataset('live').strokes;
      for (let i = arr.length - 1; i >= Math.max(0, arr.length - 3); i--) {
        if (arr[i].t0 === t0 || Math.abs((arr[i].t0 || 0) - t0) < 50) {
          arr[i].posTrace = live.serPos.slice();
          if (!isImport && S.activeDatasetId === 'live') S.lab.renderAllLab();
          break;
        }
      }
      return;
    }

    idx = line.indexOf('FC_PM5_HDR ');
    if (idx >= 0) {
      const kv = parseKV(line.slice(idx + 11));
      live.serPm5 = {
        source: 'USB串口实发 (0x003D)', t: Number(kv.t) || 0, stroke: Number(kv.stroke) || 0,
        expectedPts: Number(kv.pts) || 0, driveMs: Number(kv.drive) || 0, maxPos: Number(kv.pos) || 0,
        gap: Number(kv.gap) || 0, interp: Number(kv.interp) || 0, err: Number(kv.err) || 0, sub: kv.sub || '', pts: [],
      };
      return;
    }

    idx = line.indexOf('FC_PM5_DAT ');
    if (idx >= 0 && live.serPm5) {
      const kv = parseKV(line.slice(idx + 11));
      const start = Number(kv.idx) || 0;
      const pts = (kv.pts || '').split(',').filter(Boolean).map(Number).filter(Number.isFinite);
      for (let i = 0; i < pts.length; i++) live.serPm5.pts[start + i] = pts[i];
      if (live.serPm5.pts.length >= live.serPm5.expectedPts) {
        const done = live.serPm5; live.serPm5 = null;
        tryAttachPm5ToLatestStroke(done);
      }
    }
  }

  async function sendSerialCmd(cmd) {
    if (!live.serialWriter) { appendTerminal(`[提示] 串口未连接，无法发送: ${cmd}`, 'ln-err'); return; }
    await live.serialWriter.write(new TextEncoder().encode(cmd + '\r\n'));
    appendTerminal(`>>> ${cmd}`, 'ln-tx');
  }

  async function toggleSerial() {
    if (live.serialPort) {
      live.serialKeepReading = false;
      try { if (live.serialReader) await live.serialReader.cancel(); } catch {}
      try { if (live.serialWriter) live.serialWriter.releaseLock(); } catch {}
      try { await live.serialPort.close(); } catch {}
      live.serialPort = null; live.serialReader = null; live.serialWriter = null;
      updateAllBadges();
      appendTerminal('[串口] 已断开', 'ln-tx');
      return;
    }
    if (!('serial' in navigator)) return alert('当前浏览器不支持 Web Serial，请使用 Chrome/Edge 通过 http://127.0.0.1:8765 打开。');
    try {
      const port = await navigator.serial.requestPort({ filters: [{ usbVendorId: 0x2FE3 }, { usbVendorId: 0x239A }] })
        .catch(() => navigator.serial.requestPort());
      await port.open({ baudRate: 115200 });
      live.serialPort = port;
      live.serialWriter = port.writable.getWriter();
      live.serialKeepReading = true;
      S.activeDatasetId = 'live';
      updateAllBadges();
      appendTerminal('[串口] 已连接 (115200 8N1)，自动开启 pf curve on ...', 'ln-pm5');
      S.showToast('USB 串口已连接，已自动开启力曲线抓包');
      readSerialLoop(port);
      setTimeout(() => sendSerialCmd('pf curve on'), 350);
    } catch (e) {
      if (e.name !== 'NotFoundError') appendTerminal(`[串口错误] ${e.message}`, 'ln-err');
    }
  }

  async function readSerialLoop(port) {
    const decoder = new TextDecoder();
    let carry = '';
    try {
      while (port.readable && live.serialKeepReading) {
        const reader = port.readable.getReader();
        live.serialReader = reader;
        try {
          while (true) {
            const { value, done } = await reader.read();
            if (done) break;
            carry += decoder.decode(value, { stream: true });
            const lines = carry.split('\n');
            carry = lines.pop();
            for (const ln of lines) processSerialLine(ln, false);
          }
        } finally { reader.releaseLock(); live.serialReader = null; }
      }
    } catch (e) {
      if (live.serialKeepReading) appendTerminal(`[串口断开] ${e.message}`, 'ln-err');
    } finally {
      if (live.serialPort === port) {
        try { if (live.serialWriter) live.serialWriter.releaseLock(); } catch {}
        try { await port.close(); } catch {}
        live.serialPort = null; live.serialWriter = null;
        updateAllBadges();
      }
    }
  }

  async function toggleBlePf() {
    if (live.blePfDev && live.blePfDev.gatt.connected) {
      live.blePfDev.gatt.disconnect(); live.blePfDev = null; updateAllBadges(); return;
    }
    if (!('bluetooth' in navigator)) return alert('当前浏览器不支持 Web Bluetooth。');
    try {
      const dev = await navigator.bluetooth.requestDevice({ filters: [{ namePrefix: 'PF-R550' }], optionalServices: [UUID_FTMS_SVC, UUID_PF_SVC] });
      dev.addEventListener('gattserverdisconnected', () => { live.blePfDev = null; updateAllBadges(); appendTerminal('[BLE PF-R550] 已断开', 'ln-tx'); });
      const srv = await dev.gatt.connect();
      const ftms = await srv.getPrimaryService(UUID_FTMS_SVC);
      const ch2ad1 = await ftms.getCharacteristic(UUID_2AD1);
      await ch2ad1.startNotifications();
      ch2ad1.addEventListener('characteristicvaluechanged', ev => {
        const dv = ev.target.value, len = dv.byteLength;
        if (len >= 19 && dv.getUint8(0) === 0xFE && (dv.getUint8(1) === 0x00 || dv.getUint8(1) === 0x02)) {
          live.blePfMeta.spm = dv.getUint8(2);
          live.blePfMeta.strokes = dv.getUint16(3, true);
          live.blePfMeta.meters = dv.getUint8(6) | (dv.getUint8(7) << 8) | (dv.getUint8(8) << 16);
          live.blePfMeta.pace = dv.getUint16(9, true);
          live.blePfMeta.watts = Math.max(0, dv.getInt16(13, true));
          live.blePfMeta.drag = dv.getUint16(17, true);
        } else if (len >= 6 && dv.getUint8(0) === 0x01 && dv.getUint8(1) === 0x40) {
          const blen = dv.getUint8(2), off = dv.getUint8(3);
          if (blen < 2 || 4 + blen > len) return;
          const pts = [];
          for (let i = 0; i < Math.floor(blen / 2); i++) pts.push(dv.getUint16(4 + i * 2, true));
          const nowMs = Math.round(performance.now());
          if (off === 0) { live.blePfDriveT0 = nowMs; live.blePfPosTrace = []; }
          feedRawFragment('blePfRaw', { t: nowMs, len, foff: off, fblen: blen, off, pos: live.blePfMeta.pos, pts, meta: { ...live.blePfMeta } });
        }
      });
      try {
        const pfSvc = await srv.getPrimaryService(UUID_PF_SVC);
        const chFec2 = await pfSvc.getCharacteristic(UUID_PF_FEC2);
        await chFec2.startNotifications();
        chFec2.addEventListener('characteristicvaluechanged', ev => {
          const dv = ev.target.value;
          if (dv.byteLength === 5 && dv.getUint8(0) === 0x40) {
            const pos = dv.getUint16(3, true);
            live.blePfMeta.pos = pos;
            if (live.blePfRaw && live.blePfPosTrace.length < 120) {
              live.blePfPosTrace.push({ dt: Math.max(0, Math.round(performance.now()) - live.blePfDriveT0), pos });
            }
          }
        });
      } catch {}
      live.blePfDev = dev;
      S.activeDatasetId = 'live';
      updateAllBadges();
      appendTerminal(`[BLE PF-R550] 已连接 ${dev.name}`, 'ln-pm5');
      S.showToast(`BLE PF-R550 已连接：${dev.name}`);
    } catch (e) { if (e.name !== 'NotFoundError') appendTerminal(`[BLE PF-R550 错误] ${e.message}`, 'ln-err'); }
  }

  async function toggleBlePm5() {
    if (live.blePm5Dev && live.blePm5Dev.gatt.connected) {
      live.blePm5Dev.gatt.disconnect(); live.blePm5Dev = null; updateAllBadges(); return;
    }
    if (!('bluetooth' in navigator)) return alert('当前浏览器不支持 Web Bluetooth。');
    try {
      const dev = await navigator.bluetooth.requestDevice({ filters: [{ namePrefix: 'PM5' }], optionalServices: [UUID_C2_ROW] });
      dev.addEventListener('gattserverdisconnected', () => { live.blePm5Dev = null; updateAllBadges(); appendTerminal('[BLE PM5] 已断开', 'ln-tx'); });
      const srv = await dev.gatt.connect();
      const rowSvc = await srv.getPrimaryService(UUID_C2_ROW);
      const ch3d = await rowSvc.getCharacteristic(UUID_C2_3D);
      await ch3d.startNotifications();
      ch3d.addEventListener('characteristicvaluechanged', ev => {
        const dv = ev.target.value;
        if (dv.byteLength < 4) return;
        const hdr = dv.getUint8(0), totalPkts = (hdr >> 4) & 0x0F, cnt = hdr & 0x0F, seq = dv.getUint8(1);
        const vals = [];
        for (let j = 0; j < cnt && 2 + j * 2 + 1 < dv.byteLength; j++) vals.push(dv.getUint16(2 + j * 2, true));
        if (seq === 0 || !live.blePm5Chunks || live.blePm5Chunks.total !== totalPkts) live.blePm5Chunks = { total: totalPkts, map: new Map() };
        live.blePm5Chunks.map.set(seq, vals);
        if (live.blePm5Chunks.map.size >= totalPkts) {
          const allPts = [];
          for (let s = 0; s < totalPkts; s++) allPts.push(...(live.blePm5Chunks.map.get(s) || []));
          live.blePm5Chunks = null;
          tryAttachPm5ToLatestStroke({ source: 'BLE PM5实收 (0x003D)', pts: allPts, driveMs: 0, maxPos: 0 });
        }
      });
      try { const ch80 = await rowSvc.getCharacteristic(UUID_C2_80); await ch80.startNotifications(); } catch {}
      live.blePm5Dev = dev;
      updateAllBadges();
      appendTerminal(`[BLE PM5] 已连接 ${dev.name}`, 'ln-pm5');
      S.showToast(`BLE PM5 已连接：${dev.name}`);
    } catch (e) { if (e.name !== 'NotFoundError') appendTerminal(`[BLE PM5 错误] ${e.message}`, 'ln-err'); }
  }

  // --- Wire Events ---
  $('btnBleExitNow').onclick = async () => {
    $('bleExitWarnBanner').classList.add('hidden');
    logBle('[user] 点击了「立即断开」...');
    await bleSendFast('BYE');
  };
  $('btnBleHoldConn').onclick = async () => {
    logBle('[user] 点击了「保持连接」，发送 HOLD...');
    await bleSendFast('HOLD');
  };
  $('btnBleConnect').onclick = async () => {
    if (!('bluetooth' in navigator)) { logBle('[ERR] 当前浏览器不支持 Web Bluetooth，请用 Chrome / Edge。'); return; }
    try {
      $('bleSyncLog').textContent = '正在扫描 PF550-Sync ...';
      const dev = await navigator.bluetooth.requestDevice({
        filters: [{ namePrefix: 'PF550-Sync' }, { services: [PF_SYNC_SVC] }],
        optionalServices: [PF_SYNC_SVC]
      });
      bleSync.dev = dev;
      dev.addEventListener('gattserverdisconnected', () => {
        const rej = bleSync.pendingReject;
        bleSync.rx = null; bleSync.tx = null;
        if (rej) rej(new Error('PF550-Sync 蓝牙连接已断开'));
        else bleSync.busy = false;
        bleSync.activePullSid = null;
        setBlePullProgress(false);
        $('bleExitWarnBanner').classList.add('hidden');
        updateAllBadges();
        logBle('[BLE] 已断开 PF550-Sync');
      });
      const srv = await dev.gatt.connect();
      const svc = await srv.getPrimaryService(PF_SYNC_SVC);
      bleSync.rx = await svc.getCharacteristic(PF_SYNC_RX);
      bleSync.tx = await svc.getCharacteristic(PF_SYNC_TX);
      await bleSync.tx.startNotifications();
      bleSync.tx.addEventListener('characteristicvaluechanged', onBleNotify);
      updateAllBadges();
      logBle(`[OK] 已连接 ${dev.name || 'PF550-Sync'}`);
      await bleRefreshList(true);
    } catch (e) {
      if (e.name !== 'NotFoundError') logBle(`[ERR] ${e.message}`);
    }
  };
  $('btnBleRefresh').onclick = () => bleRefreshList(false).catch(e => logBle(`[ERR] ${e.message}`));
  $('btnBlePullNew').onclick = async () => {
    const list = getNewSessions();
    if (!list.length) return S.showToast('没有待拉取的新场次');
    try {
      for (const s of list) await blePullOneSession(s.id);
      logBle(`[OK] 已拉取全部 ${list.length} 场新记录。`);
      S.showToast(`已拉取 ${list.length} 场新记录`);
    } catch (e) { logBle(`[ERR] ${e.message}`); }
  };
  $('btnBlePullAll').onclick = async () => {
    try {
      for (const s of bleSync.sessions) await blePullOneSession(s.id);
      logBle('[OK] 全部场次拉取完成，可点「断开连接」释放蓝牙。');
    } catch (e) { logBle(`[ERR] ${e.message}`); }
  };
  $('btnBleEvents').onclick = async () => {
    try {
      const lim = Number($('selBleEventLimit')?.value ?? 50);
      const cmd = lim > 0 ? `EVENTS ${lim}` : 'EVENTS 0';
      logBle(`[events] 执行 ${cmd} ...`);
      const ev = await bleExecCmd(cmd, 18000);
      bleSync.lastEventsText = ev.text.trim();
      updateAllBadges();
      renderBleEventsViewer();
      logBle(`[OK] 已拉取 A 区事件 (${bleSync.lastEventsText ? bleSync.lastEventsText.split(/\r?\n/).length : 0} 行)`);
    } catch (e) { logBle(`[ERR] ${e.message}`); }
  };
  if ($('selBleEventLvl')) $('selBleEventLvl').onchange = renderBleEventsViewer;
  if ($('inpBleEventSearch')) $('inpBleEventSearch').oninput = renderBleEventsViewer;
  $('btnBleExportEvents').onclick = () => {
    if (!bleSync.lastEventsText) return;
    S.downloadBlob(new Blob([bleSync.lastEventsText + '\n'], { type: 'text/plain;charset=utf-8' }), `pf550_events_ble_${S.tsStamp()}.log`);
  };

  function openBleConfirm(title, bodyHtml, okText, fn) {
    if ($('bleClearModalTitle')) $('bleClearModalTitle').textContent = title;
    $('bleClearModalBody').innerHTML = bodyHtml;
    $('btnBleConfirmClear').textContent = okText;
    bleSync.confirmAction = fn;
    $('bleClearModal').style.display = 'flex';
  }
  async function doBleFlush() {
    try {
      logBle('[flush] 正在立即落盘 RAM 场次...');
      const r = await bleExecJson('FLUSH', 12000);
      if (r.status === 0 && r.json?.ok) {
        const msg = r.json.flushed ? `已立即落盘 Session #${r.json.sid} (${r.json.records} 条)` : `无需落盘 (${r.json.msg || 'RAM为空'})`;
        logBle(`[OK] ${msg}`); S.showToast(msg);
        await bleRefreshList(false);
      } else { logBle(`[ERR] FLUSH 拒绝：${r.text.trim()}`); S.showToast(`落盘被拒绝：${r.json?.err || r.text.trim()}`); }
    } catch (e) { logBle(`[ERR] FLUSH: ${e.message}`); }
  }

  if ($('btnBleSys')) $('btnBleSys').onclick = async () => {
    try {
      const r = await bleExecJson('SYS', 6000);
      if (r.json) {
        bleSync.sysInfo = r.json;
        renderBleSysGrid();
        if ($('btnBleSigFillLast')) $('btnBleSigFillLast').disabled = !(r.json.rower?.name);
        logBle(`[SYS] rower=${r.json.rower?.state} bat=${r.json.rower?.bat}% ant=${r.json.ant?.open ? 'OPEN' : 'OFF'}`);
      }
    } catch (e) { logBle(`[ERR] SYS: ${e.message}`); }
  };

  // --- Upstream / Downstream Signal Settings (Studio mirror of pf550_sync.html) ---
  const BLE_SIG_DEFAULTS = {
    rx_mode: 0, rx_name: 'PF-R550*', out_mask: 0x0F,
    pf550_name: 'PF-R550-0200012', pm5_name: 'PM5 430550012 Row',
    ftms_name: 'PF550-FTMS-Row', ant_dev_num: 55000,
  };
  const BLE_SIG_RULES = {
    rx_name: '仅限可打印 ASCII（禁止引号/反斜杠），1–24 字符；通配符模式支持 * 与 ?。',
    pf550_name: 'BLE 主广播包上限 1–15 ASCII；建议保留 PF-R550 前缀。',
    pm5_name: 'Scan Response 上限 1–24 ASCII（允许空格）；建议保留 PM5 前缀。',
    ftms_name: 'BLE 主广播包上限 1–15 ASCII；用于 Zwift / MyWhoosh 识别。',
    ant_dev_num: 'ANT+ 不传输文字名称，范围 1–65535 纯数字设备号（手表显示为 FE-C <数字>）。',
  };
  let bleSigFocusKey = '';
  let bleSigDirty = false;
  let bleSigScanDevices = [];
  let bleSigScanSelected = '';

  function bleIsValidAsciiName(s, maxLen) {
    if (!s || s.length < 1 || s.length > maxLen) return false;
    for (let i = 0; i < s.length; i++) {
      const c = s.charCodeAt(i);
      if (c < 0x20 || c > 0x7E || s[i] === '"' || s[i] === '\\') return false;
    }
    return true;
  }
  function getBleSigForm() {
    const out_mask =
      ($('chkBleOutPf550')?.checked ? 1 : 0) |
      ($('chkBleOutPm5')?.checked ? 2 : 0) |
      ($('chkBleOutFtms')?.checked ? 4 : 0) |
      ($('chkBleOutAnt')?.checked ? 8 : 0);
    return {
      rx_mode: Number($('selBleSigRxMode')?.value) === 1 ? 1 : 0,
      rx_name: $('inpBleSigRxName')?.value || '',
      out_mask,
      pf550_name: $('inpBleSigPf550')?.value || '',
      pm5_name: $('inpBleSigPm5')?.value || '',
      ftms_name: $('inpBleSigFtms')?.value || '',
      ant_dev_num: Number($('inpBleSigAnt')?.value),
    };
  }
  function setBleSigHint(text, kind = '') {
    const box = $('bleSigHintBox');
    if (!box) return;
    box.textContent = text;
    if (kind === 'err') {
      box.style.borderColor = 'rgba(251,113,133,0.55)';
      box.style.background = 'rgba(251,113,133,0.1)';
      box.style.color = '#fecdd3';
    } else if (kind === 'warn') {
      box.style.borderColor = 'rgba(251,191,36,0.45)';
      box.style.background = 'rgba(251,191,36,0.08)';
      box.style.color = '#fde68a';
    } else {
      box.style.borderColor = 'rgba(56,189,248,0.3)';
      box.style.background = 'rgba(56,189,248,0.08)';
      box.style.color = '#bae6fd';
    }
  }
  function validateBleSigForm(focusOnly = false) {
    if (!$('inpBleSigRxName')) return true;
    const f = getBleSigForm();
    $('btnBleSigScan').classList.toggle('hidden', f.rx_mode !== 0);
    $('inpBleSigPf550').disabled = !(f.out_mask & 1);
    $('inpBleSigPm5').disabled = !(f.out_mask & 2);
    $('inpBleSigFtms').disabled = !(f.out_mask & 4);
    $('inpBleSigAnt').disabled = !(f.out_mask & 8);
    $('bleAntPreview').textContent = (f.out_mask & 8) ? `FE-C ${Number.isInteger(f.ant_dev_num) && f.ant_dev_num >= 1 && f.ant_dev_num <= 65535 ? f.ant_dev_num : '?'}` : '已关闭';

    const errs = {};
    const warns = {};
    const setC = (id, len, max, bad) => { const el = $(id); if (el) { el.textContent = `${len}/${max}`; el.style.color = bad ? '#fda4af' : ''; } };
    const rxBad = !bleIsValidAsciiName(f.rx_name, 24);
    setC('cntBleSigRxName', f.rx_name.length, 24, rxBad);
    if (rxBad) errs.rx_name = '上行接收名称须为 1–24 个可打印 ASCII 字符（不含中文/引号/反斜杠）。';
    const pfOn = !!(f.out_mask & 1);
    const pfBad = pfOn && !bleIsValidAsciiName(f.pf550_name, 15);
    setC('cntBleSigPf550', f.pf550_name.length, 15, pfBad);
    if (pfBad) errs.pf550_name = '船道 APP 名称须为 1–15 个可打印 ASCII 字符。';
    else if (pfOn && !f.pf550_name.startsWith('PF-R550')) warns.pf550_name = '提示：船道 App 通常按 PF-R550 前缀筛选设备。';
    if (!rxBad && pfOn && !pfBad && f.rx_mode === 1 && f.rx_name === f.pf550_name) {
      errs.rx_name = '冲突：上行「指定名称」不可与船道对外名称相同。';
      errs.pf550_name = errs.rx_name;
    }
    const pm5On = !!(f.out_mask & 2);
    const pm5Bad = pm5On && !bleIsValidAsciiName(f.pm5_name, 24);
    setC('cntBleSigPm5', f.pm5_name.length, 24, pm5Bad);
    if (pm5Bad) errs.pm5_name = 'ErgData 名称须为 1–24 个可打印 ASCII 字符。';
    else if (pm5On && !f.pm5_name.startsWith('PM5 ')) warns.pm5_name = '提示：建议保留 "PM5 " 前缀。';
    const ftmsOn = !!(f.out_mask & 4);
    const ftmsBad = ftmsOn && !bleIsValidAsciiName(f.ftms_name, 15);
    setC('cntBleSigFtms', f.ftms_name.length, 15, ftmsBad);
    if (ftmsBad) errs.ftms_name = 'FTMS 名称须为 1–15 个可打印 ASCII 字符。';
    const antOn = !!(f.out_mask & 8);
    const antBad = antOn && (!Number.isInteger(f.ant_dev_num) || f.ant_dev_num < 1 || f.ant_dev_num > 65535);
    if (antBad) errs.ant_dev_num = 'ANT+ 设备号须为 1–65535 整数。';

    const mark = (id, bad) => { const el = $(id); if (el) el.style.borderColor = bad ? '#fb7185' : 'var(--border)'; };
    mark('inpBleSigRxName', !!errs.rx_name);
    mark('inpBleSigPf550', !!errs.pf550_name);
    mark('inpBleSigPm5', !!errs.pm5_name);
    mark('inpBleSigFtms', !!errs.ftms_name);
    mark('inpBleSigAnt', !!errs.ant_dev_num);

    const errKeys = Object.keys(errs);
    $('btnBleSaveSigCfg').disabled = errKeys.length > 0;
    const badge = $('bleSigDirtyBadge');
    if (badge) {
      badge.className = errKeys.length ? 'pill err' : (bleSigDirty ? 'pill warn' : 'pill ok');
      badge.textContent = errKeys.length ? '参数有误' : (bleSigDirty ? '有未保存修改' : '已同步');
    }
    if (bleSigFocusKey && errs[bleSigFocusKey]) setBleSigHint(`❌ ${errs[bleSigFocusKey]}`, 'err');
    else if (errKeys.length && !focusOnly) setBleSigHint(`❌ ${errs[errKeys[0]]}（修正后才可保存）`, 'err');
    else if (bleSigFocusKey && warns[bleSigFocusKey]) setBleSigHint(`⚠️ ${warns[bleSigFocusKey]}`, 'warn');
    else if (f.out_mask === 0) setBleSigHint('⚠️ 已关闭全部 4 路下行广播（仅保留黑匣子与 PF550-Sync）。', 'warn');
    else if (bleSigFocusKey && BLE_SIG_RULES[bleSigFocusKey]) setBleSigHint(`ℹ️ ${BLE_SIG_RULES[bleSigFocusKey]}`, '');
    else setBleSigHint('💡 鼠标指向或选中任意输入框，此处会显示限制要求与实时校验状态。', '');
    return errKeys.length === 0;
  }
  function applyBleCfgToSigForm(c) {
    if (!$('inpBleSigRxName')) return;
    $('selBleSigRxMode').value = String(c.rx_mode != null ? c.rx_mode : BLE_SIG_DEFAULTS.rx_mode);
    $('inpBleSigRxName').value = c.rx_name != null ? c.rx_name : BLE_SIG_DEFAULTS.rx_name;
    const mask = c.out_mask != null ? Number(c.out_mask) : BLE_SIG_DEFAULTS.out_mask;
    $('chkBleOutPf550').checked = !!(mask & 1);
    $('chkBleOutPm5').checked = !!(mask & 2);
    $('chkBleOutFtms').checked = !!(mask & 4);
    $('chkBleOutAnt').checked = !!(mask & 8);
    $('inpBleSigPf550').value = c.pf550_name != null ? c.pf550_name : BLE_SIG_DEFAULTS.pf550_name;
    $('inpBleSigPm5').value = c.pm5_name != null ? c.pm5_name : BLE_SIG_DEFAULTS.pm5_name;
    $('inpBleSigFtms').value = c.ftms_name != null ? c.ftms_name : BLE_SIG_DEFAULTS.ftms_name;
    $('inpBleSigAnt').value = String(c.ant_dev_num != null ? c.ant_dev_num : BLE_SIG_DEFAULTS.ant_dev_num);
    if ($('btnBleSigFillLast')) $('btnBleSigFillLast').disabled = !(bleSync.sysInfo?.rower?.name);
    bleSigDirty = false;
    validateBleSigForm(true);
  }
  function renderBleSigScanList() {
    const box = $('bleSigScanList');
    if (!bleSigScanDevices.length) {
      box.innerHTML = '<div class="muted" style="font-size:11px; padding:3px;">未发现匹配设备。</div>';
      $('btnBleSigScanApply').disabled = true;
      return;
    }
    box.innerHTML = bleSigScanDevices.map((d, i) => {
      const act = bleSigScanSelected === d.name;
      return `<div data-idx="${i}" style="display:flex; justify-content:space-between; padding:4px 7px; border-radius:5px; cursor:pointer; font-size:11px; background:${act ? 'rgba(56,189,248,0.2)' : 'transparent'}; border:1px solid ${act ? '#38bdf8' : 'transparent'};"><b>${d.name}</b><span class="muted">${d.connected ? '当前表头' : `${d.rssi} dBm`}</span></div>`;
    }).join('');
    box.querySelectorAll('[data-idx]').forEach(el => {
      el.onclick = () => { const d = bleSigScanDevices[Number(el.dataset.idx)]; if (d) { bleSigScanSelected = d.name; renderBleSigScanList(); } };
    });
    $('btnBleSigScanApply').disabled = !bleSigScanSelected;
  }

  function switchBleOpsTab(which) {
    const isSig = which === 'signal';
    if ($('bleOpsTabGeneral')) $('bleOpsTabGeneral').classList.toggle('active', !isSig);
    if ($('bleOpsTabSignal')) $('bleOpsTabSignal').classList.toggle('active', isSig);
    if ($('bleOpsPaneGeneral')) $('bleOpsPaneGeneral').classList.toggle('hidden', isSig);
    if ($('bleOpsPaneSignal')) $('bleOpsPaneSignal').classList.toggle('hidden', !isSig);
  }
  if ($('bleOpsTabGeneral')) $('bleOpsTabGeneral').onclick = () => switchBleOpsTab('general');
  if ($('bleOpsTabSignal')) $('bleOpsTabSignal').onclick = () => switchBleOpsTab('signal');

  if ($('btnBleToggleOps')) $('btnBleToggleOps').onclick = async () => {
    const p = $('bleOpsPanel');
    p.classList.toggle('hidden');
    if (!p.classList.contains('hidden')) {
      try {
        const r = await bleExecJson('CFG', 6000);
        if (r.json?.ok) {
          $('selBleCfgIdle').value = String(r.json.idle_timeout);
          $('selBleCfgDim').value = String(r.json.led_dim);
          $('selBleCfgSync').value = String(r.json.sync_idle_s);
          applyBleCfgToSigForm(r.json);
        }
      } catch (e) { logBle(`[ERR] CFG: ${e.message}`); }
    }
  };
  [
    ['inpBleSigRxName', 'rx_name'], ['inpBleSigPf550', 'pf550_name'],
    ['inpBleSigPm5', 'pm5_name'], ['inpBleSigFtms', 'ftms_name'], ['inpBleSigAnt', 'ant_dev_num'],
  ].forEach(([id, key]) => {
    const el = $(id);
    if (!el) return;
    el.addEventListener('mouseenter', () => { bleSigFocusKey = key; validateBleSigForm(true); });
    el.addEventListener('focus', () => { bleSigFocusKey = key; validateBleSigForm(true); });
    el.addEventListener('input', () => { bleSigDirty = true; bleSigFocusKey = key; validateBleSigForm(false); });
  });
  ['selBleSigRxMode', 'chkBleOutPf550', 'chkBleOutPm5', 'chkBleOutFtms', 'chkBleOutAnt'].forEach(id => {
    if ($(id)) $(id).addEventListener('change', () => { bleSigDirty = true; validateBleSigForm(false); });
  });
  if ($('btnBleSigFillLast')) $('btnBleSigFillLast').onclick = () => {
    const name = bleSync.sysInfo?.rower?.name || '';
    if (!name) return;
    $('selBleSigRxMode').value = '1';
    $('inpBleSigRxName').value = name;
    bleSigDirty = true;
    validateBleSigForm(false);
  };
  if ($('btnBleSigDefaults')) $('btnBleSigDefaults').onclick = () => {
    applyBleCfgToSigForm(BLE_SIG_DEFAULTS);
    bleSigDirty = true;
    validateBleSigForm(false);
  };
  if ($('btnBleSigScanClose')) $('btnBleSigScanClose').onclick = () => $('bleSigScanPanel').classList.add('hidden');
  if ($('btnBleSigScan')) $('btnBleSigScan').onclick = async () => {
    const pat = ($('inpBleSigRxName').value || '').trim() || 'PF-R550*';
    if (!bleIsValidAsciiName(pat, 24)) { bleSigFocusKey = 'rx_name'; validateBleSigForm(false); return; }
    $('btnBleSigScan').disabled = true;
    $('btnBleSigScan').textContent = '扫描中...';
    $('bleSigScanPanel').classList.remove('hidden');
    $('bleSigScanTitle').textContent = `正在扫描 "${pat}" ...`;
    $('bleSigScanList').innerHTML = '<div class="muted" style="font-size:11px;">请确保划船机表头已唤醒...</div>';
    $('btnBleSigScanApply').disabled = true;
    try {
      const r = await bleExecJson(`SCAN ${pat}`, 9000);
      if (r.status === 0 && r.json?.ok) {
        bleSigScanDevices = Array.isArray(r.json.devices) ? r.json.devices : [];
        bleSigScanSelected = bleSigScanDevices.length ? bleSigScanDevices[0].name : '';
        $('bleSigScanTitle').textContent = `扫描完成：${bleSigScanDevices.length} 台`;
        renderBleSigScanList();
      } else throw new Error(r.json?.err || r.text);
    } catch (e) {
      $('bleSigScanTitle').textContent = '扫描失败';
      $('bleSigScanList').innerHTML = `<div style="color:#fda4af; font-size:11px;">${e.message}</div>`;
    } finally {
      $('btnBleSigScan').disabled = false;
      $('btnBleSigScan').textContent = '🔍 搜索';
    }
  };
  if ($('btnBleSigScanApply')) $('btnBleSigScanApply').onclick = () => {
    if (!bleSigScanSelected) return;
    $('inpBleSigRxName').value = bleSigScanSelected;
    $('selBleSigRxMode').value = '1';
    $('bleSigScanPanel').classList.add('hidden');
    bleSigDirty = true;
    validateBleSigForm(false);
    S.showToast(`已锁定表头「${bleSigScanSelected}」`);
  };
  if ($('btnBleSaveSigCfg')) $('btnBleSaveSigCfg').onclick = async () => {
    if (!validateBleSigForm(false)) return;
    const f = getBleSigForm();
    try {
      const pairs = [
        ['rx_mode', '0'], ['pf550_name', f.pf550_name], ['pm5_name', f.pm5_name],
        ['ftms_name', f.ftms_name], ['out_mask', String(f.out_mask)],
        ['ant_dev_num', String(f.ant_dev_num)], ['rx_name', f.rx_name], ['rx_mode', String(f.rx_mode)],
      ];
      for (const [k, v] of pairs) {
        const r = await bleExecJson(`CFG ${k} ${v}`, 6000);
        if (r.status !== 0 || !r.json?.ok) throw new Error(`CFG ${k} 失败`);
      }
      bleSigDirty = false;
      validateBleSigForm(true);
      logBle('[CFG] 上行 / 下行信号配置已写入开发板并持久保存');
      S.showToast('信号配置已持久化写入开发板');
    } catch (e) { logBle(`[ERR] ${e.message}`); S.showToast(e.message); }
  };
  if ($('btnBleFlushQuick')) $('btnBleFlushQuick').onclick = doBleFlush;
  if ($('btnBleOpsFlush')) $('btnBleOpsFlush').onclick = doBleFlush;
  if ($('btnBleOpsWake')) $('btnBleOpsWake').onclick = () => bleExecJson('WAKE', 5000).then(() => { logBle('[WAKE] OK'); S.showToast('已唤醒恢复表头扫描'); }).catch(e => logBle(`[ERR] ${e.message}`));
  if ($('btnBleSaveCfg')) $('btnBleSaveCfg').onclick = async () => {
    try {
      for (const [k, v] of [['idle_timeout', $('selBleCfgIdle').value], ['led_dim', $('selBleCfgDim').value], ['sync_idle_s', $('selBleCfgSync').value]]) {
        const r = await bleExecJson(`CFG ${k} ${v}`, 6000);
        if (r.status !== 0 || !r.json?.ok) throw new Error(`CFG ${k} 失败`);
      }
      logBle('[CFG] 参数已写入开发板并持久保存'); S.showToast('参数已持久化写入开发板');
    } catch (e) { logBle(`[ERR] ${e.message}`); }
  };
  if ($('btnBleOpsLed')) $('btnBleOpsLed').onclick = () => bleExecJson(`LED ${$('selBleLedTest').value}`, 5000).then(() => S.showToast('灯效已应用')).catch(e => logBle(`[ERR] ${e.message}`));
  if ($('btnBleSimOn')) $('btnBleSimOn').onclick = () => bleExecJson('SIM on', 5000).then(() => { logBle('[SIM] ON'); S.showToast('模拟器已启动'); }).catch(e => logBle(`[ERR] ${e.message}`));
  if ($('btnBleSimStop')) $('btnBleSimStop').onclick = () => bleExecJson('SIM stop', 5000).then(() => { logBle('[SIM] STOP'); S.showToast('已发送全局停课'); }).catch(e => logBle(`[ERR] ${e.message}`));
  if ($('btnBleSimOff')) $('btnBleSimOff').onclick = () => bleExecJson('SIM off', 5000).then(() => { logBle('[SIM] OFF'); S.showToast('模拟器已关闭'); }).catch(e => logBle(`[ERR] ${e.message}`));
  if ($('btnBleOpsReboot')) $('btnBleOpsReboot').onclick = () => openBleConfirm(
    '🔄 确认软重启开发板？', '发送 <code>REBOOT CONFIRM</code>，300ms 后软重启 MCU（划船中自动拒绝）。', '确认软重启',
    () => bleExecJson('REBOOT CONFIRM', 5000).then(r => { if (r.status === 0) { logBle('[REBOOT] OK'); S.showToast('开发板已软重启'); } else S.showToast(`拒绝：${r.json?.err || r.text}`); })
  );
  if ($('btnBleOpsUf2')) $('btnBleOpsUf2').onclick = () => openBleConfirm(
    '🚀 确认进入 UF2 刷机模式？', '发送 <code>BOOT UF2 CONFIRM</code> 重启并挂载 <code>NICENANO</code> U 盘。<br><br><b style="color:#fbbf24;">⚠️ 请确认板子已插 USB 连在电脑上准备刷固件！</b>', '确认进入 UF2',
    () => bleExecJson('BOOT UF2 CONFIRM', 5000).then(r => { if (r.status === 0) { logBle('[UF2] 正在进入 UF2 模式...'); S.showToast('正在进入 UF2 刷机模式'); } else S.showToast(`拒绝：${r.json?.err || r.text}`); })
  );

  if ($('btnBleTagBoard')) $('btnBleTagBoard').onclick = () => {
    if (!bleSync.hwId) return;
    const cur = getBoardAlias(bleSync.hwId);
    const val = prompt(`为芯片 ${bleSync.hwId} 设置别名（如 PROD 日常用板 / DEV 开发板）：`, cur ? cur.label : 'PROD 日常用板');
    if (!val || !val.trim()) return;
    const t = val.trim();
    setBoardAlias(bleSync.hwId, /^DEV/i.test(t) ? 'DEV' : (/^PROD/i.test(t) ? 'PROD' : 'CUSTOM'), t);
    renderBoardBadge();
    S.showToast(`已标记当前板子：${t}`);
  };
  if ($('btnBleResetHist')) $('btnBleResetHist').onclick = () => {
    try { localStorage.removeItem(LS_SYNC_HISTORY); } catch {}
    renderSessionTable();
    S.showToast('已重置本机蓝牙同步状态记忆');
  };
  if ($('btnBleClearStorage')) $('btnBleClearStorage').onclick = () => {
    const target = $('selBleClearTarget').value;
    const newCnt = getNewSessions().length;
    const warnNew = (target !== 'events' && newCnt > 0)
      ? `<br><br><b style="color:#fbbf24;">⚠️ 仍有 ${newCnt} 场未拉取的新记录，建议先拉取存档后再清空。</b>` : '';
    const descMap = {
      events: '仅擦除 A 区事件日志（并将持久化配置重置为出厂默认；不影响 B 区训练场次）。',
      coach: '擦除 B 区 128KB COACH 黑匣子全部训练场次（不可恢复）。',
      normal: '擦除 B1 区 80KB DEBUG 正常场次（保留 B2 异常保护区）。',
      fault: '擦除 B2 区 48KB 异常保护区场次。',
      all: '擦除板载全部 A 区事件 + B 区训练场次（不可恢复）。',
    };
    openBleConfirm(
      '⚠️ 确认清空板载 Flash 日志？',
      `即将向开发板发送 <code>CLEAR ${target}</code>：<br>${descMap[target] || ''}${warnNew}`,
      '确认永久擦除',
      async () => {
        try {
          const r = await bleExecJson(`CLEAR ${target}`, 20000);
          if (r.status === 0 && r.json?.ok) { logBle(`[OK] CLEAR ${target} 完成`); S.showToast(`已清空板载存储 (${target})`); await bleRefreshList(false); }
          else { logBle(`[ERR] CLEAR 拒绝：${r.text.trim()}`); S.showToast(`清空被拒绝：${r.json?.err || r.text}`); }
        } catch (e) { logBle(`[ERR] CLEAR 失败：${e.message}`); }
      }
    );
  };
  if ($('btnBleCancelClear')) $('btnBleCancelClear').onclick = () => {
    bleSync.confirmAction = null;
    $('bleClearModal').style.display = 'none';
  };
  if ($('btnBleConfirmClear')) $('btnBleConfirmClear').onclick = async () => {
    const fn = bleSync.confirmAction;
    bleSync.confirmAction = null;
    $('bleClearModal').style.display = 'none';
    if (fn) await fn();
  };
  $('btnBleDisconnect').onclick = async () => {
    await bleSendFast('BYE');
    if (bleSync.dev && bleSync.dev.gatt.connected) bleSync.dev.gatt.disconnect();
  };

  // Post-pull quick jump & raw archive export
  $('btnPulledOpenLab').onclick = () => {
    if (bleSync.lastPulled) S.switchTab('lab', { datasetId: bleSync.lastPulled.datasetId });
  };
  $('btnPulledOpenCoach').onclick = () => {
    if (bleSync.lastPulled) {
      S.selectedReportId = bleSync.lastPulled.reportId;
      S.emit('reports-changed', { selectedId: bleSync.lastPulled.reportId });
      S.switchTab('coach');
    }
  };
  $('btnPulledExportRaw').onclick = () => {
    if (!bleSync.lastPulled) return;
    const { key, rawObj, rawFilename } = bleSync.lastPulled;
    S.downloadBlob(new Blob([JSON.stringify(rawObj, null, 2)], { type: 'application/json' }), rawFilename);
    markSyncHistory(key, { exportedAt: new Date().toISOString() });
    renderSessionTable();
    S.showToast(`已导出 ${rawFilename}，可放入 Google Drive 中转目录供 AI 教练深度点评`);
  };
  if ($('btnPulledExportCsv')) $('btnPulledExportCsv').onclick = () => {
    if (!bleSync.lastPulled) return;
    const rows = ['stroke_id,captured_at,meters,watts,pace_sec,spm,hr,drag,peak_force,drive_ms,max_pos,pts_cnt,pm5_gap,pm5_interp'];
    for (const s of bleSync.lastPulled.strokes) {
      const m = s.meta || {}, pts = s.rawPts || [];
      rows.push([
        s.id, s.capturedAt || '', m.meters || 0, m.watts || 0, m.pace || 0, m.spm || 0,
        m.hr || 0, m.drag || 0, pts.length ? Math.max(...pts) : 0, s.pm5DriveMs || 0,
        s.pm5MaxPos || 0, pts.length, s.pm5Gap || 0, s.pm5Interp || 0
      ].join(','));
    }
    const csvName = bleSync.lastPulled.rawFilename.replace(/\.json$/i, '.csv');
    S.downloadBlob(new Blob([rows.join('\n') + '\n'], { type: 'text/csv;charset=utf-8' }), csvName);
    S.showToast(`已导出逐桨 CSV：${csvName}`);
  };

  // USB Serial & BLE Live wiring
  $('btnSerial').onclick = toggleSerial;
  $('btnLabSerial').onclick = toggleSerial;
  $('hdrSerialPill').onclick = toggleSerial;
  $('btnBlePf').onclick = toggleBlePf;
  $('btnBlePm5').onclick = toggleBlePm5;

  $('btnCmdCurveOn').onclick = () => sendSerialCmd('pf curve on');
  $('btnCmdCurveOff').onclick = () => sendSerialCmd('pf curve off');
  $('btnCmdSimOn').onclick = () => sendSerialCmd('pf sim on');
  $('btnCmdSimOff').onclick = () => sendSerialCmd('pf sim off');
  $('btnCmdStat').onclick = () => sendSerialCmd('pf stat');
  if ($('btnCmdVer')) $('btnCmdVer').onclick = () => sendSerialCmd('pf ver');
  if ($('btnCmdCfg')) $('btnCmdCfg').onclick = () => sendSerialCmd('pf cfg');
  if ($('btnCmdScan')) $('btnCmdScan').onclick = () => sendSerialCmd('pf scan');
  $('btnCmdEvents').onclick = () => sendSerialCmd('pf log events');
  if ($('btnCmdLogStat')) $('btnCmdLogStat').onclick = () => sendSerialCmd('pf log stat');
  if ($('btnCmdLogList')) $('btnCmdLogList').onclick = () => sendSerialCmd('pf log list');
  $('btnExportLog').onclick = () => {
    if (!rawLogLines.length) return alert('当前串口终端没有可导出的日志。');
    S.downloadBlob(new Blob([rawLogLines.join('\n') + '\n'], { type: 'text/plain;charset=utf-8' }), `pf550_serial_${S.tsStamp()}.log`);
  };
  $('btnTermClear').onclick = () => { termEl.innerHTML = ''; termLines = 0; rawLogLines.length = 0; };
  $('btnSendCmd').onclick = () => {
    const v = $('cmdInput').value.trim();
    if (v) { sendSerialCmd(v); $('cmdInput').value = ''; }
  };
  $('cmdInput').addEventListener('keydown', ev => { if (ev.key === 'Enter') $('btnSendCmd').click(); });

  $('btnDevImport').onclick = () => $('globalFileInput').click();
  $('btnDevExportJson').onclick = () => S.lab.exportActiveJson();
  $('btnDevExportCsv').onclick = () => S.lab.exportActiveCsv();
  $('btnDevCopyGdrive').onclick = () => S.copyText(S.GDRIVE_DIR, '已复制 Google Drive 中转目录路径');

  // Offline .log import handler
  S.on('import-serial-log', ({ fileName, text }) => {
    const liveDs = S.getDataset('live');
    const before = liveDs.strokes.length;
    live.serRaw = null; live.serPm5 = null;
    for (const ln of text.split(/\r?\n/)) processSerialLine(ln, true);
    if (live.serRaw) finalizeRawBuffer('serRaw', 'eof');
    const added = liveDs.strokes.length - before;
    S.activeDatasetId = 'live';
    S.lab.renderAllLab();
    appendTerminal(`[导入日志] ${fileName} -> 解析出 ${added} 桨力曲线`, added > 0 ? 'ln-pm5' : 'ln-err');
    if (added > 0) {
      S.switchTab('lab');
      S.showToast(`已从 ${fileName} 解析出 ${added} 桨力曲线`);
    } else {
      alert('未在该日志文件中找到 FC_FRAG / FC_PM5 记录。请确认抓取前已在板子串口执行过 pf curve on。');
    }
  });

  initBleRpeControls();
  updateAllBadges();
})();
