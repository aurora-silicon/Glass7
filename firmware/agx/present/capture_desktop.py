#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the shell on a disposable J516c COM1 trial. Emit numeric results and request IDs."""
import argparse
import json
from pathlib import Path
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/console"))
import g7console


def exercise(fd):
    def query(verb, timeout=15):
        reply = g7console.request(fd, verb, timeout, include_id=True)
        print(json.dumps(reply), flush=True)
        return reply["fields"]

    for _ in range(6):
        try:
            hello = query("ping", 4)
            break
        except TimeoutError:
            continue
    else:
        raise TimeoutError("Windows bench did not answer")
    if hello != dict(protocol=1, build=7601):
        raise ValueError("expected Windows 7 SP1")
    if query("storage") != dict(disk0=1, disk1=0, cdrom0=0):
        raise ValueError("unexpected Windows storage topology")
    for _ in range(10):
        state = query("status")
        if state.get("build") != 7601 or state.get("cpus") != 16 or state.get("folder") != 0:
            raise ValueError("expected a dedicated Windows 7 desktop with 16 CPUs")
        if state.get("shell") == 1:
            break
        time.sleep(2)
    else:
        raise ValueError("shell never became ready")
    for _ in range(6):
        time.sleep(2)
        # A timeout may have delivered the launch. Never resend it.
        view = query("folder", 118)
        if view.get("closed") != 1 or not view.get("view_ms"):
            raise ValueError("Explorer did not complete the open and close")
        state = query("status")
        if state.get("folder") != 0 or state.get("shell") != 1:
            raise ValueError("shell did not recover")
    query("system")
    query("application")
    if query("done").get("done") != 1:
        raise ValueError("no completion acknowledgment")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--device", required=True, type=Path, help="dedicated secondary CDC device")
    args = parser.parse_args()
    try:
        with g7console.connect(args.device, None) as port:
            # Do not fill the emulated UART before the Windows serial driver opens it.
            time.sleep(76)
            exercise(port)
    except (OSError, ValueError) as exc:
        parser.exit(1, f"desktop capture: {exc}\n")
