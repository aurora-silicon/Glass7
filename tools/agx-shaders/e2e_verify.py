#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verifiable offline E2E verification suite for tools/agx-shaders/.

Exercises the complete Direct3D 9 -> Mesa NIR -> G15C AGX3B shader translation,
dynamic compilation, content-addressed cache, physical-compatible export,
freestanding ARM64 codegen audit, and real Mesa AGX3B stream validation path
strictly outside all Git repositories:

  1. Real tools/d3dprobe ingestion (g7d3d_vs20_bytecode + g7d3d_ps20_bytecode
     from tools/d3dprobe/g7d3d_abi.h), exact D3D9 SM 2.0 math verification
     against G7D3D_SH_EXP_{R,G,B} = (0xDF, 0x80, 0x80), translation to GLSL 450
     -> validated Vulkan 1.2 SPIR-V -> validated Mesa NIR -> G15C AGX3B
     executables, Ioto programs, containers, VIT, and .g7sb / g7_render_bundle.h.
  2. Repeat determinism across two independent caches (bit-identical artifacts).
  3. Dynamic cache lifecycle: miss -> hit -> option-key miss -> tamper rejection.
  4. Extended validated SM 2.0 corpus:
       - d3dprobe_sm20        (real tools/d3dprobe VS + PS with PS c0)
       - vs_mvp_ps_alu        (VS m4x4/c0..c4/oT0 + PS def/mad/lrp/cmp/dp3/
                               min/max/frc/abs/rcp/rsq/exp/log/pow/nrm/crs/
                               sincos/dp2add/srcmods/_sat/partial-wmask)
       - passthrough_zero_const (zero runtime constants; matches g7_raster shape)
  5. Comprehensive negative fail-closed rejection suite (25+ invalid/unsupported
     D3D9 token streams, linkage errors, and unsafe/tampered bundles).
  6. Freestanding ARM64 UEFI COFF compile + strict codegen audit of
     g7_agx_shader_abi.c (zero _fltused, zero __chkstk, zero stur qN).
  7. Host behavioral E2E (e2e_host_harness.c) linking g7_agx_shader_abi.c +
     real firmware/agx/render + real upstream AppleAgxWddm/core + ALL 5 REAL
     Aurora Mesa AGX3B validators over live 42/42 UAT page tables!

Always emits executed_on_device: false; never claims live silicon execution.
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import os
from pathlib import Path
import platform
import re
import shutil
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
GLASS7_ROOT = HERE.parents[1]
AGX_DIR = GLASS7_ROOT / "firmware" / "agx"
RENDER_DIR = AGX_DIR / "render"
D3DPROBE_ABI_H = GLASS7_ROOT / "tools" / "d3dprobe" / "g7d3d_abi.h"

UPSTREAM_CORE_SOURCES = (
    "agx_uat.c",
    "agxw_boot_common.c",
    "agxw_contract.c",
    "agxw_profile.c",
    "agxw_kernel_uat.c",
    "agxw_agx3_render.c",
    "agxw_agx3_translate.c",
    "agxw_agx3_compute.c",
    "agxw_agx3_sksm.c",
    "agxw_job_common.c",
    "agxw_g15_job.c",
)

ARM64_CFLAGS = (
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
    "-mgeneral-regs-only",
    "-ffunction-sections",
    "-fdata-sections",
    "-Wall",
    "-Wextra",
    "-Werror",
)


def _load_pkg():
    spec = importlib.util.spec_from_file_location(
        "agx_shaders_pkg",
        HERE / "__init__.py",
        submodule_search_locations=[str(HERE)],
    )
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules["agx_shaders_pkg"] = mod
    spec.loader.exec_module(mod)
    return mod


def _run_checked(cmd: list[str], cwd: Path | None = None) -> str:
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if res.returncode != 0:
        detail = (res.stdout + "\n" + res.stderr).strip()
        raise RuntimeError(f"command failed (rc={res.returncode}): {' '.join(cmd)}\n{detail}")
    return res.stdout


def _resolve_tool(env_name: str, candidates: tuple[str, ...]) -> str:
    val = os.environ.get(env_name)
    if val and shutil.which(val):
        return val
    for c in candidates:
        p = Path(c)
        if p.is_absolute():
            if p.is_file() and os.access(p, os.X_OK):
                return str(p)
        else:
            found = shutil.which(c)
            if found:
                return found
    raise RuntimeError(f"missing required tool for {env_name}: {candidates}")


def _windows_texld():
    source = (GLASS7_ROOT / "drivers/graphics/wddm/draw_verify.inc").read_text()
    body = source.split("static const DWORD program[] = {", 1)[1].split("};", 1)[0]
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
    return tuple(int(word, 0) for word in body.split(",") if word.strip())


def _build_extended_shader_pairs(bc) -> dict[str, tuple[tuple[int, ...], tuple[int, ...]]]:
    """Build real SM 2.0 VS+PS pairs exercising the full validated subset."""
    # Pair 2: VS does m4x4 oPos, v0, c0; mul oD0, v1, c4; sge/slt test into r0;
    # mov oT0, v2; plus comment & nop.
    vs_mvp = [
        bc.D3DVS_2_0,
        *bc.enc_comment([0x47375653, 0x30323030]),
        bc.enc_op(bc.OP_NOP, 0),
        *bc.enc_dcl_vs(bc.USAGE_POSITION, 0, 0),
        *bc.enc_dcl_vs(bc.USAGE_COLOR, 0, 1),
        *bc.enc_dcl_vs(bc.USAGE_TEXCOORD, 0, 2),
        *bc.enc_def(5, 0.5, 0.25, 0.0, 1.0),
        # m4x4 r0, v0, c0
        bc.enc_op(bc.OP_M4x4, 3), bc.enc_dst(bc.RT_TEMP, 0), bc.enc_src(bc.RT_INPUT, 0), bc.enc_src(bc.RT_CONST, 0),
        # mov oPos, r0
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_RASTOUT, 0), bc.enc_src(bc.RT_TEMP, 0),
        # sge r1, v1, c5
        bc.enc_op(bc.OP_SGE, 3), bc.enc_dst(bc.RT_TEMP, 1), bc.enc_src(bc.RT_INPUT, 1), bc.enc_src(bc.RT_CONST, 5),
        # slt r2, v1, c5
        bc.enc_op(bc.OP_SLT, 3), bc.enc_dst(bc.RT_TEMP, 2), bc.enc_src(bc.RT_INPUT, 1), bc.enc_src(bc.RT_CONST, 5),
        # add r1, r1, r2  (always vec4(1.0))
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(bc.RT_TEMP, 1), bc.enc_src(bc.RT_TEMP, 1), bc.enc_src(bc.RT_TEMP, 2),
        # mul r1, v1, c4
        bc.enc_op(bc.OP_MUL, 3), bc.enc_dst(bc.RT_TEMP, 1), bc.enc_src(bc.RT_INPUT, 1), bc.enc_src(bc.RT_CONST, 4),
        # mov oD0, r1
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_ATTROUT, 0), bc.enc_src(bc.RT_TEMP, 1),
        # mov oT0, v2
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_TEXCRDOUT, 0), bc.enc_src(bc.RT_INPUT, 2),
        bc.D3D_END_TOKEN,
    ]

    # PS exercises def, mad, lrp, cmp, dp3, dp4, dp2add, min, max, frc, abs,
    # rcp, rsq, exp, log, pow, nrm, crs, sincos, sub, source modifiers, _sat,
    # partial write masks, and swizzles!
    ps_alu = [
        bc.D3DPS_2_0,
        *bc.enc_comment([0x47375053]),
        *bc.enc_dcl_ps(bc.RT_INPUT, 0),     # dcl v0
        *bc.enc_dcl_ps(bc.RT_TEXTURE, 0),   # dcl t0
        *bc.enc_def(7, 0.25, 0.5, 0.75, 1.0),
        *bc.enc_def(8, 2.0, 0.5, 1.0, 0.0),
        # mad r0, v0, c1, c0
        bc.enc_op(bc.OP_MAD, 4), bc.enc_dst(bc.RT_TEMP, 0), bc.enc_src(bc.RT_INPUT, 0), bc.enc_src(bc.RT_CONST, 1), bc.enc_src(bc.RT_CONST, 0),
        # lrp r1, c7, r0, t0
        bc.enc_op(bc.OP_LRP, 4), bc.enc_dst(bc.RT_TEMP, 1), bc.enc_src(bc.RT_CONST, 7), bc.enc_src(bc.RT_TEMP, 0), bc.enc_src(bc.RT_TEXTURE, 0),
        # sub r2, r1, c7_bias
        bc.enc_op(bc.OP_SUB, 3), bc.enc_dst(bc.RT_TEMP, 2), bc.enc_src(bc.RT_TEMP, 1), bc.enc_src(bc.RT_CONST, 7, mod=0x2),
        # cmp r1, r2, r1_abs, r0_comp
        bc.enc_op(bc.OP_CMP, 4), bc.enc_dst(bc.RT_TEMP, 1), bc.enc_src(bc.RT_TEMP, 2), bc.enc_src(bc.RT_TEMP, 1, mod=0xB), bc.enc_src(bc.RT_TEMP, 0, mod=0x6),
        # dp3 r3.x, r1, c7
        bc.enc_op(bc.OP_DP3, 3), bc.enc_dst(bc.RT_TEMP, 3, 0x1), bc.enc_src(bc.RT_TEMP, 1), bc.enc_src(bc.RT_CONST, 7),
        # dp4 r3.y, r1, c8
        bc.enc_op(bc.OP_DP4, 3), bc.enc_dst(bc.RT_TEMP, 3, 0x2), bc.enc_src(bc.RT_TEMP, 1), bc.enc_src(bc.RT_CONST, 8),
        # dp2add r3.z, r1, c7, c8.y
        bc.enc_op(bc.OP_DP2ADD, 4), bc.enc_dst(bc.RT_TEMP, 3, 0x4), bc.enc_src(bc.RT_TEMP, 1), bc.enc_src(bc.RT_CONST, 7), bc.enc_src(bc.RT_CONST, 8, (1, 1, 1, 1)),
        # mov r3.w, c7.w
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_TEMP, 3, 0x8), bc.enc_src(bc.RT_CONST, 7, (3, 3, 3, 3)),
        # min r4, r3, c8
        bc.enc_op(bc.OP_MIN, 3), bc.enc_dst(bc.RT_TEMP, 4), bc.enc_src(bc.RT_TEMP, 3), bc.enc_src(bc.RT_CONST, 8),
        # max r4, r4, -c7
        bc.enc_op(bc.OP_MAX, 3), bc.enc_dst(bc.RT_TEMP, 4), bc.enc_src(bc.RT_TEMP, 4), bc.enc_src(bc.RT_CONST, 7, mod=0x1),
        # frc r5, r4
        bc.enc_op(bc.OP_FRC, 2), bc.enc_dst(bc.RT_TEMP, 5), bc.enc_src(bc.RT_TEMP, 4),
        # abs r5, r5_sign
        bc.enc_op(bc.OP_ABS, 2), bc.enc_dst(bc.RT_TEMP, 5), bc.enc_src(bc.RT_TEMP, 5, mod=0x4),
        # rcp r6.x, c8.x
        bc.enc_op(bc.OP_RCP, 2), bc.enc_dst(bc.RT_TEMP, 6, 0x1), bc.enc_src(bc.RT_CONST, 8, (0, 0, 0, 0)),
        # rsq r6.y, c8.x
        bc.enc_op(bc.OP_RSQ, 2), bc.enc_dst(bc.RT_TEMP, 6, 0x2), bc.enc_src(bc.RT_CONST, 8, (0, 0, 0, 0)),
        # log r6.z, c8.x
        bc.enc_op(bc.OP_LOG, 2), bc.enc_dst(bc.RT_TEMP, 6, 0x4), bc.enc_src(bc.RT_CONST, 8, (0, 0, 0, 0)),
        # exp r6.w, c7.x
        bc.enc_op(bc.OP_EXP, 2), bc.enc_dst(bc.RT_TEMP, 6, 0x8), bc.enc_src(bc.RT_CONST, 7, (0, 0, 0, 0)),
        # pow r7, c8, c7
        bc.enc_op(bc.OP_POW, 3), bc.enc_dst(bc.RT_TEMP, 7), bc.enc_src(bc.RT_CONST, 8), bc.enc_src(bc.RT_CONST, 7),
        # nrm r8, r1
        bc.enc_op(bc.OP_NRM, 2), bc.enc_dst(bc.RT_TEMP, 8), bc.enc_src(bc.RT_TEMP, 1),
        # crs r9, r8, c7
        bc.enc_op(bc.OP_CRS, 3), bc.enc_dst(bc.RT_TEMP, 9), bc.enc_src(bc.RT_TEMP, 8), bc.enc_src(bc.RT_CONST, 7),
        # sincos r10.xy, r6.x, c7, c8
        bc.enc_op(bc.OP_SINCOS, 4), bc.enc_dst(bc.RT_TEMP, 10, 0x3), bc.enc_src(bc.RT_TEMP, 6, (0, 0, 0, 0)), bc.enc_src(bc.RT_CONST, 7), bc.enc_src(bc.RT_CONST, 8),
        # add_sat r0, r5, r9
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(bc.RT_TEMP, 0, sat=True), bc.enc_src(bc.RT_TEMP, 5), bc.enc_src(bc.RT_TEMP, 9),
        # mad_sat r0, r0, r6, r7
        bc.enc_op(bc.OP_MAD, 4), bc.enc_dst(bc.RT_TEMP, 0, sat=True), bc.enc_src(bc.RT_TEMP, 0), bc.enc_src(bc.RT_TEMP, 6), bc.enc_src(bc.RT_TEMP, 7),
        # add_sat r0.xy, r0, r10
        bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(bc.RT_TEMP, 0, 0x3, sat=True), bc.enc_src(bc.RT_TEMP, 0), bc.enc_src(bc.RT_TEMP, 10),
        # mov oC0, r0
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_COLOROUT, 0), bc.enc_src(bc.RT_TEMP, 0),
        bc.D3D_END_TOKEN,
    ]

    # Pair 3: Passthrough with zero runtime constants (matching g7_raster shape).
    vs_pass = [
        bc.D3DVS_2_0,
        *bc.enc_dcl_vs(bc.USAGE_POSITION, 0, 0),
        *bc.enc_dcl_vs(bc.USAGE_COLOR, 0, 1),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_RASTOUT, 0), bc.enc_src(bc.RT_INPUT, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_ATTROUT, 0), bc.enc_src(bc.RT_INPUT, 1),
        bc.D3D_END_TOKEN,
    ]
    ps_pass = [
        bc.D3DPS_2_0,
        *bc.enc_dcl_ps(bc.RT_INPUT, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_COLOROUT, 0), bc.enc_src(bc.RT_INPUT, 0),
        bc.D3D_END_TOKEN,
    ]

    # TEXCOORD1 without TEXCOORD0 still selects a four-vec4 input record.
    vs_tex1 = [
        bc.D3DVS_2_0,
        *bc.enc_dcl_vs(bc.USAGE_POSITION, 0, 0),
        *bc.enc_dcl_vs(bc.USAGE_TEXCOORD, 1, 1),
        *vs_pass[-7:],
    ]
    dual = (
        bc.D3DVS_2_0,
        *bc.enc_dcl_vs(bc.USAGE_POSITION, 0, 0),
        *bc.enc_dcl_vs(bc.USAGE_TEXCOORD, 0, 1),
        *bc.enc_dcl_vs(bc.USAGE_TEXCOORD, 1, 2),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_RASTOUT, 0), bc.enc_src(bc.RT_INPUT, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_TEXCRDOUT, 0), bc.enc_src(bc.RT_INPUT, 1),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_TEXCRDOUT, 1), bc.enc_src(bc.RT_INPUT, 2),
        bc.D3D_END_TOKEN,
    )
    return {
        "windows_multi_ps": (dual, _windows_texld()),
        "texcoord1_as_color": (tuple(vs_tex1), tuple(ps_pass)),
        "vs_mvp_ps_alu": (tuple(vs_mvp), tuple(ps_alu)),
        "passthrough_zero_const": (tuple(vs_pass), tuple(ps_pass)),
    }


def _run_negative_suite(pkg, bc, d3dprobe_vs, d3dprobe_ps) -> list[dict]:
    """Verify every failure mode in FAILURE_MODES.md rejects fail-closed."""
    results: list[dict] = []

    def expect_fail(name: str, expected_code: str, fn) -> None:
        try:
            fn()
        except pkg.D3D9ShaderError as exc:
            if exc.code != expected_code:
                raise RuntimeError(
                    f"negative case {name!r} raised {exc.code}, expected {expected_code}: {exc}"
                ) from exc
            results.append({"case": name, "rejected_code": exc.code})
            return
        raise RuntimeError(f"negative case {name!r} unexpectedly passed!")

    # 1. Structural / parsing errors
    expect_fail("empty-bytes", "ERR_TRUNCATED", lambda: pkg.decode_d3d9_tokens(b""))
    expect_fail("unaligned-bytes", "ERR_TRUNCATED", lambda: pkg.decode_d3d9_tokens(b"\x00\x02\xFE\xFF\x01"))
    expect_fail("single-word", "ERR_TRUNCATED", lambda: pkg.decode_d3d9_tokens([bc.D3DVS_2_0]))
    expect_fail("missing-end", "ERR_TRUNCATED", lambda: pkg.decode_d3d9_tokens([bc.D3DVS_2_0, bc.enc_op(bc.OP_NOP, 0)]))
    expect_fail(
        "trailing-after-end",
        "ERR_SYNTAX",
        lambda: pkg.decode_d3d9_tokens([*d3dprobe_vs.words, 0x00000000]),
    )
    expect_fail(
        "comment-length-overflow",
        "ERR_TRUNCATED",
        lambda: pkg.decode_d3d9_tokens([bc.D3DVS_2_0, bc.OP_COMMENT | (99 << 16), bc.D3D_END_TOKEN]),
    )
    expect_fail(
        "instlen-overflow",
        "ERR_TRUNCATED",
        lambda: pkg.decode_d3d9_tokens([bc.D3DVS_2_0, bc.enc_op(bc.OP_MOV, 8), bc.D3D_END_TOKEN]),
    )

    # 2. Unsupported shader models / DXBC
    for label, ver in (
        ("vs_1_1", 0xFFFE0101),
        ("ps_1_4", 0xFFFF0104),
        ("vs_2_x", 0xFFFE0201),
        ("ps_2_x", 0xFFFF0201),
        ("vs_3_0", 0xFFFE0300),
        ("ps_3_0", 0xFFFF0300),
        ("dxbc-magic", 0x43425844),
    ):
        expect_fail(f"unsupported-{label}", "ERR_VERSION", lambda v=ver: pkg.decode_d3d9_tokens([v, bc.D3D_END_TOKEN]))

    # 3. Disallowed instruction flags, addressing, modifiers
    expect_fail(
        "coissue-flag",
        "ERR_MODIFIER",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps(bc.RT_INPUT, 0),
            bc.enc_op(bc.OP_MOV, 2, flags=0x40000000), bc.enc_dst(bc.RT_COLOROUT, 0), bc.enc_src(bc.RT_INPUT, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "predicated-flag",
        "ERR_MODIFIER",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps(bc.RT_INPUT, 0),
            bc.enc_op(bc.OP_MOV, 2, flags=0x10000000), bc.enc_dst(bc.RT_COLOROUT, 0), bc.enc_src(bc.RT_INPUT, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "relative-addressing",
        "ERR_MODIFIER",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DVS_2_0, *bc.enc_dcl_vs(bc.USAGE_POSITION, 0, 0),
            bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(bc.RT_RASTOUT, 0),
            bc.enc_src(bc.RT_INPUT, 0), bc.enc_src(bc.RT_CONST, 0, relative=True),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "legacy-dstshift",
        "ERR_MODIFIER",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps(bc.RT_INPUT, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_TEMP, 0, dstshift=1), bc.enc_src(bc.RT_INPUT, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_COLOROUT, 0), bc.enc_src(bc.RT_TEMP, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "unsupported-srcmod-dz",
        "ERR_MODIFIER",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps(bc.RT_INPUT, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_TEMP, 0), bc.enc_src(bc.RT_INPUT, 0, mod=0x9),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_COLOROUT, 0), bc.enc_src(bc.RT_TEMP, 0),
            bc.D3D_END_TOKEN,
        ]),
    )

    # 4. Disallowed opcodes: texture, texkill, flow control, derivatives, unknown
    expect_fail(
        "sampler-dcl-2d",
        "ERR_UNSUPPORTED_OP",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DPS_2_0,
            bc.enc_op(bc.OP_DCL, 2), bc.PARAM_BIT | 0x10000000, bc.enc_dst(bc.RT_SAMPLER, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "texld-op",
        "ERR_UNSUPPORTED_OP",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps(bc.RT_TEXTURE, 0),
            bc.enc_op(bc.OP_TEX, 3), bc.enc_dst(bc.RT_TEMP, 0), bc.enc_src(bc.RT_TEXTURE, 0), bc.enc_src(bc.RT_SAMPLER, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "texkill-op",
        "ERR_UNSUPPORTED_OP",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps(bc.RT_TEXTURE, 0),
            bc.enc_op(bc.OP_TEXKILL, 1), bc.enc_dst(bc.RT_TEXTURE, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_COLOROUT, 0), bc.enc_src(bc.RT_TEXTURE, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "dynamic-flow-if",
        "ERR_UNSUPPORTED_OP",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DVS_2_0, bc.enc_op(0x0028, 1), bc.enc_src(bc.RT_CONST, 0), bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "derivatives-dsx",
        "ERR_UNSUPPORTED_OP",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps(bc.RT_INPUT, 0),
            bc.enc_op(0x0056, 2), bc.enc_dst(bc.RT_TEMP, 0), bc.enc_src(bc.RT_INPUT, 0),
            bc.D3D_END_TOKEN,
        ]),
    )

    # 5. Register / output / matrix / non-finite / linkage violations
    expect_fail(
        "ps-mrt-oC1",
        "ERR_REGISTER",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps(bc.RT_INPUT, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_COLOROUT, 1), bc.enc_src(bc.RT_INPUT, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "ps-odepth",
        "ERR_REGISTER",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps(bc.RT_INPUT, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_DEPTHOUT, 0), bc.enc_src(bc.RT_INPUT, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "ps-direct-add-oC0",
        "ERR_OUTPUT",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps(bc.RT_INPUT, 0),
            bc.enc_op(bc.OP_ADD, 3), bc.enc_dst(bc.RT_COLOROUT, 0), bc.enc_src(bc.RT_INPUT, 0), bc.enc_src(bc.RT_CONST, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "temp-oob-r12",
        "ERR_REGISTER",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps(bc.RT_INPUT, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_TEMP, 12), bc.enc_src(bc.RT_INPUT, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "matrix-oob-c29",
        "ERR_REGISTER",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DVS_2_0, *bc.enc_dcl_vs(bc.USAGE_POSITION, 0, 0),
            bc.enc_op(bc.OP_M4x4, 3), bc.enc_dst(bc.RT_RASTOUT, 0), bc.enc_src(bc.RT_INPUT, 0), bc.enc_src(bc.RT_CONST, 29),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "vs-missing-opos-w",
        "ERR_OUTPUT",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DVS_2_0, *bc.enc_dcl_vs(bc.USAGE_POSITION, 0, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_RASTOUT, 0, 0x7), bc.enc_src(bc.RT_INPUT, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "def-nonfinite-nan",
        "ERR_NONFINITE",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps(bc.RT_INPUT, 0),
            bc.enc_op(bc.OP_DEF, 5), bc.enc_dst(bc.RT_CONST, 0), 0x7FC00000, 0, 0, 0,
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_COLOROUT, 0), bc.enc_src(bc.RT_INPUT, 0),
            bc.D3D_END_TOKEN,
        ]),
    )
    expect_fail(
        "dcl-after-body",
        "ERR_SYNTAX",
        lambda: pkg.decode_d3d9_tokens([
            bc.D3DPS_2_0, *bc.enc_dcl_ps(bc.RT_INPUT, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_TEMP, 0), bc.enc_src(bc.RT_INPUT, 0),
            *bc.enc_dcl_ps(bc.RT_TEXTURE, 0),
            bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_COLOROUT, 0), bc.enc_src(bc.RT_TEMP, 0),
            bc.D3D_END_TOKEN,
        ]),
    )

    # Cross-stage VS -> PS unlinked varying rejection
    ps_needs_t0 = pkg.decode_d3d9_tokens([
        bc.D3DPS_2_0, *bc.enc_dcl_ps(bc.RT_TEXTURE, 0),
        bc.enc_op(bc.OP_MOV, 2), bc.enc_dst(bc.RT_COLOROUT, 0), bc.enc_src(bc.RT_TEXTURE, 0),
        bc.D3D_END_TOKEN,
    ])
    expect_fail(
        "unlinked-vs-to-ps-t0",
        "ERR_LINKAGE",
        lambda: pkg.translate_d3d9_pair(d3dprobe_vs, ps_needs_t0),
    )

    # Keep d3dprobe_ps referenced cleanly
    assert d3dprobe_ps.stage == "ps"
    return results


def _step_arm64_abi_audit(work: Path) -> dict:
    """Compile g7_agx_shader_abi.c for freestanding ARM64 UEFI and audit codegen."""
    llvm_bin = "/opt/homebrew/opt/llvm/bin"
    clang = _resolve_tool("CLANG", (f"{llvm_bin}/clang", "clang"))
    llvm_nm = _resolve_tool("LLVM_NM", (f"{llvm_bin}/llvm-nm", "llvm-nm"))
    llvm_readobj = _resolve_tool("LLVM_READOBJ", (f"{llvm_bin}/llvm-readobj", "llvm-readobj"))
    llvm_objdump = _resolve_tool("LLVM_OBJDUMP", (f"{llvm_bin}/llvm-objdump", "llvm-objdump"))

    arm_dir = work / "arm64-audit"
    arm_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
    obj = arm_dir / "g7_agx_shader_abi.obj"

    _run_checked([
        clang, *ARM64_CFLAGS,
        "-I", str(AGX_DIR / "include/freestanding"),
        "-I", str(RENDER_DIR),
        "-I", str(HERE),
        "-c", str(HERE / "g7_agx_shader_abi.c"),
        "-o", str(obj),
    ])

    hdr = _run_checked([llvm_readobj, "--file-headers", str(obj)])
    if "IMAGE_FILE_MACHINE_ARM64" not in hdr:
        raise RuntimeError("g7_agx_shader_abi.obj is not IMAGE_FILE_MACHINE_ARM64")

    undefs: set[str] = set()
    for line in _run_checked([llvm_nm, "--no-sort", str(obj)]).splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[0] == "U":
            undefs.add(parts[1])
    for bad in ("_fltused", "__chkstk", "___chkstk_ms"):
        if bad in undefs:
            raise RuntimeError(f"disallowed freestanding reference in ARM64 ABI object: {bad}")
    allowed_libc = {"memcpy", "memset", "memcmp"}
    extra_undefs = sorted(undefs - allowed_libc)
    if extra_undefs:
        raise RuntimeError(f"unexpected unresolved imports in g7_agx_shader_abi.obj: {extra_undefs}")

    dis = _run_checked([llvm_objdump, "-d", str(obj)])
    unaligned_simd = re.compile(r"\bstur\s+q[0-9]+")
    fp_insn = re.compile(r"\b(fadd|fsub|fmul|fdiv|fcmp|fcvt|scvtf|ucvtf|fmov)\b")
    frames: list[dict] = []
    cur_fn: str | None = None
    body: list[str] = []

    def flush() -> None:
        if cur_fn is None:
            return
        joined = "\n".join(body)
        sz = sum(int(v, 0) for v in re.findall(r"\bsub\s+sp,\s*sp,\s*#(0x[0-9a-fA-F]+|[0-9]+)", joined))
        sz += sum(int(v, 0) for v in re.findall(r"\[sp,\s*#-(0x[0-9a-fA-F]+|[0-9]+)\]!", joined))
        frames.append({"function": cur_fn, "bytes": sz})

    for line in dis.splitlines():
        m_fn = re.match(r"^[0-9a-fA-F]+ <([^>]+)>:$", line)
        if m_fn:
            flush()
            cur_fn = m_fn.group(1)
            body = []
            continue
        body.append(line)
        if unaligned_simd.search(line):
            raise RuntimeError(f"unaligned SIMD store in g7_agx_shader_abi.obj:{cur_fn}: {line.strip()}")
        if fp_insn.search(line):
            raise RuntimeError(f"disallowed FP instruction in g7_agx_shader_abi.obj:{cur_fn}: {line.strip()}")
    flush()
    frames.sort(key=lambda x: (-x["bytes"], x["function"]))
    max_frame = frames[0]["bytes"] if frames else 0
    if max_frame > 1024:
        raise RuntimeError(f"g7_agx_shader_abi stack frame too large: {max_frame} B")

    return {
        "machine": "IMAGE_FILE_MACHINE_ARM64",
        "fltused_references": 0,
        "chkstk_references": 0,
        "fp_instructions": 0,
        "strict_align_violations": 0,
        "undef_imports": sorted(undefs),
        "max_stack_frame_bytes": max_frame,
        "top_stack_frames": frames[:6],
    }


def _step_host_mesa_stream_e2e(
    *,
    glass_repo: Path,
    mesa_src: Path,
    mesa_cache: Path,
    disasm_c: Path,
    d3dprobe_vs_bytes: bytes,
    d3dprobe_ps_bytes: bytes,
    compiled_bundles: list[tuple[str, Path, str]],
    work: Path,
) -> dict:
    core = glass_repo / "drivers/AppleAgxWddm/core"
    agx_sub = mesa_src / "src/aurora"
    if not agx_sub.is_dir():
        agx_sub = mesa_src / "src/asahi"
    cc = _resolve_tool("CC", ("cc", "clang"))
    bin_path = work / "e2e_host_harness"
    tokens = ", ".join(hex(word) for word in _windows_texld())
    (work / "windows_multi.h").write_text("static const uint32_t windows_multi[] = {" + tokens + "};\n")

    shared_job_c = AGX_DIR / "src/g7_agx_shared_job.c"
    extra_agx_srcs = [str(shared_job_c)] if shared_job_c.is_file() else []

    cmd = [
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare",
        "-DHAVE_PTHREAD", "-DHAVE_STRUCT_TIMESPEC", "-DMESA_DEBUG=0",
        "-DG7R_HOST_TEST_RESET=1", "-I", str(work),
        "-I", str(AGX_DIR / "include"),
        "-I", str(RENDER_DIR),
        "-I", str(HERE),
        "-I", str(core),
        "-I", str(mesa_src / "src"),
        "-I", str(mesa_src / "include"),
        "-I", str(agx_sub / "drm-shim"),
        "-I", str(agx_sub / "isa"),
        "-I", str(agx_sub / "lib"),
        "-I", str(agx_sub / "genxml"),
        "-I", str(mesa_cache / "agx-gen"),
        "-I", str(mesa_cache / "agx-gen" / agx_sub.name / "genxml"),
        str(HERE / "e2e_host_harness.c"),
        str(HERE / "g7_agx_shader_abi.c"),
        str(RENDER_DIR / "g7_depth.c"),
        str(RENDER_DIR / "g7_render_encode.c"),
        str(RENDER_DIR / "g7_render_submit.c"),
        str(AGX_DIR / "src/g7_agx_g15c_compat.c"),
        *extra_agx_srcs,
        *(str(core / name) for name in UPSTREAM_CORE_SOURCES),
        str(agx_sub / "drm-shim/asahi_agx3b_stream_validator.c"),
        str(agx_sub / "drm-shim/asahi_g15s_stream_gate.c"),
        str(disasm_c),
        str(mesa_cache / "libg7_aurora_agx.a"),
        "-lm",
        "-o", str(bin_path),
    ]
    _run_checked(cmd)

    vs_bin = work / "d3dprobe_vs.bin"
    ps_bin = work / "d3dprobe_ps.bin"
    vs_bin.write_bytes(d3dprobe_vs_bytes)
    ps_bin.write_bytes(d3dprobe_ps_bytes)

    run_args = [str(bin_path), str(vs_bin), str(ps_bin)]
    for label, g7sb_path, sha_hex in compiled_bundles:
        run_args.extend([label, str(g7sb_path), sha_hex])

    rep = json.loads(_run_checked(run_args))
    if rep.get("status") != "ok" or rep.get("executed_on_device") is not False:
        raise RuntimeError(f"unexpected host harness output: {rep}")
    return rep


def run_e2e(
    *,
    glass_repo: Path,
    mesa_src: Path,
    mesa_cache: Path,
    out_dir: Path,
    force: bool = False,
) -> dict:
    pkg = _load_pkg()
    import agx_shaders_pkg.d3d9_bc as bc  # type: ignore[import-not-found]
    import agx_shaders_pkg.compiler as comp_mod  # type: ignore[import-not-found]

    glass_repo = glass_repo.resolve()
    mesa_src = mesa_src.resolve()
    forbidden = [GLASS7_ROOT, mesa_src, glass_repo]
    out_dir = comp_mod._reject_repo_or_symlink(out_dir, forbidden, "E2E output dir")
    mesa_cache = comp_mod._reject_repo_or_symlink(mesa_cache, forbidden, "Mesa cache")

    if out_dir.exists():
        if not force:
            raise RuntimeError(f"output directory exists (pass --force): {out_dir}")
        shutil.rmtree(out_dir)
    out_dir.mkdir(mode=0o700, parents=True)

    # 1. Ingest REAL D3D9 SM 2.0 VS + PS token streams from tools/d3dprobe/g7d3d_abi.h.
    d3dprobe_vs, d3dprobe_ps, d3dprobe_hdr_sha = pkg.load_d3dprobe_shaders(D3DPROBE_ABI_H)

    # Cross-check exact tools/d3dprobe math via independent SM 2.0 evaluator!
    vs_eval = pkg.evaluate_d3d9_program(
        d3dprobe_vs,
        inputs={"POSITION0": (-1.0, 1.0, 0.0, 1.0), "COLOR0": (0.125, 0.25, 0.50, 1.0)},
        consts={0: (0.5, 0.5, 1.0, 1.0)},
    )
    if vs_eval["oPos"] != (-0.5, 0.5, 0.0, 1.0):
        raise RuntimeError("d3dprobe vertex scale was lost")
    ps_eval = pkg.evaluate_d3d9_program(
        d3dprobe_ps,
        inputs={"COLOR0": vs_eval["oD0"]},
        consts={0: (0.75, 0.25, 0.0, 0.0)},
    )
    oc0 = ps_eval["oC0"]
    got_rgb = tuple(int(c * 255.0 + 0.5) for c in oc0[:3])
    if got_rgb != (0xDF, 0x80, 0x80):
        raise RuntimeError(f"d3dprobe reference math mismatch: got {got_rgb}, expected (0xDF, 0x80, 0x80)")

    # 2. Dynamic compilation + determinism + cache lifecycle on d3dprobe + extended corpus.
    cache_a = out_dir / "shader-cache-a"
    cache_b = out_dir / "shader-cache-b"
    compiler_a = pkg.G15CShaderCompiler(
        mesa_src=mesa_src, mesa_cache=mesa_cache, shader_cache=cache_a
    )
    compiler_b = pkg.G15CShaderCompiler(
        mesa_src=mesa_src, mesa_cache=mesa_cache, shader_cache=cache_b
    )
    _, disasm_c = compiler_a.ensure_native_compiler()

    # Compile #1: cache miss
    d3d_a1 = compiler_a.compile_pair(d3dprobe_vs, d3dprobe_ps, options=pkg.CompileOptions(y_flip=True))
    if d3d_a1.cache_hit:
        raise RuntimeError("expected cache miss on fresh shader-cache-a")

    # Compile #2: cache hit (same key)
    d3d_a2 = compiler_a.compile_pair(d3dprobe_vs, d3dprobe_ps, options=pkg.CompileOptions(y_flip=True))
    if not d3d_a2.cache_hit or d3d_a2.cache_key != d3d_a1.cache_key:
        raise RuntimeError("expected cache hit on repeat compile_pair")

    # Compile #3: different option (y_flip=False) -> cache miss & distinct key
    d3d_noflip = compiler_a.compile_pair(d3dprobe_vs, d3dprobe_ps, options=pkg.CompileOptions(y_flip=False))
    if d3d_noflip.cache_hit or d3d_noflip.cache_key == d3d_a1.cache_key:
        raise RuntimeError("y_flip option failed to partition cache key")

    # Compile #4: independent fresh cache B -> bit-identical determinism check!
    d3d_b1 = compiler_b.compile_pair(d3dprobe_vs, d3dprobe_ps, options=pkg.CompileOptions(y_flip=True))
    if d3d_b1.cache_hit or d3d_b1.cache_key != d3d_a1.cache_key:
        raise RuntimeError("independent cache B key mismatch")
    if d3d_b1.receipt["outputs"] != d3d_a1.receipt["outputs"]:
        raise RuntimeError("non-deterministic G15C AGX3B compilation outputs across fresh caches!")

    # Tamper test on cache B: corrupt 1 byte of cached usc_code.bin -> lookup MUST reject!
    tamper_target = d3d_b1.artifact_path("usc_code.bin")
    raw_uc = bytearray(tamper_target.read_bytes())
    raw_uc[0] ^= 0xFF
    tamper_target.write_bytes(bytes(raw_uc))
    tamper_rejected = False
    try:
        compiler_b.cache.lookup(d3d_b1.cache_key, expected_mesa_commit=compiler_b.mesa_commit)
    except RuntimeError:
        tamper_rejected = True
    if not tamper_rejected:
        raise RuntimeError("tampered shader cache entry was not rejected fail-closed!")

    # Export verified d3dprobe bundle into private out_dir/exports/d3dprobe_sm20
    exports_root = out_dir / "exports"
    d3d_export = d3d_a1.export_to(exports_root / "d3dprobe_sm20", force=True)

    # 3. Compile extended SM 2.0 VS+PS corpus!
    extended_pairs = _build_extended_shader_pairs(bc)
    compiled_summary: dict[str, dict] = {
        "d3dprobe_sm20": {
            "cache_key": d3d_a1.cache_key,
            "d3d9": d3d_a1.receipt["d3d9"],
            "vs": d3d_a1.receipt["shaders"]["vs"],
            "fs": d3d_a1.receipt["shaders"]["fs"],
            "g7sb_sha256": d3d_a1.receipt["outputs"]["program.g7sb"],
            "bundle_h_sha256": d3d_a1.receipt["outputs"]["g7_render_bundle.h"],
            "vs_nir_sha256": d3d_a1.receipt["outputs"]["vs.nir"],
            "fs_nir_sha256": d3d_a1.receipt["outputs"]["fs.nir"],
            "vs_agx3b_asm_sha256": d3d_a1.receipt["outputs"]["vs.agx3b.asm"],
            "fs_agx3b_asm_sha256": d3d_a1.receipt["outputs"]["fs.agx3b.asm"],
        }
    }
    host_bundle_list: list[tuple[str, Path, str]] = [
        ("d3dprobe_sm20", d3d_export / "program.g7sb", d3d_a1.receipt["outputs"]["program.g7sb"])
    ]

    for name, (vs_w, ps_w) in extended_pairs.items():
        textured = name == "windows_multi_ps"
        if textured:
            try:
                compiler_a.compile_pair(vs_w, ps_w)
            except bc.D3D9ShaderError as err:
                if err.code != "ERR_SAMPLER_STATE":
                    raise
            else:
                raise RuntimeError("texture profile enabled implicitly")
            ps = bc.decode_d3d9_tokens(ps_w)
            images = {0: (2, 1, (0xff102040, 0xff104010)), 1: (2, 1, (0xff404010, 0xff202040))}
            for x in range(128):
                u = (x + 0.5) / 128.0
                color = bc.evaluate_d3d9_program(
                    ps, inputs={"TEXCOORD0": (u, .5, 0, 1), "TEXCOORD1": (1-u, .5, 0, 1)},
                    images=images)["oC0"]
                rgb = sum(round(color[i] * 255) << (16 - 8 * i) for i in range(3))
                if rgb != (0x304080 if x < 64 else 0x508020):
                    raise RuntimeError("unexpected Win7 texture result")
        c_prog = compiler_a.compile_pair(vs_w, ps_w, options=pkg.CompileOptions(point_clamp=textured))
        exp = c_prog.export_to(exports_root / name, force=True)
        compiled_summary[name] = {
            "cache_key": c_prog.cache_key,
            "d3d9": c_prog.receipt["d3d9"],
            "vs": c_prog.receipt["shaders"]["vs"],
            "fs": c_prog.receipt["shaders"]["fs"],
            "g7sb_sha256": c_prog.receipt["outputs"]["program.g7sb"],
            "bundle_h_sha256": c_prog.receipt["outputs"]["g7_render_bundle.h"],
            "vs_nir_sha256": c_prog.receipt["outputs"]["vs.nir"],
            "fs_nir_sha256": c_prog.receipt["outputs"]["fs.nir"],
            "vs_agx3b_asm_sha256": c_prog.receipt["outputs"]["vs.agx3b.asm"],
            "fs_agx3b_asm_sha256": c_prog.receipt["outputs"]["fs.agx3b.asm"],
        }
        host_bundle_list.append(
            (name, exp / "program.g7sb", c_prog.receipt["outputs"]["program.g7sb"])
        )

    # 4. Run Python fail-closed negative rejection suite.
    negative_results = _run_negative_suite(pkg, bc, d3dprobe_vs, d3dprobe_ps)

    # 5. Freestanding ARM64 UEFI COFF audit of g7_agx_shader_abi.c.
    arm64_audit = _step_arm64_abi_audit(out_dir / "work")

    # 6. Host behavioral + 42/42 UAT + agxw_g15_job + ALL 5 Mesa AGX3B validators E2E!
    host_e2e = _step_host_mesa_stream_e2e(
        glass_repo=glass_repo,
        mesa_src=mesa_src,
        mesa_cache=mesa_cache,
        disasm_c=disasm_c,
        d3dprobe_vs_bytes=d3dprobe_vs.to_bytes(),
        d3dprobe_ps_bytes=d3dprobe_ps.to_bytes(),
        compiled_bundles=host_bundle_list,
        work=out_dir / "work",
    )

    receipt = {
        "schema": "glass7.agx.d3d9-shader-e2e.v1",
        "status": "ok",
        "executed_on_device": False,
        "chip": "G15C",
        "isa_encoding": "AGX3B",
        "host_os": platform.system(),
        "host_arch": platform.machine(),
        "mesa_commit": compiler_a.mesa_commit,
        "glass7_commit": compiler_a.glass7_commit,
        "translator_sha256": compiler_a.translator_sha,
        "d3dprobe_ingestion": {
            "header_sha256": d3dprobe_hdr_sha,
            "vs_words": len(d3dprobe_vs.words),
            "vs_sha256": d3dprobe_vs.sha256_hex,
            "ps_words": len(d3dprobe_ps.words),
            "ps_sha256": d3dprobe_ps.sha256_hex,
            "reference_eval_rgb": list(got_rgb),
            "matches_g7d3d_expected_rgb": got_rgb == (0xDF, 0x80, 0x80),
        },
        "cache_verification": {
            "initial_compile_hit": d3d_a1.cache_hit,
            "repeat_compile_hit": d3d_a2.cache_hit,
            "option_partition_miss": not d3d_noflip.cache_hit,
            "deterministic_cross_cache": True,
            "tampered_cache_rejected": tamper_rejected,
            "cache_entries_after_suite": compiler_a.cache.stats()["entry_count"],
        },
        "compiled_programs": compiled_summary,
        "negative_rejection_suite": {
            "count": len(negative_results),
            "cases": negative_results,
        },
        "arm64_abi_audit": arm64_audit,
        "host_mesa_stream_e2e": host_e2e,
        "qualification_boundary": (
            "Offline D3D9 SM 2.0 ingestion from tools/d3dprobe, GLSL->SPIR-V->Mesa NIR "
            "lowering, G15C AGX3B machine-code compilation and AGX3b.xml disassembly, "
            "deterministic cache + tamper rejection, freestanding ARM64 COFF audit, and "
            "host 42/42 UAT + agxw_g15_job + all 5 Mesa AGX3B stream validators passed. "
            "Not executed on live J516c silicon or inside a Windows guest."
        ),
    }
    (out_dir / "e2e_receipt.json").write_text(
        json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    return receipt


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--glass", required=True, type=Path, help="Public AuroraSilicon repo root (read-only)")
    ap.add_argument("--mesa-src", required=True, type=Path, help="Pinned local Aurora Mesa repo root (read-only)")
    ap.add_argument("--mesa-cache", required=True, type=Path, help="Private Mesa cache dir outside all repos")
    ap.add_argument("--out", required=True, type=Path, help="Private E2E output dir outside all repos")
    ap.add_argument("--force", action="store_true")
    args = ap.parse_args(argv)
    os.umask(0o077)
    rep = run_e2e(
        glass_repo=args.glass,
        mesa_src=args.mesa_src,
        mesa_cache=args.mesa_cache,
        out_dir=args.out,
        force=args.force,
    )
    d3d = rep["compiled_programs"]["d3dprobe_sm20"]
    print(
        f"OK G15C AGX3B D3D9 shader E2E (executed_on_device=False): "
        f"d3dprobe VS={d3d['vs']['main_bytes']}B/{d3d['vs']['agx3b_instrs']}insns "
        f"FS={d3d['fs']['main_bytes']}B/{d3d['fs']['agx3b_instrs']}insns, "
        f"programs={len(rep['compiled_programs'])}, "
        f"neg_py={rep['negative_rejection_suite']['count']}, "
        f"neg_c={rep['host_mesa_stream_e2e']['c_negative_checks_passed']}, "
        f"mesa_validated_bundles={len(rep['host_mesa_stream_e2e']['bundles'])}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
