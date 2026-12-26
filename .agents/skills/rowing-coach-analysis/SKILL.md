---
name: rowing-coach-analysis
description: >-
  Analyze PF550_Z rowing workout exports (pf550_ble_*.json / pf550_curves_*.json
  + pf550_serial_*.log, typically stored in G:\我的云端硬盘\中转\划船机), compute
  deterministic biomechanical and firmware health metrics via tools/rowing_analyzer.py,
  synthesize a structured AI Coach report JSON, and update the unified PF550_Z Studio
  Coach Dashboard (tools/pf550_studio.html#coach). Use whenever the user asks to
  analyze a rowing log, review a workout, or update the rowing coach web dashboard.
---

# PF550_Z Rowing Coach Analysis Workflow

## Default Data Locations
- **Raw user exports**: `G:\我的云端硬盘\中转\划船机\` (`pf550_curves_YYYYMMDD_HHMMSS.json`, `pf550_serial_YYYYMMDD_HHMMSS.log`, `pf550_curves_YYYYMMDD_HHMMSS.csv`).
- **Analyzer CLI**: `tools/rowing_analyzer.py` (pure Python stdlib).
- **Archived Coach Reports**: `tools/coach_reports/report_YYYYMMDD_HHMMSS.json`
- **Index & Offline Bundle**: `tools/coach_reports/reports_index.json` and `tools/coach_reports/reports_bundle.js`
- **Studio Web App**: `tools/pf550_studio.html` + `tools/studio/*.js` (launch via `.\tools\dev.ps1 studio` or `.\tools\dev.ps1 coach`).

## Step-by-Step Procedure

1. **Locate the latest raw export pair**
   - List `G:\我的云端硬盘\中转\划船机` sorted by `LastWriteTime` descending (note: `G:\` is outside the workspace, so try sandboxed first and retry with `BypassSandbox: true` if denied).
   - Match the target `pf550_curves_*.json` with its corresponding `pf550_serial_*.log` from the same workout (timestamps within a few minutes).
   - Copy the target pair into the scratch directory (`<appDataDir>\brain\<conversation-id>\scratch\`) so subsequent analysis runs inside the sandbox.

2. **Extract deterministic metrics (NEVER hand-calculate metrics)**
   Run:
   ```powershell
   python tools/rowing_analyzer.py extract `
     --json <scratch_json> `
     --log  <scratch_log> `
     --out  tools/coach_reports/report_<SESSION_ID>.json
   ```
   Inspect the generated report's `summary`, `biomechanics`, `splits`, `firmware_health`, `featured_curves`, and `scores_baseline`. Also check `tools/coach_reports/reports_index.json` to compare against prior sessions (progress in Watts, smooth rate, cardiac efficiency `W/bpm`, dip depth/location).

3. **Author the structured `ai_coach` block**
   Write a temporary JSON payload (`ai_coach.json` in scratch) conforming strictly to this schema (in concise, actionable Chinese grounded 100% in the extracted numbers):
   ```json
   {
     "engine": "AGY Coach",
     "headline": "一句话总结核心表现（<=28字）",
     "executive_summary": "3~4句总评，结合距离、功率、配速、心率与曲线形态，以及相对上次训练的变化",
     "scores": {
       "overall": 88,
       "catch": 94,
       "smoothness": 84,
       "pacing": 92,
       "efficiency": 87
     },
     "strengths": [
       "亮点1（必须带具体实测数据）",
       "亮点2",
       "亮点3"
     ],
     "focus_areas": [
       "改进点1（引用具体问题桨号、凹陷深度%与行程位置%）",
       "改进点2"
     ],
     "next_session_drills": [
       "具体可执行训练处方1（含桨频/距离/体感提示）",
       "处方2",
       "处方3"
     ],
     "pacing_analysis": "2~3句分段趋势、正/负配速与心率效率（W/bpm）解读",
     "biomechanics_analysis": "2~3句抓水斜率、峰值位置、峰均比与凹陷位置聚类（如 33–41% 蹬腿→开背衔接点）的生物力学根因分析，并点出可供叠图对照的典范桨号与问题桨号",
     "firmware_assessment": "1~2句 PF550_Z 固件/BLE 并发健康审计（drop、断连、丢片与线性插值效果）"
   }
   ```

4. **Merge AI block and rebuild index + offline bundle**
   Run:
   ```powershell
   python tools/rowing_analyzer.py merge-ai `
     --report tools/coach_reports/report_<SESSION_ID>.json `
     --ai     <scratch_ai_json>
   ```
   This automatically updates `tools/coach_reports/reports_index.json` and `tools/coach_reports/reports_bundle.js`.

5. **Deliver concise summary to user**
   - Summarize the key findings and longitudinal changes compared with previous workouts.
   - Provide clickable links to the updated report and remind the user to refresh or run `.\tools\dev.ps1 coach` to view the interactive dashboard.
