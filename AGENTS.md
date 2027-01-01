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
- **Secrets Protection**: Never print, log, or commit `src/ant_key_local.h`, `tools/.secrets.local.json`, `tools/.garth_tokens/`, `tools/.clasp/`, `.clasp.json`, `.clasprc.json`, or personal `logs/wellness_*.json` files.
- **Force Curve Smoothing**: Keep the existing 1-pass `[1,2,1]/4` smoothing (`PM5_SMOOTH_FORCE_CURVE = 1` in `src/pm5_service.c`) untouched unless explicitly requested by the user.
- **Zero Flash Erase While Rowing**: Internal Flash erases/writes in `src/flight_log.c` must ONLY run asynchronously after workout stop/sleep on the lowest-priority workqueue (`flight_log_wq`) with `CONFIG_SOC_FLASH_NRF_PARTIAL_ERASE=y` — never during active rowing frames.
- **Hardware Factory Reset & Boot-Loop Guard**: Keep `P0.17` (`GND + 017` adjacent pads on nice!nano v2, hot-short `>= 1s` during runtime or `250ms` hold at boot) and `NRF_POWER->GPREGRET2` (index `1`, auto-rollback after 3 early resets within 15s) dedicated to resetting persisted A-zone `CFG*` records while preserving B-zone workout logs. Never repurpose `GPREGRET` (index `0`, reserved for Adafruit UF2 magic `0x57`).

---

## 3. Dual-Board & Dual-Profile Build Discipline

- **Dual Boards** (`boards/boards.json`):
  - `DEV` board (`0B7464E802311687`, **蓝板**) and `PROD` board (`38F0CD6FE343760E`, **红板**) alternate in daily use with no special hardware difference.
  - Keep `main` push/merge and `PROD` (`红板`) flash guards in place unless explicitly requested by the user.
- **Dual Log Profiles** (`Kconfig` `PF550_LOG_PROFILE`):
  - `DEBUG` (`boards/log_debug.conf`): 80 KB 5s snapshots + 48 KB fault vault + `INF` logs.
  - `COACH` (`boards/log_coach.conf`): 128 KB unified 64B/stroke (v2 2nd-order 4-bit DPCM2 up to 78-pt force curve, v1 40-pt read-compat) blackbox + light debug (`WRN/ERR`).
  - **Default Flash Profile (Mandatory)**: Always default to **`COACH`** (`-LogProfile coach`) whenever building for flashing or flashing a board, unless the user explicitly asks for `DEBUG`.
  - Whenever modifying `src/flight_log.c` or `src/main.c`, verify BOTH `-LogProfile coach` and `-LogProfile debug` compile cleanly with zero warnings (build `coach` last so active `build\zephyr\zephyr.uf2` stays `COACH`), and run `.\tools\dev.ps1 test-unit`.
- **Windows GBK Locale Safety**: Keep `PYTHONUTF8=1` and `PYTHONIOENCODING=utf-8` set in `tools/dev.ps1` `Invoke-Build` so Zephyr's `list_boards.py` never fails on Chinese Windows terminals.

---

## 4. Web App (`PF550_Z Studio`), GitHub Pages (`PF550_Z Sync`) & Google Drive Private Coach

- **Static GitHub Pages Deployment** (`.github/workflows/pages.yml`):
  - Triggers on `main` pushes (and manual `workflow_dispatch`) only — never add `dev` back into `on.push.branches`, as the `github-pages` environment rejects non-`main` deployments.
  - Stages ONLY the standalone minimal nRF52840 Web Bluetooth log downloader (`tools/pf550_sync.html` as `index.html` + `pf550_sync.html`) and explicitly excludes `tools/coach_reports/`, `tools/pf550_studio.html`, and firmware sources.
  - Live HTTPS URL: `https://linhaoran.github.io/PF550_Z/` (mobile Android Chrome / iOS Bluefy Web Bluetooth pull + single-stroke curve sanity check + 2-tab ops drawer for runtime config, upstream/downstream signal settings & wildcard `SCAN` + optional 1-click upload via write-only `tools/gas_log_upload.gs`).
- **Private Online AI Coach (Google Drive + Apps Script)**:
  - Lives in `tools/gas_wellness_sync.gs` + `tools/gas_coach_ui.html` (deployed strictly as `Execute as: Me / Who has access: Only myself`) reading `中转/划船机/coach_reports/` and `wellness/`.
  - Sync local `tools/coach_reports/` to Google Drive with `.\tools\dev.ps1 sync-coach`.
  - **GAS CLI Deployment (`clasp`)**: Whenever updating `tools/gas_wellness_sync.gs`, `tools/gas_coach_ui.html`, or `tools/gas_log_upload.gs`, push and update deployments in-place via the `clasp` wrapper — never ask the user to manually copy-paste in the Apps Script web editor:
    - `.\tools\dev.ps1 gas -GasAction deploy -GasTarget coach` (pushes + updates `coach` Web App URL in-place)
    - `.\tools\dev.ps1 gas -GasAction deploy -GasTarget upload` (pushes + updates write-only `upload` bridge in-place)
    - Use `-GasAction push` for code-only updates, or `-GasAction status` / `deployments` to inspect bindings.
- **PC Local Studio (`tools/pf550_studio.html`) Script Cache-Busting**: Whenever editing `tools/studio/*.js`, bump the `?v=...` query parameter on the `<script>` tags in `tools/pf550_studio.html` so browsers immediately load the updated JS without needing `Ctrl+Shift+R`.

---

## 5. Multi-Sport Endurance Coach, Dual-Edition Reviews & Wellness Context Workflow

- Raw rowing exports are archived in `G:\我的云端硬盘\中转\划船机\` (or `logs/pulled/` for local board pulls); Cycling, Running, and Swimming pull directly from Intervals.icu + Garmin Personal API (or local `.fit` files) via `tools/multisport_analyzer.py`.
- Multi-source training & recovery context (Intervals.icu `CTL/ATL/TSB` + Garmin official Personal API `Body Battery` / sleep stages / HRV / RHR / NEAT steps) lives in `G:\我的云端硬盘\中转\划船机\wellness\` (24/7 cloud-updated via `tools/gas_wellness_sync.gs`) or local `logs/wellness_context.json` + `logs/wellness_baseline.json` (via `.\tools\dev.ps1 wellness` / `wellness-init`). Always read whichever copy is fresher when analyzing workouts.
- Follow the workspace coach skills in `.agents/skills/`:
  - Single-sport / cross-training specialists: `rowing-coach-analysis`, `cycling-coach-analysis`, `running-coach-analysis`, `swimming-coach-analysis`, `other-sport-coach-analysis` (walking, hiking, elliptical, strength, etc.);
  - Holistic cross-sport head coach: `endurance-overall-coach`;
  - Always compute deterministic metrics via `tools/rowing_analyzer.py` (rowing) or `tools/multisport_analyzer.py` (cycling/running/swimming/other/overall) — never hand-calculate splits, NP/VI, decoupling, SWOLF, or TSB rollups;
  - Full reports (`tools/coach_reports/report_*.json`), raw exports (`pf550_*.json`), and wellness archives are retained on disk for dashboards, force-curve lab, and deep debugging. `extract` / `extract-overall` / `pull` automatically generate compact `logs/ai_brief_<SESSION_ID>.json` (~6–11 KB, ~94% smaller) via `tools/coach_brief.py`; **AI coach skills MUST read ONLY `logs/ai_brief_<SESSION_ID>.json`** (refresh on demand via `.\tools\dev.ps1 ai-brief -ReportId <SESSION_ID>`) and never open raw full reports, wellness archives, or `reports_index.json` during routine reviews;
  - Always synthesize **dual-edition** reports (`ai_coach_editions.standard` + `ai_coach_editions.strict`) and merge via `merge-ai`, rebuilding `tools/coach_reports/reports_index.json` + `tools/coach_reports/reports_bundle.js`.
- **Timestamp & Timezone Invariant (Mandatory)**:
  - Always store **timezone-aware ISO-8601** strings (`Z` or `±HH:MM`) for all absolute timestamps across firmware exports, GAS, and Python tools (`started_at`, `start_utc`, `exported_at`, `synced_at`, `generated_at`, `loaded_at`, `updated_at`).
  - Always convert and display timestamps in the **browser's local timezone** on the frontend (`gas_coach_ui.html`, `tools/studio/coach_view.js`, `tools/studio/store.js`, `pf550_sync.html`) — never hardcode `UTC+8` in display logic or slice naive strings to infer wall-clock hours/days.
  - Bare calendar dates (`YYYY-MM-DD`, e.g., `overall` report `date`) are compared directly against the browser-local calendar date without timezone shifting.
