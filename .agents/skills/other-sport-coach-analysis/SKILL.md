---
name: other-sport-coach-analysis
description: >-
  Analyze non-core cross-training and active-recovery workouts (walking, hiking,
  elliptical, stair stepper, strength/gym, HIIT, yoga/mobility, ball sports)
  directly from Intervals.icu + Garmin Official Personal API or local .FIT files
  via tools/multisport_analyzer.py (--sport other), fuse cross-sport recovery
  context (CTL/ATL/TSB, HRV, sleep, Body Battery), synthesize dual-edition AI
  Coach reports (standard + strict), and update PF550_Z Studio (#coach -> 🏅 其他)
  and Private Google Drive Coach UI. Use whenever the user asks to analyze a
  walk, hike, elliptical, strength, stair-stepper, or other cross-training workout.
---

# Other Sports & Cross-Training Coach Workflow (Dual-Edition: Standard + Strict)

## Covered Activities (`sport = "other"`)
Automatically captures all activities outside Rowing / Cycling / Running / Swimming, while preserving fine-grained subtype labels (`activity_subtype`):
- **步行 / 徒步** (`Walk` / `Hike` / incline treadmill walk)
- **椭圆机 / 爬楼机** (`Elliptical` / `Stair Stepper`)
- **力量与核心训练** (`Strength` / `Gym` / `Core`)
- **有氧 / HIIT / 瑜伽拉伸 / 球类户外** (`Cardio` / `HIIT` / `Yoga` / `Mobility` / `Sport`)

## Data Sources & CLI
- **Primary (Zero Manual Export)**: Intervals.icu API v1 + Garmin Official Personal API via `tools/multisport_analyzer.py`.
- **Offline Fallback**: Local `.fit` file (`--fit path/to/activity.fit`).
- **Cross-Sport & Recovery Context**: Read whichever is fresher between `G:\我的云端硬盘\中转\划船机\wellness\wellness_context.json` and `logs/wellness_context.json`, plus `wellness_baseline.json`. NEVER print or read raw keys from `tools/.secrets.local.json`.
- **Report Archive & Dashboards**: `tools/coach_reports/report_<SESSION_ID>.json` -> `reports_index.json` + `reports_bundle.js` -> `PF550_Z Studio (#coach -> 🏅 其他)` & `tools/gas_coach_ui.html` (via `.\tools\dev.ps1 sync-coach`).

## Step-by-Step Procedure

1. **Locate target `other` activities**
   ```powershell
   .\tools\.venv\Scripts\python.exe tools/multisport_analyzer.py list --sport other --days 30
   ```
   (API calls need network access: try sandboxed first and retry with `BypassSandbox: true` if blocked.)

2. **Extract deterministic metrics (NEVER hand-calculate HR drift / zone shares / kcal rate)**
   ```powershell
   .\tools\.venv\Scripts\python.exe tools/multisport_analyzer.py extract `
     --sport other `
     --latest `
     --out tools/coach_reports/report_<SESSION_ID>.json
   ```
   Inspect `summary`, `sport_metrics` (`activity_subtype`, `raw_type`, `avg_speed_kmh`, `avg_pace_str`, `elevation_gain_m`, `avg_watts`, `avg_cadence`, `hr_drift_pct`, `aerobic_z12_pct`, `kcal_per_min`, `hr_zone_pcts`), `splits`, and `scores_baseline`.
   Read `wellness_context.json` + `wellness_baseline.json` to evaluate whether this session served its cross-training role (active recovery / fat-loss NEAT / low-impact cardio / complementary strength) without colliding with core Rowing/Cycling/Running leg or back recovery!

3. **Author BOTH report editions (`standard` + `strict`) in `<scratch>/ai_coach.json`**
   - **`standard`（常规交叉训练教练版 · `AGY Cross-Train Coach`）**：肯定低冲击有氧燃脂、主动恢复或辅助肌群强化带来的跨项收益，结合心率区间、热量消耗效率与当前恢复态给出实用衔接建议。
   - **`strict`（严肃交叉训练教练版 · `AGY Cross-Train Coach (Strict)`）**：按耐力运动员交叉训练纪律零客套审计：
     - **定位清晰度**：步行/椭圆机作为恢复与减脂课应稳守 Z1–Z2（`aerobic_z12_pct >= 85%`），严查不知不觉顶进 Z3 变成“伪恢复/偷加疲劳”；反之若目标是减脂有氧但时长 `<30min` 或心率过低（全程 `<55%` 最大心率），直指有效刺激偏弱；
     - **肌群冲突审计**：排查椭圆机/爬楼机/下肢力量是否安排在划船或骑行高强度课前后 24h 内造成股四头肌重叠过劳；
     - **可执行替代与衔接红线**：在 `next_session_drills` 给出精确心率上限、时长/坡度/阻力或错峰肌群处方。

   Required dual-edition schema:
   ```json
   {
     "standard": {
       "engine": "AGY Cross-Train Coach",
       "headline": "常规视角一句话总结（<=28字）",
       "executive_summary": "3~4句总评，结合细分运动类型、时长/距离、心率区间、燃脂效率与跨项恢复协同",
       "scores": { "overall": 86, "zone_control": 88, "duration_volume": 85, "hr_stability": 87, "recovery_fit": 86 },
       "strengths": ["亮点1（带具体实测数据）", "亮点2", "亮点3"],
       "focus_areas": ["改进点1（引用具体分段、心率漂移%、区间占比或跨项错峰问题）", "改进点2"],
       "next_session_drills": ["可执行交叉训练处方1（含时长/心率上限/坡度或阻力提示）", "处方2", "处方3"],
       "pacing_analysis": "2~3句分段节奏、心率前后漂移与持续消耗解读",
       "biomechanics_analysis": "2~3句细分运动特征（步频/爬升/阻力/区间分布）与对主项划船/骑行/跑步的协同或干扰诊断"
     },
     "strict": {
       "engine": "AGY Cross-Train Coach (Strict)",
       "headline": "严肃考核视角直击硬伤的一句话总结（<=28字）",
       "executive_summary": "3~4句零客套硬核诊断（指出伪恢复、有效时长不足或与主项肌群冲突）",
       "scores": { "overall": 74, "zone_control": 72, "duration_volume": 75, "hr_stability": 76, "recovery_fit": 73 },
       "strengths": ["客观过硬的底子1", "底子2"],
       "focus_areas": ["硬伤1（带精确区间%/心率漂移/时长/冲突日期数据）", "硬伤2", "硬伤3"],
       "next_session_drills": ["硬性心率上限/时长达标红线与主项错峰处方1", "红线2", "红线3"],
       "pacing_analysis": "2~3句心率纪律与分段稳定性严格审计",
       "biomechanics_analysis": "2~3句交叉训练效率与下肢/背部负荷重叠严格审计"
     }
   }
   ```

4. **Merge dual editions & rebuild dashboard bundle**
   ```powershell
   .\tools\.venv\Scripts\python.exe tools/multisport_analyzer.py merge-ai `
     --report tools/coach_reports/report_<SESSION_ID>.json `
     --ai     <scratch_ai_json>
   ```

5. **Deliver concise dual-perspective summary**
   Summarize deterministic KPIs (`activity_subtype`, `duration`, `distance`, `avg/max HR`, `Z1-Z2 %`, `calories`, `kcal/min`, `hr_drift_pct`) + both **常规版** and **严肃版**核心结论，提示在 `.\tools\dev.ps1 coach` 或私有云端看板的 **`🏅 其他`** 标签查看。
