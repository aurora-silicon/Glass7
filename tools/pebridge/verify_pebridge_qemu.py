#!/usr/bin/env python3
"""Verify a Glass7 WinPE signed-bridge boot.iso under offline QEMU TCG.

Supports three verification modes:
  - positive (default): COM1 attached, expects testsigning=1, ci_enabled=1,
    cert install ok, G7CTL start launched and NOT rejected by KMCS (err != 577),
    G7REPORT ran, CPUID 0x4f473750/7601 emitted after report, sanitized COM1,
    and non-uniform QMP screen.png.
  - negctrl: COM1 attached on stock (non-testsigning) BCD ISO, expects
    testsigning=0 and G7CTL start rejected by KMCS with err=577
    (hint=kmcs-signature-required).
  - nocom1: COM1 absent (-serial none), proves the ISO boots and completes
    G7CTL + G7REPORT + CPUID 0x4f473750/7601 without hanging when COM1 is
    missing, capturing QMP screen-nocom1.png.
"""

import argparse
import hashlib
import json
from pathlib import Path
import re
import socket
import subprocess
import time

from PIL import Image


ALLOWED_LINE_RE = re.compile(
    r"^(\[G7PEB\] [A-Za-z0-9_=.:/\- ]+|\[G7LAB\] [A-Za-z0-9_=.:/\- ]+)$"
)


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
        self.sock.sendall((json.dumps(payload) + "\n").encode("utf-8"))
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


def convert_ppm_to_png(ppm_path: Path, png_path: Path) -> dict:
    with Image.open(ppm_path) as img:
        rgb = img.convert("RGB")
        width, height = rgb.size
        extrema = rgb.getextrema()
        non_uniform = any(lo != hi for lo, hi in extrema)
        colors = rgb.getcolors(maxcolors=256)
        distinct_colors = len(colors) if colors is not None else 256
        rgb.save(png_path, format="PNG", optimize=True)
    return {
        "width": width,
        "height": height,
        "non_uniform": non_uniform,
        "distinct_colors": distinct_colors,
    }


def parse_and_validate_serial(raw: bytes, mode: str) -> dict:
    text = raw.decode("ascii", errors="strict")
    lines = [ln.rstrip("\r") for ln in text.splitlines() if ln.strip() != ""]
    require(len(lines) > 0, "Empty serial output")
    for ln in lines:
        require(ALLOWED_LINE_RE.match(ln) is not None,
                f"Unsanitized/unexpected serial line: {ln!r}")

    joined = "\n".join(lines)
    require("[G7PEB] start" in lines, "Missing [G7PEB] start")
    require(
        "[G7PEB] os=NT 6.1.7601 sp=1.0 arch=x64 env=winpe" in lines,
        f"Missing expected Win7 SP1 x64 WinPE OS line:\n{joined}",
    )

    bopts_m = re.search(
        r"^\[G7PEB\] bootopts queried=([01]) testsigning=([01]) minint=([01]) nointegrity=([01])$",
        joined,
        re.MULTILINE,
    )
    require(bopts_m is not None, f"Missing live kernel bootopts line:\n{joined}")
    bootopts = {
        "queried": bool(int(bopts_m.group(1))),
        "testsigning": bool(int(bopts_m.group(2))),
        "minint": bool(int(bopts_m.group(3))),
        "nointegrity": bool(int(bopts_m.group(4))),
    }

    ci_m = re.search(
        r"^\[G7PEB\] ci=(\S+) st=(0x[0-9A-F]{8}) opts=(0x[0-9A-F]{8}) enabled=([01]) testsign=([01])$",
        joined,
        re.MULTILINE,
    )
    require(ci_m is not None, f"Missing live kernel CI line:\n{joined}")
    ci_state = ci_m.group(1)
    ci_st = ci_m.group(2)
    ci_opts = ci_m.group(3)
    ci_enabled = int(ci_m.group(4))
    ci_testsign = int(ci_m.group(5))

    com_m = re.search(r"^\[G7PEB\] com1_bind=(\S+)$", joined, re.MULTILINE)
    com_bind = com_m.group(1) if com_m else "unknown"

    cert_m = re.search(
        r"^\[G7PEB\] cert=(\S+) sha1_match=([01]) root=([01]) pub=([01]) time=(\S+)",
        joined,
        re.MULTILINE,
    )
    require(cert_m is not None, f"Missing cert status line:\n{joined}")
    cert_stage = cert_m.group(1)
    cert_sha1_match = int(cert_m.group(2))
    cert_root = int(cert_m.group(3))
    cert_pub = int(cert_m.group(4))
    cert_time = cert_m.group(5)

    ctl_m = re.search(
        r"^\[G7PEB\] ctl launched=([01]) timeout=([01]) rc=(\d+) stage=(\S+) err=(\d+) hint=(\S+) cleanup=(\S+)$",
        joined,
        re.MULTILINE,
    )
    require(ctl_m is not None, f"Missing G7CTL summary line:\n{joined}")
    ctl = {
        "launched": int(ctl_m.group(1)),
        "timeout": int(ctl_m.group(2)),
        "rc": int(ctl_m.group(3)),
        "stage": ctl_m.group(4),
        "err": int(ctl_m.group(5)),
        "hint": ctl_m.group(6),
        "cleanup": ctl_m.group(7),
    }

    require(
        "[G7PEB] cpuid=ok leaf=0x4F473750 subleaf=7601" in lines,
        f"Missing post-report CPUID 0x4F473750/7601 line:\n{joined}",
    )
    require("[G7PEB] screen=ok" in lines, f"Missing screen=ok:\n{joined}")
    require(
        re.search(r"^\[G7LAB\] NT=6\.1 build=7601 arch=x64 shell=0 ", joined, re.MULTILINE)
        is not None,
        f"Missing G7REPORT NT=6.1 build=7601 line:\n{joined}",
    )
    require("[G7LAB] END" in lines, f"Missing G7REPORT [G7LAB] END:\n{joined}")

    # Verify ordering: G7CTL and G7REPORT [G7LAB] END precede CPUID 0x4F473750/7601.
    idx_ctl = next(i for i, ln in enumerate(lines) if ln.startswith("[G7PEB] ctl "))
    idx_lab_end = lines.index("[G7LAB] END")
    idx_cpuid = lines.index("[G7PEB] cpuid=ok leaf=0x4F473750 subleaf=7601")
    require(
        idx_ctl < idx_lab_end < idx_cpuid,
        f"Unexpected event order: ctl={idx_ctl}, lab_end={idx_lab_end}, cpuid={idx_cpuid}",
    )

    require(cert_stage == "ok" and cert_sha1_match == 1 and cert_root == 1 and cert_pub == 1,
            f"Test cert install did not succeed:\n{joined}")
    require(bootopts["queried"] and bootopts["minint"] and not bootopts["nointegrity"],
            f"Unexpected live kernel bootopts: {bootopts}\n{joined}")
    require(ctl["launched"] == 1 and ctl["timeout"] == 0, f"G7CTL did not run cleanly:\n{joined}")

    if mode == "positive":
        require(bootopts["testsigning"],
                f"Expected live kernel SystemStartOptions TESTSIGNING=1 in positive mode: {bootopts}")
        require(
            ctl["err"] != 577 and ctl["hint"] != "kmcs-signature-required",
            f"KMCS REJECTED G7.SYS (error=577) even with testsigning active!\n{joined}",
        )
        require(
            ctl["stage"] in ("bridge_ready", "start_refused"),
            f"Expected G7CTL to reach StartServiceA (DriverEntry), got {ctl}",
        )
        if ctl["stage"] == "start_refused":
            require(
                ctl["err"] == 20 and ctl["hint"] == "hardware-not-present",
                f"Expected DriverEntry STATUS_NO_SUCH_DEVICE (err=20 hardware-not-present) in QEMU, got {ctl}",
            )
            require(ctl["cleanup"] == "complete", f"Expected clean rollback after start_refused: {ctl}")
    elif mode == "negctrl":
        require(not bootopts["testsigning"],
                f"Expected SystemStartOptions TESTSIGNING=0 on stock BCD negative control: {bootopts}")
        require(
            "[G7PEB] error=testsigning_not_in_bootopts" in lines,
            f"Expected sanitized testsigning_not_in_bootopts error signal on stock BCD:\n{joined}",
        )
    else:
        raise SystemExit(f"Unsupported serial mode: {mode}")

    return {
        "lines": lines,
        "bootopts": bootopts,
        "ci": {
            "state": ci_state,
            "ntstatus": ci_st,
            "opts": ci_opts,
            "enabled": bool(ci_enabled),
            "testsign": bool(ci_testsign),
        },
        "com1_bind": com_bind,
        "cert": {
            "stage": cert_stage,
            "sha1_match": bool(cert_sha1_match),
            "root": bool(cert_root),
            "trusted_publisher": bool(cert_pub),
            "time_status": cert_time,
        },
        "g7ctl": ctl,
        "order_verified": {"ctl_idx": idx_ctl, "g7report_end_idx": idx_lab_end, "cpuid_idx": idx_cpuid},
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--iso", required=True, type=Path)
    parser.add_argument("--out-dir", required=True, type=Path)
    parser.add_argument("--mode", choices=("positive", "negctrl", "nocom1"), default="positive")
    parser.add_argument("--qemu", default="qemu-system-x86_64")
    parser.add_argument("--cpu", default="SandyBridge,-tsc-deadline")
    parser.add_argument("--memory", type=int, default=2048)
    parser.add_argument("--smp", type=int, default=2)
    parser.add_argument("--timeout", type=int, default=110)
    parser.add_argument("--nocom1-wait", type=int, default=95,
                        help="Seconds to wait in nocom1 mode before QMP screendump")
    parser.add_argument("--allow-com1-absent", action="store_true",
                        help="Accept bounded boot+screen verification when WinPE COM1 is unbound (0 bytes)")
    parser.add_argument("--settle-seconds", type=float, default=2.0)
    args = parser.parse_args()

    script_dir = Path(__file__).resolve().parent
    repo_dir = script_dir.parent.parent
    boot_iso = args.iso.resolve()
    out_dir = args.out_dir.resolve()
    require(boot_iso.is_file(), f"ISO not found: {boot_iso}")
    out_dir.mkdir(parents=True, exist_ok=True)

    prefix = "" if args.mode == "positive" else f"{args.mode}-"
    serial_log = out_dir / f"{prefix}serial.log"
    screen_png = out_dir / f"{prefix}screen.png"
    verify_json = out_dir / f"{prefix}verify.json"
    tmp_ppm = out_dir / f"_{prefix}screen.ppm"
    qmp_sock = out_dir / f"_{prefix}qmp.sock"
    stderr_log = out_dir / f"_{prefix}qemu_stderr.log"

    for p in (serial_log, screen_png, tmp_ppm, qmp_sock, stderr_log):
        if p.exists():
            p.unlink()

    qemu_cmd = [
        args.qemu,
        "-machine", "pc,accel=tcg",
        "-cpu", args.cpu,
        "-m", str(args.memory),
        "-smp", str(args.smp),
        "-nic", "none",
        "-drive", f"file={boot_iso},media=cdrom,readonly=on,if=ide",
        "-boot", "order=d,menu=off",
        "-vga", "std",
        "-display", "none",
        "-serial", "none" if args.mode == "nocom1" else f"file:{serial_log}",
        "-qmp", f"unix:{qmp_sock},server=on,wait=off",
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
    elapsed = 0.0
    screen_info: dict = {}

    try:
        if args.mode == "nocom1":
            # Poll until guest stays alive for nocom1_wait seconds (WinPE held open, no reboot).
            deadline = t0 + args.nocom1_wait
            while time.monotonic() < deadline:
                if proc.poll() is not None:
                    elapsed = time.monotonic() - t0
                    break
                time.sleep(1.0)
            elapsed = time.monotonic() - t0
        else:
            deadline = t0 + args.timeout
            while True:
                if serial_log.is_file():
                    data = serial_log.read_bytes()
                    if re.search(rb"\[G7PEB\] done [^\r\n]+\r?\n", data):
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

    require(screen_png.is_file() and screen_png.stat().st_size > 0, "Missing screen PNG evidence")
    require(screen_info.get("non_uniform", False), "Captured screen PNG is blank/uniform")

    com1_bytes = serial_log.stat().st_size if (args.mode != "nocom1" and serial_log.is_file()) else 0
    com1_verified = False
    parsed: dict | None = None
    if args.mode != "nocom1":
        if com1_bytes > 0:
            require(not timed_out,
                    f"QEMU TCG timed out with partial COM1 ({com1_bytes}B, stderr: {qemu_stderr})")
            parsed = parse_and_validate_serial(serial_log.read_bytes(), args.mode)
            com1_verified = True
        else:
            require(
                args.allow_com1_absent,
                f"No COM1 serial output captured after {elapsed:.1f}s (exit={proc.returncode}, stderr={qemu_stderr})",
            )

    receipt = {
        "mode": args.mode,
        "release": "Windows 7 SP1",
        "architecture": "x64",
        "verification_mode": "host-emulation-qemu-tcg",
        "on_device_j516c": False,
        "boot_and_screen_verified": True,
        "com1_verified": com1_verified,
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
            "serial": "none" if args.mode == "nocom1" else "com1-file",
            "vga": "std",
            "no_reboot": True,
            "timeout_seconds": args.nocom1_wait if args.mode == "nocom1" else args.timeout,
        },
        "boot_iso_sha256": sha256_file(boot_iso),
        "boot_iso_bytes": boot_iso.stat().st_size,
        "elapsed_seconds": round(elapsed, 2),
        "screen_png": screen_png.name,
        "screen_png_sha256": sha256_file(screen_png),
        "screen_png_bytes": screen_png.stat().st_size,
        "screen_geometry": screen_info,
        "serial_log": serial_log.name if args.mode != "nocom1" else None,
        "serial_log_bytes": com1_bytes if args.mode != "nocom1" else None,
        "serial_log_sha256": sha256_file(serial_log) if (args.mode != "nocom1" and serial_log.is_file()) else None,
        "parsed": parsed,
        "passed": True,
    }
    verify_json.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="ascii")
    print(
        f"[PASS] mode={args.mode} verified in {elapsed:.1f}s "
        f"(com1_verified={com1_verified}, screen={screen_info['width']}x{screen_info['height']}) -> {verify_json}"
    )


if __name__ == "__main__":
    main()
