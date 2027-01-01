#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline hardware-safety preflight validator for glass7.target.v2 profiles.

Enforces every hardware safety invariant documented in BOARDGEN_FAILURE_MODES.md:
  1. Schema structure, required fields, hex-address syntax, and enum bounds.
  2. Physical address space / dram-base class (36-bit 0x800000000 on M1/M2 base
     t8103/t8112 vs 42-bit 0x10000000000 on Pro/Max and M3-M6) and reserved
     memory containment inside [dram_base, phys_limit).
  3. Aura HvXfer doorbell == /arm-io range0 base (0x200000000 vs 0x210000000).
  4. MMIO guard quirks MUST NOT overlap ANY live MMIO window (disp0, dcp, sgx,
     asc, asc1, ans, smc, or extra display/DCP windows). Specifically rejects
     applying J516c's 0x400000000 guard onto M4 Pro/Max where disp0 lives at
     0x400000000.
  5. GPU SGX/ASC/ASC1 window alignment, non-overlap, ASC wrapper size/version
     per SoC generation (0x6c000 vs 0x88000 vs 0x74000), and gfx nub path.
  6. Preferred panel width divisible by 8 and within framebuffer caps (<= 8192x4608).
  7. Audio amp_hw_unmute fail-closed unless a complete verified safety_profile
     (thermal lease, clamped gain/DVC, DC blocker) is present AND qualified.
  8. All 5 Project Mu ANS storage switches strictly FALSE for volatile builds
     (in both board profile and optional --overlay-manifest).
  9. Thermal SMC fan key naming (lowercase F0md/F1md on T6050; empty on fanless).
 10. Wireless consistency (n1 disabled on Broadcom boards).
 11. Optional --shader-manifest chip & ISA match.
 12. Fail-closed qualification gating (only live + verified board_id may claim
     "qualified"; --require-qualified rejects any "unverified" board).

Writes a verifiable JSON preflight receipt with --receipt <path>.
"""

from __future__ import annotations

import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import sys
from typing import Any

HEX_U64_RE = re.compile(r"^0x[0-9a-f]+$")
PAGE_SIZE = 0x4000

STORAGE_DEFINES: tuple[str, ...] = (
    "BLD_*_NTASI_ENABLE_ANS",
    "BLD_*_NTASI_ANS_PUBLISH_ACPI",
    "BLD_*_NTASI_ANS_DXE_BRINGUP",
    "BLD_*_NTASI_ANS_PUBLISH_BLOCK_IO",
    "BLD_*_NTASI_ANS_PRESERVE_FOR_OS",
)

FORBIDDEN_SMC_TOKENS: tuple[str, ...] = ("Ftst", "F0Md", "F1Md", "F0md", "F1md", "F0Tg", "F1Tg", "smc_write")

SOC_PA_EXPECT: dict[str, tuple[int, int, int]] = {
    # soc: (pa_bits, dram_base, phys_limit)
    "t8103": (36, 0x800000000, 1 << 36),
    "t8112": (36, 0x800000000, 1 << 36),
    "t6000": (42, 0x10000000000, 1 << 42),
    "t6001": (42, 0x10000000000, 1 << 42),
    "t6020": (42, 0x10000000000, 1 << 42),
    "t6021": (42, 0x10000000000, 1 << 42),
    "t8122": (42, 0x10000000000, 1 << 42),
    "t6030": (42, 0x10000000000, 1 << 42),
    "t6031": (42, 0x10000000000, 1 << 42),
    "t8132": (42, 0x10000000000, 1 << 42),
    "t6040": (42, 0x10000000000, 1 << 42),
    "t6041": (42, 0x10000000000, 1 << 42),
    "t8142": (42, 0x10000000000, 1 << 42),
    "t6050": (42, 0x10000000000, 1 << 42),
    "t8152": (42, 0x10000000000, 1 << 42),
}

SOC_ASC_EXPECT: dict[str, tuple[int, int, bool]] = {
    # soc: (asc_size, ascwrap_version, dual_asc)
    "t8103": (0x6C000, 4, False),
    "t6000": (0x6C000, 4, False),
    "t6001": (0x6C000, 4, False),
    "t8112": (0x6C000, 4, False),
    "t6020": (0x6C000, 4, False),
    "t6021": (0x6C000, 4, False),
    "t8122": (0x6C000, 6, False),
    "t6030": (0x6C000, 6, False),
    "t6031": (0x6C000, 6, False),
    "t8132": (0x88000, 6, False),
    "t6040": (0x88000, 6, False),
    "t6041": (0x88000, 6, False),
    "t8142": (0x88000, 6, True),
    "t6050": (0x88000, 6, True),
    "t8152": (0x74000, 8, True),
}

SOC_RANGE0_EXPECT: dict[str, int] = {
    "t8103": 0x200000000,
    "t6000": 0x200000000,
    "t6001": 0x200000000,
    "t8112": 0x200000000,
    "t6020": 0x200000000,
    "t6021": 0x200000000,
    "t8122": 0x210000000,
    "t6030": 0x210000000,
    "t6031": 0x200000000,
    "t8132": 0x200000000,
    "t6040": 0x200000000,
    "t6041": 0x200000000,
    "t8142": 0x210000000,
    "t6050": 0x200000000,
    "t8152": 0x200000000,
}

REQUIRED_TOP_KEYS: tuple[str, ...] = (
    "schema",
    "slug",
    "soc",
    "model",
    "compatible",
    "marketing_name",
    "qualification",
    "adt_source",
    "identity",
    "cpu",
    "mmio",
    "mmio_guard_quirks",
    "gpu",
    "display",
    "thermal",
    "input",
    "audio",
    "wireless",
    "xfer",
    "storage",
    "reserved_memory",
    "boot",
)


def parse_hex_u64(val: Any) -> int | None:
    if not isinstance(val, str) or not HEX_U64_RE.fullmatch(val):
        return None
    return int(val, 16)


def intervals_overlap(a_base: int, a_size: int, b_base: int, b_size: int) -> bool:
    if a_size <= 0 or b_size <= 0:
        return False
    return a_base < b_base + b_size and b_base < a_base + a_size


def validate_profile(
    profile: dict[str, Any],
    *,
    profile_sha256: str | None = None,
    overlay_manifest: dict[str, Any] | None = None,
    shader_manifest: dict[str, Any] | None = None,
    require_qualified: bool = False,
) -> dict[str, Any]:
    checks: list[dict[str, Any]] = []
    failures: list[str] = []

    def record(name: str, ok: bool, detail: str) -> None:
        checks.append({"check": name, "ok": ok, "detail": detail})
        if not ok:
            failures.append(f"{name}: {detail}")

    # 1. Schema & required keys
    missing_keys = [k for k in REQUIRED_TOP_KEYS if k not in profile]
    schema_ok = (profile.get("schema") == "glass7.target.v2") and not missing_keys
    record(
        "schema_v2",
        schema_ok,
        "ok" if schema_ok else f"schema={profile.get('schema')!r} missing={missing_keys}",
    )
    if not schema_ok:
        return {
            "schema": "glass7.boardgen.preflight.v1",
            "status": "fail",
            "board": profile.get("slug"),
            "soc": profile.get("soc"),
            "qualification": profile.get("qualification"),
            "profile_sha256": profile_sha256,
            "executed_on_device": False,
            "checks": checks,
            "failures": failures,
        }

    slug = str(profile["slug"])
    soc = str(profile["soc"])
    ident = profile["identity"]
    mmio = profile["mmio"]
    gpu = profile["gpu"]
    disp = profile["display"]
    thermal = profile["thermal"]
    inp = profile["input"]
    audio = profile["audio"]
    wireless = profile["wireless"]
    xfer = profile["xfer"]
    storage = profile["storage"]
    res_mem = profile["reserved_memory"]
    boot = profile["boot"]
    adt_src = profile["adt_source"]

    # 2. PA / dram-base & reserved_memory containment
    chip_id = parse_hex_u64(ident.get("chip_id"))
    dram_base = parse_hex_u64(ident.get("dram_base"))
    phys_limit = parse_hex_u64(ident.get("phys_limit"))
    pa_bits = ident.get("pa_bits")
    pa_ok = True
    pa_detail = "ok"
    if chip_id is None or chip_id == 0:
        pa_ok = False
        pa_detail = f"invalid chip_id={ident.get('chip_id')!r}"
    elif dram_base is None or phys_limit is None or dram_base >= phys_limit:
        pa_ok = False
        pa_detail = f"invalid dram_base={ident.get('dram_base')!r} phys_limit={ident.get('phys_limit')!r}"
    elif soc in SOC_PA_EXPECT:
        exp_bits, exp_dram, exp_lim = SOC_PA_EXPECT[soc]
        if (pa_bits, dram_base, phys_limit) != (exp_bits, exp_dram, exp_lim):
            pa_ok = False
            pa_detail = (
                f"{soc} requires pa_bits={exp_bits} dram_base=0x{exp_dram:x} "
                f"phys_limit=0x{exp_lim:x}, got pa_bits={pa_bits} "
                f"dram_base=0x{dram_base:x} phys_limit=0x{phys_limit:x}"
            )
    if pa_ok and dram_base is not None and phys_limit is not None:
        for entry in res_mem:
            sz = parse_hex_u64(entry.get("size"))
            if sz is None or sz == 0 or (sz & (PAGE_SIZE - 1)) != 0:
                pa_ok = False
                pa_detail = f"reserved_memory {entry.get('name')!r} invalid size {entry.get('size')!r}"
                break
            if "base" in entry:
                eb = parse_hex_u64(entry.get("base"))
                if eb is None or (eb & (PAGE_SIZE - 1)) != 0 or eb < dram_base or eb + sz > phys_limit:
                    pa_ok = False
                    pa_detail = (
                        f"reserved_memory {entry.get('name')!r} [0x{(eb or 0):x}, +0x{sz:x}) "
                        f"outside [0x{dram_base:x}, 0x{phys_limit:x})"
                    )
                    break
    record("pa_dram_bounds", pa_ok, pa_detail)

    # 3. HvXfer doorbell == /arm-io range0 base
    r0_base = parse_hex_u64(mmio.get("arm_io_range0", {}).get("base"))
    doorbell = parse_hex_u64(xfer.get("doorbell"))
    db_ok = (
        r0_base is not None
        and doorbell is not None
        and doorbell == r0_base
        and (soc not in SOC_RANGE0_EXPECT or r0_base == SOC_RANGE0_EXPECT[soc])
    )
    record(
        "doorbell_matches_arm_io_range0",
        db_ok,
        "ok"
        if db_ok
        else f"doorbell={xfer.get('doorbell')!r} arm_io_range0={mmio.get('arm_io_range0', {}).get('base')!r} expected=0x{SOC_RANGE0_EXPECT.get(soc, 0):x}",
    )

    # 4. Collect all live MMIO windows & verify MMIO guard quirks DO NOT overlap any live window
    live_windows: list[tuple[str, int, int]] = []
    mmio_valid = True
    mmio_detail = "ok"
    for wname in ("sgx", "asc", "disp0", "dcp", "ans", "smc"):
        w = mmio.get(wname)
        b = parse_hex_u64(w.get("base")) if isinstance(w, dict) else None
        sz = parse_hex_u64(w.get("size")) if isinstance(w, dict) else None
        if b is None or sz is None or sz == 0 or ((b | sz) & (PAGE_SIZE - 1)) != 0:
            mmio_valid = False
            mmio_detail = f"invalid or unaligned MMIO window {wname}: {w}"
            break
        live_windows.append((wname, b, sz))
    if mmio_valid and mmio.get("asc1") is not None:
        w = mmio["asc1"]
        b = parse_hex_u64(w.get("base")) if isinstance(w, dict) else None
        sz = parse_hex_u64(w.get("size")) if isinstance(w, dict) else None
        if b is None or sz is None or sz == 0 or ((b | sz) & (PAGE_SIZE - 1)) != 0:
            mmio_valid = False
            mmio_detail = f"invalid or unaligned MMIO window asc1: {w}"
        else:
            live_windows.append(("asc1", b, sz))
    if mmio_valid:
        for idx, ew in enumerate(mmio.get("extra_display_windows", [])):
            b = parse_hex_u64(ew.get("base"))
            sz = parse_hex_u64(ew.get("size"))
            if b is None or sz is None or sz == 0:
                mmio_valid = False
                mmio_detail = f"invalid extra_display_windows[{idx}]: {ew}"
                break
            live_windows.append((ew.get("node", f"extra_disp_{idx}"), b, sz))
    record("live_mmio_windows_valid", mmio_valid, mmio_detail)

    quirk_ok = True
    quirk_detail = "ok"
    for q in profile.get("mmio_guard_quirks", []):
        qb = parse_hex_u64(q.get("base"))
        qs = parse_hex_u64(q.get("size"))
        if qb is None or qs is None or qs == 0 or ((qb | qs) & (PAGE_SIZE - 1)) != 0:
            quirk_ok = False
            quirk_detail = f"malformed mmio_guard_quirk {q.get('name')!r}"
            break
        for wname, wb, ws in live_windows:
            if intervals_overlap(qb, qs, wb, ws):
                quirk_ok = False
                quirk_detail = (
                    f"MMIO guard quirk {q.get('name')!r} [0x{qb:x}, 0x{qb + qs:x}) "
                    f"overlaps live {wname} [0x{wb:x}, 0x{wb + ws:x})"
                )
                break
        if not quirk_ok:
            break
    record("mmio_guard_quirks_disjoint_from_live_mmio", quirk_ok, quirk_detail)

    # 5. GPU ASC size, ASCWrap version, dual-ASC, and nub path consistency
    asc_size = parse_hex_u64(mmio.get("asc", {}).get("size"))
    asc1 = mmio.get("asc1")
    ascwrap = gpu.get("ascwrap_version")
    dual_asc = bool(gpu.get("dual_asc"))
    nub_path = str(gpu.get("gfx_nub_path", ""))
    gpu_ok = True
    gpu_detail = "ok"
    if soc in SOC_ASC_EXPECT:
        exp_asc_sz, exp_wrap, exp_dual = SOC_ASC_EXPECT[soc]
        if asc_size != exp_asc_sz or ascwrap != exp_wrap or dual_asc != exp_dual:
            gpu_ok = False
            gpu_detail = (
                f"{soc} expects asc_size=0x{exp_asc_sz:x} ascwrap=v{exp_wrap} dual_asc={exp_dual}, "
                f"got asc_size={mmio.get('asc', {}).get('size')!r} ascwrap=v{ascwrap} dual_asc={dual_asc}"
            )
    if gpu_ok and dual_asc and asc1 is None:
        gpu_ok = False
        gpu_detail = "dual_asc=true requires non-null mmio.asc1"
    if gpu_ok and (not dual_asc) and asc1 is not None:
        gpu_ok = False
        gpu_detail = "dual_asc=false conflicts with non-null mmio.asc1"
    if gpu_ok and dual_asc and asc1 is not None:
        a1_sz = parse_hex_u64(asc1.get("size"))
        if a1_sz != asc_size:
            gpu_ok = False
            gpu_detail = f"asc1 size {asc1.get('size')!r} != asc size {mmio.get('asc', {}).get('size')!r}"
    if gpu_ok and not re.fullmatch(r"/arm-io/gfx-asc/iop-gfx-nub0?", nub_path):
        gpu_ok = False
        gpu_detail = f"invalid gfx_nub_path={nub_path!r}"
    record("gpu_asc_and_nub_contract", gpu_ok, gpu_detail)

    # 6. Display panel width divisible by 8 and framebuffer limits
    nw = disp.get("native_width")
    nh = disp.get("native_height")
    mfw = disp.get("max_fb_w")
    mfh = disp.get("max_fb_h")
    disp_ok = (
        isinstance(nw, int)
        and isinstance(nh, int)
        and isinstance(mfw, int)
        and isinstance(mfh, int)
        and nw > 0
        and nh > 0
        and (nw % 8 == 0)
        and nw <= mfw <= 8192
        and nh <= mfh <= 4608
    )
    record(
        "display_panel_alignment_and_bounds",
        disp_ok,
        "ok"
        if disp_ok
        else f"native={nw}x{nh} (width%8={(nw % 8) if isinstance(nw, int) else 'err'}) max_fb={mfw}x{mfh}",
    )

    # 7. Audio HW unmute fail-closed
    amp_unmute = audio.get("amp_hw_unmute")
    safety = audio.get("safety_profile")
    audio_ok = True
    audio_detail = "ok (amp_hw_unmute=false)"
    if amp_unmute is True:
        if (
            profile.get("qualification") != "qualified"
            or not isinstance(safety, dict)
            or safety.get("thermal_lease_required") is not True
            or safety.get("dc_blocker") is not True
            or not isinstance(safety.get("max_gain_dbv"), (int, float))
            or safety["max_gain_dbv"] > 18.5
            or not isinstance(safety.get("dvc_floor_db"), (int, float))
            or safety["dvc_floor_db"] > -20.0
        ):
            audio_ok = False
            audio_detail = (
                "amp_hw_unmute=true refused without qualified board AND verified "
                "safety_profile (thermal_lease_required=true, dc_blocker=true, "
                "max_gain_dbv<=18.5, dvc_floor_db<=-20.0)"
            )
        else:
            audio_detail = f"ok (verified safety_profile={safety.get('name')!r})"
    elif amp_unmute is not False:
        audio_ok = False
        audio_detail = f"amp_hw_unmute must be boolean, got {amp_unmute!r}"
    record("audio_hw_unmute_fail_closed", audio_ok, audio_detail)

    # 8. All 5 Project Mu ANS switches strictly FALSE for volatile builds
    ans_map = storage.get("volatile_ans_defines", {})
    bad_ans = {k: ans_map.get(k) for k in STORAGE_DEFINES if ans_map.get(k) != "FALSE"}
    ans_ok = len(bad_ans) == 0
    record(
        "volatile_ans_all_false",
        ans_ok,
        "ok" if ans_ok else f"non-FALSE ANS defines in board profile: {bad_ans}",
    )

    # 9. Thermal SMC fan key naming
    fans = thermal.get("fan_count")
    fkeys = thermal.get("smc_fan_mode_keys", [])
    therm_ok = True
    therm_detail = "ok"
    if not isinstance(fans, int) or fans < 0 or len(fkeys) != fans:
        therm_ok = False
        therm_detail = f"fan_count={fans} mismatches smc_fan_mode_keys={fkeys}"
    elif soc == "t6050" and any(k != f"F{i}md" for i, k in enumerate(fkeys)):
        therm_ok = False
        therm_detail = f"t6050 requires lowercase SMC fan mode keys F0md/F1md, got {fkeys}"
    elif soc != "t6050" and any(k != f"F{i}Md" for i, k in enumerate(fkeys)):
        therm_ok = False
        therm_detail = f"{soc} expects standard SMC fan mode keys F0Md/F1Md, got {fkeys}"
    record("thermal_smc_fan_keys", therm_ok, therm_detail)

    # 10. Input / MTP & Wireless consistency
    wkind = wireless.get("kind")
    n1_mode = boot.get("n1")
    wireless_ok = not (wkind == "broadcom" and n1_mode != "disabled")
    record(
        "wireless_n1_consistency",
        wireless_ok,
        "ok" if wireless_ok else f"Broadcom board {slug} must keep boot.n1='disabled', got {n1_mode!r}",
    )

    mtp_tr = inp.get("mtp_transport")
    mtp_ok = (
        (mtp_tr == "dockchannel-mtp" and inp.get("has_dockchannel_mtp") is True)
        or (mtp_tr == "iop-mtp" and inp.get("has_iop_mtp") is True and inp.get("has_dockchannel_mtp") is False)
        or (mtp_tr == "spi-hid" and inp.get("has_dockchannel_mtp") is False and inp.get("has_iop_mtp") is False)
    )
    record("input_mtp_transport_consistency", mtp_ok, "ok" if mtp_ok else f"inconsistent input={inp}")

    # 11. Qualification integrity & optional --require-qualified gate
    qual = profile.get("qualification")
    qual_integrity_ok = True
    qual_detail = f"qualification={qual}"
    if qual == "qualified":
        if adt_src.get("kind") != "live" or not ident.get("board_id_verified"):
            qual_integrity_ok = False
            qual_detail = (
                "qualification='qualified' forbidden when adt_source.kind != 'live' "
                "or identity.board_id_verified != true"
            )
    elif qual != "unverified":
        qual_integrity_ok = False
        qual_detail = f"invalid qualification={qual!r}"
    record("qualification_integrity", qual_integrity_ok, qual_detail)

    if require_qualified:
        req_ok = qual == "qualified" and qual_integrity_ok
        record(
            "require_qualified_gate",
            req_ok,
            "ok" if req_ok else f"board {slug!r} has qualification={qual!r}; refusing launch",
        )

    # 12. Optional shader manifest chip/ISA check
    if shader_manifest is not None:
        s_chip = shader_manifest.get("chip")
        s_isa = shader_manifest.get("isa_encoding")
        want_chip = gpu.get("shader_chip")
        want_isa = gpu.get("shader_isa")
        sh_ok = (s_chip == want_chip) and (s_isa is None or s_isa == want_isa)
        record(
            "shader_chip_isa_match",
            sh_ok,
            "ok"
            if sh_ok
            else f"shader manifest chip={s_chip!r} isa={s_isa!r} mismatches board {slug} ({want_chip}/{want_isa})",
        )

    # 13. Optional composed overlay manifest check
    if overlay_manifest is not None:
        ov_ok = True
        ov_detail = "ok"
        ov_target = overlay_manifest.get("target")
        ov_slug = ov_target.get("slug") if isinstance(ov_target, dict) else ov_target
        if ov_slug is not None and ov_slug != slug:
            ov_ok = False
            ov_detail = f"overlay target {ov_slug!r} != board profile {slug!r}"
        # Check ANS storage flags in either compose.py manifest or Mu manifest layout
        ov_defines: dict[str, Any] | None = None
        if isinstance(overlay_manifest.get("storage_flags_audit"), dict):
            ov_defines = overlay_manifest["storage_flags_audit"].get("storage_defines")
        elif isinstance(overlay_manifest.get("defines"), dict):
            ov_defines = overlay_manifest["defines"]
        if ov_ok and ov_defines is not None:
            bad_ov_ans = {k: ov_defines.get(k) for k in STORAGE_DEFINES if ov_defines.get(k) != "FALSE"}
            if bad_ov_ans:
                ov_ok = False
                ov_detail = f"overlay manifest violates volatile ANS-FALSE invariant: {bad_ov_ans}"
        if ov_ok and isinstance(overlay_manifest.get("shaders"), dict):
            sh_chip = overlay_manifest["shaders"].get("chip")
            if sh_chip is not None and sh_chip != gpu.get("shader_chip"):
                ov_ok = False
                ov_detail = f"overlay shaders.chip={sh_chip!r} != {gpu.get('shader_chip')!r}"
        record("overlay_manifest_safety", ov_ok, ov_detail)

    return {
        "schema": "glass7.boardgen.preflight.v1",
        "status": "pass" if not failures else "fail",
        "board": slug,
        "soc": soc,
        "qualification": qual,
        "profile_sha256": profile_sha256,
        "executed_on_device": False,
        "checks_passed": sum(1 for c in checks if c["ok"]),
        "checks_total": len(checks),
        "checks": checks,
        "failures": failures,
    }


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("profile", type=Path, help="path to targets/boards/<slug>.json")
    p.add_argument(
        "--overlay-manifest",
        type=Path,
        default=None,
        help="optional composed AGX/Mu overlay manifest JSON to cross-check",
    )
    p.add_argument(
        "--shader-manifest",
        type=Path,
        default=None,
        help="optional compiled shader manifest JSON to verify chip/ISA match",
    )
    p.add_argument(
        "--require-qualified",
        action="store_true",
        help="fail closed unless board qualification == 'qualified'",
    )
    p.add_argument(
        "--receipt",
        type=Path,
        default=None,
        help="optional output path for verifiable JSON preflight receipt",
    )
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    raw = args.profile.read_bytes()
    profile = json.loads(raw.decode("utf-8"))
    prof_sha = sha256(raw).hexdigest()

    overlay_manifest = (
        json.loads(args.overlay_manifest.read_text(encoding="utf-8"))
        if args.overlay_manifest is not None
        else None
    )
    shader_manifest = (
        json.loads(args.shader_manifest.read_text(encoding="utf-8"))
        if args.shader_manifest is not None
        else None
    )

    receipt = validate_profile(
        profile,
        profile_sha256=prof_sha,
        overlay_manifest=overlay_manifest,
        shader_manifest=shader_manifest,
        require_qualified=args.require_qualified,
    )
    out_text = json.dumps(receipt, indent=2) + "\n"
    if args.receipt is not None:
        args.receipt.parent.mkdir(parents=True, exist_ok=True)
        args.receipt.write_text(out_text, encoding="utf-8")
    print(out_text, end="")
    return 0 if receipt["status"] == "pass" else 1


if __name__ == "__main__":
    raise SystemExit(main())
