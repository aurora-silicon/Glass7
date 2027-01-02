#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Explicit opt-in offline J516c AGX G15C firmware self-test overlay composer.

Copies an existing offline single-CPU Glass7 AuroraCsm overlay read-only into a
fresh private output directory outside all repositories, builds G7Agx.lib from
public AuroraSilicon/drivers/AppleAgxWddm/core strictly by reference (zero
vendoring, zero external blobs, zero sibling legacy Glass dependency), compiles
real G15C AGX3B shaders from GLSL via public Aurora Mesa (for render/depth
modes), audits ARM64 COFF codegen/symbols/stack frames, runs a real ARM64
PE32+ EFI closed-link probe via lld-link, and attaches the single-shot BSP
self-test to AuroraCsmUefiHost.c and AuroraCsm.inf.

The self-test runs once on a disposable single-CPU offline NT6 boot before
guest startup, verifies readback on CPU, and unconditionally powers the GPU off
before Windows boots. GXP_CAP_GPU remains 0, all captures/uploads/TempSave stay
disabled, cooling hooks remain intact, and Stage-1 MMIO guarding remains full.
"""

from __future__ import annotations

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
GLASS7_ROOT = HERE.parents[1]

MU_PIN = "f7f88f02b73211e4451894990981be99b3d84dab"
MU_NT5_RECEIPT = "4d28da826944a15b6714d19ab1695a77e162c2e44882215bb8471540cc5fcd48"
CSM_REL = Path("Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm")

STORAGE_DEFINES = (
    "BLD_*_NTASI_ENABLE_ANS",
    "BLD_*_NTASI_ANS_PUBLISH_ACPI",
    "BLD_*_NTASI_ANS_DXE_BRINGUP",
    "BLD_*_NTASI_ANS_PUBLISH_BLOCK_IO",
    "BLD_*_NTASI_ANS_PRESERVE_FOR_OS",
)
FORBIDDEN_SMC_TOKENS = ("Ftst", "F0Md", "F1Md", "F0Tg", "F1Tg", "smc_write")

REQUIRED_OFFLINE_FILES = (
    "AuroraCsmUefiHost.c",
    "AuroraCsmBios.c",
    "AuroraCsmDevices.c",
    "AuroraCsmMachine.h",
    "AuroraCsmCpu.c",
    "Glass7Disk.inc",
)

UPSTREAM_CORE_SOURCES = (
    "agxw_g15_boot.c",
    "agxw_g15_job.c",
    "agxw_boot_common.c",
    "agxw_rtkit_common.c",
    "agxw_job_common.c",
    "agx_uat.c",
    "agxw_kernel_uat.c",
    "agxw_agx3_translate.c",
    "agxw_agx3_compute.c",
    "agxw_agx3_render.c",
    "agxw_agx3_sksm.c",
    "agxw_profile.c",
    "agxw_contract.c",
)

LIBC_SOURCES = (
    "src/g7_agx_libc_memcpy.c",
    "src/g7_agx_libc_memmove.c",
    "src/g7_agx_libc_memset.c",
    "src/g7_agx_libc_memcmp.c",
)

EXPECTED_HOST_IMPORTS = frozenset({
    "g7_agx_log",
    "g7_agx_delay",
    "g7_agx_map",
    "g7_agx_overlap",
    "g7_agx_reserve",
})

EXPECTED_LIB_EXPORTS = frozenset({
    "g7_agx_start",
    "g7_agx_stop",
    "g7_agx_run_selftest",
})

MODE_IDS = {
    "boot-only": 1,
    "render": 2,
    "depth": 3,
}

TARGET_CFLAGS = (
    "--target=aarch64-windows-msvc",
    # Disable the per-object COFF timestamp (clang-cl /Brepro) so the
    # audited static library can be compared across fresh builds.
    "-Xclang", "-mno-incremental-linker-compatible",
    "-std=c11",
    "-O2",
    "-fshort-wchar",
    "-ffreestanding",
    "-fno-builtin",
    "-fno-stack-protector",
    "-mno-stack-arg-probe",
    "-mstrict-align",
    "-ffunction-sections",
    "-fdata-sections",
    "-Wall",
    "-Wextra",
    "-Werror",
)


class ComposeError(ValueError):
    """Fail-closed AGX self-test composition or audit error."""


def fail(msg: str) -> None:
    raise ComposeError(msg)


def resolve_tool(env_name: str, candidates: tuple[str, ...]) -> str:
    env_val = os.environ.get(env_name)
    if env_val:
        p = Path(env_val)
        if p.is_file() and os.access(p, os.X_OK):
            return str(p)
        found = shutil.which(env_val)
        if found:
            return found
        fail(f"{env_name}={env_val!r} is not executable")
    for cand in candidates:
        p = Path(cand)
        if p.is_absolute():
            if p.is_file() and os.access(p, os.X_OK):
                return str(p)
        else:
            found = shutil.which(cand)
            if found:
                return found
    fail(f"required tool for {env_name} not found (tried {', '.join(candidates)})")
    raise AssertionError("unreachable")


def _discover_llvm_bins() -> tuple[str, ...]:
    bins: list[str] = []
    env_bin = os.environ.get("LLVM_BIN")
    if env_bin:
        bins.append(env_bin)
    hb_prefix = os.environ.get("HOMEBREW_PREFIX")
    if hb_prefix:
        bins.append(str(Path(hb_prefix) / "opt/llvm/bin"))
        bins.append(str(Path(hb_prefix) / "bin"))
    brew = shutil.which("brew")
    if brew:
        res = subprocess.run([brew, "--prefix", "llvm"], capture_output=True, text=True)
        if res.returncode == 0 and res.stdout.strip():
            llvm_dir = Path(res.stdout.strip()) / "bin"
            if str(llvm_dir) not in bins:
                bins.append(str(llvm_dir))
        brew_bin = str(Path(brew).resolve().parent)
        if brew_bin not in bins:
            bins.append(brew_bin)
    return tuple(bins)


def resolve_tools() -> dict[str, str]:
    llvm_bins = _discover_llvm_bins()

    def cands(name: str) -> tuple[str, ...]:
        return tuple(str(Path(b) / name) for b in llvm_bins) + (name,)

    return {
        "clang": resolve_tool("CLANG", cands("clang")),
        "llvm_ar": resolve_tool("LLVM_AR", cands("llvm-ar")),
        "llvm_nm": resolve_tool("LLVM_NM", cands("llvm-nm")),
        "llvm_objdump": resolve_tool("LLVM_OBJDUMP", cands("llvm-objdump")),
        "llvm_readobj": resolve_tool("LLVM_READOBJ", cands("llvm-readobj")),
        "lld_link": resolve_tool("LLD_LINK", cands("lld-link")),
    }


def validate_target_board(target: str = "j516c") -> dict | None:
    if not isinstance(target, str) or not re.fullmatch(r"[a-z][a-z0-9]{2,15}", target):
        fail(f"invalid target board slug: {target!r}")
    board_path = GLASS7_ROOT / "targets/boards" / f"{target}.json"
    if board_path.is_symlink():
        fail(f"refusing symlink board profile: {board_path}")
    if board_path.is_file():
        prof = json.loads(board_path.read_text(encoding="utf-8"))
        if prof.get("schema") != "glass7.target.v2" or prof.get("slug") != target:
            fail(f"malformed glass7.target.v2 board profile: {board_path.name}")
        if prof.get("qualification") != "qualified":
            fail(
                f"target board {target!r} has qualification={prof.get('qualification')!r}; "
                "only qualified targets may compose live AGX overlays"
            )
        return prof
    if target != "j516c":
        fail(f"unknown target board {target!r} (no profile under targets/boards/)")
    return None


def tool_version(path: str) -> str:
    res = subprocess.run([path, "--version"], capture_output=True, text=True)
    text = (res.stdout or res.stderr).strip()
    return text.splitlines()[0] if text else "unknown"


def sha256_file(path: Path) -> str:
    h = sha256()
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def run_checked(cmd: list[str], *, input_text: str | None = None) -> str:
    res = subprocess.run(cmd, input=input_text, capture_output=True, text=True)
    if res.returncode != 0:
        detail = (res.stdout + "\n" + res.stderr).strip()
        fail(f"command failed (rc={res.returncode}): {' '.join(cmd)}\n{detail}")
    return res.stdout


def replace_exact(text: str, old: str, new: str, label: str, *, count: int = 1) -> str:
    actual = text.count(old)
    if actual != count:
        fail(f"anchor mismatch for {label}: expected {count} match(es), found {actual}")
    return text.replace(old, new)


def ensure_no_symlinks(root: Path, label: str) -> None:
    if root.is_symlink():
        fail(f"refusing symlink for {label}: {root}")
    if root.is_dir():
        for item in root.rglob("*"):
            if item.is_symlink():
                fail(f"refusing symlink inside {label}: {item.name}")


def validate_output_path(out: Path, forbidden_roots: tuple[Path, ...]) -> Path:
    if out.is_symlink() or out.exists():
        fail("output path already exists or is a symlink; choose a fresh private directory")
    if out.parent.is_symlink():
        fail("refusing symlink output parent directory")
    resolved = out.resolve()
    for root in forbidden_roots:
        r = root.resolve()
        if resolved == r or resolved.is_relative_to(r):
            fail("output path must be outside Glass7 and all input directories")
    cur = resolved.parent
    while True:
        if (cur / ".git").exists():
            fail("refusing private AGX output inside a Git repository")
        if cur.parent == cur:
            break
        cur = cur.parent
    return resolved


def verify_mu_export(source: Path) -> dict:
    ensure_no_symlinks(source, "source")
    manifest_path = source / "source.json"
    if not manifest_path.is_file():
        fail("missing source.json in Mu export")
    raw = manifest_path.read_bytes()
    if sha256(raw).hexdigest() != MU_NT5_RECEIPT:
        fail("unexpected Mu export receipt, guest or revision")
    info = json.loads(raw)
    if (info["schema"], info["mu"], info["target"], info["guest"]) != (
        1,
        MU_PIN,
        "j516c",
        "nt5",
    ):
        fail("wrong Mu firmware profile")
    files: dict[str, str] = {}
    for entry in sorted(source.rglob("*")):
        if entry.is_symlink() or not (entry.is_file() or entry.is_dir()):
            fail("unexpected link or special file in Mu export")
        if entry.is_file() and entry != manifest_path:
            files[str(entry.relative_to(source))] = sha256_file(entry)
    if files != info["files"]:
        fail("modified Mu export")
    return info


def verify_mu_storage_flags(mu: Path, target: str = "j516c") -> dict:
    try:
        raw = subprocess.check_output(
            ["git", "-C", str(mu), "show", f"{MU_PIN}:Platform/Features.py"],
            stderr=subprocess.PIPE,
        )
    except subprocess.CalledProcessError as exc:
        fail(
            f"cannot read Platform/Features.py at pinned Mu {MU_PIN[:12]}: "
            f"{exc.stderr.decode(errors='replace').strip()}"
        )
    ns: dict = {}
    exec(compile(raw, "Platform/Features.py", "exec"), ns)
    with_feats = ("csm",)
    without_feats = ("storage", "wireless")
    resolved_defines = dict(ns["defines"](target, with_=with_feats, without=without_feats))
    resolved_on = sorted(ns["resolve"](target, with_=with_feats, without=without_feats))
    for define in STORAGE_DEFINES:
        val = resolved_defines.get(define)
        if val != "FALSE":
            fail(f"unsafe storage flag {define}={val!r}; all 5 ANS flags must be FALSE")
    if resolved_defines.get("BLD_*_AURORA_CSM_ENABLE") != "TRUE":
        fail("BLD_*_AURORA_CSM_ENABLE did not resolve TRUE")
    if resolved_defines.get("BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF", "0") not in ("0", "FALSE"):
        fail("wireless handoff must remain disabled in offline AGX self-test build")
    return {
        "mu_pin": MU_PIN,
        "features_py_sha256": sha256(raw).hexdigest(),
        "mu_build_args": [target, "--with", "csm", "--without", "storage", "--without", "wireless"],
        "resolved_features_on": resolved_on,
        "storage_defines": {k: resolved_defines[k] for k in STORAGE_DEFINES},
        "csm_define": resolved_defines["BLD_*_AURORA_CSM_ENABLE"],
    }


def git_rev_parse(repo: Path) -> str | None:
    res = subprocess.run(
        ["git", "--no-optional-locks", "-C", str(repo), "rev-parse", "HEAD"],
        capture_output=True,
        text=True,
    )
    return res.stdout.strip() if res.returncode == 0 else None


def parse_depfile(dep_path: Path) -> list[Path]:
    raw = dep_path.read_text(encoding="utf-8").replace("\\\n", " ")
    if ":" not in raw:
        return []
    rhs = raw.split(":", 1)[1]
    seen: set[Path] = set()
    out: list[Path] = []
    for tok in rhs.split():
        p = Path(tok).resolve()
        if p.is_file() and p not in seen:
            seen.add(p)
            out.append(p)
    return out


def verify_shader_dir(shader_dir: Path) -> dict:
    ensure_no_symlinks(shader_dir, "shader-dir")
    receipt_path = shader_dir / "render_shaders.json"
    bundle_path = shader_dir / "g7_render_bundle.h"
    if not receipt_path.is_file() or not bundle_path.is_file():
        fail(f"shader directory missing render_shaders.json or g7_render_bundle.h: {shader_dir}")
    receipt = json.loads(receipt_path.read_bytes())
    vs_src = HERE / "render/shaders/g7_raster.vert"
    fs_src = HERE / "render/shaders/g7_raster.frag"
    if (
        receipt.get("schema") != "glass7.agx.render-shaders.v1"
        or receipt.get("chip") != "G15C"
        or receipt.get("vs_source_sha256") != sha256_file(vs_src)
        or receipt.get("fs_source_sha256") != sha256_file(fs_src)
    ):
        fail("shader receipt does not match current Glass7 G15C GLSL sources")
    outputs = receipt.get("outputs") or {}
    if "g7_render_bundle.h" not in outputs:
        fail("shader receipt missing g7_render_bundle.h digest")
    for name, expected in outputs.items():
        p = shader_dir / name
        if not p.is_file() or sha256_file(p) != expected:
            fail(f"shader artifact digest mismatch: {name}")
    return receipt


def audit_objects(
    tools: dict[str, str],
    all_objs: list[Path],
    work_dir: Path,
) -> dict:
    def_by_obj: dict[str, set[str]] = {}
    undef_by_obj: dict[str, set[str]] = {}
    comdat_any_by_obj: dict[str, set[str]] = {}

    for obj in all_objs:
        hdr = run_checked([tools["llvm_readobj"], "--file-headers", str(obj)])
        if "IMAGE_FILE_MACHINE_ARM64" not in hdr:
            fail(f"{obj.name} is not an ARM64 COFF object")

        sym_dump = run_checked([tools["llvm_readobj"], "--symbols", str(obj)])
        comdat_any_sections: set[int] = set()
        comdat_any_syms: set[str] = set()
        cur_name: str | None = None
        cur_sec: int | None = None
        cur_storage: str | None = None
        for line in sym_dump.splitlines():
            s = line.strip()
            if s == "Symbol {":
                cur_name = None
                cur_sec = None
                cur_storage = None
            elif s.startswith("Name: "):
                cur_name = s[len("Name: "):]
            elif s.startswith("Section: "):
                m_sec = re.search(r"\((\d+)\)$", s)
                cur_sec = int(m_sec.group(1)) if m_sec else None
            elif s.startswith("StorageClass: "):
                cur_storage = s[len("StorageClass: "):]
            elif s.startswith("Selection: Any") and cur_sec is not None:
                comdat_any_sections.add(cur_sec)
            elif s == "}":
                if (
                    cur_name
                    and cur_sec in comdat_any_sections
                    and cur_storage
                    and cur_storage.startswith("External")
                ):
                    comdat_any_syms.add(cur_name)
        comdat_any_by_obj[obj.name] = comdat_any_syms

        nm_out = run_checked([tools["llvm_nm"], "--no-sort", str(obj)])
        defs: set[str] = set()
        undefs: set[str] = set()
        for line in nm_out.splitlines():
            parts = line.split()
            if len(parts) == 2 and parts[0] == "U":
                undefs.add(parts[1])
            elif len(parts) >= 3 and parts[1] in ("T", "D", "R", "B", "C"):
                defs.add(parts[2])
        def_by_obj[obj.name] = defs
        undef_by_obj[obj.name] = undefs

    seen: dict[str, str] = {}
    dups: list[str] = []
    comdat_merges: list[str] = []
    for obj in all_objs:
        for sym in sorted(def_by_obj[obj.name]):
            if sym in seen:
                prev = seen[sym]
                if sym in comdat_any_by_obj[obj.name] and sym in comdat_any_by_obj[prev]:
                    comdat_merges.append(f"{sym}: {prev} + {obj.name}")
                else:
                    dups.append(f"{sym}: {prev} and {obj.name}")
            seen[sym] = obj.name
    if dups:
        fail("duplicate symbols detected in G7Agx.lib:\n" + "\n".join(dups))

    all_defs = set().union(*(def_by_obj[o.name] for o in all_objs))
    all_undefs = set().union(*(undef_by_obj[o.name] for o in all_objs)) - all_defs

    for bad in ("__chkstk", "___chkstk_ms", "_fltused"):
        if bad in all_undefs:
            fail(f"disallowed symbol {bad} referenced in freestanding G7Agx.lib")

    unexpected = sorted(all_undefs - EXPECTED_HOST_IMPORTS)
    if unexpected:
        fail(f"unexpected unresolved symbols in G7Agx.lib: {unexpected}")

    missing_exports = sorted(EXPECTED_LIB_EXPORTS - all_defs)
    if missing_exports:
        fail(f"missing required exports in G7Agx.lib: {missing_exports}")

    unaligned_simd = re.compile(r"\bstur\s+q[0-9]+")
    chkstk_call = re.compile(r"\bbl\b.*__chkstk")
    violations: list[str] = []
    frames: list[dict] = []

    for obj in all_objs:
        dis = run_checked([tools["llvm_objdump"], "-d", str(obj)])
        cur_fn: str | None = None
        body: list[str] = []

        def flush_fn() -> None:
            if cur_fn is None:
                return
            joined = "\n".join(body)
            sz = sum(
                int(v, 0)
                for v in re.findall(r"\bsub\s+sp,\s*sp,\s*#(0x[0-9a-fA-F]+|[0-9]+)", joined)
            )
            sz += sum(
                int(v, 0)
                for v in re.findall(r"\[sp,\s*#-(0x[0-9a-fA-F]+|[0-9]+)\]!", joined)
            )
            frames.append({"object": obj.name, "function": cur_fn, "bytes": sz})

        for line in dis.splitlines():
            m_fn = re.match(r"^[0-9a-fA-F]+ <([^>]+)>:$", line)
            if m_fn:
                flush_fn()
                cur_fn = m_fn.group(1)
                body = []
                continue
            body.append(line)
            if unaligned_simd.search(line) is not None:
                violations.append(f"{obj.name}:{cur_fn}: {line.strip()}")
            if chkstk_call.search(line) is not None:
                violations.append(f"{obj.name}:{cur_fn}: {line.strip()}")
        flush_fn()

    if violations:
        fail("disallowed ARM64 codegen detected:\n" + "\n".join(violations[:20]))

    frames.sort(key=lambda item: (-item["bytes"], item["object"], item["function"]))
    return {
        "machine": "IMAGE_FILE_MACHINE_ARM64",
        "object_count": len(all_objs),
        "duplicate_symbols": 0,
        "strict_align_violations": 0,
        "fltused_references": 0,
        "chkstk_references": 0,
        "comdat_any_merges": sorted(comdat_merges),
        "host_imports": sorted(all_undefs),
        "exports": sorted(EXPECTED_LIB_EXPORTS),
        "top_stack_frames": frames[:15],
        "max_stack_frame_bytes": frames[0]["bytes"] if frames else 0,
    }


def run_efi_closed_link_probe(
    tools: dict[str, str],
    lib_path: Path,
    core_dir: Path,
    work_dir: Path,
    mode: str,
    *,
    accel2d: bool = False,
    render3d: bool = False,
) -> dict:
    probe_obj = work_dir / "g7_agx_efi_link_probe.obj"
    efi_path = work_dir / "g7_agx_link_probe.efi"
    map_path = work_dir / "g7_agx_link_probe.map"
    mode_id = (
        6 if mode == "combined"
        else 5 if mode == "triangle"
        else 4 if mode == "present"
        else MODE_IDS[mode]
    )

    run_checked([
        tools["clang"],
        *TARGET_CFLAGS,
        f"-DG7_AGX_MODE={mode_id}",
        *(("-DG7_ACCEL2D=1",) if accel2d else ()),
        *(("-mgeneral-regs-only", "-DG7_RENDER3D=1", "-I", str(HERE / "render"),
           "-I", str(GLASS7_ROOT / "drivers/graphics/wddm")) if render3d else ()),
        "-I", str(HERE / "include/freestanding"),
        "-I", str(HERE / "include"),
        "-I", str(core_dir),
        "-c", str(HERE / "src/g7_agx_efi_link_probe.c"),
        "-o", str(probe_obj),
    ])
    run_checked([
        tools["lld_link"],
        "/machine:arm64",
        "/subsystem:efi_application",
        "/entry:EfiMain",
        "/nodefaultlib",
        "/opt:ref",
        "/opt:icf",
        "/Brepro",
        f"/map:{map_path}",
        f"/out:{efi_path}",
        str(probe_obj),
        str(lib_path),
    ])
    ro_out = run_checked([
        tools["llvm_readobj"],
        "--file-headers",
        "--coff-imports",
        str(efi_path),
    ])
    if "IMAGE_FILE_MACHINE_ARM64" not in ro_out:
        fail("EFI closed-link probe is not IMAGE_FILE_MACHINE_ARM64")
    if "IMAGE_SUBSYSTEM_EFI_APPLICATION" not in ro_out:
        fail("EFI closed-link probe is not IMAGE_SUBSYSTEM_EFI_APPLICATION")
    if "Import {" in ro_out:
        fail("EFI closed-link probe unexpectedly contains DLL imports")

    map_text = map_path.read_text(encoding="utf-8")
    required = [
        "EfiMain",
        "g7_agx_start",
        "g7_agx_stop",
        "g7_agx_run_selftest",
        "agxw_g15_boot_run",
        "agxw_g15_boot_gpu_off",
        "g7_agx_j516c_validate_resources",
        "g7_agx_j516c_init_boot_config",
        "g7_agx_soc_lookup",
        "g7_agx_soc_validate_resources",
    ]
    if mode in ("render", "depth", "triangle", "combined"):
        required.extend([
            "agxw_g15_job_open",
            "agxw_g15_job_submit",
            "agxw_g15_job_service",
            "g7_render_encode_frame",
            "g7_render_submit_frame",
            "g7r_depth_validate_render_cmd",
        ])
    if mode == "depth":
        required.extend([
            "g7_render_submit_init_depth",
            "g7r_depth_probe_build_pass",
            "g7r_depth_probe_verify_pass",
        ])
    if mode == "present":
        required.extend([
            "g7_present_open",
            "g7_present_submit",
            "g7_present_close",
            "g7_agx_idle",
            "agxw_g15_job_open_compute",
            "agxw_g15_job_submit_compute",
        ])
    if mode == "triangle":
        required.extend([
            "g7_agx_triangle",
            "g7_agx_idle",
            "g7_render_submit_close",
        ])
    if mode == "combined":
        required.extend([
            "g7_present_open_shared",
            "g7_present_submit",
            "g7_present_close",
            "g7_render_submit_init_shared",
            "g7_render_submit_close",
            "g7_agx_shared_job_init",
            "g7_agx_shared_job_register_open",
            "g7_agx_shared_job_attach_vm",
            "g7_agx_shared_job_acquire",
            "g7_agx_shared_job_idle",
            "g7_agx_shared_job_close",
            "g7_agx_triangle",
            "g7_agx_idle",
            "agxw_g15_job_open_compute",
            "agxw_g15_job_submit_compute",
            "agxw_g15_job_rebind_ex",
            "agxw_g15_job_handoff_fast",
            "agxw_g15_boot_replace_context",
        ])
    if accel2d:
        required.extend([
            "g7_agx_alloc_accel2d_pool",
            "g7_agx_2d_open",
            "g7_agx_2d_submit_batch",
            "g7_agx_2d_sync",
            "g7_agx_2d_is_faulted",
            "g7_agx_2d_get_telemetry",
            "g7_2d_open",
            "g7_2d_submit_batch",
            "g7_2d_sync",
            "g7_2d_close",
        ])
    if render3d:
        required.extend([
            "g7_agx_3d_open",
            "g7_agx_3d_submit_batch",
            "g7_agx_3d_reset_soft",
            "g7_agx_3d_is_faulted",
            "g7_agx_3d_close",
            "g7_render3d_open",
            "g7_render3d_submit_batch",
            "g7_render3d_reset",
            "g7_render3d_close",
            "g7_3d_ail_compute_layout",
            "g7_3d_shader_cache_init",
            "g7_3d_shader_cache_get_or_compile",
            "g7_3d_agx_compile_sm2",
            "g7_agx3b_begin",
            "g7_agx3b_finish",
        ])
    missing = [
        sym for sym in required
        if not re.search(rf"(?<![A-Za-z0-9_]){re.escape(sym)}(?![A-Za-z0-9_])", map_text)
    ]
    if missing:
        fail(f"EFI closed-link map missing required live symbols: {missing}")

    return {
        "efi_bytes": efi_path.stat().st_size,
        "efi_sha256": sha256_file(efi_path),
        "machine": "IMAGE_FILE_MACHINE_ARM64",
        "subsystem": "IMAGE_SUBSYSTEM_EFI_APPLICATION",
        "imports": 0,
        "verified_live_symbols": required,
    }


def build_agx_library(
    *,
    glass_root: Path,
    mode: str,
    shader_dir: Path | None,
    render_shader_dir: Path | None = None,
    sm2_pin: str | None = None,
    accel2d: bool = False,
    zerocopy: bool = False,
    render3d: bool = False,
    target: str = "j516c",
    work_dir: Path,
    overlay_dir: Path,
    tools: dict[str, str],
) -> tuple[dict, dict, dict[str, str]]:
    validate_target_board(target)
    core_dir = glass_root / "drivers/AppleAgxWddm/core"
    if not core_dir.is_dir():
        fail(f"missing upstream AuroraSilicon core directory: {core_dir}")

    obj_dir = work_dir / "obj"
    dep_dir = work_dir / "deps"
    inc_work = work_dir / "geninc"
    obj_dir.mkdir(mode=0o700, parents=True)
    dep_dir.mkdir(mode=0o700, parents=True)
    inc_work.mkdir(mode=0o700, parents=True)

    if mode in ("render", "depth", "triangle"):
        if shader_dir is None:
            fail(f"mode {mode!r} requires compiled G15C render shaders")
        shutil.copyfile(shader_dir / "g7_render_bundle.h", inc_work / "g7_render_bundle.h")
    if mode == "present":
        if shader_dir is None:
            fail("desktop conversion requires the compiled present shader")
        shutil.copyfile(shader_dir / "g7_present_bundle.h", inc_work / "g7_present_bundle.h")
    if mode == "combined":
        if shader_dir is None or render_shader_dir is None:
            fail("combined mode requires both compiled present and render shaders")
        shutil.copyfile(shader_dir / "g7_present_bundle.h", inc_work / "g7_present_bundle.h")
        shutil.copyfile(render_shader_dir / "g7_render_bundle.h", inc_work / "g7_render_bundle.h")
    if sm2_pin and (mode != "combined" or sha256_file(inc_work / "g7_render_bundle.h") != sm2_pin):
        fail("SM2 requires the pinned combined render bundle")

    base_inc = [
        HERE / "include/freestanding",
        HERE / "include",
        core_dir,
        HERE / "render",
        inc_work,
    ]
    if mode in ("present", "combined"):
        base_inc.append(HERE / "present")
    if accel2d:
        if mode not in ("present", "combined"):
            fail("accel2d requires present or combined mode")
        base_inc.append(GLASS7_ROOT / "drivers/graphics/wddm")
    if zerocopy and not accel2d:
        fail("zerocopy requires accel2d=True")
    if render3d:
        if mode not in ("present", "combined"):
            fail("render3d requires present or combined mode")
        wddm_inc = GLASS7_ROOT / "drivers/graphics/wddm"
        if wddm_inc not in base_inc:
            base_inc.append(wddm_inc)
    upstream_deps: set[Path] = set()
    objs: list[Path] = []

    def compile_one(src: Path, extra_flags: tuple[str, ...] = ()) -> Path:
        obj = obj_dir / (src.stem + ".obj")
        dep = dep_dir / (src.stem + ".d")
        r3d_no_fp = ("-mgeneral-regs-only",) if render3d else ()
        cmd = [
            tools["clang"],
            *TARGET_CFLAGS,
            *r3d_no_fp,
            *extra_flags,
            *(arg for p in base_inc for arg in ("-I", str(p))),
            "-MMD",
            "-MF", str(dep),
            "-c", str(src),
            "-o", str(obj),
        ]
        run_checked(cmd)
        for p in parse_depfile(dep):
            if p.is_relative_to(glass_root):
                upstream_deps.add(p)
        objs.append(obj)
        return obj

    for name in UPSTREAM_CORE_SOURCES:
        src = core_dir / name
        if not src.is_file():
            fail(f"missing required upstream core file: {src}")
        compile_one(src)

    for rel in (
        "src/g7_agx_g15c_compat.c",
        "src/g7_agx_j516c_contract.c",
        "host/g7_agx_soc_contract.c",
    ):
        compile_one(HERE / rel)

    if mode in ("render", "depth", "present", "triangle", "combined"):
        compile_one(HERE / "src/g7_agx_shared_job.c")
    if mode in ("render", "depth", "triangle", "combined"):
        for rel in (
            "render/g7_depth.c",
            "render/g7_render_encode.c",
            "render/g7_render_submit.c",
        ):
            compile_one(HERE / rel)
    if mode == "depth":
        compile_one(HERE / "render/g7_depth_probe.c")
    if mode in ("present", "combined"):
        compile_one(HERE / "present/g7_present_submit.c")
    if accel2d:
        compile_one(HERE / "present/g7_2d_submit.c")
    if zerocopy:
        compile_one(HERE / "present/g7_zerocopy_present.c")
    if render3d:
        required_r3d = (
            "render/g7_render3d_shaders.h",
            "render/g7_3d_ail.c",
            "render/g7_3d_agx3b_emit.c",
            "render/g7_3d_agx_shader.c",
            "render/g7_render3d_encode.c",
            "render/g7_render3d_submit.c",
        )
        for rel in required_r3d:
            if not (HERE / rel).is_file():
                fail(f"missing required render3d file: {HERE / rel}")
        r3d_cflags = (
            "-DG7_3D_HAS_SHADER_BUNDLE=1",
            "-DG7_3D_HAS_RUNTIME_SHADER=1",
        )
        compile_one(HERE / "render/g7_3d_ail.c")
        compile_one(HERE / "render/g7_3d_agx3b_emit.c")
        compile_one(HERE / "render/g7_3d_agx_shader.c")
        compile_one(HERE / "render/g7_render3d_encode.c", r3d_cflags)
        compile_one(HERE / "render/g7_render3d_submit.c", r3d_cflags)

    # Desktop composition has its own RAM-only admission and cannot be
    # selected through the single-CPU pre-guest self-test interface.
    mode_id = (
        6 if mode == "combined"
        else 5 if mode == "triangle"
        else 4 if mode == "present"
        else MODE_IDS[mode]
    )
    compile_one(
        HERE / "host/g7_agx_platform.c",
        ("-march=armv8.5-a", f"-DG7_AGX_MODE={mode_id}",
         *(("-DG7_PINNED_SM2=1",) if sm2_pin else ()),
         *(("-DG7_ACCEL2D=1",) if accel2d else ()),
         *(("-DG7_ZEROCOPY_SCANOUT=1",) if zerocopy else ()),
         *(("-DG7_RENDER3D=1", "-DG7_3D_HAS_SHADER_BUNDLE=1", "-DG7_3D_HAS_RUNTIME_SHADER=1") if render3d else ())),
    )

    for rel in LIBC_SOURCES:
        compile_one(HERE / rel)

    codegen = audit_objects(tools, objs, work_dir)

    lib_path = overlay_dir / "G7Agx.lib"
    run_checked([tools["llvm_ar"], "rcs", str(lib_path), *(str(o) for o in objs)])
    os.chmod(lib_path, 0o600)

    efi_probe = run_efi_closed_link_probe(
        tools, lib_path, core_dir, work_dir, mode,
        accel2d=accel2d, render3d=render3d,
    )

    lib_meta = {
        "library": "G7Agx.lib",
        "size": lib_path.stat().st_size,
        "sha256": sha256_file(lib_path),
        "codegen_audit": codegen,
    }
    referenced_upstream = {
        str(p.relative_to(glass_root)): sha256_file(p)
        for p in sorted(upstream_deps)
    }
    return lib_meta, efi_probe, referenced_upstream


def patch_inf(inf_src: Path, inf_dst: Path, *, accel2d: bool = False,
              zerocopy: bool = False, render3d: bool = False) -> None:
    text = inf_src.read_text(encoding="utf-8")
    if "G7Agx.lib" in text:
        fail("AuroraCsm.inf already links G7Agx.lib")
    extra_cc = ""
    if accel2d:
        extra_cc += " -DG7_ACCEL2D"
    if zerocopy:
        extra_cc += " -DG7_ZEROCOPY_SCANOUT"
    if render3d:
        extra_cc += " -DG7_RENDER3D"
    text = replace_exact(
        text,
        "  CLANGPDB:*_*_AARCH64_CC_FLAGS = -O3 -Wno-unused-function -Wno-unused-variable",
        f"  CLANGPDB:*_*_AARCH64_CC_FLAGS = -O3 -Wno-unused-function -Wno-unused-variable{extra_cc}\n\n"
        "  CLANGPDB:*_*_AARCH64_DLINK_FLAGS = $(WORKSPACE)/Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm/G7Agx.lib",
        "inf_dlink_g7agx",
    )
    inf_dst.write_text(text, encoding="utf-8")
    os.chmod(inf_dst, 0o600)


def patch_uefi_host_c(path: Path, mode: str) -> dict:
    orig = path.read_text(encoding="utf-8")
    if "G7AgxHost.inc" in orig or "G7AgxSelfTest" in orig:
        fail("AuroraCsmUefiHost.c already contains AGX self-test hooks")
    if "G9Radio.inc" in orig or "G9Wifi" in orig or "#define GXP_BUILD_CAPS       0x7u" in orig:
        fail("refusing radio-enabled overlay; AGX self-test requires an offline base overlay")
    if "ReqVcpus = 2u;" in orig or "nt_smp" in orig or "CsmApStart" in orig:
        fail("refusing multi-CPU/SMP overlay; AGX self-test requires a single-CPU offline base overlay")

    text = orig
    text = replace_exact(
        text,
        '#include "Glass7Disk.inc"\n',
        '#include "Glass7Disk.inc"\n'
        f"#define G7_AGX_MODE_ID {MODE_IDS[mode]}u\n"
        '#include "G7AgxHost.inc"\n',
        "host_include_g7agx",
    )
    text = replace_exact(
        text,
        "  UINT32 RestartCount = 0;\nRestartGuest:\n",
        "  G7AgxSelfTest (H);\n\n  UINT32 RestartCount = 0;\nRestartGuest:\n",
        "host_selftest_before_restart_guest",
    )
    for indent, label in (
        ("      ", "host_stop_before_close_power_terminal"),
        ("    ", "host_stop_before_close_power_init_fail"),
        ("  ", "host_stop_before_close_power_exit"),
    ):
        hook = "\n" + indent + "CloseLegacyPower (H);"
        text = replace_exact(
            text,
            hook,
            "\n" + indent + "g7_agx_stop ();" + hook,
            label,
        )

    # Post-transform fail-closed safety audits.
    if text.count("{") - text.count("}") != orig.count("{") - orig.count("}"):
        fail("internal check failed: brace balance changed in AuroraCsmUefiHost.c")
    for token in FORBIDDEN_SMC_TOKENS:
        if token in text and token not in orig:
            fail(f"safety check failed: forbidden SMC token {token!r} introduced")
    if "cooling reliability patch v1" not in text or "CloseLegacyPower (" not in text:
        fail("safety check failed: cooling reliability patch marker lost")
    if "STATIC BOOLEAN CaptureOff = TRUE;" not in text or "CaptureOff = FALSE;" in text:
        fail("safety check failed: CaptureOff policy violated")
    if "STATIC BOOLEAN G9Private = TRUE;" not in text:
        fail("safety check failed: G9Private policy violated")
    for func in ("TempSave", "TempSend"):
        if re.search(rf"(?<!STATIC BOOLEAN )\b{func}\s*\(", text):
            fail(f"upload safety check failed: live {func}() call remained")
    if "#define GXP_BUILD_CAPS       0x3u" not in text:
        fail("safety check failed: GXP_BUILD_CAPS must remain 0x3u (offline, GPU cap off)")
    if text.count("G7AgxSelfTest (H);") != 1:
        fail("safety check failed: G7AgxSelfTest must be invoked exactly once")
    if text.index("G7AgxSelfTest (H);") >= text.index("RestartGuest:"):
        fail("safety check failed: G7AgxSelfTest must run strictly before RestartGuest:")
    if "UefiCollectTtbr0DeviceRanges" not in text or "MinGuardBase" not in text:
        fail("safety check failed: Stage-1 TTBR0 MMIO guard altered")

    path.write_text(text, encoding="utf-8")
    return {
        "mode": mode,
        "mode_id": MODE_IDS[mode],
        "jit_enabled": ("ScratchBytes, BootMode, WantTso, TRUE))" in text),
        "single_cpu_only": True,
        "offline_only": True,
        "gxp_build_caps": 0x3,
        "gxp_gpu_cap_enabled": False,
        "captures_enabled": False,
        "uploads_enabled": False,
        "stage1_mmio_guard_intact": True,
        "gpu_stopped_before_guest": True,
    }


def collect_overlay_digests(overlay: Path) -> dict[str, dict]:
    records: dict[str, dict] = {}
    for p in sorted(overlay.rglob("*")):
        if not p.is_file():
            continue
        rel = str(p.relative_to(overlay))
        kind = "text" if p.suffix.lower() in (".c", ".h", ".inc", ".inf", ".json") else "binary"
        records[rel] = {"kind": kind, "size": p.stat().st_size, "sha256": sha256_file(p)}
    return records


def compose(args: argparse.Namespace) -> dict:
    source = args.source.resolve()
    offline_overlay = args.offline_overlay.resolve()
    glass_root = args.glass.resolve()
    mu_repo = args.mu.resolve() if args.mu else None
    mesa_src = args.mesa_src.resolve() if args.mesa_src else None
    mesa_tools = args.mesa_tools.resolve() if args.mesa_tools else None
    shader_dir_in = args.shader_dir.resolve() if args.shader_dir else None
    mesa_cache = args.mesa_cache.resolve() if args.mesa_cache else None

    if args.mode in ("render", "depth"):
        provided = sum(x is not None for x in (mesa_src, mesa_tools, shader_dir_in))
        if provided != 1:
            fail(f"--mode {args.mode} requires exactly one of --mesa-src, --mesa-tools, or --shader-dir")
    else:
        if any(x is not None for x in (mesa_src, mesa_tools, shader_dir_in)):
            fail("--mode boot-only does not accept --mesa-src, --mesa-tools, or --shader-dir")

    forbidden = [GLASS7_ROOT, source, offline_overlay, glass_root]
    for opt in (mu_repo, mesa_src, mesa_tools, shader_dir_in):
        if opt is not None:
            forbidden.append(opt)
    out = validate_output_path(args.out, tuple(forbidden))

    ensure_no_symlinks(HERE, "firmware/agx")
    ensure_no_symlinks(offline_overlay, "offline-overlay")
    if not offline_overlay.is_dir():
        fail("--offline-overlay must be an existing directory")
    for req in REQUIRED_OFFLINE_FILES:
        if not (offline_overlay / req).is_file():
            fail(f"--offline-overlay is missing required Glass7 offline file: {req}")
    if (offline_overlay / "AuroraCsmCore.c").exists():
        fail("refusing SMP offline overlay containing AuroraCsmCore.c")
    if (offline_overlay / "G9Wifi.lib").exists() or (offline_overlay / "G9Radio.inc").exists():
        fail("refusing radio overlay; AGX self-test requires an offline base overlay")
    if (offline_overlay / "G7Agx.lib").exists() or (offline_overlay / "G7AgxHost.inc").exists():
        fail("input overlay already contains AGX self-test artifacts")

    target = getattr(args, "target", "j516c")
    render3d = bool(getattr(args, "render3d", False))
    validate_target_board(target)
    if render3d:
        fail("--render3d requires desktop present or combined mode (VM_present)")

    source_info = verify_mu_export(source)
    storage_audit = verify_mu_storage_flags(mu_repo, target=target) if mu_repo is not None else None
    tools = resolve_tools()

    out.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent, prefix=".glass7-agx-") as tmp:
        stage = Path(tmp) / "out"
        stage.mkdir(mode=0o700)
        overlay = stage / "overlay"
        overlay.mkdir(mode=0o700)
        work_dir = stage / "work"
        work_dir.mkdir(mode=0o700)

        offline_digests: dict[str, str] = {}
        for item in sorted(offline_overlay.iterdir()):
            if item.is_symlink() or not item.is_file():
                fail(f"unexpected non-regular entry in --offline-overlay: {item.name}")
            dst = overlay / item.name
            shutil.copyfile(item, dst)
            os.chmod(dst, 0o600)
            offline_digests[item.name] = sha256_file(item)

        shader_receipt: dict | None = None
        active_shader_dir: Path | None = None
        if args.mode in ("render", "depth"):
            if shader_dir_in is not None:
                shader_receipt = verify_shader_dir(shader_dir_in)
                active_shader_dir = shader_dir_in
            else:
                built_shaders = stage / "shaders"
                cmd = [
                    sys.executable,
                    "-B",
                    str(HERE / "render/compile_g15c_render.py"),
                    "--out", str(built_shaders),
                ]
                if mesa_src is not None:
                    cmd.extend(["--mesa-src", str(mesa_src)])
                else:
                    assert mesa_tools is not None
                    cmd.extend(["--mesa-tools", str(mesa_tools)])
                if mesa_cache is not None:
                    cmd.extend(["--mesa-cache", str(mesa_cache)])
                run_checked(cmd)
                shader_receipt = verify_shader_dir(built_shaders)
                active_shader_dir = built_shaders

        lib_meta, efi_probe, referenced_upstream = build_agx_library(
            glass_root=glass_root,
            mode=args.mode,
            shader_dir=active_shader_dir,
            render3d=render3d,
            target=target,
            work_dir=work_dir,
            overlay_dir=overlay,
            tools=tools,
        )

        shutil.copyfile(HERE / "host/G7AgxHost.inc", overlay / "G7AgxHost.inc")
        os.chmod(overlay / "G7AgxHost.inc", 0o600)
        patch_inf(source / CSM_REL / "AuroraCsm.inf", overlay / "AuroraCsm.inf")
        host_meta = patch_uefi_host_c(overlay / "AuroraCsmUefiHost.c", args.mode)

        # Verify every untouched offline overlay file stayed byte-for-byte identical.
        for name, expected_sha in offline_digests.items():
            if name == "AuroraCsmUefiHost.c":
                continue
            if sha256_file(overlay / name) != expected_sha:
                fail(f"unexpected mutation of untouched overlay file {name}")

        if not args.keep_intermediate:
            shutil.rmtree(work_dir)

        evidence_files = sorted(f for f in stage.rglob("*") if f.is_file())
        evidence_path = stage / "evidence.sha256"
        evidence_path.write_text(
            "".join(f"{sha256_file(f)}  {f.relative_to(stage)}\n" for f in evidence_files),
            encoding="utf-8",
        )
        os.chmod(evidence_path, 0o600)

        manifest = {
            "schema": "glass7.firmware.agx.v1",
            "target": {
                "slug": "j516c",
                "soc": "t6031",
                "chip_id": "0x6031",
                "board_id": "0x46",
                "gpu": "G15C (26B123/26C60)",
            },
            "mu_pin": MU_PIN,
            "mu_source_receipt": MU_NT5_RECEIPT,
            "base_source_patch_sha256": source_info.get("patch"),
            "storage_flags_audit": storage_audit,
            "offline_overlay_input_sha256": offline_digests,
            "upstream_agx_core": {
                "git_head": git_rev_parse(glass_root),
                "referenced_files": referenced_upstream,
            },
            "shaders": shader_receipt,
            "agx_library": lib_meta,
            "efi_closed_link_probe": efi_probe,
            "tools": {k: {"path": v, "version": tool_version(v)} for k, v in tools.items()},
            "host": host_meta,
            "overlay_files": collect_overlay_digests(overlay),
        }
        manifest_path = stage / "manifest.json"
        manifest_path.write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        os.chmod(manifest_path, 0o600)

        stage.rename(out)

    return manifest


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument(
        "--source",
        required=True,
        type=Path,
        help="verified pinned Mu nt5 export directory (read-only)",
    )
    p.add_argument(
        "--offline-overlay",
        required=True,
        type=Path,
        help="existing offline single-CPU Glass7 overlay directory (read-only)",
    )
    p.add_argument(
        "--glass",
        required=True,
        type=Path,
        help="public AuroraSilicon checkout containing drivers/AppleAgxWddm/core (read-only)",
    )
    p.add_argument(
        "--out",
        required=True,
        type=Path,
        help="fresh private output directory outside all repositories and inputs",
    )
    p.add_argument(
        "--mode",
        choices=("render", "depth", "boot-only"),
        default="render",
        help="self-test mode: render (default, 2-pass 128x128 triangle + readback), "
        "depth (3-pass Z32F occlusion + readback), or boot-only (RTKit boot + power-off)",
    )
    p.add_argument(
        "--mesa-src",
        type=Path,
        help="public Aurora Mesa checkout for LLVM-free G15C shader compilation (read-only)",
    )
    p.add_argument(
        "--mesa-tools",
        type=Path,
        help="optional prebuilt Mesa native-tools root (bin, build, src; read-only)",
    )
    p.add_argument(
        "--shader-dir",
        type=Path,
        help="optional prebuilt receipt-verified directory from render/compile_g15c_render.py",
    )
    p.add_argument(
        "--mesa-cache",
        type=Path,
        help="optional private directory outside repos to cache Mesa build artifacts",
    )
    p.add_argument(
        "--mu",
        type=Path,
        help="optional public Mu clone to audit pinned Platform/Features.py offline storage flags",
    )
    p.add_argument(
        "--target",
        default="j516c",
        help="target board slug from targets/boards/<slug>.json (default: j516c)",
    )
    p.add_argument(
        "--render3d",
        action="store_true",
        help="opt-in render3d compilation path (only permitted for VM_present desktop/combined builds)",
    )
    p.add_argument(
        "--keep-intermediate",
        action="store_true",
        help="retain intermediate work/ object files inside --out",
    )
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    os.umask(0o077)
    args = parse_args(argv)
    try:
        manifest = compose(args)
    except ComposeError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    print(
        json.dumps(
            {
                "status": "ok",
                "schema": manifest["schema"],
                "mode": manifest["host"]["mode"],
                "jit_enabled": manifest["host"]["jit_enabled"],
                "gxp_build_caps": manifest["host"]["gxp_build_caps"],
                "gxp_gpu_cap_enabled": manifest["host"]["gxp_gpu_cap_enabled"],
                "g7agx_lib_sha256": manifest["agx_library"]["sha256"],
                "efi_probe_bytes": manifest["efi_closed_link_probe"]["efi_bytes"],
                "max_stack_frame_bytes": manifest["agx_library"]["codegen_audit"]["max_stack_frame_bytes"],
                "storage_audited": manifest["storage_flags_audit"] is not None,
            },
            indent=2,
            sort_keys=True,
        )
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
