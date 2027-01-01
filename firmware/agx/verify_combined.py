#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline E2E & reproducible build verifier for Glass7 combined G15C mode.

Exercises without physical hardware, USB, guest boots, or repository mutations:
  1. Host behavioral + real dual-VM 42/42 UAT + software ASID-TLB + real
     Peterson-locked TTBAT replace + upstream agxw_g15_job.c + all 5 Aurora
     Mesa AGX3B render validators + HAL200 CDM compute decoder + 12 fault /
     drift / re-entrancy / ASID-TLB / powerdown injection tests
     (e2e_combined_host.c).
  2. Real firmware/prepare.py composition for ALL 16-vCPU profiles:
       - Mode 6 combined (--agx-present + --agx-triangle) built TWICE in
         separate clean directories -> asserts BIT-IDENTICAL G7Agx.lib and
         full overlay file digests across rebuilds!
       - Mode 4 present-only RAM (--agx-present --trial-console) preserved!
       - Mode 4 present-only installed (--agx-present --live-status) preserved!
       - Mode 5 triangle-only (--agx-triangle --trial-console --wddm-irq) preserved!
  3. Real EDK2 AArch64 COFF compilation (-Wall -Werror) of composed
     AuroraCsmUefiHost.c AND AuroraCsmDevices.c against public Project Mu
     headers for Mode 4, Mode 5, and Mode 6, exact host<->G7Agx.lib ABI
     import/export verification (zero _fltused / __chkstk), and dual-order
     lld-link against real Mu CompilerIntrinsicsLib.
  4. Real firmware/nvme/pair.py replay verification for Mode 6 combined plus
     negative CLI policy rejection tests (combined + --live-status, combined
     without --wddm-irq, combined without --trial-capture, mismatched GLASS
     roots, identical shader dirs, combined + --fast-display).
  5. Positive and negative synthetic 128 KiB G7RAM1 fixture tests for
     verify_trial_receipt.py --profile combined.

Always reports executed_on_device: false; never claims live silicon testing.
"""

from __future__ import annotations

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

AGX_DIR = Path(__file__).resolve().parent
GLASS7_ROOT = AGX_DIR.parent.parent

AUTOGEN_H = """\
#ifndef _AUTOGENH_COMBINED_VERIFY
#define _AUTOGENH_COMBINED_VERIFY
#include <Uefi.h>
#include <Library/PcdLib.h>
extern EFI_GUID gEfiFileInfoGuid;
extern EFI_GUID gEfiGlobalVariableGuid;
extern EFI_GUID gAppleMtpConsoleControlProtocolGuid;
extern EFI_GUID gEfiBlockIoProtocolGuid;
extern EFI_GUID gEfiCpuArchProtocolGuid;
extern EFI_GUID gEfiGraphicsOutputProtocolGuid;
extern EFI_GUID gEfiSimpleFileSystemProtocolGuid;
extern EFI_GUID gEfiSimpleNetworkProtocolGuid;
extern EFI_GUID gEfiSimplePointerProtocolGuid;
extern EFI_GUID gEfiSimpleTextInputExProtocolGuid;
extern EFI_GUID gEfiLoadedImageProtocolGuid;
extern EFI_GUID gEfiDevicePathProtocolGuid;
#define _PCD_TOKEN_PcdAppleMtpStagingBase  1U
#define _PCD_GET_MODE_64_PcdAppleMtpStagingBase  0ULL
#define _PCD_TOKEN_PcdAppleMtpStagingDva   2U
#define _PCD_GET_MODE_64_PcdAppleMtpStagingDva   0ULL
#define _PCD_TOKEN_PcdAppleMtpStagingSize  3U
#define _PCD_GET_MODE_64_PcdAppleMtpStagingSize  0ULL
#define _PCD_TOKEN_PcdAppleSocIdentifier   4U
#define _PCD_GET_MODE_32_PcdAppleSocIdentifier   0x6031U
#define _PCD_TOKEN_PcdBootArgsPointer      5U
#define _PCD_GET_MODE_64_PcdBootArgsPointer      0ULL
#endif
"""


def sha256_file(path: Path) -> str:
    h = sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def snapshot_dir(root: Path) -> dict[str, str]:
    out: dict[str, str] = {}
    for p in sorted(root.rglob("*")):
        if p.is_file():
            out[p.relative_to(root).as_posix()] = sha256_file(p)
    return out


def resolve_tool(env_name: str, candidates: tuple[str, ...]) -> str:
    v = os.environ.get(env_name)
    if v and shutil.which(v):
        return v
    for c in candidates:
        p = Path(c)
        if p.is_absolute():
            if p.is_file() and os.access(p, os.X_OK):
                return str(p)
        else:
            found = shutil.which(c)
            if found:
                return found
    raise RuntimeError(f"missing required tool for {env_name} ({candidates})")


def run_checked(cmd: list[str], cwd: Path | None = None) -> str:
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if res.returncode != 0:
        detail = (res.stdout + "\n" + res.stderr).strip()
        raise RuntimeError(f"command failed (rc={res.returncode}): {' '.join(cmd)}\n{detail}")
    return res.stdout


def build_mu_intrinsics(mu_root: Path, work: Path, clang: str, llvm_lib: str) -> Path:
    ci_dir = mu_root / "MU_BASECORE/MdePkg/Library/CompilerIntrinsicsLib"
    out_dir = work / "mu-intrinsics"
    out_dir.mkdir(parents=True, exist_ok=True)
    objs = []
    for name in ("memcpy.c", "memset.c"):
        obj = out_dir / (Path(name).stem + ".obj")
        run_checked([
            clang, "--target=aarch64-windows-msvc", "-c", "-O2",
            "-ffreestanding", "-fno-builtin", "-fshort-wchar",
            "-fno-stack-protector", "-mno-stack-arg-probe",
            str(ci_dir / name), "-o", str(obj),
        ])
        objs.append(obj)
    lib = out_dir / "CompilerIntrinsicsLib.lib"
    run_checked([llvm_lib, f"/out:{lib}", *(str(o) for o in objs)])
    return lib


def step_host_combined_e2e(
    *,
    glass_repo: Path,
    mesa_src: Path,
    mesa_cache: Path,
    present_shaders: Path,
    render_shaders: Path,
    work: Path,
) -> dict:
    core = glass_repo / "drivers/AppleAgxWddm/core"
    agx_sub = mesa_src / "src/aurora"
    if not agx_sub.is_dir():
        agx_sub = mesa_src / "src/asahi"
    cc = resolve_tool("CC", ("cc", "clang"))
    bin_path = work / "e2e_combined_host"

    cmd = [
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare",
        "-DHAVE_PTHREAD", "-DHAVE_STRUCT_TIMESPEC", "-DMESA_DEBUG=0",
        "-DG7P_HOST_TEST_RESET=1", "-DG7R_HOST_TEST_RESET=1",
        "-I", str(AGX_DIR / "include"),
        "-I", str(AGX_DIR / "present"),
        "-I", str(AGX_DIR / "render"),
        "-I", str(present_shaders),
        "-I", str(render_shaders),
        "-I", str(core),
        "-I", str(mesa_src / "src"),
        "-I", str(mesa_src / "include"),
        "-I", str(agx_sub / "drm-shim"),
        "-I", str(agx_sub / "isa"),
        "-I", str(agx_sub / "lib"),
        "-I", str(agx_sub / "genxml"),
        "-I", str(mesa_cache / "agx-gen"),
        "-I", str(mesa_cache / "agx-gen" / agx_sub.name / "genxml"),
        str(AGX_DIR / "e2e_combined_host.c"),
        str(AGX_DIR / "src/g7_agx_shared_job.c"),
        str(AGX_DIR / "src/g7_agx_g15c_compat.c"),
        str(AGX_DIR / "present/g7_present_submit.c"),
        str(AGX_DIR / "render/g7_depth.c"),
        str(AGX_DIR / "render/g7_render_encode.c"),
        str(AGX_DIR / "render/g7_render_submit.c"),
        str(core / "agx_uat.c"),
        str(core / "agxw_boot_common.c"),
        str(core / "agxw_contract.c"),
        str(core / "agxw_profile.c"),
        str(core / "agxw_kernel_uat.c"),
        str(core / "agxw_agx3_render.c"),
        str(core / "agxw_agx3_translate.c"),
        str(core / "agxw_agx3_compute.c"),
        str(core / "agxw_agx3_sksm.c"),
        str(core / "agxw_job_common.c"),
        str(core / "agxw_g15_job.c"),
        str(agx_sub / "drm-shim/asahi_agx3b_stream_validator.c"),
        str(agx_sub / "drm-shim/asahi_g15s_stream_gate.c"),
        str(work / "render-shaders" / "agx3b_disasm.c"),
        str(mesa_cache / "libg7_aurora_agx.a"),
        "-lm",
        "-o", str(bin_path),
    ]
    run_checked(cmd)
    out = run_checked([str(bin_path)])
    rep = json.loads(out)
    if rep.get("status") != "ok" or rep.get("executed_on_device") is not False:
        raise RuntimeError(f"unexpected e2e_combined_host output: {rep}")
    return rep


def verify_edk2_overlay(
    *,
    label: str,
    mode_id: int,
    overlay_dir: Path,
    glass_repo: Path,
    mu_root: Path,
    intrinsics_lib: Path,
    expected_imports: list[str],
    work: Path,
    clang: str,
    llvm_nm: str,
    llvm_readobj: str,
    lld_link: str,
) -> dict:
    edk_dir = work / f"edk2-{label}"
    edk_dir.mkdir(parents=True, exist_ok=True)
    autogen = edk_dir / "AutoGen.h"
    autogen.write_text(AUTOGEN_H, encoding="utf-8")

    common_cc = [
        clang, "--target=aarch64-windows-msvc", "-c", "-O3",
        "-ffreestanding", "-fno-builtin", "-fshort-wchar",
        "-fno-stack-protector", "-mno-stack-arg-probe",
        "-Wall", "-Wno-unused-function", "-Wno-unused-variable", "-Werror",
        "-include", str(autogen),
        "-I", str(overlay_dir),
        "-I", str(mu_root / "Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm"),
        "-I", str(mu_root / "Silicon/Apple/AppleSiliconPkg/Include"),
        "-I", str(mu_root / "MU_BASECORE/MdePkg/Include"),
        "-I", str(mu_root / "MU_BASECORE/MdePkg/Include/AArch64"),
        "-I", str(mu_root / "MU_BASECORE/MdeModulePkg/Include"),
        "-I", str(mu_root / "MU_BASECORE/ArmPkg/Include"),
    ]

    host_obj = edk_dir / "AuroraCsmUefiHost.obj"
    dev_obj = edk_dir / "AuroraCsmDevices.obj"
    run_checked([*common_cc, str(overlay_dir / "AuroraCsmUefiHost.c"), "-o", str(host_obj)])
    run_checked([*common_cc, str(overlay_dir / "AuroraCsmDevices.c"), "-o", str(dev_obj)])

    for obj in (host_obj, dev_obj):
        hdr = run_checked([llvm_readobj, "--file-header", str(obj)])
        if "IMAGE_FILE_MACHINE_ARM64" not in hdr:
            raise RuntimeError(f"{obj.name} ({label}) is not ARM64 COFF")

    undef_lines = run_checked([llvm_nm, "--undefined-only", str(host_obj)]).splitlines()
    undef = {line.strip().split()[-1] for line in undef_lines if line.strip()}
    def_lines = run_checked([llvm_nm, "--defined-only", str(host_obj)]).splitlines()
    defined = {line.strip().split()[-1] for line in def_lines if line.strip()}

    for bad in ("__chkstk", "___chkstk_ms", "_fltused"):
        if bad in undef:
            raise RuntimeError(f"{label} host object references forbidden {bad}")

    agx_imports = sorted(
        s for s in undef if s.startswith(("g7_agx_", "g7_present_", "g7_render_", "agxw_", "ntasi_"))
    )
    agx_exports = sorted(s for s in defined if s.startswith("g7_agx_"))
    want_exports = ["g7_agx_delay", "g7_agx_log", "g7_agx_map", "g7_agx_overlap", "g7_agx_reserve"]
    if agx_imports != sorted(expected_imports):
        raise RuntimeError(f"{label}: AGX imports {agx_imports} != {sorted(expected_imports)}")
    if agx_exports != want_exports:
        raise RuntimeError(f"{label}: AGX exports {agx_exports} != {want_exports}")

    # Dual-order EFI link against Mu CompilerIntrinsicsLib using mode-matched probe
    probe_obj = edk_dir / "probe.obj"
    run_checked([
        clang, "--target=aarch64-windows-msvc", "-std=c11", "-c", "-O2",
        "-ffreestanding", "-fno-builtin", "-fshort-wchar",
        "-fno-stack-protector", "-mno-stack-arg-probe", "-mstrict-align",
        "-Wall", "-Wextra", "-Werror",
        f"-DG7_AGX_MODE={mode_id}",
        "-I", str(AGX_DIR / "include/freestanding"),
        "-I", str(AGX_DIR / "include"),
        "-I", str(glass_repo / "drivers/AppleAgxWddm/core"),
        str(AGX_DIR / "src/g7_agx_efi_link_probe.c"),
        "-o", str(probe_obj),
    ])
    g7agx_lib = overlay_dir / "G7Agx.lib"
    efi_a = edk_dir / "order_a.efi"
    efi_b = edk_dir / "order_b.efi"
    base_link = [
        lld_link, "/subsystem:efi_application", "/entry:EfiMain",
        "/nodefaultlib", "/machine:arm64", "/opt:ref", str(probe_obj),
    ]
    run_checked([*base_link, str(g7agx_lib), str(intrinsics_lib), f"/out:{efi_a}"])
    run_checked([*base_link, str(intrinsics_lib), str(g7agx_lib), f"/out:{efi_b}"])

    return {
        "host_obj_bytes": host_obj.stat().st_size,
        "devices_obj_bytes": dev_obj.stat().st_size,
        "host_agx_imports": agx_imports,
        "host_agx_exports": agx_exports,
        "dual_order_intrinsics_link_ok": True,
        "order_a_efi_bytes": efi_a.stat().st_size,
        "order_b_efi_bytes": efi_b.stat().st_size,
    }


def step_prepare_and_pair_e2e(
    *,
    source_tree: Path,
    glass_repo: Path,
    mu_root: Path,
    present_shaders: Path,
    render_shaders: Path,
    work: Path,
) -> dict:
    llvm_bin = "/opt/homebrew/opt/llvm/bin"
    clang = resolve_tool("CLANG", (f"{llvm_bin}/clang", "clang"))
    llvm_lib = resolve_tool("LLVM_LIB", (f"{llvm_bin}/llvm-lib", "llvm-lib"))
    llvm_nm = resolve_tool("LLVM_NM", (f"{llvm_bin}/llvm-nm", "llvm-nm"))
    llvm_readobj = resolve_tool("LLVM_READOBJ", (f"{llvm_bin}/llvm-readobj", "llvm-readobj"))
    lld_link = resolve_tool("LLD_LINK", ("/opt/homebrew/bin/lld-link", f"{llvm_bin}/lld-link", "lld-link"))

    intrinsics_lib = build_mu_intrinsics(mu_root, work, clang, llvm_lib)
    prepare_py = GLASS7_ROOT / "firmware/prepare.py"
    pair_py = GLASS7_ROOT / "firmware/nvme/pair.py"

    def run_prepare(out_dir: Path, extra_flags: list[str]) -> dict:
        cmd = [
            sys.executable, "-B", str(prepare_py),
            "--source", str(source_tree),
            "--out", str(out_dir),
            "--smp-jit", "--cpus", "16", "--persistent",
            *extra_flags,
        ]
        run_checked(cmd)
        return json.loads((out_dir / "desktop.json").read_text(encoding="utf-8"))

    # 1. Build Mode 6 combined TWICE to prove bit-identical reproducibility
    combined_flags = [
        "--trial-timing", "--trial-console", "--adaptive-cooling", "--wddm-irq",
        "--agx-present", str(glass_repo), str(present_shaders),
        "--agx-triangle", str(glass_repo), str(render_shaders),
    ]
    out_comb_a = work / "prep-combined-a"
    out_comb_b = work / "prep-combined-b"
    audit_comb_a = run_prepare(out_comb_a, combined_flags)
    audit_comb_b = run_prepare(out_comb_b, combined_flags)

    snap_a = snapshot_dir(out_comb_a / "overlay")
    snap_b = snapshot_dir(out_comb_b / "overlay")
    if snap_a != snap_b:
        raise RuntimeError("combined overlay build is not reproducible across clean runs")
    if not (audit_comb_a.get("combined") and audit_comb_a.get("desktop_present") and
            audit_comb_a.get("native_triangles") and audit_comb_a.get("guest_writes") == "RAM"):
        raise RuntimeError(f"unexpected combined desktop.json metadata: {audit_comb_a}")

    # 2. Preserve existing 16-vCPU profiles: Mode 4 RAM, Mode 4 --live-status, Mode 5 triangle
    out_p_ram = work / "prep-present-ram"
    audit_p_ram = run_prepare(out_p_ram, [
        "--trial-timing", "--trial-console", "--adaptive-cooling",
        "--agx-present", str(glass_repo), str(present_shaders),
    ])
    out_p_live = work / "prep-present-live"
    audit_p_live = run_prepare(out_p_live, [
        "--trial-timing", "--live-status", "--adaptive-cooling",
        "--agx-present", str(glass_repo), str(present_shaders),
    ])
    # The legacy triangle-only profile has no constant upload path.
    legacy_render = render_shaders
    if (render_shaders / "shader_program.json").is_file():
        if audit_comb_a.get("sm2_bundle_sha256") != sha256((render_shaders / "g7_render_bundle.h").read_bytes()).hexdigest():
            raise RuntimeError("missing pinned SM2 bundle in combined audit")
        legacy_render = work / "render-shaders"
    out_tri = work / "prep-triangle"
    audit_tri = run_prepare(out_tri, [
        "--trial-timing", "--trial-console", "--adaptive-cooling", "--wddm-irq",
        "--agx-triangle", str(glass_repo), str(legacy_render),
    ])
    if audit_p_ram.get("combined") or audit_p_ram.get("native_triangles"):
        raise RuntimeError("Mode 4 present-RAM metadata regressed")
    if audit_p_live.get("guest_writes") != "persistent" or audit_p_live.get("combined"):
        raise RuntimeError("Mode 4 present-live metadata regressed")
    if not audit_tri.get("native_triangles") or audit_tri.get("combined"):
        raise RuntimeError("Mode 5 triangle metadata regressed")

    # 3. Real EDK2 ARM64 compilation + ABI check + dual-order link for all 4 composed overlays
    edk2_reports = {
        "combined_ram": verify_edk2_overlay(
            label="combined-ram", mode_id=6, overlay_dir=out_comb_a / "overlay",
            glass_repo=glass_repo, mu_root=mu_root, intrinsics_lib=intrinsics_lib,
            expected_imports=["g7_agx_idle", "g7_agx_run_selftest", "g7_agx_start",
                              "g7_agx_stop", "g7_agx_triangle", "g7_present_submit"],
            work=work, clang=clang, llvm_nm=llvm_nm, llvm_readobj=llvm_readobj, lld_link=lld_link,
        ),
        "present_ram": verify_edk2_overlay(
            label="present-ram", mode_id=4, overlay_dir=out_p_ram / "overlay",
            glass_repo=glass_repo, mu_root=mu_root, intrinsics_lib=intrinsics_lib,
            expected_imports=["g7_agx_idle", "g7_agx_run_selftest", "g7_agx_start",
                              "g7_agx_stop", "g7_present_submit"],
            work=work, clang=clang, llvm_nm=llvm_nm, llvm_readobj=llvm_readobj, lld_link=lld_link,
        ),
        "present_live": verify_edk2_overlay(
            label="present-live", mode_id=4, overlay_dir=out_p_live / "overlay",
            glass_repo=glass_repo, mu_root=mu_root, intrinsics_lib=intrinsics_lib,
            expected_imports=["g7_agx_idle", "g7_agx_run_selftest", "g7_agx_start",
                              "g7_agx_stop", "g7_present_submit"],
            work=work, clang=clang, llvm_nm=llvm_nm, llvm_readobj=llvm_readobj, lld_link=lld_link,
        ),
        "triangle_ram": verify_edk2_overlay(
            label="triangle-ram", mode_id=5, overlay_dir=out_tri / "overlay",
            glass_repo=glass_repo, mu_root=mu_root, intrinsics_lib=intrinsics_lib,
            expected_imports=["g7_agx_idle", "g7_agx_run_selftest", "g7_agx_start",
                              "g7_agx_stop", "g7_agx_triangle"],
            work=work, clang=clang, llvm_nm=llvm_nm, llvm_readobj=llvm_readobj, lld_link=lld_link,
        ),
    }

    # 4. Real pair.py replay verification for Mode 6 combined (with synthetic manifest + tree)
    pair_work = work / "pair-e2e"
    pair_work.mkdir(parents=True, exist_ok=True)
    fake_build_tree = pair_work / "mu-tree"
    csm_dst = fake_build_tree / "Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm"
    csm_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(out_comb_a / "overlay", csm_dst)

    fake_fd = pair_work / "MACBOOKPRO16M3MAX_EFI.fd"
    fake_fd.write_bytes(b"SYNTHETIC-OFFLINE-TEST-FD" * 64)
    fake_manifest = pair_work / "manifest.json"
    fake_manifest.write_text(json.dumps({
        "device": "j516c",
        "source": {"commit": "f7f88f02b73211e4451894990981be99b3d84dab"},
        "defines": {
            "BLD_*_AURORA_CSM_ENABLE": "TRUE",
            "BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF": "FALSE",
            "BLD_*_NTASI_ENABLE_ANS": "FALSE",
            "BLD_*_NTASI_ANS_PUBLISH_ACPI": "FALSE",
            "BLD_*_NTASI_ANS_DXE_BRINGUP": "FALSE",
            "BLD_*_NTASI_ANS_PUBLISH_BLOCK_IO": "FALSE",
            "BLD_*_NTASI_ANS_PRESERVE_FOR_OS": "FALSE",
        },
        "firmware": {"sha256": sha256_file(fake_fd)},
    }), encoding="utf-8")
    fake_tp = pair_work / "dummy_trackpad.bin"
    fake_tp.write_bytes(b"DUMMY")

    # pair.py replays prepare.py and verifies EVERY composed overlay file matches csm_dst
    # before checking trackpad SHA-256 (which is an external private blob not in repo).
    pair_res = subprocess.run([
        sys.executable, "-B", str(pair_py),
        "--manifest", str(fake_manifest),
        "--source", str(source_tree),
        "--build-tree", str(fake_build_tree),
        "--trackpad", str(fake_tp),
        "--out", str(pair_work / "paired.h"),
        "--trial-capture",
        *combined_flags,
    ], capture_output=True, text=True)
    # Expect ONLY the synthetic trackpad digest mismatch (proves prepare.py replay +
    # full byte-for-byte overlay check across all 22+ files including G7Agx.lib PASSED!).
    pair_err = (pair_res.stdout + "\n" + pair_res.stderr).strip()
    if pair_res.returncode == 0 or "firmware digest mismatch" not in pair_err:
        raise RuntimeError(f"pair.py replay did not reach post-overlay trackpad check:\n{pair_err}")

    # Verify tampering with a single byte of G7Agx.lib in build-tree IS caught by pair.py!
    tampered_lib = csm_dst / "G7Agx.lib"
    orig_lib = tampered_lib.read_bytes()
    tampered_lib.write_bytes(orig_lib[:-1] + bytes([orig_lib[-1] ^ 0xff]))
    tamper_res = subprocess.run([
        sys.executable, "-B", str(pair_py),
        "--manifest", str(fake_manifest),
        "--source", str(source_tree),
        "--build-tree", str(fake_build_tree),
        "--trackpad", str(fake_tp),
        "--out", str(pair_work / "paired2.h"),
        "--trial-capture",
        *combined_flags,
    ], capture_output=True, text=True)
    if tamper_res.returncode == 0 or "Mu build differs in G7Agx.lib" not in (tamper_res.stderr + tamper_res.stdout):
        raise RuntimeError("pair.py failed to catch tampered G7Agx.lib in combined replay")

    # 5. Negative CLI policy rejections on prepare.py & pair.py
    neg_cli: list[str] = []

    def expect_cli_reject(name: str, cmd: list[str], substr: str) -> None:
        r = subprocess.run(cmd, capture_output=True, text=True)
        txt = (r.stdout + "\n" + r.stderr).lower()
        if r.returncode == 0 or substr.lower() not in txt:
            raise RuntimeError(f"CLI negative {name!r} failed (rc={r.returncode}): {txt}")
        neg_cli.append(name)

    base_prep = [
        sys.executable, "-B", str(prepare_py),
        "--source", str(source_tree), "--smp-jit", "--cpus", "16", "--persistent",
        "--trial-timing",
    ]
    expect_cli_reject(
        "combined-excludes-live-status",
        [*base_prep, "--out", str(work / "neg-live"),
         "--live-status", "--adaptive-cooling", "--wddm-irq",
         "--agx-present", str(glass_repo), str(present_shaders),
         "--agx-triangle", str(glass_repo), str(render_shaders)],
        "ram-only",
    )
    expect_cli_reject(
        "combined-requires-wddm-irq",
        [*base_prep, "--out", str(work / "neg-noirq"),
         "--trial-console", "--adaptive-cooling",
         "--agx-present", str(glass_repo), str(present_shaders),
         "--agx-triangle", str(glass_repo), str(render_shaders)],
        "--wddm-irq",
    )
    expect_cli_reject(
        "combined-excludes-fast-display",
        [*base_prep, "--out", str(work / "neg-fast"),
         "--trial-console", "--adaptive-cooling", "--wddm-irq", "--fast-display",
         "--agx-present", str(glass_repo), str(present_shaders),
         "--agx-triangle", str(glass_repo), str(render_shaders)],
        "excludes --fast-display",
    )
    expect_cli_reject(
        "combined-requires-same-glass",
        [*base_prep, "--out", str(work / "neg-glass"),
         "--trial-console", "--adaptive-cooling", "--wddm-irq",
         "--agx-present", str(glass_repo), str(present_shaders),
         "--agx-triangle", str(mu_root), str(render_shaders)],
        "same glass",
    )
    expect_cli_reject(
        "combined-requires-distinct-shaders",
        [*base_prep, "--out", str(work / "neg-samesh"),
         "--trial-console", "--adaptive-cooling", "--wddm-irq",
         "--agx-present", str(glass_repo), str(present_shaders),
         "--agx-triangle", str(glass_repo), str(present_shaders)],
        "distinct",
    )
    expect_cli_reject(
        "pair-combined-requires-trial-capture",
        [sys.executable, "-B", str(pair_py),
         "--manifest", str(fake_manifest), "--source", str(source_tree),
         "--build-tree", str(fake_build_tree), "--trackpad", str(fake_tp),
         "--out", str(pair_work / "paired3.h"),
         *combined_flags],
        "--trial-capture",
    )

    return {
        "combined_reproducible_byte_identical": True,
        "combined_overlay_files": len(snap_a),
        "combined_g7agx_lib_bytes": audit_comb_a["library"]["size"],
        "combined_g7agx_lib_sha256": audit_comb_a["library"]["sha256"],
        "combined_max_stack_bytes": audit_comb_a["library"]["codegen_audit"]["max_stack_frame_bytes"],
        "combined_efi_probe_bytes": audit_comb_a["link"]["efi_bytes"],
        "combined_efi_probe_sha256": audit_comb_a["link"]["efi_sha256"],
        "preserved_profiles_verified": ["present_ram", "present_live", "triangle_ram"],
        "pair_replay_verified": True,
        "pair_tamper_rejected": True,
        "negative_cli_cases_rejected": neg_cli,
        "edk2_compile_and_dual_link": edk2_reports,
    }


def make_g7ram1(path: Path, serial_text: str, tag: str) -> None:
    buf = bytearray(131072)
    hdr = f"G7RAM1 final=1 failed=0 opened=0 mtp=1 tag={tag} dvfs1=3 dropped=0\n".encode("ascii")
    buf[:len(hdr)] = hdr
    ecpu = (5 << 10) | (5 << 5) | 5
    pcpu = (14 << 10) | (14 << 5) | 14
    sample = struct.Struct("<4H")
    for idx, t in enumerate((0, 10, 20)):
        sample.pack_into(buf, 512 + idx * sample.size, t, ecpu, pcpu, pcpu)
    sbytes = serial_text.encode("ascii")
    buf[65536:65536 + len(sbytes)] = sbytes
    path.write_bytes(buf)


def step_combined_receipt_tests(work: Path) -> dict:
    sys.path.insert(0, str(AGX_DIR / "render"))
    import verify_trial_receipt as vtr

    rdir = work / "combined-receipts"
    rdir.mkdir(parents=True, exist_ok=True)
    d9_cnt, d9_hash = vtr.expected_d3d_mask(False)
    ex_cnt, ex_hash = vtr.expected_d3d_mask(True)

    timing = (
        "[G7TIME] wall=1000000 pause=50000 calls=10 max=5000 io=1000 "
        "lines=100 display=2000 windows=500 late=0 ready=500 request=48000 overmax=0 over1ms=0\r\n"
        "[G7TIME] wall=2000000 pause=100000 calls=20 max=5000 io=2000 "
        "lines=200 display=4000 windows=1000 late=0 ready=1000 request=96000 overmax=0 over1ms=0\r\n"
    )
    prev = rdir / "prev.bin"
    make_g7ram1(prev, "[G7AGX] mode 1 0 0\r\n" + timing, "prev")

    good_serial = (
        "[G7AGX] mode 4 0 0\r\n"
        "[G7AGX] rtkit-running 150000 28 4000000\r\n"
        "[G7AGX] render-open 5C000000 40 0\r\n"
        "[G7AGX] render-init 0 10A 0\r\n"
        "[G7AGX] render-pass 2 8000 10A\r\n"
        "[G7AGX] compute-pass D1 5C428000 20000\r\n"
        "[G7AGX] combined-pass 2 1 1\r\n"
        "[G7AGX] desktop-ready D80 8BA D80\r\n"
        "[G7AGX] triangle-ready 80 80 40\r\n"
        "[G7GPU] first frames=1 partial=0 skipped=0 verified=1 src=1280x800(p=1280)\r\n"
        f"[G7AGX] tri-retired 1 3 4B0\r\n"
        f"[G7AGX] tri-result FFE03020 {d9_cnt:X} {d9_hash:X}\r\n"
        f"[G7AGX] tri-retired 2 4 3E8\r\n"
        f"[G7AGX] tri-result FFE0A020 {ex_cnt:X} {ex_hash:X}\r\n"
        + timing
        + "[GXPSMP] parked=15\r\n"
        "[G7AGX] power-off 0 0 0\r\n"
        "[CSM-POWER] close ack=1\r\n"
    )
    good = rdir / "good_combined.bin"
    make_g7ram1(good, good_serial, "comb_ok")
    res = vtr.verify_receipt(good, prev, profile="combined", min_trials=2, require_d3d_pair=True)
    if res["verified_draws"] != 2 or not res["combined"]["desktop_present_live"]:
        raise RuntimeError(f"unexpected combined receipt result: {res}")

    neg: list[str] = []

    def expect_reject(name: str, serial_mod: str) -> None:
        p = rdir / f"{name}.bin"
        make_g7ram1(p, serial_mod, name)
        try:
            vtr.verify_receipt(p, prev, profile="combined", min_trials=2, require_d3d_pair=True)
        except ValueError:
            neg.append(name)
            return
        raise RuntimeError(f"combined receipt negative {name!r} unexpectedly passed")

    expect_reject("missing-desktop-first", good_serial.replace("[G7GPU] first frames=1 ", "[G7GPU] stat frames=0 "))
    expect_reject("desktop-cpu-fallback", good_serial.replace("[G7GPU] first frames=1 ", "[G7GPU] first frames=1 \r\n[G7GPU] fallback-cpu src=1x1\r\n"))
    expect_reject("shared-handoff-fault", good_serial.replace("[GXPSMP] parked=15", "[G7AGX] g7s_acq_drift 5 0 1\r\n[GXPSMP] parked=15"))
    expect_reject("missing-combined-pass", good_serial.replace("[G7AGX] combined-pass 2 1 1\r\n", ""))

    return {
        "synthetic_offline_only": True,
        "positive_combined_verified_draws": res["verified_draws"],
        "negative_cases_rejected": neg,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--source", required=True, type=Path, help="Exported pinned Mu nt5 directory")
    ap.add_argument("--glass", required=True, type=Path, help="Public AuroraSilicon repo root")
    ap.add_argument("--mesa-src", required=True, type=Path, help="Public Mesa repo root")
    ap.add_argument("--mu", required=True, type=Path, help="Public Project Mu repo root")
    ap.add_argument("--present-shaders", required=True, type=Path, help="Compiled G15C present shader bundle dir")
    ap.add_argument("--render-shaders", type=Path, default=None, help="Optional precompiled render shader dir")
    ap.add_argument("--mesa-cache", type=Path, default=None, help="Optional reusable Mesa build cache")
    ap.add_argument("--report", type=Path, default=None, help="Write verifiable JSON artifact outside repo")
    args = ap.parse_args()

    source_tree = args.source.resolve()
    glass_repo = args.glass.resolve()
    mesa_src = args.mesa_src.resolve()
    mu_root = args.mu.resolve()
    present_shaders = args.present_shaders.resolve()

    if args.report is not None:
        rep_path = args.report.resolve()
        if rep_path == GLASS7_ROOT or rep_path.is_relative_to(GLASS7_ROOT):
            raise SystemExit(f"refusing --report inside Glass7 repo: {rep_path}")

    with tempfile.TemporaryDirectory(prefix="g7-combined-verify-") as tmp:
        work = Path(tmp)
        mesa_cache = args.mesa_cache.resolve() if args.mesa_cache else (work / "mesa-cache")

        # Always ensure Mesa cache is populated (via compile_g15c_render.py) so host E2E
        # links the real Mesa AGX3B validator library even when --render-shaders is given.
        compiled_render = work / "render-shaders"
        run_checked([
            sys.executable, "-B",
            str(AGX_DIR / "render/compile_g15c_render.py"),
            "--mesa-src", str(mesa_src),
            "--mesa-cache", str(mesa_cache),
            "--out", str(compiled_render),
            "--force",
        ])
        render_shaders = args.render_shaders.resolve() if args.render_shaders else compiled_render

        host_rep = step_host_combined_e2e(
            glass_repo=glass_repo,
            mesa_src=mesa_src,
            mesa_cache=mesa_cache,
            present_shaders=present_shaders,
            render_shaders=render_shaders,
            work=work,
        )
        build_rep = step_prepare_and_pair_e2e(
            source_tree=source_tree,
            glass_repo=glass_repo,
            mu_root=mu_root,
            present_shaders=present_shaders,
            render_shaders=render_shaders,
            work=work,
        )
        receipt_rep = step_combined_receipt_tests(work)

    report = {
        "schema": "glass7.agx.combined-verify.v1",
        "status": "ok",
        "executed_on_device": False,
        "qualification_boundary": (
            "Offline combined G15C desktop compute + native triangle E2E passed: "
            "dual-VM 42/42 UAT + software ASID-TLB + real Peterson TTBAT replace + "
            "upstream agxw_g15_job + 5 Mesa AGX3B validators + HAL200 CDM decoder + "
            "12 fault-injection tests, bit-identical repeat prepare.py Mode 6 build, "
            "preserved Mode 4/5 builds, real EDK2 ARM64 compilation + dual-order link, "
            "pair.py replay & tamper check, and combined G7RAM1 receipt verifier tests. "
            "Not executed on live J516c silicon."
        ),
        "host_combined_e2e": host_rep,
        "build_and_packaging_e2e": build_rep,
        "receipt_verifier_e2e": receipt_rep,
    }

    text = json.dumps(report, indent=2, sort_keys=True) + "\n"
    if args.report is not None:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(text, encoding="utf-8")
    print(text, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
