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


def run(image, bench, cpus, out):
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
            if proc.wait(timeout=130):
                raise RuntimeError("emulator failure")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    if bench:
        data = (out / "private.log").read_bytes()
        matches = re.findall(rb"\[G7GPU\] (frames=\d+ partial=\d+ skipped=\d+ verified=\d+ pixels=\d+ gpu_ns=\d+)", data)
        if not matches:
            raise ValueError("missing GPU readback")
        counts = dict(item.split("=") for item in matches[-1].decode().split())
        evidence["metal"] = {k: int(v) for k, v in counts.items()}
        if not all(evidence["metal"].values()):
            raise ValueError("incomplete GPU presentation coverage")
    if digest(image) != evidence["image_sha256"]:
        raise ValueError("changed disk image")
    evidence.update(serial_recovery=True, clean_exit=True, image_unchanged=True)
    (out / "receipt.json").write_text(json.dumps(evidence, indent=2) + "\n")


if __name__ == "__main__":
    os.umask(0o077)
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--image", type=Path, required=True)
    p.add_argument("--bench", type=Path, help="build_host.py executable, omit for QEMU")
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--cpus", type=int, choices=(2, 16), required=True)
    args = p.parse_args()
    run(args.image, args.bench, args.cpus, args.out)
