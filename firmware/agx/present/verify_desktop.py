#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Correlate a fresh J516c RAM trial with successful Windows COM1 replies."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import sys
from zlib import crc32

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from nvme import trial_timing


def verify(receipt, previous, console):
    timing = trial_timing.report(receipt, previous)
    raw = trial_timing.read_receipt(receipt)
    if not raw.startswith(b"G7RAM1 "):
        raise ValueError("expected disposable RAM trial")
    serial = raw[65536:]
    if (not re.search(rb"\[G7AGX\] mode 4 0 0\r*\n.*\[G7AGX\] compute-pass D1 "
                      rb".*\[G7AGX\] desktop-ready D80 8BA D80\r*\n"
                      rb".*\[G7GPU\] first frames=1 ", serial, re.S)
            or re.search(rb"\[G7GPU\] (abort|fallback-cpu)|\[G7AGX\] idle-fault", serial)):
        raise ValueError("missing J516c GPU qualification or CPU fallback")
    last_request = serial.rfind(b"[G7GPU] rx=")
    if last_request < 0 or not re.search(
            rb"\[GXPSMP\] parked=15\r*\n.*\[G7AGX\] power-off 0 [^\n]*\n"
            rb".*\[CSM-POWER\] close ack=1", serial[last_request:], re.S):
        raise ValueError("missing successful GPU shutdown before fan release")
    wire = console.read_bytes()
    rows = [json.loads(line) for line in wire.splitlines()]
    replies = [r for r in rows if "command" in r]
    if (len(replies) < 5 or any("error" in r or "no_load" in r for r in rows)
            or replies[0]["command"] != "ping" or replies[0]["fields"] != dict(build=7601, protocol=1)
            or replies[1]["command"] != "storage"
            or replies[1]["fields"] != dict(disk0=1, disk1=0, cdrom0=0)
            or [r["command"] for r in replies[-3:]] != ["system", "application", "done"]
            or any("checked" not in row["fields"] for row in replies[-3:-1])
            or replies[-1]["fields"].get("done") != 1):
        raise ValueError("incomplete Windows console session")
    # Initial pings can time out before the Windows agent starts. Match the
    # tail ending in the acknowledged done request. A line without its LFs
    # contains 'G7?', 8 tag digits, two spaces, the verb and 8 CRC digits.
    marks = [(int(size), int(frames), int(active), int(check, 16))
             for size, frames, active, check in re.findall(
                 rb"\[G7GPU\] rx=(\d+) frames=(\d+) active=(\d+) check=([a-fA-F0-9]{8})\r*\n", serial)]
    if len(marks) < len(replies) or any(m[0] != 25 for m in marks[:-len(replies)]):
        raise ValueError("incomplete firmware frame counts")
    marks = marks[-len(replies):]
    shell = None
    folders = []
    seen = set()
    for i, (row, (size, frames, active, check)) in enumerate(zip(replies, marks)):
        verb, fields = row["command"], row["fields"]
        tag = row["request_id"]
        if not re.fullmatch("[A-F0-9]{8}", tag) or tag in seen:
            raise ValueError("invalid or repeated console request ID")
        seen.add(tag)
        body = f"G7?{tag} {verb}".encode("ascii")
        line = body + b" %08X" % crc32(body)
        if (size != len(line) or check != crc32(line) or active != 1
                or (i and frames < marks[i - 1][1])):
            raise ValueError(f"request {i} lacks a matching active GPU record")
        if verb == "status" and fields.get("shell") == 1:
            mode = b" src=%dx%d(" % (fields["width"], fields["height"])
            if fields["build"] != 7601 or fields["cpus"] != 16 or mode not in serial:
                raise ValueError("invalid Windows guest")
            if shell is None:
                shell = dict(width=fields["width"], height=fields["height"],
                             tick_ms=fields["tick_ms"], frames=frames)
        if verb != "folder" or fields.get("busy"):
            continue
        after = replies[i + 1]
        if (shell is None or fields.get("closed") != 1 or not fields.get("view_ms")
                or after["command"] != "status" or after["fields"].get("folder") != 0
                or not after["fields"].get("shell") or marks[i + 1][1] <= frames):
            raise ValueError("folder did not complete with a new desktop frame")
        folders.append(dict(view_ms=fields["view_ms"], copies=marks[i + 1][1] - frames))
    if len(folders) != 6:
        raise ValueError("expected six successful Explorer transactions")
    samples = re.findall(rb"\[G7GPU\] us submit=(\d+) verify=(\d+) panel=(\d+)\r*\n"
                         rb"\[G7GPU\] \w+ frames=(\d+) partial=(\d+) skipped=(\d+) ", serial)
    if not samples:
        raise ValueError("missing cumulative presentation timings")
    totals = dict(zip(("submit_us", "verify_us", "panel_us", "frames", "partial", "skipped"),
                      map(int, samples[-1])))
    return dict(target="J516c", guest="Windows 7 SP1 x64, 16 vCPUs",
                previous_sha256=sha256(trial_timing.read_receipt(previous)).hexdigest(),
                console_sha256=sha256(wire).hexdigest(), trial=timing, shell=shell,
                matched_requests=len(replies), explorer_copies=sum(f["copies"] for f in folders),
                frames_at_done=marks[-1][1], folders=folders, gpu_shutdown=True,
                last_periodic_sample=totals)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("receipt", type=Path)
    p.add_argument("--previous", required=True, type=Path)
    p.add_argument("--console", required=True, type=Path)
    args = p.parse_args()
    try:
        print(json.dumps(verify(args.receipt, args.previous, args.console), indent=2))
    except (OSError, KeyError, IndexError, TypeError, ValueError) as exc:
        p.error(str(exc))
