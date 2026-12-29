#!/usr/bin/env python3
"""
PF550_Z PC Serial Log Monitor
- Auto-discovers Zephyr USB CDC ACM port (default VID=0x2FE3)
- Auto-reconnects cleanly across resets / UF2 bootloader reflashes
- Adds local millisecond timestamps, ANSI color highlighting, regex filtering
- Saves clean UTF-8 logs (ANSI stripped) to logs/pf550_YYYYMMDD_HHMMSS.log
- Prints session diagnostic summary on exit
"""

from __future__ import annotations

import argparse
import datetime as dt
import os
import queue
import re
import signal
import sys
import threading
import time
from pathlib import Path

import serial
from serial.tools import list_ports

ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")

# Terminal colors (Windows 10/11 PowerShell / Windows Terminal supports ANSI)
C_RESET = "\x1b[0m"
C_DIM = "\x1b[90m"
C_RED = "\x1b[91m"
C_YELLOW = "\x1b[93m"
C_GREEN = "\x1b[92m"
C_CYAN = "\x1b[96m"
C_BLUE = "\x1b[94m"
C_MAGENTA = "\x1b[95m"

DEFAULT_VID = 0x2FE3


def enable_windows_vt() -> None:
    if os.name != "nt":
        return
    try:
        import ctypes

        kernel32 = ctypes.windll.kernel32
        handle = kernel32.GetStdHandle(-11)  # STD_OUTPUT_HANDLE
        mode = ctypes.c_uint32()
        if kernel32.GetConsoleMode(handle, ctypes.byref(mode)):
            kernel32.SetConsoleMode(handle, mode.value | 0x0004)
    except Exception:
        pass


def find_zephyr_port(preferred_port: str | None, vid: int) -> str | None:
    ports = list(list_ports.comports())
    if preferred_port:
        for p in ports:
            if p.device.upper() == preferred_port.upper():
                return p.device
        return None

    for p in ports:
        if p.vid == vid:
            return p.device

    for p in ports:
        desc = f"{p.description or ''} {p.hwid or ''}".upper()
        if "VID:PID=2FE3" in desc or "VID_2FE3" in desc or "PF550" in desc:
            return p.device
    return None


def colorize_line(clean: str) -> str:
    if "<err>" in clean or "ERROR" in clean or "FAIL" in clean:
        return f"{C_RED}{clean}{C_RESET}"
    if "<wrn>" in clean or "drop:" in clean:
        return f"{C_YELLOW}{clean}{C_RESET}"
    if "STAT " in clean:
        return f"{C_GREEN}{clean}{C_RESET}"
    if "CONNECTED" in clean or "DISCONNECTED" in clean or "Advertising started" in clean:
        return f"{C_CYAN}{clean}{C_RESET}"
    if "RX FEC1" in clean or "SET_SCREENSTATE" in clean or "FTMS CP RX" in clean:
        return f"{C_MAGENTA}{clean}{C_RESET}"
    if "PM5 DBG" in clean or "BLE Identity" in clean or "MTU exchange" in clean:
        return f"{C_BLUE}{clean}{C_RESET}"
    return clean


def main() -> int:
    enable_windows_vt()

    parser = argparse.ArgumentParser(description="PF550_Z Smart USB-C Serial Monitor")
    parser.add_argument("--port", "-p", help="Explicit COM port (e.g. COM12). Default: auto-detect VID 0x2FE3.")
    parser.add_argument("--baud", "-b", type=int, default=115200, help="Baud rate (default: 115200)")
    parser.add_argument("--vid", type=lambda x: int(x, 0), default=DEFAULT_VID, help="USB VID (default: 0x2FE3)")
    parser.add_argument("--filter", "-f", help="Only display lines matching this regex (full log is still saved)")
    parser.add_argument("--duration", "-d", type=float, default=0.0, help="Auto-stop after N seconds (0 = infinite)")
    parser.add_argument("--log-dir", default="logs", help="Directory to save log files (default: logs)")
    parser.add_argument("--log-file", help="Explicit log file path")
    parser.add_argument("--no-log", action="store_true", help="Do not write log file")
    parser.add_argument("--no-color", action="store_true", help="Disable ANSI terminal colors")
    parser.add_argument("--cmd", "-c", help="Send shell command(s) after connecting; separate multiple with ';' (e.g. 'pf ver; pf stat')")
    parser.add_argument("--list-ports", action="store_true", help="List detected COM ports (marking PF550_Z VID=0x2FE3) and exit")
    args = parser.parse_args()

    if args.list_ports:
        ports = list(list_ports.comports())
        if not ports:
            print("[monitor] No serial ports detected.")
            return 0
        print(f"[monitor] Detected {len(ports)} serial port(s):")
        for p in ports:
            vid_str = f"0x{p.vid:04X}" if p.vid is not None else "-"
            pid_str = f"0x{p.pid:04X}" if p.pid is not None else "-"
            mark = " [PF550_Z]" if p.vid == DEFAULT_VID else ""
            print(f"  {p.device:<8} VID={vid_str} PID={pid_str}  {p.description}{mark}")
        return 0

    filter_re = re.compile(args.filter, re.IGNORECASE) if args.filter else None

    log_fp = None
    log_path: Path | None = None
    if not args.no_log:
        if args.log_file:
            log_path = Path(args.log_file)
            log_path.parent.mkdir(parents=True, exist_ok=True)
        else:
            repo_root = Path(__file__).resolve().parent.parent
            log_dir = Path(args.log_dir)
            if not log_dir.is_absolute():
                log_dir = repo_root / log_dir
            log_dir.mkdir(parents=True, exist_ok=True)
            stamp = dt.datetime.now().strftime("%Y%m%d_%H%M%S")
            log_path = log_dir / f"pf550_{stamp}.log"
        log_fp = log_path.open("w", encoding="utf-8", buffering=1)
        print(f"{C_DIM}[monitor] Saving clean logs to: {log_path}{C_RESET}")

    stop_flag = False

    def _on_sigint(_sig, _frame):
        nonlocal stop_flag
        stop_flag = True

    signal.signal(signal.SIGINT, _on_sigint)

    stats = {
        "lines": 0,
        "errors": 0,
        "warnings": 0,
        "connects": 0,
        "disconnects": 0,
        "last_stat": "",
    }
    start_ts = time.monotonic()
    waiting_msg_shown = False
    tx_queue: queue.Queue[str] = queue.Queue()
    cmd_sent_once = False

    def _stdin_reader() -> None:
        while not stop_flag:
            try:
                line = sys.stdin.readline()
                if not line:
                    break
                tx_queue.put(line.rstrip("\r\n"))
            except Exception:
                break

    if sys.stdin and sys.stdin.isatty():
        threading.Thread(target=_stdin_reader, daemon=True).start()

    try:
        while not stop_flag:
            if args.duration > 0 and (time.monotonic() - start_ts) >= args.duration:
                break

            port_name = find_zephyr_port(args.port, args.vid)
            if not port_name:
                if not waiting_msg_shown:
                    target = args.port or f"VID=0x{args.vid:04X}"
                    print(f"{C_YELLOW}[monitor] Waiting for board serial port ({target})... (Ctrl+C to exit){C_RESET}")
                    waiting_msg_shown = True
                time.sleep(0.4)
                continue

            waiting_msg_shown = False
            try:
                ser = serial.Serial(
                    port=port_name,
                    baudrate=args.baud,
                    timeout=0.25,
                    write_timeout=1.0,
                    dsrdtr=False,
                    rtscts=False,
                )
                ser.dtr = True
                ser.rts = True
            except serial.SerialException as exc:
                print(f"{C_YELLOW}[monitor] Cannot open {port_name}: {exc} (retrying...){C_RESET}")
                time.sleep(0.6)
                continue

            banner = f"=== CONNECTED {port_name} @ {args.baud} ({dt.datetime.now().strftime('%Y-%m-%d %H:%M:%S')}) ==="
            print(f"{C_GREEN}{banner}{C_RESET}")
            if log_fp:
                log_fp.write(banner + "\n")

            if args.cmd and not cmd_sent_once:
                cmd_sent_once = True
                cmds = [c.strip() for c in str(args.cmd).split(";") if c.strip()]
                for ci, one_cmd in enumerate(cmds):
                    time.sleep(0.15)
                    ser.write((one_cmd + "\r\n").encode("utf-8"))
                    ser.flush()
                    print(f"{C_MAGENTA}[monitor] TX CMD ({ci + 1}/{len(cmds)}): {one_cmd}{C_RESET}")

            try:
                while not stop_flag:
                    if args.duration > 0 and (time.monotonic() - start_ts) >= args.duration:
                        break
                    while not tx_queue.empty():
                        cmd_str = tx_queue.get_nowait()
                        ser.write((cmd_str + "\r\n").encode("utf-8"))
                        ser.flush()
                    raw = ser.readline()
                    if not raw:
                        continue
                    text = raw.decode("utf-8", errors="replace").rstrip("\r\n")
                    clean = ANSI_RE.sub("", text)
                    if "\r" in clean:
                        clean = clean.rsplit("\r", 1)[-1]
                    if not clean.strip() or clean.strip() == "pf550>":
                        continue

                    now_str = dt.datetime.now().strftime("%H:%M:%S.%f")[:-3]
                    stats["lines"] += 1
                    if "<err>" in clean:
                        stats["errors"] += 1
                    if "<wrn>" in clean:
                        stats["warnings"] += 1
                    if "CONNECTED on id=" in clean or "Connected to real PF-R550" in clean:
                        stats["connects"] += 1
                    if "DISCONNECTED on id=" in clean or "Real PF-R550 disconnected" in clean:
                        stats["disconnects"] += 1
                    if "STAT " in clean:
                        stats["last_stat"] = clean

                    if log_fp:
                        log_fp.write(f"[{now_str}] {clean}\n")

                    if filter_re and not filter_re.search(clean):
                        continue

                    if args.no_color:
                        print(f"[{now_str}] {clean}")
                    else:
                        print(f"{C_DIM}[{now_str}]{C_RESET} {colorize_line(clean)}")
            except (serial.SerialException, OSError) as exc:
                msg = f"=== PORT LOST ({port_name}): {exc} — waiting to reconnect... ==="
                print(f"{C_YELLOW}{msg}{C_RESET}")
                if log_fp:
                    log_fp.write(msg + "\n")
            finally:
                try:
                    ser.close()
                except Exception:
                    pass
    finally:
        if log_fp:
            log_fp.close()

    print(f"\n{C_CYAN}--- Serial Monitor Summary ---{C_RESET}")
    print(
        f"Lines: {stats['lines']} | Errors: {stats['errors']} | Warnings: {stats['warnings']} | "
        f"Connects: {stats['connects']} | Disconnects: {stats['disconnects']}"
    )
    if stats["last_stat"]:
        print(f"Last STAT: {stats['last_stat']}")
    if log_path:
        print(f"Log saved: {log_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
