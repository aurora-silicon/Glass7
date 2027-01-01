"""Supervise a volatile J516c disk, desktop or PCnet PE test. Cannot restart the Mac."""
import argparse
import json
import os
from pathlib import Path
import re
import time

from receipt import (BUILDS, bridge_signals, desktop_failure, desktop_signals, digest,
                     disk_signals, fans_released, require)

SAMPLE = re.compile(rb"\[CSM-POWER\] seq=(\d+) mask=([0-9a-fA-F]+).*?hot=(\d+) pack=(\d+) rpm=(\d+),(\d+)")
CLOSED = b"[CSM-POWER] close ack=1"
RELEASED = b"HV: CSM fan release verified"
FAILED = b"HV: CSM fan release unconfirmed"


def load(path):
    return path.read_bytes() if path.is_file() else b""


def supervise(run, target, budget, expect_dhcp=False, pcnet_pe=False, nvme=False):
    profile = json.loads((run / "profile.json").read_bytes())
    manifest = json.loads((run / "manifest.json").read_bytes())
    validated = json.loads((run / "validate.json").read_bytes())
    pid = int((run / "pid").read_text())
    require(pid > 1 and run.stat().st_uid == os.getuid() and not run.stat().st_mode & 0o077
            and not (run / "release.json").exists(), "need a fresh private run")
    inventory = {"glass7.iso" if pcnet_pe else "glass7.hdd", "tpmtfw-j516c.bin"}
    if nvme:
        disk = json.loads((run / "disk.json").read_bytes())
        require(target == "win7" and not pcnet_pe and not expect_dhcp and
                set(disk) == {"glass7.hdd"} and re.fullmatch("[a-f0-9]{64}", disk["glass7.hdd"]) and
                json.loads((run / "smp.json").read_bytes()) ==
                {"physical_cpus": 16, "hw_mmu": True, "serial_exit": True},
                "expected the offline 16-core Glass7 NVMe profile")
        inventory.remove("glass7.hdd")
    disk_check = target == "bootcheck"
    require(not disk_check or not (pcnet_pe or expect_dhcp), "synthetic disk requires an offline run")
    build = None if disk_check else BUILDS[target][1]
    if pcnet_pe:
        info = json.loads((run / "image.json").read_bytes())
        inputs = json.loads((run / "inputs.json").read_bytes())
        require(info.get("target") == target + "-pebridge" and info.get("pcnet") is True
                and info["boot_iso_sha256"] == inputs["glass7.iso"], "wrong PCnet PE image")
        expect_dhcp = True
    if expect_dhcp:
        overlay = json.loads((run / "overlay.json").read_bytes())
        host = overlay["host"]
        require(overlay.get("schema") == "glass7.firmware.radio.v1" and
                host.get("nic") == ("pcnet" if pcnet_pe else "e1000") and host.get("boot_join") is True and
                host.get("readonly_control") is True and host.get("dhcp_only_datapath") is True and
                host.get("uploads_enabled") is False and host.get("captures_enabled") is False and
                (run / "serve/g9join.buf").read_bytes() == bytes(80),
                "expected the restricted onboard DHCP configuration")
        inventory.update({"j516wifi.bin", "g9join.buf"})
    require(profile["target"] == {"model": "Mac15,9", "chip_id": "0x6031"}
            and "Live target: Mac15,9 0x6031 0x46" in (run / "identity-after.log").read_text().splitlines()
            and manifest["device"] == "j516c" and not profile["xfer"]["inbox"]
            and Path(profile["xfer"]["serve_dir"]) == run / "serve"
            and {p.name for p in (run / "serve").iterdir()} == inventory
            and validated["combined_sha256"] == digest(run / "mu.fd") == profile["mu"]["sha256"]
            and [v for k, v in manifest["defines"].items() if "_ANS_" in k or k.endswith("_ANS")]
            == ["FALSE"] * 5, "expected a validated J516c session")
    serial, console = run / "boot/guest-serial.bin", run / "boot/console.log"
    markers = []
    if expect_dhcp:
        markers.extend([b"[G9BOOT] link=1 before guest", b"[G9BOOT] DHCPACK for onboard adapter",
                        b"[GXP] Guest used leased IPv4 source (blocked)"])
    if pcnet_pe:
        markers.extend([b"[G7] WinPE x64 user mode build=%d" % build,
                        b"[G7] G7NET lease verified build=%d" % build])
    started = seen = seq = ready = None
    # Firmware logs every sample below sequence 180, then only selected ones.
    # Measure delivery at the host so guest clock pauses remain visible.
    dense_gaps_ms = []
    limit = time.monotonic() + 240
    reason = "timeout"
    while time.monotonic() < limit:
        s, c = load(serial), load(console)
        # A fatal trap returns control to the proxy. Never queue guest
        # keystrokes for a dead session or report a normal release for it.
        require(b"HV: fatal:" not in c, "hypervisor fault, verify CPU exit and fan release separately")
        if not started and b"Volatile CSM boot" not in s:
            require(b"ASSERT [Sec]" not in s, "firmware assertion before CSM startup")
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            raise RuntimeError("USB host exited before verified firmware shutdown") from None
        now = time.monotonic()
        if CLOSED in s:
            reason = "firmware closed"
            break
        if b"[CSM] Starting x86" in s and not started:
            started = now
        samples = SAMPLE.findall(s)
        if samples:
            n, mask, hot, pack, left, right = samples[-1]
            if seen is None:
                limit = now + budget
            if n != seq:
                if seen is not None and int(seq) < int(n) < 180:
                    dense_gaps_ms.append(round((now - seen) * 1000))
                seq, seen = n, now
            if (not int(mask, 16) & 16 or int(hot) >= 925 or int(pack) >= 410
                    or int(hot) >= 910 and not (int(left) or int(right))):
                reason = "cooling guard"
                break
        if ((seen and now - seen > 48) or (not seen and started and now - started > 35)
                or FAILED in c or b"HV: CSM fan boost disarmed" in c or b"[TD] status=" in s):
            reason = "power telemetry fault"
            break
        if any(token in s for token in (b"[G7] source read failed", b"[G7] volatile write pool full")):
            reason = "disk I/O"
            break
        if disk_check:
            if b"[G7LAB] FAIL" in s:
                reason = "disk check failed"
                break
            if seen and disk_signals(s.replace(b"\r", b"")):
                reason = "volatile disk check"
                break
            if (run / "finish").exists():
                reason = "operator stop"
                break
            time.sleep(0.5)
            continue
        failure = desktop_failure(s)
        if failure:
            reason = failure
            break
        if expect_dhcp and any(token in s for token in (b"[G9BOOT] link=0 before guest",
                                                       b"[G9WIFI] DART fault", b"[G9WIFI] DMA drain",
                                                       b"[G9WIFI] quiesce")):
            reason = "radio fault"
            break
        if expect_dhcp and b"[G7LAB] net_done ready=0 " in s and all(desktop_signals(s, target)):
            reason = "guest DHCP check failed"
            break
        if pcnet_pe and any(b"[G7] G7NET " + error in s for error in
                            (b"driver refused", b"certificate error", b"adapter unavailable")):
            reason = "PCnet driver failure"
            break
        driver_ready = (bridge_signals(s.replace(b'\r', b''), build) if pcnet_pe
                        else all(desktop_signals(s, target)))
        if seen and driver_ready and all(tag in s for tag in markers):
            ready = ready or now
            if now - ready >= 6:
                reason = "desktop, driver and DHCP" if expect_dhcp else "desktop and driver"
                if pcnet_pe:
                    reason = "PE, driver and PCnet DHCP"
                break
        if (run / "finish").exists():
            reason = "operator stop"
            break
        time.sleep(0.5)

    print(reason, flush=True)
    if CLOSED not in load(serial):
        tx = run / "bridge/tx"
        os.kill(pid, 0)
        require(b"Volatile CSM boot" in load(serial) and tx.resolve() == tx and tx.is_dir()
                and not any(tx.iterdir()), "cannot establish exclusive volatile session")
        with (tx / "exit.part").open("xb") as f:
            f.write(bytes([0x1d, 0x1d]))
        (tx / "exit.part").rename(tx / "exit.bin")
    for _ in range(250):
        s, c = load(serial), load(console)
        if CLOSED in s and fans_released(s, c):
            break
        time.sleep(0.1)
    require(CLOSED in s and fans_released(s, c),
            "no verified SMC release")
    with (run / "release.json").open("x") as f:
        json.dump(dict(reason=reason, closed=True, manual=b"fan=2 " in s, released=RELEASED in c,
                       initial_power_gaps_ms=dense_gaps_ms,
                       serial_sha256=digest(serial)), f)


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("target", choices=(*BUILDS, "bootcheck"))
    parser.add_argument("--seconds", type=int, default=900)
    network = parser.add_mutually_exclusive_group()
    network.add_argument("--expect-dhcp", action="store_true",
                         help="supervise an already authorized e1000 boot-join session")
    network.add_argument("--pcnet-pe", action="store_true",
                         help="supervise an authorized restricted PCnet PE boot")
    network.add_argument("--nvme", action="store_true",
                         help="supervise an offline Windows 7 run with a local read-only image")
    args = parser.parse_args()
    if not 30 <= args.seconds <= 1800:
        parser.error("expected 30 to 1800 seconds")
    supervise(args.run.resolve(), args.target, args.seconds, args.expect_dhcp, args.pcnet_pe, args.nvme)
