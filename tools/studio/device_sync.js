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

  const UUID_FTMS_SVC = 0x1826;
  const UUID_2AD1     = 0x2AD1;
  const UUID_PF_SVC   = '7bc4fec0-034b-469e-9150-241de1ec037d';
  const UUID_PF_FEC2  = '7bc4fec2-034b-469e-9150-241de1ec037d';
  const UUID_C2_ROW   = 'ce060030-43e5-11e4-916c-0800200c9a66';
  const UUID_C2_3D    = 'ce06003d-43e5-11e4-916c-0800200c9a66';
  const UUID_C2_80    = 'ce060080-43e5-11e4-916c-0800200c9a66';

  // --- Shared Device State ---
  const bleSync = {
    dev: null, rx: null, tx: null, fwVer: '', sessions: [], isDebugBoard: false,
    textChunks: [], binHdr: null, binRecs: new Map(),
    pendingResolve: null, pendingReject: null, busy: false,
    lastEventsText: '',
    lastPulled: null, // { datasetId, reportId, rawObj, rawFilename, label }
  };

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

  function updateAllBadges() {
    // Sync BLE
    const syncConn = !!(bleSync.dev && bleSync.dev.gatt && bleSync.dev.gatt.connected);
    $('bleSyncStateBadge').textContent = syncConn ? `已连接 (${bleSync.dev.name || 'PF550-Sync'})` : '未连接';
    $('bleSyncStateBadge').className = 'pill ' + (syncConn ? 'ok' : '');
    $('hdrSyncPill').textContent = syncConn ? '📡 Sync BLE: 已连' : '📡 Sync BLE: 未连';
    $('hdrSyncPill').className = 'pill clickable ' + (syncConn ? 'ok' : '');
    $('btnBleConnect').disabled = syncConn;
    $('btnBleRefresh').disabled = !syncConn;
    $('btnBlePullAll').disabled = !syncConn;
    $('btnBleEvents').disabled = !syncConn;
    $('btnBleDisconnect').disabled = !syncConn;
    $('btnBleExportEvents').disabled = !bleSync.lastEventsText;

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

  function decodeCoachCurve(dv, curveOff, peak, rawPtsCnt, version) {
    if (version >= 2) {
      const n = rawPtsCnt >= 2 ? Math.min(rawPtsCnt, COACH_DPCM2_MAX_PTS) : COACH_DPCM2_MAX_PTS;
      let p2 = dv.getUint8(curveOff);
      let p1 = dv.getUint8(curveOff + 1);
      const qs = [p2, p1];
      for (let k = 0; k < n - 2; k++) {
        const b = dv.getUint8(curveOff + 2 + (k >> 1));
        const nib = (k & 1) ? ((b >> 4) & 0x0F) : (b & 0x0F);
        let pred = 2 * p1 - p2;
        if (pred < 0) pred = 0;
        else if (pred > 255) pred = 255;
        let cur = pred + COACH_DPCM2_LUT[nib];
        if (cur < 0) cur = 0;
        else if (cur > 255) cur = 255;
        qs.push(cur);
        p2 = p1;
        p1 = cur;
      }
      return qs.map(q => Math.round(peak * q / 255));
    }
    const pts = [];
    for (let k = 0; k < 40; k++) pts.push(Math.round(peak * dv.getUint8(curveOff + k) / 255));
    return pts;
  }

  function decodeSessHdr64(dv) {
    const u32 = o => dv.getUint32(o, true), u16 = o => dv.getUint16(o, true), u8 = o => dv.getUint8(o);
    return {
      magic: u32(0), session_id: u32(4), boot_seq: u32(8), version: u16(12),
      fault_mask: u16(14), duration_s: u16(16), meters: u16(18), strokes_total: u16(20),
      avg_watts: u16(22), calories: u16(24), avg_hr: u8(26), max_hr: u8(27),
      min_drx: u8(28), max_stroke_dt_ds: u8(29), rower_disc: u8(30), periph_disc: u8(31),
      rx_total: u32(32), tx_total: u32(36), row_drops: u16(40), aux_drops: u16(42),
      pf550_skips: u16(44), records: u16(46), samples_wrapped: u8(48), end_reason: u8(49),
      gap_strokes: u16(50), interp_points: u32(52) & 0xFFFF, drag: (u32(52) >>> 16) & 0xFF,
      data_crc32: u32(56), hdr_crc32: u32(60),
    };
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

  function onBleNotify(ev) {
    const dv = ev.target.value;
    if (!dv || dv.byteLength < 1) return;
    const ptype = dv.getUint8(0);
    if (ptype === 0x01) {
      bleSync.textChunks.push(new Uint8Array(dv.buffer, dv.byteOffset + 1, dv.byteLength - 1));
    } else if (ptype === 0x02 && dv.byteLength >= 69) {
      bleSync.binHdr = {
        isCoach: dv.getUint8(1), recSize: dv.getUint8(2), recCount: dv.getUint16(3, true),
        hdrDv: new DataView(dv.buffer.slice(dv.byteOffset + 5, dv.byteOffset + 69)),
      };
    } else if (ptype === 0x03 && dv.byteLength >= 3) {
      const idx = dv.getUint16(1, true);
      bleSync.binRecs.set(idx, new Uint8Array(dv.buffer.slice(dv.byteOffset + 3, dv.byteOffset + dv.byteLength)));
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

  function parseListSessions(txt) {
    const out = [];
    const coachRe = /^\s*#(\d+)\s+B(\d+)\s+(\d+)s\s+(\d+)m\s+(\d+)W\s+(\d+)\/(\d+)\s+(\d+)\s+(\d+)\/(\d+)\s+\d+\+\d+\/\d+\s+(\d+)\s+(\d+)/;
    const debugRe = /^\s*#(\d+)\s+B(\d+)\s+(\d+)s\s+(\d+)m\s+(\d+)W\s+(\d+)\/(\d+)\s+(\d+)\s+[\d.]+s\s+\d+\+\d+\/\d+\s+(\d+)\s+\[/;
    let isDebug = false;
    for (const ln of txt.split(/\r?\n/)) {
      const m = ln.match(coachRe);
      if (m) {
        out.push({ id: +m[1], boot: +m[2], dur: +m[3], m: +m[4], w: +m[5], hr: `${m[6]}/${m[7]}`, strokes: +m[11], pgs: +m[12] });
        continue;
      }
      const dm = ln.match(debugRe);
      if (dm && !out.some(x => x.id === +dm[1])) {
        isDebug = true;
        out.push({ id: +dm[1], boot: +dm[2], dur: +dm[3], m: +dm[4], w: +dm[5], hr: `${dm[6]}/${dm[7]}`, strokes: +dm[9], pgs: '-' });
      }
    }
    return { sessions: out, isDebug };
  }

  async function bleRefreshList() {
    const v = await bleExecCmd('VER', 6000);
    bleSync.fwVer = v.text.split('\n')[0] || 'PF550_Z [COACH]';
    logBle(v.text.trim());
    const st = await bleExecCmd('STAT', 6000);
    logBle(st.text.trim());
    const ls = await bleExecCmd('LIST', 8000);
    const parsed = parseListSessions(ls.text);
    bleSync.sessions = parsed.sessions;
    bleSync.isDebugBoard = parsed.isDebug;
    const body = $('bleSessBody');
    if (!bleSync.sessions.length) {
      body.innerHTML = `<tr><td colspan="9" class="muted" style="text-align:center; padding:12px;">板载存储暂无离线场次</td></tr>`;
    } else {
      body.innerHTML = bleSync.sessions.map(s => `
        <tr>
          <td><b>#${s.id}</b></td><td>B${s.boot}</td><td>${s.m}m</td><td>${Math.floor(s.dur / 60)}:${String(s.dur % 60).padStart(2, '0')}</td>
          <td>${s.w}W</td><td>${s.hr}</td><td>${s.strokes}</td><td>${s.pgs}</td>
          <td><button class="ble-pull-one" data-sid="${s.id}" style="padding:3px 9px;">拉取</button></td>
        </tr>`).join('');
      body.querySelectorAll('.ble-pull-one').forEach(btn => {
        btn.onclick = () => blePullOneSession(Number(btn.dataset.sid)).catch(e => logBle(`[ERR] ${e.message}`));
      });
    }
  }

  async function blePullOneSession(sid) {
    const t0 = performance.now();
    logBle(`[pull] 正在无线拉取 Session #${sid} ...`);
    const res = await bleExecCmd(`DUMP ${sid}`, 25000);
    if (res.status !== 0 || !res.binHdr) {
      logBle(`[ERR] 拉取 #${sid} 失败 (status=${res.status}) ${res.text.trim()}`);
      return;
    }
    const { isCoach, recSize, recCount, hdrDv } = res.binHdr;
    const hdr = decodeSessHdr64(hdrDv);
    const ordered = new Uint8Array(recCount * recSize);
    for (const [idx, chunk] of res.binRecs.entries()) ordered.set(chunk, idx * recSize);
    if (recCount > 0 && res.crc32 !== 0) {
      const calcCrc = S.crc32Ieee(ordered);
      if (calcCrc !== (res.crc32 >>> 0)) {
        logBle(`[ERR] Session #${sid} CRC32 校验失败 (收到=0x${calcCrc.toString(16).toUpperCase()}, 预期=0x${(res.crc32 >>> 0).toString(16).toUpperCase()})`);
        return;
      }
    }
    const dt = ((performance.now() - t0) / 1000).toFixed(2);
    if (isCoach !== 1) {
      // Export DEBUG 5s telemetry CSV directly
      const dv = new DataView(ordered.buffer);
      const rows = ['rel_s,meters,watts,pace,spm,hr,drx,dtx,drop,skip,flags'];
      for (let i = 0; i < recCount; i++) {
        const o = i * recSize;
        if (o + 18 <= ordered.length) {
          rows.push([
            dv.getUint16(o, true), dv.getUint16(o + 2, true), dv.getUint16(o + 4, true),
            dv.getUint16(o + 6, true), dv.getUint8(o + 8), dv.getUint8(o + 9),
            dv.getUint16(o + 10, true), dv.getUint16(o + 12, true),
            dv.getUint8(o + 14), dv.getUint8(o + 15), `0x${dv.getUint16(o + 16, true).toString(16)}`
          ].join(','));
        }
      }
      const csvName = `pf550_debug_B${String(hdr.boot_seq).padStart(3, '0')}_S${String(sid).padStart(3, '0')}.csv`;
      S.downloadBlob(new Blob([rows.join('\n') + '\n'], { type: 'text/csv;charset=utf-8' }), csvName);
      logBle(`[OK] 已拉取并下载 DEBUG 场次 #${sid} (${recCount} ticks, CRC32 OK, ${dt}s) -> ${csvName}`);
      return;
    }

    const dv = new DataView(ordered.buffer);
    const strokes = [];
    let anyFlags = 0;
    const coachVer = hdr.version || 1;
    for (let i = 0; i < recCount; i++) {
      const o = i * 64;
      const peak = dv.getUint16(o + 8, true);
      const rawPtsCnt = dv.getUint8(o + 19);
      anyFlags |= dv.getUint16(o + 22, true);
      const rawPts = decodeCoachCurve(dv, o + 24, peak, rawPtsCnt, coachVer);
      const relSec = dv.getUint16(o, true);
      const ts = `${String(Math.floor(relSec / 3600)).padStart(2, '0')}:${String(Math.floor((relSec % 3600) / 60)).padStart(2, '0')}:${String(relSec % 60).padStart(2, '0')}`;
      strokes.push({
        id: i + 1, source: `PF550-Sync BLE (B${hdr.boot_seq} #${sid}${coachVer >= 2 ? ` v2 ${rawPts.length}pt` : ''})`, tag: '正常拉桨',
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

    const stamp = new Date().toISOString().slice(0, 10).replace(/-/g, '');
    const rawFilename = `pf550_ble_B${String(hdr.boot_seq).padStart(3, '0')}_S${String(sid).padStart(3, '0')}_${S.tsStamp()}.json`;
    const rawObj = {
      exportedAt: new Date().toISOString(),
      tool: 'PF550_Z Studio (BLE PF550-Sync)',
      board_session: {
        session_id: hdr.session_id, boot_seq: hdr.boot_seq, version: coachVer, end_reason: hdr.end_reason,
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
    rep.session_id = `${stamp}_B${String(hdr.boot_seq).padStart(3, '0')}_S${String(hdr.session_id).padStart(3, '0')}`;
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

    bleSync.lastPulled = { datasetId: dsId, reportId: rep.session_id, rawObj, rawFilename };
    $('blePulledSummary').textContent = `✅ Session #${sid} (${hdr.meters}m, ${recCount} 桨, CRC32 OK, ${dt}s) 已同步至实验室与复盘看板`;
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
      await bleRefreshList();
    } catch (e) {
      if (e.name !== 'NotFoundError') logBle(`[ERR] ${e.message}`);
    }
  };
  $('btnBleRefresh').onclick = () => bleRefreshList().catch(e => logBle(`[ERR] ${e.message}`));
  $('btnBlePullAll').onclick = async () => {
    try {
      for (const s of bleSync.sessions) await blePullOneSession(s.id);
      logBle('[OK] 全部场次拉取完成，可点「断开连接」释放蓝牙。');
    } catch (e) { logBle(`[ERR] ${e.message}`); }
  };
  $('btnBleEvents').onclick = async () => {
    try {
      const ev = await bleExecCmd('EVENTS 50', 15000);
      bleSync.lastEventsText = ev.text.trim();
      updateAllBadges();
      logBle(bleSync.lastEventsText);
    } catch (e) { logBle(`[ERR] ${e.message}`); }
  };
  $('btnBleExportEvents').onclick = () => {
    if (!bleSync.lastEventsText) return;
    S.downloadBlob(new Blob([bleSync.lastEventsText + '\n'], { type: 'text/plain;charset=utf-8' }), `pf550_events_ble_${S.tsStamp()}.log`);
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
    const { rawObj, rawFilename } = bleSync.lastPulled;
    S.downloadBlob(new Blob([JSON.stringify(rawObj, null, 2)], { type: 'application/json' }), rawFilename);
    S.showToast(`已导出 ${rawFilename}，可放入 Google Drive 中转目录供 AI 教练深度点评`);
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
  $('btnCmdEvents').onclick = () => sendSerialCmd('pf log events');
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

  updateAllBadges();
})();
