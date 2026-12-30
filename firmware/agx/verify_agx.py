#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline E2E verifier for Glass7's opt-in J516c AGX firmware self-test overlay.

Verifies end-to-end without touching live hardware, labs, private firmware, or guests:
  1. Tree hygiene: zero symlinks, zero checked-in binary blobs, MIT SPDX headers,
     and zero code/build dependency on sibling legacy Glass projects.
  2. Read-only input immutability: SHA-256 snapshot of --offline-overlay and
     --source before and after all operations.
  3. Offline LLVM-free G15C AGX3B shader compilation from public Mesa source.
  4. Real composition of all 3 opt-in modes (render, depth, boot-only),
     verifying manifest.json, evidence.sha256, COFF codegen/stack/symbol audit,
     ARM64 PE32+ EFI closed-link probe, GXP_BUILD_CAPS == 3 (no guest GPU cap),
     and Mu Platform/Features.py offline storage invariant.
  5. Real EDK2 AArch64 COFF compilation of composed AuroraCsmUefiHost.c against
     public Project Mu headers (-Wall -Werror) for all 3 modes, exact host/lib
     ABI symmetry, and dual-order lld-link against real Mu CompilerIntrinsicsLib
     (memcpy.c + memset.c) in both link orders.
  6. 9 fail-closed negative composition tests (existing out, in-repo out,
     tampered source.json, symlink in overlay, SMP overlay, radio overlay,
     already-AGX-patched overlay, missing shaders in render mode, tampered
     shader digest).
  7. Host behavioral + Mesa AGX3B stream-validator (5 validators x 5 frames) +
     AppleAgxWddm render/UAT + ZLS fail-closed + 131,072-sample readback E2E
     harness (e2e_host.c).

Produces a verifiable, repeatable JSON report artifact with --report <path>.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


AGX_DIR = Path(__file__).resolve().parent
GLASS7_ROOT = AGX_DIR.parent.parent

FORBIDDEN_BLOB_EXTS = {
    ".bin", ".lib", ".obj", ".o", ".a", ".efi", ".spv", ".page",
    ".so", ".dylib", ".dll", ".exe", ".rom", ".fd", ".fv", ".img",
}
CODE_EXTS = {".c", ".h", ".inc", ".py", ".vert", ".frag"}

AUTOGEN_H = """\
#ifndef _AUTOGENH_9B4D7E21
#define _AUTOGENH_9B4D7E21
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
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def snapshot_tree(root: Path) -> dict[str, str]:
    snap: dict[str, str] = {}
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        for name in sorted(filenames):
            p = Path(dirpath) / name
            rel = p.relative_to(root).as_posix()
            if p.is_symlink():
                snap[rel] = f"symlink:{os.readlink(p)}"
            else:
                snap[rel] = sha256_file(p)
    return snap


def resolve_tool(env_name: str, candidates: tuple[str, ...]) -> str:
    v = os.environ.get(env_name)
    if v and shutil.which(v):
        return v
    for c in candidates:
        found = shutil.which(c)
        if found:
            return found
    raise RuntimeError(f"missing required tool ({env_name} / {candidates})")


def run_checked(cmd: list[str], cwd: Path | None = None) -> str:
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if res.returncode != 0:
        detail = (res.stderr or res.stdout or "").strip()
        raise RuntimeError(f"command failed (rc={res.returncode}): {' '.join(cmd)}\n{detail}")
    return res.stdout


def check_tree_hygiene() -> dict:
    files_checked = 0
    spdx_checked = 0
    sibling_re = re.compile(r"\b(GlassXP|Glass9x)\b")
    for dirpath, dirnames, filenames in os.walk(AGX_DIR):
        dirnames[:] = [d for d in sorted(dirnames) if d != "__pycache__"]
        for d in dirnames:
            dp = Path(dirpath) / d
            if dp.is_symlink():
                raise RuntimeError(f"forbidden symlink directory: {dp}")
        for name in sorted(filenames):
            p = Path(dirpath) / name
            if name.endswith(".pyc"):
                continue
            if p.is_symlink():
                raise RuntimeError(f"forbidden symlink file: {p}")
            if p.suffix.lower() in FORBIDDEN_BLOB_EXTS:
                raise RuntimeError(f"forbidden binary/blob artifact in tree: {p}")
            raw = p.read_bytes()
            if b"\x00" in raw:
                raise RuntimeError(f"NUL byte detected in source file: {p}")
            text = raw.decode("utf-8")
            files_checked += 1
            if p.suffix.lower() in CODE_EXTS:
                head = "\n".join(text.splitlines()[:8])
                if "SPDX-License-Identifier: MIT" not in head:
                    raise RuntimeError(f"missing MIT SPDX header in {p}")
                spdx_checked += 1
                # Strip comments in verify_agx.py itself where sibling_re appears
                if p.resolve() != Path(__file__).resolve():
                    m = sibling_re.search(text)
                    if m:
                        raise RuntimeError(
                            f"forbidden sibling legacy reference {m.group(0)!r} in {p}"
                        )
    return {
        "files_checked": files_checked,
        "spdx_mit_code_files": spdx_checked,
        "symlinks": 0,
        "binary_blobs": 0,
        "sibling_glass_code_deps": 0,
    }


def verify_evidence_file(out_dir: Path) -> int:
    ev = out_dir / "evidence.sha256"
    if not ev.is_file():
        raise RuntimeError(f"missing {ev}")
    count = 0
    for line in ev.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line:
            continue
        parts = line.split(None, 1)
        if len(parts) != 2:
            raise RuntimeError(f"malformed evidence line in {ev}: {line!r}")
        digest, rel = parts
        target = out_dir / rel.strip()
        if not target.is_file():
            raise RuntimeError(f"missing evidence file: {target}")
        actual = sha256_file(target)
        if actual != digest:
            raise RuntimeError(f"evidence digest mismatch for {target}: {actual} != {digest}")
        count += 1
    if count < 5:
        raise RuntimeError(f"suspiciously few evidence entries ({count}) in {ev}")
    return count


def verify_edk2_compile_and_link(
    *,
    mode: str,
    overlay_dir: Path,
    glass_repo: Path,
    mu_root: Path,
    work: Path,
    clang: str,
    llvm_lib: str,
    llvm_nm: str,
    llvm_readobj: str,
    lld_link: str,
    intrinsics_lib: Path,
) -> dict:
    edk_dir = work / f"edk2-{mode}"
    edk_dir.mkdir(parents=True, exist_ok=True)
    autogen = edk_dir / "AutoGen.h"
    autogen.write_text(AUTOGEN_H, encoding="utf-8")

    host_obj = edk_dir / "AuroraCsmUefiHost.obj"
    run_checked([
        clang,
        "--target=aarch64-windows-msvc",
        "-c", "-O3",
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
        str(overlay_dir / "AuroraCsmUefiHost.c"),
        "-o", str(host_obj),
    ])

    hdr = run_checked([llvm_readobj, "--file-header", str(host_obj)])
    if "IMAGE_FILE_MACHINE_ARM64" not in hdr:
        raise RuntimeError(f"AuroraCsmUefiHost.obj ({mode}) is not ARM64 COFF")

    undef_lines = run_checked([llvm_nm, "--undefined-only", str(host_obj)]).splitlines()
    undef = {line.strip().split()[-1] for line in undef_lines if line.strip()}
    def_lines = run_checked([llvm_nm, "--defined-only", str(host_obj)]).splitlines()
    defined = {line.strip().split()[-1] for line in def_lines if line.strip()}

    for forbidden in ("__chkstk", "___chkstk_ms", "_fltused"):
        if forbidden in undef:
            raise RuntimeError(f"AuroraCsmUefiHost.obj ({mode}) references forbidden {forbidden}")

    agx_imports = sorted(s for s in undef if s.startswith(("g7_agx_", "g7_render_", "g7r_", "agxw_", "ntasi_")))
    agx_exports = sorted(s for s in defined if s.startswith("g7_agx_"))
    expected_imports = ["g7_agx_run_selftest", "g7_agx_start", "g7_agx_stop"]
    expected_exports = ["g7_agx_delay", "g7_agx_log", "g7_agx_map", "g7_agx_overlap", "g7_agx_reserve"]
    if agx_imports != expected_imports:
        raise RuntimeError(f"{mode} host AGX imports mismatch: {agx_imports} != {expected_imports}")
    if agx_exports != expected_exports:
        raise RuntimeError(f"{mode} host AGX exports mismatch: {agx_exports} != {expected_exports}")

    # Compile EFI link probe and verify BOTH link orders against real Mu CompilerIntrinsicsLib.
    mode_id = {"boot-only": 1, "render": 2, "depth": 3}[mode]
    probe_obj = edk_dir / "probe.obj"
    run_checked([
        clang,
        "--target=aarch64-windows-msvc",
        "-std=c11", "-c", "-O2",
        "-ffreestanding", "-fno-builtin", "-fshort-wchar",
        "-fno-stack-protector", "-mno-stack-arg-probe", "-mstrict-align",
        "-Wall", "-Wextra", "-Werror",
        f"-DG7_AGX_MODE={mode_id}",
        "-I", str(AGX_DIR / "include/freestanding"),
        "-I", str(AGX_DIR / "include"),
        "-I", str(glass_repo / "drivers/AppleAgxWddm/core"),
        "-I", str(AGX_DIR / "render"),
        str(AGX_DIR / "src/g7_agx_efi_link_probe.c"),
        "-o", str(probe_obj),
    ])
    g7agx_lib = overlay_dir / "G7Agx.lib"
    efi_a = edk_dir / "order_a_agx_first.efi"
    efi_b = edk_dir / "order_b_intrinsics_first.efi"
    base_link = [
        lld_link,
        "/subsystem:efi_application",
        "/entry:EfiMain",
        "/nodefaultlib",
        "/machine:arm64",
        "/opt:ref",
        str(probe_obj),
    ]
    run_checked([*base_link, str(g7agx_lib), str(intrinsics_lib), f"/out:{efi_a}"])
    run_checked([*base_link, str(intrinsics_lib), str(g7agx_lib), f"/out:{efi_b}"])

    return {
        "host_obj_bytes": host_obj.stat().st_size,
        "host_agx_imports": agx_imports,
        "host_agx_exports": agx_exports,
        "dual_order_intrinsics_link_ok": True,
        "order_a_efi_bytes": efi_a.stat().st_size,
        "order_b_efi_bytes": efi_b.stat().st_size,
    }


def build_mu_compiler_intrinsics_lib(
    mu_root: Path, work: Path, clang: str, llvm_lib: str
) -> Path:
    ci_dir = mu_root / "MU_BASECORE/MdePkg/Library/CompilerIntrinsicsLib"
    out_dir = work / "mu-intrinsics"
    out_dir.mkdir(parents=True, exist_ok=True)
    objs = []
    for name in ("memcpy.c", "memset.c"):
        obj = out_dir / (Path(name).stem + ".obj")
        run_checked([
            clang,
            "--target=aarch64-windows-msvc",
            "-c", "-O2",
            "-ffreestanding", "-fno-builtin", "-fshort-wchar",
            "-fno-stack-protector", "-mno-stack-arg-probe",
            str(ci_dir / name),
            "-o", str(obj),
        ])
        objs.append(obj)
    lib = out_dir / "CompilerIntrinsicsLib.lib"
    run_checked([llvm_lib, f"/out:{lib}", *(str(o) for o in objs)])
    return lib


def run_negative_compose_tests(
    *,
    offline_overlay: Path,
    source_tree: Path,
    glass_repo: Path,
    mu_root: Path,
    shader_dir: Path,
    existing_out: Path,
    work: Path,
) -> list[dict]:
    compose_py = AGX_DIR / "compose.py"
    neg_dir = work / "neg"
    neg_dir.mkdir(parents=True, exist_ok=True)
    results: list[dict] = []

    def expect_fail(name: str, args: list[str], expect_substr: str) -> None:
        res = subprocess.run(
            [sys.executable, str(compose_py), *args],
            capture_output=True,
            text=True,
        )
        combined = (res.stderr + "\n" + res.stdout).strip()
        if res.returncode == 0:
            raise RuntimeError(f"negative test {name!r} unexpectedly succeeded")
        if expect_substr.lower() not in combined.lower():
            raise RuntimeError(
                f"negative test {name!r} failed without expected diagnostic {expect_substr!r}:\n{combined}"
            )
        results.append({"name": name, "rejected": True, "diagnostic_matched": expect_substr})

    base_args = [
        "--source", str(source_tree),
        "--offline-overlay", str(offline_overlay),
        "--glass", str(glass_repo),
        "--mu", str(mu_root),
        "--mode", "boot-only",
    ]

    # 1. Existing output directory refused
    expect_fail("existing-output", [*base_args, "--out", str(existing_out)], "already exists")

    # 2. Output inside Glass7 Git repo refused
    expect_fail(
        "output-inside-repo",
        [*base_args, "--out", str(AGX_DIR / "_forbidden_out")],
        "outside",
    )

    # 3. Missing shader source in render mode refused
    expect_fail(
        "render-missing-shaders",
        [
            "--source", str(source_tree),
            "--offline-overlay", str(offline_overlay),
            "--glass", str(glass_repo),
            "--mode", "render",
            "--out", str(neg_dir / "out-noshader"),
        ],
        "--shader-dir",
    )

    # 4. Tampered Mu source.json refused
    bad_src = neg_dir / "bad-source"
    shutil.copytree(source_tree, bad_src)
    sj = bad_src / "source.json"
    sj_data = json.loads(sj.read_text(encoding="utf-8"))
    sj_data["patch_sha256"] = "0" * 64
    sj.write_text(json.dumps(sj_data), encoding="utf-8")
    expect_fail(
        "tampered-source-json",
        [
            "--source", str(bad_src),
            "--offline-overlay", str(offline_overlay),
            "--glass", str(glass_repo),
            "--mode", "boot-only",
            "--out", str(neg_dir / "out-badsrc"),
        ],
        "unexpected mu export",
    )

    # 5. Symlink inside offline overlay refused
    sym_ov = neg_dir / "sym-overlay"
    shutil.copytree(offline_overlay, sym_ov)
    (sym_ov / "evil_link.txt").symlink_to("/etc/hosts")
    expect_fail(
        "symlink-in-overlay",
        [
            "--source", str(source_tree),
            "--offline-overlay", str(sym_ov),
            "--glass", str(glass_repo),
            "--mode", "boot-only",
            "--out", str(neg_dir / "out-sym"),
        ],
        "symlink",
    )

    # 6. SMP overlay refused
    smp_ov = neg_dir / "smp-overlay"
    shutil.copytree(offline_overlay, smp_ov)
    host_c = smp_ov / "AuroraCsmUefiHost.c"
    host_c.write_text(
        host_c.read_text(encoding="utf-8").replace("ReqVcpus = 1u;", "ReqVcpus = 2u;", 1),
        encoding="utf-8",
    )
    expect_fail(
        "smp-overlay-refused",
        [
            "--source", str(source_tree),
            "--offline-overlay", str(smp_ov),
            "--glass", str(glass_repo),
            "--mode", "boot-only",
            "--out", str(neg_dir / "out-smp"),
        ],
        "single-cpu",
    )

    # 7. Radio overlay refused
    radio_ov = neg_dir / "radio-overlay"
    shutil.copytree(offline_overlay, radio_ov)
    (radio_ov / "G9Wifi.lib").write_bytes(b"stub")
    expect_fail(
        "radio-overlay-refused",
        [
            "--source", str(source_tree),
            "--offline-overlay", str(radio_ov),
            "--glass", str(glass_repo),
            "--mode", "boot-only",
            "--out", str(neg_dir / "out-radio"),
        ],
        "radio",
    )

    # 8. Already-AGX-patched overlay refused
    expect_fail(
        "already-agx-patched",
        [
            "--source", str(source_tree),
            "--offline-overlay", str(existing_out / "overlay"),
            "--glass", str(glass_repo),
            "--mode", "boot-only",
            "--out", str(neg_dir / "out-repatch"),
        ],
        "already",
    )

    # 9. Tampered shader bundle digest refused
    bad_sh = neg_dir / "bad-shaders"
    shutil.copytree(shader_dir, bad_sh)
    (bad_sh / "g7_render_bundle.h").write_text(
        (bad_sh / "g7_render_bundle.h").read_text(encoding="utf-8") + "\n/* tampered */\n",
        encoding="utf-8",
    )
    expect_fail(
        "tampered-shader-digest",
        [
            "--source", str(source_tree),
            "--offline-overlay", str(offline_overlay),
            "--glass", str(glass_repo),
            "--mode", "render",
            "--shader-dir", str(bad_sh),
            "--out", str(neg_dir / "out-badsh"),
        ],
        "digest",
    )

    return results


def run_host_mesa_e2e(
    *,
    shader_dir: Path,
    mesa_cache: Path,
    glass_repo: Path,
    mesa_src: Path,
    work: Path,
) -> dict:
    core = glass_repo / "drivers/AppleAgxWddm/core"
    agx_sub = mesa_src / "src/aurora"
    if not agx_sub.is_dir():
        agx_sub = mesa_src / "src/asahi"
    bin_path = work / "e2e_host"
    cc = resolve_tool("CC", ("cc", "clang"))
    cmd = [
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare",
        "-DHAVE_PTHREAD", "-DHAVE_STRUCT_TIMESPEC", "-DMESA_DEBUG=0",
        "-I", str(AGX_DIR / "include"),
        "-I", str(AGX_DIR / "render"),
        "-I", str(shader_dir),
        "-I", str(core),
        "-I", str(mesa_src / "src"),
        "-I", str(mesa_src / "include"),
        "-I", str(agx_sub / "drm-shim"),
        "-I", str(agx_sub / "isa"),
        "-I", str(agx_sub / "lib"),
        "-I", str(agx_sub / "genxml"),
        "-I", str(mesa_cache / "agx-gen"),
        "-I", str(mesa_cache / "agx-gen" / agx_sub.name / "genxml"),
        str(AGX_DIR / "e2e_host.c"),
        str(AGX_DIR / "src/g7_agx_j516c_contract.c"),
        str(AGX_DIR / "src/g7_agx_g15c_compat.c"),
        str(AGX_DIR / "render/g7_depth.c"),
        str(AGX_DIR / "render/g7_render_encode.c"),
        str(AGX_DIR / "render/g7_depth_probe.c"),
        str(core / "agx_uat.c"),
        str(core / "agxw_contract.c"),
        str(core / "agxw_profile.c"),
        str(core / "agxw_kernel_uat.c"),
        str(core / "agxw_agx3_render.c"),
        str(core / "agxw_agx3_translate.c"),
        str(agx_sub / "drm-shim/asahi_agx3b_stream_validator.c"),
        str(agx_sub / "drm-shim/asahi_g15s_stream_gate.c"),
        str(shader_dir / "agx3b_disasm.c"),
        str(mesa_cache / "libg7_aurora_agx.a"),
        "-lm",
        "-o", str(bin_path),
    ]
    run_checked(cmd)
    out = run_checked([str(bin_path)])
    return json.loads(out)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--offline-overlay", required=True, type=Path)
    ap.add_argument("--source", required=True, type=Path)
    ap.add_argument("--glass", required=True, type=Path, help="Public AuroraSilicon repo root")
    ap.add_argument("--mesa-src", required=True, type=Path, help="Public Mesa repo root")
    ap.add_argument("--mu", required=True, type=Path, help="Public Project Mu repo root")
    ap.add_argument("--mesa-cache", type=Path, default=None, help="Optional reusable Mesa cache outside repo")
    ap.add_argument("--report", type=Path, default=None, help="Write verifiable JSON artifact here")
    args = ap.parse_args()

    offline_overlay = args.offline_overlay.resolve()
    source_tree = args.source.resolve()
    glass_repo = args.glass.resolve()
    mesa_src = args.mesa_src.resolve()
    mu_root = args.mu.resolve()

    if args.report is not None:
        rep_path = args.report.resolve()
        if rep_path == GLASS7_ROOT or rep_path.is_relative_to(GLASS7_ROOT):
            raise SystemExit(f"refusing --report inside Glass7 repo: {rep_path}")

    clang = resolve_tool("CLANG", ("/opt/homebrew/opt/llvm/bin/clang", "clang"))
    llvm_lib = resolve_tool("LLVM_LIB", ("/opt/homebrew/opt/llvm/bin/llvm-lib", "llvm-lib"))
    llvm_nm = resolve_tool("LLVM_NM", ("/opt/homebrew/opt/llvm/bin/llvm-nm", "llvm-nm"))
    llvm_readobj = resolve_tool("LLVM_READOBJ", ("/opt/homebrew/opt/llvm/bin/llvm-readobj", "llvm-readobj"))
    lld_link = resolve_tool("LLD_LINK", ("/opt/homebrew/bin/lld-link", "/opt/homebrew/opt/llvm/bin/lld-link", "lld-link"))

    # 1. Tree hygiene
    hygiene = check_tree_hygiene()

    # 2. Snapshot read-only inputs BEFORE running anything
    overlay_before = snapshot_tree(offline_overlay)
    source_before = snapshot_tree(source_tree)

    with tempfile.TemporaryDirectory(prefix="g7-agx-verify-") as tmp:
        work = Path(tmp)
        mesa_cache = args.mesa_cache.resolve() if args.mesa_cache else (work / "mesa-cache")
        shader_dir = work / "shaders"

        # 3. Compile G15C AGX3B render shaders from public Mesa source (LLVM-free)
        run_checked([
            sys.executable,
            str(AGX_DIR / "render/compile_g15c_render.py"),
            "--mesa-src", str(mesa_src),
            "--mesa-cache", str(mesa_cache),
            "--out", str(shader_dir),
            "--force",
        ])
        shader_meta = json.loads((shader_dir / "render_shaders.json").read_text(encoding="utf-8"))

        # 4. Build Mu's real CompilerIntrinsicsLib (memcpy.c + memset.c) once
        intrinsics_lib = build_mu_compiler_intrinsics_lib(mu_root, work, clang, llvm_lib)

        # 5. Compose & verify all 3 modes (render, depth, boot-only) + EDK2 compile/link
        mode_reports: dict[str, dict] = {}
        for mode in ("render", "depth", "boot-only"):
            out_dir = work / f"out-{mode}"
            compose_cmd = [
                sys.executable,
                str(AGX_DIR / "compose.py"),
                "--source", str(source_tree),
                "--offline-overlay", str(offline_overlay),
                "--glass", str(glass_repo),
                "--mu", str(mu_root),
                "--mode", mode,
                "--out", str(out_dir),
            ]
            if mode != "boot-only":
                compose_cmd.extend(["--shader-dir", str(shader_dir)])
            run_checked(compose_cmd)

            manifest = json.loads((out_dir / "manifest.json").read_text(encoding="utf-8"))
            evidence_entries = verify_evidence_file(out_dir)

            # Assert key safety invariants in manifest
            host_info = manifest["host"]
            audit = manifest["agx_library"]["codegen_audit"]
            probe = manifest["efi_closed_link_probe"]
            if host_info["gxp_build_caps"] != 3 or host_info["gxp_gpu_cap_enabled"]:
                raise RuntimeError(f"{mode}: guest GPU cap invariant violated")
            if not host_info["gpu_stopped_before_guest"] or not host_info["single_cpu_only"]:
                raise RuntimeError(f"{mode}: host isolation invariant violated")
            if audit["chkstk_references"] != 0 or audit["fltused_references"] != 0 or audit["duplicate_symbols"] != 0:
                raise RuntimeError(f"{mode}: COFF codegen audit failed")
            if probe["imports"] != 0 or probe["machine"] != "IMAGE_FILE_MACHINE_ARM64":
                raise RuntimeError(f"{mode}: EFI closed-link probe failed")

            # Assert untouched base overlay files remain byte-identical
            ov_out = out_dir / "overlay"
            for name in overlay_before:
                if name == "AuroraCsmUefiHost.c":
                    continue
                if sha256_file(ov_out / name) != overlay_before[name]:
                    raise RuntimeError(f"{mode}: base overlay file {name} unexpectedly modified")

            edk2_rep = verify_edk2_compile_and_link(
                mode=mode,
                overlay_dir=ov_out,
                glass_repo=glass_repo,
                mu_root=mu_root,
                work=work,
                clang=clang,
                llvm_lib=llvm_lib,
                llvm_nm=llvm_nm,
                llvm_readobj=llvm_readobj,
                lld_link=lld_link,
                intrinsics_lib=intrinsics_lib,
            )

            mode_reports[mode] = {
                "g7agx_lib_bytes": manifest["agx_library"]["size"],
                "g7agx_lib_sha256": manifest["agx_library"]["sha256"],
                "max_stack_frame_bytes": audit["max_stack_frame_bytes"],
                "efi_probe_bytes": probe["efi_bytes"],
                "evidence_entries": evidence_entries,
                "storage_audited": manifest["storage_flags_audit"] is not None,
                "edk2": edk2_rep,
            }

        # 6. Negative fail-closed compose tests
        negative_tests = run_negative_compose_tests(
            offline_overlay=offline_overlay,
            source_tree=source_tree,
            glass_repo=glass_repo,
            mu_root=mu_root,
            shader_dir=shader_dir,
            existing_out=work / "out-render",
            work=work,
        )

        # 7. Host behavioral + Mesa AGX3B stream-validator + AppleAgxWddm + UAT E2E
        host_e2e = run_host_mesa_e2e(
            shader_dir=shader_dir,
            mesa_cache=mesa_cache,
            glass_repo=glass_repo,
            mesa_src=mesa_src,
            work=work,
        )

    # 8. Assert read-only inputs are 100% untouched byte-for-byte
    overlay_after = snapshot_tree(offline_overlay)
    source_after = snapshot_tree(source_tree)
    if overlay_after != overlay_before:
        raise RuntimeError("read-only --offline-overlay mutated during verification")
    if source_after != source_before:
        raise RuntimeError("read-only --source mutated during verification")

    report = {
        "schema": "glass7.firmware.agx.verify.v1",
        "status": "ok",
        "executed_on_device": False,
        "qualification_boundary": (
            "Offline host + cross-compilation + EDK2/Mu compile & dual-order link + "
            "Mesa AGX3B stream-validator + AppleAgxWddm render/UAT E2E passed; "
            "not yet executed on live J516c silicon."
        ),
        "tree_hygiene": hygiene,
        "readonly_inputs_immutable": {
            "offline_overlay_files": len(overlay_before),
            "source_files": len(source_before),
            "byte_identical": True,
        },
        "shaders": {
            "mesa_commit": shader_meta.get("mesa_commit"),
            "vs_bytes": shader_meta["shaders"]["vs"]["main_bytes"],
            "vs_instrs": shader_meta["shaders"]["vs"]["agx3b_instrs"],
            "fs_bytes": shader_meta["shaders"]["fs"]["main_bytes"],
            "fs_instrs": shader_meta["shaders"]["fs"]["agx3b_instrs"],
            "bg_bytes": shader_meta["shaders"]["bg_clear"]["main_bytes"],
            "bg_instrs": shader_meta["shaders"]["bg_clear"]["agx3b_instrs"],
            "eot_bytes": shader_meta["shaders"]["eot_store"]["main_bytes"],
            "eot_instrs": shader_meta["shaders"]["eot_store"]["agx3b_instrs"],
            "bundle_sha256": shader_meta["outputs"]["g7_render_bundle.h"],
        },
        "modes": mode_reports,
        "negative_compose_tests": negative_tests,
        "host_mesa_uat_e2e": host_e2e,
    }

    text = json.dumps(report, indent=2, sort_keys=True) + "\n"
    if args.report is not None:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(text, encoding="utf-8")
    print(text, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
