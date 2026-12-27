# PF550_Z Agent Guidelines

This file defines mandatory project-level rules for AI coding agents working in `c:\Users\linha\Codex\PF550_Z`.

---

## 1. Documentation Sync Rule (Mandatory)

- **Whenever requirements, firmware behavior, build/flash workflows, CLI flags, USB shell (`pf`) commands, board profiles, log/export paths, or Web App operations are added or changed, you MUST update [USER_MANUAL.md](USER_MANUAL.md) in the same task/commit.**
- Keep [README.md](README.md) and [tools/README.md](tools/README.md) consistent whenever top-level entry points or `tools/dev.ps1` commands change.
- Never leave `USER_MANUAL.md` with outdated commands, removed flags, or stale partition/profile descriptions.

---

## 2. Firmware & Hardware Safety Invariants

- **S340 Flash Base Address**: Never modify the application start address `0x00031000` (SoftDevice S340 6.1.1) or UF2 Bootloader region `0x000F4000` in `boards/nicekeyboards/nice_nano_v2/nice_nano_v2.dts`. Always run UF2 verification (`.\tools\dev.ps1 verify` or via `build`) after building firmware.
- **Secrets Protection**: Never print, log, or commit `src/ant_key_local.h`, `tools/.secrets.local.json`, or `tools/.garth_tokens/`.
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

## 4. Rowing Analysis & Coach Dashboard Workflow

- Raw PC exports are archived by the user in `G:\我的云端硬盘\中转\划船机\`, and offline board pulls are stored in `logs/pulled/`.
- Follow the workspace skill `.agents/skills/rowing-coach-analysis/SKILL.md`: always compute deterministic metrics via `tools/rowing_analyzer.py` (never hand-calculate splits or curve stats), merge the structured `ai_coach` JSON, and rebuild `tools/coach_reports/reports_index.json` + `tools/coach_reports/reports_bundle.js`.
