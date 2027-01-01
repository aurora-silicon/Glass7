#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Validate the Windows serial record for either Glass7 graphics setup."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import sys


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def fields(lines, expected):
    values = {}
    for line in lines:
        key, _, value = line.partition("=")
        if key in expected:
            require(key not in values, "duplicate " + key)
            require(value == str(expected[key]), f"unexpected {key}={value}")
            values[key] = expected[key]
    require(values == expected, f"missing {sorted(expected.keys() - values.keys())}")
    return values


def rendering(lines, hosted):
    # Require the actual frame and successful Present for both APIs. Merely
    # creating the device (or getting S_OK from a stub) is insufficient.
    d9 = fields(lines, dict(probe_complete=1, probe_pass=1, probe_tier=4 if hosted else 2,
        wddm_detected=int(hosted), d3d9_system=int(hosted), d3d9_applocal=int(not hosted),
        d3d9_hw_capable=int(hosted), d3d9_sw_fallback=int(not hosted),
        d3d9_ff_px_match=5, d3d9_shader_px_match=2, d3d9ex_px_match=2,
        d3d9_shader_ok=1, d3d9_hal_ok=1, d3d9ex_ok=1,
        d3d9_ff_present_hr="0x00000000", d3d9_shader_present_hr="0x00000000",
        d3d9ex_present_hr="0x00000000"))
    paths = [p for p in ("dxgi", "gdi") if
             f"status=PASS driver=warp present={p} exit_code=0" in lines]
    require(len(paths) == 1 and
            "driver=warp feature_level=10_1 feature_level_hex=0xA100" in lines and
            any(line.startswith(f"present_path={paths[0]} ") and " screen_match=1 " in line
                for line in lines), "expected a visible WARP frame")
    if paths[0] == "dxgi":
        require("window_ok=1 swapchain_hr=0x00000000 swapchain_ok=1 dxgi_present_hr=0x00000000"
                in lines, "DXGI frame was not presented")
    else:
        require(any(line.startswith("present_path=gdi gdi_present_ok=1 ") for line in lines),
                "GDI copy failed")
    hashes = [line.split("frame_hash=")[-1] for line in lines
              if line.startswith("pipeline_map_hr=0x00000000 readback_ok=1 ") and "frame_hash=" in line]
    require(hashes == ["0x8034A70563E2F3CD"], "unexpected WARP frame")
    return dict(d3d9=d9, d3d11=dict(renderer="warp", feature_level="10_1", present=paths[0], visible=True, frame=hashes[0]))


def hosted(directory):
    session = json.loads((directory / "session.json").read_bytes())
    data = (directory / "com1.log").read_bytes()
    host = (directory / "host.log").read_bytes()
    require(session["exit_code"] == 0 and session["media"] and
            session["serial_sha256"] == sha256(data).hexdigest() and
            session["host_sha256"] == sha256(host).hexdigest(), "incomplete or changed boot")
    gpu = re.search(rb"Found device: (Apple M[0-9]+[ A-Za-z]*) \(MoltenVK [^)]*\)", host)
    require(gpu and b"DXVK: " in host, "missing Apple GPU or DXVK")
    # The lab shell also echoes redirected stdout after VERIFY.CMD returns.
    lines = [line.strip() for line in data.decode("ascii").splitlines()]
    require(lines.count("G7AERO end=0") == 1, "missing or repeated completion")
    run = lines[:lines.index("G7AERO end=0")]
    require([l for l in run if l.startswith("G7AERO name=")] ==
            [f"G7AERO name={n} rc=0" for n in ("G7D3D", "G7D11", "G7GLASS")], "probe exit status")
    glass = [l for l in run if l.startswith("G7GLASS ")]
    require(len(glass) == 1 and re.fullmatch(
        r"G7GLASS composition=1 themed=1 opaque=0 red_delta=\d+ blue_delta=\d+ verified=1",
        glass[0]), "live glass check failed")
    adapter = fields(run, dict(dxgi_vendor="0x000015AD", dxgi_device="0x00000405",
        d3d9_vendor="0x000015AD", d3d9_device="0x00000405", d3d9ex_luid_match_kmt=1,
        d3dkmt_umd_dx9=1, wddm_ver=1000, dwm_composed=1, aero_glass_ok=1))
    require(re.search(rb"VMVGA-RESOURCE-LIFETIME [^\n]*dxvk=0x[1-9a-fA-F]", host),
            "missing SVGA3D resources on DXVK")
    return dict(profile="hosted", gpu=gpu[1].decode(), adapter=adapter, glass=glass[0],
                boot=session, **rendering(run, True))


def standalone(path):
    data = path.read_bytes()
    # USB can include the guest loader console before the Windows test.
    begin, end = b"G7D3D begin", b"G7D3D end"
    require(data.count(begin) == data.count(end) == 1, "missing or repeated trial")
    body, _, tail = data.split(begin)[1].partition(end)
    require(b"GLASS7_RUN_END RC=0" in tail, "missing Windows completion")
    lines = [l.strip() for l in body.decode("ascii").splitlines() if l.strip()]
    require(lines and re.fullmatch(r"G7D3D desktop=1 attempts=([1-9]|1[0-8])", lines[0]),
            "missing desktop readiness")
    labels = [l for l in lines if l.startswith("G7D3D probe=")]
    require(labels == ["G7D3D probe=" + n for n in
            ("G7GLASS.EXE", "G7D3D.EXE", "G7D11.EXE", "SW/G7D3D.EXE")], "wrong trial order")
    require([l for l in lines if l.startswith("G7D3D rc=")] ==
            ["G7D3D rc=1"] * 2 + ["G7D3D rc=0"] * 2, "unexpected trial result")
    require("G7GLASS composition=0 themed=1 opaque=1 red_delta=0 blue_delta=0 verified=0" in lines,
            "XDDM baseline changed")
    split = lines.index(labels[2])
    baseline = fields(lines[:split], dict(wddm_detected=0, d3d9_system=1, d3d9_hal_ok=0,
                       d3d9ex_ok=0, probe_tier=1, probe_complete=1))
    return dict(profile="standalone-xddm", serial_sha256=sha256(data).hexdigest(),
                glass=False, inbox=baseline, **rendering(lines[split:], False))


def firmware(path, previous):
    """Require a fresh RAM trial, the G15C presenter and a normal guest reboot."""
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "firmware"))
    from nvme import trial_timing

    record = trial_timing.report(path, previous)
    data = trial_timing.read_receipt(path)
    require(data.startswith(b"G7RAM1 ") and sha256(data).hexdigest() == record["sha256"],
            "expected a consistent RAM-only trial")
    serial = data[65536:]
    milestones = (b"[G7AGX] mode 4 0 0", b"[G7AGX] compute-pass D1 ",
                  b"[G7AGX] desktop-ready D80 8BA D80", b"[G7GPU] first frames=1 ",
                  b"[GXPSMP] parked=15", b"[G7AGX] power-off 0 0 0",
                  b"[CSM-POWER] close ack=1", b"Guest exited: Reason=2 ")
    require(not re.search(rb"\[G7GPU\] (abort|fallback-cpu)|\[G7AGX\] idle-fault", serial),
            "GPU fault or fallback")
    for marker in milestones:
        _, found, serial = serial.partition(marker)
        require(found, f"missing firmware event {marker!r}")
    return dict(sha256=record["sha256"], guest_reboot=True, g15c_presentation=True,
                timed_interval_us=record["timing"]["elapsed_us"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--hosted", type=Path, metavar="BOOT_DIR")
    source.add_argument("--standalone", type=Path, metavar="SERIAL_LOG")
    parser.add_argument("--firmware", type=Path, metavar="J516C_RECEIPT")
    parser.add_argument("--previous", type=Path, metavar="PREBOOT_RECEIPT")
    args = parser.parse_args()
    if bool(args.firmware) != bool(args.previous) or (args.firmware and not args.standalone):
        parser.error("use --firmware and --previous together with --standalone")
    try:
        result = hosted(args.hosted) if args.hosted else standalone(args.standalone)
        if args.firmware:
            result["firmware"] = firmware(args.firmware, args.previous)
    except (OSError, ValueError, KeyError) as error:
        parser.error(str(error))
    print(json.dumps(result, indent=2))
