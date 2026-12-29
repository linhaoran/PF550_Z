#!/usr/bin/env python3
"""Read-only full-stack health check for PF550_Z (never prints secret values).

Checks: git, toolchain, uf2, venv, secrets (presence/keys only), drive, clasp.
"""
from __future__ import annotations

import argparse
import importlib.util
import json
import struct
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

TOOLS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TOOLS_DIR.parent
DEFAULT_DRIVE_ROOT = Path(r"G:\我的云端硬盘\中转\划船机")
DEFAULT_NCS_DIR = Path(r"C:\ncs\v2.9.3")
DEFAULT_NRFUTIL = Path(r"C:\ncs\bin\nrfutil.exe")

UF2_MAGIC_START0 = 0x0A324655
UF2_MAGIC_START1 = 0x9E5D5157
UF2_MAGIC_END = 0x0AB16F30
UF2_FLAG_FAMILY_ID = 0x00002000
EXPECTED_FAMILY_ID = 0xADA52840
EXPECTED_BASE_ADDR = 0x00031000
MAX_SLOT_BYTES = 624 * 1024


def _add(results: list[dict[str, str]], category: str, name: str, status: str, detail: str) -> None:
    results.append({"category": category, "name": name, "status": status, "detail": detail})


def _parse_iso_age_hours(ts: str) -> float | None:
    if not ts:
        return None
    try:
        dt = datetime.fromisoformat(str(ts).replace("Z", "+00:00"))
        if dt.tzinfo is None:
            dt = dt.astimezone()
        return max(0.0, (datetime.now(timezone.utc) - dt.astimezone(timezone.utc)).total_seconds() / 3600.0)
    except Exception:
        return None


def _check_git(results: list[dict[str, str]]) -> None:
    try:
        br = subprocess.check_output(
            ["git", "rev-parse", "--abbrev-ref", "HEAD"], cwd=REPO_ROOT, text=True, stderr=subprocess.DEVNULL
        ).strip()
        sha = subprocess.check_output(
            ["git", "rev-parse", "--short", "HEAD"], cwd=REPO_ROOT, text=True, stderr=subprocess.DEVNULL
        ).strip()
        st = subprocess.check_output(
            ["git", "status", "--porcelain"], cwd=REPO_ROOT, text=True, stderr=subprocess.DEVNULL
        )
        dirty = len([ln for ln in st.splitlines() if ln.strip()])
        _add(results, "git", "repository", "OK", f"branch={br} head={sha} dirty_files={dirty}")
    except Exception as exc:
        _add(results, "git", "repository", "WARN", f"git check failed: {exc}")


def _check_toolchain(results: list[dict[str, str]]) -> None:
    _add(
        results,
        "toolchain",
        "ncs_v2.9.3",
        "OK" if DEFAULT_NCS_DIR.is_dir() else "WARN",
        str(DEFAULT_NCS_DIR) if DEFAULT_NCS_DIR.is_dir() else f"missing: {DEFAULT_NCS_DIR}",
    )
    _add(
        results,
        "toolchain",
        "nrfutil",
        "OK" if DEFAULT_NRFUTIL.is_file() else "WARN",
        str(DEFAULT_NRFUTIL) if DEFAULT_NRFUTIL.is_file() else f"missing: {DEFAULT_NRFUTIL}",
    )
    # Existence check ONLY — never read or print ant_key_local.h contents!
    ant_key = REPO_ROOT / "src" / "ant_key_local.h"
    _add(
        results,
        "toolchain",
        "ant_key_local.h",
        "OK" if ant_key.is_file() else "WARN",
        "present (contents not read)" if ant_key.is_file() else "missing (ANT+ build needs local key)",
    )
    reg_file = REPO_ROOT / "boards" / "boards.json"
    if reg_file.is_file():
        try:
            reg = json.loads(reg_file.read_text(encoding="utf-8-sig"))
            boards = reg.get("boards") if isinstance(reg, dict) else None
            if isinstance(boards, dict):
                roles = [f"{k}={'set' if (isinstance(v, dict) and v.get('serial')) else 'unset'}" for k, v in boards.items()]
                _add(results, "toolchain", "boards.json", "OK", ", ".join(roles) or "loaded")
            else:
                _add(results, "toolchain", "boards.json", "OK", "present")
        except Exception as exc:
            _add(results, "toolchain", "boards.json", "WARN", f"parse error: {exc}")
    else:
        _add(results, "toolchain", "boards.json", "WARN", "missing boards/boards.json")


def _validate_uf2_file(path: Path) -> tuple[str, str]:
    if not path.is_file():
        return "WARN", "not built yet"
    data = path.read_bytes()
    if len(data) == 0 or (len(data) % 512) != 0:
        return "FAIL", f"invalid UF2 file size: {len(data)} B"
    min_addr = None
    max_end = 0
    blocks = len(data) // 512
    for i in range(blocks):
        blk = data[i * 512 : (i + 1) * 512]
        m0, m1, flags, addr, pay_len, _bno, _nb, fam = struct.unpack_from("<8I", blk, 0)
        mend = struct.unpack_from("<I", blk, 508)[0]
        if m0 != UF2_MAGIC_START0 or m1 != UF2_MAGIC_START1 or mend != UF2_MAGIC_END:
            return "FAIL", f"bad UF2 magic at block {i}"
        if (flags & UF2_FLAG_FAMILY_ID) and fam != EXPECTED_FAMILY_ID:
            return "FAIL", f"wrong familyId=0x{fam:08X} (expected 0x{EXPECTED_FAMILY_ID:08X})"
        if min_addr is None or addr < min_addr:
            min_addr = addr
        if addr + pay_len > max_end:
            max_end = addr + pay_len
    if min_addr != EXPECTED_BASE_ADDR:
        return "FAIL", f"wrong base=0x{(min_addr or 0):08X} (expected 0x{EXPECTED_BASE_ADDR:08X})"
    span = max_end - min_addr
    if span > MAX_SLOT_BYTES:
        return "FAIL", f"payload exceeds 624KB slot ({span} B)"
    mtime = datetime.fromtimestamp(path.stat().st_mtime).strftime("%Y-%m-%d %H:%M")
    return "OK", f"base=0x{min_addr:08X} payload={span:,}B ({span / MAX_SLOT_BYTES * 100:.1f}%) built={mtime}"


def _check_uf2(results: list[dict[str, str]]) -> None:
    for label, rel in (
        ("active_uf2", "build/zephyr/zephyr.uf2"),
        ("coach_uf2", "build_coach/zephyr/zephyr.uf2"),
        ("debug_uf2", "build_debug/zephyr/zephyr.uf2"),
    ):
        st, det = _validate_uf2_file(REPO_ROOT / rel)
        _add(results, "uf2", label, st, det)


def _check_venv(results: list[dict[str, str]]) -> None:
    venv_py = TOOLS_DIR / ".venv" / "Scripts" / "python.exe"
    if not venv_py.is_file():
        _add(results, "venv", "python_venv", "FAIL", f"missing {venv_py}")
        return
    missing = [mod for mod in ("serial", "bleak", "pytest") if importlib.util.find_spec(mod) is None]
    if missing:
        _add(results, "venv", "python_venv", "WARN", f"present but missing modules in current interpreter: {', '.join(missing)}")
    else:
        _add(results, "venv", "python_venv", "OK", f"{sys.version.split()[0]} (serial, bleak, pytest ok)")


def _check_secrets(results: list[dict[str, str]]) -> None:
    # NEVER print or include any secret value — top-level provider key names only!
    sec_path = TOOLS_DIR / ".secrets.local.json"
    if not sec_path.is_file():
        _add(results, "secrets", ".secrets.local.json", "WARN", "missing (optional for wellness/multisport API)")
        return
    try:
        raw = json.loads(sec_path.read_text(encoding="utf-8-sig"))
        providers = []
        if isinstance(raw, dict):
            for k in ("intervals", "garmin"):
                blk = raw.get(k)
                if isinstance(blk, dict) and blk.get("api_key"):
                    providers.append(f"{k}=configured")
                elif k in raw:
                    providers.append(f"{k}=present_no_key")
        _add(results, "secrets", ".secrets.local.json", "OK", ", ".join(providers) if providers else "present")
    except Exception as exc:
        _add(results, "secrets", ".secrets.local.json", "WARN", f"parse error: {exc}")


def _check_drive(results: list[dict[str, str]], drive_root: Path) -> None:
    local_reports_dir = TOOLS_DIR / "coach_reports"
    local_count = len(list(local_reports_dir.glob("report_*.json"))) if local_reports_dir.is_dir() else 0

    # Local reports_index.json & reports_bundle.js consistency check
    idx_file = local_reports_dir / "reports_index.json"
    bundle_file = local_reports_dir / "reports_bundle.js"
    if idx_file.is_file() and bundle_file.is_file():
        try:
            idx_obj = json.loads(idx_file.read_text(encoding="utf-8-sig"))
            idx_cnt = int(idx_obj.get("count") or 0) if isinstance(idx_obj, dict) else -1
            if idx_cnt == local_count:
                _add(results, "drive", "reports_index", "OK", f"index={idx_cnt} bundle=present")
            else:
                _add(results, "drive", "reports_index", "WARN", f"index={idx_cnt} vs disk={local_count} (run sync-coach)")
        except Exception as exc:
            _add(results, "drive", "reports_index", "WARN", f"parse error: {exc}")
    else:
        _add(results, "drive", "reports_index", "WARN", "missing reports_index.json or reports_bundle.js (run sync-coach)")

    if not drive_root.is_dir():
        _add(results, "drive", "mount", "WARN", f"not mounted: {drive_root} (local reports={local_count})")
        return

    _add(results, "drive", "mount", "OK", str(drive_root))

    # Wellness freshness
    for fname, ts_key in (("wellness_context.json", "synced_at"), ("wellness_baseline.json", "generated_at")):
        wf = drive_root / "wellness" / fname
        if not wf.is_file():
            wf = REPO_ROOT / "logs" / fname
        if not wf.is_file():
            _add(results, "drive", fname, "WARN", "missing")
            continue
        try:
            obj = json.loads(wf.read_text(encoding="utf-8-sig"))
            age_h = _parse_iso_age_hours(str(obj.get(ts_key) or ""))
            if age_h is None:
                _add(results, "drive", fname, "OK", f"present ({wf.parent.name})")
            elif fname == "wellness_context.json" and age_h > 48.0:
                _add(results, "drive", fname, "WARN", f"stale: {age_h:.1f}h old ({wf.parent.name})")
            else:
                _add(results, "drive", fname, "OK", f"{age_h:.1f}h old ({wf.parent.name})")
        except Exception as exc:
            _add(results, "drive", fname, "WARN", f"parse error: {exc}")

    # Report count drift
    drv_reports_dir = drive_root / "coach_reports"
    drv_count = len(list(drv_reports_dir.glob("report_*.json"))) if drv_reports_dir.is_dir() else 0
    if local_count != drv_count:
        _add(results, "drive", "coach_reports_sync", "WARN", f"local={local_count} vs drive={drv_count} (run sync-coach)")
    else:
        _add(results, "drive", "coach_reports_sync", "OK", f"in sync ({local_count} reports)")

    # agy_queue pending count
    qf = drive_root / "agy_queue.json"
    if qf.is_file():
        try:
            q = json.loads(qf.read_text(encoding="utf-8-sig"))
            items = q.get("items") if isinstance(q, dict) else []
            pending = sum(1 for x in items if isinstance(x, dict) and x.get("status") == "pending")
            _add(results, "drive", "agy_queue.json", "WARN" if pending > 0 else "OK", f"pending={pending} total={len(items)}")
        except Exception as exc:
            _add(results, "drive", "agy_queue.json", "WARN", f"parse error: {exc}")
    else:
        _add(results, "drive", "agy_queue.json", "OK", "empty (no queue file)")


def _check_clasp(results: list[dict[str, str]]) -> None:
    cfg_path = TOOLS_DIR / ".clasp" / "config.json"
    if not cfg_path.is_file():
        _add(results, "clasp", "config.json", "WARN", "missing tools/.clasp/config.json")
        return
    try:
        cfg = json.loads(cfg_path.read_text(encoding="utf-8-sig"))
        parts = []
        if isinstance(cfg, dict):
            targets = cfg.get("targets") if isinstance(cfg.get("targets"), dict) else cfg
            for name in ("coach", "upload"):
                t = targets.get(name)
                if isinstance(t, dict):
                    has_s = bool(t.get("scriptId"))
                    has_d = bool(t.get("deploymentId"))
                    parts.append(f"{name}=script:{'ok' if has_s else 'no'}/deploy:{'ok' if has_d else 'no'}")
        auth_ok = (Path.home() / ".clasprc.json").is_file()
        _add(
            results,
            "clasp",
            "bindings",
            "OK" if auth_ok else "WARN",
            f"auth={'ok' if auth_ok else 'missing'}; " + (", ".join(parts) if parts else "loaded"),
        )
    except Exception as exc:
        _add(results, "clasp", "bindings", "WARN", f"parse error: {exc}")


def run_checks(drive_root: Path) -> list[dict[str, str]]:
    results: list[dict[str, str]] = []
    _check_git(results)
    _check_toolchain(results)
    _check_uf2(results)
    _check_venv(results)
    _check_secrets(results)
    _check_drive(results, drive_root)
    _check_clasp(results)
    return results


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="PF550_Z read-only full-stack health check")
    ap.add_argument("--json", action="store_true", help="Output structured JSON")
    ap.add_argument("--strict", action="store_true", help="Exit 2 if any WARN is reported")
    ap.add_argument("--drive-root", default=str(DEFAULT_DRIVE_ROOT), help="Google Drive folder path")
    args = ap.parse_args(argv)

    results = run_checks(Path(args.drive_root))
    summary = {
        "ok": sum(1 for r in results if r["status"] == "OK"),
        "warn": sum(1 for r in results if r["status"] == "WARN"),
        "fail": sum(1 for r in results if r["status"] == "FAIL"),
    }

    if args.json:
        print(json.dumps({"summary": summary, "checks": results}, ensure_ascii=False, indent=2))
    else:
        print(f"PF550_Z Doctor — OK={summary['ok']}  WARN={summary['warn']}  FAIL={summary['fail']}")
        for r in results:
            tag = f"[{r['status']:<4}]"
            print(f"  {tag} {r['category']:<10} {r['name']:<22} {r['detail']}")

    if summary["fail"] > 0:
        return 1
    if args.strict and summary["warn"] > 0:
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
