#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fail-closed verifier for J516c disposable G7RAM1 native render trial receipts.

Supports three live trial receipt profiles:
  - triangle (default): active Mode 5 (--agx-triangle) paired RAM trial logs
    ([G7AGX] render-pass 2 8000 10A, [G7AGX] triangle-ready 80 80 40 or 1000, paired
    [G7AGX] tri-retired / tri-result events with consecutive sequences 1..N
    and retirements == seq + 2, plus optional D3D9/D3D9Ex exact mask checks).
  - trial: structured [G7RTRIAL] records emitted by g7_render_trial_execute()
    with monotonic generation/request correlation and wrong=0 verification.
  - combined: opt-in RAM-only Mode 6 (--agx-present + --agx-triangle) logs
    requiring BOTH G15C desktop compute presentation (compute-pass D1,
    combined-pass with switches >= 2 / rebinds == 1 / fast_handoffs >= 1,
    desktop-ready, [G7GPU] first frames=1, zero [G7GPU] abort/fallback-cpu)
    AND native triangle draws on the shared single-context G15C job.

Always requires a fresh 128 KiB G7RAM1 receipt distinct from --previous,
clean DVFS + G7TIME counters via firmware/nvme/trial_timing.py, zero fault/
timeout/abort markers, all 15 APs parked, [G7AGX] power-off 0 0 0, and
[CSM-POWER] close ack=1.
"""

from __future__ import annotations

import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from nvme import trial_timing

FAULT_RE = re.compile(
    rb"\[G7AGX\] (?:render-failed|depth-failed|tri-fault|tri-color|idle-fault|"
    rb"boot-failed|compute-open-failed|compute-failed|compute-pixel|"
    rb"combined-compute-failed|combined-compute-pixel|combined-isolation|"
    rb"combined-state-failed|"
    rb"g7r_timeout|g7r_core_timeout|g7r_fw_fault|g7r_unexpected_idle|"
    rb"g7r_retire_proof|g7r_ttbat_drift|g7r_guard_mapped|g7r_uat_verify|"
    rb"g7r_pbe_phys|g7r_vdm_term|g7r_vdm_root|"
    rb"g7p_timeout|g7p_core_timeout|g7p_fw_fault|g7p_retire_proof|"
    rb"g7p_ttbat_drift|g7p_guard_mapped|g7p_uat_verify|"
    rb"g7s_open_state|g7s_open_ttbat|g7s_attach_busy|g7s_attach_drift|"
    rb"g7s_rebind_fail|g7s_attach_replace|g7s_attach_verify|g7s_acq_state|"
    rb"g7s_acq_not_idle|g7s_acq_drift|g7s_handoff_fast|g7s_replace_ctx|"
    rb"g7s_replace_verify|g7s_idle_busy|g7s_idle_drift|g7s_idle_fault)\b",
    re.I,
)

COMBINED_PASS_RE = re.compile(
    rb"\[G7AGX\] combined-pass ([0-9A-Fa-f]+) ([0-9A-Fa-f]+) ([0-9A-Fa-f]+)\r*\n"
)

TRI_EVENT_RE = re.compile(
    rb"\[G7AGX\] tri-(retired|result) ([0-9A-Fa-f]+) ([0-9A-Fa-f]+) ([0-9A-Fa-f]+)\r*\n"
)

TRIAL_LINE_RE = re.compile(
    rb"\[G7RTRIAL\] req=(\d+) kind=(\d+) gen=(\d+) tag=(\d+) status=(-?\d+) "
    rb"wrong=(\d+) px=(\d+) fnv=([0-9A-Fa-f]{16}) us=(\d+)\r*\n"
)


def expected_d3d_mask(ex: bool) -> tuple[int, int]:
    count = 0
    digest = 2166136261
    for y in range(128):
        for x in range(0, 128, 32):
            word = sum(
                1 << b
                for b in range(32)
                if 24 <= x + b < 104 and 24 <= y < 104 and ((y > x + b) == ex)
            )
            count += word.bit_count()
            digest = ((digest ^ word) * 16777619) & 0xFFFFFFFF
    return count, digest


def verify_receipt(
    receipt: Path,
    previous: Path,
    *,
    profile: str = "triangle",
    min_trials: int = 1,
    require_d3d_pair: bool = False,
) -> dict:
    if profile not in ("triangle", "trial", "combined"):
        raise ValueError(f"unsupported profile: {profile!r}")
    if min_trials < 0:
        raise ValueError("--min-trials must be >= 0")

    timing = trial_timing.report(receipt, previous)
    raw = trial_timing.read_receipt(receipt)
    if not raw.startswith(b"G7RAM1 final=1 failed=0 opened=0 "):
        raise ValueError("expected clean disposable G7RAM1 trial receipt")
    serial = raw[65536:]

    if b"[G7AGX] rtkit-running " not in serial:
        raise ValueError("missing [G7AGX] rtkit-running startup record")
    if not re.search(rb"\[G7AGX\] render-init 0 10[Aa] 0\r*\n", serial):
        raise ValueError("missing clean [G7AGX] render-init 0 10a 0 qualification")
    if not re.search(rb"\[G7AGX\] render-pass 2 8000 10[Aa]\r*\n", serial):
        raise ValueError("missing 2-pass 128x128 [G7AGX] render-pass 2 8000 10a qualification")

    fault_match = FAULT_RE.search(serial)
    if fault_match:
        raise ValueError(
            f"AGX render fault marker present: {fault_match.group(0).decode('ascii', 'replace')}"
        )

    events: list[dict] = []
    last_event_end = -1
    combined_info: dict | None = None

    if profile == "combined":
        if not re.search(
            rb"\[G7AGX\] mode 4 0 0\r*\n.*\[G7AGX\] compute-pass D1 "
            rb".*\[G7AGX\] desktop-ready D80 8BA D80\r*\n"
            rb".*\[G7AGX\] triangle-ready 80 80 (?:40|1000)\r*\n"
            rb".*\[G7GPU\] first frames=1 ",
            serial,
            re.S,
        ):
            raise ValueError("missing combined G15C desktop+triangle startup qualification")
        if re.search(rb"\[G7GPU\] (?:abort|fallback-cpu)\b", serial):
            raise ValueError("desktop presentation aborted or fell back to CPU in combined trial")
        cm = COMBINED_PASS_RE.search(serial)
        if not cm:
            raise ValueError("missing [G7AGX] combined-pass round-trip proof")
        switches = int(cm.group(1), 16)
        rebinds = int(cm.group(2), 16)
        fast_handoffs = int(cm.group(3), 16)
        if switches < 2 or rebinds != 1 or fast_handoffs < 1:
            raise ValueError(
                f"invalid combined-pass counters: switches={switches} "
                f"rebinds={rebinds} fast_handoffs={fast_handoffs}"
            )
        combined_info = {
            "preflight_switches": switches,
            "preflight_rebinds": rebinds,
            "preflight_fast_handoffs": fast_handoffs,
            "desktop_present_live": True,
        }

    if profile in ("triangle", "combined"):
        if not re.search(rb"\[G7AGX\] triangle-ready 80 80 (?:40|1000)\r*\n", serial):
            raise ValueError("missing bounded 128x128 triangle-ready advertisement")
        matches = list(TRI_EVENT_RE.finditer(serial))
        if len(matches) % 2 != 0:
            raise ValueError("unpaired tri-retired / tri-result events in receipt")
        for idx, (ret_m, res_m) in enumerate(zip(matches[::2], matches[1::2]), start=1):
            if ret_m.group(1) != b"retired" or res_m.group(1) != b"result":
                raise ValueError(f"malformed tri event pair #{idx}")
            seq = int(ret_m.group(2), 16)
            retirements = int(ret_m.group(3), 16)
            elapsed_us = int(ret_m.group(4), 16)
            color = int(res_m.group(2), 16)
            pixels = int(res_m.group(3), 16)
            mask_fnv32 = int(res_m.group(4), 16)
            if seq != idx or retirements != seq + 2:
                raise ValueError(
                    f"nonconsecutive or mismatched retirement at draw #{idx}: "
                    f"seq={seq} retirements={retirements}"
                )
            if (color >> 24) != 0xFF or pixels == 0:
                raise ValueError(f"invalid draw #{idx} color/pixels: {color:#x} {pixels}")
            events.append({
                "sequence": seq,
                "retirements": retirements,
                "elapsed_us": elapsed_us,
                "color": f"0x{color:08x}",
                "pixels": pixels,
                "mask_fnv32": f"0x{mask_fnv32:08x}",
            })
            last_event_end = res_m.end()

        if require_d3d_pair:
            d9_cnt, d9_hash = expected_d3d_mask(False)
            ex_cnt, ex_hash = expected_d3d_mask(True)
            d9_idx = next(
                (
                    i for i, e in enumerate(events)
                    if e["color"] == "0xffe03020"
                    and e["pixels"] == d9_cnt
                    and e["mask_fnv32"] == f"0x{d9_hash:08x}"
                ),
                None,
            )
            ex_idx = next(
                (
                    i for i, e in enumerate(events)
                    if e["color"] == "0xffe0a020"
                    and e["pixels"] == ex_cnt
                    and e["mask_fnv32"] == f"0x{ex_hash:08x}"
                ),
                None,
            )
            if d9_idx is None or ex_idx is None or d9_idx >= ex_idx:
                raise ValueError("missing ordered D3D9 + D3D9Ex exact top-left mask pair")
    else:
        prev_gen = 0
        seen_reqs: set[int] = set()
        for m in TRIAL_LINE_RE.finditer(serial):
            req_id = int(m.group(1))
            kind = int(m.group(2))
            gen = int(m.group(3))
            tag = int(m.group(4))
            status = int(m.group(5))
            wrong = int(m.group(6))
            px = int(m.group(7))
            fnv64 = m.group(8).decode("ascii").lower()
            elapsed_us = int(m.group(9))
            if req_id == 0 or req_id in seen_reqs or tag != req_id:
                raise ValueError(f"invalid or repeated trial request_id={req_id} tag={tag}")
            if status != 0 or wrong != 0 or px == 0 or gen <= prev_gen:
                raise ValueError(
                    f"failed or non-monotonic trial req={req_id} gen={gen} "
                    f"status={status} wrong={wrong} px={px}"
                )
            seen_reqs.add(req_id)
            prev_gen = gen
            events.append({
                "request_id": req_id,
                "kind": kind,
                "generation": gen,
                "tag": tag,
                "pixels": px,
                "surface_fnv64": fnv64,
                "elapsed_us": elapsed_us,
            })
            last_event_end = m.end()

    if len(events) < min_trials:
        raise ValueError(
            f"expected at least {min_trials} verified native draw(s), found {len(events)}"
        )

    tail = serial[max(last_event_end, 0):]
    if not re.search(
        rb"\[GXPSMP\] parked=15\r*\n.*\[G7AGX\] power-off 0 0 0\r*\n"
        rb".*\[CSM-POWER\] close ack=1",
        tail,
        re.S,
    ):
        raise ValueError("missing clean AP park -> [G7AGX] power-off 0 0 0 -> power close after draws")

    out = {
        "schema": "glass7.agx.render-trial-receipt.v1",
        "status": "ok",
        "profile": profile,
        "target": "J516c",
        "previous_sha256": sha256(trial_timing.read_receipt(previous)).hexdigest(),
        "trial": timing,
        "verified_draws": len(events),
        "draws": events,
        "gpu_shutdown": True,
    }
    if combined_info is not None:
        out["combined"] = combined_info
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("receipt", type=Path, help="fresh 128 KiB G7RAM1 board receipt")
    ap.add_argument("--previous", required=True, type=Path, help="prior 128 KiB receipt")
    ap.add_argument("--profile", choices=("triangle", "trial", "combined"), default="triangle")
    ap.add_argument("--min-trials", type=int, default=1)
    ap.add_argument("--require-d3d-pair", action="store_true")
    args = ap.parse_args()
    try:
        rep = verify_receipt(
            args.receipt,
            args.previous,
            profile=args.profile,
            min_trials=args.min_trials,
            require_d3d_pair=args.require_d3d_pair,
        )
    except (OSError, ValueError) as exc:
        ap.error(str(exc))
    print(json.dumps(rep, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
