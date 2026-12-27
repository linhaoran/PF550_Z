---
name: rowing-coach-analysis
description: >-
  Analyze PF550_Z rowing workout exports (pf550_ble_*.json / pf550_curves_*.json
  + pf550_serial_*.log, typically stored in G:\我的云端硬盘\中转\划船机 or logs/pulled),
  compute deterministic biomechanical and firmware health metrics via tools/rowing_analyzer.py,
  synthesize dual-edition AI Coach reports (standard + strict), and update the unified
  PF550_Z Studio Coach Dashboard (tools/pf550_studio.html#coach). Use whenever the user
  asks to analyze a rowing log, review a workout, or update the rowing coach web dashboard.
---

# PF550_Z Rowing Coach Analysis Workflow (Dual-Edition: Standard + Strict)

## Default Data Locations
- **Raw user exports**:
  1. Primary archive: `G:\我的云端硬盘\中转\划船机\` (`pf550_ble_*.json`, `pf550_curves_*.json`, `pf550_serial_*.log`).
  2. Local fallback (for portable / non-GDrive setups): `logs/pulled/` (`pf550_ble_*.json`, `pf550_board_*.json`).
- **Analyzer CLI**: `tools/rowing_analyzer.py` (pure Python stdlib).
- **Cross-Sport & Recovery Context (Optional)**:
  - Recent 14-day snapshot: `G:\我的云端硬盘\中转\划船机\wellness\wellness_context.json` (24/7 cloud-updated via Google Apps Script `tools/gas_wellness_sync.gs`) or local `logs/wellness_context.json` (synced via `.\tools\dev.ps1 wellness`) — prefer whichever has the newer `synced_at` timestamp.
  - Multi-year athlete baseline & monthly rollups: `G:\我的云端硬盘\中转\划船机\wellness\wellness_baseline.json` or `logs/wellness_baseline.json` + full archive `wellness_history.json` (initialized once via `.\tools\dev.ps1 wellness-init`).
  - Credentials stay strictly in gitignored `tools/.secrets.local.json` (local) or Google Apps Script Properties (cloud).
- **Cross-Sport & Recovery Context (Optional)**:
  - Recent 14-day snapshot: `G:\我的云端硬盘\中转\划船机\wellness\wellness_context.json` (24/7 cloud-updated via Google Apps Script `tools/gas_wellness_sync.gs`) or local `logs/wellness_context.json` (synced via `.\tools\dev.ps1 wellness`) — prefer whichever has the newer `synced_at` timestamp.
  - Multi-year athlete baseline & monthly rollups: `G:\我的云端硬盘\中转\划船机\wellness\wellness_baseline.json` or `logs/wellness_baseline.json` + full archive `wellness_history.json` (initialized once via `.\tools\dev.ps1 wellness-init`).
  - Credentials stay strictly in gitignored `tools/.secrets.local.json` (local) or Google Apps Script Properties (cloud).
- **Archived Coach Reports**: `tools/coach_reports/report_<SESSION_ID>.json`
- **Index & Offline Bundle**: `tools/coach_reports/reports_index.json` and `tools/coach_reports/reports_bundle.js`
- **Studio Web App**: `tools/pf550_studio.html` + `tools/studio/*.js` (launch via `.\tools\dev.ps1 studio` or `.\tools\dev.ps1 coach`).

## Step-by-Step Procedure

1. **Locate the latest raw export**
   - List `G:\我的云端硬盘\中转\划船机` (and fall back to `logs/pulled` if unavailable) sorted by `LastWriteTime` descending (note: `G:\` is outside the workspace, so try sandboxed first and retry with `BypassSandbox: true` if denied).
   - For BLE/board blackbox pulls (`pf550_ble_*.json` / `pf550_board_*.json`), a single JSON file already embeds HR and firmware telemetry.
   - For PC serial exports (`pf550_curves_*.json`), match with its corresponding `pf550_serial_*.log` from the same workout (timestamps within a few minutes).
   - Copy the target file(s) into the scratch directory (`<appDataDir>\brain\<conversation-id>\scratch\`) so subsequent analysis runs inside the sandbox.

2. **Extract deterministic metrics (NEVER hand-calculate metrics)**
   Run:
   ```powershell
   .\tools\.venv\Scripts\python.exe tools/rowing_analyzer.py extract `
     --json <scratch_json> `
     [--log <scratch_log>] `
     --out  tools/coach_reports/report_<SESSION_ID>.json
   ```
   Inspect the generated report's `summary`, `biomechanics`, `splits`, `firmware_health`, `featured_curves`, `stroke_series`, and `scores_baseline`, and check `tools/coach_reports/reports_index.json` for longitudinal comparison.
   For deeper strict-coach auditing, inspect per-split power std, mid-piece pauses/zero-watt drops, `peakPos` spread, consecutive dip streaks (`>= 3–4` strokes), `Drive:Recovery` ratio, cardiac drift (`W/bpm` across splits and vs personal baseline), and deviation from the ideal Haystack curve.
   - **Cross-Sport & Recovery Context**: Read whichever is fresher between `G:\我的云端硬盘\中转\划船机\wellness\wellness_context.json` (cloud Apps Script) and `logs/wellness_context.json` (if stale and `tools/.secrets.local.json` is configured, run `.\tools\dev.ps1 wellness`), plus `wellness_baseline.json` (30d/90d/365d personal RHR/HRV/CTL/weight/rowing baselines + monthly rollups). Incorporate `current_readiness` (`CTL/ATL/TSB`, RHR/HRV delta vs personal baseline, sleep duration/stages, Body Battery, 7d avg steps / NEAT, fatigue alerts) and `recent_activities` (running, cycling, strength, walking) into BOTH `standard` and `strict` editions to distinguish true physiological fatigue/cross-sport load from pure rowing technique issues. NEVER print or read raw keys from `tools/.secrets.local.json`.
   - **Cross-Sport & Recovery Context**: Read whichever is fresher between `G:\我的云端硬盘\中转\划船机\wellness\wellness_context.json` (cloud Apps Script) and `logs/wellness_context.json` (if stale and `tools/.secrets.local.json` is configured, run `.\tools\dev.ps1 wellness`), plus `wellness_baseline.json` (30d/90d/365d personal RHR/HRV/CTL/weight/rowing baselines + monthly rollups). Incorporate `current_readiness` (`CTL/ATL/TSB`, RHR/HRV delta vs personal baseline, sleep duration/stages, Body Battery, 7d avg steps / NEAT, fatigue alerts) and `recent_activities` (running, cycling, strength, walking) into BOTH `standard` and `strict` editions to distinguish true physiological fatigue/cross-sport load from pure rowing technique issues. NEVER print or read raw keys from `tools/.secrets.local.json`.

3. **Author BOTH report editions (`standard` + `strict`) in one JSON**
   Write a temporary JSON payload (`ai_coach.json` in scratch) containing **both** `"standard"` and `"strict"` blocks, each grounded 100% in the deterministic extracted numbers:
   - **`standard`（常规教练版 · `AGY Coach`）**：鼓励与建设性指导并重；结合用户当次训练定位（轻松划 / UT2 / 测试划 / 技术划）肯定亮点与横向进步，指出核心改进空间，给出循序渐进的下次处方。
   - **`strict`（严肃教练版 · `AGY Coach (Strict)`）**：按竞技赛艇/队内考核硬标准零客套审计；严查中途停桨、慢热偷懒、分段功率标准差、有氧效率 `W/bpm` 相对个人历史基线的衰减与心率漂移、驱动:回桨时间比（`Drive:Recovery`）、轻负荷技术达标率（UT2 门槛 ≥85%）、连续凹陷串以及相对理想圆拱的形态变形，给出不打折的评分与硬性达标红线。**当检测到疲劳累积、高密度连划或 `W/bpm` 明显下滑时，必须在 `next_session_drills` 中给出具体可执行的「恢复与减脂替代方案」（主动恢复如 45–60 分钟 Zone 1–2 快走/爬坡走或低阻单车、不冲突的错峰上肢推类+静态核心，以及明确的纯休息触发红线），避免仅说“休息”而不顾减脂/日常节律。**

   Required dual-edition schema:
   ```json
   {
     "standard": {
       "engine": "AGY Coach",
       "headline": "常规视角一句话总结（<=28字）",
       "executive_summary": "3~4句总评，结合距离、功率、配速、心率、曲线形态及相对历史的变化",
       "scores": { "overall": 88, "catch": 94, "smoothness": 83, "pacing": 91, "efficiency": 87 },
       "strengths": ["亮点1（带具体实测数据）", "亮点2", "亮点3"],
       "focus_areas": ["改进点1（引用具体桨号、凹陷深度%与行程位置%）", "改进点2"],
       "next_session_drills": ["可执行训练处方1（含桨频/距离/体感提示）", "处方2", "处方3"],
       "pacing_analysis": "2~3句分段趋势、正/负配速与心率效率解读",
       "biomechanics_analysis": "2~3句抓水、峰位、峰均比与凹陷位置聚类分析，并点出典范桨与问题桨号",
       "firmware_assessment": "1~2句 PF550_Z 固件/BLE 并发健康审计"
     },
     "strict": {
       "engine": "AGY Coach (Strict)",
       "headline": "严肃考核视角直击硬伤的一句话总结（<=28字）",
       "executive_summary": "3~4句零客套硬核诊断（指出疲劳/效率衰减、纪律问题或技术未达标处）",
       "scores": { "overall": 74, "catch": 90, "smoothness": 72, "pacing": 70, "efficiency": 68 },
       "strengths": ["客观过硬的底子1", "底子2"],
       "focus_areas": ["硬伤1（带精确桨号/停桨点/标准差/心率漂移数据）", "硬伤2", "硬伤3"],
       "next_session_drills": ["硬性恢复/纪律/达标红线1", "红线2", "红线3"],
       "pacing_analysis": "2~3句配速纪律、停桨/波动标准差与有氧效率对比基线审计",
       "biomechanics_analysis": "2~3句严格生物力学与理想圆拱偏差/连坑/驱动回桨比诊断",
       "firmware_assessment": "1~2句固件与链路健康审计"
     }
   }
   ```

4. **Merge dual editions and rebuild index + offline bundle**
   Run:
   ```powershell
   .\tools\.venv\Scripts\python.exe tools/rowing_analyzer.py merge-ai `
     --report tools/coach_reports/report_<SESSION_ID>.json `
     --ai     <scratch_ai_json>
   ```
   `merge-ai` automatically writes both `ai_coach_editions.standard` and `ai_coach_editions.strict` (plus `ai_coach` pointing to `standard` for backwards compatibility), and rebuilds `tools/coach_reports/reports_index.json` and `tools/coach_reports/reports_bundle.js`.

5. **Deliver concise dual-perspective summary to user**
   - Summarize key deterministic metrics plus both **常规教练视角** and **严肃教练视角** core verdicts/scores.
   - Provide clickable links to the updated report and remind the user to refresh or run `.\tools\dev.ps1 coach` to switch between the `💬 常规教练版` and `🔥 严肃教练版` tabs in the dashboard.
