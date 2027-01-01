#!/usr/bin/env python3
"""Local consumer & auto-reconciler for Google Drive `agy_queue.json`.

Subcommands:
  list    Show queued items, raw-file availability, and matched report review status.
  extract Run deterministic rowing extraction + compact AI brief generation for pending items.
  sync    Auto-mark pending queue items as "done" once their matched report has AI review.
  done    Manually mark a queue item as "done" (or back to "pending" with --reset).
"""
from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from datetime import datetime
from pathlib import Path
from typing import Any

TOOLS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TOOLS_DIR.parent
DEFAULT_ROOT_DIR = Path(r"G:\我的云端硬盘\中转\划船机")
DEFAULT_REPORTS_DIR = TOOLS_DIR / "coach_reports"
DEFAULT_BRIEFS_DIR = REPO_ROOT / "logs"

if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import coach_brief  # noqa: E402
import rowing_analyzer  # noqa: E402

_HW_KEY_RE = re.compile(r"(B\d+_S\d+)", re.IGNORECASE)


def _now_iso() -> str:
    return datetime.now().astimezone().isoformat(timespec="seconds")


def _load_json(path: Path) -> Any | None:
    try:
        return json.loads(path.read_text(encoding="utf-8-sig"))
    except Exception:
        return None


def _atomic_write_json(path: Path, data: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = json.dumps(data, ensure_ascii=False, indent=2) + "\n"
    fd, tmp_name = tempfile.mkstemp(prefix=".agy_queue_", suffix=".tmp", dir=str(path.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(payload)
        os.replace(tmp_name, path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def _extract_hw_key(text: str) -> str:
    m = _HW_KEY_RE.search(text or "")
    if not m:
        return ""
    parts = m.group(1).upper().split("_")
    try:
        b = int(parts[0][1:])
        s = int(parts[1][1:])
        return f"B{b:03d}_S{s:03d}"
    except Exception:
        return m.group(1).upper()


def _report_has_ai(report: dict[str, Any]) -> bool:
    editions = report.get("ai_coach_editions")
    if isinstance(editions, dict):
        for k in ("standard", "strict"):
            blk = editions.get(k)
            if isinstance(blk, dict) and blk:
                return True
    ai = report.get("ai_coach")
    if isinstance(ai, dict) and ai:
        return True
    return False


def _load_reports(reports_dir: Path) -> list[tuple[Path, dict[str, Any]]]:
    if not reports_dir.is_dir():
        return []
    out: list[tuple[Path, dict[str, Any]]] = []
    for p in sorted(reports_dir.glob("report_*.json")):
        obj = _load_json(p)
        if isinstance(obj, dict):
            out.append((p, obj))
    return out


def _match_report(
    item: dict[str, Any],
    reports: list[tuple[Path, dict[str, Any]]],
) -> tuple[Path, dict[str, Any]] | None:
    sid = str(item.get("session_id") or "").strip()
    fname = str(item.get("filename") or "").strip()
    act_id = str(item.get("activity_id") or "").strip()
    clean_act_id = re.sub(r"[^A-Za-z0-9]", "", act_id)[:14]
    hw_key = _extract_hw_key(sid) or _extract_hw_key(fname)

    # 1) Exact session_id match
    if sid:
        for p, r in reports:
            if str(r.get("session_id") or "").strip() == sid:
                return p, r

    # 2) Activity ID match (for kind == "activity" queue items)
    if act_id:
        for p, r in reports:
            sm = r.get("summary")
            if isinstance(sm, dict) and str(sm.get("activity_id") or "").strip() == act_id:
                return p, r
            rsid = str(r.get("session_id") or "")
            if clean_act_id and len(clean_act_id) >= 4 and (rsid.endswith("_" + clean_act_id) or rsid == clean_act_id):
                return p, r

    # 3) Hardware monotonic Bxxx_Sxxx token match
    if hw_key:
        for p, r in reports:
            rsid = str(r.get("session_id") or "")
            if _extract_hw_key(rsid) == hw_key or _extract_hw_key(p.name) == hw_key:
                return p, r
            sf = r.get("source_files")
            if isinstance(sf, dict) and _extract_hw_key(str(sf.get("json") or "")) == hw_key:
                return p, r

    # 4) Exact source filename match
    if fname:
        for p, r in reports:
            sf = r.get("source_files")
            if isinstance(sf, dict) and str(sf.get("json") or "").strip() == fname:
                return p, r

    return None


def _resolve_raw_file(root_dir: Path, fname: str) -> Path | None:
    if not fname:
        return None
    cand = root_dir / fname
    if cand.is_file():
        return cand
    local_fb = REPO_ROOT / "logs" / "pulled" / fname
    if local_fb.is_file():
        return local_fb
    return None


def _load_queue(queue_path: Path) -> tuple[dict[str, Any], list[dict[str, Any]]] | None:
    if not queue_path.is_file():
        return None
    data = _load_json(queue_path)
    if not isinstance(data, dict):
        return {"updated_at": _now_iso(), "items": []}, []
    raw_items = data.get("items")
    items = [x for x in raw_items if isinstance(x, dict)] if isinstance(raw_items, list) else []
    data["items"] = items
    return data, items


def _report_status_label(matched: tuple[Path, dict[str, Any]] | None) -> str:
    if matched is None:
        return "no_report"
    return "reviewed" if _report_has_ai(matched[1]) else "quant_only"


def _copy_text_to_clipboard(text: str) -> None:
    if sys.platform == "win32":
        with tempfile.NamedTemporaryFile("w", encoding="utf-8", suffix=".txt", delete=False) as tf:
            tf.write(text)
            tmp_path = tf.name
        try:
            ps_cmd = (
                "Set-Clipboard -Value (Get-Content -LiteralPath "
                f"'{tmp_path.replace(chr(39), chr(39) * 2)}' -Raw -Encoding UTF8)"
            )
            subprocess.run(["powershell", "-NoProfile", "-Command", ps_cmd], check=True)
        finally:
            try:
                os.unlink(tmp_path)
            except OSError:
                pass
    elif sys.platform == "darwin":
        subprocess.run(["pbcopy"], input=text.encode("utf-8"), check=True)
    else:
        subprocess.run(["xclip", "-selection", "clipboard"], input=text.encode("utf-8"), check=True)


def _derive_out_report_path(raw_path: Path, reports_dir: Path) -> tuple[dict[str, Any], Path]:
    rep = rowing_analyzer.extract_session_report(raw_path, None)
    sid = str(rep["session_id"])
    return rep, reports_dir / f"report_{sid}.json"


def _write_brief(
    rep: dict[str, Any],
    reports_dir: Path,
    briefs_dir: Path,
    history_limit: int = 5,
) -> Path:
    wellness_ctx, _ = coach_brief._pick_freshest_json(
        [
            coach_brief.GDRIVE_WELLNESS_DIR / "wellness_context.json",
            coach_brief.LOGS_DIR / "wellness_context.json",
        ],
        "synced_at",
    )
    wellness_base, _ = coach_brief._pick_freshest_json(
        [
            coach_brief.GDRIVE_WELLNESS_DIR / "wellness_baseline.json",
            coach_brief.LOGS_DIR / "wellness_baseline.json",
        ],
        "generated_at",
    )
    index_data = _load_json(reports_dir / "reports_index.json")
    brief = coach_brief.build_ai_brief(
        rep,
        wellness_ctx=wellness_ctx,
        wellness_base=wellness_base,
        index_data=index_data if isinstance(index_data, dict) else None,
        history_limit=max(0, history_limit),
    )
    sid = str(rep.get("session_id") or "unknown")
    brief_path = briefs_dir / f"ai_brief_{sid}.json"
    brief_path.parent.mkdir(parents=True, exist_ok=True)
    brief_path.write_text(json.dumps(brief, ensure_ascii=False, separators=(",", ":")), encoding="utf-8")
    return brief_path


def cmd_list(args: argparse.Namespace) -> int:
    root_dir = Path(args.root_dir)
    reports_dir = Path(args.reports_dir)
    queue_path = root_dir / "agy_queue.json"

    loaded = _load_queue(queue_path)
    if loaded is None:
        if args.json:
            print(json.dumps({"queue_path": str(queue_path), "exists": False, "items": []}, ensure_ascii=False))
        else:
            print(f"[agy-queue] Empty (no {queue_path})")
        return 0

    _, items = loaded
    reports = _load_reports(reports_dir)
    rows: list[dict[str, Any]] = []
    for it in items:
        kind = str(it.get("kind") or "")
        is_overall = kind == "overall"
        is_act = kind == "activity"
        fname = str(it.get("filename") or "")
        act_id = str(it.get("activity_id") or "")
        sid = str(it.get("session_id") or "")
        raw_path = None if (is_act or is_overall) else _resolve_raw_file(root_dir, fname)
        matched = _match_report(it, reports)
        if is_overall:
            display_name = f"[overall] 近 {it.get('days') or 14} 天综合复盘 ({it.get('date') or ''})".strip()
            file_label = "all"
            item_kind = "overall"
        elif is_act:
            display_name = f"[{it.get('sport') or 'other'}] {it.get('source') or 'api'}:{act_id} {it.get('name') or ''}".strip()
            file_label = "api"
            item_kind = "activity"
        else:
            display_name = fname
            file_label = "yes" if raw_path is not None else "NO"
            item_kind = "raw_log"
        rows.append(
            {
                "kind": item_kind,
                "status": str(it.get("status") or "pending"),
                "filename": fname,
                "activity_id": act_id,
                "display_name": display_name,
                "session_id": sid or (str(matched[1].get("session_id") or "") if matched else ""),
                "file_exists": True if (is_act or is_overall) else (raw_path is not None),
                "file_label": file_label,
                "report_status": _report_status_label(matched),
                "queued_at": str(it.get("queued_at") or ""),
                "completed_at": str(it.get("completed_at") or ""),
            }
        )

    if args.json:
        print(json.dumps({"queue_path": str(queue_path), "exists": True, "items": rows}, ensure_ascii=False, indent=2))
        return 0

    if not rows:
        print(f"[agy-queue] Queue is empty: {queue_path}")
        return 0

    pending_cnt = sum(1 for r in rows if r["status"] == "pending")
    print(f"[agy-queue] {len(rows)} item(s) ({pending_cnt} pending) from {queue_path}")
    print(f"{'STATUS':<8} {'SRC':<5} {'REPORT':<10} {'QUEUED_AT':<20} {'SESSION_ID':<22} ITEM")
    for r in rows:
        print(
            f"{r['status']:<8} {r['file_label']:<5} "
            f"{r['report_status']:<10} {r['queued_at'][:19]:<20} "
            f"{(r['session_id'] or '-'):<22} {r['display_name']}"
        )
    return 0


def cmd_extract(args: argparse.Namespace) -> int:
    root_dir = Path(args.root_dir)
    reports_dir = Path(args.reports_dir)
    briefs_dir = Path(args.briefs_dir)
    queue_path = root_dir / "agy_queue.json"

    loaded = _load_queue(queue_path)
    if loaded is None:
        print(f"[agy-queue] No queue file found at {queue_path}")
        return 0

    data, items = loaded
    target_file = str(args.file or "").strip()
    target_sid = str(args.session_id or "").strip()

    targets: list[dict[str, Any]] = []
    hw_target = _extract_hw_key(target_sid)
    for it in items:
        fname = str(it.get("filename") or "").strip()
        sid = str(it.get("session_id") or "").strip()
        act_id = str(it.get("activity_id") or "").strip()
        if target_file:
            if fname == target_file or (act_id and act_id == target_file):
                targets.append(it)
        elif target_sid:
            if sid == target_sid or (act_id and act_id == target_sid) or (hw_target and _extract_hw_key(sid) == hw_target):
                targets.append(it)
        elif str(it.get("status") or "pending") == "pending":
            targets.append(it)

    if not targets:
        print("[agy-queue] No matching pending items to extract.")
        return 0

    reports_dir.mkdir(parents=True, exist_ok=True)
    briefs_dir.mkdir(parents=True, exist_ok=True)

    extracted: list[tuple[str, Path, Path]] = []
    queue_dirty = False
    errors = 0

    for it in targets:
        kind = str(it.get("kind") or "")
        is_overall = kind == "overall"
        is_act = kind == "activity"
        if is_overall:
            days = int(it.get("days") or 14)
            item_sid = str(it.get("session_id") or "").strip()
            cmd = [
                sys.executable,
                str(TOOLS_DIR / "multisport_analyzer.py"),
                "extract-overall",
                "--days", str(days),
                "--rebuild-index",
            ]
            if reports_dir.resolve() != DEFAULT_REPORTS_DIR.resolve() and item_sid:
                cmd.extend(["--out", str(reports_dir / f"report_{item_sid}.json")])
            res = subprocess.run(cmd, cwd=str(REPO_ROOT), capture_output=True, text=True, encoding="utf-8", errors="replace")
            if res.returncode != 0:
                print(f"[WRN] Overall extract failed (days={days}); run manually: .\\tools\\dev.ps1 sport-overall -Days {days}", file=sys.stderr)
                if res.stderr.strip():
                    print(f"      {res.stderr.strip().splitlines()[-1]}", file=sys.stderr)
                errors += 1
                continue
            reports_now = _load_reports(reports_dir)
            matched = _match_report(it, reports_now)
            if not matched:
                overall_reps = [(p, r) for p, r in reports_now if str(r.get("sport") or "") == "overall"]
                if overall_reps:
                    overall_reps.sort(key=lambda pr: str(pr[1].get("date") or pr[1].get("session_id") or ""), reverse=True)
                    matched = overall_reps[0]
            if matched:
                out_path, rep = matched
                sid = str(rep.get("session_id") or "")
                if sid and not it.get("session_id"):
                    it["session_id"] = sid
                    queue_dirty = True
                print(f"[OK] Extracted overall {sid} ({days}d) -> {out_path}")
                extracted.append((sid, out_path, out_path))
            else:
                print(f"[OK] multisport_analyzer extract-overall completed ({days}d)")
            continue
        if is_act:
            act_id = str(it.get("activity_id") or "").strip()
            sport = str(it.get("sport") or "auto").strip().lower()
            src_raw = str(it.get("source") or "").lower()
            src_arg = "intervals" if "intervals" in src_raw else ("garmin" if "garmin" in src_raw else "auto")
            if sport not in ("cycling", "running", "swimming", "other"):
                sport = "auto"
            if not act_id:
                print(f"[WRN] Activity queue item missing activity_id: {it}", file=sys.stderr)
                errors += 1
                continue
            cmd = [
                sys.executable,
                str(TOOLS_DIR / "multisport_analyzer.py"),
                "extract",
                "--sport", sport,
                "--source", src_arg,
                "--activity-id", act_id,
            ]
            item_sid = str(it.get("session_id") or "").strip()
            if reports_dir.resolve() != DEFAULT_REPORTS_DIR.resolve() and item_sid:
                cmd.extend(["--out", str(reports_dir / f"report_{item_sid}.json")])
            res = subprocess.run(cmd, cwd=str(REPO_ROOT), capture_output=True, text=True, encoding="utf-8", errors="replace")
            if res.returncode != 0:
                print(f"[WRN] Activity extract failed for {act_id}; run manually: .\\tools\\dev.ps1 sport-extract -Sport {sport} -ActivityId {act_id}", file=sys.stderr)
                if res.stderr.strip():
                    print(f"      {res.stderr.strip().splitlines()[-1]}", file=sys.stderr)
                errors += 1
                continue
            reports_now = _load_reports(reports_dir)
            matched = _match_report(it, reports_now)
            if matched:
                out_path, rep = matched
                sid = str(rep.get("session_id") or "")
                if sid and not it.get("session_id"):
                    it["session_id"] = sid
                    queue_dirty = True
                print(f"[OK] Extracted activity {sid} ({act_id}) -> {out_path}")
                extracted.append((sid, out_path, out_path))
            else:
                print(f"[OK] multisport_analyzer completed for {act_id}")
            continue

        fname = str(it.get("filename") or "").strip()
        raw_path = _resolve_raw_file(root_dir, fname)
        if raw_path is None:
            print(f"[WRN] Raw file not found for queue item: {fname}", file=sys.stderr)
            errors += 1
            continue
        try:
            rep, out_path = _derive_out_report_path(raw_path, reports_dir)
            preserved = rowing_analyzer.preserve_existing_ai(out_path, rep)
            out_path.write_text(json.dumps(rep, ensure_ascii=False, indent=2), encoding="utf-8")
            sid = str(rep["session_id"])
            if not it.get("session_id"):
                it["session_id"] = sid
                queue_dirty = True
            note = " (preserved existing AI)" if preserved else ""
            print(f"[OK] Extracted {sid} ({rep['summary']['distance_m']}m, {rep['summary']['stroke_count']} strokes) -> {out_path}{note}")
            extracted.append((sid, out_path, raw_path))
        except Exception as exc:
            print(f"[ERR] Failed to extract {fname}: {exc}", file=sys.stderr)
            errors += 1

    if extracted:
        idx = rowing_analyzer.rebuild_index(reports_dir)
        print(f"[OK] Rebuilt index ({idx['count']} reports)")

    brief_paths: list[Path] = []
    for sid, out_path, _ in extracted:
        rep_obj = _load_json(out_path)
        if not isinstance(rep_obj, dict):
            continue
        bp = _write_brief(rep_obj, reports_dir, briefs_dir)
        brief_paths.append(bp)
        print(f"[OK] AI brief -> {bp} ({bp.stat().st_size / 1024:.1f} KB)")
        merge_sport = "-Sport overall " if str(rep_obj.get("sport") or "") == "overall" else ""
        print(f"     Prompt: Read ONLY {bp} and merge dual-edition JSON via .\\tools\\dev.ps1 ai-merge {merge_sport}-ReportId {sid}")

    if queue_dirty:
        data["updated_at"] = _now_iso()
        _atomic_write_json(queue_path, data)

    if args.copy and brief_paths:
        _copy_text_to_clipboard(brief_paths[0].read_text(encoding="utf-8"))
        print(f"[OK] Copied brief to clipboard: {brief_paths[0].name}")

    return 1 if (errors > 0 and not extracted) else 0


def cmd_sync(args: argparse.Namespace) -> int:
    root_dir = Path(args.root_dir)
    reports_dir = Path(args.reports_dir)
    queue_path = root_dir / "agy_queue.json"

    loaded = _load_queue(queue_path)
    if loaded is None:
        if not args.quiet:
            print(f"[agy-queue] No queue file at {queue_path}; nothing to sync.")
        return 0

    data, items = loaded
    reports = _load_reports(reports_dir)
    now_str = _now_iso()
    changed = 0

    for it in items:
        matched = _match_report(it, reports)
        if matched is None:
            continue
        _, rep = matched
        rsid = str(rep.get("session_id") or "").strip()
        item_dirty = False
        if rsid and not str(it.get("session_id") or "").strip():
            it["session_id"] = rsid
            item_dirty = True
        if str(it.get("status") or "pending") == "pending" and _report_has_ai(rep):
            it["status"] = "done"
            it["completed_at"] = now_str
            item_dirty = True
        if item_dirty:
            changed += 1

    if changed > 0:
        data["updated_at"] = now_str
        _atomic_write_json(queue_path, data)
        if not args.quiet:
            print(f"[OK] Reconciled {changed} queue item(s) in {queue_path}")
    elif not args.quiet:
        print(f"[agy-queue] Queue already up to date ({len(items)} item(s)).")
    return 0


def cmd_done(args: argparse.Namespace) -> int:
    root_dir = Path(args.root_dir)
    queue_path = root_dir / "agy_queue.json"
    target_file = str(args.file or "").strip()
    target_sid = str(args.session_id or "").strip()
    if not target_file and not target_sid:
        print("[ERR] Specify --file <name> or --session-id <sid>.", file=sys.stderr)
        return 1

    loaded = _load_queue(queue_path)
    if loaded is None:
        print(f"[ERR] Queue file not found: {queue_path}", file=sys.stderr)
        return 1

    data, items = loaded
    now_str = _now_iso()
    new_status = "pending" if args.reset else "done"
    updated = 0

    for it in items:
        fname = str(it.get("filename") or "").strip()
        sid = str(it.get("session_id") or "").strip()
        act_id = str(it.get("activity_id") or "").strip()
        if (target_file and (fname == target_file or act_id == target_file)) or (target_sid and (sid == target_sid or act_id == target_sid)):
            it["status"] = new_status
            if args.reset:
                it.pop("completed_at", None)
            else:
                it["completed_at"] = now_str
            updated += 1

    if updated == 0:
        print(f"[ERR] No matching queue entry found (file={target_file}, session_id={target_sid}).", file=sys.stderr)
        return 1

    data["updated_at"] = now_str
    _atomic_write_json(queue_path, data)
    print(f"[OK] Marked {updated} item(s) as '{new_status}' in {queue_path}")
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="PF550_Z local consumer for Drive agy_queue.json")
    p.add_argument("--root-dir", default=str(DEFAULT_ROOT_DIR), help="Drive folder containing agy_queue.json & raw logs")
    p.add_argument("--reports-dir", default=str(DEFAULT_REPORTS_DIR), help="Local coach_reports directory")
    p.add_argument("--briefs-dir", default=str(DEFAULT_BRIEFS_DIR), help="Directory for generated ai_brief_*.json files")

    sub = p.add_subparsers(dest="cmd", required=True)

    p_list = sub.add_parser("list", help="List queued items and matched report status")
    p_list.add_argument("--json", action="store_true", help="Output JSON instead of a table")

    p_ext = sub.add_parser("extract", help="Extract pending queued raw logs and generate compact AI briefs")
    p_ext.add_argument("--file", default="", help="Extract a specific queued filename")
    p_ext.add_argument("--session-id", default="", help="Extract a specific queued session_id")
    p_ext.add_argument("--copy", action="store_true", help="Copy the first generated AI brief to clipboard")

    p_sync = sub.add_parser("sync", help="Auto-mark pending items done once their report has AI review")
    p_sync.add_argument("--quiet", action="store_true", help="Suppress output when queue is missing or unchanged")

    p_done = sub.add_parser("done", help="Manually mark a queued item done (or pending with --reset)")
    p_done.add_argument("--file", default="", help="Target filename")
    p_done.add_argument("--session-id", default="", help="Target session_id")
    p_done.add_argument("--reset", action="store_true", help="Reset status back to pending")
    return p


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.cmd == "list":
        return cmd_list(args)
    if args.cmd == "extract":
        return cmd_extract(args)
    if args.cmd == "sync":
        return cmd_sync(args)
    if args.cmd == "done":
        return cmd_done(args)
    return 1


if __name__ == "__main__":
    sys.exit(main())
