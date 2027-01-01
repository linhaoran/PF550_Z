/* PF550_Z Studio — Shared Store, Math Engine, Importer & Tab Router */
(() => {
  'use strict';

  const PM5_FORCE_SCALE = 2.248;
  const PM5_MAX_PTS = 80;
  const GDRIVE_DIR = 'G:\\我的云端硬盘\\中转\\划船机\\';
  const AGY_PROMPT = '最新的划船日志在 G:\\我的云端硬盘\\中转\\划船机 ，请帮我按 rowing-coach-analysis 流程完成定量分析与 AI 复盘点评，并更新复盘看板报告库。';

  const $ = id => document.getElementById(id);

  // --- Standard IEEE CRC32 (for BLE Sync binary verification) ---
  const CRC32_TABLE = (() => {
    const t = new Uint32Array(256);
    for (let i = 0; i < 256; i++) {
      let c = i;
      for (let k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320 ^ (c >>> 1)) : (c >>> 1);
      t[i] = c >>> 0;
    }
    return t;
  })();

  function crc32Ieee(u8) {
    let c = 0xFFFFFFFF;
    for (let i = 0; i < u8.length; i++) c = CRC32_TABLE[(c ^ u8[i]) & 0xFF] ^ (c >>> 8);
    return (c ^ 0xFFFFFFFF) >>> 0;
  }

  function tsStamp() {
    const d = new Date();
    const p = n => String(n).padStart(2, '0');
    return `${d.getFullYear()}${p(d.getMonth() + 1)}${p(d.getDate())}_${p(d.getHours())}${p(d.getMinutes())}${p(d.getSeconds())}`;
  }

  function fmtPace(sec) {
    if (!sec || !Number.isFinite(sec) || sec <= 0) return '—';
    const t = Math.round(sec);
    return `${Math.floor(t / 60)}:${String(t % 60).padStart(2, '0')}`;
  }

  function downloadBlob(blob, name) {
    const a = document.createElement('a');
    a.href = URL.createObjectURL(blob);
    a.download = name;
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 1000);
  }

  let toastTimer = null;
  function showToast(msg, ms = 2600) {
    const el = $('studioToast');
    if (!el) return;
    el.textContent = msg;
    el.classList.add('show');
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => el.classList.remove('show'), ms);
  }

  function prepCanvas(canvas) {
    const dpr = window.devicePixelRatio || 1;
    const rect = canvas.getBoundingClientRect();
    const w = Math.max(260, Math.floor(rect.width));
    const h = Math.max(120, Math.floor(rect.height));
    if (canvas.width !== w * dpr || canvas.height !== h * dpr) {
      canvas.width = w * dpr;
      canvas.height = h * dpr;
    }
    const ctx = canvas.getContext('2d');
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, w, h);
    return { ctx, w, h };
  }

  // --- Firmware-Matching Force Curve Signal Processing ---
  function scaleForce(raw) {
    const s = raw * PM5_FORCE_SCALE;
    return Math.max(0, Math.min(65535, Math.floor(s + 0.5)));
  }

  function simulatePm5Firmware(rawPts) {
    const n = Math.min(rawPts.length, PM5_MAX_PTS);
    const out = [];
    for (let i = 0; i < n; i++) {
      let v = rawPts[i];
      if (i > 0 && i + 1 < n) {
        v = Math.floor((rawPts[i - 1] + 2 * rawPts[i] + rawPts[i + 1] + 2) / 4);
      }
      out.push(scaleForce(v));
    }
    return out;
  }

  function smoothBinomial(arr, passes) {
    let cur = arr.slice();
    const n = cur.length;
    if (n < 3) return cur;
    for (let p = 0; p < passes; p++) {
      const nxt = cur.slice();
      for (let i = 1; i < n - 1; i++) nxt[i] = (cur[i - 1] + 2 * cur[i] + cur[i + 1]) / 4;
      cur = nxt;
    }
    return cur;
  }

  function smoothMovingAvg(arr, strength) {
    const n = arr.length;
    if (n < 3) return arr.slice();
    const rad = Math.max(1, Math.min(Math.floor(n / 3), Math.round(strength / 2)));
    const out = new Array(n);
    for (let i = 0; i < n; i++) {
      let s = 0, c = 0;
      for (let k = -rad; k <= rad; k++) {
        const j = i + k;
        if (j >= 0 && j < n) { s += arr[j]; c++; }
      }
      out[i] = s / c;
    }
    return out;
  }

  function fitQuadratic(arr) {
    const n = arr.length;
    if (n < 3) return arr.slice();
    let s0 = n, s1 = 0, s2 = 0, s3 = 0, s4 = 0, sy = 0, sxy = 0, sx2y = 0;
    for (let i = 0; i < n; i++) {
      const x = i / (n - 1), x2 = x * x, y = arr[i];
      s1 += x; s2 += x2; s3 += x2 * x; s4 += x2 * x2;
      sy += y; sxy += x * y; sx2y += x2 * y;
    }
    const M = [[s4, s3, s2, sx2y], [s3, s2, s1, sxy], [s2, s1, s0, sy]];
    for (let col = 0; col < 3; col++) {
      let piv = col;
      for (let r = col + 1; r < 3; r++) if (Math.abs(M[r][col]) > Math.abs(M[piv][col])) piv = r;
      [M[col], M[piv]] = [M[piv], M[col]];
      const div = M[col][col] || 1e-12;
      for (let c = col; c < 4; c++) M[col][c] /= div;
      for (let r = 0; r < 3; r++) {
        if (r === col) continue;
        const f = M[r][col];
        for (let c = col; c < 4; c++) M[r][c] -= f * M[col][c];
      }
    }
    const a = M[0][3], b = M[1][3], c = M[2][3];
    return arr.map((_, i) => {
      const x = i / (n - 1);
      return Math.max(0, a * x * x + b * x + c);
    });
  }

  // --- Ideal Rowing Force Curve Benchmark Models ---
  // Strictly unimodal asymmetric Beta-envelope profiles calibrated to rowing biomechanics
  // (Concept2 Haystack / Front-Loaded Elite / Steady-State UT2) and PF550 drive trigger edges.
  const IDEAL_PRESETS = {
    haystack: {
      key: 'haystack',
      name: '经典圆拱单峰',
      shortName: '圆拱基准',
      alpha: 0.85,
      beta: 1.32,
      startFrac: 0.10,
      endFrac: 0.14,
      desc: 'Concept2 标准圆拱（峰值 ~40%，快抓水，无凹陷平顺过渡）',
    },
    front: {
      key: 'front',
      name: '前驱饱满型',
      shortName: '前驱基准',
      alpha: 0.62,
      beta: 1.18,
      startFrac: 0.10,
      endFrac: 0.14,
      desc: '竞速高效前驱（峰值 ~34%，强蹬腿与宽顶部平台）',
    },
    steady: {
      key: 'steady',
      name: '有氧稳态型',
      shortName: '稳态基准',
      alpha: 1.18,
      beta: 1.40,
      startFrac: 0.10,
      endFrac: 0.14,
      desc: '长距离 UT2 平顺对称（峰值 ~45%，缓启护腰）',
    },
  };

  function evalIdealUnit(t, preset) {
    const p = preset || IDEAL_PRESETS.haystack;
    const tc = Math.max(0, Math.min(1, t));
    const tStar = p.alpha / (p.alpha + p.beta);
    const gMax = Math.pow(tStar, p.alpha) * Math.pow(1 - tStar, p.beta);
    const g = (tc <= 0 || tc >= 1) ? 0 : (Math.pow(tc, p.alpha) * Math.pow(1 - tc, p.beta)) / gMax;
    const edge = p.startFrac * (1 - tc) * (1 - tc) + p.endFrac * tc * tc;
    return g * (1 - edge) + edge;
  }

  function computeIdealBenchmark(xVals, baseY, presetKey = 'haystack', scaleMode = 'peak') {
    if (!baseY || baseY.length < 2) return null;
    const p = IDEAL_PRESETS[presetKey] || IDEAL_PRESETS.haystack;
    const n = baseY.length;
    const hasX = xVals && xVals.length === n;
    const xMin = hasX ? Math.min(...xVals) : 0;
    const xMax = hasX ? Math.max(...xVals) : (n - 1);
    const xSpan = Math.max(1e-6, xMax - xMin);

    const rawUnit = new Array(n);
    let uMax = 0;
    for (let i = 0; i < n; i++) {
      const t = hasX ? (xVals[i] - xMin) / xSpan : (i / (n - 1));
      const v = evalIdealUnit(t, p);
      rawUnit[i] = v;
      if (v > uMax) uMax = v;
    }
    const unit = rawUnit.map(v => v / Math.max(1e-6, uMax));
    const uMean = unit.reduce((a, b) => a + b, 0) / n;

    let basePeak = 0, basePeakIdx = 0, baseSum = 0;
    for (let i = 0; i < n; i++) {
      if (baseY[i] > basePeak) { basePeak = baseY[i]; basePeakIdx = i; }
      baseSum += baseY[i];
    }
    const baseMean = baseSum / n;
    const scale = scaleMode === 'avg' ? (baseMean / Math.max(1e-6, uMean)) : basePeak;
    const ys = unit.map(v => v * scale);

    let idealPeak = 0, idealPeakIdx = 0;
    for (let i = 0; i < n; i++) {
      if (ys[i] > idealPeak) { idealPeak = ys[i]; idealPeakIdx = i; }
    }
    const denom = Math.max(basePeak, idealPeak, 1);
    let sqSum = 0;
    let catchSum = 0, catchCnt = 0, midSum = 0, midCnt = 0, finSum = 0, finCnt = 0;
    for (let i = 0; i < n; i++) {
      const t = hasX ? (xVals[i] - xMin) / xSpan : (i / (n - 1));
      const diffPct = ((baseY[i] - ys[i]) / denom) * 100;
      sqSum += diffPct * diffPct;
      if (t < 0.25) { catchSum += diffPct; catchCnt++; }
      else if (t <= 0.70) { midSum += diffPct; midCnt++; }
      else { finSum += diffPct; finCnt++; }
    }
    const nRmsePct = Math.sqrt(sqSum / n);
    const fitPct = Math.max(0, Math.min(100, Math.round(100 - nRmsePct * 2.2)));
    const actualPeakPosPct = hasX ? ((xVals[basePeakIdx] - xMin) / xSpan) * 100 : (basePeakIdx / (n - 1)) * 100;
    const idealPeakPosPct = hasX ? ((xVals[idealPeakIdx] - xMin) / xSpan) * 100 : (idealPeakIdx / (n - 1)) * 100;

    return {
      preset: p,
      scaleMode,
      ys,
      idealPeak,
      idealPeakIdx,
      idealPeakPosPct,
      actualPeakPosPct,
      peakShiftPct: actualPeakPosPct - idealPeakPosPct,
      idealRatio: idealPeak / Math.max(1e-6, (ys.reduce((a, b) => a + b, 0) / n)),
      nRmsePct,
      fitPct,
      catchDeltaPct: catchCnt ? catchSum / catchCnt : 0,
      midDeltaPct: midCnt ? midSum / midCnt : 0,
      finishDeltaPct: finCnt ? finSum / finCnt : 0,
    };
  }

  function analyzeStroke(st) {
    const base = (st.rawPts && st.rawPts.length >= 2)
      ? st.rawPts
      : (st.pm5Pts ? st.pm5Pts.map(v => v / PM5_FORCE_SCALE) : []);
    const n = base.length;
    if (n < 2) {
      return {
        n: 0, peak: 0, avg: 0, ratio: 0, midRmsPct: 0, localPeaks: 0,
        midFlips: 0, pm5MaxDiff: null, fragAnoms: 0, verdictLevel: 'warn',
        verdict: '点数过少，无法分析。'
      };
    }

    let peak = 0, sum = 0;
    for (const v of base) { if (v > peak) peak = v; sum += v; }
    const avg = sum / n;
    const ratio = avg > 0 ? peak / avg : 0;

    const env = smoothBinomial(base, 8);
    const i0 = Math.max(1, Math.floor(n * 0.2));
    const i1 = Math.min(n - 2, Math.ceil(n * 0.8));
    let sqSum = 0, cnt = 0, flips = 0, prevSign = 0;
    for (let i = i0; i <= i1; i++) {
      const diff = base[i] - env[i];
      sqSum += diff * diff;
      cnt++;
      const d = base[i] - base[i - 1];
      const sgn = d > peak * 0.008 ? 1 : (d < -peak * 0.008 ? -1 : 0);
      if (sgn !== 0) {
        if (prevSign !== 0 && sgn !== prevSign) flips++;
        prevSign = sgn;
      }
    }
    const midRms = cnt ? Math.sqrt(sqSum / cnt) : 0;
    const midRmsPct = peak > 0 ? (midRms / peak) * 100 : 0;

    const promThr = peak * 0.06;
    const peakIdxs = [];
    for (let i = 1; i < n - 1; i++) {
      if (base[i] >= base[i - 1] && base[i] > base[i + 1] && base[i] > peak * 0.25) {
        if (peakIdxs.length === 0) peakIdxs.push(i);
        else {
          const prev = peakIdxs[peakIdxs.length - 1];
          let minBetween = Infinity;
          for (let k = prev; k <= i; k++) if (base[k] < minBetween) minBetween = base[k];
          if (Math.min(base[prev], base[i]) - minBetween >= promThr) peakIdxs.push(i);
          else if (base[i] > base[prev]) peakIdxs[peakIdxs.length - 1] = i;
        }
      }
    }

    let pm5MaxDiff = null;
    if (st.rawPts && st.rawPts.length >= 2 && st.pm5Pts && st.pm5Pts.length >= 2) {
      const sim = simulatePm5Firmware(st.rawPts);
      const m = Math.min(sim.length, st.pm5Pts.length);
      let maxD = 0;
      for (let i = 0; i < m; i++) maxD = Math.max(maxD, Math.abs(sim[i] - st.pm5Pts[i]));
      if (sim.length !== st.pm5Pts.length) maxD = Math.max(maxD, 999);
      pm5MaxDiff = maxD;
    }

    const fragAnoms = (st.frags || []).filter(f => f.status !== 'OK').length + (st.pm5Gap || 0) + (st.pm5Err || 0);
    let verdictLevel = 'ok';
    const notes = [];
    if (fragAnoms > 0) {
      verdictLevel = (st.pm5Interp > 0 && !(st.pm5Err > 0)) ? 'warn' : 'err';
      if (st.pm5Interp > 0) {
        notes.push(`🩹 检测到分片丢包（gap=${st.pm5Gap || 0}），固件已清空旧缓存并对缺失的 ${st.pm5Interp} 点完成线性插值补全（无前桨串扰）。`);
      } else {
        notes.push(`⚠️ 检测到 ${fragAnoms} 处分片/发送异常（跳空/重叠/中途零值/TX错误），曲线中段波动可能受传输拼接异常影响。`);
      }
    } else if (pm5MaxDiff !== null && pm5MaxDiff > 2) {
      verdictLevel = 'err';
      notes.push(`⚠️ 实发 PM5 0x003D 与原始点转换结果存在差异（最大偏差 ${pm5MaxDiff}），请检查固件分片状态。`);
    } else {
      if (pm5MaxDiff !== null) notes.push(`✅ 固件 0x0140 → 0x003D 转换逐点吻合（最大误差 ${pm5MaxDiff}），无丢片、无拼接错位。`);
      else if (st.frags && st.frags.length > 0) notes.push(`✅ 0x0140 分片连续完整（${st.frags.length} 片，${n} 点），无跳空无丢片。`);

      if (peakIdxs.length >= 2) {
        verdictLevel = 'warn';
        notes.push(`🔍 原始传感器数据本身呈明显 ${peakIdxs.length} 峰结构（中段波动 RMS=${midRmsPct.toFixed(1)}%，反转 ${flips} 次）。`);
      } else if (midRmsPct >= 2.2 || flips >= 3) {
        verdictLevel = 'warn';
        notes.push(`🔍 原始采样点中段存在纹波/凹陷（RMS=${midRmsPct.toFixed(1)}%，中段反转 ${flips} 次）。`);
      } else {
        verdictLevel = 'ok';
        notes.push(`🟢 本桨原始曲线光滑连贯（中段 RMS=${midRmsPct.toFixed(1)}%，单峰，反转 ${flips} 次）。`);
      }
    }

    return {
      n, peak, avg, ratio, midRmsPct, localPeaks: peakIdxs.length,
      midFlips: flips, pm5MaxDiff, fragAnoms, verdictLevel,
      verdict: notes.join(' ')
    };
  }

  // --- Local Quantitative Report Extractor (mirrors tools/rowing_analyzer.py) ---
  function extractLocalReportFromRaw(rawObj, fileName, logText = '') {
    const strokes = Array.isArray(rawObj) ? rawObj : (rawObj.strokes || []);
    const avgArr = a => a.length ? a.reduce((x, y) => x + y, 0) / a.length : 0;
    const detectVal = ys => {
      const n = ys.length;
      if (n < 7) return [];
      const peak = Math.max(...ys);
      const lo = Math.max(1, Math.floor(n * 0.12)), hi = Math.min(n - 2, Math.ceil(n * 0.88));
      const minP = Math.max(peak * 0.01, 0.8);
      const out = [];
      let i = lo;
      while (i <= hi) {
        let j = i;
        while (j + 1 <= hi && Math.abs(ys[j + 1] - ys[i]) < 1e-6) j++;
        const mid = Math.floor((i + j) / 2);
        if (ys[i] < ys[i - 1] && ys[i] < ys[j + 1] && ys[i] >= peak * 0.2) {
          let lp = ys[mid], rp = ys[mid];
          for (let p = mid - 1; p >= lo - 1; p--) { if (ys[p] > lp) lp = ys[p]; if (p < mid - 1 && ys[p] < ys[p + 1] && lp > ys[mid] + minP) break; }
          for (let p = mid + 1; p <= hi + 1; p++) { if (ys[p] > rp) rp = ys[p]; if (p > mid + 1 && ys[p] < ys[p - 1] && rp > ys[mid] + minP) break; }
          const depth = Math.min(lp, rp) - ys[mid];
          if (depth >= minP) out.push({ idx: mid, pos_pct: +(mid / (n - 1) * 100).toFixed(1), depth: +depth.toFixed(1), depth_pct: +(depth / peak * 100).toFixed(2) });
        }
        i = j + 1;
      }
      return out;
    };

    const hrByM = [];
    let fwHealth = { available: false };
    if (logText) {
      const lines = logText.split(/\r?\n/);
      let wrn = 0, disc = 0, hdrs = 0, gaps = 0, interps = 0, d0 = 0, d1 = 0;
      for (const ln of lines) {
        if (/^\[B\d{3}\s/.test(ln)) continue;
        if (/<wrn>|<err>|FAULT/i.test(ln)) wrn++;
        if (/DISCONNECTED|ROWER DISC/.test(ln)) disc++;
        const dm = ln.match(/PM5 DBG .*? m=(\d+) .*? hr=(\d+)/);
        if (dm && +dm[2] > 0) hrByM.push([+dm[1], +dm[2]]);
        const sm = ln.match(/drop=(\d+)\/(\d+)/);
        if (sm) { d0 = Math.max(d0, +sm[1]); d1 = Math.max(d1, +sm[2]); }
        const hm = ln.match(/FC_PM5_HDR .*? gap=(\d+)(?: interp=(\d+))?/);
        if (hm) { hdrs++; if (+hm[1] > 0) gaps++; interps += +(hm[2] || 0); }
      }
      fwHealth = {
        available: true, fw_version: 'v3.4.2+', health_grade: (disc || d0 || d1) ? 'WARN' : 'EXCELLENT',
        active_links: ['Rower', 'PM5'], rx_frames_delta: 0, drop_rx: d0, drop_tx: d1,
        wrn_err_count: wrn, disconnects: disc, pm5_auto_ready: logText.includes('auto-returned to READY'),
        hdrs_total: hdrs, gap_strokes: gaps, gap_rate_pct: hdrs ? +(gaps / hdrs * 100).toFixed(2) : 0,
        interp_points: interps, dt_gt_130_pct: 0, max_dt_ms: 0
      };
    }

    const hist = new Array(10).fill(0);
    const recs = [];
    for (let k = 0; k < strokes.length; k++) {
      const s = strokes[k];
      const gap = +(s.pm5Gap || 0), interp = +(s.pm5Interp || 0);
      const raw = s.rawPts || [], pm5 = s.pm5Pts || [];
      const ys = (gap > 0 && pm5.length >= 5) ? pm5.map(v => v / 2.24809) : (raw.length >= 5 ? raw : pm5.map(v => v / 2.24809));
      if (ys.length < 5) continue;
      const n = ys.length, peak = Math.max(...ys), peakIdx = ys.indexOf(peak), mean = avgArr(ys);
      const sm = smoothBinomial(ys, 6);
      const mLo = Math.floor(n * 0.2), mHi = Math.ceil(n * 0.8);
      const sq = [];
      for (let i = mLo; i < Math.min(mHi, n); i++) sq.push((ys[i] - sm[i]) ** 2);
      const rms = +(Math.sqrt(avgArr(sq)) / Math.max(peak, 1) * 100).toFixed(2);
      const vals = detectVal(ys);
      const maxDip = vals.length ? Math.max(...vals.map(v => v.depth_pct)) : 0;
      const maxDipPos = vals.length ? vals.reduce((a, b) => b.depth_pct > a.depth_pct ? b : a).pos_pct : null;
      vals.forEach(v => { hist[Math.min(9, Math.floor(v.pos_pct / 10))]++; });
      const halfIdx = ys.findIndex(v => v >= peak * 0.5);
      const m = s.meta || {};
      let hr = +(m.hr || 0);
      if (hr === 0 && m.meters > 0 && hrByM.length) {
        let bd = 40;
        for (const [mv, hv] of hrByM) if (Math.abs(mv - m.meters) < bd) { bd = Math.abs(mv - m.meters); hr = hv; }
      }
      recs.push({
        id: s.id || (k + 1), time: s.capturedAt || '', m: +(m.meters || 0), spm: +(m.spm || 0),
        w: +(m.watts || 0), pace: +(m.pace || 0), drag: +(m.drag || 0), hr,
        peak: +peak.toFixed(1), ratio: +(peak / Math.max(mean, 1)).toFixed(2),
        peakPos: +(peakIdx / (n - 1) * 100).toFixed(1), catch50: +((halfIdx < 0 ? 0 : halfIdx) / (n - 1) * 100).toFixed(1),
        rms, dip: +maxDip.toFixed(2), dipPos: maxDipPos, gap, interp, raw, pm5, vals
      });
    }

    const fnM = (fileName || '').match(/(\d{8})_(\d{6})/);
    const sid = fnM ? `${fnM[1]}_${fnM[2]}` : tsStamp();
    const _n = new Date();
    const localYmd = `${_n.getFullYear()}-${String(_n.getMonth() + 1).padStart(2, '0')}-${String(_n.getDate()).padStart(2, '0')}`;
    const dateStr = fnM ? `${fnM[1].slice(0, 4)}-${fnM[1].slice(4, 6)}-${fnM[1].slice(6, 8)}` : localYmd;
    const dist = Math.max(...recs.map(r => r.m), 0);
    const validW = recs.filter(r => r.w > 0).map(r => r.w);
    const validSpm = recs.filter(r => r.spm > 0).map(r => r.spm);
    const validPace = recs.filter(r => r.pace > 0).map(r => r.pace);
    const validHr = recs.filter(r => r.hr > 0).map(r => r.hr);
    const avgW = +avgArr(validW).toFixed(1);
    const avgHr = +avgArr(validHr).toFixed(1);
    const clean = recs.filter(r => r.dip < 1).length;
    const smoothPct = +(clean / Math.max(recs.length, 1) * 100).toFixed(1);

    const step = dist >= 1500 ? 500 : (dist >= 750 ? 250 : Math.max(100, dist));
    const splits = [];
    for (let s0 = 0; s0 < Math.max(dist, 1); s0 += step) {
      const seg = recs.filter(r => s0 === 0 ? r.m <= s0 + step : (r.m > s0 && r.m <= s0 + step));
      if (!seg.length) continue;
      const sw = avgArr(seg.filter(r => r.w > 0).map(r => r.w));
      const shr = avgArr(seg.filter(r => r.hr > 0).map(r => r.hr));
      const sdip = seg.filter(r => r.dip >= 1);
      splits.push({
        label: `${s0}–${s0 + step}m`, strokes: seg.length,
        avg_spm: +avgArr(seg.filter(r => r.spm > 0).map(r => r.spm)).toFixed(1),
        avg_watts: +sw.toFixed(1), avg_pace_str: fmtPace(avgArr(seg.filter(r => r.pace > 0).map(r => r.pace))),
        avg_hr: shr ? +shr.toFixed(1) : 0, watts_per_hr: shr ? +(sw / shr).toFixed(2) : 0,
        avg_peak: Math.round(avgArr(seg.map(r => r.peak))), avg_ratio: +avgArr(seg.map(r => r.ratio)).toFixed(2),
        avg_peak_pos_pct: +avgArr(seg.map(r => r.peakPos)).toFixed(1),
        dip_rate_pct: +(sdip.length / seg.length * 100).toFixed(1), avg_mid_rms: +avgArr(seg.map(r => r.rms)).toFixed(2)
      });
    }

    const pack = (r, role) => ({
      role, id: r.id, meters: r.m, watts: r.w, spm: r.spm, hr: r.hr, peak: r.peak, ratio: r.ratio,
      peak_pos_pct: r.peakPos, mid_rms_pct: r.rms, max_dip_pct: r.dip, max_dip_pos_pct: r.dipPos,
      gap: r.gap, interp: r.interp, raw_pts: r.raw, pm5_pts: r.pm5, valleys: r.vals
    });
    const ex = recs.filter(r => r.w >= avgW * 0.9 && r.dip < 1 && r.gap === 0).sort((a, b) => a.rms - b.rms).slice(0, 3);
    const iss = recs.filter(r => r.dip >= 1 && r.gap === 0).sort((a, b) => b.dip - a.dip).slice(0, 4);
    const itp = recs.filter(r => r.gap > 0).sort((a, b) => b.interp - a.interp).slice(0, 2);

    const dipPosArr = recs.filter(r => r.dipPos != null).map(r => r.dipPos);
    const overall = Math.round(70 + smoothPct * 0.25);

    return {
      schema_version: '1.0',
      session_id: sid, date: dateStr,
      time_range: `${recs[0]?.time || ''} – ${recs[recs.length - 1]?.time || ''}`,
      source_files: { json: fileName, log: logText ? 'uploaded.log' : null },
      summary: {
        distance_m: dist, duration_str: '—', stroke_count: recs.length,
        avg_watts: avgW, max_watts: Math.max(...validW, 0),
        avg_pace_str: fmtPace(avgArr(validPace)), best_pace_str: fmtPace(Math.min(...validPace, 9999)),
        avg_spm: +avgArr(validSpm).toFixed(1), avg_drag: +avgArr(recs.filter(r => r.drag > 0).map(r => r.drag)).toFixed(1),
        avg_hr: avgHr, max_hr: Math.max(...validHr, 0),
        watts_per_hr: avgHr > 0 ? +(avgW / avgHr).toFixed(2) : 0,
        meters_per_stroke: recs.length ? +(dist / recs.length).toFixed(2) : 0
      },
      biomechanics: {
        avg_peak_raw: +avgArr(recs.map(r => r.peak)).toFixed(1),
        avg_peak_avg_ratio: +avgArr(recs.map(r => r.ratio)).toFixed(2),
        avg_peak_pos_pct: +avgArr(recs.map(r => r.peakPos)).toFixed(1),
        avg_catch_to_50_pct: +avgArr(recs.map(r => r.catch50)).toFixed(1),
        slip_strokes: 0, avg_mid_rms_pct: +avgArr(recs.map(r => r.rms)).toFixed(2),
        smooth_rate_pct: smoothPct,
        dip_distribution: {
          clean_lt1: clean,
          mild_1_3: recs.filter(r => r.dip >= 1 && r.dip < 3).length,
          mod_3_6: recs.filter(r => r.dip >= 3 && r.dip < 6).length,
          deep_ge6: recs.filter(r => r.dip >= 6).length
        },
        avg_dip_pos_pct: dipPosArr.length ? +avgArr(dipPosArr).toFixed(1) : null,
        dip_pos_histogram: hist
      },
      splits,
      firmware_health: fwHealth,
      featured_curves: [...ex.map(x => pack(x, 'exemplar')), ...iss.map(x => pack(x, 'issue')), ...itp.map(x => pack(x, 'interpolated'))],
      stroke_series: recs.map(r => ({ id: r.id, m: r.m, w: r.w, spm: r.spm, pace: r.pace, hr: r.hr, peak: r.peak, ratio: r.ratio, peakPos: r.peakPos, dip: r.dip, rms: r.rms, gap: r.gap, interp: r.interp })),
      scores_baseline: { overall, catch: 90, smoothness: Math.round(62 + smoothPct * 0.36), pacing: 86, efficiency: 86 },
      ai_coach: null
    };
  }

  // --- Shared Application Bus & Datasets ---
  const Studio = {
    PM5_FORCE_SCALE,
    PM5_MAX_PTS,
    GDRIVE_DIR,
    AGY_PROMPT,
    $,
    crc32Ieee,
    tsStamp,
    fmtPace,
    downloadBlob,
    showToast,
    prepCanvas,
    scaleForce,
    simulatePm5Firmware,
    smoothBinomial,
    smoothMovingAvg,
    fitQuadratic,
    IDEAL_PRESETS,
    computeIdealBenchmark,
    analyzeStroke,
    extractLocalReportFromRaw,

    activeTab: 'lab', // Default landing page = Force Curve Lab
    datasets: [
      { id: 'live', label: '🟢 实时捕获缓冲（串口 / BLE 实时）', strokes: [], rawExport: null, reportId: null }
    ],
    activeDatasetId: 'live',
    reports: [],
    selectedReportId: null,
    listeners: {},

    on(evt, fn) {
      if (!this.listeners[evt]) this.listeners[evt] = [];
      this.listeners[evt].push(fn);
    },
    emit(evt, payload) {
      for (const fn of (this.listeners[evt] || [])) fn(payload);
    },

    getDataset(id = this.activeDatasetId) {
      return this.datasets.find(d => d.id === id) || this.datasets[0];
    },

    upsertDataset(ds, select = true) {
      const normalized = (ds.strokes || []).map((st, idx) => {
        const copy = { ...st };
        copy.id = copy.id || (idx + 1);
        copy.tag = copy.tag || '正常拉桨';
        copy.capturedAt = copy.capturedAt || '';
        copy.analysis = analyzeStroke(copy);
        return copy;
      });
      const entry = {
        id: ds.id,
        label: ds.label,
        strokes: normalized,
        rawExport: ds.rawExport || null,
        reportId: ds.reportId || null,
      };
      const i = this.datasets.findIndex(d => d.id === entry.id);
      if (i >= 0) this.datasets[i] = entry;
      else this.datasets.push(entry);
      if (select) this.activeDatasetId = entry.id;
      this.emit('datasets-changed', { activeId: this.activeDatasetId });
      return entry;
    },

    upsertReport(rep, select = true) {
      if (!rep || !rep.session_id) return;
      const idx = this.reports.findIndex(r => r.session_id === rep.session_id);
      if (idx >= 0) this.reports[idx] = rep;
      else this.reports.push(rep);
      this.reports.sort((a, b) => String(b.session_id).localeCompare(String(a.session_id)));
      if (select || !this.selectedReportId) this.selectedReportId = rep.session_id;
      this.emit('reports-changed', { selectedId: this.selectedReportId });
    },

    getSelectedReport() {
      return this.reports.find(r => r.session_id === this.selectedReportId) || this.reports[0] || null;
    },

    switchTab(tab, opts = {}) {
      if (!['lab', 'device', 'coach'].includes(tab)) tab = 'lab';
      this.activeTab = tab;
      ['lab', 'device', 'coach'].forEach(t => {
        const btn = document.querySelector(`.nav-tab[data-tab="${t}"]`);
        if (btn) btn.classList.toggle('active', t === tab);
        const view = $(t === 'lab' ? 'viewLab' : (t === 'device' ? 'viewDevice' : 'viewCoach'));
        if (view) view.classList.toggle('hidden', t !== tab);
      });
      if (location.hash !== `#${tab}`) {
        try { history.replaceState(null, '', `#${tab}`); } catch {}
      }
      this.emit('tab-changed', { tab, ...opts });
    },

    async copyText(text, okMsg) {
      try {
        await navigator.clipboard.writeText(text);
        showToast(okMsg || '已复制到剪贴板');
      } catch {
        window.prompt('复制以下内容：', text);
      }
    },

    async importUnifiedFile(file) {
      const text = await file.text();
      const lower = file.name.toLowerCase();

      if (lower.endsWith('.json')) {
        try {
          const obj = JSON.parse(text);
          // 1. Structured AI Coach Report JSON (Rowing or Multi-Sport / Overall)
          if (obj.schema_version && obj.summary && (obj.biomechanics || obj.sport_metrics || obj.sport)) {
            this.upsertReport(obj, true);
            // Also register featured curves into Lab if no full dataset exists
            if (Array.isArray(obj.featured_curves) && obj.featured_curves.length) {
              const dsId = `rep_${obj.session_id}`;
              if (!this.datasets.some(d => d.reportId === obj.session_id)) {
                this.upsertDataset({
                  id: dsId,
                  label: `🏆 归档报告精选桨 ${obj.date} (${obj.summary.distance_m}m)`,
                  reportId: obj.session_id,
                  strokes: obj.featured_curves.map(c => ({
                    id: c.id,
                    source: `报告 ${obj.session_id}`,
                    tag: c.role === 'exemplar' ? '刻意平顺' : (c.role === 'interpolated' ? '异常待查' : '正常拉桨'),
                    capturedAt: obj.date || '',
                    rawPts: (c.raw_pts && c.raw_pts.length) ? c.raw_pts : null,
                    pm5Pts: (c.pm5_pts && c.pm5_pts.length) ? c.pm5_pts : null,
                    pm5Source: (c.pm5_pts && c.pm5_pts.length) ? '0x003D 实发' : null,
                    pm5Gap: c.gap || 0,
                    pm5Interp: c.interp || 0,
                    frags: [],
                    posTrace: [],
                    meta: { meters: c.meters || 0, watts: c.watts || 0, spm: c.spm || 0, hr: c.hr || 0 }
                  }))
                }, false);
              }
            }
            this.switchTab('coach');
            showToast(`已导入复盘报告：${obj.session_id}`);
            return;
          }

          // 2. Raw Curves / BLE Pull JSON
          const arr = Array.isArray(obj) ? obj : (obj.strokes || []);
          const valid = arr.filter(st => st.rawPts || st.pm5Pts);
          if (valid.length > 0) {
            const dsId = `imp_${Date.now()}`;
            const rep = extractLocalReportFromRaw(obj, file.name);
            if (obj.board_session) {
              const bs = obj.board_session;
              rep.summary.distance_m = bs.meters || rep.summary.distance_m;
              if (bs.duration_s) {
                rep.summary.duration_sec = bs.duration_s;
                rep.summary.duration_str = `${Math.floor(bs.duration_s / 60)}:${String(bs.duration_s % 60).padStart(2, '0')}`;
              }
              if (bs.avg_watts) rep.summary.avg_watts = bs.avg_watts;
              if (bs.avg_hr) rep.summary.avg_hr = bs.avg_hr;
              if (bs.max_hr) rep.summary.max_hr = bs.max_hr;
              if (rep.summary.avg_hr > 0) rep.summary.watts_per_hr = +(rep.summary.avg_watts / rep.summary.avg_hr).toFixed(2);
            }
            this.upsertReport(rep, true);
            this.upsertDataset({
              id: dsId,
              label: `📂 ${file.name} (${valid.length} 桨)`,
              strokes: valid,
              rawExport: obj,
              reportId: rep.session_id,
            }, true);
            this.switchTab('lab');
            showToast(`已导入 ${file.name}（${valid.length} 桨），已同步至实验室与复盘看板`);
            return;
          }
          alert('未识别的 JSON 格式：请导入 pf550_curves_*.json、pf550_ble_*.json 或 report_*.json');
        } catch (e) {
          alert('JSON 解析失败: ' + e.message);
        }
        return;
      }

      if (lower.endsWith('.csv')) {
        const lines = text.split(/\r?\n/).filter(Boolean);
        const imported = [];
        for (let i = 1; i < lines.length; i++) {
          const cols = lines[i].match(/("[^"]*"|[^,]+)/g) || [];
          if (cols.length < 13) continue;
          const clean = s => (s || '').replace(/^"|"$/g, '').trim();
          const rawPts = clean(cols[12]).split(/\s+/).filter(Boolean).map(Number);
          const pm5Pts = clean(cols[13]).split(/\s+/).filter(Boolean).map(Number);
          if (rawPts.length >= 2 || pm5Pts.length >= 2) {
            imported.push({
              source: `CSV导入 (${file.name})`,
              tag: clean(cols[2]) || '正常拉桨',
              capturedAt: clean(cols[1]) || '',
              rawPts: rawPts.length >= 2 ? rawPts : null,
              pm5Pts: pm5Pts.length >= 2 ? pm5Pts : null,
              pm5Source: pm5Pts.length >= 2 ? 'CSV 0x003D' : null,
              frags: [], posTrace: [],
              meta: { spm: Number(cols[4]) || 0, watts: Number(cols[5]) || 0, drag: Number(cols[6]) || 0 }
            });
          }
        }
        if (imported.length) {
          this.upsertDataset({ id: `csv_${Date.now()}`, label: `📊 ${file.name} (${imported.length} 桨)`, strokes: imported }, true);
          this.switchTab('lab');
          showToast(`已导入 CSV（${imported.length} 桨）`);
        } else {
          alert('CSV 中未找到有效力曲线行。');
        }
        return;
      }

      // .log / .txt serial capture import -> delegate to device_sync parser
      this.emit('import-serial-log', { fileName: file.name, text });
    },

    async loadInitialReports() {
      let loaded = false;
      try {
        const idxResp = await fetch(`coach_reports/reports_index.json?ts=${Date.now()}`, { cache: 'no-store' });
        if (idxResp.ok) {
          const idx = await idxResp.json();
          const files = (idx.reports || []).map(e => e.file).filter(Boolean);
          const fetched = [];
          for (const f of files) {
            const rr = await fetch(`coach_reports/${f}?ts=${Date.now()}`, { cache: 'no-store' });
            if (rr.ok) fetched.push(await rr.json());
          }
          if (fetched.length) {
            this.reports = fetched.sort((a, b) => String(b.session_id).localeCompare(String(a.session_id)));
            this.selectedReportId = this.reports[0].session_id;
            loaded = true;
          }
        }
      } catch {}

      if (!loaded && Array.isArray(window.__COACH_REPORTS_DATA__) && window.__COACH_REPORTS_DATA__.length) {
        this.reports = window.__COACH_REPORTS_DATA__.slice().sort((a, b) => String(b.session_id).localeCompare(String(a.session_id)));
        this.selectedReportId = this.reports[0].session_id;
      }

      // Register featured curves of archived reports into Lab dataset dropdown for convenience
      for (const rep of this.reports) {
        if (Array.isArray(rep.featured_curves) && rep.featured_curves.length) {
          this.upsertDataset({
            id: `rep_${rep.session_id}`,
            label: `🏆 归档精选 ${rep.date} (${rep.summary?.distance_m || 0}m • ${rep.featured_curves.length} 桨)`,
            reportId: rep.session_id,
            strokes: rep.featured_curves.map(c => ({
              id: c.id,
              source: `归档报告 ${rep.session_id}`,
              tag: c.role === 'exemplar' ? '刻意平顺' : (c.role === 'interpolated' ? '异常待查' : '正常拉桨'),
              capturedAt: rep.date || '',
              rawPts: (c.raw_pts && c.raw_pts.length) ? c.raw_pts : null,
              pm5Pts: (c.pm5_pts && c.pm5_pts.length) ? c.pm5_pts : null,
              pm5Source: (c.pm5_pts && c.pm5_pts.length) ? '0x003D 实发' : null,
              pm5Gap: c.gap || 0,
              pm5Interp: c.interp || 0,
              frags: [],
              posTrace: [],
              meta: { meters: c.meters || 0, watts: c.watts || 0, spm: c.spm || 0, hr: c.hr || 0 }
            }))
          }, false);
        }
      }

      this.emit('reports-changed', { selectedId: this.selectedReportId });
      this.emit('datasets-changed', { activeId: this.activeDatasetId });
    }
  };

  window.PFStudio = Studio;

  // --- Wire Global Navigation, Env Banner & Drag/Drop ---
  const hasSerial = 'serial' in navigator;
  const hasBle = 'bluetooth' in navigator;
  if (!hasSerial || !hasBle) {
    const missing = [];
    if (!hasSerial) missing.push('Web Serial');
    if (!hasBle) missing.push('Web Bluetooth');
    const isFile = location.protocol === 'file:';
    const banner = $('envBanner');
    banner.style.display = 'block';
    banner.innerHTML = isFile
      ? `⚠️ 当前以 <code>file://</code> 打开，浏览器会禁用 ${missing.join(' / ')}。请运行 <code>.\\tools\\dev.ps1 studio</code> 通过 <code>http://127.0.0.1:8765</code> 在 Chrome/Edge 中打开（离线查看报告与导入文件仍可直接使用）。`
      : `⚠️ 当前浏览器不支持 ${missing.join(' / ')}，建议使用桌面版 Chrome 或 Edge。`;
  }

  document.querySelectorAll('.nav-tab').forEach(btn => {
    btn.onclick = () => Studio.switchTab(btn.dataset.tab);
  });
  $('hdrSyncPill').onclick = () => Studio.switchTab('device');
  $('hdrBleLivePill').onclick = () => Studio.switchTab('device');
  const setShortcutModal = open => {
    const m = $('shortcutHelpModal');
    if (m) m.style.display = open ? 'flex' : 'none';
  };
  if ($('btnShortcutHelp')) $('btnShortcutHelp').onclick = () => setShortcutModal(true);
  if ($('btnCloseShortcutHelp')) $('btnCloseShortcutHelp').onclick = () => setShortcutModal(false);
  if ($('shortcutHelpModal')) {
    $('shortcutHelpModal').addEventListener('click', ev => {
      if (ev.target === $('shortcutHelpModal')) setShortcutModal(false);
    });
  }
  window.addEventListener('keydown', ev => {
    const m = $('shortcutHelpModal');
    if (!m) return;
    if (ev.key === 'Escape' && m.style.display === 'flex') {
      ev.preventDefault();
      setShortcutModal(false);
      return;
    }
    const tag = (document.activeElement && document.activeElement.tagName) || '';
    if (tag === 'INPUT' || tag === 'SELECT' || tag === 'TEXTAREA') return;
    if (ev.key === '?') {
      ev.preventDefault();
      setShortcutModal(m.style.display !== 'flex');
    }
  });
  $('btnGlobalImport').onclick = () => $('globalFileInput').click();
  $('globalFileInput').onchange = async ev => {
    const f = ev.target.files[0];
    if (f) await Studio.importUnifiedFile(f);
    ev.target.value = '';
  };

  let dragDepth = 0;
  window.addEventListener('dragenter', e => { e.preventDefault(); dragDepth++; $('dropOverlay').style.display = 'flex'; });
  window.addEventListener('dragover', e => e.preventDefault());
  window.addEventListener('dragleave', () => { dragDepth--; if (dragDepth <= 0) { dragDepth = 0; $('dropOverlay').style.display = 'none'; } });
  window.addEventListener('drop', async e => {
    e.preventDefault(); dragDepth = 0; $('dropOverlay').style.display = 'none';
    const f = e.dataTransfer.files[0];
    if (f) await Studio.importUnifiedFile(f);
  });

  window.addEventListener('hashchange', () => {
    const h = location.hash.replace(/^#/, '');
    if (['lab', 'device', 'coach'].includes(h) && h !== Studio.activeTab) {
      Studio.switchTab(h);
    }
  });

  // Initial route: respect #lab / #device / #coach, otherwise default to #lab
  const initHash = location.hash.replace(/^#/, '');
  Studio.switchTab(['lab', 'device', 'coach'].includes(initHash) ? initHash : 'lab');
  Studio.loadInitialReports();
})();
