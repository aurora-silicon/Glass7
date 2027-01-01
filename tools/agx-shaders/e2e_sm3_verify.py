#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verifiable offline E2E verification suite for the D3D9 SM 2.0 / 2.a / 2.b / 3.0
-> Mesa NIR -> G15C AGX3B & Apple Metal MSL 2.4+ shader compiler pipeline.

Compiles 7 real-world SM 2.0 & SM 3.0 VS/PS shader pairs end-to-end through:
  1. d3d9_sm3_bc (strict SM 2.0/2.a/2.b/3.0 decoder, validator, CF/DAG checker)
  2. d3d9_sm3_to_glsl -> glslangValidator (Vulkan 1.2) -> spirv-val (Vulkan 1.2)
  3. g7_sm3_compiler (local Aurora Mesa LLVM-free SPIR-V -> NIR -> G15C AGX3B)
     + nir_validate_shader + ZERO 0x100000000 speculative load audit
     + AGX3b.xml disassembly + attested .g7sb v2 bundle
  4. Content-addressed SHA-256 cache determinism (fresh cache A vs cache B bit-
     identical check + cache hit + tamper rejection)
  5. d3d9_sm3_to_msl -> xcrun metal -std=macos-metal2.4 -Wall -Werror -c (real
     Apple Metal AIR bytecode!)
  6. Comprehensive fail-closed negative rejection suite (25+ invalid cases).

Emits verifiable JSON receipt to `<out-dir>/sm3_compiler_e2e.json`.
"""

from __future__ import annotations

import argparse
from hashlib import sha256
import importlib.util
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
GLASS7_ROOT = HERE.parents[1]
RENDER_DIR = GLASS7_ROOT / "firmware" / "agx" / "render"
DEFAULT_MESA_SRC = GLASS7_ROOT.parent / "mesa"


def _load_modules():
    """Load d3d9_sm3_bc, d3d9_sm3_to_glsl, d3d9_sm3_to_msl as a clean package."""
    pkg_name = "g7_sm3_pkg"
    if pkg_name not in sys.modules:
        pkg_spec = importlib.util.spec_from_loader(pkg_name, loader=None, is_package=True)
        assert pkg_spec is not None
        pkg_spec.submodule_search_locations = [str(HERE)]
        pkg_mod = importlib.util.module_from_spec(pkg_spec)
        sys.modules[pkg_name] = pkg_mod

    loaded = {}
    for mod_short in ("d3d9_sm3_bc", "d3d9_sm3_to_glsl", "d3d9_sm3_to_msl"):
        full_name = f"{pkg_name}.{mod_short}"
        if full_name in sys.modules:
            loaded[mod_short] = sys.modules[full_name]
            continue
        spec = importlib.util.spec_from_file_location(full_name, HERE / f"{mod_short}.py")
        assert spec is not None and spec.loader is not None
        mod = importlib.util.module_from_spec(spec)
        sys.modules[full_name] = mod
        spec.loader.exec_module(mod)
        loaded[mod_short] = mod
    return loaded["d3d9_sm3_bc"], loaded["d3d9_sm3_to_glsl"], loaded["d3d9_sm3_to_msl"]


def _sha256_file(path: Path) -> str:
    return sha256(path.read_bytes()).hexdigest()


def _run_checked(cmd: list[str], cwd: Path | None = None) -> str:
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if res.returncode != 0:
        detail = (res.stdout + "\n" + res.stderr).strip()
        raise RuntimeError(f"command failed (rc={res.returncode}): {' '.join(cmd)}\n{detail}")
    return res.stdout


def _resolve_tool(env_name: str, candidates: tuple[str, ...]) -> str:
    env_val = os.environ.get(env_name)
    if env_val:
        found = shutil.which(env_val)
        if found:
            return found
    for c in candidates:
        p = Path(c)
        if p.is_absolute():
            if p.is_file() and os.access(p, os.X_OK):
                return str(p)
        else:
            found = shutil.which(c)
            if found:
                return found
    raise RuntimeError(f"missing required tool ({env_name}): {candidates}")


def _git_rev(repo: Path) -> str | None:
    res = subprocess.run(
        ["git", "--no-optional-locks", "-C", str(repo), "rev-parse", "HEAD"],
        capture_output=True, text=True,
    )
    return res.stdout.strip() if res.returncode == 0 else None


def build_g7_sm3_compiler(mesa_src: Path, mesa_cache: Path, work_dir: Path) -> Path:
    """Build g7_sm3_compiler against prebuilt LLVM-free Aurora Mesa libs."""
    agx_dir = mesa_src / "src/aurora"
    if not agx_dir.is_dir():
        agx_dir = mesa_src / "src/asahi"
    lib_dir = agx_dir / "lib"
    builddir = mesa_cache / "meson-build"
    gen_dir = mesa_cache / "agx-gen"
    gen_pack_dir = gen_dir / agx_dir.name / "genxml"

    lead_dir = work_dir / "lead"
    lead_dir.mkdir(parents=True, exist_ok=True)
    lead_h = lead_dir / "mesa_lead.h"

    text = (lib_dir / "agx_linker.c").read_text(encoding="utf-8")
    parts = []
    for start, end, close_tok, optional in (
        ("#define AGX3_CONTAINER_LEAD", "agx3_fill_helper_table(", "\n}", False),
        ("static void\nagx3_fill_helper_terminals(", "agx3_fill_helper_terminals(", "\n}", False),
        ("static const uint8_t agx3_nop_06_64[64]", "agx3_nop_06_64[64]", "\n};", True),
        ("void\nagx3_build_container_lead(", "agx3_build_container_lead(", "\n}", False),
        ("void\nagx3_build_usc_base_page(", "agx3_build_usc_base_page(", "\n}", False),
    ):
        idx = text.find(start)
        if idx < 0:
            if optional:
                continue
            raise RuntimeError(f"missing {start!r} in agx_linker.c")
        stop = text.index(close_tok, text.index(end, idx))
        parts.append(("static " if start.startswith("void") else "") + text[idx : stop + len(close_tok)])
    lead_h.write_text("\n".join(parts) + "\n", encoding="utf-8")

    hdr = (lib_dir / "agx_tilebuffer.h").read_text(encoding="utf-8")
    m = re.search(r"agx_nir_lower_tilebuffer_with_conversions\s*\(([^)]+)\)", hdr, re.S)
    x_alpha_one = 1 if (m and "x_alpha_one" in m.group(1)) else 0

    ninja = _resolve_tool("NINJA", ("ninja",))
    commands = _run_checked([ninja, "-t", "commands", "src/compiler/spirv/spirv2nir"], cwd=builddir)
    cc_cmd = next(shlex.split(l) for l in commands.splitlines() if "spirv2nir.c.o" in l and "-c" in shlex.split(l))
    ld_cmd = next(shlex.split(l) for l in commands.splitlines() if "spirv2nir.c.o" in l and "-c" not in shlex.split(l))
    cc_flags = [
        f for f in cc_cmd[: cc_cmd.index("-MD")]
        if f not in ("-Werror", "-Werror=pointer-arith", "-Werror=gnu-empty-initializer", "-Wgnu-pointer-arith")
    ]
    norm_cc: list[str] = []
    i = 0
    while i < len(cc_flags):
        tok = cc_flags[i]
        if tok == "-I" and i + 1 < len(cc_flags):
            p = Path(cc_flags[i + 1])
            norm_cc.extend(["-I", str(p if p.is_absolute() else (builddir / p).resolve())])
            i += 2
        elif tok.startswith("-I") and len(tok) > 2:
            p = Path(tok[2:])
            norm_cc.append("-I" + str(p if p.is_absolute() else (builddir / p).resolve()))
            i += 1
        else:
            norm_cc.append(tok)
            i += 1

    ld_extra = [
        t for t in ld_cmd
        if ("SPIRV" in t or t.startswith("-L") or t.startswith("-Wl,-rpath") or t in ("-lc++", "-lstdc++", "-lz", "-lm", "-pthread"))
    ]
    mesa_libs = [
        builddir / "src/compiler/spirv/libvtn.a",
        builddir / "src/compiler/nir/libnir.a",
        builddir / "src/compiler/libcompiler.a",
        builddir / "src/util/libmesa_util.a",
        builddir / "src/util/libmesa_util_simd.a",
        builddir / "src/c11/impl/libmesa_util_c11.a",
        builddir / "src/util/blake3/libblake3.a",
    ]
    inc_flags = [
        "-I", str(gen_dir), "-I", str(gen_pack_dir),
        "-I", str(mesa_src / "src"), "-I", str(mesa_src / "include"),
        "-I", str(agx_dir), "-I", str(lib_dir),
        "-I", str(agx_dir / "compiler"), "-I", str(agx_dir / "compiler/agx3_compose"),
        "-I", str(agx_dir / "layout"), "-I", str(agx_dir / "isa"), "-I", str(agx_dir / "genxml"),
        "-I", str(builddir / "src/compiler/nir"), "-I", str(builddir / "src/compiler/spirv"),
        "-I", str(builddir / "src/util/format"),
        "-Wno-c2x-extensions", "-Wno-initializer-overrides", "-DAGX3_HAVE_AGX3D_TABLE",
        f"-DG7_MESA_TIB_X_ALPHA_ONE={x_alpha_one}", "-DG7_MESA_STANDALONE_NO_LIBAGX=1",
        "-I", str(lead_dir), "-I", str(RENDER_DIR), "-I", str(HERE),
    ]

    src_c = HERE / "g7_sm3_compiler.c"
    tag = sha256(src_c.read_bytes()).hexdigest()[:12]
    out_bin = work_dir / f"g7_sm3_compiler_{tag}"
    if not out_bin.is_file():
        tmp_bin = work_dir / f".tmp_g7_sm3_compiler_{os.getpid()}"
        cmd = [
            *norm_cc, *inc_flags,
            str(src_c),
            str(mesa_cache / "libg7_aurora_agx.a"),
            *(str(x) for x in mesa_libs),
            *ld_extra,
            "-lc++" if sys.platform == "darwin" else "-lstdc++",
            "-lm", "-lz",
            "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections",
            "-o", str(tmp_bin),
        ]
        _run_checked(cmd, cwd=builddir)
        os.replace(tmp_bin, out_bin)
    return out_bin


def verify_g7sb_v2(blob: bytes, expected_sha256: str) -> dict:
    """Strict fail-closed verifier for .g7sb v2 binary bundles."""
    if len(blob) < 128:
        raise RuntimeError("truncated .g7sb v2 header")
    magic, ver, chip, isa, hdr_bytes, total_bytes, flags, rsvd0 = struct.unpack_from("<8I", blob, 0)
    if magic != 0x42533747 or ver != 2 or chip != 0x6031 or isa != 0x3342:
        raise RuntimeError(f"bad .g7sb v2 header: magic=0x{magic:08X} ver={ver} chip=0x{chip:X} isa=0x{isa:X}")
    if hdr_bytes != 128 or total_bytes != len(blob) or rsvd0 != 0:
        raise RuntimeError("invalid .g7sb v2 dimensions")
    full_sha = sha256(blob).hexdigest()
    if full_sha != expected_sha256.lower():
        raise RuntimeError(f".g7sb v2 full SHA-256 mismatch: {full_sha} != {expected_sha256}")
    payload_sha = sha256(blob[64:]).digest()
    if blob[32:64] != payload_sha:
        raise RuntimeError(".g7sb v2 internal payload SHA-256 mismatch")
    secs = struct.unpack_from("<12I", blob, 64)
    meta_off, meta_sz, abi_off, abi_sz, helper_off, helper_sz, code_off, code_sz, vit_off, vit_sz, ro_off, ro_sz = secs
    if meta_off != 128 or meta_sz != 136 or abi_sz != 160 or helper_sz != 0x4000 or code_sz != 0x10000:
        raise RuntimeError(f"invalid .g7sb v2 section layout: {secs}")
    if ro_off + ro_sz > total_bytes:
        raise RuntimeError(".g7sb v2 section overflows bundle")
    return {
        "version": ver,
        "total_bytes": total_bytes,
        "flags": flags,
        "bundle_sha256": full_sha,
        "payload_sha256": payload_sha.hex(),
        "vit_bytes": vit_sz,
        "rodata_bytes": ro_sz,
    }


# ---- Real-World SM 2.0 & SM 3.0 Shader Corpus (7 Pairs) ----

def build_shader_corpus(bc) -> dict[str, tuple[list[int], list[int]]]:
    """Construct 7 real-world SM 2.0 & SM 3.0 VS/PS pairs covering every requirement."""
    # Helper aliases for readability
    T, I, C, O, OC, OD, S = (
        bc.RT_TEMP, bc.RT_INPUT, bc.RT_CONST, bc.RT_OUTPUT,
        bc.RT_COLOROUT, bc.RT_DEPTHOUT, bc.RT_SAMPLER,
    )
    SWZ_X = (0, 0, 0, 0)
    SWZ_Y = (1, 1, 1, 1)
    SWZ_Z = (2, 2, 2, 2)
    SWZ_W = (3, 3, 3, 3)

    # =========================================================================
    # Pair 1: Multi-texture lit Blinn-Phong (vs_3_0 + ps_3_0)
    # Deliberately scrambles SM 3.0 VS output regs (o0..o4) vs PS input regs
    # (v0..v3) to prove semantic-based linking (NOT register-number linking)!
    # =========================================================================
    vs1 = [
        bc.D3DVS_3_0,
        *bc.enc_comment([0x424C494E, 0x50484E47]),
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
        *bc.enc_dcl_semantic(bc.USAGE_NORMAL, 0, I, 1),
        *bc.enc_dcl_semantic(bc.USAGE_TANGENT, 0, I, 2),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 3),
        # Scrambled SM 3.0 outputs: o0=POS, o1=NORMAL0, o2=TANGENT0, o3=TEXCOORD0, o4=TEXCOORD1
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, O, 0),
        *bc.enc_dcl_semantic(bc.USAGE_NORMAL, 0, O, 1),
        *bc.enc_dcl_semantic(bc.USAGE_TANGENT, 0, O, 2),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, O, 3),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 1, O, 4),
        # m4x4 o0, v0, c0  (MVP)
        bc.enc_op(bc.OP_M4x4, 3), bc.enc_dst(O, 0), bc.enc_src(I, 0), bc.enc_src(C, 0),
        # m4x4 r0, v0, c4  (World pos)
        bc.enc_op(bc.OP_M4x4, 3), bc.enc_dst(T, 0), bc.enc_src(I, 0), bc.enc_src(C, 4),
        # sub r1, c12, r0  (View dir = camPos - worldPos)
        bc.enc_op(bc.OP_SUB, 3), bc.enc_dst(T, 1), bc.enc_src(C, 12), bc.enc_src(T, 0),
        # nrm o4.xyz, r1; mov o4.w, v0.w
        bc.enc_op(bc.OP_NRM, 2), bc.enc_dst(O, 4, 0x7), bc.enc_src(T, 1),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 4, 0x8), bc.enc_src(I, 0, SWZ_W),
        # m3x3 r2.xyz, v1, c4; nrm o1.xyz, r2; mov o1.w, v1.w
        bc.enc_op(bc.OP_M3x3, 3), bc.enc_dst(T, 2, 0x7), bc.enc_src(I, 1), bc.enc_src(C, 4),
        bc.enc_op(bc.OP_NRM, 2), bc.enc_dst(O, 1, 0x7), bc.enc_src(T, 2),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 1, 0x8), bc.enc_src(I, 1, SWZ_W),
        # m3x3 r3.xyz, v2, c4; nrm o2.xyz, r3; mov o2.w, v2.w
        bc.enc_op(bc.OP_M3x3, 3), bc.enc_dst(T, 3, 0x7), bc.enc_src(I, 2), bc.enc_src(C, 4),
        bc.enc_op(bc.OP_NRM, 2), bc.enc_dst(O, 2, 0x7), bc.enc_src(T, 3),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 2, 0x8), bc.enc_src(I, 2, SWZ_W),
        # mov o3, v3 (TEXCOORD0)
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 3), bc.enc_src(I, 3),
        bc.D3D_END_TOKEN,
    ]
    ps1 = [
        bc.D3DPS_3_0,
        *bc.enc_dcl_sampler(0, bc.TEXTYPE_2D),  # diffuse
        *bc.enc_dcl_sampler(1, bc.TEXTYPE_2D),  # normal map
        *bc.enc_dcl_sampler(2, bc.TEXTYPE_2D),  # specular mask
        # Intentionally different register numbers than VS!
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 0),  # links to VS o3!
        *bc.enc_dcl_semantic(bc.USAGE_TANGENT, 0, I, 1),   # links to VS o2!
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 1, I, 2),  # links to VS o4!
        *bc.enc_dcl_semantic(bc.USAGE_NORMAL, 0, I, 3),    # links to VS o1!
        *bc.enc_def(10, 0.0, 1.0, 32.0, 0.15),  # zero, one, shininess, ambient
        # Sample diffuse (s0), normal map (s1), specular mask (s2)
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 0), bc.enc_src(I, 0), bc.enc_src(S, 0),
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 1), bc.enc_src(I, 0), bc.enc_src(S, 1),
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 2), bc.enc_src(I, 0), bc.enc_src(S, 2),
        # Bitangent B = cross(N, T)
        bc.enc_op(bc.OP_CRS, 3), bc.enc_dst(T, 3, 0x7), bc.enc_src(I, 3), bc.enc_src(I, 1),
        # Tangent-space normal -> world space: r1_sign = 2*(r1 - 0.5)
        bc.enc_op(bc.OP_MUL, 3), bc.enc_dst(T, 4, 0x7), bc.enc_src(I, 1), bc.enc_src(T, 1, SWZ_X, mod=bc.SRCMOD_SIGN),
        bc.enc_op(bc.OP_MAD, 4), bc.enc_dst(T, 4, 0x7), bc.enc_src(T, 3), bc.enc_src(T, 1, SWZ_Y, mod=bc.SRCMOD_SIGN), bc.enc_src(T, 4),
        bc.enc_op(bc.OP_MAD, 4), bc.enc_dst(T, 4, 0x7), bc.enc_src(I, 3), bc.enc_src(T, 1, SWZ_Z, mod=bc.SRCMOD_SIGN), bc.enc_src(T, 4),
        bc.enc_op(bc.OP_NRM, 2), bc.enc_dst(T, 4, 0x7), bc.enc_src(T, 4),
        # NdotL = max(dot(N, lightDir c0), 0)
        bc.enc_op(bc.OP_DP3, 3), bc.enc_dst(T, 5, 0x1), bc.enc_src(T, 4), bc.enc_src(C, 0),
        bc.enc_op(bc.OP_MAX, 3), bc.enc_dst(T, 5, 0x1), bc.enc_src(T, 5, SWZ_X), bc.enc_src(C, 10, SWZ_X),
        # Half vector H = normalize(lightDir c0 + viewDir v2)
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(T, 6, 0x7), bc.enc_src(C, 0), bc.enc_src(I, 2),
        bc.enc_op(bc.OP_NRM, 2), bc.enc_dst(T, 6, 0x7), bc.enc_src(T, 6),
        # Specular = pow(max(dot(N, H), 0), shininess c10.z) * specMask
        bc.enc_op(bc.OP_DP3, 3), bc.enc_dst(T, 7, 0x1), bc.enc_src(T, 4), bc.enc_src(T, 6),
        bc.enc_op(bc.OP_MAX, 3), bc.enc_dst(T, 7, 0x1), bc.enc_src(T, 7, SWZ_X), bc.enc_src(C, 10, SWZ_X),
        bc.enc_op(bc.OP_POW, 3), bc.enc_dst(T, 7, 0x1), bc.enc_src(T, 7, SWZ_X), bc.enc_src(C, 10, SWZ_Z),
        bc.enc_op(bc.OP_MUL, 3), bc.enc_dst(T, 7), bc.enc_src(T, 2), bc.enc_src(T, 7, SWZ_X),
        # Combine: ambient + diffuse * lightColor(c1) * NdotL + spec * lightColor(c1)
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(T, 5, 0x1), bc.enc_src(T, 5, SWZ_X), bc.enc_src(C, 10, SWZ_W),
        bc.enc_op(bc.OP_MUL, 3), bc.enc_dst(T, 8), bc.enc_src(T, 0), bc.enc_src(T, 5, SWZ_X),
        bc.enc_op(bc.OP_MAD, 4), bc.enc_dst(T, 8, sat=True), bc.enc_src(T, 8), bc.enc_src(C, 1), bc.enc_src(T, 7),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0), bc.enc_src(T, 8),
        bc.D3D_END_TOKEN,
    ]

    # =========================================================================
    # Pair 2a: Alpha-test foliage cutout (vs_2_0 + ps_2_0 with texld + texkill)
    # =========================================================================
    vs2a = [
        bc.D3DVS_2_0,
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 1),
        *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, I, 2),
        bc.enc_op(bc.OP_M4x4, 3), bc.enc_dst(bc.RT_RASTOUT, 0), bc.enc_src(I, 0), bc.enc_src(C, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_TEXCRDOUT, 0), bc.enc_src(I, 1),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_ATTROUT, 0), bc.enc_src(I, 2),
        bc.D3D_END_TOKEN,
    ]
    ps2a = [
        bc.D3DPS_2_0,
        *bc.enc_dcl_sampler(0, bc.TEXTYPE_2D),
        *bc.enc_dcl_ps2(bc.RT_INPUT, 0),    # v0 COLOR0
        *bc.enc_dcl_ps2(bc.RT_TEXTURE, 0),  # t0 TEXCOORD0
        *bc.enc_def(0, 0.5, 0.5, 0.5, 0.5),
        # texld r0, t0, s0
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 0), bc.enc_src(bc.RT_TEXTURE, 0), bc.enc_src(S, 0),
        # sub r1, r0.w, c0.x  (kill if alpha < 0.5)
        bc.enc_op(bc.OP_SUB, 3), bc.enc_dst(T, 1), bc.enc_src(T, 0, SWZ_W), bc.enc_src(C, 0, SWZ_X),
        # texkill r1
        bc.enc_op(bc.OP_TEXKILL, 1), bc.enc_dst(T, 1),
        # mul_sat r0, r0, v0; mov oC0, r0
        bc.enc_op(bc.OP_MUL, 3), bc.enc_dst(T, 0, sat=True), bc.enc_src(T, 0), bc.enc_src(I, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0), bc.enc_src(T, 0),
        bc.D3D_END_TOKEN,
    ]

    # =========================================================================
    # Pair 2b: Two-sided SM 3.0 alpha-test foliage (texld + texkill + vFace)
    # =========================================================================
    vs2b = [
        bc.D3DVS_3_0,
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
        *bc.enc_dcl_semantic(bc.USAGE_NORMAL, 0, I, 1),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 2),
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, O, 0),
        *bc.enc_dcl_semantic(bc.USAGE_NORMAL, 0, O, 1),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, O, 2),
        bc.enc_op(bc.OP_M4x4, 3), bc.enc_dst(O, 0), bc.enc_src(I, 0), bc.enc_src(C, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 1), bc.enc_src(I, 1),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 2), bc.enc_src(I, 2),
        bc.D3D_END_TOKEN,
    ]
    ps2b = [
        bc.D3DPS_3_0,
        *bc.enc_dcl_sampler(0, bc.TEXTYPE_2D),
        *bc.enc_dcl_semantic(bc.USAGE_NORMAL, 0, I, 0),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 1),
        *bc.enc_dcl_misc(bc.MISC_VFACE, 0x1),
        *bc.enc_def(2, 0.35, 0.2, 0.0, 1.0),  # alphaRef=0.35, ambient=0.2
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 0), bc.enc_src(I, 1), bc.enc_src(S, 0),
        bc.enc_op(bc.OP_SUB, 3), bc.enc_dst(T, 1), bc.enc_src(T, 0, SWZ_W), bc.enc_src(C, 2, SWZ_X),
        bc.enc_op(bc.OP_TEXKILL, 1), bc.enc_dst(T, 1),
        # Flip normal for back-facing foliage using vFace: cmp r2, vFace, v0, -v0
        bc.enc_op(bc.OP_CMP, 4), bc.enc_dst(T, 2), bc.enc_src(bc.RT_MISCTYPE, bc.MISC_VFACE, SWZ_X), bc.enc_src(I, 0), bc.enc_src(I, 0, mod=bc.SRCMOD_NEG),
        bc.enc_op(bc.OP_NRM, 2), bc.enc_dst(T, 2, 0x7), bc.enc_src(T, 2),
        bc.enc_op(bc.OP_DP3, 3), bc.enc_dst(T, 3, 0x1), bc.enc_src(T, 2), bc.enc_src(C, 0),
        bc.enc_op(bc.OP_MAX, 3), bc.enc_dst(T, 3, 0x1), bc.enc_src(T, 3, SWZ_X), bc.enc_src(C, 2, SWZ_Y),
        bc.enc_op(bc.OP_MUL, 3), bc.enc_dst(OC, 0, sat=True), bc.enc_src(T, 0), bc.enc_src(T, 3, SWZ_X),
        bc.D3D_END_TOKEN,
    ]

    # =========================================================================
    # Pair 3: Dynamic branching, bounded loop, predication & c[a0.x + N] bone skinning!
    # =========================================================================
    vs3 = [
        bc.D3DVS_3_0,
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
        *bc.enc_dcl_semantic(bc.USAGE_NORMAL, 0, I, 1),
        *bc.enc_dcl_semantic(bc.USAGE_BLENDWEIGHT, 0, I, 2),
        *bc.enc_dcl_semantic(bc.USAGE_BLENDINDICES, 0, I, 3),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 4),
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, O, 0),
        *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, O, 1),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, O, 2),
        *bc.enc_def(8, 0.0, 1.0, 3.0, 0.001),
        *bc.enc_defi(0, 4, 0, 3, 0),  # loop count=4, start=0, step=3
        # Bone 0 relative indexing: mova a0.x, v3.x; m4x3 r0.xyz, v0, c[a0.x + 16]
        bc.enc_op(bc.OP_MOVA, 2), bc.enc_dst(bc.RT_ADDR, 0, 0x1), bc.enc_src(I, 3, SWZ_X),
        bc.enc_op(bc.OP_M4x3, 4), bc.enc_dst(T, 0, 0x7), bc.enc_src(I, 0), bc.enc_src(C, 16, relative=True), bc.enc_rel(bc.RT_ADDR, 0),
        bc.enc_op(bc.OP_MUL, 3), bc.enc_dst(T, 1, 0x7), bc.enc_src(T, 0), bc.enc_src(I, 2, SWZ_X),
        # Dynamic ifc_gt v2.y, c8.w -> blend bone 1 using a0.y + c[a0.y + 16]!
        bc.enc_op(bc.OP_IFC, 2, ctrl=bc.CMP_GT), bc.enc_src(I, 2, SWZ_Y), bc.enc_src(C, 8, SWZ_W),
        bc.enc_op(bc.OP_MOVA, 2), bc.enc_dst(bc.RT_ADDR, 0, 0x2), bc.enc_src(I, 3, SWZ_Y),
        bc.enc_op(bc.OP_M4x3, 4), bc.enc_dst(T, 2, 0x7), bc.enc_src(I, 0), bc.enc_src(C, 16, relative=True), bc.enc_rel(bc.RT_ADDR, 1),
        bc.enc_op(bc.OP_MAD, 4), bc.enc_dst(T, 1, 0x7), bc.enc_src(T, 2), bc.enc_src(I, 2, SWZ_Y), bc.enc_src(T, 1),
        bc.enc_op(bc.OP_ELSE, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(T, 1, 0x7), bc.enc_src(T, 0),
        bc.enc_op(bc.OP_ENDIF, 0),
        # Loop over additive morph deltas using aL relative indexing c[aL + 100]!
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(T, 3), bc.enc_src(C, 8, SWZ_X),
        bc.enc_op(bc.OP_LOOP, 2), bc.enc_src(bc.RT_LOOP, 0), bc.enc_src(bc.RT_CONSTINT, 0),
        bc.enc_op(bc.OP_ADD, 4), bc.enc_dst(T, 3), bc.enc_src(T, 3), bc.enc_src(C, 100, relative=True), bc.enc_rel(bc.RT_LOOP, 0),
        bc.enc_op(bc.OP_BREAKC, 2, ctrl=bc.CMP_GT), bc.enc_src(T, 3, SWZ_W), bc.enc_src(C, 8, SWZ_Z),
        bc.enc_op(bc.OP_ENDLOOP, 0),
        # Project skinned position by viewProj c0..c3
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(T, 1, 0x8), bc.enc_src(C, 8, SWZ_Y),
        bc.enc_op(bc.OP_M4x4, 3), bc.enc_dst(O, 0), bc.enc_src(T, 1), bc.enc_src(C, 0),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(O, 1, sat=True), bc.enc_src(I, 1), bc.enc_src(T, 3),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 2), bc.enc_src(I, 4),
        bc.D3D_END_TOKEN,
    ]
    ps3 = [
        bc.D3DPS_3_0,
        *bc.enc_dcl_sampler(0, bc.TEXTYPE_2D),
        *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, I, 0),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 1),
        *bc.enc_def(0, 0.25, 0.5, 0.1, 1.0),
        *bc.enc_defi(0, 4, 0, 0, 0),
        *bc.enc_defb(0, True),
        # r0 = texld(v1, s0), r1 = 0
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 0), bc.enc_src(I, 1), bc.enc_src(S, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(T, 1), bc.enc_src(C, 0, SWZ_X),
        # rep i0 with breakc_ge and ifc_gt/else/endif
        bc.enc_op(bc.OP_REP, 1), bc.enc_src(bc.RT_CONSTINT, 0),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(T, 1), bc.enc_src(T, 1), bc.enc_src(C, 0, SWZ_Z),
        bc.enc_op(bc.OP_IFC, 2, ctrl=bc.CMP_GT), bc.enc_src(T, 1, SWZ_X), bc.enc_src(C, 0, SWZ_Y),
        bc.enc_op(bc.OP_MUL, 3), bc.enc_dst(T, 0), bc.enc_src(T, 0), bc.enc_src(I, 0),
        bc.enc_op(bc.OP_ELSE, 0),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(T, 0), bc.enc_src(T, 0), bc.enc_src(C, 1),
        bc.enc_op(bc.OP_ENDIF, 0),
        bc.enc_op(bc.OP_BREAKC, 2, ctrl=bc.CMP_GE), bc.enc_src(T, 1, SWZ_X), bc.enc_src(C, 0, SWZ_W),
        bc.enc_op(bc.OP_ENDREP, 0),
        # setp_gt p0 + predicated instruction + callnz l0, b0!
        bc.enc_op(bc.OP_SETP, 3, ctrl=bc.CMP_GT), bc.enc_dst(bc.RT_PREDICATE, 0), bc.enc_src(T, 0), bc.enc_src(C, 0, SWZ_Y),
        bc.enc_op(bc.OP_MUL, 4, predicated=True), bc.enc_dst(T, 0), bc.enc_pred(), bc.enc_src(T, 0), bc.enc_src(C, 2),
        bc.enc_op(bc.OP_CALLNZ, 2), bc.enc_src(bc.RT_LABEL, 0), bc.enc_src(bc.RT_CONSTBOOL, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0, sat=True), bc.enc_src(T, 0),
        bc.enc_op(bc.OP_RET, 0),
        # Subroutine l0
        bc.enc_op(bc.OP_LABEL, 1), bc.enc_src(bc.RT_LABEL, 0),
        bc.enc_op(bc.OP_MAD, 4), bc.enc_dst(T, 0, sat=True), bc.enc_src(T, 0), bc.enc_src(C, 3), bc.enc_src(C, 4),
        bc.enc_op(bc.OP_RET, 0),
        bc.D3D_END_TOKEN,
    ]

    # =========================================================================
    # Pair 4: Cubemap environment reflection + 3D volume + vertex texldl!
    # =========================================================================
    vs4 = [
        bc.D3DVS_3_0,
        *bc.enc_dcl_sampler(0, bc.TEXTYPE_2D),  # VS 3.0 vertex texture fetch!
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
        *bc.enc_dcl_semantic(bc.USAGE_NORMAL, 0, I, 1),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 2),
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, O, 0),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, O, 1),  # reflection dir
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 1, O, 2),  # uvw + lod
        *bc.enc_def(10, 0.0, 2.0, 0.25, 1.0),
        # Vertex displacement via texldl r0, v2, s0 (explicit LOD in v2.w)
        bc.enc_op(bc.OP_TEXLDL, 3), bc.enc_dst(T, 0), bc.enc_src(I, 2), bc.enc_src(S, 0),
        bc.enc_op(bc.OP_MUL, 3), bc.enc_dst(T, 0, 0x7), bc.enc_src(I, 1), bc.enc_src(T, 0, SWZ_X),
        bc.enc_op(bc.OP_MAD, 4), bc.enc_dst(T, 1, 0x7), bc.enc_src(T, 0), bc.enc_src(C, 10, SWZ_Z), bc.enc_src(I, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(T, 1, 0x8), bc.enc_src(C, 10, SWZ_W),
        bc.enc_op(bc.OP_M4x4, 3), bc.enc_dst(O, 0), bc.enc_src(T, 1), bc.enc_src(C, 0),
        # Reflection vector R = I - 2 * dot(N, I) * N
        bc.enc_op(bc.OP_SUB, 3), bc.enc_dst(T, 2, 0x7), bc.enc_src(T, 1), bc.enc_src(C, 4),
        bc.enc_op(bc.OP_NRM, 2), bc.enc_dst(T, 2, 0x7), bc.enc_src(T, 2),
        bc.enc_op(bc.OP_DP3, 3), bc.enc_dst(T, 3, 0x1), bc.enc_src(I, 1), bc.enc_src(T, 2),
        bc.enc_op(bc.OP_MUL, 3), bc.enc_dst(T, 3, 0x1), bc.enc_src(T, 3, SWZ_X), bc.enc_src(C, 10, SWZ_Y),
        bc.enc_op(bc.OP_MAD, 4), bc.enc_dst(O, 1, 0x7), bc.enc_src(I, 1, mod=bc.SRCMOD_NEG), bc.enc_src(T, 3, SWZ_X), bc.enc_src(T, 2),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 1, 0x8), bc.enc_src(I, 2, SWZ_W),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 2), bc.enc_src(I, 2),
        bc.D3D_END_TOKEN,
    ]
    ps4 = [
        bc.D3DPS_3_0,
        *bc.enc_dcl_sampler(0, bc.TEXTYPE_CUBE),   # sharp env cube
        *bc.enc_dcl_sampler(1, bc.TEXTYPE_CUBE),   # prefiltered mip cube
        *bc.enc_dcl_sampler(2, bc.TEXTYPE_VOLUME), # 3D volume LUT
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 0),  # refl + lod
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 1, I, 1),  # 3D uvw + bias
        *bc.enc_def(0, 0.5, 0.0, 0.0, 1.0),
        # texld r0, v0, s0 (cube implicit)
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 0), bc.enc_src(I, 0), bc.enc_src(S, 0),
        # texldl r1, v0, s1 (cube explicit LOD in v0.w!)
        bc.enc_op(bc.OP_TEXLDL, 3), bc.enc_dst(T, 1), bc.enc_src(I, 0), bc.enc_src(S, 1),
        # texldb r2, v1, s2 (3D volume with LOD bias in v1.w!)
        bc.enc_op(bc.OP_TEX, 3, ctrl=bc.TEXLD_BIAS), bc.enc_dst(T, 2), bc.enc_src(I, 1), bc.enc_src(S, 2),
        # lrp r3, c0.x, r0, r1; mul_sat oC0, r3, r2
        bc.enc_op(bc.OP_LRP, 4), bc.enc_dst(T, 3), bc.enc_src(C, 0, SWZ_X), bc.enc_src(T, 0), bc.enc_src(T, 1),
        bc.enc_op(bc.OP_MUL, 3), bc.enc_dst(OC, 0, sat=True), bc.enc_src(T, 3), bc.enc_src(T, 2),
        bc.D3D_END_TOKEN,
    ]

    # =========================================================================
    # Pair 5: Screen-space derivatives (dsx/dsy), vPos, texldd, texldp & oDepth!
    # =========================================================================
    vs5 = [
        bc.D3DVS_3_0,
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 1),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 1, I, 2),
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, O, 0),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, O, 1),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 1, O, 2),
        *bc.enc_dcl_semantic(bc.USAGE_PSIZE, 0, O, 3),
        *bc.enc_def(4, 4.0, 0.0, 0.0, 1.0),
        bc.enc_op(bc.OP_M4x4, 3), bc.enc_dst(O, 0), bc.enc_src(I, 0), bc.enc_src(C, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 1), bc.enc_src(I, 1),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 2), bc.enc_src(I, 2),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 3, 0x1), bc.enc_src(C, 4, SWZ_X),
        bc.D3D_END_TOKEN,
    ]
    ps5 = [
        bc.D3DPS_3_0,
        *bc.enc_dcl_sampler(0, bc.TEXTYPE_2D),
        *bc.enc_dcl_sampler(1, bc.TEXTYPE_2D),
        *bc.enc_dcl_misc(bc.MISC_VPOS, 0x3),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 0),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 1, I, 1),
        *bc.enc_def(0, 0.001, 0.5, 0.25, 0.99),
        # Screen-space derivatives of UV: dsx r0, v0; dsy r1, v0
        bc.enc_op(bc.OP_DSX, 2), bc.enc_dst(T, 0), bc.enc_src(I, 0),
        bc.enc_op(bc.OP_DSY, 2), bc.enc_dst(T, 1), bc.enc_src(I, 0),
        # Explicit gradient sample: texldd r2, v0, s0, r0, r1
        bc.enc_op(bc.OP_TEXLDD, 5), bc.enc_dst(T, 2), bc.enc_src(I, 0), bc.enc_src(S, 0), bc.enc_src(T, 0), bc.enc_src(T, 1),
        # Projective sample: texldp r3, v1, s1
        bc.enc_op(bc.OP_TEX, 3, ctrl=bc.TEXLD_PROJECT), bc.enc_dst(T, 3), bc.enc_src(I, 1), bc.enc_src(S, 1),
        # Screen-space vPos modulation: frc r4, vPos * c0.x
        bc.enc_op(bc.OP_MUL, 3), bc.enc_dst(T, 4), bc.enc_src(bc.RT_MISCTYPE, bc.MISC_VPOS), bc.enc_src(C, 0, SWZ_X),
        bc.enc_op(bc.OP_FRC, 2), bc.enc_dst(T, 4), bc.enc_src(T, 4),
        # Compute custom depth oDepth.x from vPos + derivative magnitude!
        bc.enc_op(bc.OP_DP2ADD, 4), bc.enc_dst(T, 5, 0x1), bc.enc_src(T, 0), bc.enc_src(T, 1), bc.enc_src(T, 4, SWZ_X),
        bc.enc_op(bc.OP_MAD, 4), bc.enc_dst(OD, 0, 0x1, sat=True), bc.enc_src(T, 5, SWZ_X), bc.enc_src(C, 0, SWZ_Z), bc.enc_src(C, 0, SWZ_Y),
        # Final color oC0
        bc.enc_op(bc.OP_LRP, 4), bc.enc_dst(OC, 0, sat=True), bc.enc_src(T, 4, SWZ_X), bc.enc_src(T, 2), bc.enc_src(T, 3),
        bc.D3D_END_TOKEN,
    ]

    # =========================================================================
    # Pair 6: Real Windows DWM / Aero Glass 7-tap Gaussian blur + colorization tint (vs_2_0 + ps_2_0)
    # =========================================================================
    vs6 = [
        bc.D3DVS_2_0,
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 1),
        *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, I, 2),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_RASTOUT, 0), bc.enc_src(I, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_TEXCRDOUT, 0), bc.enc_src(I, 1),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_ATTROUT, 0), bc.enc_src(I, 2),
        bc.D3D_END_TOKEN,
    ]
    # Aero DWM Glass horizontal/vertical 7-tap separable Gaussian blur + tint + afterglow
    ps6 = [
        bc.D3DPS_2_0,
        *bc.enc_comment([0x4145524F, 0x474C4153]),
        *bc.enc_dcl_sampler(0, bc.TEXTYPE_2D),
        *bc.enc_dcl_ps2(bc.RT_INPUT, 0),    # v0 tint/mask
        *bc.enc_dcl_ps2(bc.RT_TEXTURE, 0),  # t0 base UV
        # 7-tap Gaussian weights (sum = 1.0)
        *bc.enc_def(0, 0.0625, 0.125, 0.1875, 0.25),
        # Dependent texture taps: t0 + c1..c7 (runtime texel offsets passed via UBO!)
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(T, 0), bc.enc_src(bc.RT_TEXTURE, 0), bc.enc_src(C, 1),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(T, 1), bc.enc_src(bc.RT_TEXTURE, 0), bc.enc_src(C, 2),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(T, 2), bc.enc_src(bc.RT_TEXTURE, 0), bc.enc_src(C, 3),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(T, 3), bc.enc_src(bc.RT_TEXTURE, 0), bc.enc_src(C, 4),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(T, 4), bc.enc_src(bc.RT_TEXTURE, 0), bc.enc_src(C, 5),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(T, 5), bc.enc_src(bc.RT_TEXTURE, 0), bc.enc_src(C, 6),
        # Sample all 7 taps
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 6), bc.enc_src(bc.RT_TEXTURE, 0), bc.enc_src(S, 0),  # center (w=0.25)
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 7), bc.enc_src(T, 0), bc.enc_src(S, 0),  # -1
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 8), bc.enc_src(T, 1), bc.enc_src(S, 0),  # +1
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 9), bc.enc_src(T, 2), bc.enc_src(S, 0),  # -2
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 10), bc.enc_src(T, 3), bc.enc_src(S, 0), # +2
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 11), bc.enc_src(T, 4), bc.enc_src(S, 0), # -3
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 0), bc.enc_src(T, 5), bc.enc_src(S, 0),  # +3
        # Weighted Gaussian sum
        bc.enc_op(bc.OP_MUL, 3), bc.enc_dst(T, 6), bc.enc_src(T, 6), bc.enc_src(C, 0, SWZ_W),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(T, 7), bc.enc_src(T, 7), bc.enc_src(T, 8),
        bc.enc_op(bc.OP_MAD, 4), bc.enc_dst(T, 6), bc.enc_src(T, 7), bc.enc_src(C, 0, SWZ_Z), bc.enc_src(T, 6),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(T, 9), bc.enc_src(T, 9), bc.enc_src(T, 10),
        bc.enc_op(bc.OP_MAD, 4), bc.enc_dst(T, 6), bc.enc_src(T, 9), bc.enc_src(C, 0, SWZ_Y), bc.enc_src(T, 6),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(T, 11), bc.enc_src(T, 11), bc.enc_src(T, 0),
        bc.enc_op(bc.OP_MAD, 4), bc.enc_dst(T, 6), bc.enc_src(T, 11), bc.enc_src(C, 0, SWZ_X), bc.enc_src(T, 6),
        # DWM Aero colorization blend: lrp_sat r6, c11.w, c10, r6; mad_sat r6, r6, v0, c12
        bc.enc_op(bc.OP_LRP, 4), bc.enc_dst(T, 6, sat=True), bc.enc_src(C, 11, SWZ_W), bc.enc_src(C, 10), bc.enc_src(T, 6),
        bc.enc_op(bc.OP_MAD, 4), bc.enc_dst(T, 6, sat=True), bc.enc_src(T, 6), bc.enc_src(I, 0), bc.enc_src(C, 12),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0), bc.enc_src(T, 6),
        bc.D3D_END_TOKEN,
    ]

    # =========================================================================
    # Pair 7: All 8 samplers (s0..s7: 6x 2D + Cube + Volume) + 4-MRT (oC0..oC3)
    # Cross-profile vs_2_a + ps_3_0 proving SM 2.a <-> SM 3.0 semantic linking!
    # =========================================================================
    vs7 = [
        bc.D3DVS_2_A,
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 1),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 1, I, 2),
        bc.enc_op(bc.OP_M4x4, 3), bc.enc_dst(bc.RT_RASTOUT, 0), bc.enc_src(I, 0), bc.enc_src(C, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_TEXCRDOUT, 0), bc.enc_src(I, 1),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_TEXCRDOUT, 1), bc.enc_src(I, 2),
        bc.D3D_END_TOKEN,
    ]
    ps7 = [
        bc.D3DPS_3_0,
        *bc.enc_dcl_sampler(0, bc.TEXTYPE_2D),
        *bc.enc_dcl_sampler(1, bc.TEXTYPE_2D),
        *bc.enc_dcl_sampler(2, bc.TEXTYPE_2D),
        *bc.enc_dcl_sampler(3, bc.TEXTYPE_2D),
        *bc.enc_dcl_sampler(4, bc.TEXTYPE_2D),
        *bc.enc_dcl_sampler(5, bc.TEXTYPE_2D),
        *bc.enc_dcl_sampler(6, bc.TEXTYPE_CUBE),
        *bc.enc_dcl_sampler(7, bc.TEXTYPE_VOLUME),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 0),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 1, I, 1),
        # Sample all 8 samplers s0..s7 into r0..r7
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 0), bc.enc_src(I, 0), bc.enc_src(S, 0),
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 1), bc.enc_src(I, 0), bc.enc_src(S, 1),
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 2), bc.enc_src(I, 0), bc.enc_src(S, 2),
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 3), bc.enc_src(I, 0), bc.enc_src(S, 3),
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 4), bc.enc_src(I, 0), bc.enc_src(S, 4),
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 5), bc.enc_src(I, 0), bc.enc_src(S, 5),
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 6), bc.enc_src(I, 1), bc.enc_src(S, 6),
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 7), bc.enc_src(I, 1), bc.enc_src(S, 7),
        # Write 4 MRT G-buffer targets oC0..oC3
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(OC, 0, sat=True), bc.enc_src(T, 0), bc.enc_src(T, 1),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(OC, 1, sat=True), bc.enc_src(T, 2), bc.enc_src(T, 3),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(OC, 2, sat=True), bc.enc_src(T, 4), bc.enc_src(T, 5),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(OC, 3, sat=True), bc.enc_src(T, 6), bc.enc_src(T, 7),
        bc.D3D_END_TOKEN,
    ]

    # =========================================================================
    # Pair 8: SM 2.a/2.b profile pair (vs_2_a + ps_2_x with dsx/dsy/setp/ifc)
    # =========================================================================
    vs8 = [
        bc.D3DVS_2_A,
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
        *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 1),
        *bc.enc_def(4, 0.5, 1.0, 0.0, 1.0),
        bc.enc_op(bc.OP_M4x4, 3), bc.enc_dst(bc.RT_RASTOUT, 0), bc.enc_src(I, 0), bc.enc_src(C, 0),
        bc.enc_op(bc.OP_SINCOS, 4), bc.enc_dst(T, 0, 0x3), bc.enc_src(I, 1, SWZ_X), bc.enc_src(C, 4), bc.enc_src(C, 4),
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(bc.RT_TEXCRDOUT, 0), bc.enc_src(I, 1), bc.enc_src(T, 0),
        bc.D3D_END_TOKEN,
    ]
    ps8 = [
        bc.D3DPS_2_X,
        *bc.enc_dcl_sampler(0, bc.TEXTYPE_2D),
        *bc.enc_dcl_ps2(bc.RT_TEXTURE, 0),
        *bc.enc_def(0, 0.25, 0.5, 0.75, 1.0),
        bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(T, 0), bc.enc_src(bc.RT_TEXTURE, 0), bc.enc_src(S, 0),
        bc.enc_op(bc.OP_DSX, 2), bc.enc_dst(T, 1), bc.enc_src(T, 0),
        bc.enc_op(bc.OP_SETP, 3, ctrl=bc.CMP_GT), bc.enc_dst(bc.RT_PREDICATE, 0), bc.enc_src(T, 0), bc.enc_src(C, 0),
        bc.enc_op(bc.OP_ADD, 4, predicated=True), bc.enc_dst(T, 0, sat=True), bc.enc_pred(), bc.enc_src(T, 0), bc.enc_src(T, 1),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0), bc.enc_src(T, 0),
        bc.D3D_END_TOKEN,
    ]

    return {
        "1_blinn_phong_sm30": (vs1, ps1),
        "2a_alpha_cutout_ps20": (vs2a, ps2a),
        "2b_foliage_vface_sm30": (vs2b, ps2b),
        "3_skinning_branch_loop_sm30": (vs3, ps3),
        "4_cubemap_vtf_volume_sm30": (vs4, ps4),
        "5_vpos_deriv_odepth_sm30": (vs5, ps5),
        "6_aero_glass_blur_ps20": (vs6, ps6),
        "7_mrt4_8samplers_vs2a_ps30": (vs7, ps7),
        "8_deriv_pred_vs2a_ps2x": (vs8, ps8),
    }


# ---- Comprehensive Negative Fail-Closed Suite ----

def run_negative_suite(bc, glsl_mod) -> list[dict]:
    results: list[dict] = []
    T, I, C, O, OC, S = bc.RT_TEMP, bc.RT_INPUT, bc.RT_CONST, bc.RT_OUTPUT, bc.RT_COLOROUT, bc.RT_SAMPLER

    def expect_fail(name: str, expected_code: str, fn) -> None:
        try:
            fn()
        except bc.D3D9SM3Error as exc:
            if exc.code != expected_code:
                raise RuntimeError(f"negative {name!r}: got {exc.code}, expected {expected_code}: {exc}") from exc
            results.append({"case": name, "rejected_code": exc.code, "reason": str(exc)})
            return
        raise RuntimeError(f"negative {name!r} unexpectedly PASSED!")

    # 1. Bad versions & framing
    for lbl, ver in (("vs_1_1", 0xFFFE0101), ("ps_1_4", 0xFFFF0104), ("dxbc", 0x43425844), ("vs_4_0", 0xFFFE0400)):
        expect_fail(f"bad-version-{lbl}", "ERR_VERSION", lambda v=ver: bc.decode_sm3_tokens([v, bc.D3D_END_TOKEN]))
    expect_fail("empty-stream", "ERR_TRUNCATED", lambda: bc.decode_sm3_tokens(b""))
    expect_fail("unaligned-bytes", "ERR_TRUNCATED", lambda: bc.decode_sm3_tokens(b"\x00\x03\xfe\xff\x99"))
    expect_fail("missing-end", "ERR_TRUNCATED", lambda: bc.decode_sm3_tokens([bc.D3DVS_3_0, bc.enc_op(bc.OP_NOP, 0)]))
    expect_fail(
        "trailing-after-end", "ERR_SYNTAX",
        lambda: bc.decode_sm3_tokens([
            bc.D3DVS_3_0, *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
            *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, O, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 0), bc.enc_src(I, 0),
            bc.D3D_END_TOKEN, 0xDEADBEEF,
        ]),
    )

    # 2. Malformed control flow
    expect_fail(
        "unclosed-ifc", "ERR_FLOW",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_3_0, *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, I, 0),
            bc.enc_op(bc.OP_IFC, 2, ctrl=bc.CMP_GT), bc.enc_src(I, 0), bc.enc_src(C, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0), bc.enc_src(I, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "orphan-else", "ERR_FLOW",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_3_0, *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, I, 0),
            bc.enc_op(bc.OP_ELSE, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0), bc.enc_src(I, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "duplicate-else", "ERR_FLOW",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_3_0, *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, I, 0),
            bc.enc_op(bc.OP_IFC, 2, ctrl=bc.CMP_GT), bc.enc_src(I, 0), bc.enc_src(C, 0),
            bc.enc_op(bc.OP_ELSE, 0),
            bc.enc_op(bc.OP_ELSE, 0),
            bc.enc_op(bc.OP_ENDIF, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "crossed-if-endrep", "ERR_FLOW",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_3_0, *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, I, 0),
            bc.enc_op(bc.OP_IFC, 2, ctrl=bc.CMP_GT), bc.enc_src(I, 0), bc.enc_src(C, 0),
            bc.enc_op(bc.OP_ENDREP, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "break-outside-loop", "ERR_FLOW",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_3_0, *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, I, 0),
            bc.enc_op(bc.OP_BREAK, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0), bc.enc_src(I, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "aL-outside-loop", "ERR_FLOW",
        lambda: bc.decode_sm3_tokens([
            bc.D3DVS_3_0, *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
            *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, O, 0),
            bc.enc_op(bc.OP_MOV, 3), bc.enc_dst(O, 0), bc.enc_src(C, 0, relative=True), bc.enc_rel(bc.RT_LOOP, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "undefined-call-label", "ERR_FLOW",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_3_0, *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, I, 0),
            bc.enc_op(bc.OP_CALL, 1), bc.enc_src(bc.RT_LABEL, 99),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0), bc.enc_src(I, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "recursive-call-cycle", "ERR_FLOW",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_3_0, *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, I, 0),
            bc.enc_op(bc.OP_CALL, 1), bc.enc_src(bc.RT_LABEL, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0), bc.enc_src(I, 0),
            bc.enc_op(bc.OP_RET, 0),
            bc.enc_op(bc.OP_LABEL, 1), bc.enc_src(bc.RT_LABEL, 0),
            bc.enc_op(bc.OP_CALL, 1), bc.enc_src(bc.RT_LABEL, 0),
            bc.enc_op(bc.OP_RET, 0),
            bc.D3D_END_TOKEN,
        ]),
    )

    # 3. OOB constants, samplers, illegal profile ops, non-finite def
    expect_fail(
        "oob-vs3-const-c256", "ERR_REGISTER",
        lambda: bc.decode_sm3_tokens([
            bc.D3DVS_3_0, *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
            *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, O, 0),
            bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(O, 0), bc.enc_src(I, 0), bc.enc_src(C, 256),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "oob-ps3-const-c224", "ERR_REGISTER",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_3_0, *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, I, 0),
            bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(OC, 0), bc.enc_src(I, 0), bc.enc_src(C, 224),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "oob-ps2-const-c32", "ERR_REGISTER",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps2(I, 0),
            bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(T, 0), bc.enc_src(I, 0), bc.enc_src(C, 32),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0), bc.enc_src(T, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "oob-matrix-c254", "ERR_REGISTER",
        lambda: bc.decode_sm3_tokens([
            bc.D3DVS_3_0, *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
            *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, O, 0),
            bc.enc_op(bc.OP_M4x4, 3), bc.enc_dst(O, 0), bc.enc_src(I, 0), bc.enc_src(C, 254),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "oob-ps-sampler-s8", "ERR_SAMPLER",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_3_0, *bc.enc_dcl_sampler(8, bc.TEXTYPE_2D), bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "implicit-texld-in-vs3", "ERR_UNSUPPORTED_OP",
        lambda: bc.decode_sm3_tokens([
            bc.D3DVS_3_0, *bc.enc_dcl_sampler(0, bc.TEXTYPE_2D),
            *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
            *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, O, 0),
            bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(O, 0), bc.enc_src(I, 0), bc.enc_src(S, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "texldp-on-cubemap", "ERR_SAMPLER",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_3_0, *bc.enc_dcl_sampler(0, bc.TEXTYPE_CUBE),
            *bc.enc_dcl_semantic(bc.USAGE_TEXCOORD, 0, I, 0),
            bc.enc_op(bc.OP_TEX, 3, ctrl=bc.TEXLD_PROJECT), bc.enc_dst(OC, 0), bc.enc_src(I, 0), bc.enc_src(S, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "coissue-flag", "ERR_MODIFIER",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_3_0, *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, I, 0),
            bc.enc_op(bc.OP_MOV, 2, flags=bc.INST_COISSUE), bc.enc_dst(OC, 0), bc.enc_src(I, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "predicated-if", "ERR_MODIFIER",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_3_0, *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, I, 0),
            bc.enc_op(bc.OP_IF, 1, predicated=True), bc.enc_src(bc.RT_CONSTBOOL, 0),
            bc.enc_op(bc.OP_ENDIF, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "nonfinite-def-nan", "ERR_NONFINITE",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_3_0, *bc.enc_dcl_semantic(bc.USAGE_COLOR, 0, I, 0),
            bc.enc_op(bc.OP_DEF, 5), bc.enc_dst(C, 0), 0x7FC00000, 0, 0, 0,
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0), bc.enc_src(I, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "dsx-in-ps20", "ERR_UNSUPPORTED_OP",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps2(I, 0),
            bc.enc_op(bc.OP_DSX, 2), bc.enc_dst(T, 0), bc.enc_src(I, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0), bc.enc_src(T, 0),
            bc.D3D_END_TOKEN,
        ]),
    )

    # 4. Cross-stage VS <-> PS semantic mismatch
    vs_minimal = bc.decode_sm3_tokens([
        bc.D3DVS_3_0,
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
        *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, O, 0),
        *bc.enc_dcl_semantic(bc.USAGE_NORMAL, 0, O, 1),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 0), bc.enc_src(I, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(O, 1), bc.enc_src(I, 0),
        bc.D3D_END_TOKEN,
    ])
    ps_wants_tangent = bc.decode_sm3_tokens([
        bc.D3DPS_3_0,
        *bc.enc_dcl_semantic(bc.USAGE_TANGENT, 0, I, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0), bc.enc_src(I, 0),
        bc.D3D_END_TOKEN,
    ])
    expect_fail(
        "mismatched-vs-ps-semantic-tangent0", "ERR_LINKAGE",
        lambda: glsl_mod.translate_sm3_pair_to_glsl(vs_minimal, ps_wants_tangent),
    )
    expect_fail(
        "ps3-declares-position0-varying", "ERR_LINKAGE",
        lambda: bc.decode_sm3_tokens([
            bc.D3DPS_3_0,
            *bc.enc_dcl_semantic(bc.USAGE_POSITION, 0, I, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(OC, 0), bc.enc_src(I, 0),
            bc.D3D_END_TOKEN,
        ]),
    )

    return results


# ---- Content-Addressed SHA-256 Cache & Full E2E Runner ----

def _compute_cache_key(
    vs_sha: str, ps_sha: str, mesa_commit: str | None, translator_sha: str, y_flip: bool
) -> str:
    payload = {
        "schema": "glass7.agx.d3d9-sm3-cache.v2",
        "chip": "G15C",
        "isa_encoding": "AGX3B",
        "mesa_commit": mesa_commit,
        "translator_sha256": translator_sha,
        "vs_sha256": vs_sha,
        "ps_sha256": ps_sha,
        "y_flip": y_flip,
    }
    return sha256(json.dumps(payload, sort_keys=True).encode("utf-8")).hexdigest()


def _translator_fingerprint() -> str:
    h = sha256()
    for name in ("d3d9_sm3_bc.py", "d3d9_sm3_to_glsl.py", "d3d9_sm3_to_msl.py", "g7_sm3_compiler.c"):
        h.update(name.encode("ascii") + b"\0" + (HERE / name).read_bytes() + b"\0")
    return h.hexdigest()


def compile_pair_cached(
    *,
    name: str,
    vs_words: list[int],
    ps_words: list[int],
    bc,
    glsl_mod,
    msl_mod,
    compiler_bin: Path,
    glslang: str,
    spirv_val: str,
    xcrun: str,
    cache_dir: Path,
    mesa_commit: str | None,
    translator_sha: str,
    y_flip: bool = True,
) -> tuple[dict, bool]:
    vs = bc.decode_sm3_tokens(vs_words, expected_stage="vs")
    ps = bc.decode_sm3_tokens(ps_words, expected_stage="ps")
    key = _compute_cache_key(vs.sha256_hex, ps.sha256_hex, mesa_commit, translator_sha, y_flip)
    entry = cache_dir / key
    manifest_path = entry / "manifest.json"

    if entry.is_dir() and manifest_path.is_file():
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        if manifest.get("cache_key") != key:
            raise RuntimeError(f"cache key mismatch in {entry}")
        for fname, exp_sha in manifest["artifact_sha256"].items():
            if _sha256_file(entry / fname) != exp_sha:
                raise RuntimeError(f"cache integrity mismatch (tampered {fname}) in {entry}")
        verify_g7sb_v2((entry / "program.g7sb").read_bytes(), manifest["artifact_sha256"]["program.g7sb"])
        return manifest, True

    staging = cache_dir / f".stage-{name}-{os.getpid()}"
    if staging.exists():
        shutil.rmtree(staging)
    staging.mkdir(parents=True, exist_ok=True)

    try:
        (staging / "vs.d3d9.asm").write_text(bc.disassemble_sm3(vs), encoding="utf-8")
        (staging / "ps.d3d9.asm").write_text(bc.disassemble_sm3(ps), encoding="utf-8")

        # 1. Vulkan 1.2 GLSL 450 -> glslangValidator -> spirv-val
        glsl_pair = glsl_mod.translate_sm3_pair_to_glsl(vs, ps, y_flip=y_flip)
        (staging / "vs.glsl").write_text(glsl_pair.vs.glsl_source, encoding="utf-8")
        (staging / "ps.glsl").write_text(glsl_pair.ps.glsl_source, encoding="utf-8")

        vs_spv = staging / "vs.spv"
        ps_spv = staging / "ps.spv"
        _run_checked([glslang, "-V", "--target-env", "vulkan1.2", "-S", "vert", "-o", str(vs_spv), str(staging / "vs.glsl")])
        _run_checked([glslang, "-V", "--target-env", "vulkan1.2", "-S", "frag", "-o", str(ps_spv), str(staging / "ps.glsl")])
        _run_checked([spirv_val, "--target-env", "vulkan1.2", str(vs_spv)])
        _run_checked([spirv_val, "--target-env", "vulkan1.2", str(ps_spv)])

        # 2. Local Aurora Mesa NIR -> G15C AGX3B + .g7sb v2 + zero-page audit
        agx_json_raw = _run_checked([
            str(compiler_bin),
            str(vs_spv),
            str(ps_spv),
            f"0x{vs.version_token:08x}",
            f"0x{ps.version_token:08x}",
            "1" if y_flip else "0",
            str(staging),
        ])
        agx_info = json.loads(agx_json_raw)
        if agx_info["zero_page_hits"] != 0:
            raise RuntimeError(f"{name}: forbidden 0x100000000 zero-page hits: {agx_info['zero_page_hits']}")
        g7sb_v2_info = verify_g7sb_v2((staging / "program.g7sb").read_bytes(), agx_info["g7sb_sha256"])

        # 3. Direct Apple Metal MSL 2.4+ -> xcrun metal -c (real Metal AIR!)
        msl_tr = msl_mod.translate_sm3_pair_to_msl(vs, ps, y_flip=False)
        msl_path = staging / "shader.metal"
        air_path = staging / "shader.air"
        msl_path.write_text(msl_tr.msl_source, encoding="utf-8")
        _run_checked([
            xcrun, "metal", "-std=macos-metal2.4", "-Wall", "-Werror",
            "-c", str(msl_path), "-o", str(air_path),
        ])
        air_bytes = air_path.stat().st_size
        if air_bytes <= 0:
            raise RuntimeError(f"{name}: empty Metal AIR output")

        tracked_files = (
            "vs.d3d9.asm", "ps.d3d9.asm", "vs.glsl", "ps.glsl", "vs.spv", "ps.spv",
            "vs.nir", "fs.nir", "vs.agx.nir", "fs.agx.nir",
            "vs.agx3b.asm", "fs.agx3b.asm", "bg_clear.agx3b.asm", "eot_store.agx3b.asm",
            "usc_code.bin", "program.g7sb", "shader.metal", "shader.air",
        )
        manifest = {
            "name": name,
            "cache_key": key,
            "vs_profile": vs.profile,
            "ps_profile": ps.profile,
            "linked_varyings": [
                {
                    "location": v.location,
                    "semantic": v.semantic.name,
                    "vs_reg": v.vs_reg_num,
                    "ps_reg": v.ps_reg_num,
                }
                for v in glsl_pair.link.varyings
            ],
            "spirv": {
                "vs_bytes": vs_spv.stat().st_size,
                "ps_bytes": ps_spv.stat().st_size,
                "spirv_val_passed": True,
            },
            "agx3b": agx_info,
            "g7sb_v2": g7sb_v2_info,
            "metal": {
                "msl_bytes": msl_path.stat().st_size,
                "air_bytes": air_bytes,
                "air_sha256": _sha256_file(air_path),
                "vs_entry": msl_tr.vs_entry,
                "ps_entry": msl_tr.ps_entry,
                "vs_const_buffer": msl_tr.vs_const_buffer_index,
                "ps_const_buffer": msl_tr.ps_const_buffer_index,
                "vs_samplers": msl_tr.vs_samplers,
                "ps_samplers": msl_tr.ps_samplers,
            },
            "artifact_sha256": {f: _sha256_file(staging / f) for f in tracked_files},
        }
        (staging / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        os.replace(staging, entry)
        return manifest, False
    except Exception:
        shutil.rmtree(staging, ignore_errors=True)
        raise


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--mesa-src", type=Path,
        default=Path(os.environ.get("MESA_SRC", str(DEFAULT_MESA_SRC))),
        help="Local Aurora Mesa source checkout (or set MESA_SRC)",
    )
    ap.add_argument(
        "--mesa-cache", type=Path,
        default=Path(os.environ["MESA_CACHE"]) if os.environ.get("MESA_CACHE") else None,
        help="Prebuilt Aurora Mesa meson-build / agx-gen cache directory (or set MESA_CACHE)",
    )
    ap.add_argument(
        "--out-dir", "--scratch", "--work-dir", dest="out_dir", type=Path,
        default=Path(os.environ["G7_SCRATCH_DIR"]) if os.environ.get("G7_SCRATCH_DIR") else None,
        help="Private scratch output directory (defaults to a fresh temp directory)",
    )
    args = ap.parse_args(argv)
    if args.mesa_cache is None:
        ap.error("--mesa-cache (or MESA_CACHE env var) is required")

    mesa_src = args.mesa_src.resolve()
    mesa_cache = args.mesa_cache.resolve()
    out_dir = (args.out_dir.resolve() if args.out_dir is not None
               else Path(tempfile.mkdtemp(prefix="glass7-sm3-verify-")))
    out_dir.mkdir(parents=True, exist_ok=True)

    bc, glsl_mod, msl_mod = _load_modules()
    glslang = _resolve_tool("GLSLANG", ("glslangValidator",))
    spirv_val = _resolve_tool("SPIRV_VAL", ("spirv-val",))
    xcrun = _resolve_tool("XCRUN", ("xcrun", "/usr/bin/xcrun"))

    compiler_bin = build_g7_sm3_compiler(mesa_src, mesa_cache, out_dir)
    mesa_commit = _git_rev(mesa_src)
    translator_sha = _translator_fingerprint()

    cache_a = out_dir / "cache-a"
    cache_b = out_dir / "cache-b"
    for d in (cache_a, cache_b):
        if d.exists():
            shutil.rmtree(d)
        d.mkdir(parents=True, exist_ok=True)

    corpus = build_shader_corpus(bc)
    pair_results: dict[str, dict] = {}
    determinism_checks: dict[str, bool] = {}

    for name, (vs_w, ps_w) in corpus.items():
        # Pass 1: fresh cache-a (miss)
        m_a1, hit_a1 = compile_pair_cached(
            name=name, vs_words=vs_w, ps_words=ps_w,
            bc=bc, glsl_mod=glsl_mod, msl_mod=msl_mod,
            compiler_bin=compiler_bin, glslang=glslang, spirv_val=spirv_val, xcrun=xcrun,
            cache_dir=cache_a, mesa_commit=mesa_commit, translator_sha=translator_sha,
        )
        if hit_a1:
            raise RuntimeError(f"{name}: unexpected cache hit on fresh cache-a")

        # Pass 2: repeat cache-a (hit)
        m_a2, hit_a2 = compile_pair_cached(
            name=name, vs_words=vs_w, ps_words=ps_w,
            bc=bc, glsl_mod=glsl_mod, msl_mod=msl_mod,
            compiler_bin=compiler_bin, glslang=glslang, spirv_val=spirv_val, xcrun=xcrun,
            cache_dir=cache_a, mesa_commit=mesa_commit, translator_sha=translator_sha,
        )
        if not hit_a2 or m_a2["cache_key"] != m_a1["cache_key"]:
            raise RuntimeError(f"{name}: cache hit check failed")

        # Pass 3: independent fresh cache-b -> bit-identical AGX3B & .g7sb v2 determinism check!
        m_b1, hit_b1 = compile_pair_cached(
            name=name, vs_words=vs_w, ps_words=ps_w,
            bc=bc, glsl_mod=glsl_mod, msl_mod=msl_mod,
            compiler_bin=compiler_bin, glslang=glslang, spirv_val=spirv_val, xcrun=xcrun,
            cache_dir=cache_b, mesa_commit=mesa_commit, translator_sha=translator_sha,
        )
        if hit_b1:
            raise RuntimeError(f"{name}: unexpected hit on cache-b")

        agx_det_keys = ("vs.spv", "ps.spv", "vs.agx3b.asm", "fs.agx3b.asm", "usc_code.bin", "program.g7sb", "shader.metal")
        det_ok = all(m_a1["artifact_sha256"][k] == m_b1["artifact_sha256"][k] for k in agx_det_keys)
        if not det_ok:
            diffs = {
                k: (m_a1["artifact_sha256"][k], m_b1["artifact_sha256"][k])
                for k in agx_det_keys
                if m_a1["artifact_sha256"][k] != m_b1["artifact_sha256"][k]
            }
            raise RuntimeError(f"{name}: non-deterministic rebuild across fresh caches: {diffs}")

        determinism_checks[name] = True
        pair_results[name] = m_a1

    # Cache tamper rejection test on cache-b's first entry
    first_name, (first_vs, first_ps) = next(iter(corpus.items()))
    first_key = pair_results[first_name]["cache_key"]
    tamper_file = cache_b / first_key / "program.g7sb"
    raw = bytearray(tamper_file.read_bytes())
    raw[-1] ^= 0xFF
    tamper_file.write_bytes(bytes(raw))
    tamper_rejected = False
    try:
        compile_pair_cached(
            name=first_name, vs_words=first_vs, ps_words=first_ps,
            bc=bc, glsl_mod=glsl_mod, msl_mod=msl_mod,
            compiler_bin=compiler_bin, glslang=glslang, spirv_val=spirv_val, xcrun=xcrun,
            cache_dir=cache_b, mesa_commit=mesa_commit, translator_sha=translator_sha,
        )
    except RuntimeError:
        tamper_rejected = True
    if not tamper_rejected:
        raise RuntimeError("tampered cache-b .g7sb v2 entry was NOT rejected!")

    # Negative fail-closed suite
    negative_results = run_negative_suite(bc, glsl_mod)

    receipt = {
        "schema": "glass7.agx.sm3-compiler-e2e.v1",
        "status": "ok",
        "executed_on_device": False,
        "chip": "G15C",
        "isa_encoding": "AGX3B",
        "mesa_commit": mesa_commit,
        "translator_sha256": translator_sha,
        "compiler_bin": str(compiler_bin),
        "pairs_compiled": len(pair_results),
        "all_deterministic": all(determinism_checks.values()),
        "cache_hit_verified": True,
        "cache_tamper_rejected": tamper_rejected,
        "zero_page_audit_clean": all(p["agx3b"]["zero_page_hits"] == 0 for p in pair_results.values()),
        "negative_cases_rejected": len(negative_results),
        "pairs": pair_results,
        "negative_suite": negative_results,
    }
    receipt_path = out_dir / "sm3_compiler_e2e.json"
    receipt_path.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    # Concise stdout summary
    print(f"SM3 E2E PASSED: {len(pair_results)} pairs compiled, all_deterministic={receipt['all_deterministic']}, "
          f"zero_page_clean={receipt['zero_page_audit_clean']}, tamper_rejected={tamper_rejected}, "
          f"negative_rejected={len(negative_results)}")
    for pname, info in pair_results.items():
        vs_i = info["agx3b"]["vs"]
        fs_i = info["agx3b"]["fs"]
        m_i = info["metal"]
        print(
            f"  {pname:28s} [{info['vs_profile']}+{info['ps_profile']}] "
            f"AGX3B VS={vs_i['main_bytes']}B/{vs_i['agx3b_instrs']}i FS={fs_i['main_bytes']}B/{fs_i['agx3b_instrs']}i "
            f"g7sb={info['g7sb_v2']['total_bytes']}B MetalAIR={m_i['air_bytes']}B"
        )
    print(f"Receipt: {receipt_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
