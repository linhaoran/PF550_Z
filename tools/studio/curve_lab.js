/* PF550_Z Studio — Tab 1: Force Curve Lab (🔬 力曲线实验室) */
(() => {
  'use strict';
  const S = window.PFStudio;
  const $ = S.$;

  const lab = {
    selectedId: null,
    pinnedId: null,
    activeTag: '正常拉桨',
    subMode: 'residual',
    lastPlotGeo: null,
  };

  function curStrokes() {
    return (S.getDataset() || { strokes: [] }).strokes;
  }

  function getSelectedStroke() {
    const arr = curStrokes();
    return arr.find(s => s.id === lab.selectedId) || arr[arr.length - 1] || null;
  }

  function getPinnedStroke() {
    if (lab.pinnedId == null) return null;
    return curStrokes().find(s => s.id === lab.pinnedId) || null;
  }

  function unitLabel(unit) {
    return unit === 'lbf' ? 'lbf' : (unit === 'tlbf' ? '0.1 lbf' : 'raw');
  }

  function convertSeries(arr, fromKind, unit) {
    if (!arr) return null;
    return arr.map(v => {
      if (fromKind === 'raw') {
        if (unit === 'raw') return v;
        if (unit === 'tlbf') return v * S.PM5_FORCE_SCALE;
        return (v * S.PM5_FORCE_SCALE) / 10;
      }
      if (unit === 'tlbf') return v;
      if (unit === 'lbf') return v / 10;
      return v / S.PM5_FORCE_SCALE;
    });
  }

  function computeSmoothCurve(arr) {
    const algo = $('selSmoothAlgo').value;
    const strength = parseInt($('rngSmooth').value, 10) || 6;
    if (algo === 'ma') return S.smoothMovingAvg(arr, strength);
    if (algo === 'quad') return S.fitQuadratic(arr);
    return S.smoothBinomial(arr, strength);
  }

  function drawEmptyCanvas(canvas, msg) {
    const { ctx, w, h } = S.prepCanvas(canvas);
    ctx.fillStyle = '#64748b';
    ctx.font = '13px sans-serif';
    ctx.textAlign = 'center';
    ctx.fillText(msg, w / 2, h / 2);
  }

  function renderDatasetSelector() {
    const sel = $('selLabDataset');
    sel.innerHTML = S.datasets.map(ds => {
      const cnt = ds.strokes.length;
      const lbl = ds.id === 'live' ? `🟢 实时捕获缓冲 (${cnt} 桨)` : ds.label;
      return `<option value="${ds.id}" ${ds.id === S.activeDatasetId ? 'selected' : ''}>${lbl}</option>`;
    }).join('');
  }

  function renderStrokeList() {
    const arr = curStrokes();
    $('strokeCount').textContent = arr.length;
    const list = $('strokeList');
    if (!arr.length) {
      list.innerHTML = `<div class="muted" style="padding:18px 8px; text-align:center;">
        当前数据集尚无力曲线。<br><br>
        可点上方 <b>🔌 连接串口实时抓包</b>、<br>
        <b>📡 蓝牙拉取板载日志</b> 或 <b>🧪 加载样例</b>。
      </div>`;
      return;
    }
    if (!arr.some(s => s.id === lab.selectedId)) {
      lab.selectedId = arr[arr.length - 1].id;
    }
    list.innerHTML = '';
    for (let i = arr.length - 1; i >= 0; i--) {
      const st = arr[i];
      const a = st.analysis || (st.analysis = S.analyzeStroke(st));
      const div = document.createElement('div');
      div.className = 'stroke-item'
        + (st.id === lab.selectedId ? ' selected' : '')
        + (st.id === lab.pinnedId ? ' pinned' : '');
      let chipCls = 'tag-chip';
      if (a.fragAnoms > 0) chipCls += ' anom';
      else if ((st.tag || '').includes('停顿') || a.localPeaks >= 2) chipCls += ' double';
      else if ((st.tag || '').includes('平顺')) chipCls += ' smooth-tag';
      const m = st.meta || {};
      div.innerHTML = `
        <div class="row1">
          <span>#${st.id} ${st.id === lab.pinnedId ? '📌' : ''} ${st.capturedAt || ''}</span>
          <span class="${chipCls}">${st.tag || '正常拉桨'}</span>
        </div>
        <div class="row2">
          <span>${a.n}点 | 峰${Math.round(a.peak)} | RMS ${a.midRmsPct.toFixed(1)}%</span>
          <span>${m.watts ? m.watts + 'W ' : ''}${a.localPeaks}峰 ${st.pm5Pts ? '• 3D' : ''}</span>
        </div>`;
      div.onclick = () => {
        lab.selectedId = st.id;
        $('chkAutoFollow').checked = false;
        renderStrokeList();
        renderSelected();
      };
      list.appendChild(div);
    }
  }

  function buildXCoords(n, xMode, posTrace) {
    if (n <= 1) return [0];
    if (xMode === 'pct') return Array.from({ length: n }, (_, i) => (i / (n - 1)) * 100);
    if (xMode === 'pos' && posTrace && posTrace.length >= 2) {
      const maxPos = Math.max(...posTrace.map(p => p.pos), 1);
      const tMax = Math.max(posTrace[posTrace.length - 1].dt, 1);
      return Array.from({ length: n }, (_, i) => {
        const targetT = (i / (n - 1)) * tMax;
        let k = 0;
        while (k < posTrace.length - 2 && posTrace[k + 1].dt < targetT) k++;
        const p0 = posTrace[k], p1 = posTrace[k + 1];
        const frac = Math.max(0, Math.min(1, (targetT - p0.dt) / Math.max(1, p1.dt - p0.dt)));
        return ((p0.pos + frac * (p1.pos - p0.pos)) / maxPos) * 100;
      });
    }
    return Array.from({ length: n }, (_, i) => i);
  }

  function detectVisualExtrema(ys) {
    const n = ys.length;
    if (n < 7) return { globalPeakIdx: 0, peakVal: 0, peaks: [], valleys: [], anomRuns: [] };
    let globalPeakIdx = 0, peakVal = -Infinity;
    for (let i = 0; i < n; i++) if (ys[i] > peakVal) { peakVal = ys[i]; globalPeakIdx = i; }
    const lo = Math.max(1, Math.floor(n * 0.12));
    const hi = Math.min(n - 2, Math.ceil(n * 0.88));
    const minProm = Math.max(peakVal * 0.01, 0.8);

    const rawExt = [];
    let i = lo;
    while (i <= hi) {
      let j = i;
      while (j + 1 <= hi && Math.abs(ys[j + 1] - ys[i]) < 1e-6) j++;
      const midIdx = Math.floor((i + j) / 2);
      if (ys[i] > ys[i - 1] && ys[i] > ys[j + 1] && ys[i] >= peakVal * 0.25) {
        rawExt.push({ type: 'peak', idx: midIdx, val: ys[midIdx] });
      } else if (ys[i] < ys[i - 1] && ys[i] < ys[j + 1] && ys[i] >= peakVal * 0.2) {
        rawExt.push({ type: 'valley', idx: midIdx, val: ys[midIdx] });
      }
      i = j + 1;
    }

    const peaks = [], valleys = [];
    for (const e of rawExt) {
      if (e.type === 'valley') {
        let lPeak = e.val, rPeak = e.val;
        for (let p = e.idx - 1; p >= lo - 1; p--) {
          if (ys[p] > lPeak) lPeak = ys[p];
          if (p < e.idx - 1 && ys[p] < ys[p + 1] && lPeak > e.val + minProm) break;
        }
        for (let p = e.idx + 1; p <= hi + 1; p++) {
          if (ys[p] > rPeak) rPeak = ys[p];
          if (p > e.idx + 1 && ys[p] < ys[p - 1] && rPeak > e.val + minProm) break;
        }
        const depth = Math.min(lPeak, rPeak) - e.val;
        if (depth >= minProm) valleys.push({ idx: e.idx, val: e.val, depth, depthPct: peakVal > 0 ? (depth / peakVal) * 100 : 0 });
      } else {
        const isGlobal = Math.abs(e.idx - globalPeakIdx) <= 2 || e.val >= peakVal * 0.998;
        let lMin = e.val, rMin = e.val;
        for (let p = e.idx - 1; p >= lo - 1; p--) { if (ys[p] < lMin) lMin = ys[p]; if (p < e.idx - 1 && ys[p] > ys[p + 1]) break; }
        for (let p = e.idx + 1; p <= hi + 1; p++) { if (ys[p] < rMin) rMin = ys[p]; if (p > e.idx + 1 && ys[p] > ys[p - 1]) break; }
        if (isGlobal || (e.val - Math.max(lMin, rMin)) >= minProm) peaks.push({ idx: e.idx, val: e.val, isGlobal });
      }
    }
    if (!peaks.some(p => p.isGlobal)) peaks.push({ idx: globalPeakIdx, val: peakVal, isGlobal: true });
    peaks.sort((a, b) => a.idx - b.idx);

    const eps = Math.max(peakVal * 0.002, 0.25);
    const anomRuns = [];
    let runStart = -1;
    for (let k = lo; k < hi; k++) {
      const dv = ys[k + 1] - ys[k];
      const isAnom = (k < globalPeakIdx && dv < -eps) || (k >= globalPeakIdx && dv > eps);
      if (isAnom) { if (runStart < 0) runStart = k; }
      else if (runStart >= 0) {
        if (Math.abs(ys[k] - ys[runStart]) >= minProm * 0.7 || (k - runStart) >= 2) anomRuns.push({ start: runStart, end: k });
        runStart = -1;
      }
    }
    if (runStart >= 0 && (Math.abs(ys[hi] - ys[runStart]) >= minProm * 0.7 || (hi - runStart) >= 2)) {
      anomRuns.push({ start: runStart, end: hi });
    }
    return { globalPeakIdx, peakVal, peaks, valleys, anomRuns };
  }

  function applyMainCanvasAspect() {
    const aspect = $('selAspect').value;
    const stage = $('mainCanvasStage');
    const wrap = $('mainCanvasWrap');
    wrap.classList.remove('aspect-ergdata', 'aspect-tall');
    if (aspect === 'ergdata') { wrap.classList.add('aspect-ergdata'); stage.classList.add('framed'); }
    else if (aspect === 'tall') { wrap.classList.add('aspect-tall'); stage.classList.add('framed'); }
    else stage.classList.remove('framed');
  }

  function drawMainChart(st) {
    applyMainCanvasAspect();
    const canvas = $('mainCanvas');
    const { ctx, w, h } = S.prepCanvas(canvas);
    const pad = { l: 54, r: 28, t: 22, b: 34 };
    const pw = w - pad.l - pad.r;
    const ph = h - pad.t - pad.b;

    const unit = $('selUnit').value;
    const xMode = $('selXAxis').value;
    const yZoom = $('selYZoom').value;

    const rawY = st.rawPts ? convertSeries(st.rawPts, 'raw', unit) : null;
    const pm5Src = st.pm5Pts ? st.pm5Pts : (st.rawPts ? S.simulatePm5Firmware(st.rawPts) : null);
    const pm5Y = pm5Src ? convertSeries(pm5Src, 'tlbf', unit) : null;
    const baseY = rawY || pm5Y;
    if (!baseY || baseY.length < 2) return;

    const smoothY = computeSmoothCurve(baseY);
    const ghostSt = getPinnedStroke();
    const ghostRaw = (ghostSt && ghostSt.id !== st.id)
      ? convertSeries(ghostSt.rawPts || ghostSt.pm5Pts, ghostSt.rawPts ? 'raw' : 'tlbf', unit)
      : null;

    const xVals = buildXCoords(baseY.length, xMode, st.posTrace);
    const xMin = Math.min(...xVals);
    const xMax = Math.max(...xVals, xMin + 1);

    const showIdeal = $('chkShowIdeal') && $('chkShowIdeal').checked;
    const idealPreset = $('selIdealPreset') ? $('selIdealPreset').value : 'haystack';
    const idealScale = $('selIdealScale') ? $('selIdealScale').value : 'peak';
    const idealInfo = S.computeIdealBenchmark(xVals, baseY, idealPreset, idealScale);
    const idealY = idealInfo ? idealInfo.ys : null;

    let maxAll = 10;
    for (const ser of [rawY, pm5Y, smoothY, ghostRaw, showIdeal ? idealY : null]) {
      if (!ser) continue;
      for (const v of ser) if (v > maxAll) maxAll = v;
    }
    const basePeak = Math.max(...baseY, 10);

    let yMin = 0, yMax = maxAll * 1.12;
    if (yZoom === 'top50') { yMin = basePeak * 0.50; yMax = Math.max(maxAll, basePeak) * 1.06; }
    else if (yZoom === 'top70') { yMin = basePeak * 0.70; yMax = Math.max(maxAll, basePeak) * 1.045; }
    else if (yZoom === 'autoMid') {
      const mLo = Math.floor(baseY.length * 0.2), mHi = Math.max(mLo + 1, Math.ceil(baseY.length * 0.8));
      let midMin = Infinity;
      for (let i = mLo; i <= Math.min(mHi, baseY.length - 1); i++) if (baseY[i] < midMin) midMin = baseY[i];
      if (!Number.isFinite(midMin)) midMin = 0;
      const span = Math.max(basePeak - midMin, basePeak * 0.12);
      yMin = Math.max(0, midMin - span * 0.18);
      yMax = Math.max(maxAll, basePeak) + span * 0.16;
    }
    if (yMax - yMin < 1) yMax = yMin + 1;

    const sx = x => pad.l + ((x - xMin) / (xMax - xMin)) * pw;
    const sy = y => pad.t + ph - ((y - yMin) / (yMax - yMin)) * ph;

    ctx.strokeStyle = '#1b2434';
    ctx.lineWidth = 1;
    ctx.fillStyle = '#64748b';
    ctx.font = '11px ui-monospace, monospace';
    for (let g = 0; g <= 5; g++) {
      const y = pad.t + (ph * g) / 5;
      ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(w - pad.r, y); ctx.stroke();
      const val = yMin + (yMax - yMin) * (1 - g / 5);
      ctx.textAlign = 'right';
      ctx.fillText(val.toFixed(unit === 'lbf' ? 1 : 0), pad.l - 7, y + 4);
    }
    const xSteps = pw >= 620 ? 10 : 5;
    for (let g = 0; g <= xSteps; g++) {
      const frac = g / xSteps;
      const x = pad.l + pw * frac;
      ctx.strokeStyle = (xSteps === 10 && g % 2 === 1) ? '#141c29' : '#1b2434';
      ctx.beginPath(); ctx.moveTo(x, pad.t); ctx.lineTo(x, pad.t + ph); ctx.stroke();
      const xv = xMin + (xMax - xMin) * frac;
      const pct = Math.round(frac * 100);
      ctx.fillStyle = '#64748b';
      ctx.textAlign = g === 0 ? 'left' : (g === xSteps ? 'right' : 'center');
      const lbl = xMode === 'index' ? `${Math.round(xv)} (${pct}%)` : `${pct}%`;
      ctx.fillText(lbl, x, h - 10);
    }

    ctx.fillStyle = 'rgba(251,191,36,0.035)';
    ctx.fillRect(pad.l + pw * 0.2, pad.t, pw * 0.6, ph);

    const drawLine = (ys, xs, color, width, dash = []) => {
      if (!ys || ys.length < 2) return;
      ctx.save();
      ctx.strokeStyle = color;
      ctx.lineWidth = width;
      ctx.setLineDash(dash);
      ctx.beginPath();
      for (let i = 0; i < ys.length; i++) {
        const px = sx(xs[Math.min(i, xs.length - 1)]), py = sy(ys[i]);
        if (i === 0) ctx.moveTo(px, py); else ctx.lineTo(px, py);
      }
      ctx.stroke();
      ctx.restore();
    };

    const ext = $('chkShowAnoms').checked ? detectVisualExtrema(baseY) : null;

    ctx.save();
    ctx.beginPath();
    ctx.rect(pad.l, pad.t, pw, ph);
    ctx.clip();

    if (ext && ext.anomRuns.length) {
      ctx.fillStyle = 'rgba(250, 204, 21, 0.11)';
      for (const r of ext.anomRuns) ctx.fillRect(sx(xVals[r.start]), pad.t, Math.max(4, sx(xVals[r.end]) - sx(xVals[r.start])), ph);
    }

    if ($('chkShowDiffBand').checked && baseY.length === smoothY.length) {
      const fillQuad = (ax, ay0, ay1, bx, by0, by1, isPos) => {
        ctx.fillStyle = isPos ? 'rgba(255, 92, 114, 0.22)' : 'rgba(56, 189, 248, 0.30)';
        ctx.beginPath();
        ctx.moveTo(ax, ay0); ctx.lineTo(bx, by0); ctx.lineTo(bx, by1); ctx.lineTo(ax, ay1);
        ctx.closePath(); ctx.fill();
      };
      for (let i = 0; i < baseY.length - 1; i++) {
        const x0 = sx(xVals[i]), x1 = sx(xVals[i + 1]);
        const b0 = sy(baseY[i]), b1 = sy(baseY[i + 1]);
        const s0 = sy(smoothY[i]), s1 = sy(smoothY[i + 1]);
        const d0 = baseY[i] - smoothY[i], d1 = baseY[i + 1] - smoothY[i + 1];
        if ((d0 >= 0 && d1 >= 0) || (d0 <= 0 && d1 <= 0)) fillQuad(x0, b0, s0, x1, b1, s1, (d0 + d1) >= 0);
        else {
          const t = d0 / (d0 - d1);
          const xc = x0 + (x1 - x0) * t, yc = b0 + (b1 - b0) * t;
          fillQuad(x0, b0, s0, xc, yc, yc, d0 >= 0);
          fillQuad(xc, yc, yc, x1, b1, s1, d1 >= 0);
        }
      }
    }

    if (ghostRaw && ghostRaw.length >= 2) {
      const gx = ghostRaw.map((_, i) => xMin + (i / (ghostRaw.length - 1)) * (xMax - xMin));
      drawLine(ghostRaw, gx, '#a78bfa', 1.6, [5, 4]);
    }
    if (showIdeal && idealY && idealY.length >= 2) {
      // Subtle ±5% ideal tolerance corridor behind benchmark line
      const bandHalf = idealInfo.idealPeak * 0.05;
      ctx.save();
      ctx.fillStyle = 'rgba(251, 146, 60, 0.11)';
      ctx.beginPath();
      for (let i = 0; i < idealY.length; i++) {
        const px = sx(xVals[i]), py = sy(idealY[i] + bandHalf);
        if (i === 0) ctx.moveTo(px, py); else ctx.lineTo(px, py);
      }
      for (let i = idealY.length - 1; i >= 0; i--) {
        ctx.lineTo(sx(xVals[i]), sy(Math.max(0, idealY[i] - bandHalf)));
      }
      ctx.closePath();
      ctx.fill();

      // Subtle vertical peak-position guide + hollow peak marker
      const pkX = sx(xVals[idealInfo.idealPeakIdx]);
      const pkY = sy(idealInfo.idealPeak);
      ctx.strokeStyle = 'rgba(251, 146, 60, 0.32)';
      ctx.lineWidth = 1;
      ctx.setLineDash([3, 3]);
      ctx.beginPath();
      ctx.moveTo(pkX, pkY);
      ctx.lineTo(pkX, pad.t + ph);
      ctx.stroke();
      ctx.restore();

      drawLine(idealY, xVals, '#fb923c', 2.4, [8, 4, 2, 4]);

      ctx.save();
      ctx.fillStyle = '#090e16';
      ctx.strokeStyle = '#fb923c';
      ctx.lineWidth = 2;
      ctx.beginPath();
      ctx.arc(pkX, pkY, 4.2, 0, Math.PI * 2);
      ctx.fill();
      ctx.stroke();
      ctx.restore();
    }
    if ($('chkShowSmooth').checked) drawLine(smoothY, xVals, '#34d399', 2.0, [6, 3]);
    if ($('chkShowPm5').checked && pm5Y) {
      const px = pm5Y.length === xVals.length ? xVals : pm5Y.map((_, i) => xMin + (i / Math.max(1, pm5Y.length - 1)) * (xMax - xMin));
      drawLine(pm5Y, px, '#38bdf8', 2.2, st.pm5Pts ? [] : [3, 2]);
    }

    if (ext && ext.anomRuns.length) {
      ctx.save();
      ctx.strokeStyle = 'rgba(250, 204, 21, 0.9)';
      ctx.lineWidth = 5.2;
      ctx.lineCap = 'round';
      ctx.lineJoin = 'round';
      for (const r of ext.anomRuns) {
        ctx.beginPath();
        for (let k = r.start; k <= r.end; k++) {
          const px = sx(xVals[k]), py = sy(baseY[k]);
          if (k === r.start) ctx.moveTo(px, py); else ctx.lineTo(px, py);
        }
        ctx.stroke();
      }
      ctx.restore();
    }

    if ($('chkShowRaw').checked && rawY) {
      drawLine(rawY, xVals, '#ff5c72', 2.2);
      if ($('chkShowDots').checked) {
        ctx.fillStyle = '#ff5c72';
        for (let i = 0; i < rawY.length; i++) {
          ctx.beginPath(); ctx.arc(sx(xVals[i]), sy(rawY[i]), 3.0, 0, Math.PI * 2); ctx.fill();
        }
      }
    }

    if (ext) {
      const fmtVal = v => v.toFixed(unit === 'lbf' ? 1 : 0);
      const drawPill = (x, y, text, fg, bg, border) => {
        ctx.save();
        ctx.font = 'bold 10.5px ui-monospace, monospace';
        const bw = ctx.measureText(text).width + 10, bh = 16;
        const bx = Math.max(pad.l + 3, Math.min(w - pad.r - bw - 3, x - bw / 2));
        const by = Math.max(pad.t + 16, Math.min(pad.t + ph - bh - 3, y - bh / 2));
        ctx.fillStyle = bg; ctx.strokeStyle = border; ctx.lineWidth = 1;
        ctx.beginPath(); ctx.roundRect(bx, by, bw, bh, 4); ctx.fill(); ctx.stroke();
        ctx.fillStyle = fg; ctx.textAlign = 'center'; ctx.textBaseline = 'middle';
        ctx.fillText(text, bx + bw / 2, by + bh / 2 + 0.5);
        ctx.restore();
      };
      let lastPx = -999;
      for (const pk of ext.peaks) {
        const px = sx(xVals[pk.idx]), py = sy(pk.val);
        if (py < pad.t - 6 || py > pad.t + ph + 6) continue;
        ctx.fillStyle = pk.isGlobal ? '#fbbf24' : '#fde047';
        ctx.beginPath(); ctx.moveTo(px, py - 11); ctx.lineTo(px - 5, py - 3); ctx.lineTo(px + 5, py - 3); ctx.closePath(); ctx.fill();
        drawPill(px, py - 21 + ((px - lastPx < 64) ? -18 : 0), `▲${fmtVal(pk.val)}`, '#fef08a', 'rgba(15,23,42,0.88)', 'rgba(251,191,36,0.7)');
        lastPx = px;
      }
      let lastVx = -999;
      for (const vl of ext.valleys) {
        const px = sx(xVals[vl.idx]), py = sy(vl.val);
        if (py < pad.t - 6 || py > pad.t + ph + 6) continue;
        ctx.fillStyle = '#fb7185';
        ctx.beginPath(); ctx.moveTo(px, py + 11); ctx.lineTo(px - 5, py + 3); ctx.lineTo(px + 5, py + 3); ctx.closePath(); ctx.fill();
        drawPill(px, py + 22 + ((px - lastVx < 88) ? 18 : 0), `▼-${fmtVal(vl.depth)}(-${vl.depthPct.toFixed(1)}%)`, '#fda4af', 'rgba(30,10,18,0.9)', 'rgba(248,113,113,0.8)');
        lastVx = px;
      }
    }

    ctx.restore();

    ctx.fillStyle = '#94a3b8';
    ctx.font = '11px sans-serif';
    ctx.textAlign = 'left';
    const xTitle = xMode === 'pos'
      ? (st.posTrace && st.posTrace.length >= 2 ? '横轴: 手柄行程归一化 (%)' : '横轴: 无 FEC2 位移数据，已回退点序')
      : (xMode === 'pct' ? '横轴: 拉桨进度 (%)' : `横轴: 采样点序号 (0..${baseY.length - 1})`);
    const zoomTag = yZoom === 'full' ? '' : `  |  纵轴已放大 (${Math.round(yMin)}~${Math.round(yMax)})`;
    const dipTag = (ext && ext.valleys.length) ? `  |  检测到 ${ext.valleys.length} 处凹陷` : '';
    const idealTag = (showIdeal && idealInfo) ? `  |  ${idealInfo.preset.shortName} 贴合 ${idealInfo.fitPct}%` : '';
    ctx.fillText(`${xTitle}  |  纵轴: ${unitLabel(unit)}${zoomTag}${dipTag}${idealTag}`, pad.l + 4, pad.t + 12);

    lab.lastPlotGeo = { pad, pw, ph, xMin, xMax, yMin, yMax, xVals, rawY, pm5Y, smoothY, idealY: showIdeal ? idealY : null, unit, xMode };
  }

  function drawSubChart(st) {
    const canvas = $('subCanvas');
    const { ctx, w, h } = S.prepCanvas(canvas);
    const pad = { l: 54, r: 20, t: 16, b: 24 };
    const pw = w - pad.l - pad.r, ph = h - pad.t - pad.b;
    const unit = $('selUnit').value;
    const baseY = st.rawPts ? convertSeries(st.rawPts, 'raw', unit) : (st.pm5Pts ? convertSeries(st.pm5Pts, 'tlbf', unit) : null);
    if (!baseY || baseY.length < 3) return;

    if (lab.subMode === 'pos') {
      const tr = st.posTrace || [];
      if (tr.length < 2) {
        $('subSummary').textContent = '本桨未捕获到 FEC2 40xx 手柄位移数据';
        drawEmptyCanvas(canvas, '本桨无 FEC2 40xx 位移轨迹（串口模式与 BLE PF-R550 实时模式会自动录制）');
        return;
      }
      const tMax = Math.max(tr[tr.length - 1].dt, 1);
      const pMax = Math.max(...tr.map(p => p.pos), 10) * 1.1;
      $('subSummary').textContent = `${tr.length} 个位移点 | 最大行程 raw=${Math.max(...tr.map(p => p.pos))} | 时长 ${tMax}ms`;
      ctx.strokeStyle = '#1b2434';
      for (let g = 0; g <= 3; g++) { const y = pad.t + (ph * g) / 3; ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(w - pad.r, y); ctx.stroke(); }
      ctx.strokeStyle = '#fbbf24'; ctx.lineWidth = 2; ctx.beginPath();
      tr.forEach((p, i) => {
        const x = pad.l + (p.dt / tMax) * pw, y = pad.t + ph - (p.pos / pMax) * ph;
        if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
      });
      ctx.stroke();
      return;
    }

    const smoothY = computeSmoothCurve(baseY);
    const xMode = $('selXAxis').value;
    const xVals = buildXCoords(baseY.length, xMode, st.posTrace);
    const idealPreset = $('selIdealPreset') ? $('selIdealPreset').value : 'haystack';
    const idealScale = $('selIdealScale') ? $('selIdealScale').value : 'peak';
    const idealInfo = lab.subMode === 'idealDiff'
      ? S.computeIdealBenchmark(xVals, baseY, idealPreset, idealScale)
      : null;
    const series = lab.subMode === 'residual'
      ? baseY.map((v, i) => v - smoothY[i])
      : (lab.subMode === 'idealDiff' && idealInfo
        ? baseY.map((v, i) => v - idealInfo.ys[i])
        : baseY.map((v, i) => i === 0 ? 0 : v - baseY[i - 1]));
    const maxAbs = Math.max(...series.map(Math.abs), 1) * 1.15;
    const midY = pad.t + ph / 2;

    if (lab.subMode === 'idealDiff' && idealInfo) {
      const fmtS = v => `${v >= 0 ? '+' : ''}${v.toFixed(1)}%`;
      $('subSummary').textContent = `相对「${idealInfo.preset.name}」| 抓水 ${fmtS(idealInfo.catchDeltaPct)} • 中段 ${fmtS(idealInfo.midDeltaPct)} • 收桨 ${fmtS(idealInfo.finishDeltaPct)} | 贴合 ${idealInfo.fitPct}%`;
    } else {
      $('subSummary').textContent = lab.subMode === 'residual'
        ? `最大残差 ±${Math.max(...series.map(Math.abs)).toFixed(1)} ${unitLabel(unit)}`
        : `最大单步跳变 ±${Math.max(...series.map(Math.abs)).toFixed(1)} ${unitLabel(unit)}/点`;
    }

    const xSteps = pw >= 620 ? 10 : 5;
    for (let g = 0; g <= xSteps; g++) {
      const frac = g / xSteps;
      const x = pad.l + pw * frac;
      ctx.strokeStyle = (xSteps === 10 && g % 2 === 1) ? '#141c29' : '#1b2434';
      ctx.lineWidth = 1;
      ctx.beginPath(); ctx.moveTo(x, pad.t); ctx.lineTo(x, pad.t + ph); ctx.stroke();
      ctx.fillStyle = '#64748b';
      ctx.font = '10px ui-monospace, monospace';
      ctx.textAlign = g === 0 ? 'left' : (g === xSteps ? 'right' : 'center');
      ctx.fillText(`${Math.round(frac * 100)}%`, x, h - 7);
    }

    ctx.strokeStyle = '#334155'; ctx.lineWidth = 1;
    ctx.beginPath(); ctx.moveTo(pad.l, midY); ctx.lineTo(w - pad.r, midY); ctx.stroke();
    ctx.fillStyle = '#64748b'; ctx.font = '10.5px ui-monospace, monospace'; ctx.textAlign = 'right';
    ctx.fillText(`+${maxAbs.toFixed(0)}`, pad.l - 6, pad.t + 8);
    ctx.fillText('0', pad.l - 6, midY + 4);
    ctx.fillText(`-${maxAbs.toFixed(0)}`, pad.l - 6, pad.t + ph);

    const n = series.length;
    for (let i = 0; i < n; i++) {
      const x = pad.l + (i / (n - 1)) * pw, y = midY - (series[i] / maxAbs) * (ph / 2);
      ctx.strokeStyle = series[i] >= 0 ? 'rgba(255,92,114,0.45)' : 'rgba(56,189,248,0.45)';
      ctx.lineWidth = Math.max(2, Math.min(6, pw / n * 0.45));
      ctx.beginPath(); ctx.moveTo(x, midY); ctx.lineTo(x, y); ctx.stroke();
    }
    ctx.strokeStyle = '#e2e8f0'; ctx.lineWidth = 1.5; ctx.beginPath();
    for (let i = 0; i < n; i++) {
      const x = pad.l + (i / (n - 1)) * pw, y = midY - (series[i] / maxAbs) * (ph / 2);
      if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
    }
    ctx.stroke();
  }

  function renderSelected() {
    if (S.activeTab !== 'lab') return;
    const st = getSelectedStroke();
    if (!st) {
      $('chartHeader').textContent = '力曲线对比视图 — 未选择桨次';
      $('chartSourceBadge').textContent = '等待数据';
      $('chartSourceBadge').className = 'badge';
      drawEmptyCanvas($('mainCanvas'), '点击上方「🔌 连接串口实时抓包」、「📡 蓝牙拉取板载日志」或「🧪 加载样例」');
      drawEmptyCanvas($('subCanvas'), '辅助诊断视图');
      $('fragTableBody').innerHTML = `<tr><td colspan="8" class="muted" style="text-align:center; padding:14px;">无分片记录</td></tr>`;
      return;
    }

    const a = st.analysis || (st.analysis = S.analyzeStroke(st));
    $('chartHeader').textContent = `桨次 #${st.id} [${st.tag || '正常拉桨'}] — ${st.capturedAt || ''}`;
    $('chartSourceBadge').textContent = st.pm5Pts ? `${st.source} + ${st.pm5Source || '0x003D'}` : `${st.source || '离线记录'} (PM5本地仿真)`;
    $('chartSourceBadge').className = 'badge ' + (a.verdictLevel === 'err' ? 'err' : (a.verdictLevel === 'warn' ? 'warn' : 'ok'));
    $('selCurTag').value = st.tag || '正常拉桨';

    const u = $('selUnit').value;
    const peakU = convertSeries([a.peak], 'raw', u)[0];
    const avgU = convertSeries([a.avg], 'raw', u)[0];
    const uStr = unitLabel(u);
    const pm5PtsCnt = st.pm5Pts ? st.pm5Pts.length : (st.rawPts ? Math.min(st.rawPts.length, S.PM5_MAX_PTS) : 0);
    const diffStr = a.pm5MaxDiff === null ? '本地仿真' : (a.pm5MaxDiff === 0 ? '0 (完全一致)' : `±${a.pm5MaxDiff}`);
    const m = st.meta || {};

    const baseForIdeal = st.rawPts ? convertSeries(st.rawPts, 'raw', u) : (st.pm5Pts ? convertSeries(st.pm5Pts, 'tlbf', u) : null);
    const xForIdeal = baseForIdeal ? buildXCoords(baseForIdeal.length, $('selXAxis').value, st.posTrace) : null;
    const bm = baseForIdeal
      ? S.computeIdealBenchmark(xForIdeal, baseForIdeal, $('selIdealPreset').value, $('selIdealScale').value)
      : null;
    const bmColor = !bm ? 'var(--text)' : (bm.fitPct >= 82 ? 'var(--smooth)' : (bm.fitPct >= 68 ? 'var(--ideal)' : 'var(--coral)'));
    const shiftText = !bm ? '—'
      : (Math.abs(bm.peakShiftPct) <= 4 ? '峰值位标准' : (bm.peakShiftPct < 0 ? `偏早 ${Math.abs(bm.peakShiftPct).toFixed(0)}%` : `偏晚 ${bm.peakShiftPct.toFixed(0)}%`));

    $('metricsGrid').innerHTML = `
      <div class="metric"><div class="k">采样点数 / 分片</div><div class="v">${a.n} / ${(st.frags || []).length}片</div><div class="s">PM5 ${pm5PtsCnt}点 • 时长 ${st.driveMs || st.pm5DriveMs || '—'}ms</div></div>
      <div class="metric"><div class="k">峰值 / 平均力</div><div class="v">${peakU.toFixed(u === 'lbf' ? 1 : 0)} / ${avgU.toFixed(u === 'lbf' ? 1 : 0)} <span style="font-size:11px;font-weight:400">${uStr}</span></div><div class="s">峰均比 ${a.ratio.toFixed(2)}</div></div>
      <div class="metric"><div class="k">中段波动 RMS</div><div class="v" style="color:${a.midRmsPct >= 2.2 ? 'var(--warn)' : 'var(--smooth)'}">${a.midRmsPct.toFixed(2)}%</div><div class="s">20%~80% 相对强平滑</div></div>
      <div class="metric"><div class="k">主峰数 / 方向反转</div><div class="v" style="color:${a.localPeaks >= 2 ? 'var(--warn)' : 'var(--text)'}">${a.localPeaks} 峰 / ${a.midFlips} 次</div><div class="s">局部极大值 / 中段震荡</div></div>
      <div class="metric"><div class="k">原始↔PM5 一致性</div><div class="v" style="color:${a.pm5MaxDiff > 2 ? 'var(--err)' : 'var(--ok)'}">${diffStr}</div><div class="s">${st.pm5Pts ? '实测 0x003D 核验' : '离线/未连 ErgData 仿真'}</div></div>
      <div class="metric"><div class="k">理想基准贴合度</div><div class="v" style="color:${bmColor}">${bm ? bm.fitPct + '%' : '—'} <span style="font-size:11px;font-weight:400">${bm ? 'nRMSE ' + bm.nRmsePct.toFixed(1) + '%' : ''}</span></div><div class="s">${bm ? `峰位 ${bm.actualPeakPosPct.toFixed(0)}% vs 理想 ${bm.idealPeakPosPct.toFixed(0)}% (${shiftText})` : '相对理想曲线'}</div></div>
      <div class="metric"><div class="k">拉桨遥测</div><div class="v">${m.spm || '—'} <span style="font-size:11px;font-weight:400">spm</span> / ${m.watts || '—'} <span style="font-size:11px;font-weight:400">W</span></div><div class="s">阻力 ${m.drag || '—'} • ${m.meters || 0}m${m.hr ? ' • HR ' + m.hr : ''}</div></div>`;

    const vb = $('verdictBox');
    vb.className = 'verdict-box ' + a.verdictLevel;
    vb.textContent = a.verdict;

    const frags = st.frags || [];
    const fab = $('fragAuditBadge');
    const tbody = $('fragTableBody');
    if (!frags.length) {
      fab.textContent = st.pm5Gap ? `板载统计 gap=${st.pm5Gap} / interp=${st.pm5Interp || 0}` : '离线/紧凑曲线';
      fab.className = 'badge ' + (st.pm5Gap ? 'warn' : '');
      tbody.innerHTML = `<tr><td colspan="8" class="muted" style="text-align:center; padding:14px;">本桨来源于板载黑匣子 / 离线导入或仅 PM5 曲线，无逐片 0x0140 串口抓包明细</td></tr>`;
    } else {
      fab.textContent = a.fragAnoms === 0 ? `正常 (${frags.length}片)` : `异常 ${a.fragAnoms} 处`;
      fab.className = 'badge ' + (a.fragAnoms === 0 ? 'ok' : 'err');
      tbody.innerHTML = frags.map((f, i) => `
        <tr>
          <td>${i + 1}</td><td>${f.dt}</td><td>${f.off}</td><td>${f.blen}</td><td>${f.npts}</td>
          <td>${f.pos != null ? f.pos : '—'}</td><td>${f.first} → ${f.last}</td>
          <td style="color:${f.status === 'OK' ? 'var(--ok)' : 'var(--err)'}; font-weight:600">${f.status}</td>
        </tr>`).join('');
    }

    drawMainChart(st);
    drawSubChart(st);
  }

  function renderDatasetStats() {
    const el = $('labDatasetStats');
    if (!el) return;
    const arr = curStrokes();
    if (!arr.length) {
      el.classList.add('hidden');
      el.innerHTML = '';
      return;
    }
    let peakSum = 0, wSum = 0, wCnt = 0, smoothCnt = 0, dipCnt = 0, rmsSum = 0;
    for (const s of arr) {
      const a = s.analysis || (s.analysis = S.analyzeStroke(s));
      peakSum += a.peak || 0;
      rmsSum += a.midRmsPct || 0;
      if ((a.localPeaks || 1) <= 1) smoothCnt++;
      else dipCnt++;
      const w = s.meta && s.meta.watts;
      if (w > 0) { wSum += w; wCnt++; }
    }
    const n = arr.length;
    const smoothPct = ((smoothCnt / n) * 100).toFixed(1);
    const avgPeak = Math.round(peakSum / n);
    const avgRms = (rmsSum / n).toFixed(1);
    const avgW = wCnt ? Math.round(wSum / wCnt) : null;
    const parts = [
      `<span class="pill info">总计 <b>${n}</b> 桨</span>`,
      `<span class="pill">均峰 <b>${avgPeak}</b></span>`,
      avgW !== null ? `<span class="pill">均功 <b>${avgW} W</b></span>` : '',
      `<span class="pill ${Number(smoothPct) >= 75 ? 'ok' : 'warn'}">单峰光滑 <b>${smoothPct}%</b></span>`,
      `<span class="pill ${dipCnt > 0 ? 'warn' : 'ok'}">多峰/凹陷 <b>${dipCnt}</b> 桨</span>`,
      `<span class="pill">均中段 RMS <b>${avgRms}%</b></span>`,
    ].filter(Boolean);
    el.innerHTML = `<span class="muted" style="font-weight:700;">数据集速览：</span>` + parts.join('');
    el.classList.remove('hidden');
  }

  function renderAllLab() {
    renderDatasetSelector();
    renderDatasetStats();
    renderStrokeList();
    renderSelected();
  }

  // --- Live Stroke Ingestion API (used by device_sync.js) ---
  function addLiveStroke(st) {
    const liveDs = S.getDataset('live');
    const nextId = liveDs.strokes.length ? (Math.max(...liveDs.strokes.map(x => x.id)) + 1) : 1;
    st.id = nextId;
    st.tag = st.tag || lab.activeTag;
    st.capturedAt = st.capturedAt || new Date().toLocaleTimeString('zh-CN', { hour12: false });
    st.analysis = S.analyzeStroke(st);
    liveDs.strokes.push(st);
    if (liveDs.strokes.length > 600) liveDs.strokes.shift();

    if (S.activeDatasetId === 'live') {
      if ($('chkAutoFollow').checked || lab.selectedId == null) lab.selectedId = st.id;
      renderAllLab();
    } else {
      renderDatasetSelector();
    }
    return st;
  }

  function loadDemoStrokes() {
    S.activeDatasetId = 'live';
    const mk = (tag, fn, spm, watts) => {
      const N = 36, rawPts = [], posTrace = [];
      for (let i = 0; i < N; i++) {
        const x = i / (N - 1);
        rawPts.push(Math.max(1, Math.round(fn(x))));
        posTrace.push({ dt: i * 25, pos: Math.round(680 * (0.5 - 0.5 * Math.cos(Math.PI * x))) });
      }
      const pm5Pts = S.simulatePm5Firmware(rawPts);
      const frags = [];
      for (let off = 0; off < N * 2; off += 16) {
        const sl = rawPts.slice(off / 2, off / 2 + 8);
        frags.push({ dt: off === 0 ? 0 : 180, off, foff: off, blen: sl.length * 2, npts: sl.length, pos: posTrace[Math.min(N - 1, off / 2)].pos, first: sl[0], last: sl[sl.length - 1], status: 'OK' });
      }
      addLiveStroke({
        source: '内置样例 (模拟串口双轨)', tag, wallMs: Date.now(), driveMs: 880,
        rawPts, pm5Pts, pm5Source: '样例实发 0x003D', frags, posTrace,
        meta: { spm, watts, drag: 120, meters: 120 + S.getDataset('live').strokes.length * 10 }
      });
    };
    mk('刻意平顺', x => 320 * Math.sin(Math.PI * x) ** 1.15, 22, 185);
    mk('正常拉桨', x => 330 * Math.sin(Math.PI * x) ** 1.1 + 26 * Math.sin(10 * Math.PI * x) * Math.sin(Math.PI * x), 24, 195);
    mk('刻意两段停顿', x => Math.max(15, 310 * Math.sin(Math.PI * x) - 115 * Math.exp(-(((x - 0.52) / 0.11) ** 2))), 20, 162);
    S.showToast('已加载 3 条对照样例曲线');
  }

  function exportActiveJson() {
    const ds = S.getDataset();
    if (!ds || !ds.strokes.length) return alert('当前数据集没有可导出的力曲线。');
    const payload = ds.rawExport || { exportedAt: new Date().toISOString(), tool: 'PF550_Z Studio', strokes: ds.strokes };
    S.downloadBlob(new Blob([JSON.stringify(payload, null, 2)], { type: 'application/json' }), `pf550_curves_${S.tsStamp()}.json`);
    S.showToast('已导出 JSON，可放入 Google Drive 中转目录供 AI 分析');
  }

  function exportActiveCsv() {
    const arr = curStrokes();
    if (!arr.length) return alert('当前数据集没有可导出的数据。');
    const rows = ['stroke_id,time,tag,source,spm,watts,drag,hr,n_pts,peak_raw,mid_rms_pct,peaks,flips,raw_pts,pm5_tlbf_pts'];
    for (const st of arr) {
      const a = st.analysis || S.analyzeStroke(st), m = st.meta || {};
      rows.push([
        st.id, st.capturedAt || '', `"${st.tag || ''}"`, `"${st.source || ''}"`,
        m.spm || 0, m.watts || 0, m.drag || 0, m.hr || 0, a.n, Math.round(a.peak),
        a.midRmsPct.toFixed(2), a.localPeaks, a.midFlips,
        `"${(st.rawPts || []).join(' ')}"`, `"${(st.pm5Pts || []).join(' ')}"`
      ].join(','));
    }
    S.downloadBlob(new Blob(['\uFEFF' + rows.join('\n')], { type: 'text/csv;charset=utf-8' }), `pf550_curves_${S.tsStamp()}.csv`);
  }

  // --- Hover Crosshair ---
  $('mainCanvas').addEventListener('mousemove', ev => {
    const g = lab.lastPlotGeo;
    const tip = $('hoverTip');
    if (!g || !g.xVals.length) { tip.style.display = 'none'; return; }
    const rect = ev.target.getBoundingClientRect();
    const mx = ev.clientX - rect.left, my = ev.clientY - rect.top;
    if (mx < g.pad.l || mx > rect.width - g.pad.r || my < g.pad.t || my > rect.height - g.pad.b) {
      tip.style.display = 'none';
      return;
    }
    const xv = g.xMin + ((mx - g.pad.l) / g.pw) * (g.xMax - g.xMin);
    let best = 0, bestD = Infinity;
    for (let i = 0; i < g.xVals.length; i++) {
      const d = Math.abs(g.xVals[i] - xv);
      if (d < bestD) { bestD = d; best = i; }
    }
    const u = unitLabel(g.unit);
    const fmt = v => v == null ? '—' : v.toFixed(g.unit === 'lbf' ? 1 : 0);
    const pct = g.xVals.length > 1 ? ((best / (g.xVals.length - 1)) * 100).toFixed(1) : '0.0';
    const parts = [`点 #${best} (${pct}%)`];
    if (g.rawY && g.rawY[best] != null) parts.push(`原始: ${fmt(g.rawY[best])} ${u}`);
    if (g.pm5Y && g.pm5Y[best] != null) parts.push(`PM5: ${fmt(g.pm5Y[best])} ${u}`);
    if (g.smoothY && g.smoothY[best] != null) parts.push(`强平滑: ${fmt(g.smoothY[best])} ${u}`);
    if (g.idealY && g.idealY[best] != null) {
      const refVal = (g.rawY && g.rawY[best] != null) ? g.rawY[best] : (g.pm5Y ? g.pm5Y[best] : null);
      const diffTxt = refVal != null ? ` (${refVal - g.idealY[best] >= 0 ? '+' : ''}${(refVal - g.idealY[best]).toFixed(1)})` : '';
      parts.push(`理想基准: ${fmt(g.idealY[best])} ${u}${diffTxt}`);
    } else if (g.rawY && g.smoothY && g.rawY[best] != null) {
      parts.push(`差值: ${(g.rawY[best] - g.smoothY[best]).toFixed(1)}`);
    }
    tip.textContent = parts.join('  |  ');
    tip.style.display = 'block';
    tip.style.left = Math.min(rect.width - tip.offsetWidth - 10, mx + 12) + 'px';
    tip.style.top = Math.max(8, my - 30) + 'px';
  });
  $('mainCanvas').addEventListener('mouseleave', () => { $('hoverTip').style.display = 'none'; });

  // --- Wire Controls ---
  $('selLabDataset').onchange = ev => {
    S.activeDatasetId = ev.target.value;
    lab.pinnedId = null;
    const arr = curStrokes();
    lab.selectedId = arr.length ? arr[arr.length - 1].id : null;
    renderAllLab();
  };
  $('btnLabGoSync').onclick = () => S.switchTab('device');
  $('btnLabToCoach').onclick = () => {
    const ds = S.getDataset();
    if (!ds || !ds.strokes.length) return alert('当前数据集没有可复盘的桨次。');
    if (ds.reportId && S.reports.some(r => r.session_id === ds.reportId)) {
      S.selectedReportId = ds.reportId;
      S.emit('reports-changed', { selectedId: ds.reportId });
    } else {
      const rep = S.extractLocalReportFromRaw({ strokes: ds.strokes }, `pf550_live_${S.tsStamp()}.json`);
      ds.reportId = rep.session_id;
      S.upsertReport(rep, true);
    }
    S.switchTab('coach');
  };
  $('btnDemo').onclick = loadDemoStrokes;
  $('btnExportJson').onclick = exportActiveJson;
  $('btnExportCsv').onclick = exportActiveCsv;
  $('btnClearLab').onclick = () => {
    const ds = S.getDataset();
    if (!ds) return;
    ds.strokes = [];
    lab.selectedId = null;
    lab.pinnedId = null;
    renderAllLab();
  };

  $('tagPicker').addEventListener('click', ev => {
    const btn = ev.target.closest('button[data-tag]');
    if (!btn) return;
    lab.activeTag = btn.dataset.tag;
    $('tagPicker').querySelectorAll('button').forEach(b => b.classList.toggle('active-pill', b === btn));
  });
  $('selCurTag').onchange = ev => {
    const st = getSelectedStroke();
    if (st) { st.tag = ev.target.value; renderStrokeList(); renderSelected(); }
  };
  $('btnPinGhost').onclick = () => { if (lab.selectedId != null) { lab.pinnedId = lab.selectedId; renderStrokeList(); renderSelected(); } };
  $('btnUnpinGhost').onclick = () => { lab.pinnedId = null; renderStrokeList(); renderSelected(); };

  function selectStrokeById(id, scrollMsg) {
    lab.selectedId = id;
    if ($('chkAutoFollow')) $('chkAutoFollow').checked = false;
    renderStrokeList();
    renderSelected();
    const selEl = $('strokeList') && $('strokeList').querySelector('.stroke-item.selected');
    if (selEl && selEl.scrollIntoView) selEl.scrollIntoView({ block: 'nearest' });
    if (scrollMsg && S.showToast) S.showToast(scrollMsg);
  }

  if ($('btnLabJumpPeak')) {
    $('btnLabJumpPeak').onclick = () => {
      const arr = curStrokes();
      if (!arr.length) return;
      let best = arr[0], bestPeak = -1;
      for (const s of arr) {
        const a = s.analysis || (s.analysis = S.analyzeStroke(s));
        if ((a.peak || 0) > bestPeak) { bestPeak = a.peak || 0; best = s; }
      }
      selectStrokeById(best.id, `已跳至峰值最高桨 #${best.id} (峰 ${Math.round(bestPeak)})`);
    };
  }

  if ($('btnLabJumpDip')) {
    $('btnLabJumpDip').onclick = () => {
      const arr = curStrokes();
      if (!arr.length) return;
      let best = arr[0], bestDip = -1;
      for (const s of arr) {
        const ys = s.rawPts || s.pm5Pts;
        if (!ys || ys.length < 6) continue;
        const ex = detectVisualExtrema(ys);
        const dp = (ex && ex.maxDipPct) ? ex.maxDipPct : 0;
        if (dp > bestDip) { bestDip = dp; best = s; }
      }
      selectStrokeById(best.id, `已跳至最深凹陷桨 #${best.id} (凹陷 ${bestDip.toFixed(1)}%)`);
    };
  }

  if ($('btnLabJumpIdeal')) {
    $('btnLabJumpIdeal').onclick = () => {
      const arr = curStrokes();
      if (!arr.length) return;
      const preset = $('selIdealPreset') ? $('selIdealPreset').value : 'haystack';
      const scale = $('selIdealScale') ? $('selIdealScale').value : 'peak';
      const unit = $('selUnit') ? $('selUnit').value : 'raw';
      const xMode = $('selXAxis') ? $('selXAxis').value : 'index';
      let best = arr[0], bestRmse = Infinity, bestFit = 0;
      for (const s of arr) {
        const ys = s.rawPts ? convertSeries(s.rawPts, 'raw', unit) : (s.pm5Pts ? convertSeries(s.pm5Pts, 'tlbf', unit) : null);
        if (!ys || ys.length < 5) continue;
        const xs = buildXCoords(ys.length, xMode, s.posTrace);
        const bm = S.computeIdealBenchmark(xs, ys, preset, scale);
        if (bm && Number.isFinite(bm.nRmsePct) && bm.nRmsePct < bestRmse) {
          bestRmse = bm.nRmsePct; bestFit = bm.fitPct; best = s;
        }
      }
      selectStrokeById(best.id, `已跳至最贴理想典范桨 #${best.id} (贴合度 ${bestFit}%, nRMSE ${bestRmse.toFixed(1)}%)`);
    };
  }

  if ($('btnLabExportPng')) {
    $('btnLabExportPng').onclick = () => {
      const canvas = $('mainCanvas');
      const st = getSelectedStroke();
      if (!canvas || !st) return alert('当前没有可导出的力曲线。');
      const fname = `pf550_curve_stroke_${st.id}.png`;
      if (canvas.toBlob) {
        canvas.toBlob(blob => {
          if (blob) { S.downloadBlob(blob, fname); S.showToast(`已导出 ${fname}`); }
        }, 'image/png');
      } else {
        const a = document.createElement('a');
        a.href = canvas.toDataURL('image/png');
        a.download = fname;
        a.click();
        S.showToast(`已导出 ${fname}`);
      }
    };
  }

  window.addEventListener('keydown', ev => {
    if (S.activeTab !== 'lab') return;
    const tag = (document.activeElement && document.activeElement.tagName) || '';
    if (tag === 'INPUT' || tag === 'SELECT' || tag === 'TEXTAREA') return;
    const arr = curStrokes();
    if (!arr.length) return;
    const idx = arr.findIndex(s => s.id === lab.selectedId);
    if (ev.key === 'ArrowUp' || ev.key === 'ArrowLeft' || ev.key === 'k') {
      ev.preventDefault();
      const nextIdx = idx <= 0 ? 0 : idx - 1;
      selectStrokeById(arr[nextIdx].id);
    } else if (ev.key === 'ArrowDown' || ev.key === 'ArrowRight' || ev.key === 'j') {
      ev.preventDefault();
      const nextIdx = idx < 0 ? arr.length - 1 : Math.min(arr.length - 1, idx + 1);
      selectStrokeById(arr[nextIdx].id);
    } else if (ev.key === 'Home') {
      ev.preventDefault();
      selectStrokeById(arr[0].id);
    } else if (ev.key === 'End') {
      ev.preventDefault();
      selectStrokeById(arr[arr.length - 1].id);
    } else if (ev.key === 'p' || ev.key === 'P') {
      ev.preventDefault();
      if (lab.selectedId != null) {
        lab.pinnedId = (lab.pinnedId === lab.selectedId) ? null : lab.selectedId;
        renderStrokeList();
        renderSelected();
        S.showToast(lab.pinnedId != null ? `已钉住 #${lab.pinnedId} 为参考对比桨` : '已取消参考对比桨');
      }
    }
  });

  ['chkShowRaw', 'chkShowDots', 'chkShowPm5', 'chkShowSmooth', 'chkShowIdeal', 'selUnit', 'selXAxis', 'selSmoothAlgo',
   'selAspect', 'selYZoom', 'chkShowDiffBand', 'chkShowAnoms'].forEach(id => { $(id).onchange = () => renderSelected(); });
  ['selIdealPreset', 'selIdealScale'].forEach(id => {
    $(id).onchange = () => {
      if ($('chkShowIdeal') && !$('chkShowIdeal').checked) $('chkShowIdeal').checked = true;
      renderSelected();
    };
  });
  $('rngSmooth').oninput = () => { $('lblSmoothVal').textContent = $('rngSmooth').value; renderSelected(); };
  document.querySelectorAll('.sub-mode-btn').forEach(btn => {
    btn.onclick = () => {
      lab.subMode = btn.dataset.sub;
      document.querySelectorAll('.sub-mode-btn').forEach(b => b.classList.toggle('active-pill', b === btn));
      renderSelected();
    };
  });

  // Store hooks
  S.on('datasets-changed', () => renderAllLab());
  S.on('tab-changed', ({ tab, datasetId, strokeId }) => {
    if (tab !== 'lab') return;
    if (datasetId) S.activeDatasetId = datasetId;
    if (strokeId != null) { lab.selectedId = strokeId; $('chkAutoFollow').checked = false; }
    requestAnimationFrame(() => renderAllLab());
  });
  window.addEventListener('resize', () => { if (S.activeTab === 'lab') renderSelected(); });

  // Expose Lab API for device_sync & coach_view
  S.lab = { addLiveStroke, renderAllLab, exportActiveJson, exportActiveCsv, getActiveTag: () => lab.activeTag };
  renderAllLab();
})();
