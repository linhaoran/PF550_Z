---
name: cycling-coach-analysis
description: >-
  Analyze cycling workouts (outdoor rides, Zwift/MyWhoosh indoor rides, power-meter
  or HR rides) directly from Intervals.icu + Garmin Official Personal API or local
  .FIT files via tools/multisport_analyzer.py, fuse cross-sport recovery context
  (CTL/ATL/TSB, HRV, sleep, Body Battery), synthesize dual-edition AI Cycling Coach
  reports (standard + strict), and update PF550_Z Studio (#coach). Use whenever the
  user asks to analyze a cycling workout, bike ride, FTP/Z2 ride, or update the
  cycling coach dashboard.
---

# Cycling Coach Analysis Workflow (Dual-Edition: Standard + Strict)

## Data Sources & CLI
- **Primary (Zero Manual Export)**: Intervals.icu API v1 (`/activity/{id}`, `/intervals`, `/streams`) + Garmin Personal API automatic enrichment via `tools/multisport_analyzer.py`.
- **Offline Fallback**: Local `.fit` file (`--fit path/to/ride.fit`, pure Python stdlib parser).
- **Cross-Sport & Recovery Context**: Read whichever is fresher between `G:\我的云端硬盘\中转\划船机\wellness\wellness_context.json` and `logs/wellness_context.json`, plus `wellness_baseline.json`. NEVER print or read raw keys from `tools/.secrets.local.json`.
- **Report Archive & Dashboard**: `tools/coach_reports/report_<SESSION_ID>.json` -> `reports_index.json` + `reports_bundle.js` -> `tools/pf550_studio.html#coach` (`🚴 骑行` filter).

## Step-by-Step Procedure

1. **Locate the target cycling session**
   Run:
   ```powershell
   .\tools\.venv\Scripts\python.exe tools/multisport_analyzer.py list --sport cycling --days 30
   ```
   (Note: API calls need network access, so try sandboxed first and retry with `BypassSandbox: true` if blocked. If the user provided a local `.fit` file, copy it to scratch and pass `--fit`.)

2. **Extract deterministic cycling metrics (NEVER hand-calculate NP/VI/decoupling)**
   Run:
   ```powershell
   .\tools\.venv\Scripts\python.exe tools/multisport_analyzer.py extract `
     --sport cycling `
     --latest `
     --out tools/coach_reports/report_<SESSION_ID>.json
   ```
   (Or pass `--activity-id <ID>` or `--fit <scratch_fit>`, or omit `--out` to auto-name in `tools/coach_reports/`.)
   Inspect `summary`, `sport_metrics` (`normalized_power`, `variability_index`, `intensity_factor`, `tss`, `ef`, `decoupling_pct`, `avg_cadence`, `cadence_std`, `coasting_pct`, `elevation_gain_m`, `lr_balance`, `hr_zone_pcts`, `power_zone_pcts`), `splits`, and `scores_baseline`.
   Also read the freshest `wellness_context.json` + `wellness_baseline.json` to contextualize `CTL/ATL/TSB`, prior-day cross-sport load (rowing/running/swimming), HRV/RHR delta, sleep stages, and Body Battery.

3. **Author BOTH report editions (`standard` + `strict`) in `<scratch>/ai_coach.json`**
   Ground every claim 100% in the extracted deterministic numbers:
   - **`standard`（常规骑行教练版 · `AGY Cycling Coach`）**：肯定有氧构建、配功稳态、爬坡耐力或踏频进步，结合当前恢复状态与训练意图（Z2 燃脂有氧 / 甜区 SST / 阈值 / 户外拉练）给出循序渐进的改进建议与下次处方。
   - **`strict`（严肃骑行教练版 · `AGY Cycling Coach (Strict)`）**：按竞技公路/铁三功率训练硬标准零客套审计：
     - **配功纪律（VI）**：平路/室内 Z2 或甜区要求 `VI <= 1.05`（丘陵路 `<= 1.12`），严查锯齿化发力与频繁暴冲；
     - **有氧脱钩（`Pw:Hr`）**：稳态有氧超过 `+5%` 直接判有氧底子不足或补水/糖原/疲劳拖累；
     - **灰区与极化纪律**：检查 Z3 垃圾里程占比是否过高、该轻松时顶高心率；
     - **踏频与空踩**：严查低踏频重齿碾压（`<78 rpm`）或平路高空踩占比（`coasting_pct > 15%`）；
     - **疲劳恢复处方**：若 `TSB < -15`、HRV 偏低或连续高负荷，必须在 `next_session_drills` 中给出明确的低冲击减脂/主动恢复方案（如 Zone 1 轻齿高踏频排酸骑、快走或错峰上肢/核心）及停训红线。

   Required dual-edition schema:
   ```json
   {
     "standard": {
       "engine": "AGY Cycling Coach",
       "headline": "常规视角一句话总结（<=28字）",
       "executive_summary": "3~4句总评，结合距离、均功/NP、VI、EF、Pw:Hr脱钩、踏频及跨项恢复上下文",
       "scores": { "overall": 86, "power_discipline": 88, "aerobic_efficiency": 85, "cadence_control": 84, "pacing": 87 },
       "strengths": ["亮点1（带具体实测数据）", "亮点2", "亮点3"],
       "focus_areas": ["改进点1（引用具体分段、VI/脱钩%/踏频/区间占比）", "改进点2"],
       "next_session_drills": ["可执行骑行处方1（含时长/功率或心率区间/目标踏频）", "处方2", "处方3"],
       "pacing_analysis": "2~3句分段功率、NP/VI 与 Pw:Hr 心率效率衰减解读",
       "biomechanics_analysis": "2~3句踏频稳定度、空踩占比、爬坡配功与功率/心率区间分布诊断"
     },
     "strict": {
       "engine": "AGY Cycling Coach (Strict)",
       "headline": "严肃考核视角直击硬伤的一句话总结（<=28字）",
       "executive_summary": "3~4句零客套硬核诊断（指出功率波动、脱钩、灰区或恢复负债）",
       "scores": { "overall": 73, "power_discipline": 72, "aerobic_efficiency": 70, "cadence_control": 76, "pacing": 74 },
       "strengths": ["客观过硬的底子1", "底子2"],
       "focus_areas": ["硬伤1（精确到分段/VI/脱钩%/区间%）", "硬伤2", "硬伤3"],
       "next_session_drills": ["硬性达标红线/恢复与减脂替代处方1", "红线2", "红线3"],
       "pacing_analysis": "2~3句配功纪律、掉功与有氧效率基线审计",
       "biomechanics_analysis": "2~3句踏频/空踩/区间极化严格审计"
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
   Summarize deterministic KPIs (`distance`, `NP/AvgW`, `VI`, `EF`, `Pw:Hr`, `cadence`, `HR`) + both **常规版** and **严肃版**核心结论，附报告文件链接，并提示可在 `.\tools\dev.ps1 coach` 筛选 `🚴 骑行` 查看与切换双版本。
