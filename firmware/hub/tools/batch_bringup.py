#!/usr/bin/env python3
"""Interactive batch flasher and bring-up tester for Isolated USB Hub boards.

Workflow per board:
  1. Wait for CH32X035 factory USB bootloader (1a86:55e0) via sysfs polling (50 ms)
  2. Flash isolated_usb_hub.bin via wchisp (with automatic retry for udev / resource-busy race)
  3. Wait for CDC-NCM enumeration (1209:0001) + DHCP + HTTP (192.168.7.1) + DNS (usb.hub)
  4. Run sequential 4-port LED test: all OFF -> 1 (J9) -> 2 (J5) -> 3 (J11) -> 4 (J7) ON
  5. Prompt to confirm LEDs (Enter=PASS, r=re-cycle, f=FAIL, q=quit) and log to CSV
  6. Wait for board unplug, then automatically arm for the next board.

Examples:
  ./batch_bringup.py                  # Interactive batch starting at Board #1
  ./batch_bringup.py --start 2        # Start numbering at Board #2
  ./batch_bringup.py --auto           # Hands-free: auto-pass on verify, wait for unplug
  ./batch_bringup.py --test-only      # Test & cycle LEDs on an already-flashed board
  ./batch_bringup.py --reflash        # Reboot running board into bootloader and reflash
"""

import argparse
import csv
import datetime as dt
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request

BOOT_VID = "1a86"
BOOT_PID = "55e0"
APP_VID = "1209"
APP_PID = "0001"

DEFAULT_BIN = os.path.abspath(
    os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "isolated_usb_hub.bin")
)

PORT_NAMES = ["J9", "J5", "J11", "J7"]  # physical top-to-bottom 1..4 on case

# ANSI helpers
USE_COLOR = sys.stdout.isatty()


def c(code: str, text: str) -> str:
    return f"\033[{code}m{text}\033[0m" if USE_COLOR else text


def bold(s: str) -> str: return c("1", s)
def green(s: str) -> str: return c("32;1", s)
def red(s: str) -> str: return c("31;1", s)
def yellow(s: str) -> str: return c("33;1", s)
def cyan(s: str) -> str: return c("36;1", s)
def dim(s: str) -> str: return c("2", s)


def usb_present(vid: str, pid: str) -> bool:
    """Fast zero-fork sysfs check for a USB VID:PID."""
    vid = vid.lower()
    pid = pid.lower()
    for vpath in glob.glob("/sys/bus/usb/devices/*/idVendor"):
        try:
            with open(vpath, "r", encoding="ascii") as f:
                if f.read().strip().lower() != vid:
                    continue
            ppath = os.path.join(os.path.dirname(vpath), "idProduct")
            with open(ppath, "r", encoding="ascii") as f:
                if f.read().strip().lower() == pid:
                    return True
        except OSError:
            continue
    return False


def wait_for_usb(vid: str, pid: str, present: bool, poll_s: float = 0.05, timeout_s: float | None = None) -> bool:
    t0 = time.monotonic()
    while True:
        if usb_present(vid, pid) == present:
            return True
        if timeout_s is not None and (time.monotonic() - t0) >= timeout_s:
            return False
        time.sleep(poll_s)


def http_json(url: str, method: str = "GET", timeout: float = 1.5) -> dict:
    headers = {"X-Hub": "1"} if method == "POST" else {}
    req = urllib.request.Request(url, method=method, headers=headers)
    # Bypass any system HTTP proxy for local link-local/private USB interface
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    with opener.open(req, timeout=timeout) as resp:
        if resp.status != 200:
            raise RuntimeError(f"HTTP {resp.status}")
        return json.loads(resp.read().decode("utf-8"))


def flash_board(wchisp_bin: str, fw_bin: str, max_attempts: int = 8) -> tuple[bool, str, str]:
    """Flash fw_bin with retry for udev/resource-busy races. Returns (ok, uid, detail)."""
    last_err = ""
    for attempt in range(1, max_attempts + 1):
        proc = subprocess.run(
            [wchisp_bin, "flash", fw_bin],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        out = proc.stdout or ""
        m_uid = re.search(r"Chip UID:\s*([0-9A-Fa-f-]+)", out)
        uid = m_uid.group(1) if m_uid else ""
        if proc.returncode == 0 and "Verify OK" in out:
            return True, uid, f"attempt {attempt}"
        # Keep the most informative error line
        err_lines = [l.strip() for l in out.splitlines() if "Error" in l or "FAIL" in l or "error" in l]
        last_err = err_lines[-1] if err_lines else f"exit {proc.returncode}"
        if not usb_present(BOOT_VID, BOOT_PID):
            return False, uid, f"bootloader left bus ({last_err})"
        if attempt < max_attempts:
            time.sleep(0.15)
    return False, "", f"failed after {max_attempts} attempts ({last_err})"


def wait_for_http_and_dns(ip_timeout: float = 20.0, dns_timeout: float = 6.0) -> tuple[bool, bool, dict | None, str]:
    """Wait for 192.168.7.1/api/status, then verify usb.hub/api/status."""
    status = None
    t0 = time.monotonic()
    last_err = ""
    while time.monotonic() - t0 < ip_timeout:
        try:
            status = http_json("http://192.168.7.1/api/status", timeout=1.0)
            break
        except Exception as e:
            last_err = str(e)
            time.sleep(0.3)
    if status is None:
        return False, False, None, f"192.168.7.1 unreachable ({last_err})"

    dns_ok = False
    t1 = time.monotonic()
    dns_err = ""
    while time.monotonic() - t1 < dns_timeout:
        try:
            dns_status = http_json("http://usb.hub/api/status", timeout=1.2)
            if dns_status.get("fw"):
                dns_ok = True
                status = dns_status
                break
        except Exception as e:
            dns_err = str(e)
            time.sleep(0.35)
    return True, dns_ok, status, ("" if dns_ok else f"usb.hub DNS failed ({dns_err})")


def cycle_ports(base_url: str, dwell_s: float = 1.0) -> tuple[bool, dict | None, str]:
    """Turn all 4 ports off, then sequentially enable 1->2->3->4."""
    try:
        print(dim("  -> All 4 ports OFF..."), flush=True)
        for p in range(1, 5):
            http_json(f"{base_url}/api/port?port={p}&on=0", method="POST", timeout=1.5)
        time.sleep(0.7)

        last_status = None
        for p in range(1, 5):
            print(f"  -> Port {bold(str(p))} ({PORT_NAMES[p-1]}) {green('ON')}", flush=True)
            http_json(f"{base_url}/api/port?port={p}&on=1", method="POST", timeout=1.5)
            time.sleep(dwell_s)
            last_status = http_json(f"{base_url}/api/status", timeout=1.5)
            port_info = last_status["ports"][p - 1]
            if not port_info.get("on"):
                # Might be budget-limited or host PWREN off; report clearly
                budget = last_status.get("budget", 0)
                hub_pwr = last_status.get("hub_pwr", 0)
                print(
                    yellow(
                        f"     note: port {p} en={port_info.get('en')} on={port_info.get('on')} "
                        f"(budget={budget}, hub_pwr={hub_pwr}, flt={port_info.get('flt')})"
                    ),
                    flush=True,
                )
        return True, last_status, ""
    except Exception as e:
        return False, None, str(e)


def print_status_summary(st: dict) -> None:
    cc_names = ["none", "0.5A", "1.5A", "3.0A"]
    cc = st.get("cc", 0)
    cc_s = cc_names[cc] if 0 <= cc < len(cc_names) else str(cc)
    faults = sum(p.get("fc", 0) for p in st.get("ports", []))
    ports_on = "".join("1" if p.get("on") else "0" for p in st.get("ports", []))
    print(
        f"  Status: fw={bold(str(st.get('fw')))}  "
        f"CC={cc_s} ({st.get('ma')} mA, budget={st.get('budget')}/4, cc1={st.get('cc1')}/cc2={st.get('cc2')})  "
        f"hub_pwr={st.get('hub_pwr')}  faults={faults}  on=[{ports_on}]"
    )


def append_csv(path: str, row: dict) -> None:
    fields = [
        "timestamp", "board", "uid", "flash_ok", "http_ok", "dns_ok",
        "fw", "cc_ma", "budget", "faults", "verdict", "notes",
    ]
    new_file = not os.path.exists(path)
    with open(path, "a", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        if new_file:
            w.writeheader()
        w.writerow(row)


def ring_bell(enabled: bool) -> None:
    if enabled and sys.stdout.isatty():
        sys.stdout.write("\a")
        sys.stdout.flush()


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Batch flash & bring-up tester for Isolated USB Hub (CH32X035) boards."
    )
    ap.add_argument("--bin", default=DEFAULT_BIN, help=f"Firmware binary (default: {DEFAULT_BIN})")
    ap.add_argument("--start", type=int, default=1, help="Starting board number (default: 1)")
    ap.add_argument("--dwell", type=float, default=1.0, help="Seconds per port during 1->2->3->4 LED test (default: 1.0)")
    ap.add_argument("--log", default="hub_batch_log.csv", help="CSV log path (default: hub_batch_log.csv)")
    ap.add_argument("--auto", action="store_true", help="No confirmation prompt; auto-pass when checks succeed")
    ap.add_argument("--test-only", action="store_true", help="Skip flashing; test an already-connected board and exit")
    ap.add_argument("--reflash", action="store_true", help="If a running Isolated USB Hub board is plugged in, send /api/bootloader to reflash it")
    ap.add_argument("--no-bell", action="store_true", help="Disable terminal bell")
    args = ap.parse_args()

    wchisp = shutil.which("wchisp")
    if not args.test_only:
        if not wchisp:
            print(red("ERROR: 'wchisp' not found in PATH."), file=sys.stderr)
            return 2
        if not os.path.isfile(args.bin):
            print(red(f"ERROR: firmware binary not found: {args.bin}"), file=sys.stderr)
            return 2

    print(bold("=== Isolated USB Hub — Batch Flash & Bring-Up ==="))
    if not args.test_only:
        sz = os.path.getsize(args.bin)
        print(f"Firmware : {args.bin} ({sz} bytes)")
        print(f"Log file : {os.path.abspath(args.log)}")
    print(f"Ports    : 1={PORT_NAMES[0]}  2={PORT_NAMES[1]}  3={PORT_NAMES[2]}  4={PORT_NAMES[3]} (top-to-bottom)")
    print(dim("Note: Port LEDs D3-D6 only light when a USB-C sink (5.1k Rd) is attached to that port."))
    print()

    if args.test_only:
        print("Checking connected board...")
        http_ok, dns_ok, st, err = wait_for_http_and_dns(ip_timeout=5.0, dns_timeout=4.0)
        if not http_ok:
            print(red(f"FAIL: {err}"))
            return 1
        print(f"  HTTP 192.168.7.1 : {green('OK')}")
        print(f"  DNS  usb.hub     : {green('OK') if dns_ok else red('FAIL (' + err + ')')}")
        print_status_summary(st)
        base = "http://usb.hub" if dns_ok else "http://192.168.7.1"
        ok, st2, cerr = cycle_ports(base, dwell_s=args.dwell)
        if not ok:
            print(red(f"Port cycle error: {cerr}"))
            return 1
        if st2:
            print_status_summary(st2)
        return 0 if (http_ok and dns_ok) else 1

    board_num = args.start
    passed = 0
    failed = 0
    results: list[tuple[int, str, str]] = []

    try:
        while True:
            # Handle already-connected running board
            if usb_present(APP_VID, APP_PID):
                if args.reflash:
                    print(yellow(f"[Board #{board_num}] Running board detected — requesting /api/bootloader..."))
                    try:
                        http_json("http://192.168.7.1/api/bootloader", method="POST", timeout=2.0)
                    except Exception as e:
                        print(red(f"  Could not trigger bootloader: {e}"))
                        print("  Unplug the board and plug in a blank board...")
                        wait_for_usb(APP_VID, APP_PID, present=False, poll_s=0.1)
                else:
                    print(dim(f"Previous board ({APP_VID}:{APP_PID}) still connected — unplug it for Board #{board_num}..."), flush=True)
                    wait_for_usb(APP_VID, APP_PID, present=False, poll_s=0.1)

            print(cyan(f"\n[Board #{board_num}] ARMED — plug in blank board ({BOOT_VID}:{BOOT_PID})..."), flush=True)
            wait_for_usb(BOOT_VID, BOOT_PID, present=True, poll_s=0.05)
            t_det = dt.datetime.now().strftime("%H:%M:%S.%f")[:-3]
            print(f"  Detected bootloader at {t_det} — flashing...", flush=True)

            flash_ok, uid, flash_detail = flash_board(wchisp, args.bin)
            if not flash_ok:
                ring_bell(not args.no_bell)
                print(red(f"  FLASH FAILED: {flash_detail}"))
                failed += 1
                results.append((board_num, uid or "?", "FAIL (flash)"))
                append_csv(args.log, {
                    "timestamp": dt.datetime.now().isoformat(timespec="seconds"),
                    "board": board_num, "uid": uid, "flash_ok": 0, "http_ok": 0, "dns_ok": 0,
                    "fw": "", "cc_ma": "", "budget": "", "faults": "",
                    "verdict": "FAIL", "notes": flash_detail,
                })
                print(dim("  Unplug and retry, or Ctrl-C to stop."))
                wait_for_usb(BOOT_VID, BOOT_PID, present=False, poll_s=0.1)
                board_num += 1
                continue

            print(green(f"  FLASH OK") + f" ({flash_detail})  UID={bold(uid or 'unknown')}")
            print("  Waiting for CDC-NCM (1209:0001) + DHCP + HTTP + DNS...", flush=True)

            if not wait_for_usb(APP_VID, APP_PID, present=True, poll_s=0.1, timeout_s=15.0):
                ring_bell(not args.no_bell)
                print(red(f"  ENUMERATION TIMEOUT: {APP_VID}:{APP_PID} did not appear within 15 s."))
                http_ok, dns_ok, st, net_err = False, False, None, "USB enum timeout"
            else:
                http_ok, dns_ok, st, net_err = wait_for_http_and_dns(ip_timeout=20.0, dns_timeout=6.0)

            print(f"  HTTP 192.168.7.1 : {green('OK') if http_ok else red('FAIL')}")
            print(f"  DNS  usb.hub     : {green('OK') if dns_ok else red('FAIL')}")
            if net_err and not dns_ok:
                print(yellow(f"  Net note: {net_err}"))
            if st:
                print_status_summary(st)

            base_url = "http://usb.hub" if dns_ok else ("http://192.168.7.1" if http_ok else "")
            cycle_ok = False
            if base_url:
                cycle_ok, st2, cerr = cycle_ports(base_url, dwell_s=args.dwell)
                if st2:
                    st = st2
                if not cycle_ok:
                    print(red(f"  Port cycle failed: {cerr}"))

            ring_bell(not args.no_bell)

            auto_ok = flash_ok and http_ok and dns_ok and cycle_ok
            verdict = "PASS" if auto_ok else "FAIL"
            notes = "" if auto_ok else (net_err or "check failed")

            if not args.auto:
                while True:
                    default_hint = green("PASS") if auto_ok else red("FAIL")
                    try:
                        ans = input(
                            f"\n  Board #{board_num} [{default_hint}] — "
                            f"Enter=accept, r=re-cycle LEDs, p=PASS, f=FAIL, q=quit: "
                        ).strip().lower()
                    except EOFError:
                        ans = "q"
                    if ans == "r" and base_url:
                        cycle_ports(base_url, dwell_s=args.dwell)
                        continue
                    if ans == "":
                        break
                    if ans == "p":
                        verdict = "PASS"
                        notes = ""
                        break
                    if ans.startswith("f"):
                        verdict = "FAIL"
                        notes = input("  Failure note (optional): ").strip()
                        break
                    if ans == "q":
                        raise KeyboardInterrupt
                    print("  Use Enter, r, p, f, or q.")

            if verdict == "PASS":
                passed += 1
                print(green(f"  ==> Board #{board_num} PASS") + f"  (Tally: {passed} passed, {failed} failed)")
            else:
                failed += 1
                print(red(f"  ==> Board #{board_num} FAIL") + f"  (Tally: {passed} passed, {failed} failed)")

            results.append((board_num, uid or "?", verdict))
            faults = sum(p.get("fc", 0) for p in st.get("ports", [])) if st else ""
            append_csv(args.log, {
                "timestamp": dt.datetime.now().isoformat(timespec="seconds"),
                "board": board_num,
                "uid": uid,
                "flash_ok": int(flash_ok),
                "http_ok": int(http_ok),
                "dns_ok": int(dns_ok),
                "fw": st.get("fw", "") if st else "",
                "cc_ma": st.get("ma", "") if st else "",
                "budget": st.get("budget", "") if st else "",
                "faults": faults,
                "verdict": verdict,
                "notes": notes,
            })

            board_num += 1
            if args.reflash:
                # Wait for manual unplug before next board even in --reflash mode
                print(dim("  Unplug board when ready for next..."), flush=True)
                wait_for_usb(APP_VID, APP_PID, present=False, poll_s=0.1)

    except KeyboardInterrupt:
        print("\n")
        print(bold("=== Batch Summary ==="))
        print(f"Passed: {green(str(passed))}   Failed: {red(str(failed))}   Total: {passed + failed}")
        for num, uid, v in results:
            tag = green(v) if v == "PASS" else red(v)
            print(f"  Board #{num:<2d}  UID={uid:<24s}  {tag}")
        if results:
            print(f"Log saved to: {os.path.abspath(args.log)}")
        return 0


if __name__ == "__main__":
    sys.exit(main())
