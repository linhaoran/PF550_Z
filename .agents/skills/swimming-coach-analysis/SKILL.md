---
name: swimming-coach-analysis
description: >-
  Analyze pool or open-water swimming workouts directly from Intervals.icu + Garmin
  Official Personal API (including per-length SWOLF, strokes, stroke type, and rest
  intervals) or local .FIT files via tools/multisport_analyzer.py, fuse cross-sport
  recovery context, synthesize dual-edition AI Swimming Coach reports (standard +
  strict), and update PF550_Z Studio (#coach). Use whenever the user asks to analyze
  a swim workout, SWOLF, swim pace, or update the swimming coach dashboard.
---

# Swimming Coach Analysis Workflow (Dual-Edition: Standard + Strict)

## Data Sources & CLI
- **Primary (Zero Manual Export)**: Intervals.icu API v1 + Garmin Official Personal API (`/activity/{id}/splits` with `lengthDTOs` for per-length SWOLF, strokes per length, stroke type, and rest time) via `tools/multisport_analyzer.py`.
- **Offline Fallback**: Local `.fit` file (`--fit path/to/swim.fit`, parses FIT `length` message 101 natively with zero external dependencies).
- **Cross-Sport & Recovery Context**: Read whichever is fresher between `G:\我的云端硬盘\中转\划船机\wellness\wellness_context.json` and `logs/wellness_context.json`, plus `wellness_baseline.json`. NEVER print or read raw keys from `tools/.secrets.local.json`.
- **Report Archive & Dashboard**: `tools/coach_reports/report_<SESSION_ID>.json` -> `reports_index.json` + `reports_bundle.js` -> `tools/pf550_studio.html#coach` (`🏊 游泳` filter).

## Step-by-Step Procedure

1. **Locate the target swimming session**
   ```powershell
   .\tools\.venv\Scripts\python.exe tools/multisport_analyzer.py list --sport swimming --days 30
   ```
   (API calls need network access: try sandboxed first and retry with `BypassSandbox: true` if blocked. For pool swims, Garmin Personal API usually provides the richest per-length SWOLF/stroke data — `--source auto` automatically enriches Intervals.icu with Garmin lengths!)

2. **Extract deterministic swimming metrics (NEVER hand-calculate SWOLF/DPS)**
   ```powershell
   .\tools\.venv\Scripts\python.exe tools/multisport_analyzer.py extract `
     --sport swimming `
     --latest `
     --out tools/coach_reports/report_<SESSION_ID>.json
   ```
   Inspect `summary`, `sport_metrics` (`pool_length_m`, `active_lengths`, `total_strokes`, `avg_swolf`, `best_swolf`, `swolf_drift`, `avg_strokes_per_length`, `avg_stroke_rate_spm`, `dps_m`, `moving_sec`, `elapsed_sec`, `rest_sec`, `swim_rest_density_pct`, `fade_pct`, `stroke_types`), `splits`, `time_series`, and `scores_baseline`.
   Also read the freshest `wellness_context.json` + `wellness_baseline.json` (especially noting upper-body/lat load from recent rowing sessions, which directly affects catch/pull efficiency in swimming!).

3. **Author BOTH report editions (`standard` + `strict`) in `<scratch>/ai_coach.json`**
   Ground every claim 100% in the deterministic metrics:
   - **`standard`（常规游泳教练版 · `AGY Swimming Coach`）**：结合本次游泳定位（有氧耐力长游 / 间歇分组 / 技术分解游 / 跨项主动恢复游）肯定配速、SWOLF、每划走距（DPS）与泳姿表现，给出水感、抱水、换气与打腿的渐进练习（如划手掌/夹浮板/单臂分解/握拳游）。
   - **`strict`（严肃游泳教练版 · `AGY Swimming Coach (Strict)`）**：按严肃游泳/铁三公开水域训练标准零客套审计：
     - **划水效率（SWOLF & DPS）**：严查后半程每趟划数上升且单趟耗时变慢（`swolf_drift > +1.5` 或 `fade_pct > +3%`），直指“空划打滑/核心下沉/高肘塌陷”；
     - **游休密度（`swim_rest_density_pct`）**：长距离有氧游若池边休息占比过大（密度 `<72%` 且非高强度短间歇），严批训练密度不足、心率断档；
     - **分趟稳定性**：严查单趟划数忽高忽低（换气侧失衡或蹬壁滑行偷懒）；
     - **肩背协同与恢复**：游泳与划船共用背阔肌与肩袖肌群！若前 24h 内有高负荷划船或 `TSB < -15`，明确区分「背阔肌疲劳掉抱水」与「纯技术短板」，给出针对性肩袖激活、低强度技术分解游或下肢恢复替代方案。

   Required dual-edition schema:
   ```json
   {
     "standard": {
       "engine": "AGY Swimming Coach",
       "headline": "常规视角一句话总结（<=28字）",
       "executive_summary": "3~4句总评，结合总距离、/100m配速、SWOLF、每划走距DPS、游休密度与跨项恢复状态",
       "scores": { "overall": 85, "efficiency": 84, "pacing": 86, "stroke_stability": 85, "density": 86 },
       "strengths": ["亮点1（带具体实测数据）", "亮点2", "亮点3"],
       "focus_areas": ["改进点1（引用具体分组/趟数、SWOLF漂移、单趟划数与游休比）", "改进点2"],
       "next_session_drills": ["可执行游泳处方1（含热身/分解Drill/主课组数×距离/间歇时间）", "处方2", "处方3"],
       "pacing_analysis": "2~3句分组配速走势、后半程衰减与池边间歇密度解读",
       "biomechanics_analysis": "2~3句 SWOLF、每趟划数、DPS 与泳姿稳定性诊断"
     },
     "strict": {
       "engine": "AGY Swimming Coach (Strict)",
       "headline": "严肃考核视角直击硬伤的一句话总结（<=28字）",
       "executive_summary": "3~4句零客套硬核诊断（指出后程划效崩塌、游休松散或肩背疲劳代偿）",
       "scores": { "overall": 72, "efficiency": 70, "pacing": 73, "stroke_stability": 74, "density": 71 },
       "strengths": ["客观过硬的底子1", "底子2"],
       "focus_areas": ["硬伤1（带精确趟号/组次/SWOLF漂移/密度%数据）", "硬伤2", "硬伤3"],
       "next_session_drills": ["硬性划数/包干时间红线与肩背恢复处方1", "红线2", "红线3"],
       "pacing_analysis": "2~3句配速纪律、包干密度与后程掉速审计",
       "biomechanics_analysis": "2~3句 SWOLF/DPS 恶化与核心/抱水技术短板审计"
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
   Summarize deterministic KPIs (`distance`, `pace/100m`, `SWOLF`, `strokes/length`, `DPS`, `swim_rest_density_pct`, `fade_pct`) + both **常规版** and **严肃版**核心结论，附报告文件链接，并提示可在 `.\tools\dev.ps1 coach` 筛选 `🏊 游泳` 查看与切换双版本。
