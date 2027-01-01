"""Summarize a private J516c trial receipt without printing guest UART contents."""
import argparse
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path
import re
import struct


SAMPLE = struct.Struct("<4H")
TIMING = re.compile(
    rb"\[G7TIME\] wall=(\d+) pause=(\d+) calls=(\d+) max=(\d+) io=(\d+) "
    rb"lines=(\d+) display=(\d+) windows=(\d+) late=(\d+) ready=(\d+) "
    rb"request=(\d+) overmax=(\d+) over1ms=(\d+)\r*\n"
)


def state_fields(name, command, current, target):
    # The T6031 performance table starts at P2. P1 is a dummy clone.
    valid = range(1, 7) if name == "ECPU0" else range(2, 22)
    fields = dict(command=command, current=current, target=target)
    unmapped = [key for key, value in fields.items() if value not in valid]
    return dict(**fields, unmapped=unmapped, settling=current != target,
                command_differs=command != target)


def clusters(data):
    header = data[:512].split(b"\0", 1)[0]
    fields = re.search(rb" dvfs1=(\d+) dropped=(\d+)\n$", header)
    if not fields:
        raise ValueError("missing J516c DVFS trace")
    count, dropped = map(int, fields.groups())
    if dropped or not 2 <= count <= (4096 - 512) // SAMPLE.size:
        raise ValueError("incomplete DVFS trace")
    samples = list(SAMPLE.iter_unpack(data[512:512 + count * SAMPLE.size]))
    times = [row[0] for row in samples]
    if times[0] or not times[-1] or any(b - a < 10 for a, b in zip(times[1:], times[2:])):
        raise ValueError("invalid DVFS sample times")
    result = {}
    for index, (name, expected) in enumerate((("ECPU0", 5), ("PCPU0", 14), ("PCPU1", 14)), 1):
        stable = Counter()
        unstable = []
        for row in samples[1:]:
            state = row[index]
            if state & 0x8000:
                unstable.append(row[0] / 10)
                continue
            stable[(state >> 10, (state >> 5) & 31, state & 31)] += 1
        boot = samples[0][index]
        result[name] = dict(expected=expected, unstable_at_s=unstable,
                            boot=None if boot & 0x8000 else state_fields(
                                name, boot >> 10, (boot >> 5) & 31, boot & 31))
        result[name]["runtime"] = [
            dict(**state_fields(name, cmd, cur, tgt), samples=n)
            for (cmd, cur, tgt), n in sorted(stable.items())
        ]
    return dict(samples=count, duration_s=times[-1] / 10, clusters=result)


def timing(serial):
    rows = [tuple(map(int, row)) for row in TIMING.findall(serial)]
    if len(rows) < 2:
        raise ValueError("need at least two complete G7TIME reports")
    for a, b in zip(rows, rows[1:]):
        if b[0] <= a[0] or any(y < x for x, y in zip(a, b)):
            raise ValueError("timing counters restarted")
    wall, pause, calls, _, io, lines, display, windows, late, ready, requested, _, overruns = (
        y - x for x, y in zip(rows[0], rows[-1])
    )
    if not windows or late > windows or ready > windows * 15 or pause > wall or overruns > calls:
        raise ValueError("invalid scheduling counters")
    return dict(reports=len(rows), elapsed_us=wall, cooling_us=pause, cooling_calls=calls,
                requested_us=requested, overruns_at_least_1ms=overruns,
                requested_mean_us=round(requested / calls, 2) if calls else None,
                elapsed_mean_us=round(pause / calls, 2) if calls else None,
                session_max_pause_us=rows[-1][3], session_max_overrun_us=rows[-1][11],
                disk_us=io, line_accesses=lines,
                display_us=display, grants=windows, gaps_at_least_1ms=late,
                mean_workers_requesting_time=round(ready / windows, 2))


def read_receipt(path):
    if path.is_symlink() or not path.is_file() or path.stat().st_size != 131072:
        raise ValueError("expected a regular 128 KiB trial receipt")
    return path.read_bytes()


def report(path, previous=None):
    data = read_receipt(path)
    if previous is not None:
        old = read_receipt(previous)
        # Serial is written before the header. Reject an incomplete update
        # as well as a previous clean exit left untouched by a failed boot.
        if old[:4096] == data[:4096] or old[65536:] == data[65536:]:
            raise ValueError("unchanged trial header or serial log from the previous boot")
    if not re.match(rb"G7(BOOT|RAM)1 final=1 failed=0 opened=0 mtp=1 ", data):
        raise ValueError("missing clean trial completion")
    serial = data[65536:]
    if b"parked=15" not in serial or b"[CSM-POWER] close ack=1" not in serial:
        raise ValueError("missing worker park or power close")
    return dict(sha256=sha256(data).hexdigest(), dvfs=clusters(data), timing=timing(serial))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("receipt", type=Path)
    parser.add_argument("--previous", type=Path, help="reject stale data using the pre-boot receipt")
    args = parser.parse_args()
    try:
        print(json.dumps(report(args.receipt, args.previous), indent=2))
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
