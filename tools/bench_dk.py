#!/usr/bin/env python3
"""ADPCM benchmark on the nRF54H20 DK: pre-flash check, flash, RTT capture.

Only for the DK PCA10175, J-Link 1051169105, FICR DEVICEID 0000EEA1 FC44B55F.
Every step logs to build/bench_dk_flash/ (gitignored).

  bench_dk.py check            J-Link serial + board + FICR DEVICEID (read-only)
  bench_dk.py flash HEX        check, then program HEX with ERASE_RANGES_TOUCHED_BY_FIRMWARE
                               (writes only the address ranges in HEX), verify by read-back, reset
  bench_dk.py rtt ELF SECS OUT RTT channel 0 for SECS seconds (no halt), GDB server stopped by PID

Never: recover, chip/full erase, BICR/UICR/secure-domain/radio-core writes. If a step fails, stop.
"""
from __future__ import annotations

import hashlib
import os
import re
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOG = ROOT / "build/bench_dk_flash"
SN = "1051169105"
BOARD = "PCA10175"
DEVICEID = ("FC44B55F", "0000EEA1")      # FICR 0x0FFFE010, 0x0FFFE014
FORBIDDEN = {"852005841", "440357374", "440361479", "1051879178"}
NOHALT = Path(os.environ.get("NOHALT_SCRIPT", Path.home() / "nr_training/out/fw_rev04_cpu_2026-12-14/nohalt.JLinkScript"))
NM = os.environ.get("ARM_NM", str(Path.home() / "ncs/toolchains/fbf7391cab/opt/zephyr-sdk/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-nm"))
# the image may only touch the cpuapp code area of the DK map (0x0E030000 + 392 KB)
APP_LO, APP_HI = 0x0E030000, 0x0E030000 + 392 * 1024


def log(name: str, text: str):
    LOG.mkdir(parents=True, exist_ok=True)
    with open(LOG / name, "a") as f:
        f.write(text)
    sys.stdout.write(text)


def run(cmd: list[str], t: int = 120) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, capture_output=True, text=True, timeout=t)


def holders() -> list[str]:
    """Processes that may hold J-Links (JLink*, gdb servers, nrfutil device ops; not the VS Code hotplug lister)."""
    out = []
    for p in Path("/proc").iterdir():
        if not p.name.isdigit():
            continue
        try:
            a = (p / "cmdline").read_bytes().replace(b"\0", b" ").decode(errors="replace").strip()
        except OSError:
            continue
        if re.search(r"JLink(Exe|GDBServer|RTTLogger|RTTClient)|nrfutil-device .*(program|reset|read|erase|recover)", a) \
                and "--hotplug" not in a and int(p.name) != os.getpid():
            out.append(f"{p.name} {a}")
    return out


def check(tag: str) -> bool:
    ts = time.strftime("%Y-%m-%d %H:%M:%S")
    log(f"{tag}.log", f"=== pre-flash check {ts}\n")
    h = holders()
    log(f"{tag}.log", f"J-Link holders: {h if h else 'none'}\n")
    if h:
        log(f"{tag}.log", "STOP: another process holds a J-Link (stop it first)\n")
        return False
    r = run(["nrfutil", "device", "list"], 60)
    blk = [b for b in r.stdout.split("\n\n") if b.strip().splitlines() and b.strip().splitlines()[0].strip() == SN]
    log(f"{tag}.log", "nrfutil device list (this probe):\n" + (blk[0] if blk else "NOT FOUND") + "\n")
    if not blk or BOARD not in blk[0]:
        log(f"{tag}.log", f"STOP: J-Link {SN} / {BOARD} not found\n")
        return False
    cmd = LOG / "ficr.jlink"
    cmd.write_text("connect\nmem32 0x0FFFE010 2\nexit\n")
    r = run(["JLinkExe", "-NoGui", "1", "-USB", SN, "-Device", "CORTEX-M33", "-If", "SWD", "-Speed", "4000",
             "-JLinkScriptFile", str(NOHALT), "-CommandFile", str(cmd)], 60)
    m = re.search(r"0FFFE010 = ([0-9A-F]{8}) ([0-9A-F]{8})", r.stdout)
    log(f"{tag}.log", "JLinkExe -USB %s mem32 0x0FFFE010 2 -> %s\n" % (SN, m.group(0) if m else "NO READ"))
    if not m or (m.group(1), m.group(2)) != DEVICEID:
        log(f"{tag}.log", f"STOP: FICR DEVICEID mismatch (expected {DEVICEID[0]} {DEVICEID[1]})\n")
        (LOG / f"{tag}_jlink_raw.log").write_text(r.stdout + r.stderr)
        return False
    log(f"{tag}.log", f"CHECK OK: J-Link {SN}, {BOARD}, DEVICEID 0000EEA1 FC44B55F\n")
    return True


def hex_ranges(path: Path):
    from intelhex import IntelHex
    return IntelHex(str(path)).segments()


def flash(hexfile: Path) -> int:
    tag = "flash_" + time.strftime("%m%d_%H%M%S")
    md5 = hashlib.md5(hexfile.read_bytes()).hexdigest()
    segs = hex_ranges(hexfile)
    log(f"{tag}.log", f"image {hexfile}\nmd5 {md5}\nranges " +
        ", ".join(f"0x{a:08X}-0x{b:08X}" for a, b in segs) + "\n")
    if any(a < APP_LO or b > APP_HI for a, b in segs):
        log(f"{tag}.log", "STOP: image touches memory outside the cpuapp code area\n")
        return 2
    if not check(tag):
        return 2
    prog = ["nrfutil", "device", "program", "--serial-number", SN, "--family", "nrf54h", "--core", "application",
            "--firmware", str(hexfile), "--options",
            "chip_erase_mode=ERASE_RANGES_TOUCHED_BY_FIRMWARE,verify=VERIFY_READ,reset=RESET_NONE"]
    log(f"{tag}.log", "$ " + " ".join(prog) + "\n")
    r = run(prog, 300)
    log(f"{tag}.log", r.stdout + r.stderr + f"RC={r.returncode}\n")
    if r.returncode:
        log(f"{tag}.log", "STOP: program failed; no further action (no recover / erase)\n")
        return 1
    rst = ["nrfutil", "device", "reset", "--serial-number", SN, "--family", "nrf54h"]
    log(f"{tag}.log", "$ " + " ".join(rst) + "\n")
    r = run(rst, 120)
    log(f"{tag}.log", r.stdout + r.stderr + f"RC={r.returncode}\n")
    return r.returncode


def rtt(elf: Path, secs: int, out: Path) -> int:
    at = next(l.split()[0] for l in run([NM, str(elf)]).stdout.splitlines() if l.endswith(" _SEGGER_RTT"))
    h = holders()
    if h:
        print("STOP: J-Link holders:", h)
        return 2
    gl = open(str(out) + ".gdbs", "w")
    g = subprocess.Popen(["JLinkGDBServerCLExe", "-device", "CORTEX-M33", "-if", "SWD", "-speed", "4000",
                          "-select", f"USB={SN}", "-jlinkscriptfile", str(NOHALT), "-nohalt", "-noir", "-silent",
                          "-port", "2531", "-swoport", "2532", "-telnetport", "2533", "-RTTTelnetPort", "19231"],
                         stdout=gl, stderr=subprocess.STDOUT)
    try:
        time.sleep(5)
        s = socket.create_connection(("localhost", 19231), timeout=10)
        s.sendall(f"$$SEGGER_TELNET_ConfigStr=SetRTTAddr;0x{at}$$".encode())
        s.settimeout(1.0)
        t_end = time.time() + secs
        with open(out, "wb") as f:
            while time.time() < t_end:
                try:
                    d = s.recv(4096)
                    if not d:
                        break
                    f.write(d)
                    f.flush()
                except socket.timeout:
                    pass
        s.close()
    finally:
        g.send_signal(signal.SIGTERM)
        try:
            g.wait(10)
        except subprocess.TimeoutExpired:
            g.kill()
            g.wait(5)
    print(f"{out}: {out.stat().st_size} B, RTT block 0x{at}")
    return 0


def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    if a[0] == "check":
        return 0 if check("check_" + time.strftime("%m%d_%H%M%S")) else 2
    if a[0] == "flash" and len(a) == 2:
        return flash(Path(a[1]).resolve())
    if a[0] == "rtt" and len(a) == 4:
        return rtt(Path(a[1]), int(a[2]), Path(a[3]))
    sys.exit(__doc__)


if __name__ == "__main__":
    assert SN not in FORBIDDEN
    sys.exit(main())
