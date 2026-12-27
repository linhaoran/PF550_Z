# PF550_Z Agent Guidelines

This file defines mandatory project-level rules for AI coding agents working in `c:\Users\linha\Codex\PF550_Z`.

---

## 1. Documentation Sync Rule (Mandatory)

- **Whenever requirements, firmware behavior, build/flash workflows, CLI flags, USB shell (`pf`) commands, board profiles, log/export paths, GitHub Pages / cloud sync workflows, or Web App operations are added or changed, you MUST update [USER_MANUAL.md](USER_MANUAL.md) in the same task/commit.**
- Keep [README.md](README.md) and [tools/README.md](tools/README.md) consistent whenever top-level entry points, Web App URLs, or `tools/dev.ps1` commands change.
- Never leave `USER_MANUAL.md` with outdated commands, test counts, removed flags, or stale partition/profile descriptions.

---

## 2. Firmware & Hardware Safety Invariants

- **S340 Flash Base Address**: Never modify the application start address `0x00031000` (SoftDevice S340 6.1.1) or UF2 Bootloader region `0x000F4000` in `boards/nicekeyboards/nice_nano_v2/nice_nano_v2.dts`. Always run UF2 verification (`.\tools\dev.ps1 verify` or via `build`) after building firmware.
- **Secrets Protection**: Never print, log, or commit `src/ant_key_local.h`, `tools/.secrets.local.json`, `tools/.garth_tokens/`, or personal `logs/wellness_*.json` files.
- **Force Curve Smoothing**: Keep the existing 1-pass `[1,2,1]/4` smoothing (`PM5_SMOOTH_FORCE_CURVE = 1` in `src/pm5_service.c`) untouched unless explicitly requested by the user.
- **Zero Flash Erase While Rowing**: Internal Flash erases/writes in `src/flight_log.c` must ONLY run asynchronously after workout stop/sleep on the lowest-priority workqueue (`flight_log_wq`) with `CONFIG_SOC_FLASH_NRF_PARTIAL_ERASE=y` — never during active rowing frames.

---

## 3. Dual-Board & Dual-Profile Build Discipline

- **Dual Boards** (`boards/boards.json`):
  - `DEV` board (`0B7464E802311687`): for `dev` branch builds and testing.
  - `PROD` board: daily rower board; never push/merge to `main` or flash `PROD` unless explicitly requested by the user.
- **Dual Log Profiles** (`Kconfig` `PF550_LOG_PROFILE`):
  - `DEBUG` (`boards/log_debug.conf`): 80 KB 5s snapshots + 48 KB fault vault + `INF` logs.
  - `COACH` (`boards/log_coach.conf`): 128 KB unified 64B/stroke (v2 2nd-order 4-bit DPCM2 up to 78-pt force curve, v1 40-pt read-compat) blackbox + light debug (`WRN/ERR`).
  - Whenever modifying `src/flight_log.c` or `src/main.c`, verify BOTH `-LogProfile coach` and `-LogProfile debug` compile cleanly with zero warnings, and run `.\tools\dev.ps1 test-unit`.
- **Windows GBK Locale Safety**: Keep `PYTHONUTF8=1` and `PYTHONIOENCODING=utf-8` set in `tools/dev.ps1` `Invoke-Build` so Zephyr's `list_boards.py` never fails on Chinese Windows terminals.

---

## 4. Web App (`PF550_Z Studio`), GitHub Pages & Cache-Busting

- **Static GitHub Pages Deployment** (`.github/workflows/pages.yml`):
  - Triggers on `main` pushes (and manual `workflow_dispatch`) only — never add `dev` back into `on.push.branches`, as the `github-pages` environment rejects non-`main` deployments.
  - Stages ONLY pure static frontend files (`tools/pf550_studio.html` as `index.html` + `pf550_studio.html`, plus `tools/studio/*.js`) and explicitly excludes `tools/coach_reports/` and firmware sources.
  - Live HTTPS URLs: `https://linhaoran.github.io/PF550_Z/#device` (mobile Android Chrome / iOS Bluefy Web Bluetooth pull) and `https://linhaoran.github.io/PF550_Z/#lab`.
- **Script Cache-Busting**: Whenever editing `tools/studio/*.js`, bump the `?v=...` query parameter on the `<script>` tags in `tools/pf550_studio.html` so browsers immediately load the updated JS without needing `Ctrl+Shift+R`.

---

## 5. Rowing Analysis, Dual-Edition Coach & Wellness Context Workflow

- Raw exports are archived in `G:\我的云端硬盘\中转\划船机\` (or `logs/pulled/` for local board pulls).
- Multi-source training & recovery context (Intervals.icu `CTL/ATL/TSB` + Garmin official Personal API `Body Battery` / sleep stages / HRV / RHR / NEAT steps) lives in `G:\我的云端硬盘\中转\划船机\wellness\` (24/7 cloud-updated via `tools/gas_wellness_sync.gs`) or local `logs/wellness_context.json` + `logs/wellness_baseline.json` (via `.\tools\dev.ps1 wellness` / `wellness-init`). Always read whichever copy is fresher when analyzing workouts.
- Follow the workspace skill `.agents/skills/rowing-coach-analysis/SKILL.md`:
  - Always compute deterministic metrics via `tools/rowing_analyzer.py` (never hand-calculate splits or curve stats);
  - Always synthesize **dual-edition** reports (`ai_coach_editions.standard` + `ai_coach_editions.strict`) and merge via `tools/rowing_analyzer.py merge-ai`, rebuilding `tools/coach_reports/reports_index.json` + `tools/coach_reports/reports_bundle.js`.
