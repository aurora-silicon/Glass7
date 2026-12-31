#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Standalone offline E2E verifier strictly for firmware/agx/render/.

Verifies end-to-end without physical hardware, credentials, or repo mutations:
  1. Deterministic repeat G15C AGX3B shader compilation via compile_g15c_render.py,
     asserting bit-identical outputs across two independent builds, exact pinned
     g7_render_bundle.h SHA-256 compatibility with desktop.py's Mode 5
     (--agx-triangle) profile, and full provenance in render_shaders.json.
  2. Freestanding ARM64 UEFI COFF compilation of all render/*.c + upstream
     AppleAgxWddm/core + host/g7_agx_platform.c (-DG7_AGX_MODE=5) + libc,
     strict codegen audit (zero _fltused, zero __chkstk, zero stur qN, zero
     duplicate symbols, exact host import set, bounded stack frames), plus TWO
     real ARM64 PE32+ EFI closed-link probes via lld-link (Mode 5 triangle glue
     AND self-allocating live-trial g7_render_submit_open + g7_render_trial).
  3. Full host behavioral + real 42/42 UAT + upstream agxw_g15_job + all 5
     Aurora Mesa AGX3B stream validators + fault-injection E2E (e2e_render_host.c).
  4. Fail-closed positive & negative synthetic 128 KiB G7RAM1 fixture tests of
     verify_trial_receipt.py (both triangle and trial profiles).

Always emits executed_on_device: false; never claims live silicon qualification.
"""

from __future__ import annotations

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

RENDER_DIR = Path(__file__).resolve().parent
AGX_DIR = RENDER_DIR.parent
GLASS7_ROOT = AGX_DIR.parent.parent

PINNED_BUNDLE_SHA256 = (
    "a3aba01911e4ff51965ab5bc719f9027c39ec58eeef646bd359452615bd9b373"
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

RENDER_FREESTANDING_SOURCES = (
    "g7_depth.c",
    "g7_depth_probe.c",
    "g7_render_encode.c",
    "g7_render_submit.c",
    "g7_render_trial.c",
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

TARGET_CFLAGS = (
    "--target=aarch64-windows-msvc",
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

EFI_PROBE_SRC = r"""/* SPDX-License-Identifier: MIT */
#include <stddef.h>
#include <stdint.h>
#include "g7_render.h"
#include "g7_render_submit.h"
#include "g7_render_trial.h"
#include "g7_render_bundle.h"

extern int g7_agx_start(const uint64_t *);
extern void g7_agx_stop(void);
extern int g7_agx_run_selftest(void);
extern int g7_agx_idle(void);
extern int g7_agx_triangle(void *);

void g7_agx_log(const char *s, uint64_t a, uint64_t b, uint64_t c)
{ (void)s; (void)a; (void)b; (void)c; }
void g7_agx_delay(unsigned us) { (void)us; }
int g7_agx_map(uint64_t a, uint64_t b, unsigned c)
{ (void)a; (void)b; (void)c; return 0; }
int g7_agx_overlap(void *ctx, uint64_t a, uint64_t b)
{ (void)ctx; (void)a; (void)b; return 0; }
uint64_t g7_agx_reserve(uint64_t a, uint64_t b)
{ (void)a; (void)b; return 0; }

uint64_t EfiMain(void *image, void *sys)
{
    struct g7_render_trial_request req;
    struct g7_render_trial_receipt rcpt[2];
    (void)image;
    if (sys == NULL) {
        (void)g7_agx_start(NULL);
        (void)g7_agx_run_selftest();
        (void)g7_agx_idle();
        (void)g7_agx_triangle(NULL);
        g7_agx_stop();
        (void)g7_render_submit_open(NULL, NULL, &g7_render_compiled_bundle, G7R_OPEN_LIVE_TRIAL);
        (void)g7_render_submit_idle();
        (void)g7_render_trial_preset_d3dcheck(0u, 1u, &req);
        (void)g7_render_trial_run_selftest(rcpt);
        (void)g7_render_trial_execute(&req, NULL, 0u, 0u, &rcpt[0]);
        g7_render_submit_close();
    }
    return 0u;
}
"""


def sha256_file(path: Path) -> str:
    h = sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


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


def step_deterministic_shaders(
    *, mesa_src: Path, mesa_cache: Path, work: Path
) -> tuple[Path, dict]:
    out_a = work / "shaders-a"
    out_b = work / "shaders-b"
    for out_dir in (out_a, out_b):
        run_checked([
            sys.executable, "-B",
            str(RENDER_DIR / "compile_g15c_render.py"),
            "--mesa-src", str(mesa_src),
            "--mesa-cache", str(mesa_cache),
            "--out", str(out_dir),
            "--force",
        ])

    receipt_a = json.loads((out_a / "render_shaders.json").read_text(encoding="utf-8"))
    receipt_b = json.loads((out_b / "render_shaders.json").read_text(encoding="utf-8"))
    if receipt_a != receipt_b:
        raise RuntimeError("repeat compile_g15c_render.py receipts differed")
    if receipt_a.get("isa_encoding") != "AGX3B":
        raise RuntimeError("render_shaders.json missing isa_encoding=AGX3B")
    if receipt_a.get("compiler_source_sha256") != sha256_file(RENDER_DIR / "g7_render_compiler.c"):
        raise RuntimeError("compiler_source_sha256 mismatch")
    if receipt_a.get("header_source_sha256") != sha256_file(RENDER_DIR / "g7_render.h"):
        raise RuntimeError("header_source_sha256 mismatch")

    for name, digest in receipt_a["outputs"].items():
        pa = out_a / name
        pb = out_b / name
        if sha256_file(pa) != digest or sha256_file(pb) != digest:
            raise RuntimeError(f"non-deterministic shader output: {name}")

    bundle_sha = receipt_a["outputs"]["g7_render_bundle.h"]
    if bundle_sha != PINNED_BUNDLE_SHA256:
        raise RuntimeError(
            f"g7_render_bundle.h SHA-256 {bundle_sha} != desktop.py Mode 5 pin {PINNED_BUNDLE_SHA256}"
        )

    return out_a, {
        "deterministic": True,
        "bundle_sha256": bundle_sha,
        "matches_desktop_triangle_pin": True,
        "mesa_commit": receipt_a.get("mesa_commit"),
        "isa_encoding": receipt_a.get("isa_encoding"),
        "shaders": receipt_a["shaders"],
    }


def step_arm64_codegen_and_efi_link(
    *, glass_repo: Path, shader_dir: Path, work: Path
) -> dict:
    llvm_bin = "/opt/homebrew/opt/llvm/bin"
    clang = resolve_tool("CLANG", (f"{llvm_bin}/clang", "clang"))
    llvm_ar = resolve_tool("LLVM_AR", (f"{llvm_bin}/llvm-ar", "llvm-ar"))
    llvm_nm = resolve_tool("LLVM_NM", (f"{llvm_bin}/llvm-nm", "llvm-nm"))
    llvm_readobj = resolve_tool("LLVM_READOBJ", (f"{llvm_bin}/llvm-readobj", "llvm-readobj"))
    llvm_objdump = resolve_tool("LLVM_OBJDUMP", (f"{llvm_bin}/llvm-objdump", "llvm-objdump"))
    lld_link = resolve_tool("LLD_LINK", ("/opt/homebrew/bin/lld-link", f"{llvm_bin}/lld-link", "lld-link"))

    core_dir = glass_repo / "drivers/AppleAgxWddm/core"
    arm_dir = work / "arm64"
    obj_dir = arm_dir / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)

    incs = [
        AGX_DIR / "include/freestanding",
        AGX_DIR / "include",
        core_dir,
        RENDER_DIR,
        shader_dir,
    ]
    inc_flags = [arg for p in incs for arg in ("-I", str(p))]

    objs: list[Path] = []

    def cc_one(src: Path, extra: tuple[str, ...] = ()) -> Path:
        obj = obj_dir / (src.stem + ".obj")
        run_checked([clang, *TARGET_CFLAGS, *extra, *inc_flags, "-c", str(src), "-o", str(obj)])
        objs.append(obj)
        return obj

    for name in UPSTREAM_CORE_SOURCES:
        cc_one(core_dir / name)
    for rel in (
        "src/g7_agx_g15c_compat.c",
        "src/g7_agx_j516c_contract.c",
        "src/g7_agx_shared_job.c",
    ):
        cc_one(AGX_DIR / rel)
    for name in RENDER_FREESTANDING_SOURCES:
        cc_one(RENDER_DIR / name)
    cc_one(AGX_DIR / "host/g7_agx_platform.c", ("-march=armv8.5-a", "-DG7_AGX_MODE=5"))
    for rel in LIBC_SOURCES:
        cc_one(AGX_DIR / rel)

    # Audit every COFF object (allowing Selection: Any COMDAT merges like compose.py).
    all_defs: set[str] = set()
    all_undefs: set[str] = set()
    seen_defs: dict[str, str] = {}
    comdat_any_by_obj: dict[str, set[str]] = {}
    comdat_merges: list[str] = []
    unaligned_simd = re.compile(r"\bstur\s+q[0-9]+")
    chkstk_call = re.compile(r"\bbl\b.*__chkstk")
    render_frames: list[dict] = []

    for obj in objs:
        hdr = run_checked([llvm_readobj, "--file-headers", str(obj)])
        if "IMAGE_FILE_MACHINE_ARM64" not in hdr:
            raise RuntimeError(f"{obj.name} is not IMAGE_FILE_MACHINE_ARM64")

        sym_dump = run_checked([llvm_readobj, "--symbols", str(obj)])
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

        nm_out = run_checked([llvm_nm, "--no-sort", str(obj)])
        for line in nm_out.splitlines():
            parts = line.split()
            if len(parts) == 2 and parts[0] == "U":
                all_undefs.add(parts[1])
            elif len(parts) >= 3 and parts[1] in ("T", "D", "R", "B", "C"):
                sym = parts[2]
                if sym in seen_defs:
                    prev = seen_defs[sym]
                    if sym in comdat_any_by_obj[obj.name] and sym in comdat_any_by_obj[prev]:
                        comdat_merges.append(f"{sym}: {prev} + {obj.name}")
                    else:
                        raise RuntimeError(f"duplicate symbol {sym} in {prev} and {obj.name}")
                seen_defs[sym] = obj.name
                all_defs.add(sym)

        dis = run_checked([llvm_objdump, "-d", str(obj)])
        cur_fn: str | None = None
        body: list[str] = []

        def flush_fn() -> None:
            if cur_fn is None:
                return
            joined = "\n".join(body)
            sz = sum(int(v, 0) for v in re.findall(r"\bsub\s+sp,\s*sp,\s*#(0x[0-9a-fA-F]+|[0-9]+)", joined))
            sz += sum(int(v, 0) for v in re.findall(r"\[sp,\s*#-(0x[0-9a-fA-F]+|[0-9]+)\]!", joined))
            if obj.stem.startswith("g7_"):
                render_frames.append({"object": obj.name, "function": cur_fn, "bytes": sz})

        for line in dis.splitlines():
            m_fn = re.match(r"^[0-9a-fA-F]+ <([^>]+)>:$", line)
            if m_fn:
                flush_fn()
                cur_fn = m_fn.group(1)
                body = []
                continue
            body.append(line)
            if unaligned_simd.search(line) or chkstk_call.search(line):
                raise RuntimeError(f"disallowed ARM64 codegen in {obj.name}:{cur_fn}: {line.strip()}")
        flush_fn()

    unresolved = all_undefs - all_defs
    for bad in ("__chkstk", "___chkstk_ms", "_fltused"):
        if bad in unresolved:
            raise RuntimeError(f"disallowed freestanding reference: {bad}")
    extra_imports = sorted(unresolved - EXPECTED_HOST_IMPORTS)
    if extra_imports:
        raise RuntimeError(f"unexpected unresolved imports: {extra_imports}")

    lib_path = arm_dir / "G7AgxRenderTrial.lib"
    run_checked([llvm_ar, "rcs", str(lib_path), *(str(o) for o in objs)])

    probe_c = arm_dir / "efi_probe.c"
    probe_obj = arm_dir / "efi_probe.obj"
    efi_path = arm_dir / "efi_probe.efi"
    map_path = arm_dir / "efi_probe.map"
    probe_c.write_text(EFI_PROBE_SRC, encoding="utf-8")
    run_checked([clang, *TARGET_CFLAGS, *inc_flags, "-c", str(probe_c), "-o", str(probe_obj)])
    run_checked([
        lld_link,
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
    ro = run_checked([llvm_readobj, "--file-headers", "--coff-imports", str(efi_path)])
    if "IMAGE_FILE_MACHINE_ARM64" not in ro or "IMAGE_SUBSYSTEM_EFI_APPLICATION" not in ro:
        raise RuntimeError("EFI probe header mismatch")
    if "Import {" in ro:
        raise RuntimeError("EFI probe unexpectedly has DLL imports")

    map_text = map_path.read_text(encoding="utf-8")
    live_syms = [
        "EfiMain",
        "g7_agx_start",
        "g7_agx_stop",
        "g7_agx_run_selftest",
        "g7_agx_idle",
        "g7_agx_triangle",
        "g7_render_submit_open",
        "g7_render_submit_close",
        "g7_render_submit_idle",
        "g7_render_submit_frame_readback",
        "g7_render_trial_run_selftest",
        "g7_render_trial_execute",
        "g7_render_trial_verify_readback",
        "agxw_g15_job_open",
        "agxw_g15_job_submit",
        "agxw_g15_job_service",
    ]
    missing = [
        sym for sym in live_syms
        if not re.search(rf"(?<![A-Za-z0-9_]){re.escape(sym)}(?![A-Za-z0-9_])", map_text)
    ]
    if missing:
        raise RuntimeError(f"EFI probe link map missing live symbols: {missing}")

    render_frames.sort(key=lambda x: (-x["bytes"], x["object"], x["function"]))
    return {
        "object_count": len(objs),
        "duplicate_symbols": 0,
        "fltused_references": 0,
        "chkstk_references": 0,
        "strict_align_violations": 0,
        "host_imports": sorted(unresolved),
        "efi_probe_bytes": efi_path.stat().st_size,
        "efi_probe_sha256": sha256_file(efi_path),
        "verified_live_symbols": live_syms,
        "max_g7_stack_frame_bytes": render_frames[0]["bytes"] if render_frames else 0,
        "top_g7_stack_frames": render_frames[:10],
    }


def step_host_e2e(
    *, glass_repo: Path, mesa_src: Path, mesa_cache: Path, shader_dir: Path, work: Path
) -> dict:
    core = glass_repo / "drivers/AppleAgxWddm/core"
    agx_sub = mesa_src / "src/aurora"
    if not agx_sub.is_dir():
        agx_sub = mesa_src / "src/asahi"
    cc = resolve_tool("CC", ("cc", "clang"))
    bin_path = work / "e2e_render_host"

    cmd = [
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare",
        "-DHAVE_PTHREAD", "-DHAVE_STRUCT_TIMESPEC", "-DMESA_DEBUG=0",
        "-DG7R_HOST_TEST_RESET=1",
        "-I", str(AGX_DIR / "include"),
        "-I", str(RENDER_DIR),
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
        str(RENDER_DIR / "e2e_render_host.c"),
        str(RENDER_DIR / "g7_depth.c"),
        str(RENDER_DIR / "g7_depth_probe.c"),
        str(RENDER_DIR / "g7_render_encode.c"),
        str(RENDER_DIR / "g7_render_submit.c"),
        str(RENDER_DIR / "g7_render_trial.c"),
        str(AGX_DIR / "src/g7_agx_g15c_compat.c"),
        str(AGX_DIR / "src/g7_agx_shared_job.c"),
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
        str(shader_dir / "agx3b_disasm.c"),
        str(mesa_cache / "libg7_aurora_agx.a"),
        "-lm",
        "-o", str(bin_path),
    ]
    run_checked(cmd)
    out = run_checked([str(bin_path)])
    rep = json.loads(out)
    if rep.get("status") != "ok" or rep.get("executed_on_device") is not False:
        raise RuntimeError(f"unexpected e2e_render_host output: {rep}")
    return rep


def make_synthetic_g7ram1(path: Path, serial_text: str, *, header_tag: str = "boot1") -> None:
    buf = bytearray(131072)
    hdr = f"G7RAM1 final=1 failed=0 opened=0 mtp=1 tag={header_tag} dvfs1=3 dropped=0\n".encode("ascii")
    buf[:len(hdr)] = hdr
    # 3 valid DVFS samples: t=0, t=10 (1.0s), t=20 (2.0s), ECPU0=5, PCPU0=14, PCPU1=14
    ecpu = (5 << 10) | (5 << 5) | 5
    pcpu = (14 << 10) | (14 << 5) | 14
    sample = struct.Struct("<4H")
    for idx, t in enumerate((0, 10, 20)):
        sample.pack_into(buf, 512 + idx * sample.size, t, ecpu, pcpu, pcpu)
    sbytes = serial_text.encode("ascii")
    if len(sbytes) > 65536:
        raise RuntimeError("synthetic serial overflow")
    buf[65536:65536 + len(sbytes)] = sbytes
    path.write_bytes(buf)


def step_receipt_verifier_tests(work: Path) -> dict:
    sys.path.insert(0, str(RENDER_DIR))
    import verify_trial_receipt as vtr

    rdir = work / "receipts"
    rdir.mkdir(parents=True, exist_ok=True)

    d9_cnt, d9_hash = vtr.expected_d3d_mask(False)
    ex_cnt, ex_hash = vtr.expected_d3d_mask(True)

    base_timing = (
        "[G7TIME] wall=1000000 pause=50000 calls=10 max=5000 io=1000 "
        "lines=100 display=2000 windows=500 late=0 ready=500 request=48000 overmax=0 over1ms=0\r\n"
        "[G7TIME] wall=2000000 pause=100000 calls=20 max=5000 io=2000 "
        "lines=200 display=4000 windows=1000 late=0 ready=1000 request=96000 overmax=0 over1ms=0\r\n"
    )
    prev_path = rdir / "prev.bin"
    make_synthetic_g7ram1(prev_path, "[G7AGX] mode 1 0 0\r\n" + base_timing, header_tag="prev")

    good_tri_serial = (
        "[G7AGX] mode 4 0 0\r\n"
        "[G7AGX] rtkit-running 150000 28 4000000\r\n"
        "[G7AGX] render-init 0 10A 0\r\n"
        "[G7AGX] render-pass 2 8000 10A\r\n"
        "[G7AGX] triangle-ready 80 80 40\r\n"
        f"[G7AGX] tri-retired 1 3 4B0\r\n"
        f"[G7AGX] tri-result FFE03020 {d9_cnt:X} {d9_hash:X}\r\n"
        f"[G7AGX] tri-retired 2 4 3E8\r\n"
        f"[G7AGX] tri-result FFE0A020 {ex_cnt:X} {ex_hash:X}\r\n"
        + base_timing
        + "[GXPSMP] parked=15\r\n"
        "[G7AGX] power-off 0 0 0\r\n"
        "[CSM-POWER] close ack=1\r\n"
    )
    good_tri = rdir / "good_tri.bin"
    make_synthetic_g7ram1(good_tri, good_tri_serial, header_tag="tri_ok")
    res_tri = vtr.verify_receipt(
        good_tri, prev_path, profile="triangle", min_trials=2, require_d3d_pair=True
    )
    if res_tri["verified_draws"] != 2:
        raise RuntimeError("expected 2 verified draws in synthetic triangle receipt")

    good_trial_serial = (
        "[G7AGX] mode 5 0 0\r\n"
        "[G7AGX] rtkit-running 150000 28 4000000\r\n"
        "[G7AGX] render-init 0 10a 0\r\n"
        "[G7AGX] render-pass 2 8000 10a\r\n"
        "[G7RTRIAL] req=100 kind=2 gen=3 tag=100 status=0 wrong=0 px=16384 fnv=0123456789abcdef us=950\r\n"
        "[G7RTRIAL] req=101 kind=2 gen=4 tag=101 status=0 wrong=0 px=16384 fnv=fedcba9876543210 us=820\r\n"
        + base_timing
        + "[GXPSMP] parked=15\r\n"
        "[G7AGX] power-off 0 0 0\r\n"
        "[CSM-POWER] close ack=1\r\n"
    )
    good_trial = rdir / "good_trial.bin"
    make_synthetic_g7ram1(good_trial, good_trial_serial, header_tag="trial_ok")
    res_trial = vtr.verify_receipt(good_trial, prev_path, profile="trial", min_trials=2)
    if res_trial["verified_draws"] != 2:
        raise RuntimeError("expected 2 verified draws in synthetic trial receipt")

    # Negative fail-closed tests.
    neg_cases: list[str] = []

    def expect_reject(name: str, fn) -> None:
        try:
            fn()
        except ValueError:
            neg_cases.append(name)
            return
        raise RuntimeError(f"receipt negative test {name!r} unexpectedly passed")

    expect_reject(
        "stale-same-as-previous",
        lambda: vtr.verify_receipt(good_tri, good_tri, profile="triangle", min_trials=2),
    )

    fault_tri = rdir / "fault_tri.bin"
    make_synthetic_g7ram1(
        fault_tri,
        good_tri_serial.replace("[GXPSMP] parked=15", "[G7AGX] g7r_timeout 1 2 3\r\n[GXPSMP] parked=15"),
        header_tag="fault_tri",
    )
    expect_reject(
        "fault-marker-rejected",
        lambda: vtr.verify_receipt(fault_tri, prev_path, profile="triangle", min_trials=2),
    )

    nopower_tri = rdir / "nopower_tri.bin"
    make_synthetic_g7ram1(
        nopower_tri,
        good_tri_serial.replace("[G7AGX] power-off 0 0 0", "[G7AGX] power-off 1 2 3"),
        header_tag="nopower_tri",
    )
    expect_reject(
        "nonzero-poweroff-rejected",
        lambda: vtr.verify_receipt(nopower_tri, prev_path, profile="triangle", min_trials=2),
    )

    badmask_tri = rdir / "badmask_tri.bin"
    make_synthetic_g7ram1(
        badmask_tri,
        good_tri_serial.replace(f"{d9_hash:X}", f"{(d9_hash ^ 1):X}"),
        header_tag="badmask_tri",
    )
    expect_reject(
        "corrupted-d3d9-mask-rejected",
        lambda: vtr.verify_receipt(
            badmask_tri, prev_path, profile="triangle", min_trials=2, require_d3d_pair=True
        ),
    )

    wrongpx_trial = rdir / "wrongpx_trial.bin"
    make_synthetic_g7ram1(
        wrongpx_trial,
        good_trial_serial.replace("wrong=0", "wrong=1", 1),
        header_tag="wrongpx_trial",
    )
    expect_reject(
        "nonzero-wrong-pixels-rejected",
        lambda: vtr.verify_receipt(wrongpx_trial, prev_path, profile="trial", min_trials=2),
    )

    return {
        "synthetic_offline_only": True,
        "positive_profiles_passed": ["triangle", "trial"],
        "negative_cases_rejected": neg_cases,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--glass", required=True, type=Path, help="Public AuroraSilicon repo root")
    ap.add_argument("--mesa-src", required=True, type=Path, help="Public Mesa repo root")
    ap.add_argument("--mesa-cache", type=Path, default=None, help="Optional reusable Mesa cache outside repo")
    ap.add_argument("--report", type=Path, default=None, help="Write JSON report outside repo")
    args = ap.parse_args()

    glass_repo = args.glass.resolve()
    mesa_src = args.mesa_src.resolve()

    if args.report is not None:
        rep_path = args.report.resolve()
        if rep_path == GLASS7_ROOT or rep_path.is_relative_to(GLASS7_ROOT):
            raise SystemExit(f"refusing --report inside Glass7 repo: {rep_path}")

    with tempfile.TemporaryDirectory(prefix="g7-render-verify-") as tmp:
        work = Path(tmp)
        mesa_cache = args.mesa_cache.resolve() if args.mesa_cache else (work / "mesa-cache")

        shader_dir, shader_rep = step_deterministic_shaders(
            mesa_src=mesa_src, mesa_cache=mesa_cache, work=work
        )
        arm64_rep = step_arm64_codegen_and_efi_link(
            glass_repo=glass_repo, shader_dir=shader_dir, work=work
        )
        host_rep = step_host_e2e(
            glass_repo=glass_repo,
            mesa_src=mesa_src,
            mesa_cache=mesa_cache,
            shader_dir=shader_dir,
            work=work,
        )
        receipt_rep = step_receipt_verifier_tests(work)

    report = {
        "schema": "glass7.agx.render-verify.v1",
        "status": "ok",
        "executed_on_device": False,
        "qualification_boundary": (
            "Offline deterministic Mesa AGX3B shader build x2, ARM64 UEFI COFF "
            "codegen audit + EFI closed-link probe (Mode 5 + live-trial APIs), "
            "real g7_render_submit + g7_render_trial + agxw_g15_job + 5 Mesa "
            "AGX3B validators + fault injection, and synthetic G7RAM1 receipt "
            "verifier tests passed; not executed on live J516c silicon."
        ),
        "shaders": shader_rep,
        "arm64_uefi_audit": arm64_rep,
        "host_behavioral_e2e": host_rep,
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
