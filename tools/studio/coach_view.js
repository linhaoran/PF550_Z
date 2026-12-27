/* PF550_Z Studio — Tab 3: AI Rowing Coach, Workflow Guide & Trends (🏆 AI 复盘教练) */
(() => {
  'use strict';
  const S = window.PFStudio;
  const $ = S.$;

  const coach = {
    view: 'session',
    preferredEdition: (() => {
      try { return localStorage.getItem('pf550_coach_edition') === 'strict' ? 'strict' : 'standard'; }
      catch { return 'standard'; }
    })(),
    progGeo: null,
  };

  function getReportEditions(r) {
    const out = {};
    if (!r) return out;
    const rawEd = r.ai_coach_editions;
    if (rawEd && typeof rawEd === 'object') {
      if (rawEd.standard && typeof rawEd.standard === 'object') out.standard = rawEd.standard;
      if (rawEd.strict && typeof rawEd.strict === 'object') out.strict = rawEd.strict;
    }
    if (r.ai_coach && typeof r.ai_coach === 'object') {
      const eng = String(r.ai_coach.engine || '').toLowerCase();
      const k = eng.includes('strict') ? 'strict' : 'standard';
      if (!out[k]) out[k] = r.ai_coach;
    }
    return out;
  }

  function resolveActiveCoach(r) {
    const editions = getReportEditions(r);
    const hasStd = !!editions.standard;
    const hasStrict = !!editions.strict;
    let key = coach.preferredEdition;
    if (key === 'strict' && !hasStrict && hasStd) key = 'standard';
    else if (key === 'standard' && !hasStd && hasStrict) key = 'strict';
    const ai = editions[key] || r.ai_coach || {};
    return { key, ai, editions, hasStd, hasStrict };
  }

  function setPreferredEdition(ed) {
    coach.preferredEdition = ed === 'strict' ? 'strict' : 'standard';
    try { localStorage.setItem('pf550_coach_edition', coach.preferredEdition); } catch {}
    renderCoach();
  }

  function getScoreColor(sc) {
    if (sc >= 85) return '#34d399';
    if (sc >= 72) return '#38bdf8';
    if (sc >= 60) return '#fbbf24';
    return '#fb7185';
  }

  function renderSidebar() {
    const el = $('sessionList');
    if (!S.reports.length) {
      el.innerHTML = `<div class="muted" style="padding:18px 8px; text-align:center;">暂无分析报告。<br><br>切到 <b>📡 设备与日志采集</b> 拉取离线日志，或在 Antigravity 中说「分析最新划船日志」。</div>`;
      return;
    }
    el.innerHTML = S.reports.map(r => {
      const s = r.summary || {}, b = r.biomechanics || {}, fw = r.firmware_health || {};
      const resolved = resolveActiveCoach(r);
      const ai = resolved.ai || {};
      const sc = (ai.scores && ai.scores.overall) || (r.scores_baseline && r.scores_baseline.overall) || 0;
      const active = r.session_id === S.selectedReportId ? 'active' : '';
      let eng = `<span class="pill" style="padding:0 5px;font-size:10px;">量化基线</span>`;
      if (resolved.hasStd && resolved.hasStrict) {
        const sStd = resolved.editions.standard?.scores?.overall ?? '—';
        const sStr = resolved.editions.strict?.scores?.overall ?? '—';
        eng = `<span class="pill info" style="padding:0 5px;font-size:10px;">双版 常规${sStd}/严肃${sStr}</span>`;
      } else if (ai.engine) {
        const cls = resolved.key === 'strict' ? 'err' : 'info';
        eng = `<span class="pill ${cls}" style="padding:0 5px;font-size:10px;">${ai.engine}</span>`;
      }
      const fwTag = fw.available
        ? (fw.gap_strokes > 0 ? `<span class="pill ok" style="padding:0 5px;font-size:10px;">插值${fw.gap_strokes}桨</span>` : `<span class="pill ok" style="padding:0 5px;font-size:10px;">0丢片</span>`)
        : '';
      return `
        <div class="sess-item ${active}" data-sid="${r.session_id}">
          <div class="sess-top">
            <span class="sess-date">${r.date || r.session_id}</span>
            <span class="sess-score" style="color:${getScoreColor(sc)}">${sc} 分</span>
          </div>
          <div class="sess-meta">
            <span><b>${s.distance_m || 0}m</b> (${s.duration_str || '—'})</span>
            <span>${s.avg_watts || 0}W</span>
            <span>${s.avg_spm || 0}spm</span>
            <span>光滑 ${b.smooth_rate_pct || 0}%</span>
          </div>
          <div style="display:flex; gap:5px; margin-top:5px;">${eng}${fwTag}</div>
          ${ai.headline ? `<div class="sess-headline">${ai.headline}</div>` : ''}
        </div>`;
    }).join('');

    el.querySelectorAll('.sess-item').forEach(node => {
      node.onclick = () => {
        S.selectedReportId = node.dataset.sid;
        coach.view = 'session';
        $('btnViewSession').classList.add('active-tab');
        $('btnViewTrends').classList.remove('active-tab');
        renderCoach();
      };
    });
  }

  function renderSession() {
    const r = S.getSelectedReport();
    if (!r) return;
    const s = r.summary || {}, b = r.biomechanics || {}, fw = r.firmware_health || {};
    const resolved = resolveActiveCoach(r);
    const ai = resolved.ai || {};
    const sc = ai.scores || r.scores_baseline || { overall: 0, catch: 0, smoothness: 0, pacing: 0, efficiency: 0 };

    // Update Edition Tabs (Standard vs Strict)
    const btnStd = $('tabEditionStd');
    const btnStrict = $('tabEditionStrict');
    const stdSc = resolved.editions.standard?.scores?.overall;
    const strSc = resolved.editions.strict?.scores?.overall;
    $('edScoreStd').textContent = resolved.hasStd ? `${stdSc ?? '—'}分` : '未生成';
    $('edScoreStrict').textContent = resolved.hasStrict ? `${strSc ?? '—'}分` : '未生成';
    btnStd.disabled = !resolved.hasStd;
    btnStrict.disabled = !resolved.hasStrict;
    btnStd.classList.toggle('active-std', resolved.hasStd && resolved.key === 'standard');
    btnStrict.classList.toggle('active-strict', resolved.hasStrict && resolved.key === 'strict');
    $('heroCard').classList.toggle('strict-mode', resolved.hasStrict && resolved.key === 'strict');
    if (resolved.hasStd && resolved.hasStrict) {
      $('editionHint').textContent = resolved.key === 'strict'
        ? '当前：🔥 严肃竞技考核视角（高标准扣分，直击硬伤）'
        : '当前：💬 常规教练视角（平衡点评与渐进处方，可点击切换严肃版）';
    } else if (resolved.hasStrict) {
      $('editionHint').textContent = '本场仅归档了严肃教练版（新分析场次默认同时产出双版本）';
    } else if (resolved.hasStd) {
      $('editionHint').textContent = '本场仅归档了常规教练版（新分析场次默认同时产出双版本）';
    } else {
      $('editionHint').textContent = '当前为纯量化基线，尚未附加 AI 教练双版本点评';
    }

    const overall = sc.overall || 0;
    const col = getScoreColor(overall);
    $('scoreRing').style.background = `radial-gradient(circle, #0e1624 62%, transparent 63%), conic-gradient(${col} ${overall * 3.6}deg, #1e293b 0deg)`;
    $('scoreNum').textContent = overall;
    $('scoreNum').style.color = col;

    $('heroEngine').textContent = ai.engine ? `AI 引擎: ${ai.engine}` : '纯量化基线（未附加 AI 点评）';
    $('heroEngine').className = 'pill ' + (resolved.key === 'strict' && resolved.hasStrict ? 'err' : 'info');
    $('heroMeta').textContent = `${r.date} ${r.time_range || ''}  •  ${s.distance_m}m / ${s.stroke_count} 桨`;
    if (fw.available) {
      $('heroFwPill').textContent = fw.disconnects === 0 && fw.drop_rx === 0
        ? `硬件健康: 优 (0断连, 丢片${fw.gap_strokes}桨/插值${fw.interp_points}点)`
        : `硬件健康: 需关注 (断连${fw.disconnects})`;
      $('heroFwPill').className = 'pill ' + (fw.health_grade === 'EXCELLENT' ? 'ok' : 'warn');
    } else {
      $('heroFwPill').textContent = '无串口日志';
      $('heroFwPill').className = 'pill';
    }

    $('heroHeadline').textContent = ai.headline || `${s.distance_m}m 训练量化报告（均功 ${s.avg_watts}W • 光滑率 ${b.smooth_rate_pct}%）`;
    $('heroSummary').textContent = ai.executive_summary || '本报告包含完整定量生物力学与分段数据。可按上方「📖 AI 复盘操作说明」将原始 JSON 放入 Google Drive 让 Antigravity 生成深度点评，或点「⚡ 网页直调 Gemini 分析」现场生成。';

    const subDefs = [
      ['抓水 Catch', sc.catch, '#38bdf8'],
      ['连贯 Smooth', sc.smoothness, '#34d399'],
      ['配速 Pacing', sc.pacing, '#fbbf24'],
      ['效率 Power', sc.efficiency, '#a78bfa'],
    ];
    $('subscoresBox').innerHTML = subDefs.map(([lbl, v, c]) => `
      <div class="subscore-row">
        <span class="muted">${lbl}</span>
        <div class="bar-track"><div class="bar-fill" style="width:${Math.min(100, v || 0)}%; background:${c};"></div></div>
        <b style="text-align:right; color:${c}; font-variant-numeric:tabular-nums;">${v || 0}</b>
      </div>`).join('');

    const fillList = (id, arr, fb) => { $(id).innerHTML = ((arr && arr.length) ? arr : [fb]).map(t => `<li>${t}</li>`).join(''); };
    fillList('listStrengths', ai.strengths, `全程完成 ${s.distance_m}m，平均功率 ${s.avg_watts}W，光滑单峰占比 ${b.smooth_rate_pct}%。`);
    fillList('listFocus', ai.focus_areas, b.avg_dip_pos_pct ? `凹陷主要集中在拉桨进度 ${b.avg_dip_pos_pct}% 附近。` : '整体发力曲线非常平滑。');
    fillList('listDrills', ai.next_session_drills, '建议下次训练前先做 2 分钟低桨频（18 spm）慢速衔接体会，关注蹬腿转开背的连续张力。');

    const dipD = b.dip_distribution || {};
    const kpis = [
      ['总距离 / 时长', `${s.distance_m || 0} m`, `${s.duration_str || '—'} • ${s.stroke_count || 0} 桨`, 'var(--text)'],
      ['平均配速 /500m', s.avg_pace_str || '—', `最快配速 ${s.best_pace_str || '—'}`, 'var(--accent)'],
      ['平均 / 峰值功率', `${s.avg_watts || 0} W`, `最高 ${s.max_watts || 0} W • 阻力 ${s.avg_drag || '—'}`, 'var(--emerald)'],
      ['平均桨频 / 步幅', `${s.avg_spm || 0} spm`, `每桨走距 ${s.meters_per_stroke || 0} m`, 'var(--text)'],
      ['心率 / 功率效率', s.avg_hr ? `${s.avg_hr} / ${s.max_hr} bpm` : '无心率', s.watts_per_hr ? `效率 ${s.watts_per_hr} W/bpm` : '未连心率带', 'var(--coral)'],
      ['光滑单峰率', `${b.smooth_rate_pct || 0}%`, `光滑 ${dipD.clean_lt1 || 0} / 轻凹 ${dipD.mild_1_3 || 0} / 深凹 ${(dipD.mod_3_6 || 0) + (dipD.deep_ge6 || 0)}`, 'var(--emerald)'],
      ['峰值位置 / 峰均比', `${b.avg_peak_pos_pct || 0}%`, `峰均比 ${b.avg_peak_avg_ratio || 0} • 抓水至50%仅 ${b.avg_catch_to_50_pct || 0}%`, 'var(--amber)'],
      ['中段波动 RMS', `${b.avg_mid_rms_pct || 0}%`, `空拉滑桨 ${b.slip_strokes || 0} 桨 • 凹陷均位 ${b.avg_dip_pos_pct ? b.avg_dip_pos_pct + '%' : '无'}`, 'var(--violet)'],
    ];
    $('kpiGrid').innerHTML = kpis.map(([k, v, sub, c]) => `<div class="kpi"><div class="k">${k}</div><div class="v" style="color:${c}">${v}</div><div class="s">${sub}</div></div>`).join('');

    const splits = r.splits || [];
    $('splitSubInfo').textContent = `共 ${splits.length} 个分段`;
    $('splitsBody').innerHTML = splits.map(sp => `
      <tr>
        <td><b>${sp.label}</b></td><td>${sp.strokes}</td><td>${sp.avg_spm}</td>
        <td style="color:var(--accent);font-weight:700;">${sp.avg_watts} W</td>
        <td>${sp.avg_pace_str}</td><td style="color:var(--coral);">${sp.avg_hr || '—'}</td>
        <td>${sp.watts_per_hr || '—'}</td><td>${sp.avg_peak}</td><td>${sp.avg_ratio}</td>
        <td>${sp.avg_peak_pos_pct}%</td>
        <td style="color:${sp.dip_rate_pct > 35 ? 'var(--amber)' : 'var(--emerald)'};">${sp.dip_rate_pct}%</td>
        <td>${sp.avg_mid_rms}%</td>
      </tr>`).join('');

    if (ai.pacing_analysis) {
      $('splitInsightBox').textContent = `💡 分段与体能解读：${ai.pacing_analysis}`;
      $('splitInsightBox').classList.remove('hidden');
    } else $('splitInsightBox').classList.add('hidden');

    const featured = r.featured_curves || [];
    const exemplars = featured.filter(c => c.role === 'exemplar');
    const issues = featured.filter(c => c.role === 'issue' || c.role === 'interpolated');
    $('selExemplar').innerHTML = exemplars.length
      ? exemplars.map((c, i) => `<option value="${i}">#${c.id} (${c.watts}W • RMS ${c.mid_rms_pct}%)</option>`).join('')
      : `<option value="-1">无</option>`;
    $('selIssue').innerHTML = issues.length
      ? issues.map((c, i) => {
          const tag = c.role === 'interpolated'
            ? `[插值验证] #${c.id} (缺${c.interp}点已平滑补齐)`
            : `[凹陷-${c.max_dip_pct}%@${Math.round(c.max_dip_pos_pct || 0)}%] #${c.id} (${c.watts}W)`;
          return `<option value="${i}">${tag}</option>`;
        }).join('')
      : `<option value="-1">本场无明显凹陷桨</option>`;

    const hist = b.dip_pos_histogram || [];
    const maxBinVal = Math.max(...hist, 0);
    const maxBinIdx = hist.indexOf(maxBinVal);
    $('dipPeakZone').textContent = maxBinVal > 0 ? `高频凹陷区: ${maxBinIdx * 10}%–${(maxBinIdx + 1) * 10}%` : '全程无显著凹陷';
    $('bioInsightBox').textContent = ai.biomechanics_analysis
      || `本场共检测出 ${(dipD.mild_1_3 || 0) + (dipD.mod_3_6 || 0) + (dipD.deep_ge6 || 0)} 桨存在 ≥1% 的中段凹陷，平均出现在拉桨 ${b.avg_dip_pos_pct || '—'}% 处。`;

    if (fw.available) {
      $('fwHealthBadge').textContent = `${fw.health_grade} • ${fw.fw_version}`;
      $('fwHealthBadge').className = 'pill ' + (fw.health_grade === 'EXCELLENT' ? 'ok' : 'warn');
      const fwCells = [
        ['并发链路', (fw.active_links || []).join(' + ')],
        ['队列丢帧 drop', `${fw.drop_rx}/${fw.drop_tx}（处理 ${fw.rx_frames_delta} 帧）`],
        ['断连 / 告警', `${fw.disconnects} 次断连 / ${fw.wrn_err_count} 条告警`],
        ['分片丢包与插值', `${fw.gap_strokes}/${fw.hdrs_total} 桨 (${fw.gap_rate_pct}%) • 插值 ${fw.interp_points} 点`],
        ['空口延迟 >130ms', `${fw.dt_gt_130_pct}%（峰值 ${fw.max_dt_ms}ms）`],
        ['PM5 完赛回归', fw.pm5_auto_ready ? '✅ 自动同步并回 READY' : '—'],
      ];
      $('fwGrid').innerHTML = fwCells.map(([k, v]) => `<div class="fw-cell"><div class="k">${k}</div><div class="v">${v}</div></div>`).join('');
    } else {
      $('fwHealthBadge').textContent = '仅导入了曲线 JSON（无 .log）';
      $('fwHealthBadge').className = 'pill';
      $('fwGrid').innerHTML = `<div class="muted">若需硬件与心率审计，无线拉取时已内置；串口录制请一并提供 <code>pf550_serial_*.log</code>。</div>`;
    }
    if (ai.firmware_assessment) {
      $('fwInsightBox').textContent = `🔧 硬件审计结论：${ai.firmware_assessment}`;
      $('fwInsightBox').classList.remove('hidden');
    } else $('fwInsightBox').classList.add('hidden');

    drawProgressionChart(r);
    drawCompareChart(r);
    drawHistogramChart(r);
  }

  function drawProgressionChart(r) {
    const canvas = $('progCanvas');
    const { ctx, w, h } = S.prepCanvas(canvas);
    const series = r.stroke_series || [];
    if (series.length < 2) return;
    const pad = { l: 46, r: 44, t: 16, b: 26 };
    const pw = w - pad.l - pad.r, ph = h - pad.t - pad.b;

    const maxW = Math.max(...series.map(d => d.w || 0), 100) * 1.12;
    const maxHr = Math.max(...series.map(d => d.hr || 0), 160) * 1.08;
    const maxSpm = Math.max(...series.map(d => d.spm || 0), 30) * 1.15;
    const maxDip = Math.max(...series.map(d => d.dip || 0), 8);
    const sx = i => pad.l + (i / (series.length - 1)) * pw;

    ctx.strokeStyle = '#1b2638'; ctx.lineWidth = 1; ctx.fillStyle = '#64748b'; ctx.font = '10.5px ui-monospace, monospace';
    for (let g = 0; g <= 4; g++) {
      const y = pad.t + (ph * g) / 4;
      ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(w - pad.r, y); ctx.stroke();
      ctx.textAlign = 'right'; ctx.fillText(`${Math.round(maxW * (1 - g / 4))}W`, pad.l - 6, y + 3);
      ctx.textAlign = 'left'; ctx.fillText(`${Math.round(maxHr * (1 - g / 4))}`, w - pad.r + 6, y + 3);
    }
    for (let g = 0; g <= 4; g++) {
      const idx = Math.round(((series.length - 1) * g) / 4);
      ctx.textAlign = 'center';
      ctx.fillText(`#${series[idx].id} (${series[idx].m}m)`, sx(idx), h - 8);
    }

    for (let i = 0; i < series.length; i++) {
      if (series[i].gap > 0) {
        ctx.strokeStyle = 'rgba(167, 139, 250, 0.45)'; ctx.setLineDash([3, 3]);
        ctx.beginPath(); ctx.moveTo(sx(i), pad.t); ctx.lineTo(sx(i), pad.t + ph); ctx.stroke(); ctx.setLineDash([]);
      }
    }

    if ($('chkPgDip').checked) {
      const bw = Math.max(2, pw / series.length * 0.6);
      for (let i = 0; i < series.length; i++) {
        const d = series[i].dip || 0;
        if (d < 1) continue;
        const bh = (d / maxDip) * (ph * 0.45);
        ctx.fillStyle = d >= 3 ? 'rgba(251, 191, 36, 0.72)' : 'rgba(251, 191, 36, 0.32)';
        ctx.fillRect(sx(i) - bw / 2, pad.t + ph - bh, bw, bh);
      }
    }

    const drawSeries = (getter, maxV, color, width) => {
      ctx.save(); ctx.strokeStyle = color; ctx.lineWidth = width; ctx.beginPath();
      let started = false;
      for (let i = 0; i < series.length; i++) {
        const v = getter(series[i]);
        if (!v || v <= 0) continue;
        const x = sx(i), y = pad.t + ph - (v / maxV) * ph;
        if (!started) { ctx.moveTo(x, y); started = true; } else ctx.lineTo(x, y);
      }
      ctx.stroke(); ctx.restore();
    };
    if ($('chkPgSpm').checked) drawSeries(d => d.spm, maxSpm, 'rgba(52,211,153,0.75)', 1.6);
    if ($('chkPgHr').checked) drawSeries(d => d.hr, maxHr, '#fb7185', 2.0);
    if ($('chkPgW').checked) drawSeries(d => d.w, maxW, '#38bdf8', 2.2);

    coach.progGeo = { pad, pw, ph, series };
  }

  $('progCanvas').addEventListener('mousemove', ev => {
    const g = coach.progGeo, tip = $('progTip');
    if (!g || !g.series.length) { tip.style.display = 'none'; return; }
    const rect = ev.target.getBoundingClientRect(), mx = ev.clientX - rect.left;
    if (mx < g.pad.l || mx > rect.width - g.pad.r) { tip.style.display = 'none'; return; }
    const idx = Math.max(0, Math.min(g.series.length - 1, Math.round(((mx - g.pad.l) / g.pw) * (g.series.length - 1))));
    const d = g.series[idx];
    const parts = [`#${d.id} (${d.m}m)`, `${d.w}W`, `${d.spm}spm`];
    if (d.hr) parts.push(`HR ${d.hr}`);
    if (d.dip >= 1) parts.push(`凹陷 ${d.dip}%`);
    if (d.gap > 0) parts.push(`插值${d.interp}点`);
    tip.textContent = parts.join('  |  ');
    tip.style.display = 'block';
    tip.style.left = Math.min(rect.width - tip.offsetWidth - 8, mx + 12) + 'px';
    tip.style.top = '10px';
  });
  $('progCanvas').addEventListener('mouseleave', () => { $('progTip').style.display = 'none'; });

  function drawCompareChart(r) {
    $('cmpCanvasBox').classList.toggle('ergdata-frame', $('chkCmpErg').checked);
    const canvas = $('compareCanvas');
    const { ctx, w, h } = S.prepCanvas(canvas);
    const pad = { l: 48, r: 18, t: 22, b: 28 };
    const pw = w - pad.l - pad.r, ph = h - pad.t - pad.b;

    const featured = r.featured_curves || [];
    const exemplars = featured.filter(c => c.role === 'exemplar');
    const issues = featured.filter(c => c.role === 'issue' || c.role === 'interpolated');
    const ex = exemplars[Number($('selExemplar').value)] || null;
    const is = issues[Number($('selIssue').value)] || null;

    const toRaw = c => {
      if (!c) return null;
      if (c.role === 'interpolated' && c.pm5_pts && c.pm5_pts.length) {
        return { raw: c.raw_pts || [], pm5: c.pm5_pts.map(v => v / 2.24809) };
      }
      return { raw: (c.raw_pts && c.raw_pts.length) ? c.raw_pts : (c.pm5_pts || []).map(v => v / 2.24809), pm5: null };
    };
    const exSer = ex ? toRaw(ex).raw : null;
    const isObj = toRaw(is);
    const isSer = isObj ? (isObj.pm5 || isObj.raw) : null;
    const allVals = [...(exSer || []), ...(isSer || [])].filter(v => v > 0);
    if (!allVals.length) return;
    const peak = Math.max(...allVals);
    const yMin = $('chkCmpTop50').checked ? peak * 0.5 : 0;
    const yMax = peak * ($('chkCmpTop50').checked ? 1.05 : 1.12);

    const sx = pct => pad.l + (pct / 100) * pw;
    const sy = v => pad.t + ph - ((v - yMin) / Math.max(1, yMax - yMin)) * ph;

    ctx.strokeStyle = '#1b2638'; ctx.lineWidth = 1; ctx.fillStyle = '#64748b'; ctx.font = '10.5px ui-monospace, monospace';
    for (let g = 0; g <= 4; g++) {
      const y = pad.t + (ph * g) / 4;
      ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(w - pad.r, y); ctx.stroke();
      ctx.textAlign = 'right'; ctx.fillText(Math.round(yMin + (yMax - yMin) * (1 - g / 4)), pad.l - 6, y + 3);
    }
    for (let g = 0; g <= 5; g++) {
      const p = g * 20;
      ctx.beginPath(); ctx.moveTo(sx(p), pad.t); ctx.lineTo(sx(p), pad.t + ph); ctx.stroke();
      ctx.textAlign = 'center'; ctx.fillText(`${p}%`, sx(p), h - 9);
    }

    ctx.save(); ctx.beginPath(); ctx.rect(pad.l, pad.t, pw, ph); ctx.clip();
    const plotCurve = (arr, color, width, dash = []) => {
      if (!arr || arr.length < 2) return;
      ctx.save(); ctx.strokeStyle = color; ctx.lineWidth = width; ctx.setLineDash(dash); ctx.beginPath();
      for (let i = 0; i < arr.length; i++) {
        const x = sx((i / (arr.length - 1)) * 100), y = sy(arr[i]);
        if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
      }
      ctx.stroke(); ctx.restore();
    };

    if (exSer) plotCurve(exSer, '#34d399', 2.4, [5, 3]);
    if ($('chkCmpIdeal') && $('chkCmpIdeal').checked) {
      const refSer = isSer || exSer;
      if (refSer && refSer.length >= 2) {
        const bm = S.computeIdealBenchmark(null, refSer, 'haystack', 'peak');
        if (bm && bm.ys) plotCurve(bm.ys, '#fb923c', 2.1, [8, 4, 2, 4]);
      }
    }
    const idealNote = ($('chkCmpIdeal') && $('chkCmpIdeal').checked) ? '  |  橙点划线=理想圆拱基准' : '';
    if (is && is.role === 'interpolated') {
      plotCurve(isObj.raw, 'rgba(251, 113, 133, 0.55)', 1.5, [3, 3]);
      plotCurve(isObj.pm5, '#38bdf8', 2.8);
      $('cmpSubtitle').textContent = '红虚线=原始缺口(0)，蓝实线=固件插值后实发' + idealNote;
    } else if (isSer) {
      plotCurve(isSer, '#fb7185', 2.6);
      for (const v of (is.valleys || [])) {
        const px = sx(v.pos_pct), py = sy(isSer[Math.min(isSer.length - 1, v.idx)]);
        ctx.fillStyle = '#fbbf24'; ctx.beginPath(); ctx.arc(px, py, 4.5, 0, Math.PI * 2); ctx.fill();
        ctx.fillStyle = '#fef08a'; ctx.font = 'bold 11px ui-monospace, monospace'; ctx.textAlign = 'center';
        ctx.fillText(`▼-${v.depth_pct.toFixed(1)}% @${Math.round(v.pos_pct)}%`, px, Math.min(pad.t + ph - 8, py + 17));
      }
      $('cmpSubtitle').textContent = `绿虚线=典范 #${ex ? ex.id : '—'}  vs  红实线=凹陷 #${is.id}` + idealNote;
    } else {
      $('cmpSubtitle').textContent = `绿虚线=典范 #${ex ? ex.id : '—'}` + idealNote;
    }
    ctx.restore();
  }

  function drawHistogramChart(r) {
    const canvas = $('histCanvas');
    const { ctx, w, h } = S.prepCanvas(canvas);
    const hist = (r.biomechanics && r.biomechanics.dip_pos_histogram) || new Array(10).fill(0);
    const pad = { l: 34, r: 12, t: 18, b: 28 };
    const pw = w - pad.l - pad.r, ph = h - pad.t - pad.b;
    const maxV = Math.max(...hist, 4);

    ctx.fillStyle = 'rgba(251, 191, 36, 0.08)';
    ctx.fillRect(pad.l + pw * 0.3, pad.t, pw * 0.2, ph);

    const step = pw / 10;
    for (let i = 0; i < 10; i++) {
      const val = hist[i] || 0, bh = (val / maxV) * ph;
      const x = pad.l + i * step + 4, bw = Math.max(8, step - 8), y = pad.t + ph - bh;
      const isHot = val === Math.max(...hist) && val > 0;
      ctx.fillStyle = isHot ? '#fb7185' : (i >= 3 && i <= 4 ? '#fbbf24' : '#38bdf8');
      ctx.fillRect(x, y, bw, bh);
      if (val > 0) {
        ctx.fillStyle = '#e2e8f0'; ctx.font = 'bold 10.5px ui-monospace, monospace'; ctx.textAlign = 'center';
        ctx.fillText(String(val), x + bw / 2, Math.max(pad.t + 10, y - 4));
      }
      ctx.fillStyle = '#64748b'; ctx.font = '10px ui-monospace, monospace'; ctx.textAlign = 'center';
      ctx.fillText(`${i * 10}%`, x + bw / 2, h - 10);
    }
    ctx.fillStyle = '#94a3b8'; ctx.font = '10.5px sans-serif'; ctx.textAlign = 'left';
    ctx.fillText('浅黄带 = 30%~50% 蹬腿→开背衔接区', pad.l + 4, pad.t + 11);
  }

  function renderTrends() {
    const chrono = S.reports.slice().reverse();
    $('trendTableBody').innerHTML = S.reports.map(r => {
      const s = r.summary || {}, b = r.biomechanics || {}, fw = r.firmware_health || {};
      const resolved = resolveActiveCoach(r);
      const ai = resolved.ai || {};
      const sc = (ai.scores && ai.scores.overall) || (r.scores_baseline && r.scores_baseline.overall) || 0;
      const scLabel = (resolved.hasStd && resolved.hasStrict)
        ? `${resolved.editions.standard?.scores?.overall ?? '—'} / <span style="color:var(--coral)">${resolved.editions.strict?.scores?.overall ?? '—'}</span>`
        : `${sc}`;
      return `
        <tr>
          <td><b>${r.date}</b> <span class="muted">${(r.time_range || '').split('–')[0]}</span></td>
          <td>${s.distance_m}m</td><td>${s.duration_str}</td><td>${s.avg_pace_str}</td>
          <td style="color:var(--accent);font-weight:700;">${s.avg_watts}W</td>
          <td>${s.avg_spm}</td><td style="color:var(--coral);">${s.avg_hr || '—'}</td>
          <td>${s.watts_per_hr || '—'}</td><td style="color:var(--emerald);">${b.smooth_rate_pct}%</td>
          <td>${b.avg_dip_pos_pct ? b.avg_dip_pos_pct + '%' : '—'}</td>
          <td><b style="color:${getScoreColor(sc)}">${scLabel}</b></td>
          <td>${fw.available ? `${fw.health_grade} (丢片${fw.gap_strokes})` : '—'}</td>
        </tr>`;
    }).join('');

    const canvas = $('trendCanvas');
    const { ctx, w, h } = S.prepCanvas(canvas);
    if (!chrono.length) return;
    const pad = { l: 48, r: 28, t: 20, b: 32 };
    const pw = w - pad.l - pad.r, ph = h - pad.t - pad.b;
    const sx = i => chrono.length === 1 ? pad.l + pw / 2 : pad.l + (i / (chrono.length - 1)) * pw;
    const maxW = Math.max(...chrono.map(r => (r.summary && r.summary.avg_watts) || 0), 200) * 1.15;

    ctx.strokeStyle = '#1b2638'; ctx.lineWidth = 1; ctx.fillStyle = '#64748b'; ctx.font = '10.5px ui-monospace, monospace';
    for (let g = 0; g <= 4; g++) {
      const y = pad.t + (ph * g) / 4;
      ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(w - pad.r, y); ctx.stroke();
      ctx.textAlign = 'right'; ctx.fillText(String(Math.round(100 * (1 - g / 4))), pad.l - 7, y + 3);
    }
    chrono.forEach((r, i) => {
      ctx.textAlign = 'center'; ctx.fillStyle = '#94a3b8';
      ctx.fillText(`${r.date} (${r.summary.distance_m}m)`, sx(i), h - 10);
    });

    const plotTrend = (vals, maxV, color, fmt) => {
      ctx.save(); ctx.strokeStyle = color; ctx.fillStyle = color; ctx.lineWidth = 2.4; ctx.beginPath();
      vals.forEach((v, i) => {
        const x = sx(i), y = pad.t + ph - (Math.min(maxV, v) / maxV) * ph;
        if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
      });
      ctx.stroke();
      vals.forEach((v, i) => {
        const x = sx(i), y = pad.t + ph - (Math.min(maxV, v) / maxV) * ph;
        ctx.beginPath(); ctx.arc(x, y, 4.5, 0, Math.PI * 2); ctx.fill();
        ctx.font = 'bold 11px ui-monospace, monospace'; ctx.textAlign = 'center';
        ctx.fillText(fmt(v), x, Math.max(pad.t + 12, y - 9));
      });
      ctx.restore();
    };
    if ($('chkTrWatts').checked) plotTrend(chrono.map(r => r.summary.avg_watts || 0), maxW, '#38bdf8', v => `${v}W`);
    if ($('chkTrSmooth').checked) plotTrend(chrono.map(r => r.biomechanics.smooth_rate_pct || 0), 100, '#34d399', v => `${v}%`);
    if ($('chkTrScore').checked) plotTrend(chrono.map(r => {
      const ai = resolveActiveCoach(r).ai || {};
      return (ai.scores && ai.scores.overall) || r.scores_baseline?.overall || 0;
    }), 100, '#fbbf24', v => `${v}分`);
    if ($('chkTrEff').checked) plotTrend(chrono.map(r => (r.summary.watts_per_hr || 0) * 100), 220, '#a78bfa', v => `${(v / 100).toFixed(2)}`);
  }

  function renderCoach() {
    $('badgeCount').textContent = `已加载 ${S.reports.length} 场训练`;
    renderSidebar();
    if (S.activeTab !== 'coach') return;
    if (coach.view === 'trends') {
      $('trendsView').classList.remove('hidden');
      $('sessionView').classList.add('hidden');
      renderTrends();
    } else {
      $('trendsView').classList.add('hidden');
      $('sessionView').classList.remove('hidden');
      renderSession();
    }
  }

  // --- Gemini Direct Analysis Modal ---
  async function runGeminiAnalysis(withApi = true) {
    const srcMode = $('selGeminiSource').value;
    let rep = null;
    if (srcMode === 'current') {
      rep = S.getSelectedReport();
      if (!rep) { $('geminiStatus').textContent = '当前没有选中的场次，请切到「选择本地原始 JSON」或先拉取数据。'; return; }
      rep = JSON.parse(JSON.stringify(rep));
      $('geminiStatus').textContent = `1/3 已载入当前场次 ${rep.session_id} (${rep.summary?.distance_m || 0}m)...`;
    } else {
      const jsonFile = $('inpRawJson').files[0];
      if (!jsonFile) { $('geminiStatus').textContent = '请先选择 pf550_curves_*.json / pf550_ble_*.json 文件。'; return; }
      const logFile = $('inpRawLog').files[0];
      $('geminiStatus').textContent = '1/3 正在本地提取定量生物力学与分段特征...';
      const rawObj = JSON.parse(await jsonFile.text());
      const logText = logFile ? await logFile.text() : '';
      rep = S.extractLocalReportFromRaw(rawObj, jsonFile.name, logText);
    }

    if (!withApi) {
      S.upsertReport(rep, true);
      $('geminiStatus').textContent = '已完成本地量化提取并加载！';
      $('geminiModal').style.display = 'none';
      return;
    }

    const apiKey = $('inpGeminiKey').value.trim();
    if (!apiKey) { $('geminiStatus').textContent = '请填写 Gemini API Key，或点击「仅本地量化预览」。'; return; }
    localStorage.setItem('pf550_gemini_key', apiKey);
    const model = $('selGeminiModel').value;

    const compactPayload = {
      session_id: rep.session_id, date: rep.date,
      summary: rep.summary, biomechanics: rep.biomechanics,
      splits: rep.splits, firmware_health: rep.firmware_health,
      notable_strokes: (rep.featured_curves || []).map(c => ({ role: c.role, id: c.id, watts: c.watts, spm: c.spm, dip_pct: c.max_dip_pct, dip_pos_pct: c.max_dip_pos_pct, rms: c.mid_rms_pct, interp: c.interp }))
    };

    const edMode = $('selGeminiEdition') ? $('selGeminiEdition').value : 'both';
    const singleSchema = `{
  "engine": "Gemini (${model})",
  "headline": "一句话总结本次训练核心表现（<=28字）",
  "executive_summary": "3~4句总评，结合功率、配速、心率与曲线形态",
  "scores": { "overall": 0-100, "catch": 0-100, "smoothness": 0-100, "pacing": 0-100, "efficiency": 0-100 },
  "strengths": ["亮点1（带具体数字）", "亮点2", "亮点3"],
  "focus_areas": ["改进点1（带具体桨号与行程%）", "改进点2"],
  "next_session_drills": ["下次训练具体练习1", "具体练习2", "具体练习3"],
  "pacing_analysis": "2~3句分段与心率飘移分析",
  "biomechanics_analysis": "2~3句力曲线与凹陷位置根因分析",
  "firmware_assessment": "1~2句硬件与蓝牙链路健康评价"
}`;
    const prompt = edMode === 'both'
      ? `你是专业赛艇/划船机生物力学教练兼嵌入式链路诊断顾问。请严格依据下方 JSON 定量指标，同时输出「常规教练版（standard：建设性、鼓励与改进并重）」和「严肃教练版（strict：竞技队内考核硬标准、零客套直击停桨/心率漂移/凹陷与效率衰减）」两版中文复盘报告，必须返回纯 JSON（不要 markdown 代码块）：
{
  "standard": ${singleSchema.replace(`Gemini (${model})`, `Gemini (${model})`)},
  "strict": ${singleSchema.replace(`Gemini (${model})`, `Gemini (${model}) (Strict)`)}
}
输入数据：\n${JSON.stringify(compactPayload)}`
      : `你是专业赛艇/划船机生物力学教练兼嵌入式链路诊断顾问（本次请采用${edMode === 'strict' ? '严肃竞技队内考核视角，零客套严扣分直击硬伤' : '常规建设性教练视角'}）。请严格依据下方 JSON 定量指标，输出纯 JSON（不要 markdown 代码块）的中文复盘报告，schema 必须精确匹配：
${singleSchema.replace(`Gemini (${model})`, edMode === 'strict' ? `Gemini (${model}) (Strict)` : `Gemini (${model})`)}
输入数据：\n${JSON.stringify(compactPayload)}`;

    $('geminiStatus').textContent = `2/3 正在请求 ${model} 生成教练复盘（约 3~8 秒）...`;
    try {
      const resp = await fetch(`https://generativelanguage.googleapis.com/v1beta/models/${encodeURIComponent(model)}:generateContent?key=${encodeURIComponent(apiKey)}`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({
          contents: [{ parts: [{ text: prompt }] }],
          generationConfig: { responseMimeType: 'application/json', temperature: 0.3 }
        })
      });
      if (!resp.ok) throw new Error(`HTTP ${resp.status}: ${(await resp.text()).slice(0, 200)}`);
      const data = await resp.json();
      const txt = data?.candidates?.[0]?.content?.parts?.[0]?.text || '';
      const parsed = JSON.parse(txt.replace(/^```json\s*|\s*```$/g, '').trim());
      const curEd = getReportEditions(rep);
      if (parsed && (parsed.standard || parsed.strict)) {
        if (parsed.standard) curEd.standard = parsed.standard;
        if (parsed.strict) curEd.strict = parsed.strict;
      } else {
        const k = edMode === 'strict' ? 'strict' : 'standard';
        curEd[k] = parsed;
      }
      rep.ai_coach_editions = curEd;
      rep.ai_coach = curEd.standard || curEd.strict || parsed;
      S.upsertReport(rep, true);
      $('geminiStatus').textContent = '3/3 分析完成！已加载到主看板（建议点「导出当前报告」归档到 tools/coach_reports/）。';
      S.showToast('Gemini AI 复盘点评已生成');
      setTimeout(() => { $('geminiModal').style.display = 'none'; }, 700);
    } catch (e) {
      $('geminiStatus').textContent = `调用失败：${e.message}`;
    }
  }

  // --- Wire Events ---
  $('tabEditionStd').onclick = () => setPreferredEdition('standard');
  $('tabEditionStrict').onclick = () => setPreferredEdition('strict');

  $('btnViewSession').onclick = () => {
    coach.view = 'session';
    $('btnViewSession').classList.add('active-tab');
    $('btnViewTrends').classList.remove('active-tab');
    renderCoach();
  };
  $('btnViewTrends').onclick = () => {
    coach.view = 'trends';
    $('btnViewTrends').classList.add('active-tab');
    $('btnViewSession').classList.remove('active-tab');
    renderCoach();
  };

  // Workflow Guide toggle + copy helpers
  const setGuideVisible = show => {
    $('coachGuideCard').classList.toggle('hidden', !show);
    $('btnToggleGuide').classList.toggle('active-pill', show);
    try { localStorage.setItem('pf550_show_guide', show ? '1' : '0'); } catch {}
  };
  setGuideVisible((localStorage.getItem('pf550_show_guide') || '1') !== '0');
  $('btnToggleGuide').onclick = () => setGuideVisible($('coachGuideCard').classList.contains('hidden'));
  $('btnHideGuide').onclick = () => setGuideVisible(false);
  $('btnCopyGdrivePath').onclick = () => S.copyText(S.GDRIVE_DIR, '已复制 Google Drive 中转目录路径');
  $('btnCopyAgyPrompt').onclick = () => S.copyText(S.AGY_PROMPT, '已复制标准 AI 分析提示词，可直接粘贴给 Antigravity');

  // Cross-tab bridge: Inspect featured stroke directly in Force Curve Lab
  $('btnInspectIssueInLab').onclick = () => {
    const r = S.getSelectedReport();
    if (!r) return;
    const featured = r.featured_curves || [];
    const issues = featured.filter(c => c.role === 'issue' || c.role === 'interpolated');
    const exemplars = featured.filter(c => c.role === 'exemplar');
    const target = issues[Number($('selIssue').value)] || exemplars[Number($('selExemplar').value)];
    if (!target) return S.showToast('当前报告暂无可查看的精选桨曲线');

    // Prefer full dataset matching this reportId, otherwise fallback to rep_<id>
    const fullDs = S.datasets.find(d => d.reportId === r.session_id && !d.id.startsWith('rep_'));
    const featDs = S.datasets.find(d => d.id === `rep_${r.session_id}`);
    const ds = fullDs || featDs;
    if (!ds) return S.showToast('未找到该场次对应的实验室曲线集');
    S.switchTab('lab', { datasetId: ds.id, strokeId: target.id });
    S.showToast(`已在力曲线实验室定位到 #${target.id} 桨`);
  };

  ['chkPgW', 'chkPgHr', 'chkPgSpm', 'chkPgDip'].forEach(id => {
    $(id).onchange = () => { const r = S.getSelectedReport(); if (r) drawProgressionChart(r); };
  });
  ['selExemplar', 'selIssue', 'chkCmpIdeal', 'chkCmpErg', 'chkCmpTop50'].forEach(id => {
    $(id).onchange = () => { const r = S.getSelectedReport(); if (r) drawCompareChart(r); };
  });
  ['chkTrWatts', 'chkTrSmooth', 'chkTrScore', 'chkTrEff'].forEach(id => {
    $(id).onchange = () => renderTrends();
  });

  $('btnOpenGemini').onclick = () => {
    $('inpGeminiKey').value = localStorage.getItem('pf550_gemini_key') || '';
    $('geminiModal').style.display = 'flex';
  };
  $('btnCloseGemini').onclick = () => { $('geminiModal').style.display = 'none'; };
  $('selGeminiSource').onchange = ev => {
    $('geminiFileFields').classList.toggle('hidden', ev.target.value !== 'file');
  };
  $('btnRunGemini').onclick = () => runGeminiAnalysis(true);
  $('btnRunQuantOnly').onclick = () => runGeminiAnalysis(false);

  $('btnImportReport').onclick = () => $('globalFileInput').click();
  $('btnExportReport').onclick = () => {
    const r = S.getSelectedReport();
    if (!r) return alert('当前没有可导出的报告。');
    S.downloadBlob(new Blob([JSON.stringify(r, null, 2)], { type: 'application/json' }), `report_${r.session_id}.json`);
    S.showToast(`已导出 report_${r.session_id}.json`);
  };

  S.on('reports-changed', () => renderCoach());
  S.on('tab-changed', ({ tab }) => {
    if (tab === 'coach') requestAnimationFrame(() => renderCoach());
  });
  window.addEventListener('resize', () => { if (S.activeTab === 'coach') renderCoach(); });
})();
