/* PF550_Z Studio — Tab 3: Multi-Sport AI Coach Hub (划船 / 骑行 / 跑步 / 游泳 / 综合复盘) */
(() => {
  'use strict';
  const S = window.PFStudio;
  const $ = S.$;

  const SPORT_META = {
    rowing: {
      icon: '🚣', name: '划船', tag: 'rowing', color: '#38bdf8',
      subscores: [
        ['catch', '抓水 Catch', '#38bdf8'],
        ['smoothness', '连贯 Smooth', '#34d399'],
        ['pacing', '配速 Pacing', '#fbbf24'],
        ['efficiency', '效率 Power', '#a78bfa'],
      ],
    },
    cycling: {
      icon: '🚴', name: '骑行', tag: 'cycling', color: '#fbbf24',
      subscores: [
        ['power_discipline', '配功稳态 VI', '#fbbf24'],
        ['aerobic_efficiency', '有氧效率 EF', '#34d399'],
        ['cadence_control', '踏频控制', '#38bdf8'],
        ['pacing', '分段节奏', '#a78bfa'],
      ],
    },
    running: {
      icon: '🏃', name: '跑步', tag: 'running', color: '#34d399',
      subscores: [
        ['pacing', '配速策略', '#38bdf8'],
        ['aerobic_efficiency', 'Pa:Hr 脱钩', '#34d399'],
        ['cadence_form', '步频跑姿', '#fbbf24'],
        ['zone_discipline', '心率纪律', '#a78bfa'],
      ],
    },
    swimming: {
      icon: '🏊', name: '游泳', tag: 'swimming', color: '#22d3ee',
      subscores: [
        ['efficiency', 'SWOLF 效率', '#22d3ee'],
        ['pacing', '配速衰减', '#38bdf8'],
        ['stroke_stability', '划水稳定', '#34d399'],
        ['density', '游休密度', '#a78bfa'],
      ],
    },
    other: {
      icon: '🏅', name: '其他', tag: 'other', color: '#fb923c',
      subscores: [
        ['zone_control', '心率区间', '#34d399'],
        ['duration_volume', '时长消耗', '#fb923c'],
        ['hr_stability', '心率稳定', '#38bdf8'],
        ['recovery_fit', '恢复适配', '#a78bfa'],
      ],
    },
    overall: {
      icon: '🧭', name: '综合复盘', tag: 'overall', color: '#a78bfa',
      subscores: [
        ['load_balance', '负荷平衡', '#38bdf8'],
        ['recovery', '恢复质量', '#34d399'],
        ['polarization', '强度分布', '#fbbf24'],
        ['consistency', '多项目节律', '#a78bfa'],
      ],
    },
  };

  const coach = {
    view: 'session',
    sportFilter: 'all',
    searchQuery: '',
    unreviewedOnly: false,
    preferredEdition: (() => {
      try { return localStorage.getItem('pf550_coach_edition') === 'strict' ? 'strict' : 'standard'; }
      catch { return 'standard'; }
    })(),
    progGeo: null,
  };

  function getSport(r) {
    const sp = String((r && r.sport) || 'rowing').toLowerCase();
    return SPORT_META[sp] ? sp : 'rowing';
  }

  function parseIsoWithTz(s) {
    const str = String(s || '').trim();
    if (!str || !/(?:Z|[+-]\d{2}:?\d{2})$/i.test(str)) return null;
    const d = new Date(str);
    return Number.isNaN(d.getTime()) ? null : d;
  }

  function fmtLocalYmd(d) {
    if (!(d instanceof Date) || Number.isNaN(d.getTime())) return '';
    return `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`;
  }

  function fmtLocalHm(d) {
    if (!(d instanceof Date) || Number.isNaN(d.getTime())) return '';
    return `${String(d.getHours()).padStart(2, '0')}:${String(d.getMinutes()).padStart(2, '0')}`;
  }

  function resolveStudioReportTime(r) {
    if (!r) return { ymd: '', hm: '', tooltip: '' };
    if (getSport(r) === 'overall') {
      return { ymd: String(r.date || '').slice(0, 10), hm: '', tooltip: `${r.date || ''} ${r.time_range || ''}`.trim() };
    }
    const startDt = parseIsoWithTz(r.started_at);
    if (startDt) {
      const ymd = fmtLocalYmd(startDt);
      const hm = fmtLocalHm(startDt);
      return { ymd, hm, tooltip: `${ymd} ${hm}${r.time_range ? ' · ' + r.time_range : ''}`.trim() };
    }
    let ymd = String(r.date || '').slice(0, 10);
    let hm = '';
    const tr = String(r.time_range || '').trim();
    if (tr && !/[–~]/.test(tr) && !/\d{2}:\d{2}(?::\d{2})?\s*-\s*\d{2}:\d{2}/.test(tr)) {
      const mWall = tr.match(/^(\d{2}:\d{2})(?::\d{2})?(?:\s|\(|$)/);
      if (mWall) hm = mWall[1];
    }
    if (!hm) {
      const srcJson = (r.source_files && r.source_files.json) || '';
      const mFn = String(srcJson).match(/_(\d{8})_(\d{2})(\d{2})\d{2}\.json/i);
      if (mFn) hm = `${mFn[2]}:${mFn[3]}`;
    }
    if (!hm) {
      const expDt = parseIsoWithTz(r.exported_at);
      if (expDt) {
        hm = fmtLocalHm(expDt);
        if (!ymd) ymd = fmtLocalYmd(expDt);
      } else {
        const mExp = String(r.exported_at || '').match(/T(\d{2}):(\d{2})/);
        if (mExp) hm = `${mExp[1]}:${mExp[2]}`;
      }
    }
    return { ymd, hm, tooltip: `${ymd || r.date || ''} ${hm || ''}${r.time_range ? ' · ' + r.time_range : ''}`.trim() };
  }

  function parseLocalYmdHmMs(ymd, hm) {
    const mDate = String(ymd || '').trim().match(/^(\d{4})-(\d{2})-(\d{2})/);
    if (!mDate) return 0;
    const mHm = String(hm || '').trim().match(/^(\d{2}):(\d{2})(?::(\d{2}))?/);
    const d = new Date(
      Number(mDate[1]),
      Number(mDate[2]) - 1,
      Number(mDate[3]),
      mHm ? Number(mHm[1]) : 0,
      mHm ? Number(mHm[2]) : 0,
      mHm && mHm[3] ? Number(mHm[3]) : 0
    );
    return Number.isNaN(d.getTime()) ? 0 : d.getTime();
  }

  function getReportSortMs(r) {
    if (!r) return 0;
    const ymd = String(r.date || '').slice(0, 10);
    if (getSport(r) === 'overall') {
      const tEnd = parseLocalYmdHmMs(ymd, '23:59:59');
      if (tEnd) return tEnd;
      const expDt = parseIsoWithTz(r.exported_at);
      return expDt ? expDt.getTime() : 0;
    }
    const startDt = parseIsoWithTz(r.started_at);
    if (startDt) return startDt.getTime();
    const tr = String(r.time_range || '').trim();
    if (ymd && tr && !/[–~]/.test(tr) && !/\d{2}:\d{2}(?::\d{2})?\s*-\s*\d{2}:\d{2}/.test(tr)) {
      const mWall = tr.match(/^(\d{2}:\d{2}(?::\d{2})?)(?:\s|\(|$)/);
      if (mWall) {
        const tWall = parseLocalYmdHmMs(ymd, mWall[1]);
        if (tWall) return tWall;
      }
    }
    const expDt = parseIsoWithTz(r.exported_at);
    if (expDt) return expDt.getTime();
    return parseLocalYmdHmMs(ymd, '00:00');
  }

  function getFilteredReports() {
    let list = coach.sportFilter === 'all' ? S.reports.slice() : S.reports.filter(r => getSport(r) === coach.sportFilter);
    if (coach.unreviewedOnly) {
      list = list.filter(r => {
        const res = resolveActiveCoach(r);
        return !res.hasStd || !res.hasStrict;
      });
    }
    const q = String(coach.searchQuery || '').trim().toLowerCase();
    if (q) {
      list = list.filter(r => {
        const ed = getReportEditions(r);
        const hay = [
          r.session_id,
          r.date,
          r.activity_name,
          r.sport,
          r.sport_label,
          ed.standard && ed.standard.headline,
          ed.standard && ed.standard.executive_summary,
          ed.strict && ed.strict.headline,
          ed.strict && ed.strict.executive_summary,
        ].filter(Boolean).join(' ').toLowerCase();
        return hay.includes(q);
      });
    }
    list.sort((a, b) => (getReportSortMs(b) - getReportSortMs(a)) || String(b.session_id || '').localeCompare(String(a.session_id || '')));
    return list;
  }

  function buildReportMarkdown(r) {
    if (!r) return '';
    const sp = getSport(r);
    const sm = SPORT_META[sp];
    const ed = getReportEditions(r);
    const lines = [];
    const title = r.activity_name || r.session_id || '训练复盘';
    lines.push(`# ${sm.icon} ${title}`);
    lines.push('');
    lines.push(`- **Session ID**: \`${r.session_id || '—'}\``);
    lines.push(`- **日期**: ${r.date || '—'}`);
    lines.push(`- **项目**: ${r.sport_label || sm.name}`);
    if (r.data_source) lines.push(`- **数据来源**: ${r.data_source}`);
    lines.push('');

    const kpis = buildSportKpis(r, sp);
    if (kpis && kpis.length) {
      lines.push('## 核心指标');
      lines.push('');
      lines.push('| 指标 | 数值 | 说明 |');
      lines.push('| --- | --- | --- |');
      kpis.forEach(([k, v, sub]) => {
        lines.push(`| ${k} | **${String(v).replace(/<[^>]+>/g, '')}** | ${String(sub || '').replace(/<[^>]+>/g, '')} |`);
      });
      lines.push('');
    }

    const splits = r.splits || [];
    if (splits.length) {
      lines.push('## 分段概览');
      lines.push('');
      if (sp === 'rowing') {
        lines.push('| 分段 | 桨数 | 均桨频 | 均功率 | 均配速 | 均心率 | 效率 W/bpm |');
        lines.push('| --- | --- | --- | --- | --- | --- | --- |');
        splits.forEach(x => lines.push(`| ${x.label} | ${x.strokes} | ${x.avg_spm} | ${x.avg_watts} W | ${x.avg_pace_str} | ${x.avg_hr || '—'} | ${x.watts_per_hr || '—'} |`));
      } else {
        splits.slice(0, 20).forEach(x => {
          const desc = [x.distance_km ? `${x.distance_km} km` : '', x.duration_str || '', x.avg_watts ? `${x.avg_watts} W` : '', x.pace_str || '', x.avg_hr ? `${x.avg_hr} bpm` : ''].filter(Boolean).join(' · ');
          lines.push(`- **${x.label || '分段'}**: ${desc}`);
        });
      }
      lines.push('');
    }

    const renderEd = (label, ai) => {
      if (!ai) return;
      lines.push(`## ${label}`);
      lines.push('');
      if (ai.headline) lines.push(`> **${ai.headline}**`);
      if (ai.engine) lines.push(`- 引擎：${ai.engine}`);
      if (ai.scores && ai.scores.overall !== undefined) {
        lines.push(`- 综合评分：**${ai.scores.overall}**`);
      }
      lines.push('');
      if (ai.executive_summary) {
        lines.push(ai.executive_summary);
        lines.push('');
      }
      const addList = (heading, arr) => {
        if (!Array.isArray(arr) || !arr.length) return;
        lines.push(`### ${heading}`);
        arr.forEach(it => lines.push(`- ${it}`));
        lines.push('');
      };
      addList('亮点表现', ai.strengths);
      addList('改进重点', ai.focus_areas);
      addList('下次训练处方', ai.next_session_drills);
      if (ai.pacing_analysis) {
        lines.push('### 配速 / 节奏分析');
        lines.push(ai.pacing_analysis);
        lines.push('');
      }
      if (ai.biomechanics_analysis) {
        lines.push('### 生物力学 / 技术分析');
        lines.push(ai.biomechanics_analysis);
        lines.push('');
      }
      if (ai.firmware_assessment) {
        lines.push('### 固件与链路健康');
        lines.push(ai.firmware_assessment);
        lines.push('');
      }
    };

    if (ed.standard) renderEd('💬 常规教练版', ed.standard);
    if (ed.strict) renderEd('🔥 严肃教练版', ed.strict);
    if (!ed.standard && !ed.strict) {
      lines.push('> 当前报告暂无 AI 点评（仅含确定性量化指标）。');
    }
    lines.push('');
    return lines.join('\n');
  }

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

  function fmtVal(v, suffix = '', fallback = '—') {
    if (v === null || v === undefined || v === '' || Number.isNaN(v)) return fallback;
    return `${v}${suffix}`;
  }

  function updateSportCounts() {
    const counts = { all: S.reports.length, rowing: 0, cycling: 0, running: 0, swimming: 0, other: 0, overall: 0 };
    for (const r of S.reports) {
      const sp = getSport(r);
      counts[sp] = (counts[sp] || 0) + 1;
    }
    $('cntSportAll').textContent = counts.all;
    $('cntSportRowing').textContent = counts.rowing;
    $('cntSportCycling').textContent = counts.cycling;
    $('cntSportRunning').textContent = counts.running;
    $('cntSportSwimming').textContent = counts.swimming;
    if ($('cntSportOther')) $('cntSportOther').textContent = counts.other;
    $('cntSportOverall').textContent = counts.overall;

    document.querySelectorAll('#sportFilterBar .sport-chip').forEach(btn => {
      btn.classList.toggle('active', btn.dataset.sport === coach.sportFilter);
    });
  }

  function sidebarMetaHtml(r) {
    const sp = getSport(r);
    const s = r.summary || {}, b = r.biomechanics || {}, m = r.sport_metrics || {};
    if (sp === 'rowing') {
      return `<span><b>${s.distance_m || 0}m</b> (${s.duration_str || '—'})</span>
              <span>${s.avg_watts || 0}W</span>
              <span>${s.avg_spm || 0}spm</span>
              <span>光滑 ${b.smooth_rate_pct || 0}%</span>`;
    }
    if (sp === 'cycling') {
      return `<span><b>${s.distance_km ?? ((s.distance_m || 0) / 1000).toFixed(1)}km</b> (${s.duration_str || '—'})</span>
              <span>${s.normalized_power ? `NP ${s.normalized_power}W` : (s.avg_watts ? `${s.avg_watts}W` : `${s.avg_speed_kmh || 0}km/h`)}</span>
              ${m.vi || m.variability_index ? `<span>VI ${m.variability_index}</span>` : ''}
              ${s.avg_hr ? `<span>HR ${s.avg_hr}</span>` : ''}`;
    }
    if (sp === 'running') {
      return `<span><b>${s.distance_km ?? ((s.distance_m || 0) / 1000).toFixed(2)}km</b> (${s.duration_str || '—'})</span>
              <span>${s.avg_pace_str || '—'}/km</span>
              ${s.avg_cadence_spm ? `<span>${Math.round(s.avg_cadence_spm)}spm</span>` : ''}
              ${s.avg_hr ? `<span>HR ${s.avg_hr}</span>` : ''}`;
    }
    if (sp === 'swimming') {
      return `<span><b>${s.distance_m || 0}m</b> (${s.duration_str || '—'})</span>
              <span>${s.avg_pace_str || '—'}/100m</span>
              ${s.avg_swolf ? `<span>SWOLF ${s.avg_swolf}</span>` : ''}
              ${m.swim_rest_density_pct ? `<span>密度 ${m.swim_rest_density_pct}%</span>` : ''}`;
    }
    if (sp === 'other') {
      const sub = s.activity_subtype || m.activity_subtype || '其他运动';
      const dist = (s.distance_m || 0) >= 200 ? `<span><b>${s.distance_km ?? ((s.distance_m || 0) / 1000).toFixed(2)}km</b></span>` : '';
      return `<span><b>${sub.split(' ')[0]}</b> (${s.duration_str || '—'})</span>
              ${dist}
              ${s.avg_hr ? `<span>HR ${s.avg_hr}</span>` : ''}
              ${s.calories ? `<span>${s.calories}kcal</span>` : ''}`;
    }
    return `<span><b>${s.window_days || 14}天</b> • ${s.total_sessions || 0}场</span>
            <span>${s.total_hours || 0}h</span>
            ${s.tsb !== null && s.tsb !== undefined ? `<span>TSB ${s.tsb}</span>` : ''}
            ${s.training_load ? `<span>Load ${s.training_load}</span>` : ''}`;
  }

  function renderSidebar() {
    updateSportCounts();
    const list = getFilteredReports();
    const el = $('sessionList');
    const titleMeta = SPORT_META[coach.sportFilter];
    $('sidebarListTitle').textContent = titleMeta ? `${titleMeta.icon} ${titleMeta.name}记录库` : '全项训练记录库';

    if (!list.length) {
      const hint = coach.sportFilter === 'rowing'
        ? '切到 <b>📡 设备与日志采集</b> 拉取离线日志，或在 Antigravity 中说「分析最新划船日志」。'
        : coach.sportFilter === 'overall'
          ? '在 Antigravity 中说「帮我做近 14 天整体耐力复盘」，或运行 <code>.\\tools\\dev.ps1 sport-overall</code>。'
          : `暂无${titleMeta ? titleMeta.name : ''}复盘报告。<br><br>在 Antigravity 中说「分析我最新的${titleMeta ? titleMeta.name : '训练'}」，或运行 <code>.\\tools\\dev.ps1 sport-extract -Sport ${coach.sportFilter === 'all' ? 'cycling' : coach.sportFilter} -Latest</code>。`;
      el.innerHTML = `<div class="muted" style="padding:18px 8px; text-align:center;">${hint}</div>`;
      return;
    }

    if (!list.some(r => r.session_id === S.selectedReportId)) {
      S.selectedReportId = list[0].session_id;
    }

    el.innerHTML = list.map(r => {
      const sp = getSport(r);
      const sm = SPORT_META[sp];
      const fw = r.firmware_health || {};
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
      const extraTag = sp === 'rowing' && fw.available
        ? (fw.gap_strokes > 0 ? `<span class="pill ok" style="padding:0 5px;font-size:10px;">插值${fw.gap_strokes}桨</span>` : `<span class="pill ok" style="padding:0 5px;font-size:10px;">0丢片</span>`)
        : (r.data_source ? `<span class="pill" style="padding:0 5px;font-size:10px;">${r.data_source}</span>` : '');

      const dtInfo = resolveStudioReportTime(r);
      const dateLbl = dtInfo.ymd ? `${dtInfo.ymd}${dtInfo.hm ? ' ' + dtInfo.hm : ''}` : (r.session_id || '');
      return `
        <div class="sess-item ${active}" data-sid="${r.session_id}" data-sport="${sp}"${sp === 'rowing' ? ' title="双击跳转到力曲线实验室查看逐桨数据"' : ''}>
          <div class="sess-top">
            <span class="sess-date" title="${String(dtInfo.tooltip || '').replace(/"/g, '&quot;')}"><span class="sport-tag ${sm.tag}" style="margin-right:4px;">${sm.icon} ${sm.name}</span>${dateLbl}</span>
            <span class="sess-score" style="color:${getScoreColor(sc)}">${sc} 分</span>
          </div>
          <div class="sess-meta">${sidebarMetaHtml(r)}</div>
          <div style="display:flex; flex-wrap:wrap; gap:5px; margin-top:5px;">${eng}${extraTag}</div>
          ${ai.headline ? `<div class="sess-headline">${ai.headline}</div>` : (r.activity_name ? `<div class="sess-headline muted">${r.activity_name}</div>` : '')}
        </div>`;
    }).join('');

    if (!el._delegatedClicks) {
      el._delegatedClicks = true;
      el.addEventListener('click', ev => {
        const node = ev.target && ev.target.closest ? ev.target.closest('.sess-item') : null;
        if (!node || !el.contains(node)) return;
        S.selectedReportId = node.dataset.sid;
        coach.view = 'session';
        $('btnViewSession').classList.add('active-tab');
        $('btnViewTrends').classList.remove('active-tab');
        el.querySelectorAll('.sess-item').forEach(n => n.classList.toggle('active', n === node));
        $('trendsView').classList.add('hidden');
        $('sessionView').classList.remove('hidden');
        renderSession();
      });
      el.addEventListener('dblclick', ev => {
        const node = ev.target && ev.target.closest ? ev.target.closest('.sess-item') : null;
        if (!node || !el.contains(node) || node.dataset.sport !== 'rowing') return;
        ev.preventDefault();
        const sid = node.dataset.sid;
        S.selectedReportId = sid;
        el.querySelectorAll('.sess-item').forEach(n => n.classList.toggle('active', n === node));
        const fullDs = S.datasets.find(d => d.reportId === sid && !d.id.startsWith('rep_'));
        const featDs = S.datasets.find(d => d.id === `rep_${sid}`);
        const ds = fullDs || featDs;
        if (!ds) {
          return S.showToast('未找到该场次对应的实验室曲线集，请先在「设备与日志采集」或「力曲线实验室」导入原始 JSON');
        }
        S.switchTab('lab', { datasetId: ds.id });
        S.showToast(`已跳转到力曲线实验室查看 ${sid} 逐桨数据`);
      });
    }
  }

  function buildSportKpis(r, sp) {
    const s = r.summary || {}, b = r.biomechanics || {}, m = r.sport_metrics || {};
    if (sp === 'rowing') {
      const dipD = b.dip_distribution || {};
      return [
        ['总距离 / 时长', `${s.distance_m || 0} m`, `${s.duration_str || '—'} • ${s.stroke_count || 0} 桨`, 'var(--text)'],
        ['平均配速 /500m', s.avg_pace_str || '—', `最快配速 ${s.best_pace_str || '—'}`, 'var(--accent)'],
        ['平均 / 峰值功率', `${s.avg_watts || 0} W`, `最高 ${s.max_watts || 0} W • 阻力 ${s.avg_drag || '—'}`, 'var(--emerald)'],
        ['平均桨频 / 步幅', `${s.avg_spm || 0} spm`, `每桨走距 ${s.meters_per_stroke || 0} m`, 'var(--text)'],
        ['心率 / 功率效率', s.avg_hr ? `${s.avg_hr} / ${s.max_hr} bpm` : '无心率', s.watts_per_hr ? `效率 ${s.watts_per_hr} W/bpm` : '未连心率带', 'var(--coral)'],
        ['光滑单峰率', `${b.smooth_rate_pct || 0}%`, `光滑 ${dipD.clean_lt1 || 0} / 轻凹 ${dipD.mild_1_3 || 0} / 深凹 ${(dipD.mod_3_6 || 0) + (dipD.deep_ge6 || 0)}`, 'var(--emerald)'],
        ['峰值位置 / 峰均比', `${b.avg_peak_pos_pct || 0}%`, `峰均比 ${b.avg_peak_avg_ratio || 0} • 抓水至50%仅 ${b.avg_catch_to_50_pct || 0}%`, 'var(--amber)'],
        ['中段波动 RMS', `${b.avg_mid_rms_pct || 0}%`, `空拉滑桨 ${b.slip_strokes || 0} 桨 • 凹陷均位 ${b.avg_dip_pos_pct ? b.avg_dip_pos_pct + '%' : '无'}`, 'var(--violet)'],
      ];
    }
    if (sp === 'cycling') {
      return [
        ['骑行距离 / 时长', `${s.distance_km ?? 0} km`, `${s.duration_str || '—'} • 爬升 ${fmtVal(m.elevation_gain_m, ' m')}`, 'var(--text)'],
        ['均功 / 标准化功率 NP', `${fmtVal(s.avg_watts, ' W')} / ${fmtVal(s.normalized_power, ' W')}`, `峰值 ${fmtVal(s.max_watts, ' W')} • VI ${fmtVal(m.variability_index)}`, 'var(--amber)'],
        ['强度系数 IF / 负荷 TSS', `${fmtVal(m.intensity_factor)} / ${fmtVal(m.tss)}`, m.ftp ? `参考 FTP ${m.ftp} W` : '基于功率/心率负荷', 'var(--accent)'],
        ['平均 / 最高速度', `${fmtVal(s.avg_speed_kmh, ' km/h')}`, `最高 ${fmtVal(s.max_speed_kmh, ' km/h')}`, 'var(--text)'],
        ['平均 / 峰值心率', s.avg_hr ? `${s.avg_hr} / ${s.max_hr || '—'} bpm` : '无心率', `消耗 ${fmtVal(s.calories, ' kcal')}`, 'var(--coral)'],
        ['有氧效率 EF / 脱钩', fmtVal(m.ef, ' W/bpm'), `Pw:Hr 脱钩 ${m.decoupling_pct !== null && m.decoupling_pct !== undefined ? m.decoupling_pct + '%' : '—'}`, 'var(--emerald)'],
        ['平均踏频 / 稳定度', fmtVal(m.avg_cadence, ' rpm'), `最高 ${fmtVal(m.max_cadence, ' rpm')} • 标准差 ${fmtVal(m.cadence_std)}`, 'var(--accent)'],
        ['空踩滑行 / 左右平衡', fmtVal(m.coasting_pct, '%'), m.lr_balance ? `左右平衡 ${m.lr_balance}%` : '零功率滑行占比', 'var(--violet)'],
      ];
    }
    if (sp === 'running') {
      const stratMap = { negative: '负配速（后程加速）', even: '匀速稳定', positive_fade: '正配速掉速' };
      return [
        ['跑步距离 / 时长', `${s.distance_km ?? 0} km`, `${s.duration_str || '—'} • 爬升 ${fmtVal(m.elevation_gain_m, ' m')}`, 'var(--text)'],
        ['平均配速 / GAP', `${s.avg_pace_str || '—'} /km`, `坡度调整 GAP ${m.gap_str || '—'} • 最快 ${s.best_pace_str || '—'}`, 'var(--accent)'],
        ['平均 / 峰值心率', s.avg_hr ? `${s.avg_hr} / ${s.max_hr || '—'} bpm` : '无心率', `训练负荷 ${fmtVal(s.training_load)} • ${fmtVal(s.calories, ' kcal')}`, 'var(--coral)'],
        ['有氧效率 / Pa:Hr 脱钩', fmtVal(m.ef_speed_hr, ' m/beat'), `有氧脱钩 ${m.decoupling_pct !== null && m.decoupling_pct !== undefined ? m.decoupling_pct + '%' : '—'}`, 'var(--emerald)'],
        ['平均步频 / 步幅', fmtVal(m.avg_cadence_spm, ' spm'), `步幅 ${fmtVal(m.avg_stride_m, ' m')} • 步频波动 ${fmtVal(m.cadence_std)}`, 'var(--amber)'],
        ['触地时间 GCT / 垂直振幅', fmtVal(m.gct_ms, ' ms'), `垂直振幅 ${fmtVal(m.vo_cm, ' cm')} • 步幅比 ${fmtVal(m.vr_pct, '%')}`, 'var(--violet)'],
        ['配速策略 / 后程衰减', stratMap[m.split_strategy] || '—', m.split_fade_pct !== null && m.split_fade_pct !== undefined ? `后半程变化 ${m.split_fade_pct > 0 ? '+' : ''}${m.split_fade_pct}%` : '—', m.split_strategy === 'positive_fade' ? 'var(--warn)' : 'var(--emerald)'],
        ['跑步功率 / 热量', fmtVal(m.avg_run_power, ' W'), `估算消耗 ${fmtVal(s.calories, ' kcal')}`, 'var(--text)'],
      ];
    }
    if (sp === 'swimming') {
      return [
        ['总游距 / 有效时长', `${s.distance_m || 0} m`, `有效 ${s.duration_str || '—'} / 总耗时 ${s.elapsed_str || '—'}`, 'var(--text)'],
        ['平均配速 /100m', `${s.avg_pace_str || '—'}`, `最快单趟 ${s.best_pace_str || '—'} /100m`, 'var(--accent)'],
        ['平均 / 最佳 SWOLF', fmtVal(m.avg_swolf), `最佳 ${fmtVal(m.best_swolf)} • 后程漂移 ${m.swolf_drift !== null && m.swolf_drift !== undefined ? (m.swolf_drift > 0 ? '+' : '') + m.swolf_drift : '—'}`, 'var(--emerald)'],
        ['单趟划数 / 每划走距 DPS', fmtVal(m.avg_strokes_per_length, ' 划/趟'), `DPS ${fmtVal(m.dps_m, ' m/划')} • 总划水 ${fmtVal(m.total_strokes)}`, 'var(--amber)'],
        ['游休密度 / 池边休息', fmtVal(m.swim_rest_density_pct, '%'), `池边休息 ${Math.round((m.rest_sec || 0) / 60 * 10) / 10} 分钟`, 'var(--violet)'],
        ['划频 / 泳池长度', fmtVal(m.avg_stroke_rate_spm, ' spm'), `池长 ${fmtVal(m.pool_length_m, ' m')} • 有效 ${fmtVal(m.active_lengths, ' 趟')}`, 'var(--text)'],
        ['后半程配速衰减', m.fade_pct !== null && m.fade_pct !== undefined ? `${m.fade_pct > 0 ? '+' : ''}${m.fade_pct}%` : '—', m.fade_pct > 3 ? '后程掉速明显' : '配速维持稳定', (m.fade_pct || 0) > 3 ? 'var(--warn)' : 'var(--emerald)'],
        ['平均 / 峰值心率', s.avg_hr ? `${s.avg_hr} / ${s.max_hr || '—'} bpm` : '未测心率', `负荷 ${fmtVal(s.training_load)} • ${fmtVal(s.calories, ' kcal')}`, 'var(--coral)'],
      ];
    }
    if (sp === 'other') {
      return [
        ['运动类型 / 时长', s.activity_subtype || m.activity_subtype || '其他运动', `有效时长 ${s.duration_str || '—'} • ${m.raw_type || 'Other'}`, 'var(--text)'],
        ['距离 / 爬升', (s.distance_m || 0) >= 100 ? `${s.distance_km ?? 0} km` : '室内无距', `爬升 ${fmtVal(m.elevation_gain_m, ' m')}`, 'var(--accent)'],
        ['平均速度 / 配速', m.avg_speed_kmh ? `${m.avg_speed_kmh} km/h` : '—', m.avg_pace_str && m.avg_pace_str !== '—' ? `配速 ${m.avg_pace_str} /km` : '室内器械/力量类', 'var(--text)'],
        ['平均 / 峰值心率', s.avg_hr ? `${s.avg_hr} / ${s.max_hr || '—'} bpm` : '无心率', `后半程漂移 ${m.hr_drift_pct !== null && m.hr_drift_pct !== undefined ? (m.hr_drift_pct > 0 ? '+' : '') + m.hr_drift_pct + '%' : '—'}`, 'var(--coral)'],
        ['Z1–Z2 低强占比', fmtVal(m.aerobic_z12_pct, '%'), '主动恢复/减脂有氧区间占比', 'var(--emerald)'],
        ['消耗热量 / 燃脂速率', fmtVal(s.calories, ' kcal'), `均耗 ${fmtVal(m.kcal_per_min, ' kcal/min')}`, 'var(--amber)'],
        ['步频/踏频 / 功率', fmtVal(m.avg_cadence, ' spm/rpm'), m.avg_watts ? `平均功率 ${m.avg_watts} W` : '无功率传感器', 'var(--violet)'],
        ['训练负荷 Load', fmtVal(s.training_load), '纳入跨项疲劳池统计', 'var(--accent)'],
      ];
    }
    // overall
    return [
      ['统计周期 / 活跃天数', `${s.window_days || 14} 天`, `活跃 ${s.active_days || 0} 天 • 共 ${s.total_sessions || 0} 场训练`, 'var(--text)'],
      ['累计训练时长 / 负荷', `${s.total_hours || 0} h`, `累计负荷 ${fmtVal(s.training_load)} • ${fmtVal(s.calories, ' kcal')}`, 'var(--accent)'],
      ['体能 CTL / 疲劳 ATL', `${fmtVal(m.ctl)} / ${fmtVal(m.atl)}`, `周期 CTL 变化 ${m.ctl_delta !== null && m.ctl_delta !== undefined ? (m.ctl_delta >= 0 ? '+' : '') + m.ctl_delta : '—'}`, 'var(--emerald)'],
      ['状态指数 TSB', fmtVal(m.tsb), (m.tsb ?? 0) < -15 ? '高疲劳警戒区' : ((m.tsb ?? 0) > 5 ? '体能充沛/恢复态' : '良性有氧构建区'), (m.tsb ?? 0) < -15 ? 'var(--coral)' : 'var(--amber)'],
      ['平均静息心率 RHR', fmtVal(m.avg_rhr, ' bpm'), `对比90天基线 ${m.rhr_vs_90d !== null && m.rhr_vs_90d !== undefined ? (m.rhr_vs_90d >= 0 ? '+' : '') + m.rhr_vs_90d : '—'}`, 'var(--coral)'],
      ['平均夜间 HRV', fmtVal(m.avg_hrv, ' ms'), `对比90天基线 ${m.hrv_vs_90d !== null && m.hrv_vs_90d !== undefined ? (m.hrv_vs_90d >= 0 ? '+' : '') + m.hrv_vs_90d : '—'}`, 'var(--emerald)'],
      ['平均睡眠 / 深睡+REM', fmtVal(m.avg_sleep_h, ' h'), `深睡 ${fmtVal(m.avg_deep_h, 'h')} • REM ${fmtVal(m.avg_rem_h, 'h')}${m.total_nap_h > 0 ? ` · 小睡 ${m.nap_days}天/${m.total_nap_h}h` : ''}`, 'var(--violet)'],
      ['Body Battery / 日均步数', fmtVal(m.avg_body_battery_high, ' 分'), `NEAT 日均 ${fmtVal(m.avg_steps, ' 步')}`, 'var(--amber)'],
    ];
  }

  function renderSplitsTable(r, sp) {
    const splits = r.splits || [];
    const head = $('splitsHead'), body = $('splitsBody');
    $('splitSubInfo').textContent = `共 ${splits.length} ${sp === 'overall' ? '类项目' : '个分段'}`;

    if (sp === 'rowing') {
      $('splitCardTitle').textContent = '分段节奏与有氧效率分析';
      head.innerHTML = '<tr><th>分段</th><th>桨数</th><th>均桨频</th><th>均功率</th><th>均配速</th><th>均心率</th><th>效率 W/bpm</th><th>平均峰值力</th><th>峰均比</th><th>峰值位置</th><th>凹陷桨占比</th><th>中段 RMS</th></tr>';
      body.innerHTML = splits.map(x => `
        <tr>
          <td><b>${x.label}</b></td><td>${x.strokes}</td><td>${x.avg_spm}</td>
          <td style="color:var(--accent);font-weight:700;">${x.avg_watts} W</td>
          <td>${x.avg_pace_str}</td><td style="color:var(--coral);">${x.avg_hr || '—'}</td>
          <td>${x.watts_per_hr || '—'}</td><td>${x.avg_peak}</td><td>${x.avg_ratio}</td>
          <td>${x.avg_peak_pos_pct}%</td>
          <td style="color:${x.dip_rate_pct > 35 ? 'var(--amber)' : 'var(--emerald)'};">${x.dip_rate_pct}%</td>
          <td>${x.avg_mid_rms}%</td>
        </tr>`).join('');
      return;
    }
    if (sp === 'cycling') {
      $('splitCardTitle').textContent = '骑行分段配功、踏频与有氧效率';
      head.innerHTML = '<tr><th>分段</th><th>距离</th><th>时长</th><th>均速</th><th>均功率</th><th>NP</th><th>VI</th><th>均心率</th><th>效率 EF</th><th>踏频</th><th>爬升</th></tr>';
      body.innerHTML = splits.length ? splits.map(x => `
        <tr>
          <td><b>${x.label}</b></td><td>${fmtVal(x.distance_km, ' km')}</td><td>${x.duration_str || '—'}</td>
          <td>${fmtVal(x.avg_speed_kmh, ' km/h')}</td>
          <td style="color:var(--accent);font-weight:700;">${fmtVal(x.avg_watts, ' W')}</td>
          <td style="color:var(--amber);">${fmtVal(x.np, ' W')}</td>
          <td>${fmtVal(x.vi)}</td>
          <td style="color:var(--coral);">${fmtVal(x.avg_hr)}</td>
          <td style="color:var(--emerald);">${fmtVal(x.ef)}</td>
          <td>${fmtVal(x.avg_cadence, ' rpm')}</td>
          <td>${fmtVal(x.elevation_gain_m, ' m')}</td>
        </tr>`).join('') : '<tr><td colspan="11" class="muted" style="text-align:center;">本场无分段明细</td></tr>';
      return;
    }
    if (sp === 'running') {
      $('splitCardTitle').textContent = '每公里 / 分段配速、步频与心率漂移';
      head.innerHTML = '<tr><th>分段</th><th>距离</th><th>时长</th><th>配速 /km</th><th>均心率</th><th>效率 m/beat</th><th>步频 spm</th><th>触地 GCT</th><th>爬升</th></tr>';
      body.innerHTML = splits.length ? splits.map(x => `
        <tr>
          <td><b>${x.label}</b></td><td>${fmtVal(x.distance_km, ' km')}</td><td>${x.duration_str || '—'}</td>
          <td style="color:var(--accent);font-weight:700;">${x.pace_str || '—'}</td>
          <td style="color:var(--coral);">${fmtVal(x.avg_hr)}</td>
          <td style="color:var(--emerald);">${fmtVal(x.ef)}</td>
          <td style="color:var(--amber);">${fmtVal(x.avg_cadence)}</td>
          <td>${fmtVal(x.gct_ms, ' ms')}</td>
          <td>${fmtVal(x.elevation_gain_m, ' m')}</td>
        </tr>`).join('') : '<tr><td colspan="9" class="muted" style="text-align:center;">本场无分段明细</td></tr>';
      return;
    }
    if (sp === 'swimming') {
      $('splitCardTitle').textContent = '游泳分组 / 分段配速、SWOLF 与划效';
      head.innerHTML = '<tr><th>分段/组</th><th>距离</th><th>时长</th><th>配速 /100m</th><th>SWOLF</th><th>划水数</th><th>每划走距 DPS</th><th>均心率</th><th>泳姿</th></tr>';
      body.innerHTML = splits.length ? splits.map(x => `
        <tr>
          <td><b>${x.label}</b></td><td>${fmtVal(x.distance_m, ' m')}</td><td>${x.duration_str || '—'}</td>
          <td style="color:var(--accent);font-weight:700;">${x.pace_str || '—'}</td>
          <td style="color:var(--emerald);font-weight:700;">${fmtVal(x.swolf)}</td>
          <td>${fmtVal(x.strokes)}</td>
          <td style="color:var(--amber);">${fmtVal(x.dps_m, ' m')}</td>
          <td style="color:var(--coral);">${fmtVal(x.avg_hr)}</td>
          <td>${x.stroke_type || '—'}</td>
        </tr>`).join('') : '<tr><td colspan="9" class="muted" style="text-align:center;">本场无分趟/分组明细</td></tr>';
      return;
    }
    if (sp === 'other') {
      $('splitCardTitle').textContent = '分段 / 分时段心率与输出明细';
      head.innerHTML = '<tr><th>分段</th><th>距离</th><th>时长</th><th>速度 / 配速</th><th>功率</th><th>均心率</th><th>步频/踏频</th><th>爬升</th></tr>';
      body.innerHTML = splits.length ? splits.map(x => `
        <tr>
          <td><b>${x.label}</b></td><td>${x.distance_km ? x.distance_km + ' km' : '—'}</td><td>${x.duration_str || '—'}</td>
          <td style="color:var(--accent);font-weight:700;">${x.avg_speed_kmh ? x.avg_speed_kmh + ' km/h' : (x.pace_str || '—')}</td>
          <td>${fmtVal(x.avg_watts, ' W')}</td>
          <td style="color:var(--coral);">${fmtVal(x.avg_hr)}</td>
          <td style="color:var(--amber);">${fmtVal(x.avg_cadence)}</td>
          <td>${fmtVal(x.elevation_gain_m, ' m')}</td>
        </tr>`).join('') : '<tr><td colspan="8" class="muted" style="text-align:center;">本场无分段明细</td></tr>';
      return;
    }
    // overall
    $('splitCardTitle').textContent = '周期跨项目训练结构分布';
    head.innerHTML = '<tr><th>运动项目</th><th>场次</th><th>累计时长</th><th>时长占比</th><th>累计距离</th><th>训练负荷</th><th>平均心率</th><th>消耗热量</th></tr>';
    body.innerHTML = splits.length ? splits.map(x => `
      <tr>
        <td><b>${x.label || x.sport}</b></td><td>${x.sessions}</td>
        <td style="color:var(--accent);font-weight:700;">${x.duration_h} h <span class="muted">(${x.duration_str})</span></td>
        <td style="color:var(--emerald);">${x.share_pct}%</td>
        <td>${x.distance_km} km</td>
        <td style="color:var(--amber);font-weight:700;">${x.load}</td>
        <td style="color:var(--coral);">${fmtVal(x.avg_hr)}</td>
        <td>${fmtVal(x.calories, ' kcal')}</td>
      </tr>`).join('') : '<tr><td colspan="8" class="muted" style="text-align:center;">该周期内暂无训练记录</td></tr>';
  }

  function renderMultisportDiagnostics(r, sp, ai) {
    const m = r.sport_metrics || {};
    const left = $('sportDiagLeft'), right = $('sportDiagRight');
    const renderBars = (title, items) => `
      <div style="font-size:12px; font-weight:700; color:#cbd5e1; margin-bottom:8px;">${title}</div>
      <div class="zone-bars">
        ${items.map(([lbl, pct, col, valTxt]) => `
          <div class="zone-row">
            <span class="muted">${lbl}</span>
            <div class="bar-track"><div class="bar-fill" style="width:${Math.min(100, Math.max(0, pct || 0))}%; background:${col};"></div></div>
            <b style="text-align:right; color:${col}; font-variant-numeric:tabular-nums;">${valTxt || ((pct || 0) + '%')}</b>
          </div>`).join('')}
      </div>`;

    if (sp === 'cycling' || sp === 'running') {
      $('sportDiagTitle').textContent = sp === 'cycling' ? '🚴 骑行强度区间与踩踏质量诊断' : '🏃 跑步心率区间与跑姿动力学诊断';
      $('sportDiagBadge').textContent = r.data_source || 'API';
      const hz = m.hr_zone_pcts || [];
      const zCols = ['#94a3b8', '#34d399', '#fbbf24', '#fb923c', '#fb7185'];
      const zNames = ['Z1 主动恢复', 'Z2 有氧耐力', 'Z3 节奏/灰区', 'Z4 乳酸阈值', 'Z5 VO2max'];
      left.innerHTML = hz.length
        ? renderBars('心率区间占比分布', hz.slice(0, 5).map((v, i) => [zNames[i] || `Z${i + 1}`, v, zCols[i] || '#38bdf8', `${v}%`]))
        : `<div class="muted">本场未返回心率区间分布数据。</div>`;

      const pz = m.power_zone_pcts || [];
      if (sp === 'cycling' && pz.length) {
        const pNames = ['P1 恢复', 'P2 耐力', 'P3 节奏', 'P4 阈值', 'P5 VO2', 'P6 无氧', 'P7 冲刺'];
        right.innerHTML = renderBars('功率区间占比分布', pz.slice(0, 7).map((v, i) => [pNames[i] || `P${i + 1}`, v, zCols[Math.min(i, 4)], `${v}%`]));
      } else {
        const cells = sp === 'cycling'
          ? [
              ['变异指数 VI', fmtVal(m.variability_index)],
              ['Pw:Hr 有氧脱钩', fmtVal(m.decoupling_pct, '%')],
              ['空踩滑行占比', fmtVal(m.coasting_pct, '%')],
              ['踏频标准差', fmtVal(m.cadence_std, ' rpm')],
            ]
          : [
              ['坡度调整 GAP', fmtVal(m.gap_str, ' /km')],
              ['Pa:Hr 有氧脱钩', fmtVal(m.decoupling_pct, '%')],
              ['触地时间 GCT', fmtVal(m.gct_ms, ' ms')],
              ['垂直振幅 / 步幅比', `${fmtVal(m.vo_cm, 'cm')} / ${fmtVal(m.vr_pct, '%')}`],
            ];
        right.innerHTML = `<div style="font-size:12px; font-weight:700; color:#cbd5e1; margin-bottom:8px;">专项生物力学与效率快照</div>
          <div class="fw-grid">${cells.map(([k, v]) => `<div class="fw-cell"><div class="k">${k}</div><div class="v">${v}</div></div>`).join('')}</div>`;
      }
    } else if (sp === 'swimming') {
      $('sportDiagTitle').textContent = '🏊 泳姿分布、游休密度与划效诊断';
      $('sportDiagBadge').textContent = `泳池 ${fmtVal(m.pool_length_m, 'm')} • ${fmtVal(m.active_lengths, '趟')}`;
      const stMap = m.stroke_types || {};
      const totLen = Object.values(stMap).reduce((a, b) => a + b, 0) || 1;
      const stItems = Object.entries(stMap).map(([k, v], i) => [k, Math.round((v / totLen) * 100), ['#22d3ee', '#34d399', '#fbbf24', '#a78bfa'][i % 4], `${v} 趟 (${Math.round((v / totLen) * 100)}%)`]);
      left.innerHTML = stItems.length
        ? renderBars('泳姿趟数占比', stItems)
        : `<div class="muted">本场未返回分趟泳姿数据（建议从 Garmin Personal API 或 .FIT 拉取）。</div>`;
      right.innerHTML = renderBars('时间利用与衰减结构', [
        ['有效游进密度', m.swim_rest_density_pct || 0, '#22d3ee', `${m.swim_rest_density_pct || 0}%`],
        ['池边休息占比', Math.max(0, +(100 - (m.swim_rest_density_pct || 100)).toFixed(1)), '#fbbf24', `${Math.max(0, +(100 - (m.swim_rest_density_pct || 100)).toFixed(1))}%`],
      ]);
    } else if (sp === 'other') {
      $('sportDiagTitle').textContent = `🏅 ${m.activity_subtype || '其他运动'}心率区间与消耗诊断`;
      $('sportDiagBadge').textContent = m.raw_type || r.data_source || 'Other';
      const hz = m.hr_zone_pcts || [];
      const zCols = ['#94a3b8', '#34d399', '#fbbf24', '#fb923c', '#fb7185'];
      const zNames = ['Z1 主动恢复', 'Z2 燃脂有氧', 'Z3 节奏区', 'Z4 阈值区', 'Z5 高强度'];
      left.innerHTML = hz.length
        ? renderBars('心率区间占比分布', hz.slice(0, 5).map((v, i) => [zNames[i] || `Z${i + 1}`, v, zCols[i] || '#38bdf8', `${v}%`]))
        : `<div class="muted">本场未返回心率区间数据。</div>`;
      const cells = [
        ['细分类型', m.activity_subtype || '其他运动'],
        ['Z1–Z2 低强占比', fmtVal(m.aerobic_z12_pct, '%')],
        ['心率前后漂移', m.hr_drift_pct !== null && m.hr_drift_pct !== undefined ? `${m.hr_drift_pct > 0 ? '+' : ''}${m.hr_drift_pct}%` : '—'],
        ['燃脂效率', fmtVal(m.kcal_per_min, ' kcal/min')],
      ];
      right.innerHTML = `<div style="font-size:12px; font-weight:700; color:#cbd5e1; margin-bottom:8px;">跨项辅助训练快照</div>
        <div class="fw-grid">${cells.map(([k, v]) => `<div class="fw-cell"><div class="k">${k}</div><div class="v">${v}</div></div>`).join('')}</div>`;
    } else {
      // overall
      $('sportDiagTitle').textContent = '🧭 跨项强度极化、恢复状态与疲劳预警';
      $('sportDiagBadge').textContent = `${m.window_days || 14} 天全景`;
      const hz = m.hr_zone_pcts || [];
      const zCols = ['#94a3b8', '#34d399', '#fbbf24', '#fb923c', '#fb7185'];
      const zNames = ['Z1 恢复区', 'Z2 有氧基石', 'Z3 节奏灰区', 'Z4 阈值区', 'Z5 高强度'];
      left.innerHTML = hz.length
        ? renderBars('全项目合并心率区间（检验 80/20 极化）', hz.slice(0, 5).map((v, i) => [zNames[i], v, zCols[i], `${v}%`]))
        : renderBars('各项目时长占比', (r.splits || []).slice(0, 5).map((x, i) => [x.label || x.sport, x.share_pct, ['#38bdf8', '#fbbf24', '#34d399', '#22d3ee', '#a78bfa'][i % 5], `${x.share_pct}%`]));
      const alerts = m.fatigue_alerts || [];
      right.innerHTML = `
        <div style="font-size:12px; font-weight:700; color:#cbd5e1; margin-bottom:8px;">当前生理恢复与疲劳红线监测</div>
        <div class="alert-stack">
          ${alerts.length
            ? alerts.map(a => `<span class="pill warn">⚠️ ${a}</span>`).join('')
            : `<span class="pill ok">✅ 当前无显著生理过训红线告警</span>`}
        </div>`;
    }

    const techTxt = ai.biomechanics_analysis || ai.technique_analysis || ai.recovery_assessment || '';
    if (techTxt) {
      $('sportTechInsightBox').textContent = `💡 专项诊断：${techTxt}`;
      $('sportTechInsightBox').classList.remove('hidden');
    } else {
      $('sportTechInsightBox').classList.add('hidden');
    }
  }

  function renderSession() {
    const r = S.getSelectedReport();
    if (!r) return;
    const sp = getSport(r);
    const sm = SPORT_META[sp];
    const s = r.summary || {}, b = r.biomechanics || {}, fw = r.firmware_health || {};
    const resolved = resolveActiveCoach(r);
    const ai = resolved.ai || {};
    const sc = ai.scores || r.scores_baseline || { overall: 0 };

    // Edition Tabs
    const btnStd = $('tabEditionStd'), btnStrict = $('tabEditionStrict');
    const stdSc = resolved.editions.standard?.scores?.overall;
    const strSc = resolved.editions.strict?.scores?.overall;
    $('edScoreStd').textContent = resolved.hasStd ? `${stdSc ?? '—'}分` : '未生成';
    $('edScoreStrict').textContent = resolved.hasStrict ? `${strSc ?? '—'}分` : '未生成';
    btnStd.disabled = !resolved.hasStd;
    btnStrict.disabled = !resolved.hasStrict;
    btnStd.classList.toggle('active-std', resolved.hasStd && resolved.key === 'standard');
    btnStrict.classList.toggle('active-strict', resolved.hasStrict && resolved.key === 'strict');
    $('heroCard').classList.toggle('strict-mode', resolved.hasStrict && resolved.key === 'strict');
    $('editionHint').textContent = (resolved.hasStd && resolved.hasStrict)
      ? (resolved.key === 'strict' ? '当前：🔥 严肃竞技考核视角（高标准扣分，直击硬伤）' : '当前：💬 常规教练视角（平衡点评与渐进处方，可点击切换严肃版）')
      : (resolved.hasStrict ? '本场仅归档了严肃教练版' : (resolved.hasStd ? '本场仅归档了常规教练版' : '当前为纯量化基线，尚未附加 AI 教练双版本点评'));

    const overall = sc.overall || 0;
    const col = getScoreColor(overall);
    $('scoreRing').style.background = `radial-gradient(circle, #0e1624 62%, transparent 63%), conic-gradient(${col} ${overall * 3.6}deg, #1e293b 0deg)`;
    $('scoreNum').textContent = overall;
    $('scoreNum').style.color = col;

    $('heroSportTag').className = `sport-tag ${sm.tag}`;
    $('heroSportTag').textContent = `${sm.icon} ${sm.name}`;
    $('heroEngine').textContent = ai.engine ? `AI 引擎: ${ai.engine}` : '纯量化基线（未附加 AI 点评）';
    $('heroEngine').className = 'pill ' + (resolved.key === 'strict' && resolved.hasStrict ? 'err' : 'info');

    if (sp === 'rowing') {
      const dtInfo = resolveStudioReportTime(r);
      $('heroMeta').textContent = `${dtInfo.ymd || r.date}${dtInfo.hm ? ' ' + dtInfo.hm : ''}  •  ${s.distance_m}m / ${s.stroke_count} 桨`;
      if (fw.available) {
        $('heroFwPill').textContent = fw.disconnects === 0 && fw.drop_rx === 0
          ? `硬件健康: 优 (0断连, 丢片${fw.gap_strokes}桨/插值${fw.interp_points}点)`
          : `硬件健康: 需关注 (断连${fw.disconnects})`;
        $('heroFwPill').className = 'pill ' + (fw.health_grade === 'EXCELLENT' ? 'ok' : 'warn');
      } else {
        $('heroFwPill').textContent = '无串口日志';
        $('heroFwPill').className = 'pill';
      }
    } else if (sp === 'overall') {
      $('heroMeta').textContent = `${s.date_range || r.date}  •  ${s.total_sessions || 0} 场 / ${s.total_hours || 0}h`;
      $('heroFwPill').textContent = `来源: ${r.data_source || 'wellness'}`;
      $('heroFwPill').className = 'pill info';
    } else {
      const distLbl = sp === 'swimming'
        ? `${s.distance_m || 0}m`
        : (sp === 'other' && !(s.distance_m > 100) ? (s.activity_subtype || '其他运动') : `${s.distance_km ?? ((s.distance_m || 0) / 1000).toFixed(2)}km`);
      const dtInfo = resolveStudioReportTime(r);
      $('heroMeta').textContent = `${dtInfo.ymd || r.date}${dtInfo.hm ? ' ' + dtInfo.hm : ''}  •  ${distLbl} / ${s.duration_str || '—'}`;
      $('heroFwPill').textContent = `数据源: ${r.data_source || 'API'}`;
      $('heroFwPill').className = 'pill ok';
    }

    $('heroHeadline').textContent = ai.headline || r.activity_name || `${sm.name}训练量化报告`;
    $('heroSummary').textContent = ai.executive_summary || '本报告已完成确定性指标提取。可在 Antigravity 中要求对应专项教练生成双版本深度点评，或点击右上角「⚡ 网页直调 Gemini 分析」现场生成。';

    // Sport-specific 4 subscores
    $('subscoresBox').innerHTML = sm.subscores.map(([k, lbl, c]) => {
      const v = sc[k] ?? (r.scores_baseline && r.scores_baseline[k]) ?? 0;
      return `
        <div class="subscore-row">
          <span class="muted">${lbl}</span>
          <div class="bar-track"><div class="bar-fill" style="width:${Math.min(100, v || 0)}%; background:${c};"></div></div>
          <b style="text-align:right; color:${c}; font-variant-numeric:tabular-nums;">${v || 0}</b>
        </div>`;
    }).join('');

    const fillList = (id, arr, fb) => { $(id).innerHTML = ((arr && arr.length) ? arr : [fb]).map(t => `<li>${t}</li>`).join(''); };
    fillList('listStrengths', ai.strengths, `已完成本次${sm.name}量化特征提取，关键数据见下方 KPI 面板。`);
    fillList('listFocus', ai.focus_areas, '待附加 AI 教练点评以生成深度技术与配速诊断。');
    fillList('listDrills', ai.next_session_drills, '可在 Antigravity 对话中调用专项教练 Skill 生成针对性训练处方。');

    // KPI Grid
    const kpis = buildSportKpis(r, sp);
    $('kpiGrid').innerHTML = kpis.map(([k, v, sub, c]) => `<div class="kpi"><div class="k">${k}</div><div class="v" style="color:${c}">${v}</div><div class="s">${sub}</div></div>`).join('');

    // Splits Table
    renderSplitsTable(r, sp);
    if (ai.pacing_analysis) {
      $('splitInsightBox').textContent = `💡 分段与节奏解读：${ai.pacing_analysis}`;
      $('splitInsightBox').classList.remove('hidden');
    } else $('splitInsightBox').classList.add('hidden');

    // Toggle Rowing-Only vs Multi-Sport Diagnostics
    const isRowing = sp === 'rowing';
    $('rowingOnlyPanels').classList.toggle('hidden', !isRowing);
    $('multisportExtraPanels').classList.toggle('hidden', isRowing);

    if (isRowing) {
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
      const dipD = b.dip_distribution || {};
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

      drawCompareChart(r);
      drawHistogramChart(r);
    } else {
      renderMultisportDiagnostics(r, sp, ai);
    }

    drawProgressionChart(r);
  }

  function configureProgLabels(sp) {
    const cfg = {
      rowing: ['全程逐桨趋势（功率 / 心率 / 桨频 / 凹陷深度）', '功率 W', '心率 bpm', '桨频 spm', '凹陷 %'],
      cycling: ['骑行全程时序趋势（功率 / 心率 / 踏频 / 海拔）', '功率 W', '心率 bpm', '踏频 rpm', '海拔 m'],
      running: ['跑步全程时序趋势（配速 / 心率 / 步频 / 海拔）', '配速 /km', '心率 bpm', '步频 spm', '海拔 m'],
      swimming: ['游泳逐趟趋势（配速 /100m / 心率 / SWOLF / 划数）', '配速 /100m', '心率 bpm', 'SWOLF', '划数'],
      other: ['其他运动时序趋势（速度/功率 / 心率 / 步频·踏频 / 海拔）', '速度/功率', '心率 bpm', '步频/踏频', '海拔 m'],
      overall: ['周期体能与恢复趋势（CTL / ATL / HRV / 日训练负荷）', 'CTL 体能', 'ATL 疲劳', 'HRV ms', '日负荷'],
    }[sp];
    $('progChartTitle').textContent = cfg[0];
    $('lblPg1').textContent = cfg[1];
    $('lblPg2').textContent = cfg[2];
    $('lblPg3').textContent = cfg[3];
    $('lblPg4').textContent = cfg[4];
  }

  function drawProgressionChart(r) {
    const sp = getSport(r);
    configureProgLabels(sp);
    const canvas = $('progCanvas');
    const { ctx, w, h } = S.prepCanvas(canvas);
    const pad = { l: 48, r: 44, t: 16, b: 26 };
    const pw = w - pad.l - pad.r, ph = h - pad.t - pad.b;

    if (sp === 'rowing') {
      const series = r.stroke_series || [];
      if (series.length < 2) { coach.progGeo = null; return; }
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
      const drawLine = (getter, maxV, color, width) => {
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
      if ($('chkPgSpm').checked) drawLine(d => d.spm, maxSpm, 'rgba(52,211,153,0.75)', 1.6);
      if ($('chkPgHr').checked) drawLine(d => d.hr, maxHr, '#fb7185', 2.0);
      if ($('chkPgW').checked) drawLine(d => d.w, maxW, '#38bdf8', 2.2);
      coach.progGeo = { sport: 'rowing', pad, pw, ph, series };
      return;
    }

    // Generic multi-sport time_series renderer
    const series = r.time_series || [];
    if (series.length < 2) {
      ctx.fillStyle = '#64748b'; ctx.font = '12px sans-serif'; ctx.textAlign = 'center';
      ctx.fillText('本场暂无可绘制的逐点时间序列（仍可查看上方 KPI 与下方分段分析）', w / 2, h / 2);
      coach.progGeo = null;
      return;
    }
    const sx = i => pad.l + (i / (series.length - 1)) * pw;
    const nums = arr => arr.filter(v => v !== null && v !== undefined && Number.isFinite(v));

    const drawRangeLine = (vals, minV, maxV, color, width, invert = false) => {
      const span = Math.max(1e-6, maxV - minV);
      ctx.save(); ctx.strokeStyle = color; ctx.lineWidth = width; ctx.beginPath();
      let started = false;
      for (let i = 0; i < vals.length; i++) {
        const v = vals[i];
        if (v === null || v === undefined || !Number.isFinite(v)) continue;
        const norm = Math.max(0, Math.min(1, (v - minV) / span));
        const y = pad.t + (invert ? norm : (1 - norm)) * ph;
        const x = sx(i);
        if (!started) { ctx.moveTo(x, y); started = true; } else ctx.lineTo(x, y);
      }
      ctx.stroke(); ctx.restore();
    };

    const drawAreaOrBars = (vals, maxV, fillStyle, asBars = false) => {
      if (maxV <= 0) return;
      ctx.save(); ctx.fillStyle = fillStyle;
      if (asBars) {
        const bw = Math.max(3, (pw / series.length) * 0.55);
        for (let i = 0; i < vals.length; i++) {
          const v = vals[i] || 0;
          if (v <= 0) continue;
          const bh = Math.min(1, v / maxV) * ph * 0.55;
          ctx.fillRect(sx(i) - bw / 2, pad.t + ph - bh, bw, bh);
        }
      } else {
        const valid = nums(vals);
        if (valid.length >= 2) {
          const lo = Math.min(...valid), hi = Math.max(...valid);
          const span = Math.max(5, hi - lo);
          ctx.beginPath();
          ctx.moveTo(sx(0), pad.t + ph);
          for (let i = 0; i < vals.length; i++) {
            const v = vals[i] ?? lo;
            const y = pad.t + ph - ((v - lo) / span) * (ph * 0.42);
            ctx.lineTo(sx(i), y);
          }
          ctx.lineTo(sx(vals.length - 1), pad.t + ph);
          ctx.closePath();
          ctx.fill();
        }
      }
      ctx.restore();
    };

    let s1 = [], s2 = [], s3 = [], s4 = [], invert1 = false, leftFmt = v => String(Math.round(v)), rightFmt = v => String(Math.round(v));
    if (sp === 'cycling') {
      s1 = series.map(d => d.w); s2 = series.map(d => d.hr); s3 = series.map(d => d.cad); s4 = series.map(d => d.elev);
      leftFmt = v => `${Math.round(v)}W`;
    } else if (sp === 'running') {
      s1 = series.map(d => d.pace_s); s2 = series.map(d => d.hr); s3 = series.map(d => d.cad); s4 = series.map(d => d.elev);
      invert1 = true;
      leftFmt = v => S.fmtPace(v);
    } else if (sp === 'swimming') {
      s1 = series.map(d => d.pace_100m); s2 = series.map(d => d.hr); s3 = series.map(d => d.swolf); s4 = series.map(d => d.strokes);
      invert1 = true;
      leftFmt = v => S.fmtPace(v);
    } else if (sp === 'other') {
      const hasW = series.some(d => d.w > 0);
      s1 = hasW ? series.map(d => d.w) : series.map(d => d.spd);
      s2 = series.map(d => d.hr); s3 = series.map(d => d.cad); s4 = series.map(d => d.elev);
      leftFmt = hasW ? (v => `${Math.round(v)}W`) : (v => `${v.toFixed(1)}`);
    } else {
      // overall
      s1 = series.map(d => d.ctl); s2 = series.map(d => d.atl); s3 = series.map(d => d.hrv); s4 = series.map(d => d.load);
      leftFmt = v => `${Math.round(v)}`;
      rightFmt = v => `${Math.round(v)}`;
    }

    const v1 = nums(s1), v2 = nums(s2), v3 = nums(s3), v4 = nums(s4);
    const min1 = v1.length ? (invert1 ? Math.min(...v1) * 0.92 : 0) : 0;
    const max1 = v1.length ? Math.max(...v1) * 1.1 : 100;
    const min2 = v2.length ? Math.max(0, Math.min(...v2) * 0.85) : 0;
    const max2 = v2.length ? Math.max(...v2) * 1.1 : 180;
    const min3 = v3.length ? Math.max(0, Math.min(...v3) * 0.85) : 0;
    const max3 = v3.length ? Math.max(...v3) * 1.12 : 100;
    const max4 = v4.length ? Math.max(...v4) * 1.15 : 100;

    ctx.strokeStyle = '#1b2638'; ctx.lineWidth = 1; ctx.fillStyle = '#64748b'; ctx.font = '10.5px ui-monospace, monospace';
    for (let g = 0; g <= 4; g++) {
      const y = pad.t + (ph * g) / 4;
      ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(w - pad.r, y); ctx.stroke();
      const lVal = invert1 ? (min1 + (max1 - min1) * (g / 4)) : (min1 + (max1 - min1) * (1 - g / 4));
      const rVal = min2 + (max2 - min2) * (1 - g / 4);
      ctx.textAlign = 'right'; ctx.fillText(leftFmt(lVal), pad.l - 6, y + 3);
      ctx.textAlign = 'left'; ctx.fillText(rightFmt(rVal), w - pad.r + 6, y + 3);
    }
    for (let g = 0; g <= 4; g++) {
      const idx = Math.round(((series.length - 1) * g) / 4);
      const d = series[idx];
      const lbl = sp === 'overall' ? d.date : (sp === 'swimming' ? `#${d.idx} (${d.d_m}m)` : `${d.t_min}m`);
      ctx.textAlign = 'center';
      ctx.fillText(lbl, sx(idx), h - 8);
    }

    if ($('chkPgDip').checked && v4.length) {
      drawAreaOrBars(s4, max4, 'rgba(251, 191, 36, 0.25)', sp === 'overall' || sp === 'swimming');
    }
    if ($('chkPgSpm').checked && v3.length) drawRangeLine(s3, min3, max3, 'rgba(52,211,153,0.82)', 1.8);
    if ($('chkPgHr').checked && v2.length) drawRangeLine(s2, min2, max2, '#fb7185', 2.0);
    if ($('chkPgW').checked && v1.length) drawRangeLine(s1, min1, max1, '#38bdf8', 2.3, invert1);

    coach.progGeo = { sport: sp, pad, pw, ph, series };
  }

  $('progCanvas').addEventListener('mousemove', ev => {
    const g = coach.progGeo, tip = $('progTip');
    if (!g || !g.series || !g.series.length) { tip.style.display = 'none'; return; }
    const rect = ev.target.getBoundingClientRect(), mx = ev.clientX - rect.left;
    if (mx < g.pad.l || mx > rect.width - g.pad.r) { tip.style.display = 'none'; return; }
    const idx = Math.max(0, Math.min(g.series.length - 1, Math.round(((mx - g.pad.l) / g.pw) * (g.series.length - 1))));
    const d = g.series[idx];
    const parts = [];
    if (g.sport === 'rowing') {
      parts.push(`#${d.id} (${d.m}m)`, `${d.w}W`, `${d.spm}spm`);
      if (d.hr) parts.push(`HR ${d.hr}`);
      if (d.dip >= 1) parts.push(`凹陷 ${d.dip}%`);
      if (d.gap > 0) parts.push(`插值${d.interp}点`);
    } else if (g.sport === 'cycling') {
      parts.push(`${d.t_min}min` + (d.d_km !== null ? ` (${d.d_km}km)` : ''));
      if (d.w !== null) parts.push(`${d.w}W`);
      if (d.hr) parts.push(`HR ${d.hr}`);
      if (d.cad) parts.push(`${d.cad}rpm`);
      if (d.elev !== null) parts.push(`海拔 ${d.elev}m`);
    } else if (g.sport === 'running') {
      parts.push(`${d.t_min}min` + (d.d_km !== null ? ` (${d.d_km}km)` : ''));
      if (d.pace_s) parts.push(`${S.fmtPace(d.pace_s)}/km`);
      if (d.hr) parts.push(`HR ${d.hr}`);
      if (d.cad) parts.push(`${d.cad}spm`);
      if (d.elev !== null) parts.push(`海拔 ${d.elev}m`);
    } else if (g.sport === 'swimming') {
      parts.push(`第${d.idx}趟 (${d.d_m}m)`);
      if (d.pace_100m) parts.push(`${S.fmtPace(d.pace_100m)}/100m`);
      if (d.swolf) parts.push(`SWOLF ${d.swolf}`);
      if (d.strokes) parts.push(`${d.strokes}划`);
      if (d.hr) parts.push(`HR ${d.hr}`);
    } else if (g.sport === 'other') {
      parts.push(`${d.t_min}min` + (d.d_km !== null && d.d_km > 0 ? ` (${d.d_km}km)` : ''));
      if (d.w) parts.push(`${d.w}W`);
      if (d.spd) parts.push(`${d.spd}km/h`);
      if (d.hr) parts.push(`HR ${d.hr}`);
      if (d.cad) parts.push(`频 ${d.cad}`);
      if (d.elev !== null) parts.push(`海拔 ${d.elev}m`);
    } else {
      parts.push(d.full_date || d.date);
      if (d.ctl !== null) parts.push(`CTL ${d.ctl}`);
      if (d.atl !== null) parts.push(`ATL ${d.atl}`);
      if (d.tsb !== null) parts.push(`TSB ${d.tsb}`);
      if (d.hrv !== null) parts.push(`HRV ${d.hrv}`);
      if (d.load > 0) parts.push(`Load ${d.load}`);
    }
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
    const list = getFilteredReports();
    const chrono = list.slice().reverse();
    const spMode = coach.sportFilter;
    const isRowingOnly = spMode === 'rowing';

    $('trendChartTitle').textContent = SPORT_META[spMode]
      ? `${SPORT_META[spMode].icon} ${SPORT_META[spMode].name}多场进步趋势`
      : '🌐 全项目历次复盘趋势对比';

    if (isRowingOnly) {
      $('lblTr1').textContent = '均功率 (W)';
      $('lblTr2').textContent = '光滑单峰率 (%)';
      $('lblTr3').textContent = 'AI 评分';
      $('lblTr4').textContent = '效率 W/bpm ×100';
      $('trendTableHead').innerHTML = '<tr><th>日期时间</th><th>距离</th><th>时长</th><th>均配速</th><th>均功率</th><th>均桨频</th><th>均心率</th><th>W/bpm</th><th>光滑率</th><th>凹陷均位</th><th>AI评分</th><th>硬件状态</th></tr>';
      $('trendTableBody').innerHTML = list.map(r => {
        const s = r.summary || {}, b = r.biomechanics || {}, fw = r.firmware_health || {};
        const resolved = resolveActiveCoach(r);
        const ai = resolved.ai || {};
        const sc = (ai.scores && ai.scores.overall) || (r.scores_baseline && r.scores_baseline.overall) || 0;
        const scLabel = (resolved.hasStd && resolved.hasStrict)
          ? `${resolved.editions.standard?.scores?.overall ?? '—'} / <span style="color:var(--coral)">${resolved.editions.strict?.scores?.overall ?? '—'}</span>`
          : `${sc}`;
        const dtInfo = resolveStudioReportTime(r);
        return `
          <tr>
            <td><b>${dtInfo.ymd || r.date}</b> <span class="muted">${dtInfo.hm}</span></td>
            <td>${s.distance_m}m</td><td>${s.duration_str}</td><td>${s.avg_pace_str}</td>
            <td style="color:var(--accent);font-weight:700;">${s.avg_watts}W</td>
            <td>${s.avg_spm}</td><td style="color:var(--coral);">${s.avg_hr || '—'}</td>
            <td>${s.watts_per_hr || '—'}</td><td style="color:var(--emerald);">${b.smooth_rate_pct}%</td>
            <td>${b.avg_dip_pos_pct ? b.avg_dip_pos_pct + '%' : '—'}</td>
            <td><b style="color:${getScoreColor(sc)}">${scLabel}</b></td>
            <td>${fw.available ? `${fw.health_grade} (丢片${fw.gap_strokes})` : '—'}</td>
          </tr>`;
      }).join('');
    } else {
      $('lblTr1').textContent = '训练时长 (分)';
      $('lblTr2').textContent = '训练负荷 / 功率';
      $('lblTr3').textContent = 'AI 评分';
      $('lblTr4').textContent = '均心率 (bpm)';
      $('trendTableHead').innerHTML = '<tr><th>项目</th><th>日期</th><th>标题/周期</th><th>距离</th><th>时长</th><th>核心配速/功率</th><th>均心率</th><th>专项指标</th><th>AI评分 (常/严)</th></tr>';
      $('trendTableBody').innerHTML = list.map(r => {
        const sp = getSport(r), sm = SPORT_META[sp], s = r.summary || {}, b = r.biomechanics || {}, m = r.sport_metrics || {};
        const resolved = resolveActiveCoach(r);
        const ai = resolved.ai || {};
        const sc = (ai.scores && ai.scores.overall) || (r.scores_baseline && r.scores_baseline.overall) || 0;
        const scLabel = (resolved.hasStd && resolved.hasStrict)
          ? `${resolved.editions.standard?.scores?.overall ?? '—'} / <span style="color:var(--coral)">${resolved.editions.strict?.scores?.overall ?? '—'}</span>`
          : `${sc}`;
        const distTxt = sp === 'rowing' || sp === 'swimming' ? `${s.distance_m || 0}m` : `${s.distance_km ?? ((s.distance_m || 0) / 1000).toFixed(1)}km`;
        const coreTxt = sp === 'rowing' ? `${s.avg_watts || 0}W (${s.avg_pace_str})`
          : sp === 'cycling' ? `NP ${s.normalized_power || s.avg_watts || '—'}W`
          : sp === 'running' ? `${s.avg_pace_str || '—'}/km`
          : sp === 'swimming' ? `${s.avg_pace_str || '—'}/100m`
          : sp === 'other' ? (s.avg_watts ? `${s.avg_watts}W` : (s.avg_speed_kmh ? `${s.avg_speed_kmh}km/h` : (s.activity_subtype || '其他')))
          : `CTL ${m.ctl ?? '—'} / TSB ${m.tsb ?? '—'}`;
        const specTxt = sp === 'rowing' ? `光滑 ${b.smooth_rate_pct || 0}%`
          : sp === 'cycling' ? `VI ${m.variability_index ?? '—'} • EF ${m.ef ?? '—'}`
          : sp === 'running' ? `步频 ${m.avg_cadence_spm ?? '—'} • 脱钩 ${m.decoupling_pct ?? '—'}%`
          : sp === 'swimming' ? `SWOLF ${m.avg_swolf ?? '—'} • 密度 ${m.swim_rest_density_pct ?? '—'}%`
          : sp === 'other' ? `${m.activity_subtype || '其他'} • Z1-2 ${m.aerobic_z12_pct ?? '—'}%`
          : `${s.total_sessions || 0}场 • HRV ${m.avg_hrv ?? '—'}`;
        return `
          <tr>
            <td><span class="sport-tag ${sm.tag}">${sm.icon} ${sm.name}</span></td>
            <td><b>${r.date}</b></td>
            <td>${r.activity_name || r.session_id}</td>
            <td>${distTxt}</td><td>${s.duration_str || '—'}</td>
            <td style="color:var(--accent);font-weight:700;">${coreTxt}</td>
            <td style="color:var(--coral);">${s.avg_hr || '—'}</td>
            <td style="color:var(--emerald);">${specTxt}</td>
            <td><b style="color:${getScoreColor(sc)}">${scLabel}</b></td>
          </tr>`;
      }).join('');
    }

    const canvas = $('trendCanvas');
    const { ctx, w, h } = S.prepCanvas(canvas);
    if (!chrono.length) return;
    const pad = { l: 48, r: 28, t: 20, b: 32 };
    const pw = w - pad.l - pad.r, ph = h - pad.t - pad.b;
    const sx = i => chrono.length === 1 ? pad.l + pw / 2 : pad.l + (i / (chrono.length - 1)) * pw;

    ctx.strokeStyle = '#1b2638'; ctx.lineWidth = 1; ctx.fillStyle = '#64748b'; ctx.font = '10.5px ui-monospace, monospace';
    for (let g = 0; g <= 4; g++) {
      const y = pad.t + (ph * g) / 4;
      ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(w - pad.r, y); ctx.stroke();
      ctx.textAlign = 'right'; ctx.fillText(String(Math.round(100 * (1 - g / 4))), pad.l - 7, y + 3);
    }
    chrono.forEach((r, i) => {
      const sm = SPORT_META[getSport(r)];
      ctx.textAlign = 'center'; ctx.fillStyle = '#94a3b8';
      ctx.fillText(`${sm.icon} ${r.date}`, sx(i), h - 10);
    });

    const plotTrend = (vals, maxV, color, fmt) => {
      ctx.save(); ctx.strokeStyle = color; ctx.fillStyle = color; ctx.lineWidth = 2.4; ctx.beginPath();
      vals.forEach((v, i) => {
        const x = sx(i), y = pad.t + ph - (Math.min(maxV, Math.max(0, v)) / Math.max(1, maxV)) * ph;
        if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
      });
      ctx.stroke();
      vals.forEach((v, i) => {
        const x = sx(i), y = pad.t + ph - (Math.min(maxV, Math.max(0, v)) / Math.max(1, maxV)) * ph;
        ctx.beginPath(); ctx.arc(x, y, 4.5, 0, Math.PI * 2); ctx.fill();
        ctx.font = 'bold 11px ui-monospace, monospace'; ctx.textAlign = 'center';
        ctx.fillText(fmt(v), x, Math.max(pad.t + 12, y - 9));
      });
      ctx.restore();
    };

    if (isRowingOnly) {
      const maxW = Math.max(...chrono.map(r => (r.summary && r.summary.avg_watts) || 0), 200) * 1.15;
      if ($('chkTrWatts').checked) plotTrend(chrono.map(r => r.summary.avg_watts || 0), maxW, '#38bdf8', v => `${v}W`);
      if ($('chkTrSmooth').checked) plotTrend(chrono.map(r => (r.biomechanics && r.biomechanics.smooth_rate_pct) || 0), 100, '#34d399', v => `${v}%`);
      if ($('chkTrScore').checked) plotTrend(chrono.map(r => (resolveActiveCoach(r).ai?.scores?.overall) || r.scores_baseline?.overall || 0), 100, '#fbbf24', v => `${v}分`);
      if ($('chkTrEff').checked) plotTrend(chrono.map(r => (r.summary.watts_per_hr || 0) * 100), 220, '#a78bfa', v => `${(v / 100).toFixed(2)}`);
    } else {
      const durs = chrono.map(r => Math.round(((r.summary && r.summary.duration_sec) || 0) / 60));
      const maxD = Math.max(...durs, 60) * 1.15;
      const loads = chrono.map(r => (r.summary && (r.summary.training_load || r.summary.avg_watts)) || 0);
      const maxL = Math.max(...loads, 100) * 1.15;
      if ($('chkTrWatts').checked) plotTrend(durs, maxD, '#38bdf8', v => `${v}m`);
      if ($('chkTrSmooth').checked) plotTrend(loads, maxL, '#34d399', v => `${Math.round(v)}`);
      if ($('chkTrScore').checked) plotTrend(chrono.map(r => (resolveActiveCoach(r).ai?.scores?.overall) || r.scores_baseline?.overall || 0), 100, '#fbbf24', v => `${v}分`);
      if ($('chkTrEff').checked) plotTrend(chrono.map(r => (r.summary && r.summary.avg_hr) || 0), 200, '#a78bfa', v => `${Math.round(v)}`);
    }
  }

  function renderCoach() {
    const filtered = getFilteredReports();
    $('badgeCount').textContent = coach.sportFilter === 'all'
      ? `已加载 ${S.reports.length} 场报告`
      : `当前筛选 ${filtered.length} / 总计 ${S.reports.length} 场`;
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

  // --- Sport-Aware Gemini Direct Analysis Modal ---
  async function runGeminiAnalysis(withApi = true) {
    const srcMode = $('selGeminiSource').value;
    let rep = null;
    if (srcMode === 'current') {
      rep = S.getSelectedReport();
      if (!rep) { $('geminiStatus').textContent = '当前没有选中的场次，请切到「选择本地原始 JSON」或先拉取数据。'; return; }
      rep = JSON.parse(JSON.stringify(rep));
      $('geminiStatus').textContent = `1/3 已载入当前场次 ${rep.session_id}...`;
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
    const sp = getSport(rep);
    const sm = SPORT_META[sp];
    const scoreKeys = ['overall', ...sm.subscores.map(x => x[0])];
    const scoresSchema = `{ ${scoreKeys.map(k => `"${k}": 0-100`).join(', ')} }`;

    const compactPayload = sp === 'rowing'
      ? {
          sport: sp, session_id: rep.session_id, date: rep.date,
          summary: rep.summary, biomechanics: rep.biomechanics,
          splits: rep.splits, firmware_health: rep.firmware_health,
          notable_strokes: (rep.featured_curves || []).map(c => ({ role: c.role, id: c.id, watts: c.watts, spm: c.spm, dip_pct: c.max_dip_pct, dip_pos_pct: c.max_dip_pos_pct, rms: c.mid_rms_pct, interp: c.interp }))
        }
      : {
          sport: sp, session_id: rep.session_id, date: rep.date, activity_name: rep.activity_name,
          summary: rep.summary, sport_metrics: rep.sport_metrics, splits: rep.splits, scores_baseline: rep.scores_baseline
        };

    const rolePersona = {
      rowing: '专业赛艇/划船机生物力学教练兼嵌入式链路诊断顾问',
      cycling: '专业公路/功率骑行耐力教练（精通 NP/VI/IF/TSS/EF/Pw:Hr 脱钩与踏频管理）',
      running: '专业马拉松/耐力跑步教练（精通配速/GAP/Pa:Hr 脱钩/步频步幅/GCT 跑姿动力学）',
      swimming: '专业游泳教练（精通 /100m 配速、SWOLF、每划走距 DPS、泳姿技术与游休密度）',
      other: '专业交叉训练与体能恢复教练（精通步行/徒步、椭圆机、爬楼、力量训练与有氧减脂/主动恢复心率控制）',
      overall: '铁人三项与全项耐力总教练（精通划船/骑行/跑步/游泳/其他跨项负荷分配、CTL/ATL/TSB、HRV/睡眠/Body Battery 恢复管理与科学减脂）',
    }[sp];

    const edMode = $('selGeminiEdition') ? $('selGeminiEdition').value : 'both';
    const singleSchema = `{
  "engine": "Gemini (${model})",
  "headline": "一句话总结核心表现（<=28字）",
  "executive_summary": "3~4句总评，严格结合输入数据",
  "scores": ${scoresSchema},
  "strengths": ["亮点1（带具体数字）", "亮点2", "亮点3"],
  "focus_areas": ["改进点1（带精确数字）", "改进点2"],
  "next_session_drills": ["下次训练具体可执行处方1", "处方2", "处方3"],
  "pacing_analysis": "2~3句分段节奏与有氧效率解读",
  "biomechanics_analysis": "2~3句专项技术/区间/恢复诊断"${sp === 'rowing' ? ',\n  "firmware_assessment": "1~2句硬件与蓝牙链路健康评价"' : ''}
}`;
    const prompt = edMode === 'both'
      ? `你是${rolePersona}。请严格依据下方 JSON 定量指标，同时输出「常规教练版（standard：鼓励与建设性指导并重）」和「严肃教练版（strict：竞技队内考核硬标准、零客套直击硬伤并给出可执行恢复/达标红线）」两版中文复盘报告，必须返回纯 JSON（不要 markdown 代码块）：
{
  "standard": ${singleSchema},
  "strict": ${singleSchema.replace(`Gemini (${model})`, `Gemini (${model}) (Strict)`)}
}
输入数据：\n${JSON.stringify(compactPayload)}`
      : `你是${rolePersona}（本次采用${edMode === 'strict' ? '严肃竞技队内考核视角，零客套严扣分直击硬伤' : '常规建设性教练视角'}）。请严格依据下方 JSON 定量指标，输出纯 JSON（不要 markdown 代码块）的中文复盘报告：
${singleSchema.replace(`Gemini (${model})`, edMode === 'strict' ? `Gemini (${model}) (Strict)` : `Gemini (${model})`)}
输入数据：\n${JSON.stringify(compactPayload)}`;

    $('geminiStatus').textContent = `2/3 正在请求 ${model} 生成${sm.name}教练复盘（约 3~8 秒）...`;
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
      S.showToast(`Gemini ${sm.name} AI 复盘点评已生成`);
      setTimeout(() => { $('geminiModal').style.display = 'none'; }, 700);
    } catch (e) {
      $('geminiStatus').textContent = `调用失败：${e.message}`;
    }
  }

  // --- Wire Events ---
  document.querySelectorAll('#sportFilterBar .sport-chip').forEach(btn => {
    btn.onclick = () => {
      coach.sportFilter = btn.dataset.sport || 'all';
      renderCoach();
    };
  });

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

  $('btnInspectIssueInLab').onclick = () => {
    const r = S.getSelectedReport();
    if (!r || getSport(r) !== 'rowing') return;
    const featured = r.featured_curves || [];
    const issues = featured.filter(c => c.role === 'issue' || c.role === 'interpolated');
    const exemplars = featured.filter(c => c.role === 'exemplar');
    const target = issues[Number($('selIssue').value)] || exemplars[Number($('selExemplar').value)];
    if (!target) return S.showToast('当前报告暂无可查看的精选桨曲线');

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

  if ($('inpCoachSearch')) {
    $('inpCoachSearch').addEventListener('input', ev => {
      coach.searchQuery = ev.target.value || '';
      const prevId = S.selectedReportId;
      renderSidebar();
      if (S.selectedReportId !== prevId && coach.view === 'session') {
        renderSession();
      }
    });
  }

  if ($('chkCoachUnreviewedOnly')) {
    $('chkCoachUnreviewedOnly').onchange = ev => {
      coach.unreviewedOnly = Boolean(ev.target.checked);
      const prevId = S.selectedReportId;
      renderSidebar();
      if (S.selectedReportId !== prevId && coach.view === 'session') {
        renderSession();
      }
    };
  }

  if ($('btnCopySessionBriefCmd')) {
    $('btnCopySessionBriefCmd').onclick = () => {
      const r = S.getSelectedReport();
      if (!r || !r.session_id) return alert('当前没有选中的训练报告。');
      const sid = r.session_id;
      const cmd = `.\\tools\\dev.ps1 ai-brief -ReportId ${sid} -Copy\n# 贴进 Gemini / AGY 后复制返回的 JSON，再运行：\n.\\tools\\dev.ps1 ai-merge -ReportId ${sid}`;
      S.copyText(cmd, `已复制 ${sid} 的两步复盘命令`);
    };
  }

  function buildTrendsCsv(list) {
    const csvCell = v => {
      const s = String(v ?? '');
      return /[",\r\n]/.test(s) ? `"${s.replace(/"/g, '""')}"` : s;
    };
    const rows = [
      ['session_id', 'date', 'sport', 'activity_name', 'distance_m', 'duration_str', 'avg_watts', 'avg_pace', 'avg_hr', 'watts_per_hr', 'score_standard', 'score_strict', 'headline'].join(','),
    ];
    const ordered = list.slice().sort((a, b) => (getReportSortMs(a) - getReportSortMs(b)) || String(a.session_id || '').localeCompare(String(b.session_id || '')));
    for (const r of ordered) {
      const s = r.summary || {};
      const ed = getReportEditions(r);
      const activeAi = ed.standard || ed.strict || r.ai_coach || {};
      const dist = s.distance_m ?? (s.distance_km != null ? Math.round(Number(s.distance_km) * 1000) : '');
      const pace = s.avg_pace_str || (s.avg_pace_km_str || '');
      rows.push([
        r.session_id || '',
        r.date || '',
        getSport(r),
        r.activity_name || '',
        dist,
        s.duration_str || '',
        s.avg_watts ?? '',
        pace,
        s.avg_hr ?? '',
        s.watts_per_hr ?? '',
        ed.standard && ed.standard.scores ? (ed.standard.scores.overall ?? '') : '',
        ed.strict && ed.strict.scores ? (ed.strict.scores.overall ?? '') : '',
        activeAi.headline || '',
      ].map(csvCell).join(','));
    }
    return '\uFEFF' + rows.join('\n') + '\n';
  }

  if ($('btnExportTrendsCsv')) {
    $('btnExportTrendsCsv').onclick = () => {
      const list = getFilteredReports();
      if (!list.length) return alert('当前筛选条件下没有可导出的训练记录。');
      const d = new Date();
      const stamp = `${d.getFullYear()}${String(d.getMonth() + 1).padStart(2, '0')}${String(d.getDate()).padStart(2, '0')}`;
      const fname = `pf550_trends_${coach.sportFilter}_${stamp}.csv`;
      S.downloadBlob(new Blob([buildTrendsCsv(list)], { type: 'text/csv;charset=utf-8' }), fname);
      S.showToast(`已导出 ${fname} (${list.length} 场)`);
    };
  }

  if ($('btnExportMarkdown')) {
    $('btnExportMarkdown').onclick = () => {
      const r = S.getSelectedReport();
      if (!r) return alert('当前没有可导出的报告。');
      const md = buildReportMarkdown(r);
      const fname = `pf550_coach_${r.session_id || 'report'}.md`;
      S.downloadBlob(new Blob([md], { type: 'text/markdown;charset=utf-8' }), fname);
      S.showToast(`已导出 ${fname}`);
    };
  }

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
  window.addEventListener('keydown', ev => {
    if (S.activeTab !== 'coach') return;
    const tag = (document.activeElement && document.activeElement.tagName) || '';
    if (tag === 'INPUT' || tag === 'SELECT' || tag === 'TEXTAREA') return;
    if (ev.key === '1') {
      ev.preventDefault();
      setPreferredEdition('standard');
      return;
    }
    if (ev.key === '2') {
      ev.preventDefault();
      setPreferredEdition('strict');
      return;
    }
    const list = getFilteredReports();
    if (!list.length) return;
    const idx = list.findIndex(r => r.session_id === S.selectedReportId);
    let nextIdx = -1;
    if (ev.key === 'ArrowUp' || ev.key === 'k') {
      nextIdx = idx <= 0 ? 0 : idx - 1;
    } else if (ev.key === 'ArrowDown' || ev.key === 'j') {
      nextIdx = idx < 0 ? 0 : Math.min(list.length - 1, idx + 1);
    }
    if (nextIdx >= 0 && list[nextIdx]) {
      ev.preventDefault();
      S.selectedReportId = list[nextIdx].session_id;
      coach.view = 'session';
      if ($('btnViewSession')) $('btnViewSession').classList.add('active-tab');
      if ($('btnViewTrends')) $('btnViewTrends').classList.remove('active-tab');
      renderCoach();
      const selEl = $('sessionList') && $('sessionList').querySelector('.sess-item.active');
      if (selEl && selEl.scrollIntoView) selEl.scrollIntoView({ block: 'nearest' });
    }
  });
})();
