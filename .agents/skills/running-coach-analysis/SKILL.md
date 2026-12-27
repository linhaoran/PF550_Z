---
name: running-coach-analysis
description: >-
  Analyze running workouts (easy/Z2 runs, tempo, intervals, long runs, trail or
  treadmill) directly from Intervals.icu + Garmin Official Personal API or local
  .FIT files via tools/multisport_analyzer.py, fuse cross-sport recovery context
  (CTL/ATL/TSB, HRV, sleep, Body Battery), synthesize dual-edition AI Running Coach
  reports (standard + strict), and update PF550_Z Studio (#coach). Use whenever the
  user asks to analyze a run, running log, pace/heart-rate drift, or update the
  running coach dashboard.
---

# Running Coach Analysis Workflow (Dual-Edition: Standard + Strict)

## Data Sources & CLI
- **Primary (Zero Manual Export)**: Intervals.icu API v1 (metadata, intervals, velocity/HR/cadence/grade streams) automatically enriched with Garmin Official Personal API running dynamics (`GCT`, `VO`, `VR`, `strideLength`, splits) via `tools/multisport_analyzer.py`.
- **Offline Fallback**: Local `.fit` file (`--fit path/to/run.fit`, zero-dep stdlib parser).
- **Cross-Sport & Recovery Context**: Read whichever is fresher between `G:\我的云端硬盘\中转\划船机\wellness\wellness_context.json` and `logs/wellness_context.json`, plus `wellness_baseline.json`. NEVER print or read raw keys from `tools/.secrets.local.json`.
- **Report Archive & Dashboard**: `tools/coach_reports/report_<SESSION_ID>.json` -> `reports_index.json` + `reports_bundle.js` -> `tools/pf550_studio.html#coach` (`🏃 跑步` filter).

## Step-by-Step Procedure

1. **Locate the target running session**
   ```powershell
   .\tools\.venv\Scripts\python.exe tools/multisport_analyzer.py list --sport running --days 30
   ```
   (API calls need network access: try sandboxed first and retry with `BypassSandbox: true` if blocked.)

2. **Extract deterministic running metrics (NEVER hand-calculate GAP/decoupling)**
   ```powershell
   .\tools\.venv\Scripts\python.exe tools/multisport_analyzer.py extract `
     --sport running `
     --latest `
     --out tools/coach_reports/report_<SESSION_ID>.json
   ```
   Inspect `summary`, `sport_metrics` (`avg_pace_sec_km`, `gap_str`, `ef_speed_hr`, `decoupling_pct`, `avg_cadence_spm`, `cadence_std`, `avg_stride_m`, `gct_ms`, `vo_cm`, `vr_pct`, `avg_run_power`, `elevation_gain_m`, `split_strategy`, `split_fade_pct`, `hr_zone_pcts`), `splits`, and `scores_baseline`.
   Read the freshest `wellness_context.json` + `wellness_baseline.json` to assess whether HR drift or heavy legs come from cumulative cross-sport load (e.g., rowing/cycling leg fatigue) or running pacing/form issues.

3. **Author BOTH report editions (`standard` + `strict`) in `<scratch>/ai_coach.json`**
   Ground every claim 100% in the deterministic metrics:
   - **`standard`（常规跑步教练版 · `AGY Running Coach`）**：结合本次跑步定位（轻松有氧跑 / 节奏跑 / 间歇 / 长距离）肯定配速控制、有氧效率与跑姿亮点，指出核心改进点与护膝/提效的渐进处方。
   - **`strict`（严肃跑步教练版 · `AGY Running Coach (Strict)`）**：按严肃耐力跑步队内考核标准零客套审计：
     - **配速纪律**：严查前 2km 盲目起快导致后半程正配速掉速（`split_fade_pct > +3%`）；
     - **有氧脱钩（`Pa:Hr`）**：有氧稳态跑脱钩 `> +5%` 或轻松跑心率顶进 Z3/Z4 灰区直接严扣分；
     - **步频与跑姿动力学**：低步频跨大步（`<170 spm`）、后程步频下滑、触地时间过长（`GCT > 260ms`）或垂直振幅过大（`VO > 9.5cm` / `VR > 9.5%`）需直接点名损伤风险（胫骨/膝关节负荷）；
     - **下肢疲劳与跨项防伤**：跑步是四项中唯一高冲击项目！若 `TSB < -15`、HRV 偏低、或前一日刚经历高负荷划船/骑行腿部疲劳，必须在 `next_session_drills` 给出明确的低冲击替代方案（游泳 / 划船机轻拉 / Zone 1–2 爬坡快走或单车）及停跑红线。

   Required dual-edition schema:
   ```json
   {
     "standard": {
       "engine": "AGY Running Coach",
       "headline": "常规视角一句话总结（<=28字）",
       "executive_summary": "3~4句总评，结合距离、配速/GAP、Pa:Hr脱钩、步频步幅、跑姿与恢复上下文",
       "scores": { "overall": 87, "pacing": 88, "aerobic_efficiency": 85, "cadence_form": 86, "zone_discipline": 88 },
       "strengths": ["亮点1（带具体实测数据）", "亮点2", "亮点3"],
       "focus_areas": ["改进点1（引用具体公里分段、脱钩%、步频/GCT/心率区间）", "改进点2"],
       "next_session_drills": ["可执行跑步处方1（含距离/心率上限/步频或跑姿提示）", "处方2", "处方3"],
       "pacing_analysis": "2~3句每公里配速走势、GAP 修正与 Pa:Hr 心率漂移分析",
       "biomechanics_analysis": "2~3句步频、步幅、GCT/VO 跑姿动力学及下肢冲击风险诊断"
     },
     "strict": {
       "engine": "AGY Running Coach (Strict)",
       "headline": "严肃考核视角直击硬伤的一句话总结（<=28字）",
       "executive_summary": "3~4句零客套硬核诊断（指出起快掉速、心率漂移、灰区垃圾跑或跨步代偿）",
       "scores": { "overall": 74, "pacing": 72, "aerobic_efficiency": 71, "cadence_form": 76, "zone_discipline": 75 },
       "strengths": ["客观过硬的底子1", "底子2"],
       "focus_areas": ["硬伤1（带精确公里段/掉速%/脱钩%/步频/GCT 数据）", "硬伤2", "硬伤3"],
       "next_session_drills": ["硬性配速/心率达标红线与防伤低冲击替代处方1", "红线2", "红线3"],
       "pacing_analysis": "2~3句配速纪律与心率脱钩基线审计",
       "biomechanics_analysis": "2~3句步频稳定度与 GCT/VO 冲击负荷严格审计"
     }
   }
   ```

4. **Merge dual editions & rebuild dashboard bundle**
   ```powershell
   .\tools\.venv\Scripts\python.exe tools/multisport_analyzer.py merge-ai `
     --report tools/coach_reports/report_<SESSION_ID>.json `
     --ai     <scratch_ai_json>
   .\tools\dev.ps1 sync-coach
   ```

5. **Deliver concise dual-perspective summary**
   Summarize deterministic KPIs (`distance`, `pace/GAP`, `Pa:Hr`, `cadence`, `stride`, `GCT/VO`, `HR`) + both **常规版** and **严肃版**核心结论，附报告文件链接，并提示可在 `.\tools\dev.ps1 coach` 筛选 `🏃 跑步` 查看与切换双版本。
