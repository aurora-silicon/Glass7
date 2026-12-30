#!/usr/bin/env python3
"""Verify a BIOS x64 WinPE boot.iso under qemu-system-x86_64 TCG without storage/network."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import time

from PIL import Image


EXPECTED = {
    "vista": {
        "release": "Windows Vista SP2",
        "version": "6.0.6002",
        "sp": "2.0",
        "arch": "x64",
    },
    "win7": {
        "release": "Windows 7 SP1",
        "version": "6.1.7601",
        "sp": "1.0",
        "arch": "x64",
    },
    "win81": {
        "release": "Windows 8.1 Update 3",
        "version": "6.3.9600",
        "sp": "0.0",
        "arch": "x64",
    },
}


def require(cond: bool, msg: str) -> None:
    if not cond:
        raise SystemExit(f"ERROR: {msg}")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def first_line(cmd: list[str]) -> str:
    proc = subprocess.run(cmd, text=True, capture_output=True, check=False)
    text = (proc.stdout or proc.stderr or "").strip()
    return text.splitlines()[0] if text else "unknown"


def git_head(repo_dir: Path) -> str:
    proc = subprocess.run(
        ["git", "-C", str(repo_dir), "rev-parse", "HEAD"],
        text=True,
        capture_output=True,
        check=False,
    )
    return proc.stdout.strip() if proc.returncode == 0 else "unknown"


class QmpClient:
    def __init__(self, sock_path: Path, timeout: float = 15.0) -> None:
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        deadline = time.monotonic() + timeout
        while True:
            try:
                self.sock.connect(str(sock_path))
                break
            except OSError:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.1)
        self.rfile = self.sock.makefile("r", encoding="utf-8", newline="\n")
        greeting = self._read_msg()
        require("QMP" in greeting, f"Unexpected QMP greeting: {greeting}")
        resp = self.execute("qmp_capabilities")
        require("return" in resp, f"qmp_capabilities failed: {resp}")

    def _read_msg(self) -> dict:
        line = self.rfile.readline()
        require(bool(line), "QMP socket closed unexpectedly")
        return json.loads(line)

    def execute(self, command: str, arguments: dict | None = None) -> dict:
        payload: dict = {"execute": command}
        if arguments is not None:
            payload["arguments"] = arguments
        raw = (json.dumps(payload) + "\n").encode("utf-8")
        self.sock.sendall(raw)
        while True:
            msg = self._read_msg()
            if "event" in msg:
                continue
            return msg

    def close(self) -> None:
        try:
            self.rfile.close()
        finally:
            self.sock.close()


def validate_serial(raw: bytes, exp: dict) -> list[str]:
    text = raw.decode("ascii", errors="strict")
    lines = [ln.rstrip("\r") for ln in text.splitlines() if ln.strip() != ""]
    expected_lines = [
        "[G7PE] start",
        f"[G7PE] os=NT {exp['version']} sp={exp['sp']} arch={exp['arch']} env=winpe",
        "[G7PE] cpuid=ok",
        "[G7PE] com1=ok",
        "[G7PE] screen=ok",
        "[G7PE] status=PASS",
    ]
    require(
        lines == expected_lines,
        f"Serial output mismatch.\nExpected:\n{expected_lines}\nGot:\n{lines}",
    )
    return lines


def convert_ppm_to_png(ppm_path: Path, png_path: Path) -> dict:
    with Image.open(ppm_path) as img:
        rgb = img.convert("RGB")
        width, height = rgb.size
        extrema = rgb.getextrema()
        non_uniform = any(lo != hi for lo, hi in extrema)
        # Count distinct colors (bounded) as extra sanity check that text rendered.
        colors = rgb.getcolors(maxcolors=256)
        distinct_colors = len(colors) if colors is not None else 256
        rgb.save(png_path, format="PNG", optimize=True)
    return {
        "width": width,
        "height": height,
        "non_uniform": non_uniform,
        "distinct_colors": distinct_colors,
    }


def verify_target(args: argparse.Namespace) -> None:
    exp = EXPECTED[args.target]
    script_dir = Path(__file__).resolve().parent
    repo_dir = script_dir.parent.parent

    work_dir = Path(args.work_dir).resolve()
    boot_iso = Path(args.iso).resolve() if args.iso else (work_dir / "boot.iso")
    require(boot_iso.is_file(), f"boot.iso not found: {boot_iso}")

    serial_log = work_dir / "serial.log"
    screen_png = work_dir / "screen.png"
    verify_json = work_dir / "verify.json"
    tmp_ppm = work_dir / "_screen.ppm"
    qmp_sock = work_dir / "_qmp.sock"
    stderr_log = work_dir / "_qemu_stderr.log"

    for p in (serial_log, screen_png, tmp_ppm, qmp_sock, stderr_log):
        if p.exists():
            p.unlink()

    qemu_cmd = [
        args.qemu,
        "-machine",
        "pc,accel=tcg",
        "-cpu",
        args.cpu,
        "-m",
        str(args.memory),
        "-smp",
        str(args.smp),
        "-nic",
        "none",
        "-drive",
        f"file={boot_iso},media=cdrom,readonly=on,if=ide",
        "-boot",
        "order=d,menu=off",
        "-vga",
        "std",
        "-display",
        "none",
        "-serial",
        f"file:{serial_log}",
        "-qmp",
        f"unix:{qmp_sock},server=on,wait=off",
        "-no-reboot",
    ]

    t0 = time.monotonic()
    with stderr_log.open("wb") as err_f:
        proc = subprocess.Popen(
            qemu_cmd,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=err_f,
        )

    qmp: QmpClient | None = None
    timed_out = False
    passed = False
    elapsed = 0.0
    screen_info: dict = {}
    serial_lines: list[str] = []

    try:
        deadline = t0 + args.timeout
        while True:
            if serial_log.is_file():
                data = serial_log.read_bytes()
                if b"[G7PE] status=PASS\r\n" in data or b"[G7PE] status=FAIL\r\n" in data:
                    elapsed = time.monotonic() - t0
                    break
            if proc.poll() is not None:
                elapsed = time.monotonic() - t0
                break
            if time.monotonic() >= deadline:
                elapsed = time.monotonic() - t0
                timed_out = True
                break
            time.sleep(0.5)

        # Give VGA console a brief moment to flush final lines before screendump.
        if proc.poll() is None:
            time.sleep(args.settle_seconds)
            if qmp_sock.exists():
                qmp = QmpClient(qmp_sock)
                resp = qmp.execute("screendump", {"filename": str(tmp_ppm)})
                require("return" in resp, f"QMP screendump failed: {resp}")
                if tmp_ppm.is_file():
                    screen_info = convert_ppm_to_png(tmp_ppm, screen_png)
                qmp.execute("quit")
                qmp.close()
                qmp = None
            try:
                proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.terminate()
                proc.wait(timeout=10)
    finally:
        if qmp is not None:
            try:
                qmp.close()
            except OSError:
                pass
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)
        for p in (tmp_ppm, qmp_sock):
            if p.exists():
                p.unlink()

    qemu_stderr = stderr_log.read_text(encoding="utf-8", errors="replace").strip() if stderr_log.is_file() else ""
    if stderr_log.exists():
        stderr_log.unlink()

    require(not timed_out, f"QEMU TCG boot timed out after {elapsed:.1f}s (stderr: {qemu_stderr})")
    require(serial_log.is_file() and serial_log.stat().st_size > 0,
            f"No COM1 serial output captured (exit={proc.returncode}, stderr={qemu_stderr})")

    raw_serial = serial_log.read_bytes()
    serial_lines = validate_serial(raw_serial, exp)
    require(screen_png.is_file() and screen_png.stat().st_size > 0, "Missing screen.png evidence")
    require(screen_info.get("non_uniform", False), "Captured screen.png is blank/uniform")
    passed = True

    receipt = {
        "target": args.target,
        "release": exp["release"],
        "architecture": exp["arch"],
        "verification_mode": "host-emulation-qemu-tcg",
        "on_device_j516c": False,
        "glass7_commit": git_head(repo_dir),
        "qemu_version": first_line([args.qemu, "--version"]),
        "qemu_config": {
            "machine": "pc,accel=tcg",
            "cpu": args.cpu,
            "memory_mib": args.memory,
            "smp": args.smp,
            "network": "none",
            "disk_storage": "none",
            "media": "cdrom-readonly",
            "vga": "std",
            "no_reboot": True,
        },
        "boot_iso_sha256": sha256_file(boot_iso),
        "boot_iso_bytes": boot_iso.stat().st_size,
        "boot_elapsed_seconds": round(elapsed, 2),
        "serial_log_sha256": sha256_file(serial_log),
        "serial_log_bytes": serial_log.stat().st_size,
        "serial_markers": serial_lines,
        "screen_png_sha256": sha256_file(screen_png),
        "screen_png_bytes": screen_png.stat().st_size,
        "screen_geometry": screen_info,
        "passed": passed,
    }
    verify_json.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="ascii")
    print(
        f"[PASS] {args.target}: NT {exp['version']} SP{exp['sp']} x64 verified in {elapsed:.1f}s "
        f"(screen={screen_info['width']}x{screen_info['height']}, png={receipt['screen_png_bytes']}B)"
    )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", required=True, choices=sorted(EXPECTED))
    parser.add_argument("--work-dir", required=True, help="Directory with boot.iso and evidence outputs")
    parser.add_argument("--iso", help="Explicit path to boot.iso (defaults to <work-dir>/boot.iso)")
    parser.add_argument("--qemu", default="qemu-system-x86_64", help="QEMU x86_64 binary")
    parser.add_argument("--cpu", default="SandyBridge,-tsc-deadline", help="QEMU TCG CPU model")
    parser.add_argument("--memory", type=int, default=2048, help="Guest RAM in MiB")
    parser.add_argument("--smp", type=int, default=2, help="Guest vCPUs")
    parser.add_argument("--timeout", type=int, default=420, help="Timeout in seconds")
    parser.add_argument("--settle-seconds", type=float, default=2.0,
                        help="Seconds to wait after PASS before screendump")
    args = parser.parse_args()
    verify_target(args)


if __name__ == "__main__":
    main()
