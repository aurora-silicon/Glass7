#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check both channels of a J516c RAM trial running the Windows 7 XDDM probe."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "firmware"))
sys.path.insert(0, str(ROOT / "tools/console"))
from nvme import trial_timing
from qualify import display_result

MODE = re.compile(
    rb"^\[G7GPU\] mode frames=(\d+) partial=\d+ skipped=\d+ verified=(\d+) "
    rb"src=(\d+)x(\d+)\(p=(\d+)\) dst=(\d+)x(\d+)@(\d+),(\d+)\(s=3456\) "
    rb"span=0\+(\d+) px=\d+ hash=[0-9A-Fa-f]{16}\r*$", re.M)
TARGETS = {
    (1280, 800): (3456, 2160, 0, 37),
    (1728, 1117): (3456, 2234, 0, 0),
    (1920, 1080): (3456, 1944, 0, 145),
}


def verify(receipt, previous, console):
    record = trial_timing.report(receipt, previous)
    raw = trial_timing.read_receipt(receipt)
    wire = console.read_bytes()
    if (not raw.startswith(b"G7RAM1 ") or sha256(raw).hexdigest() != record["sha256"] or
            wire.count(b"[G7VBE] stage=") != 1 or wire.count(b"GLASS7_RUN_END") != 1 or
            b"RESULT=FAIL" in wire):
        raise ValueError("expected one complete RAM trial and one Windows verification")
    guest = display_result(wire, 16)
    serial = raw[65536:]
    if (not re.search(rb"\[G7AGX\] mode 4 0 0\r*\n.*\[G7AGX\] compute-pass D1 "
                      rb".*\[G7AGX\] desktop-ready D80 8BA D80\r*\n"
                      rb".*\[G7GPU\] first frames=1 ", serial, re.S) or
            re.search(rb"\[G7GPU\] (abort|fallback-cpu)|\[G7AGX\] idle-fault", serial)):
        raise ValueError("missing GPU startup or fallback during the run")

    # Compare transitions, including the baseline between probes. A periodic
    # statistic alone does not prove the GPU verified a mode switch.
    saved = re.findall(rb"^SAVED_W=(\d+)\r*\nSAVED_H=(\d+)\r*$", wire, re.M)
    if len(saved) != 3 or len(set(saved)) != 1:
        raise ValueError("inconsistent saved mode")
    baseline = tuple(map(int, saved[0]))
    events = list(MODE.finditer(serial))
    modes = []
    last_frame = last_verified = 0
    for event in events:
        frame, verified, w, h, pitch, dw, dh, x, y, rows = map(int, event.groups())
        if (not last_frame < frame or not last_verified < verified <= frame or
                pitch < w or rows != dh):
            raise ValueError("incomplete or out-of-order GPU completion")
        last_frame, last_verified = frame, verified
        if (w, h) in TARGETS and (dw, dh, x, y) != TARGETS[w, h]:
            raise ValueError("wrong fitted panel geometry")
        modes.append((w, h))
    expected = [baseline]
    for w, h in guest["modes"]:
        expected.extend([(w, h), baseline])
    if modes != expected and modes != [*expected, (640, 400)]:
        raise ValueError(f"GPU transitions disagree with Windows: {modes}")
    if not re.search(rb"\[GXPSMP\] parked=15\r*\n.*\[G7AGX\] power-off 0 0 0\r*\n"
                     rb".*\[CSM-POWER\] close ack=1", serial[events[-1].end():], re.S):
        raise ValueError("missing GPU or power shutdown")
    return dict(guest=guest, transitions=modes, last_mode_frame=last_frame,
                last_mode_verified=last_verified, console_sha256=sha256(wire).hexdigest(),
                receipt_sha256=record["sha256"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("receipt", type=Path)
    parser.add_argument("--previous", required=True, type=Path)
    parser.add_argument("--console", required=True, type=Path)
    args = parser.parse_args()
    print(json.dumps(verify(args.receipt, args.previous, args.console), indent=2))
