#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify a continuous, receive-only J516c boot capture at the saved desktop mode."""
import argparse
import hashlib
import json
from pathlib import Path


def verify(data, width, height):
    counters = ("insns", "reads", "writes", "frames", "checked")
    fields = (*counters, "width", "height", "gpu", "cores")
    rows = []
    for line in data.splitlines():
        row = json.loads(line)["fields"]
        if any(type(row.get(k)) is not int or row[k] < 0 for k in fields):
            raise ValueError("need numeric G7MON2 records")
        if row["gpu"] not in (0, 1) or row["checked"] > row["frames"]:
            raise ValueError("GPU fault or inconsistent counters")
        if rows and any(row[k] < rows[-1][k] for k in counters):
            raise ValueError("counters went backwards across samples")
        if row["frames"] and (not row["gpu"] or not row["checked"]):
            raise ValueError("CPU fallback or unverified output")
        rows.append(row)

    # Establish a live transition. A counter carried over from the boot logo
    # tells us nothing about presentation after the Windows driver loads.
    def mode(row):
        return row["width"], row["height"]

    first = next((i for i, r in enumerate(rows) if mode(r) == (width, height)), None)
    if not first or len(rows) - first < 10 or not any(mode(r) == (1024, 768) for r in rows[:first]):
        raise ValueError("capture Windows startup through at least ten desktop samples")
    desktop = rows[first:]
    if any(mode(r) != (width, height) or r["gpu"] != 1 or r["cores"] != 1 for r in desktop):
        raise ValueError("mode, GPU or thermal coverage lost at the desktop")
    last = rows[-1]
    if last["checked"] <= rows[first - 1]["checked"]:
        raise ValueError("no fresh GPU verification for the mode change")
    delta = {k: last[k] - desktop[0][k] for k in counters}
    if not all(delta[k] for k in ("insns", "writes", "frames")):
        raise ValueError("no concurrent guest, storage or GPU progress at the desktop")
    return dict(monitor_sha256=hashlib.sha256(data).hexdigest(), samples=len(rows),
                mode=[width, height], desktop_samples=len(desktop), desktop_delta=delta,
                final={k: last[k] for k in counters})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("monitor", type=Path, help="JSON lines from g7console.py --monitor")
    parser.add_argument("--mode", type=int, nargs=2, default=(1728, 1117), metavar=("W", "H"))
    args = parser.parse_args()
    print(json.dumps(verify(args.monitor.read_bytes(), *args.mode), indent=2))
