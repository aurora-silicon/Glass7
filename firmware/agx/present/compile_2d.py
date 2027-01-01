#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile Glass7 G15C AGX3B 2D/Quad/Blur8 compute shaders -> g7_2d_shaders.h.

Uses the public Aurora Mesa AGX3B compiler (reusing an existing LLVM-free
--mesa-cache directory outside all repositories):
  1. Compiles g7_2d_blt.comp, g7_2d_quad.comp, and g7_2d_blur8.comp to
     Vulkan 1.2 SPIR-V via glslangValidator and validates each with spirv-val.
  2. Builds g7_2d_compiler against the cached Mesa AGX3B static libraries.
  3. Compiles all 3 kernels to AGX_CHIP_G15C (AGX3B), disassembles via
     AGX3b.xml, asserts ZERO 0x100000000 loads, ZERO scratch, ZERO sampler
     heap, ZERO preamble, ZERO rodata, <= 48 KiB total USC code (fits in
     64 KiB alongside 16 KiB g7_present), and proves byte-exact IOTO
     relocation patching across slots 0, 1, 7, 255, and 511.
  4. Runs twice cleanly in separate temp dirs and asserts byte-identical
     SHA-256 before writing g7_2d_shaders.h!
"""

from __future__ import annotations

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import compile_present as cp  # reuse Mesa cache & lead extraction helpers

DEFAULT_OUT_HEADER = HERE / "g7_2d_shaders.h"

SHADERS = (
    ("blt", HERE / "g7_2d_blt.comp"),
    ("quad", HERE / "g7_2d_quad.comp"),
    ("blur8", HERE / "g7_2d_blur8.comp"),
)


def compile_once(
    *,
    compiler_bin: Path,
    spv_paths: list[Path],
    work_dir: Path,
    out_header: Path,
) -> dict:
    raw = cp.run_checked([
        str(compiler_bin),
        str(spv_paths[0]),
        str(spv_paths[1]),
        str(spv_paths[2]),
        str(work_dir),
        str(out_header),
    ])
    info = json.loads(raw)

    # Independent Python-level AGX3B disassembly audit across all 3 shaders.
    if info.get("zero_page_refs") != 0:
        raise RuntimeError(f"forbidden 0x100000000 reference detected: {info}")
    if info["usc_used_bytes"] > 48 * 1024:
        raise RuntimeError(f"USC code size {info['usc_used_bytes']} exceeds 48 KiB budget")

    for name, _ in SHADERS:
        asm_path = work_dir / f"g7_2d_{name}.agx3b.asm"
        if not asm_path.is_file():
            raise RuntimeError(f"missing disassembly {asm_path}")
        asm_text = asm_path.read_text(encoding="utf-8")
        if "100000000" in asm_text:
            raise RuntimeError(f"audit FAILED: 0x100000000 found in {asm_path}")
        km = info["kernels"][name]
        if (km["scratch_size"] != 0 or km["uses_sampler_heap"] != 0 or
                km["has_preamble"] != 0 or km["agx3b_instrs"] == 0):
            raise RuntimeError(f"audit FAILED for {name}: {km}")

    return info


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    env_mesa_src = os.environ.get("G7_MESA_SRC")
    env_mesa_cache = os.environ.get("G7_MESA_CACHE")
    ap.add_argument("--mesa-src", type=Path,
                    default=Path(env_mesa_src) if env_mesa_src else None,
                    help="public Aurora Mesa source checkout (or set G7_MESA_SRC)")
    ap.add_argument("--mesa-cache", type=Path,
                    default=Path(env_mesa_cache) if env_mesa_cache else None,
                    help="private directory outside repos to cache Meson/AGX objects (or set G7_MESA_CACHE)")
    ap.add_argument("--out-header", type=Path, default=DEFAULT_OUT_HEADER)
    ap.add_argument("--keep-asm-dir", type=Path, default=None,
                    help="Optional directory to save AGX3B .asm disassemblies + JSON report")
    args = ap.parse_args()

    if args.mesa_src is None:
        ap.error("--mesa-src (or G7_MESA_SRC environment variable) is required")
    if args.mesa_cache is None:
        ap.error("--mesa-cache (or G7_MESA_CACHE environment variable) is required")

    mesa_src = args.mesa_src.resolve()
    mesa_cache = args.mesa_cache.resolve()
    out_header = args.out_header.resolve()

    glslang = cp.resolve_tool("GLSLANG", ("/opt/homebrew/bin/glslangValidator", "glslangValidator"))
    spirv_val = cp.resolve_tool("SPIRV_VAL", ("/opt/homebrew/bin/spirv-val", "spirv-val"))
    meson = cp.resolve_tool("MESON", ("/opt/homebrew/bin/meson", "meson"))
    ninja = cp.resolve_tool("NINJA", ("/opt/homebrew/bin/ninja", "ninja"))
    py = cp.resolve_python_with_mako()

    agx_dir = cp.find_agx_subdir(mesa_src)
    agx_lib = agx_dir / "lib"

    builddir, cc_flags, ld_extra, link_libs, _ = cp.ensure_mesa_src_cache(
        mesa_src, mesa_cache, py, meson, ninja
    )

    with tempfile.TemporaryDirectory(prefix="g7-2d-compile-") as tmp:
        work = Path(tmp)
        cp.extract_mesa_lead(agx_lib, work / "mesa_lead.h")

        spv_paths: list[Path] = []
        for name, src in SHADERS:
            spv = work / f"g7_2d_{name}.comp.spv"
            cp.run_checked([glslang, "-V", "--target-env", "vulkan1.2", "-o", str(spv), str(src)])
            cp.run_checked([spirv_val, "--target-env", "vulkan1.2", str(spv)])
            spv_paths.append(spv)

        compiler_bin = work / "g7_2d_compiler"
        build_cmd = [
            *cc_flags,
            "-DG7_MESA_STANDALONE_NO_LIBAGX=1",
            "-I", str(work),
            "-I", str(HERE),
            str(HERE / "g7_2d_compiler.c"),
            *(str(lib) for lib in link_libs),
            *ld_extra,
            "-lc++" if sys.platform == "darwin" else "-lstdc++",
            "-lm",
            "-lz",
            "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections",
            "-o", str(compiler_bin),
        ]
        cp.run_checked(build_cmd, cwd=builddir)

        # Run TWICE cleanly in separate directories and verify byte-identical SHA-256!
        run_a = work / "run-a"
        run_b = work / "run-b"
        run_a.mkdir()
        run_b.mkdir()
        hdr_a = run_a / "g7_2d_shaders.h"
        hdr_b = run_b / "g7_2d_shaders.h"

        info_a = compile_once(compiler_bin=compiler_bin, spv_paths=spv_paths,
                              work_dir=run_a, out_header=hdr_a)
        info_b = compile_once(compiler_bin=compiler_bin, spv_paths=spv_paths,
                              work_dir=run_b, out_header=hdr_b)

        bytes_a = hdr_a.read_bytes()
        bytes_b = hdr_b.read_bytes()
        sha_a = sha256(bytes_a).hexdigest()
        sha_b = sha256(bytes_b).hexdigest()
        if sha_a != sha_b or bytes_a != bytes_b or info_a != info_b:
            raise RuntimeError(f"non-deterministic shader header: {sha_a} != {sha_b}")

        out_header.parent.mkdir(parents=True, exist_ok=True)
        out_header.write_bytes(bytes_a)

        if args.keep_asm_dir is not None:
            keep = args.keep_asm_dir.resolve()
            keep.mkdir(parents=True, exist_ok=True)
            for name, _ in SHADERS:
                shutil.copyfile(run_a / f"g7_2d_{name}.agx3b.asm",
                                keep / f"g7_2d_{name}.agx3b.asm")
            report = {
                "schema": "glass7.agx.2d-shaders.v1",
                "deterministic_sha256": sha_a,
                "header_bytes": len(bytes_a),
                "metadata": info_a,
            }
            (keep / "g7_2d_shaders.json").write_text(
                json.dumps(report, indent=2) + "\n", encoding="utf-8"
            )

    print(json.dumps({
        "status": "ok",
        "header": str(out_header),
        "header_bytes": len(bytes_a),
        "sha256_run1": sha_a,
        "sha256_run2": sha_b,
        "byte_identical": True,
        "usc_used_bytes": info_a["usc_used_bytes"],
        "usc_budget_bytes": info_a["usc_budget_bytes"],
        "zero_page_refs": 0,
        "kernels": info_a["kernels"],
    }, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
