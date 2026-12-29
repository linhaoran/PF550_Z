#!/usr/bin/env python3
"""
PF550_Z Automated PC BLE Tri-Identity Verifier (Windows Bluetooth LE via bleak)

Verifies all 3 independent BLE identities on nice!nano v2 directly from PC:
  - Identity 0: PF-R550-0200012   (Chuandao App: raw PF-R550 0x1826 + 7bc4fec0)
  - Identity 1: PM5 430550012 Row (ErgData App: Concept2 PM5 0x0000/0010/0020/0030 + 0x0080/0x003D)
  - Identity 2: PF550-FTMS-Row    (MyWhoosh: Standard SIG FTMS Rower 0x1826 + 2ACC/2AD1/2AD3/2AD9/2ADA)

Test modes:
  scan       - Scan & verify all 3 devices advertise with 3 distinct MAC addresses
  gatt       - Connect to each device and assert strict GATT service isolation (Requirement 3)
  data       - Subscribe and decode live packets byte-by-byte (0x2AD1, PM5 0x0080/0x003D/CSAFE, FTMS 0x2AD1/0x2AD9)
  concurrent - Connect to all 3 devices simultaneously and verify parallel stability + independent disconnect
  all        - Run scan -> gatt -> data -> concurrent and save a JSON report
"""

from __future__ import annotations

import argparse
import asyncio
import datetime as dt
import json
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from bleak import BleakClient, BleakScanner
from bleak.backends.device import BLEDevice
from bleak.backends.scanner import AdvertisementData

# --- Target advertising names ---
NAME_PF550 = "PF-R550-0200012"
NAME_PM5 = "PM5 430550012 Row"
NAME_FTMS = "PF550-FTMS-Row"
NAME_SYNC = "PF550-Sync"

UUID_SYNC_SVC = "7bc45900-23e8-4a1c-9f20-50463535305a"
UUID_SYNC_RX = "7bc45901-23e8-4a1c-9f20-50463535305a"
UUID_SYNC_TX = "7bc45902-23e8-4a1c-9f20-50463535305a"

# --- UUIDs (lowercase canonical 128-bit for bleak comparison) ---
UUID_BAS = "0000180f-0000-1000-8000-00805f9b34fb"
UUID_DIS = "0000180a-0000-1000-8000-00805f9b34fb"
UUID_FTMS = "00001826-0000-1000-8000-00805f9b34fb"
UUID_FD00 = "0000fd00-0000-1000-8000-00805f9b34fb"
UUID_PF_PRIV = "7bc4fec0-034b-469e-9150-241de1ec037d"

UUID_2ACC = "00002acc-0000-1000-8000-00805f9b34fb"
UUID_2AD1 = "00002ad1-0000-1000-8000-00805f9b34fb"
UUID_2AD3 = "00002ad3-0000-1000-8000-00805f9b34fb"
UUID_2AD9 = "00002ad9-0000-1000-8000-00805f9b34fb"
UUID_2ADA = "00002ada-0000-1000-8000-00805f9b34fb"

UUID_PF_FEC1 = "7bc4fec1-034b-469e-9150-241de1ec037d"
UUID_PF_FEC2 = "7bc4fec2-034b-469e-9150-241de1ec037d"

C2_PREFIX = "ce06"
C2_SUFFIX = "-43e5-11e4-916c-0800200c9a66"
UUID_C2_DISC = f"ce060000{C2_SUFFIX}"
UUID_C2_INFO = f"ce060010{C2_SUFFIX}"
UUID_C2_CTRL = f"ce060020{C2_SUFFIX}"
UUID_C2_ROW = f"ce060030{C2_SUFFIX}"
UUID_C2_CSAFE_RX = f"ce060021{C2_SUFFIX}"
UUID_C2_CSAFE_TX = f"ce060022{C2_SUFFIX}"
UUID_C2_SAMPLE_RATE = f"ce060034{C2_SUFFIX}"
UUID_C2_FORCE_CURVE = f"ce06003d{C2_SUFFIX}"
UUID_C2_ADD_STATUS3 = f"ce06003e{C2_SUFFIX}"
UUID_C2_MULTIPLEX = f"ce060080{C2_SUFFIX}"


def u24_le(b: bytes, off: int) -> int:
    return b[off] | (b[off + 1] << 8) | (b[off + 2] << 16)


def decode_pf550_2ad1(data: bytes) -> dict[str, Any]:
    if len(data) >= 19 and data[0] == 0xFE and data[1] == 0x00:
        return {
            "type": "0x00FE",
            "len": len(data),
            "spm": data[2],
            "strokes": struct.unpack_from("<H", data, 3)[0],
            "meters": u24_le(data, 6),
            "pace_s": struct.unpack_from("<H", data, 9)[0],
            "watts": struct.unpack_from("<h", data, 13)[0],
            "drag": struct.unpack_from("<H", data, 17)[0],
        }
    if len(data) >= 6 and data[0] == 0x01 and data[1] == 0x40:
        blen, off = data[2], data[3]
        pts = list(struct.unpack_from(f"<{blen // 2}H", data, 4)) if 4 + blen <= len(data) else []
        return {"type": "0x0140_curve", "len": len(data), "blen": blen, "off": off, "pts": len(pts)}
    return {"type": "raw", "len": len(data), "hex": data.hex(" ").upper()}


def decode_pm5_mux(data: bytes) -> dict[str, Any]:
    if not data:
        return {"type": "empty"}
    mid = data[0]
    p = data[1:]
    if mid == 0x31 and len(p) >= 19:
        return {
            "mux": "0x31_GenStatus",
            "len": len(data),
            "elapsed_s": round(u24_le(p, 0) / 100.0, 2),
            "dist_m": round(u24_le(p, 3) / 10.0, 1),
            "wtype": p[6],
            "wstate": p[8],
            "ractive": p[9],
            "sstate": p[10],
            "drag": p[18],
        }
    if mid == 0x32 and len(p) >= 17:
        out = {
            "mux": "0x32_AddStatus1",
            "len": len(data),
            "elapsed_s": round(u24_le(p, 0) / 100.0, 2),
            "speed_ms": round(struct.unpack_from("<H", p, 3)[0] / 1000.0, 3),
            "spm": p[5],
            "hr": p[6],
            "pace_s": round(struct.unpack_from("<H", p, 7)[0] / 100.0, 2),
            "avg_pace_s": round(struct.unpack_from("<H", p, 9)[0] / 100.0, 2),
        }
        if len(p) >= 19:
            out["avg_watts"] = struct.unpack_from("<H", p, 16)[0]
            out["erg_type"] = p[18]
        return out
    if mid == 0x33 and len(p) >= 18:
        # 0x0080 mux omits Avg Power [4..5] so total payload is 18 bytes
        return {
            "mux": "0x33_AddStatus2",
            "len": len(data),
            "elapsed_s": round(u24_le(p, 0) / 100.0, 2),
            "cal": struct.unpack_from("<H", p, 4)[0],
            "avg_pace_s": round(struct.unpack_from("<H", p, 6)[0] / 100.0, 2),
            "split_watts": struct.unpack_from("<H", p, 8)[0],
        }
    if mid == 0x35 and len(p) >= 18:
        return {
            "mux": "0x35_StrokeData",
            "len": len(data),
            "drive_cm": p[6],
            "drive_ms": p[7] * 10,
            "peak_tlbf": struct.unpack_from("<H", p, 12)[0],
            "strokes": struct.unpack_from("<H", p, 16)[0],
        }
    if mid == 0x36 and len(p) >= 15:
        return {
            "mux": "0x36_AddStroke",
            "len": len(data),
            "watts": struct.unpack_from("<H", p, 3)[0],
            "kcal_hr": struct.unpack_from("<H", p, 5)[0],
            "strokes": struct.unpack_from("<H", p, 7)[0],
        }
    return {"mux": f"0x{mid:02X}", "len": len(data), "hex": data.hex(" ").upper()}


def decode_std_ftms_2ad1(data: bytes) -> dict[str, Any]:
    if len(data) < 2:
        return {"type": "short", "hex": data.hex(" ").upper()}
    flags = struct.unpack_from("<H", data, 0)[0]
    out: dict[str, Any] = {"flags": f"0x{flags:04X}", "len": len(data)}
    off = 2
    if not (flags & 0x0001) and off + 3 <= len(data):
        out["spm"] = data[off] / 2.0
        out["strokes"] = struct.unpack_from("<H", data, off + 1)[0]
        off += 3
    if (flags & 0x0002) and off + 1 <= len(data):
        out["avg_spm"] = data[off] / 2.0
        off += 1
    if (flags & 0x0004) and off + 3 <= len(data):
        out["meters"] = u24_le(data, off)
        off += 3
    if (flags & 0x0008) and off + 2 <= len(data):
        out["pace_s"] = struct.unpack_from("<H", data, off)[0]
        off += 2
    if (flags & 0x0010) and off + 2 <= len(data):
        out["avg_pace_s"] = struct.unpack_from("<H", data, off)[0]
        off += 2
    if (flags & 0x0020) and off + 2 <= len(data):
        out["watts"] = struct.unpack_from("<h", data, off)[0]
        off += 2
    if (flags & 0x0040) and off + 2 <= len(data):
        out["avg_watts"] = struct.unpack_from("<h", data, off)[0]
        off += 2
    if (flags & 0x0080) and off + 2 <= len(data):
        out["resist"] = struct.unpack_from("<h", data, off)[0]
        off += 2
    if (flags & 0x0100) and off + 5 <= len(data):
        off += 5
    if (flags & 0x0200) and off + 1 <= len(data):
        out["hr"] = data[off]
        off += 1
    if (flags & 0x0400) and off + 1 <= len(data):
        off += 1
    if (flags & 0x0800) and off + 2 <= len(data):
        out["elapsed_s"] = struct.unpack_from("<H", data, off)[0]
        off += 2
    return out


@dataclass
class CheckResult:
    name: str
    passed: bool
    detail: str
    extra: dict[str, Any] = field(default_factory=dict)


async def scan_targets(timeout: float, want_sync: bool = False) -> dict[str, tuple[BLEDevice, AdvertisementData]]:
    wanted = {NAME_PF550: "pf550", NAME_PM5: "pm5", NAME_FTMS: "ftms"}
    if want_sync:
        wanted = {NAME_SYNC: "sync"}
    found: dict[str, tuple[BLEDevice, AdvertisementData]] = {}

    def on_detect(dev: BLEDevice, adv: AdvertisementData) -> None:
        name = dev.name or adv.local_name or ""
        if name in wanted:
            found[wanted[name]] = (dev, adv)
        elif want_sync:
            svcs = {u.lower() for u in (adv.service_uuids or [])}
            if UUID_SYNC_SVC in svcs:
                found["sync"] = (dev, adv)

    scanner = BleakScanner(detection_callback=on_detect)
    await scanner.start()
    end = asyncio.get_running_loop().time() + timeout
    need = 1 if want_sync else 3
    while asyncio.get_running_loop().time() < end and len(found) < need:
        await asyncio.sleep(0.2)
    await scanner.stop()
    return found


async def check_gatt_isolation(key: str, dev: BLEDevice) -> CheckResult:
    try:
        async with BleakClient(dev, timeout=12.0) as client:
            svcs = {s.uuid.lower() for s in client.services}
            chars = {c.uuid.lower() for s in client.services for c in s.characteristics}
            mtu = getattr(client, "mtu_size", None)

            errors: list[str] = []
            if key == "pf550":
                for req in (UUID_FTMS, UUID_PF_PRIV, UUID_DIS):
                    if req not in svcs:
                        errors.append(f"missing {req[:8]}")
                leaked = [u for u in svcs if u.startswith(C2_PREFIX)]
                if leaked:
                    errors.append(f"leaked PM5 svcs: {leaked}")
                if UUID_2ACC in chars:
                    errors.append("leaked std FTMS 0x2ACC into PF-R550")
            elif key == "pm5":
                for req in (UUID_C2_DISC, UUID_C2_INFO, UUID_C2_CTRL, UUID_C2_ROW):
                    if req not in svcs:
                        errors.append(f"missing {req[:8]}")
                for forbidden in (UUID_FTMS, UUID_PF_PRIV, UUID_FD00):
                    if forbidden in svcs:
                        errors.append(f"leaked {forbidden[:8]}")
            elif key == "ftms":
                if UUID_FTMS not in svcs:
                    errors.append("missing 0x1826")
                for req_c in (UUID_2ACC, UUID_2AD1, UUID_2AD9, UUID_2ADA):
                    if req_c not in chars:
                        errors.append(f"missing char {req_c[4:8]}")
                leaked = [u for u in svcs if u.startswith(C2_PREFIX) or u == UUID_PF_PRIV or u == UUID_FD00]
                if leaked:
                    errors.append(f"leaked non-FTMS svcs: {leaked}")
            elif key == "sync":
                if UUID_SYNC_SVC not in svcs:
                    errors.append("missing PF550-Sync service")
                for req_c in (UUID_SYNC_RX, UUID_SYNC_TX):
                    if req_c not in chars:
                        errors.append(f"missing sync char {req_c[:8]}")
                leaked = [u for u in svcs if u.startswith(C2_PREFIX) or u in (UUID_FTMS, UUID_PF_PRIV, UUID_FD00)]
                if leaked:
                    errors.append(f"leaked business svcs into PF550-Sync: {leaked}")

            passed = len(errors) == 0
            detail = f"MAC={dev.address} MTU={mtu} svcs={len(svcs)} chars={len(chars)}"
            if errors:
                detail += " | ERRORS: " + "; ".join(errors)
            return CheckResult(
                name=f"GATT Isolation [{key}]",
                passed=passed,
                detail=detail,
                extra={"svcs": sorted(svcs), "mtu": mtu},
            )
    except Exception as exc:
        return CheckResult(name=f"GATT Isolation [{key}]", passed=False, detail=f"Connect failed: {exc}")


async def check_live_data(key: str, dev: BLEDevice, seconds: float) -> CheckResult:
    frames: list[dict[str, Any]] = []
    csafe_replies: list[str] = []
    cp_indications: list[str] = []
    curve_pkts = 0

    try:
        async with BleakClient(dev, timeout=12.0) as client:
            if key == "pf550":
                def on_2ad1(_h, data: bytearray):
                    frames.append(decode_pf550_2ad1(bytes(data)))

                await client.start_notify(UUID_2AD1, on_2ad1)
                await asyncio.sleep(seconds)
                await client.stop_notify(UUID_2AD1)

                n_main = sum(1 for f in frames if f.get("type") == "0x00FE")
                n_curve = sum(1 for f in frames if f.get("type") == "0x0140_curve")
                sample = frames[-1] if frames else {}
                ok = n_main > 0
                return CheckResult(
                    name="Live Data [pf550]",
                    passed=ok,
                    detail=f"total={len(frames)} (0x00FE={n_main}, 0x0140={n_curve}) sample={sample}",
                    extra={"sample": sample},
                )

            if key == "pm5":
                def on_mux(_h, data: bytearray):
                    frames.append(decode_pm5_mux(bytes(data)))

                def on_curve(_h, data: bytearray):
                    nonlocal curve_pkts
                    curve_pkts += 1

                def on_csafe(_h, data: bytearray):
                    csafe_replies.append(bytes(data).hex(" ").upper())

                await client.start_notify(UUID_C2_CSAFE_TX, on_csafe)
                await client.start_notify(UUID_C2_MULTIPLEX, on_mux)
                await client.start_notify(UUID_C2_FORCE_CURVE, on_curve)
                # Write sample_rate=2 (250ms) and send CSAFE GETSTATUS (F1 80 80 F2)
                await client.write_gatt_char(UUID_C2_SAMPLE_RATE, bytes([2]), response=False)
                await client.write_gatt_char(UUID_C2_CSAFE_RX, bytes([0xF1, 0x80, 0x80, 0xF2]), response=False)

                await asyncio.sleep(seconds)
                await client.stop_notify(UUID_C2_FORCE_CURVE)
                await client.stop_notify(UUID_C2_MULTIPLEX)
                await client.stop_notify(UUID_C2_CSAFE_TX)

                by_mux: dict[str, int] = {}
                last_by_mux: dict[str, Any] = {}
                for f in frames:
                    k = f.get("mux", "?")
                    by_mux[k] = by_mux.get(k, 0) + 1
                    last_by_mux[k] = f

                ok = (
                    by_mux.get("0x31_GenStatus", 0) > 0
                    and by_mux.get("0x32_AddStatus1", 0) > 0
                    and by_mux.get("0x33_AddStatus2", 0) > 0
                    and len(csafe_replies) > 0
                )
                return CheckResult(
                    name="Live Data [pm5]",
                    passed=ok,
                    detail=f"mux={by_mux} curves={curve_pkts} csafe_rx={len(csafe_replies)}",
                    extra={"last_by_mux": last_by_mux, "csafe_replies": csafe_replies[:3]},
                )

            if key == "ftms":
                feat = bytes(await client.read_gatt_char(UUID_2ACC))

                def on_ftms_2ad1(_h, data: bytearray):
                    frames.append(decode_std_ftms_2ad1(bytes(data)))

                def on_cp(_h, data: bytearray):
                    cp_indications.append(bytes(data).hex(" ").upper())

                await client.start_notify(UUID_2AD1, on_ftms_2ad1)
                await client.start_notify(UUID_2AD9, on_cp)
                # Request Control (0x00) -> expect Indication 80 00 01
                await client.write_gatt_char(UUID_2AD9, bytes([0x00]), response=True)
                await asyncio.sleep(seconds)
                await client.stop_notify(UUID_2AD9)
                await client.stop_notify(UUID_2AD1)

                sample = frames[-1] if frames else {}
                ok = len(frames) > 0 and any(r.startswith("80 00 01") for r in cp_indications)
                return CheckResult(
                    name="Live Data [ftms]",
                    passed=ok,
                    detail=f"2ACC={feat.hex(' ').upper()} 2AD1_cnt={len(frames)} CP_ind={cp_indications} sample={sample}",
                    extra={"sample": sample},
                )

        return CheckResult(name=f"Live Data [{key}]", passed=False, detail="Unknown target")
    except Exception as exc:
        return CheckResult(name=f"Live Data [{key}]", passed=False, detail=f"Error: {exc}")


async def check_concurrent_all(found: dict[str, tuple[BLEDevice, AdvertisementData]], seconds: float) -> CheckResult:
    counts = {"pf550": 0, "pm5": 0, "ftms": 0}
    clients: dict[str, BleakClient] = {}
    try:
        for k in ("pf550", "pm5", "ftms"):
            if k not in found:
                return CheckResult("Concurrent 3-BLE", False, f"Missing device '{k}' in scan")
            c = BleakClient(found[k][0], timeout=12.0)
            await c.connect()
            clients[k] = c

        await clients["pf550"].start_notify(UUID_2AD1, lambda _h, _d: counts.__setitem__("pf550", counts["pf550"] + 1))
        await clients["pm5"].start_notify(UUID_C2_MULTIPLEX, lambda _h, _d: counts.__setitem__("pm5", counts["pm5"] + 1))
        await clients["ftms"].start_notify(UUID_2AD1, lambda _h, _d: counts.__setitem__("ftms", counts["ftms"] + 1))

        await asyncio.sleep(seconds)
        still_up = {k: c.is_connected for k, c in clients.items()}
        ok = all(still_up.values()) and all(v > 0 for v in counts.values())
        return CheckResult(
            name="Concurrent 3-BLE",
            passed=ok,
            detail=f"connected={still_up} rx_counts={counts} over {seconds:.0f}s",
            extra={"connected": still_up, "counts": counts},
        )
    except Exception as exc:
        return CheckResult(name="Concurrent 3-BLE", passed=False, detail=f"Error: {exc}")
    finally:
        for c in clients.values():
            try:
                if c.is_connected:
                    await c.disconnect()
            except Exception:
                pass


async def check_sync_protocol(dev: BLEDevice) -> CheckResult:
    try:
        async with BleakClient(dev, timeout=12.0) as client:
            buf = bytearray()
            done_ev = asyncio.Event()
            done_status = -1

            def on_tx(_h, data: bytearray) -> None:
                nonlocal done_status
                if not data:
                    return
                pkt_type = data[0]
                if pkt_type == 0x01:
                    buf.extend(data[1:])
                elif pkt_type == 0x04 and len(data) >= 3:
                    done_status = data[2]
                    done_ev.set()

            await client.start_notify(UUID_SYNC_TX, on_tx)

            async def run_json(cmd: str, timeout_s: float = 6.0) -> tuple[int, dict[str, Any] | None]:
                buf.clear()
                done_ev.clear()
                await client.write_gatt_char(UUID_SYNC_RX, (cmd + "\n").encode("ascii"), response=True)
                await asyncio.wait_for(done_ev.wait(), timeout=timeout_s)
                txt = buf.decode("utf-8", errors="replace").strip()
                try:
                    return done_status, json.loads(txt)
                except Exception:
                    return done_status, None

            st_v, ver = await run_json("VER")
            st_s, stat = await run_json("STAT")
            st_y, sys_j = await run_json("SYS")
            st_c, cfg = await run_json("CFG")
            try:
                await client.write_gatt_char(UUID_SYNC_RX, b"BYE\n", response=False)
            except Exception:
                pass

            ok = (
                st_v == 0 and isinstance(ver, dict) and ver.get("proto") == 2
                and st_s == 0 and isinstance(stat, dict)
                and st_y == 0 and isinstance(sys_j, dict)
                and st_c == 0 and isinstance(cfg, dict) and cfg.get("ok") is True
            )
            detail = (
                f"fw={ver.get('fw') if ver else '?'} profile={ver.get('profile') if ver else '?'} "
                f"proto={ver.get('proto') if ver else '?'} st=(V:{st_v},S:{st_s},Y:{st_y},G:{st_c})"
            )
            return CheckResult(
                name="PF550-Sync v2 Protocol",
                passed=ok,
                detail=detail,
                extra={"ver": ver, "cfg": cfg},
            )
    except Exception as exc:
        return CheckResult(name="PF550-Sync v2 Protocol", passed=False, detail=f"Sync probe failed: {exc}")


async def run_suite(args: argparse.Namespace) -> int:
    results: list[CheckResult] = []
    want_sync = args.target == "sync"
    targets = ["pf550", "pm5", "ftms"] if args.target == "all" else [args.target]

    print(f"[ble_verify] Scanning for up to {args.scan_timeout}s...")
    found = await scan_targets(args.scan_timeout, want_sync=want_sync)
    macs = {k: v[0].address for k, v in found.items()}
    distinct_ok = len(set(macs.values())) == len(macs) and all(t in found for t in targets)
    results.append(
        CheckResult(
            name="BLE Scan & Distinct MACs",
            passed=distinct_ok,
            detail=f"found={macs} (expected={targets})",
            extra={"macs": macs},
        )
    )

    if args.mode in ("gatt", "all"):
        for k in targets:
            if k in found:
                results.append(await check_gatt_isolation(k, found[k][0]))

    if args.mode in ("data", "all"):
        for k in targets:
            if k in found:
                if k == "sync":
                    results.append(await check_sync_protocol(found[k][0]))
                else:
                    results.append(await check_live_data(k, found[k][0], args.seconds))

    if args.mode in ("concurrent", "all") and args.target == "all":
        results.append(await check_concurrent_all(found, args.seconds))

    print("\n================ PF550_Z BLE VERIFY REPORT ================")
    passed_all = True
    for r in results:
        tag = "PASS" if r.passed else "FAIL"
        if not r.passed:
            passed_all = False
        print(f"[{tag}] {r.name}: {r.detail}")
        if r.extra.get("last_by_mux"):
            for mk, mv in sorted(r.extra["last_by_mux"].items()):
                print(f"       {mk}: {mv}")
    print("===========================================================")

    if args.report:
        rp = Path(args.report)
        rp.parent.mkdir(parents=True, exist_ok=True)
        rp.write_text(
            json.dumps(
                {
                    "timestamp": dt.datetime.now().isoformat(),
                    "passed": passed_all,
                    "results": [r.__dict__ for r in results],
                },
                indent=2,
                ensure_ascii=False,
            ),
            encoding="utf-8",
        )
        print(f"[ble_verify] JSON report saved to: {rp}")

    return 0 if passed_all else 1


def main() -> int:
    parser = argparse.ArgumentParser(description="PF550_Z PC BLE Tri-Identity Automated Verifier")
    parser.add_argument("--mode", choices=["scan", "gatt", "data", "concurrent", "all"], default="all")
    parser.add_argument("--target", choices=["all", "pf550", "pm5", "ftms", "sync"], default="all")
    parser.add_argument("--scan-timeout", type=float, default=8.0)
    parser.add_argument("--seconds", type=float, default=6.0, help="Duration to listen for notifications per test")
    parser.add_argument("--report", help="Optional JSON report output path")
    args = parser.parse_args()
    return asyncio.run(run_suite(args))


if __name__ == "__main__":
    raise SystemExit(main())
