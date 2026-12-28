---
name: endurance-overall-coach
description: >-
  Holistic multi-sport endurance & recovery head coach integrating Rowing, Cycling,
  Running, Swimming, Strength, and daily NEAT/recovery telemetry (Intervals.icu
  CTL/ATL/TSB + Garmin HRV, RHR, sleep stages, Body Battery, steps) via
  tools/multisport_analyzer.py extract-overall. Synthesizes dual-edition weekly,
  bi-weekly, or monthly head-coach reviews (standard + strict) with next-week
  multi-sport scheduling, overtraining guardrails, and fat-loss/performance
  recommendations, and updates PF550_Z Studio (#coach -> 🧭 综合复盘). Use whenever
  the user asks for an overall review, weekly/monthly training summary, cross-sport
  analysis, fatigue/recovery check, or next-week training plan across multiple sports.
---

# Holistic Multi-Sport Endurance Head Coach Workflow (Dual-Edition: Standard + Strict)

## Purpose & Role
While the five specialist skills (`rowing-coach-analysis`, `cycling-coach-analysis`, `running-coach-analysis`, `swimming-coach-analysis`, `other-sport-coach-analysis`) audit single-session biomechanics and pacing, **this Head Coach skill synthesizes the entire athlete picture** across all sports + physiological recovery:
- Cross-sport training volume & load distribution (划船 / 骑行 / 跑步 / 游泳 / 力量 / 步行)
- Fitness-Fatigue balance (`CTL`, `ATL`, `TSB`, `ramp_rate`, 14d/30d CTL delta)
- Autonomic recovery vs personal 90d/365d baselines (`RHR`, `HRV`, sleep duration & Deep/REM ratio, Garmin `Body Battery`, NEAT steps)
- Intensity polarization audit (80/20 low-intensity aerobic base vs Z3 grey-zone trap)
- Cross-sport muscular interference & injury prevention (e.g., Rowing + Swimming upper-back/lat overlap; Running impact + Cycling/Rowing quad load)
- Actionable **next 7-day multi-sport schedule** tailored to both aerobic performance and sustainable fat-loss/body composition

## Data Sources & CLI
- **Wellness & Activity Archive**: Automatically picks whichever is fresher between `G:\我的云端硬盘\中转\划船机\wellness\` (cloud Apps Script) and `logs/` (`wellness_context.json`, `wellness_history.json`, `wellness_baseline.json`). If stale and credentials exist, refresh with `.\tools\dev.ps1 wellness` first.
- **Recent Specialist Reports**: Also inspect `tools/coach_reports/reports_index.json` to link recent single-session technical findings (e.g. rowing dip rate, cycling VI/decoupling, running GCT/fade, swimming SWOLF) into the macro assessment!
- **NEVER print or read raw keys** from `tools/.secrets.local.json`.

## Step-by-Step Procedure

1. **Refresh & extract deterministic holistic metrics (NEVER hand-calculate totals/TSB/shares)**
   Determine the requested window (`--days 7` for weekly, `--days 14` default for bi-weekly, `--days 30` for monthly).
   Run:
   ```powershell
   .\tools\.venv\Scripts\python.exe tools/multisport_analyzer.py extract-overall `
     --days 14 `
     --out tools/coach_reports/report_<SESSION_ID>.json
   ```
   (Omit `--out` to auto-save as `tools/coach_reports/report_<YYYYMMDD>_ALL_<N>D.json`.)
   Inspect the generated report's `summary`, `sport_metrics`, `splits` (per-sport breakdown), `time_series` (daily CTL/ATL/TSB/HRV/load), and `scores_baseline`, plus `tools/coach_reports/reports_index.json` and `wellness_baseline.json` (30d/90d/365d baselines + monthly rollups).

2. **Author BOTH report editions (`standard` + `strict`) in `<scratch>/ai_coach.json`**
   - **`standard`（常规总教练版 · `AGY Head Coach`）**：从大局视角肯定跨项坚持、体能构建（CTL 变化）与各项目协同亮点，指出恢复短板或强度结构失衡处，给出**清晰可执行、错峰防冲突的下周 7 天跨项排课与减脂/恢复建议**。
   - **`strict`（严肃总教练版 · `AGY Head Coach (Strict)`）**：按竞技铁三/全项耐力总教练硬标准零客套审计：
     - **负荷与恢复负债**：严查 `TSB < -15`、CTL 爬坡过快（`ramp_rate > 5–7/wk`）、夜间 HRV 持续低于 90d 基线、睡眠不足 `<7h` 或深睡/REM 偏低、`Body Battery` 充不满（`<70`）；
     - **80/20 极化纪律**：严查 Z3 灰区占比过高（"慢不下来、快不上去"导致疲劳高但有氧增益低）；
     - **跨项冲突审计**：排查连续高负荷腿部堆叠（划船+骑行+跑步连轴转）或背阔肌/肩部过载（大重量划船+长游无间隔）；
     - **NEAT 与减脂节律**：结合日均步数审查日常热量消耗是否因训练过劳产生补偿性久坐下降；
     - **硬性红线与替代方案**：必须在 `next_session_drills` 给出明确的下周**分日错峰排课框架**（含主动恢复日：Zone 1–2 快走/爬坡走/轻阻单车/轻松技术游 + 明确停训触发红线：如 RHR 较基线 +5bpm 或 HRV 连跌 3 天）。

   Required dual-edition schema:
   ```json
   {
     "standard": {
       "engine": "AGY Head Coach",
       "headline": "周期全景一句话总结（<=28字）",
       "executive_summary": "3~4句总评，串联四项训练量、CTL/ATL/TSB 趋势、HRV/睡眠/Body Battery 与跨项表现",
       "scores": { "overall": 86, "load_balance": 85, "recovery": 84, "polarization": 86, "consistency": 89 },
       "strengths": ["跨项亮点1（带具体时长/负荷/CTL或个人基线对比数据）", "亮点2", "亮点3"],
       "focus_areas": ["核心失衡/短板1（带具体项目占比/TSB/HRV/睡眠/灰区%数据）", "短板2"],
       "next_session_drills": ["下周跨项排课建议1（明确项目错峰与强度区间）", "恢复/减脂节律处方2", "专项衔接重点3"],
       "pacing_analysis": "2~3句周期负荷节奏（CTL/ATL/TSB 走势、单周峰值与项目结构分布解读）",
       "biomechanics_analysis": "2~3句生理恢复质量（HRV/RHR 对比90天基线、深睡/REM、Body Battery、NEAT 步数及跨项肌群干扰诊断）"
     },
     "strict": {
       "engine": "AGY Head Coach (Strict)",
       "headline": "严肃总教练直击周期硬伤的一句话总结（<=28字）",
       "executive_summary": "3~4句零客套硬核诊断（直指过训风险、灰区陷阱、睡眠债或跨项肌群冲突）",
       "scores": { "overall": 73, "load_balance": 70, "recovery": 68, "polarization": 74, "consistency": 80 },
       "strengths": ["客观过硬的训练底子1", "底子2"],
       "focus_areas": ["硬伤1（带精确 TSB/HRV 差值/睡眠时长/灰区%/NEAT 步数）", "硬伤2", "硬伤3"],
       "next_session_drills": ["下周硬性减载/错峰排课红线1", "主动恢复与减脂替代方案2", "强制纯休息触发红线3"],
       "pacing_analysis": "2~3句周期负荷分配、极化纪律与过训风险硬核审计",
       "biomechanics_analysis": "2~3句自主神经恢复负债与跨项伤病风险严格审计"
     }
   }
   ```

3. **Merge dual editions & rebuild dashboard bundle**
   ```powershell
   .\tools\.venv\Scripts\python.exe tools/multisport_analyzer.py merge-ai `
     --report tools/coach_reports/report_<SESSION_ID>.json `
     --ai     <scratch_ai_json>
   .\tools\dev.ps1 sync-coach
   ```

4. **Deliver concise dual-perspective summary**
   Present a compact period summary table (sport mix + `CTL/ATL/TSB` + recovery vs 90d baseline) + both **常规总教练** and **严肃总教练** verdicts + concrete next-week multi-sport schedule, with clickable links and reminder to view under `.\tools\dev.ps1 coach` (`🧭 综合复盘` tab).
