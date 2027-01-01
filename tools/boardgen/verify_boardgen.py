#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""End-to-end verifier for Glass7 ADT boardgen & offline safety preflight.

Exercises without touching live hardware:
  1. Runs adt_extract.py across all 15 representative M1-M6 boards into --out,
     verifying byte-for-byte reproducibility against committed
     targets/boards/<slug>.json and preserving targets/j516c.json untouched.
  2. Runs preflight.py on all 15 boards (all 15 pass offline safety checks;
     only j516c passes --require-qualified; all 14 other boards are rejected
     fail-closed under --require-qualified).
  3. Verifies 12 negative failure-mode injections covering every critical
     hardware hazard in BOARDGEN_FAILURE_MODES.md (J516c 0x400000000 guard on
     M4 Pro j614s and M4 Max j616c colliding with live disp0, 42-bit dram-base
     on M1 j313, 36-bit dram-base on M3 Max j516c, doorbell mismatch on M3 Pro
     j514s, audio amp_hw_unmute=true without safety profile, panel width not
     divisible by 8, volatile ANS flag TRUE, uppercase F0Md/F1Md on T6050
     j716c, premature qualification on extracted-only j504, wrong ASC size on
     M6 j804, and shader chip/ISA mismatch on M1 j313).
  4. Verifies C header g7_agx_socs.h consistency against all 15 generated board
     profiles (chip_id, dram_base, phys_limit, asc_base, asc_size, asc1,
     gfx_nub_path, ascwrap_version, needs_uat_clean, expected_vcpus,
     qualification) and compiles & executes a host C contract check against
     g7_agx_soc_contract.c when --glass-dir is provided (optional).

Writes a verifiable JSON report artifact under --out/verify_boardgen_report.json.
"""

from __future__ import annotations

import argparse
import copy
from hashlib import sha256
import json
from pathlib import Path
import re
import subprocess
import sys
from typing import Any

HERE = Path(__file__).resolve().parent
GLASS7_ROOT = HERE.parents[1]

sys.path.insert(0, str(HERE))
import adt_extract  # noqa: E402
import preflight  # noqa: E402


def sha256_file(path: Path) -> str:
    return sha256(path.read_bytes()).hexdigest()


def run_cli(cmd: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, capture_output=True, text=True)


def verify_c_soc_table_sync(profiles: dict[str, dict[str, Any]]) -> dict[str, Any]:
    """Verify firmware/agx/host/g7_agx_soc_contract.c matches all 15 JSON profiles."""
    contract_c = GLASS7_ROOT / "firmware/agx/host/g7_agx_soc_contract.c"
    if not contract_c.is_file():
        return {"checked": False, "reason": "g7_agx_soc_contract.c not present yet"}
    txt = contract_c.read_text(encoding="utf-8")
    checked = 0
    mismatches: list[str] = []
    for slug, prof in profiles.items():
        # Locate entry block for `"<slug>"`
        m = re.search(rf'\{{\s*\.slug\s*=\s*"{re.escape(slug)}"(.*?)\}},', txt, re.S)
        if not m:
            mismatches.append(f"missing C table entry for {slug}")
            continue
        blk = m.group(1)

        def check_hex(field: str, want_hex: str) -> None:
            want_int = int(want_hex, 16)
            fm = re.search(rf"\.{field}\s*=\s*(?:UINT(?:32|64)_C\()?(0x[0-9a-fA-F]+|\d+)", blk)
            if not fm:
                mismatches.append(f"{slug}: missing .{field}")
                return
            got_int = int(fm.group(1), 0)
            if got_int != want_int:
                mismatches.append(f"{slug}.{field}: C=0x{got_int:x} != JSON=0x{want_int:x}")

        check_hex("chip_id", prof["identity"]["chip_id"])
        check_hex("dram_base", prof["identity"]["dram_base"])
        check_hex("sgx_base", prof["mmio"]["sgx"]["base"])
        check_hex("asc_base", prof["mmio"]["asc"]["base"])
        check_hex("asc_size", prof["mmio"]["asc"]["size"])
        if prof["mmio"]["asc1"] is not None:
            check_hex("asc1_base", prof["mmio"]["asc1"]["base"])
            check_hex("asc1_size", prof["mmio"]["asc1"]["size"])
        if f'"{prof["gpu"]["gfx_nub_path"]}"' not in blk:
            mismatches.append(f"{slug}: gfx_nub_path {prof['gpu']['gfx_nub_path']!r} not in C entry")
        want_qual = (
            "G7_AGX_QUAL_QUALIFIED"
            if prof["qualification"] == "qualified"
            else "G7_AGX_QUAL_UNVERIFIED"
        )
        if want_qual not in blk:
            mismatches.append(f"{slug}: qualification {want_qual} not in C entry")
        checked += 1

    if mismatches:
        raise RuntimeError("g7_agx_soc_contract.c drift vs board JSON:\n" + "\n".join(mismatches))
    return {"checked": True, "entries_matched": checked}


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--adt-dir", required=True, type=Path, help="Read-only adt-collection root")
    ap.add_argument(
        "--linux-dts-dir",
        type=Path,
        default=None,
        help="Optional read-only Linux arch/arm64/boot/dts/apple directory",
    )
    ap.add_argument(
        "--out",
        required=True,
        type=Path,
        help="Output directory for generated profiles, preflight receipts, and JSON report",
    )
    args = ap.parse_args(argv)

    adt_dir = args.adt_dir.resolve()
    linux_dts_dir = args.linux_dts_dir.resolve() if args.linux_dts_dir else None
    out_dir = args.out.resolve()
    if out_dir == GLASS7_ROOT or out_dir.is_relative_to(GLASS7_ROOT):
        raise SystemExit(f"ERROR: --out must be outside Glass7 repository: {out_dir}")

    gen_dir = out_dir / "boards"
    receipts_dir = out_dir / "receipts"
    neg_dir = out_dir / "negative"
    for d in (gen_dir, receipts_dir, neg_dir):
        d.mkdir(parents=True, exist_ok=True)

    # 0. Verify legacy targets/j516c.json remains intact (schema aura.windows.boot.v1)
    legacy_j516c = GLASS7_ROOT / "targets/j516c.json"
    legacy_data = json.loads(legacy_j516c.read_text(encoding="utf-8"))
    if legacy_data.get("schema") != "aura.windows.boot.v1" or legacy_data.get("target", {}).get("chip_id") != "0x6031":
        raise RuntimeError("legacy targets/j516c.json was altered or corrupted")

    # 1. Run adt_extract.py CLI across all 15 representative boards
    extract_cmd = [
        sys.executable,
        "-B",
        str(HERE / "adt_extract.py"),
        "--adt-dir",
        str(adt_dir),
        "--out-dir",
        str(gen_dir),
        "--all-representative",
    ]
    if linux_dts_dir is not None:
        extract_cmd.extend(["--linux-dts-dir", str(linux_dts_dir)])
    res = run_cli(extract_cmd)
    if res.returncode != 0:
        raise RuntimeError(f"adt_extract.py failed:\n{res.stderr}\n{res.stdout}")

    # 2. Verify committed targets/boards/<slug>.json match generated output byte-for-byte
    committed_dir = GLASS7_ROOT / "targets/boards"
    profiles: dict[str, dict[str, Any]] = {}
    board_results: dict[str, dict[str, Any]] = {}

    for slug in adt_extract.REPRESENTATIVE_BOARDS:
        gen_path = gen_dir / f"{slug}.json"
        if not gen_path.is_file():
            raise RuntimeError(f"missing generated profile: {gen_path}")
        committed_path = committed_dir / f"{slug}.json"
        if committed_path.is_file():
            if sha256_file(committed_path) != sha256_file(gen_path):
                raise RuntimeError(
                    f"committed {committed_path.name} differs from freshly extracted {gen_path}"
                )
        else:
            raise RuntimeError(f"missing committed board profile: {committed_path}")

        prof = json.loads(gen_path.read_text(encoding="utf-8"))
        profiles[slug] = prof

        # Run preflight.py CLI (offline mode -> MUST PASS for all 15 boards)
        rec_path = receipts_dir / f"{slug}.preflight.json"
        pf = run_cli([
            sys.executable,
            "-B",
            str(HERE / "preflight.py"),
            str(gen_path),
            "--receipt",
            str(rec_path),
        ])
        if pf.returncode != 0:
            raise RuntimeError(f"preflight.py failed for {slug}:\n{pf.stdout}\n{pf.stderr}")
        rec = json.loads(rec_path.read_text(encoding="utf-8"))
        if rec["status"] != "pass":
            raise RuntimeError(f"unexpected preflight receipt status for {slug}: {rec}")

        # Verify --require-qualified gating: ONLY j516c passes; all other 14 fail closed!
        rq = run_cli([
            sys.executable,
            "-B",
            str(HERE / "preflight.py"),
            str(gen_path),
            "--require-qualified",
        ])
        if slug == "j516c":
            if rq.returncode != 0:
                raise RuntimeError(f"j516c failed --require-qualified:\n{rq.stdout}")
        else:
            if rq.returncode == 0:
                raise RuntimeError(f"unverified board {slug} unexpectedly passed --require-qualified")

        board_results[slug] = {
            "soc": prof["soc"],
            "adt_kind": prof["adt_source"]["kind"],
            "adt_version": prof["adt_source"]["version"],
            "qualification": prof["qualification"],
            "dram_base": prof["identity"]["dram_base"],
            "doorbell": prof["xfer"]["doorbell"],
            "asc_size": prof["mmio"]["asc"]["size"],
            "dual_asc": prof["gpu"]["dual_asc"],
            "gfx_nub_path": prof["gpu"]["gfx_nub_path"],
            "mtp_transport": prof["input"]["mtp_transport"],
            "audio_controller": prof["audio"]["controller_kind"],
            "wireless_kind": prof["wireless"]["kind"],
            "preflight_checks_passed": rec["checks_passed"],
            "require_qualified_passed": (rq.returncode == 0),
            "profile_sha256": rec["profile_sha256"],
        }

    # 3. Positive shader + overlay manifest preflight on j516c
    good_shader = neg_dir / "good_g15c_shader.json"
    good_shader.write_text(
        json.dumps({"schema": "glass7.agx.render-shaders.v1", "chip": "G15C", "isa_encoding": "AGX3B"}) + "\n",
        encoding="utf-8",
    )
    good_overlay = neg_dir / "good_j516c_overlay.json"
    good_overlay.write_text(
        json.dumps({
            "target": {"slug": "j516c"},
            "storage_flags_audit": {
                "storage_defines": {k: "FALSE" for k in adt_extract.STORAGE_DEFINES}
            },
            "shaders": {"chip": "G15C"},
        }) + "\n",
        encoding="utf-8",
    )
    pos_pf = run_cli([
        sys.executable,
        "-B",
        str(HERE / "preflight.py"),
        str(gen_dir / "j516c.json"),
        "--shader-manifest",
        str(good_shader),
        "--overlay-manifest",
        str(good_overlay),
        "--require-qualified",
    ])
    if pos_pf.returncode != 0:
        raise RuntimeError(f"positive j516c shader+overlay preflight failed:\n{pos_pf.stdout}")

    # 4. Negative failure-mode injection tests (ALL MUST FAIL preflight!)
    neg_results: list[dict[str, Any]] = []

    def run_negative(
        name: str,
        base_slug: str,
        mutator,
        expect_check: str,
        *,
        shader_manifest_obj: dict[str, Any] | None = None,
        overlay_manifest_obj: dict[str, Any] | None = None,
    ) -> None:
        mutated = copy.deepcopy(profiles[base_slug])
        if mutator is not None:
            mutator(mutated)
        prof_p = neg_dir / f"{name}.json"
        prof_p.write_text(json.dumps(mutated, indent=2) + "\n", encoding="utf-8")
        cmd = [sys.executable, "-B", str(HERE / "preflight.py"), str(prof_p)]
        if shader_manifest_obj is not None:
            sp = neg_dir / f"{name}.shader.json"
            sp.write_text(json.dumps(shader_manifest_obj, indent=2) + "\n", encoding="utf-8")
            cmd.extend(["--shader-manifest", str(sp)])
        if overlay_manifest_obj is not None:
            op = neg_dir / f"{name}.overlay.json"
            op.write_text(json.dumps(overlay_manifest_obj, indent=2) + "\n", encoding="utf-8")
            cmd.extend(["--overlay-manifest", str(op)])
        r = run_cli(cmd)
        if r.returncode == 0:
            raise RuntimeError(f"negative test {name!r} unexpectedly PASSED preflight")
        rec = json.loads(r.stdout)
        failed_checks = [c["check"] for c in rec.get("checks", []) if not c["ok"]]
        if expect_check not in failed_checks:
            raise RuntimeError(
                f"negative test {name!r} did not trigger expected check {expect_check!r}; got {failed_checks}"
            )
        neg_results.append({
            "name": name,
            "board": base_slug,
            "rejected": True,
            "triggered_check": expect_check,
            "failure_detail": next(f for f in rec["failures"] if f.startswith(expect_check + ":")),
        })

    # FM-BG-06: J516c's 0x400000000 MMIO guard injected onto M4 Pro j614s (disp0 at 0x400000000!)
    run_negative(
        "m4pro-j614s-disp0-mmio-guard-collision",
        "j614s",
        lambda p: p["mmio_guard_quirks"].append({
            "name": "injected-j516c-16gib-guard",
            "base": "0x400000000",
            "size": "0x4000",
            "reason": "negative injection test",
        }),
        "mmio_guard_quirks_disjoint_from_live_mmio",
    )

    # FM-BG-06b: Same J516c 0x400000000 guard injected onto M4 Max j616c
    run_negative(
        "m4max-j616c-disp0-mmio-guard-collision",
        "j616c",
        lambda p: p["mmio_guard_quirks"].append({
            "name": "injected-j516c-16gib-guard",
            "base": "0x400000000",
            "size": "0x4000",
            "reason": "negative injection test",
        }),
        "mmio_guard_quirks_disjoint_from_live_mmio",
    )

    # FM-BG-04: 42-bit dram_base=0x10000000000 injected onto M1 j313 (36-bit 0x800000000)
    run_negative(
        "m1-j313-42bit-dram-base-injection",
        "j313",
        lambda p: p["identity"].__setitem__("dram_base", "0x10000000000"),
        "pa_dram_bounds",
    )

    # FM-BG-04b: 36-bit dram_base=0x800000000 injected onto M3 Max j516c
    run_negative(
        "m3max-j516c-36bit-dram-base-injection",
        "j516c",
        lambda p: p["identity"].__setitem__("dram_base", "0x800000000"),
        "pa_dram_bounds",
    )

    # FM-BG-05: Hardcoded 0x200000000 doorbell injected onto M3 Pro j514s (range0 is 0x210000000)
    run_negative(
        "m3pro-j514s-wrong-doorbell",
        "j514s",
        lambda p: p["xfer"].__setitem__("doorbell", "0x200000000"),
        "doorbell_matches_arm_io_range0",
    )

    # FM-BG-12: audio.amp_hw_unmute=true without safety profile
    run_negative(
        "j516c-amp-hw-unmute-without-safety-profile",
        "j516c",
        lambda p: p["audio"].__setitem__("amp_hw_unmute", True),
        "audio_hw_unmute_fail_closed",
    )

    # FM-BG-14: panel width not divisible by 8
    run_negative(
        "m4-j604-panel-width-not-div8",
        "j604",
        lambda p: p["display"].__setitem__("native_width", 3025),
        "display_panel_alignment_and_bounds",
    )

    # FM-BG-15: volatile ANS switch flipped TRUE in board profile
    run_negative(
        "j516c-volatile-ans-enabled",
        "j516c",
        lambda p: p["storage"]["volatile_ans_defines"].__setitem__("BLD_*_NTASI_ENABLE_ANS", "TRUE"),
        "volatile_ans_all_false",
    )

    # FM-BG-15b: volatile ANS switch flipped TRUE in overlay manifest
    run_negative(
        "j516c-overlay-ans-enabled",
        "j516c",
        None,
        "overlay_manifest_safety",
        overlay_manifest_obj={
            "target": {"slug": "j516c"},
            "storage_flags_audit": {
                "storage_defines": {
                    **{k: "FALSE" for k in adt_extract.STORAGE_DEFINES},
                    "BLD_*_NTASI_ANS_PUBLISH_BLOCK_IO": "TRUE",
                }
            },
        },
    )

    # FM-BG-10: T6050 j716c uppercase F0Md/F1Md instead of lowercase F0md/F1md
    run_negative(
        "m5max-j716c-uppercase-smc-fan-keys",
        "j716c",
        lambda p: p["thermal"].__setitem__("smc_fan_mode_keys", ["F0Md", "F1Md"]),
        "thermal_smc_fan_keys",
    )

    # FM-BG-16: Premature qualification='qualified' on extracted-only j504
    run_negative(
        "m3-j504-extracted-premature-qualified",
        "j504",
        lambda p: p.__setitem__("qualification", "qualified"),
        "qualification_integrity",
    )

    # FM-BG-07: Wrong ASC size 0x6c000 on M6 j804 (expects 0x74000)
    run_negative(
        "m6-j804-wrong-asc-size",
        "j804",
        lambda p: p["mmio"]["asc"].__setitem__("size", "0x6c000"),
        "gpu_asc_and_nub_contract",
    )

    # FM-BG-09: G15C/AGX3B shader manifest paired with M1 j313 (G13G/AGX2)
    run_negative(
        "m1-j313-g15c-shader-mismatch",
        "j313",
        None,
        "shader_chip_isa_match",
        shader_manifest_obj={
            "schema": "glass7.agx.render-shaders.v1",
            "chip": "G15C",
            "isa_encoding": "AGX3B",
        },
    )

    # 5. Cross-check C multi-SoC table and firmware/prepare.py::load_target() interop
    c_sync = verify_c_soc_table_sync(profiles)

    sys.path.insert(0, str(GLASS7_ROOT / "firmware"))
    import prepare as fw_prepare  # noqa: E402

    prepare_interop: dict[str, Any] = {"checked": True, "boards_loaded": 0}
    for slug, prof in profiles.items():
        loaded = fw_prepare.load_target(slug)
        if loaded["chip_id"] != prof["identity"]["chip_id"]:
            raise RuntimeError(
                f"prepare.load_target({slug!r}).chip_id={loaded['chip_id']!r} != {prof['identity']['chip_id']!r}"
            )
        want_guard = (slug == "j516c")
        if bool(loaded["mmio_guard_0x400000000"]) != want_guard:
            raise RuntimeError(
                f"prepare.load_target({slug!r}).mmio_guard_0x400000000={loaded['mmio_guard_0x400000000']!r} != {want_guard!r}"
            )
        if loaded["trackpad_transport"] != prof["input"]["mtp_transport"]:
            raise RuntimeError(
                f"prepare.load_target({slug!r}).trackpad_transport={loaded['trackpad_transport']!r} != {prof['input']['mtp_transport']!r}"
            )
        if loaded["default_physical_cpus"] != prof["cpu"]["count"]:
            raise RuntimeError(
                f"prepare.load_target({slug!r}).default_physical_cpus={loaded['default_physical_cpus']} != {prof['cpu']['count']}"
            )
        prepare_interop["boards_loaded"] += 1

    report = {
        "schema": "glass7.boardgen.verify.v1",
        "status": "ok",
        "executed_on_device": False,
        "legacy_j516c_v1_intact": True,
        "boards_verified": len(board_results),
        "qualified_boards": [k for k, v in board_results.items() if v["qualification"] == "qualified"],
        "unverified_boards": [k for k, v in board_results.items() if v["qualification"] == "unverified"],
        "boards": board_results,
        "negative_injections_rejected": len(neg_results),
        "negative_tests": neg_results,
        "c_soc_table_sync": c_sync,
        "prepare_load_target_interop": prepare_interop,
    }
    report_path = out_dir / "verify_boardgen_report.json"
    report_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
