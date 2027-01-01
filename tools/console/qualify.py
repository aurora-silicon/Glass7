"""Exercise Windows COM1 with the native CSM+Metal lab or a QEMU control."""
import argparse
from hashlib import file_digest
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import select
import time

import g7console


def digest(path):
    with path.open("rb") as src:
        return file_digest(src, "sha256").hexdigest()


def exercise(fd, cpus):
    results = []
    def sample(name, timeout=15):
        reply = g7console.request(fd, name, timeout)
        results.append(reply)
        print(json.dumps(reply), flush=True)
        return reply["fields"]

    limit = time.monotonic() + 390
    while time.monotonic() < limit:
        try:
            if sample("ping", 3) != {"protocol": 1, "build": 7601}:
                raise ValueError("unexpected Windows build or console version")
            break
        except TimeoutError:
            pass
    else:
        raise TimeoutError("Windows COM1 did not answer")

    # A dropped or corrupted exit command must not terminate the console.
    # Queue a split, valid but unknown command to prove resynchronization.
    os.write(fd, b"!" * 64 + b"\nG7?00000000 done 00000000\n")
    split = g7console.frame(b"G7?00000000 invalid")
    os.write(fd, split[:9])
    time.sleep(0.25)
    os.write(fd, split[9:])
    expected = g7console.frame(b"G7!00000000 unknown=1")
    data = bytearray()
    until = time.monotonic() + 12
    while expected not in data and len(data) < 1024 and time.monotonic() < until:
        if not select.select([fd], [], [], 1)[0]:
            continue
        part = os.read(fd, 512)
        if not part:
            break
        data.extend(part)
    if expected not in data:
        raise ValueError("serial recovery failed")
    limit = time.monotonic() + 90
    while time.monotonic() < limit:
        status = sample("status")
        if status["build"] != 7601 or status["cpus"] != cpus:
            raise ValueError("wrong guest topology")
        if status["shell"] and not status["folder"]:
            break
        time.sleep(2)
    else:
        raise TimeoutError("no responsive desktop")
    load = sample("load")
    if not 0 <= load["user_pct"] <= load["busy_pct"] <= 100:
        raise ValueError("invalid guest load")
    storage = sample("storage")
    if storage.get("disk0") != 1 or any(storage.get(k) not in (0, 1) for k in ("disk1", "cdrom0")):
        raise ValueError("guest storage enumeration failed")
    for channel in ("system", "application"):
        events = sample(channel)
        if "log_error" in events or not 0 < events["checked"] <= 256:
            raise ValueError(f"{channel} event log unavailable or empty on the lab image")
        issues = events["errors"] + events["warnings"]
        if issues > events["checked"] or bool(issues) != bool(events["record"]):
            raise ValueError(f"inconsistent {channel} event counts")
    # During first logon the taskbar can stop responding briefly after it
    # first reports ready. Only busy=1 guarantees no launch was attempted.
    deadline = time.monotonic() + 15
    while True:
        folder = sample("folder", 125)
        if folder != {"busy": 1}:
            break
        if time.monotonic() >= deadline or sample("status")["folder"]:
            raise RuntimeError("desktop busy or folder already open")
        time.sleep(1)
    if not (folder.get("closed") and 0 < folder["visible_ms"] <= folder["view_ms"]):
        raise ValueError("folder view did not respond and close")
    status = sample("status")
    if not status["shell"] or status["folder"] or not sample("done")["done"]:
        raise ValueError("guest did not return to desktop")
    return results


def read_display(link, out, cpus):
    """Require a live XDDM desktop, the requested modes and a clean guest exit."""
    wire = bytearray()
    deadline = time.monotonic() + 480
    with (out / "private.com").open("xb") as serial:
        while b"GLASS7_RUN_END RC=0" not in wire:
            if len(wire) > 32768 or time.monotonic() >= deadline:
                raise RuntimeError("missing display qualification result")
            link.settimeout(max(1, deadline - time.monotonic()))
            chunk = link.recv(1024)
            if not chunk:
                raise RuntimeError("guest disconnected before completing display qualification")
            serial.write(chunk)
            serial.flush()
            wire.extend(chunk)
            if b"[G7VBE] result=FAIL" in wire:
                raise RuntimeError("guest failed display qualification")
    return display_result(wire, cpus)


def display_result(wire, cpus):
    """Apply the same guest checks to a socket or the supervised USB serial log."""
    text = wire.decode("ascii", "replace").replace("\r", "")
    if "[G7VBE] result=FAIL" in text or "GLASS7_RUN_END RC=0" not in text:
        raise ValueError("display qualification failed or did not finish")
    header, *probes = text.split("[G7VBE] max_width=")
    targets = [[1280, 800], [1728, 1117], [1920, 1080]]
    required = {"[G7VBE] stage=verify", "OS_EDITION=WIN7_X64", "OS_BUILD=7601", "OS_SP_MAJOR=1",
                f"[G7VBE] cpus={cpus}", "CDS_TEST_STATUS=DISP_CHANGE_SUCCESSFUL",
                "OS_NATIVE_ARCH=AMD64", "SAFE_MODE=0", "PCI_1234_1111_SERVICE=G7VBE",
                "INSTALLED_DISPLAY_DRIVERS=G7DISP", "DISPLAY_DRIVER_CLASS=GLASS7_VBE_XDDM"}
    if not required.issubset(header.splitlines()) or len(probes) != len(targets) or \
            not re.search(r"STATE\s*:\s*4\s+RUNNING", header) or "[G7VBE] result=PASS" not in probes[-1]:
        raise ValueError("wrong display stack or incomplete mode tests")
    modes = []
    for probe in probes:
        fields = dict(line.split("=", 1) for line in probe.splitlines() if "=" in line)
        expected = dict(LIVE_BPP="32", READBACK_POINTS_PASSED="5", READBACK_POINTS_TOTAL="5",
                        READBACK_OVERLAP_MOVES="4",
                        RESTORED="YES", PERSISTED="NO", REGISTRY_UNCHANGED="YES", RESULT="PASS")
        if not expected.items() <= fields.items():
            raise ValueError("failed GDI readback or restore")
        modes.append([int(fields["LIVE_W"]), int(fields["LIVE_H"])])
    if modes != targets:
        raise ValueError(f"wrong live modes {modes}, expected {targets}")
    return dict(driver="GLASS7_VBE_XDDM", modes=modes, bpp=32, gdi_points_per_mode=5,
                overlapping_copies_per_mode=4, dry_runs=header.count("CDS_TEST_STATUS="),
                restored=True)


def run(image, bench, cpus, out, vbe=False):
    image = image.absolute()
    if image.is_symlink() or not image.is_file() or image.stat().st_mode & 0o222:
        raise ValueError("use a read-only disposable raw image")
    out.mkdir(mode=0o700)
    evidence = {"image_sha256": digest(image), "guest": "Windows 7 SP1 x64",
                "backend": "Glass7-Metal" if bench else "QEMU", "hardware_boot": False}
    link, guest = socket.socketpair()
    with link, guest, (out / "private.log").open("xb") as log:
        env = dict(os.environ, G7_LAB_FD=str(guest.fileno()))
        if bench:
            bench = bench.resolve()
            evidence.update(bench_sha256=digest(bench), shader_sha256=digest(bench.with_name("g7_present.metal")))
            command = [bench, "--mode", "bios", "--hdd-cow", image, "--boot-order", "hdd",
                       "--no-periph", "--cpus", str(cpus), "--ram", "2048", "--max-secs", "630"]
        else:
            command = ["qemu-system-x86_64", "-no-user-config", "-cpu", "Westmere",
                       "-machine", "pc,accel=tcg,usb=off", "-m", "2048", "-smp", str(cpus),
                       "-vga", "std", "-nic", "none", "-no-reboot", "-display", "none",
                       "-monitor", "none", "-chardev", f"socket,id=com,fd={guest.fileno()}",
                       "-serial", "chardev:com", "-drive",
                       f"file={str(image).replace(',', ',,')},format=raw,snapshot=on,if=ide,index=0"]
        proc = subprocess.Popen(command, cwd=bench.parent if bench else out, pass_fds=(guest.fileno(),),
                                env=env, stdin=subprocess.DEVNULL, stdout=log, stderr=log)
        guest.close()
        try:
            if vbe:
                evidence["display"] = read_display(link, out, cpus)
            else:
                evidence["transactions"] = exercise(link.fileno(), cpus)
                link.settimeout(60)
                tail = bytearray()
                while len(tail) < 2048 and b"[G7CON] END rc=0" not in tail:
                    chunk = link.recv(512)
                    if not chunk:
                        break
                    tail.extend(chunk)
                if b"[G7CON] END rc=0" not in tail:
                    raise RuntimeError("no clean guest close marker")
            # The 16-way translated guest can spend over two minutes
            # stopping services after a successful display probe. The
            # bench's own 630-second limit still rejects a stalled guest.
            if proc.wait(timeout=240 if vbe and bench and cpus == 16 else 130):
                raise RuntimeError("emulator failure")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    if bench:
        data = (out / "private.log").read_bytes()
        if vbe:
            for w, h in evidence["display"]["modes"]:
                if f"[G7GPU] verified GDI pattern {w}x{h}\n".encode() not in data:
                    raise ValueError(f"missing independent verification of {w}x{h} scanout")
            evidence["display"]["metal_pattern_verified"] = True
        matches = re.findall(rb"\[G7GPU\] (frames=\d+ partial=\d+ skipped=\d+ verified=\d+ pixels=\d+ gpu_ns=\d+)", data)
        if not matches:
            raise ValueError("missing GPU readback")
        counts = dict(item.split("=") for item in matches[-1].decode().split())
        evidence["metal"] = {k: int(v) for k, v in counts.items()}
        if not all(evidence["metal"].values()):
            raise ValueError("incomplete GPU presentation coverage")
    if digest(image) != evidence["image_sha256"]:
        raise ValueError("changed disk image")
    evidence.update(clean_exit=True, image_unchanged=True, cpus=cpus)
    if not vbe:
        evidence["serial_recovery"] = True
    (out / "receipt.json").write_text(json.dumps(evidence, indent=2) + "\n")


if __name__ == "__main__":
    os.umask(0o077)
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--image", type=Path, required=True)
    p.add_argument("--bench", type=Path, help="build_host.py executable, omit for QEMU")
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--cpus", type=int, choices=(2, 16), required=True)
    p.add_argument("--vbe", action="store_true", help="check a post-install G7VBE lab disk instead of the console")
    args = p.parse_args()
    run(args.image, args.bench, args.cpus, args.out, args.vbe)
