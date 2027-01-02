#!/usr/bin/env python3
"""
Reproducible G73D Render3D v2 AGX3B Shader Bundle Generator (G15C / AGX3B / HAL200).

Compiles all bare-metal Glass7 Render3D v2 build-time shaders through Aurora Mesa
(AGX_CHIP_G15C, AGX_ISA_ENCODING_AGX3B), verifies every single instruction via
Mesa's agx3b_disassemble_instr() with 0 decode errors and 0 forbidden 0x100000000
zero-page loads, extracts exact D3D9 bytecode SHA-256 keys directly from
tools/d3dprobe/g7d3d_abi.h and drivers/graphics/wddm/g73d_bench.c, and generates
freestanding pure-integer firmware/agx/render/g7_render3d_shaders.h.

Generates:
  1. g7_r3d_sh_bg_clear          (AGX3_G17P_RT0_BG_CLEAR, G7_3D_DATA_CLEAR_COLOR_OFF -> lstcol)
  2. g7_r3d_sh_bg_load           (AGX3_G17P_RT0_BG_RELOAD, txf via ptr pair at G7_3D_DATA_VA+0xB0/+0xB8 -> lstcol)
  3. g7_r3d_sh_eot_store         (AGX3_G17P_RT0_EOT_STORE, PBE store via G7_3D_DATA_PBE_OFF)
  4. g7_r3d_sh_partial_clear_vs  (3-vertex fullscreen tri for G7_3D_CLEAR_USE_RECT)
  5. g7_r3d_sh_partial_clear_fs  (fullscreen clear fragment shader -> lstcol)
  6. g7_r3d_sh_ffp_vs / ffp_ps   (Universal FFP textured+diffuse pair: patchable IOTO LDIMM64,
                                  canonical vdecl_mask, RHW & WVP w/ D3D9 oPos.y = -oPos.y,
                                  unconditional Stage-0 texture * diffuse + full inline epilogue)
  7. g7_r3d_sh_ffp_col_{vs,ps}   (Specialized untextured FFP pair: 1 varying out_color,
                                  uvs_size=8, cf=2, vit=12B, cprog=stop, zero branches before f46=1)
  8. g7_r3d_sh_ffp_tex_{vs,ps}   (Specialized textured non-diffuse FFP pair: 1 varying out_tex0,
                                  uvs_size=8, cf=2, vit=12B, cprog=sampled, unconditional smp)
  9. g7_r3d_pinned_shaders[]     (10 attested SM 2.0 / SM 3.0 shaders keyed by exact bytecode SHA-256:
                                  g7d3d_vs20, g7d3d_ps20, g_vs20_cube, g_vs20_col, g_ps20_tint,
                                  g_vs20_tex, g_ps20_multitex, g_ps20_cubemap, g_vs30_dyn, g_ps30_dyn)
  10. g7_r3d_linked_pairs[]      (10 Mesa-linked VS+PS varying/VIT/VDM-state-word records)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

GLASS7_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_MESA_SRC = GLASS7_ROOT.parent / "mesa"
DEFAULT_MESA_CACHE = Path(tempfile.gettempdir()) / "g7_r3d_mesa_cache"
DEFAULT_WORK_DIR = Path(tempfile.gettempdir()) / "g7_r3d_bundle_work"
DEFAULT_OUT_H = GLASS7_ROOT / "firmware" / "agx" / "render" / "g7_render3d_shaders.h"

# G73D VM_present shared VA layout (mirrors firmware/agx/render/g7_render3d.h)
G7_3D_DATA_VA = 0x4400000000
G7_3D_USC_CODE_VA = 0x10000400000
G7_3D_IOTO_VA = 0x10000800000


# =============================================================================
# Shared GLSL 450 Building Blocks
# =============================================================================

GLSL_VS_HEADER = """#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_ARB_gpu_shader_int64 : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer U32Buf {
    uint w[];
};
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer F32Buf {
    float f[];
};
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Vec4Buf {
    vec4 v[];
};

/* Matches G7_3D_GPU_DRAW_UNIFORMS (64 B at draw_data_va + 0x00, u0..u31). */
layout(push_constant, std430) uniform DrawUniforms {
    uint64_t vb_va;            /* +0x00 */
    uint64_t ib_va;            /* +0x08 */
    uint64_t tex_table_va;     /* +0x10 */
    uint64_t smp_table_va;     /* +0x18 */
    uint64_t vs_const_va;      /* +0x20 */
    uint64_t ps_const_va;      /* +0x28 */
    uint     vertex_stride;    /* +0x30 */
    uint     vertex_decl_mask; /* +0x34 */
    uint     blend_pack;       /* +0x38 */
    uint     blend_factor;     /* +0x3C */
} u;

vec4 unpack_d3dcolor(uint c) {
    return vec4(
        float((c >> 16u) & 0xFFu),
        float((c >>  8u) & 0xFFu),
        float( c         & 0xFFu),
        float((c >> 24u) & 0xFFu)
    ) * (1.0 / 255.0);
}

vec4 load_f4(uint64_t base_va, uint byte_off) {
    F32Buf b = F32Buf(base_va + uint64_t(byte_off));
    return vec4(b.f[0], b.f[1], b.f[2], b.f[3]);
}

vec3 load_f3(uint64_t base_va, uint byte_off) {
    F32Buf b = F32Buf(base_va + uint64_t(byte_off));
    return vec3(b.f[0], b.f[1], b.f[2]);
}

vec2 load_f2(uint64_t base_va, uint byte_off) {
    F32Buf b = F32Buf(base_va + uint64_t(byte_off));
    return vec2(b.f[0], b.f[1]);
}

uint load_u1(uint64_t base_va, uint byte_off) {
    U32Buf b = U32Buf(base_va + uint64_t(byte_off));
    return b.w[0];
}

/* Exact canonical layout decoder matching umd_render3d.inc:1185-1240. */
void decode_vdecl(uint mask, uint stride,
                  out uint exp_pos, out uint exp_norm,
                  out uint exp_diff, out uint exp_spec, out uint exp_tex,
                  out uint norm_off, out uint diff_off,
                  out uint spec_off, out uint tex0_off) {
    bool has_rhw  = (mask & 0x02u) != 0u;
    bool has_pos  = (!has_rhw && (mask & 0x01u) != 0u);
    bool has_norm = (mask & 0x04u) != 0u;
    bool has_diff = (mask & 0x08u) != 0u;
    bool has_spec = (mask & 0x10u) != 0u;
    uint n_tex    = uint(bitCount((mask >> 5u) & 0xFFu));

    exp_pos  = has_rhw ? 16u : (has_pos ? 12u : 0u);
    exp_norm = has_norm ? 12u : 0u;
    exp_diff = has_diff ? 4u : 0u;
    exp_spec = has_spec ? 4u : 0u;
    exp_tex  = 8u;

    uint base = exp_pos + exp_norm + exp_diff + exp_spec + n_tex * 8u;
    if (stride > base) {
        uint extra = stride - base;
        if (has_diff && extra == 12u) {
            exp_diff = 16u;
        } else if (has_pos && has_diff && extra == 16u) {
            exp_pos = 16u;
            exp_diff = 16u;
        } else if (n_tex > 0u && extra == n_tex * 4u) {
            exp_tex = 12u;
        } else if (n_tex > 0u && extra == n_tex * 8u) {
            exp_tex = 16u;
        } else if (has_pos && extra == 4u) {
            exp_pos = 16u;
        } else if (has_diff && n_tex > 0u && extra == 12u + n_tex * 8u) {
            exp_diff = 16u;
            exp_tex = 16u;
        } else if (has_pos && has_norm && has_diff && extra == 20u) {
            /* BENCH_CUBE_VERT: FLOAT4 pos + FLOAT4 norm + FLOAT4 color = 48 B */
            exp_pos = 16u;
            exp_norm = 16u;
            exp_diff = 16u;
        } else if (has_pos && n_tex > 0u && extra == 4u + n_tex * 8u) {
            /* BENCH_TEX_VERT: FLOAT4 pos + FLOAT4 tex0 = 32 B */
            exp_pos = 16u;
            exp_tex = 16u;
        }
    }

    norm_off = exp_pos;
    diff_off = norm_off + exp_norm;
    spec_off = diff_off + exp_diff;
    tex0_off = spec_off + exp_spec;
}
"""

# Shared FS header + inline alpha-test (movmsk) + tilebuffer fetch (lldcol) +
# programmable 15-factor D3D9 blend + color write mask + XRGB/sRGB epilogue!
GLSL_FS_EPILOGUE_HEADER = """#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_ARB_gpu_shader_int64 : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer U32Buf {
    uint w[];
};
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Vec4Buf {
    vec4 v[];
};

/* Matches G7_3D_DRAW_RES_PAIR_OFF (64 B at draw_data_va + 0x40, u0..u31).
 * u0..u3 = tex_table_va (= draw_data_va + 0x100) and u4..u7 = smp_table_va
 * sit directly in HAL200 native texture/sampler preamble registers! */
layout(push_constant, std430) uniform FsResPair {
    uint64_t tex_table_va;       /* +0x00 (u0..u3) */
    uint64_t smp_table_va;       /* +0x08 (u4..u7) */
    uint64_t vb_va;              /* +0x10 (u8..u11) */
    uint64_t vs_const_va;        /* +0x18 (u12..u15) */
    uint64_t ps_const_va;        /* +0x20 (u16..u19) */
    uint     tex_mask;           /* +0x28 (u20..u21) */
    uint     vs_const_count;     /* +0x2C (u22..u23) */
    uint     ps_const_count;     /* +0x30 (u24..u25) */
    uint     pad0;               /* +0x34 (u26..u27) */
    uint     pad1;               /* +0x38 (u28..u29) */
    uint     pad2;               /* +0x3C (u30..u31) */
} fs_u;

/* Subpass input 0 lowers in our Mesa NIR pass to fb_fetch_output -> native lldcol! */
layout(input_attachment_index = 0, set = 0, binding = 9) uniform subpassInput fb_dst;

layout(location = 0) out vec4 out_rt0;

vec4 eval_blend_factor(uint f, vec4 src, vec4 dst, vec4 bf) {
    if (f == 0u)  return vec4(0.0);
    if (f == 1u)  return vec4(1.0);
    if (f == 2u)  return src;
    if (f == 3u)  return vec4(1.0) - src;
    if (f == 4u)  return vec4(src.a);
    if (f == 5u)  return vec4(1.0 - src.a);
    if (f == 6u)  return vec4(dst.a);
    if (f == 7u)  return vec4(1.0 - dst.a);
    if (f == 8u)  return dst;
    if (f == 9u)  return vec4(1.0) - dst;
    if (f == 10u) {
        float m = min(src.a, 1.0 - dst.a);
        return vec4(m, m, m, 1.0);
    }
    if (f == 11u) return bf;
    if (f == 12u) return vec4(1.0) - bf;
    if (f == 13u) return vec4(src.a);         /* BOTHSRCALPHA */
    if (f == 14u) return vec4(1.0 - src.a);   /* BOTHINVSRCALPHA */
    return vec4(1.0);
}

float linear_to_srgb_ch(float c) {
    float x = clamp(c, 0.0, 1.0);
    return (x <= 0.0031308) ? (x * 12.92) : (1.055 * pow(x, 1.0 / 2.4) - 0.055);
}

void g7_r3d_fs_epilogue(vec4 src_in) {
    /* Derive G7_3D_GPU_DRAW_UNIFORMS VA from tex_table_va (= slot_va + 0x100). */
    uint64_t draw_unif_va = fs_u.tex_table_va - uint64_t(0x100u);
    U32Buf hdr = U32Buf(draw_unif_va + uint64_t(0x38u));
    uint blend_pack   = hdr.w[0];
    uint blend_factor = hdr.w[1];

    /* 1. Inline D3D9 alpha-test (lowers to native AGX3B movmsk via discard). */
    uint at_en = (blend_pack >> 16u) & 1u;
    if (at_en != 0u) {
        uint at_func = (blend_pack >> 17u) & 7u;
        uint at_ref  = (blend_pack >> 20u) & 0xFFu;
        uint a_u8    = uint(clamp(src_in.a, 0.0, 1.0) * 255.0 + 0.5);
        bool pass = true;
        if      (at_func == 0u) pass = false;
        else if (at_func == 1u) pass = (a_u8 <  at_ref);
        else if (at_func == 2u) pass = (a_u8 == at_ref);
        else if (at_func == 3u) pass = (a_u8 <= at_ref);
        else if (at_func == 4u) pass = (a_u8 >  at_ref);
        else if (at_func == 5u) pass = (a_u8 != at_ref);
        else if (at_func == 6u) pass = (a_u8 >= at_ref);
        if (!pass) discard;
    }

    vec4 src = clamp(src_in, 0.0, 1.0);

    /* Optional sRGB encode (blend_pack bit 29). */
    if (((blend_pack >> 29u) & 1u) != 0u) {
        src.r = linear_to_srgb_ch(src.r);
        src.g = linear_to_srgb_ch(src.g);
        src.b = linear_to_srgb_ch(src.b);
    }

    /* 2. Tilebuffer destination fetch (lowers to native AGX3B lldcol + normflt). */
    vec4 dst = subpassLoad(fb_dst);

    /* 3. Inline 15-factor / 5-op programmable D3D9 alpha blend. */
    uint blend_en = blend_pack & 1u;
    vec4 res = src;
    if (blend_en != 0u) {
        uint b_src = (blend_pack >> 1u) & 0xFu;
        uint b_dst = (blend_pack >> 5u) & 0xFu;
        uint b_op  = (blend_pack >> 9u) & 0x7u;
        vec4 bf = vec4(
            float((blend_factor >> 16u) & 0xFFu),
            float((blend_factor >>  8u) & 0xFFu),
            float( blend_factor         & 0xFFu),
            float((blend_factor >> 24u) & 0xFFu)
        ) * (1.0 / 255.0);

        vec4 sf = eval_blend_factor(b_src, src, dst, bf);
        vec4 df = (b_src == 13u) ? vec4(1.0 - src.a)
                : (b_src == 14u) ? vec4(src.a)
                : eval_blend_factor(b_dst, src, dst, bf);

        vec4 bres;
        if      (b_op == 0u) bres = src * sf + dst * df;
        else if (b_op == 1u) bres = src * sf - dst * df;
        else if (b_op == 2u) bres = dst * df - src * sf;
        else if (b_op == 3u) bres = min(src, dst);
        else                 bres = max(src, dst);
        res = clamp(bres, 0.0, 1.0);
    }

    /* Optional XRGB alpha = 1.0 enforcement (blend_pack bit 28). */
    if (((blend_pack >> 28u) & 1u) != 0u) {
        res.a = 1.0;
    }

    /* 4. Per-channel color write mask (blend_pack bits [15:12]: R=1, G=2, B=4, A=8). */
    uint cwm = (blend_pack >> 12u) & 0xFu;
    out_rt0 = vec4(
        ((cwm & 1u) != 0u) ? res.r : dst.r,
        ((cwm & 2u) != 0u) ? res.g : dst.g,
        ((cwm & 4u) != 0u) ? res.b : dst.b,
        ((cwm & 8u) != 0u) ? res.a : dst.a
    );
}
"""


# =============================================================================
# Individual Shader GLSL Sources
# =============================================================================

SHADERS_GLSL: dict[str, tuple[str, str]] = {
    # 4a. Partial-rect clear VS: 3-vertex fullscreen triangle (no VB needed).
    #     Reads clear color from vs_const_va[0] and clear depth from vs_const_va[1].x.
    "partial_clear_vs": (
        "vert",
        GLSL_VS_HEADER + """
layout(location = 0) out vec4 out_color;

void main() {
    uint vid = uint(gl_VertexIndex);
    float x = (vid == 1u) ? 3.0 : -1.0;
    float y = (vid == 2u) ? 3.0 : -1.0;
    Vec4Buf cb = Vec4Buf(u.vs_const_va);
    vec4 clear_col = cb.v[0];
    float clear_z  = cb.v[1].x;
    gl_Position = vec4(x, y, clear_z, 1.0);
    out_color = clear_col;
}
""",
    ),

    # 4b. Partial-rect clear FS: writes interpolated clear RGBA directly to RT0.
    "partial_clear_fs": (
        "frag",
        """#version 450
layout(location = 0) in vec4 in_color;
layout(location = 0) out vec4 out_rt0;
void main() {
    out_rt0 = in_color;
}
""",
    ),

    # 5. Universal Parameterized FFP VS
    "ffp_vs": (
        "vert",
        GLSL_VS_HEADER + """
layout(location = 0) out vec4 out_color;
layout(location = 1) out vec4 out_tex0;

void main() {
    uint mask   = u.vertex_decl_mask;
    uint stride = max(u.vertex_stride, 12u);
    uint exp_pos, exp_norm, exp_diff, exp_spec, exp_tex;
    uint norm_off, diff_off, spec_off, tex0_off;
    decode_vdecl(mask, stride,
                 exp_pos, exp_norm, exp_diff, exp_spec, exp_tex,
                 norm_off, diff_off, spec_off, tex0_off);

    uint64_t vbase = u.vb_va + uint64_t(uint(gl_VertexIndex)) * uint64_t(stride);
    bool has_rhw  = (mask & 0x02u) != 0u;
    bool has_diff = (mask & 0x08u) != 0u;
    bool has_tex0 = (mask & 0x20u) != 0u;

    vec4 clip;
    if (has_rhw) {
        vec4 p = load_f4(vbase, 0u);
        /* Pass dimensions stored at G7_3D_DATA_VA + G7_3D_DATA_PASS_UNIF_OFF (+0xC0). */
        U32Buf pass_meta = U32Buf(uint64_t(0x44000000C0ul));
        float rt_w = float(max(pass_meta.w[0], 1u));
        float rt_h = float(max(pass_meta.w[1], 1u));
        float nx = ((p.x + 0.5) / rt_w) * 2.0 - 1.0;
        float ny = ((p.y + 0.5) / rt_h) * 2.0 - 1.0;
        float inv_w = (p.w > 0.0) ? (1.0 / p.w) : 1.0;
        clip = vec4(nx * inv_w, ny * inv_w, p.z * inv_w, inv_w);
    } else {
        vec4 pos;
        if (exp_pos >= 16u) {
            pos = load_f4(vbase, 0u);
        } else {
            pos = vec4(load_f3(vbase, 0u), 1.0);
        }
        /* D3D9 FFP row-vector v * WVP (c0..c3 rows uploaded by umd_render3d.inc). */
        Vec4Buf cb = Vec4Buf(u.vs_const_va);
        vec4 c0 = cb.v[0];
        vec4 c1 = cb.v[1];
        vec4 c2 = cb.v[2];
        vec4 c3 = cb.v[3];
        vec4 t = pos.x * c0 + pos.y * c1 + pos.z * c2 + pos.w * c3;
        /* D3D9 clip-space +Y up -> AGX viewport +Y down flip. */
        clip = vec4(t.x, -t.y, t.z, t.w);
    }
    gl_Position = clip;

    if (has_diff) {
        if (exp_diff >= 16u) {
            out_color = load_f4(vbase, min(diff_off, stride - 16u));
        } else {
            out_color = unpack_d3dcolor(load_u1(vbase, min(diff_off, stride - 4u)));
        }
    } else {
        out_color = vec4(1.0, 1.0, 1.0, 1.0);
    }

    if (has_tex0) {
        if (exp_tex >= 16u) {
            out_tex0 = load_f4(vbase, min(tex0_off, stride - 16u));
        } else if (exp_tex >= 12u) {
            out_tex0 = vec4(load_f3(vbase, min(tex0_off, stride - 12u)), 1.0);
        } else {
            out_tex0 = vec4(load_f2(vbase, min(tex0_off, stride - 8u)), 0.0, 1.0);
        }
    } else {
        out_tex0 = vec4(0.0, 0.0, 0.0, 1.0);
    }
}
""",
    ),

    # 6. Universal Parameterized FFP PS (Stage-0 textured + diffuse modulate, unconditional
    #    interpolation + f46=1 + smp in block 0 so no varying divide sits inside a branch!)
    "ffp_ps": (
        "frag",
        GLSL_FS_EPILOGUE_HEADER + """
layout(set = 0, binding = 0) uniform sampler2D u_tex0;
layout(location = 0) in vec4 in_color;
layout(location = 1) in vec4 in_tex0;

void main() {
    vec4 t0 = texture(u_tex0, in_tex0.xy);
    g7_r3d_fs_epilogue(t0 * in_color);
}
""",
    ),

    # 6b. Specialized untextured FFP VS (1 varying out_color -> uvs_size=8, cf=2, vit=12B, stg=16)
    "ffp_col_vs": (
        "vert",
        GLSL_VS_HEADER + """
layout(location = 0) out vec4 out_color;

void main() {
    uint mask   = u.vertex_decl_mask;
    uint stride = max(u.vertex_stride, 12u);
    uint exp_pos, exp_norm, exp_diff, exp_spec, exp_tex;
    uint norm_off, diff_off, spec_off, tex0_off;
    decode_vdecl(mask, stride,
                 exp_pos, exp_norm, exp_diff, exp_spec, exp_tex,
                 norm_off, diff_off, spec_off, tex0_off);

    uint64_t vbase = u.vb_va + uint64_t(uint(gl_VertexIndex)) * uint64_t(stride);
    bool has_rhw  = (mask & 0x02u) != 0u;
    bool has_diff = (mask & 0x08u) != 0u;

    vec4 clip;
    if (has_rhw) {
        vec4 p = load_f4(vbase, 0u);
        U32Buf pass_meta = U32Buf(uint64_t(0x44000000C0ul));
        float rt_w = float(max(pass_meta.w[0], 1u));
        float rt_h = float(max(pass_meta.w[1], 1u));
        float nx = ((p.x + 0.5) / rt_w) * 2.0 - 1.0;
        float ny = ((p.y + 0.5) / rt_h) * 2.0 - 1.0;
        float inv_w = (p.w > 0.0) ? (1.0 / p.w) : 1.0;
        clip = vec4(nx * inv_w, ny * inv_w, p.z * inv_w, inv_w);
    } else {
        vec4 pos;
        if (exp_pos >= 16u) {
            pos = load_f4(vbase, 0u);
        } else {
            pos = vec4(load_f3(vbase, 0u), 1.0);
        }
        Vec4Buf cb = Vec4Buf(u.vs_const_va);
        vec4 c0 = cb.v[0];
        vec4 c1 = cb.v[1];
        vec4 c2 = cb.v[2];
        vec4 c3 = cb.v[3];
        vec4 t = pos.x * c0 + pos.y * c1 + pos.z * c2 + pos.w * c3;
        clip = vec4(t.x, -t.y, t.z, t.w);
    }
    gl_Position = clip;

    if (has_diff) {
        if (exp_diff >= 16u) {
            out_color = load_f4(vbase, min(diff_off, stride - 16u));
        } else {
            out_color = unpack_d3dcolor(load_u1(vbase, min(diff_off, stride - 4u)));
        }
    } else {
        out_color = vec4(1.0, 1.0, 1.0, 1.0);
    }
}
""",
    ),

    # 6c. Specialized untextured FFP PS (NO sampler2D -> cprog=stop, 1 varying, unconditional f46=1)
    "ffp_col_ps": (
        "frag",
        GLSL_FS_EPILOGUE_HEADER + """
layout(location = 0) in vec4 in_color;

void main() {
    g7_r3d_fs_epilogue(in_color);
}
""",
    ),

    # 6d. Specialized textured non-diffuse FFP VS (1 varying out_tex0 -> uvs_size=8, cf=2, vit=12B, stg=16)
    "ffp_tex_vs": (
        "vert",
        GLSL_VS_HEADER + """
layout(location = 0) out vec4 out_tex0;

void main() {
    uint mask   = u.vertex_decl_mask;
    uint stride = max(u.vertex_stride, 12u);
    uint exp_pos, exp_norm, exp_diff, exp_spec, exp_tex;
    uint norm_off, diff_off, spec_off, tex0_off;
    decode_vdecl(mask, stride,
                 exp_pos, exp_norm, exp_diff, exp_spec, exp_tex,
                 norm_off, diff_off, spec_off, tex0_off);

    uint64_t vbase = u.vb_va + uint64_t(uint(gl_VertexIndex)) * uint64_t(stride);
    bool has_rhw  = (mask & 0x02u) != 0u;
    bool has_tex0 = (mask & 0x20u) != 0u;

    vec4 clip;
    if (has_rhw) {
        vec4 p = load_f4(vbase, 0u);
        U32Buf pass_meta = U32Buf(uint64_t(0x44000000C0ul));
        float rt_w = float(max(pass_meta.w[0], 1u));
        float rt_h = float(max(pass_meta.w[1], 1u));
        float nx = ((p.x + 0.5) / rt_w) * 2.0 - 1.0;
        float ny = ((p.y + 0.5) / rt_h) * 2.0 - 1.0;
        float inv_w = (p.w > 0.0) ? (1.0 / p.w) : 1.0;
        clip = vec4(nx * inv_w, ny * inv_w, p.z * inv_w, inv_w);
    } else {
        vec4 pos;
        if (exp_pos >= 16u) {
            pos = load_f4(vbase, 0u);
        } else {
            pos = vec4(load_f3(vbase, 0u), 1.0);
        }
        Vec4Buf cb = Vec4Buf(u.vs_const_va);
        vec4 c0 = cb.v[0];
        vec4 c1 = cb.v[1];
        vec4 c2 = cb.v[2];
        vec4 c3 = cb.v[3];
        vec4 t = pos.x * c0 + pos.y * c1 + pos.z * c2 + pos.w * c3;
        clip = vec4(t.x, -t.y, t.z, t.w);
    }
    gl_Position = clip;

    if (has_tex0) {
        if (exp_tex >= 16u) {
            out_tex0 = load_f4(vbase, min(tex0_off, stride - 16u));
        } else if (exp_tex >= 12u) {
            out_tex0 = vec4(load_f3(vbase, min(tex0_off, stride - 12u)), 1.0);
        } else {
            out_tex0 = vec4(load_f2(vbase, min(tex0_off, stride - 8u)), 0.0, 1.0);
        }
    } else {
        out_tex0 = vec4(0.0, 0.0, 0.0, 1.0);
    }
}
""",
    ),

    # 6e. Specialized textured non-diffuse FFP PS (unconditional sampler2D u_tex0 in block 0)
    "ffp_tex_ps": (
        "frag",
        GLSL_FS_EPILOGUE_HEADER + """
layout(set = 0, binding = 0) uniform sampler2D u_tex0;
layout(location = 0) in vec4 in_tex0;

void main() {
    vec4 t0 = texture(u_tex0, in_tex0.xy);
    g7_r3d_fs_epilogue(t0);
}
""",
    ),

    # 7a. g7d3d_vs20: mul oPos, v0, c0; mov oD0, v1
    "g7d3d_vs20": (
        "vert",
        GLSL_VS_HEADER + """
layout(location = 0) out vec4 out_d0;

void main() {
    uint mask   = u.vertex_decl_mask;
    uint stride = max(u.vertex_stride, 16u);
    uint exp_pos, exp_norm, exp_diff, exp_spec, exp_tex;
    uint norm_off, diff_off, spec_off, tex0_off;
    decode_vdecl(mask, stride,
                 exp_pos, exp_norm, exp_diff, exp_spec, exp_tex,
                 norm_off, diff_off, spec_off, tex0_off);

    uint64_t vbase = u.vb_va + uint64_t(uint(gl_VertexIndex)) * uint64_t(stride);
    vec4 v0 = (exp_pos >= 16u) ? load_f4(vbase, 0u) : vec4(load_f3(vbase, 0u), 1.0);
    vec4 v1;
    if ((mask & 0x08u) != 0u) {
        v1 = (exp_diff >= 16u)
             ? load_f4(vbase, min(diff_off, stride - 16u))
             : unpack_d3dcolor(load_u1(vbase, min(diff_off, stride - 4u)));
    } else {
        v1 = vec4(1.0);
    }

    Vec4Buf cb = Vec4Buf(u.vs_const_va);
    vec4 clip = v0 * cb.v[0];
    gl_Position = vec4(clip.x, -clip.y, clip.z, clip.w);
    out_d0 = v1;
}
""",
    ),

    # 7b. g7d3d_ps20: add r0, v0, c0; mov oC0, r0
    "g7d3d_ps20": (
        "frag",
        GLSL_FS_EPILOGUE_HEADER + """
layout(location = 0) in vec4 in_v0;

void main() {
    Vec4Buf cb = Vec4Buf(fs_u.ps_const_va);
    vec4 r0 = in_v0 + cb.v[0];
    g7_r3d_fs_epilogue(r0);
}
""",
    ),

    # 7c. g_vs20_cube: MVP (c0..c3) + directional diffuse light (c4, c5)
    "g_vs20_cube": (
        "vert",
        GLSL_VS_HEADER + """
layout(location = 0) out vec4 out_d0;

void main() {
    uint stride = max(u.vertex_stride, 48u);
    uint64_t vbase = u.vb_va + uint64_t(uint(gl_VertexIndex)) * uint64_t(stride);
    vec4 v0 = load_f4(vbase, 0u);
    vec4 v1 = load_f4(vbase, 16u);
    vec4 v2 = load_f4(vbase, 32u);

    Vec4Buf cb = Vec4Buf(u.vs_const_va);
    vec4 clip = vec4(
        dot(v0, cb.v[0]),
        dot(v0, cb.v[1]),
        dot(v0, cb.v[2]),
        dot(v0, cb.v[3])
    );
    gl_Position = vec4(clip.x, -clip.y, clip.z, clip.w);

    vec4 c4 = cb.v[4];
    vec4 c5 = cb.v[5];
    float ndl = max(dot(v1.xyz, c4.xyz), c5.x);
    float lit = ndl * c5.z + c5.y;
    out_d0 = vec4(v2.rgb * lit, v2.a);
}
""",
    ),

    # 7d. g_vs20_col: mad oPos, v0, c0, c1; mov oD0, v1
    "g_vs20_col": (
        "vert",
        GLSL_VS_HEADER + """
layout(location = 0) out vec4 out_d0;

void main() {
    uint mask   = u.vertex_decl_mask;
    uint stride = max(u.vertex_stride, 32u);
    uint exp_pos, exp_norm, exp_diff, exp_spec, exp_tex;
    uint norm_off, diff_off, spec_off, tex0_off;
    decode_vdecl(mask, stride,
                 exp_pos, exp_norm, exp_diff, exp_spec, exp_tex,
                 norm_off, diff_off, spec_off, tex0_off);

    uint64_t vbase = u.vb_va + uint64_t(uint(gl_VertexIndex)) * uint64_t(stride);
    vec4 v0 = (exp_pos >= 16u) ? load_f4(vbase, 0u) : vec4(load_f3(vbase, 0u), 1.0);
    vec4 v1 = (exp_diff >= 16u)
              ? load_f4(vbase, min(diff_off, stride - 16u))
              : unpack_d3dcolor(load_u1(vbase, min(diff_off, stride - 4u)));

    Vec4Buf cb = Vec4Buf(u.vs_const_va);
    vec4 clip = v0 * cb.v[0] + cb.v[1];
    gl_Position = vec4(clip.x, -clip.y, clip.z, clip.w);
    out_d0 = v1;
}
""",
    ),

    # 7e. g_ps20_tint: mul r0, v0, c0; add r0, r0, c1; mov oC0, r0
    "g_ps20_tint": (
        "frag",
        GLSL_FS_EPILOGUE_HEADER + """
layout(location = 0) in vec4 in_v0;

void main() {
    Vec4Buf cb = Vec4Buf(fs_u.ps_const_va);
    vec4 r0 = in_v0 * cb.v[0] + cb.v[1];
    g7_r3d_fs_epilogue(r0);
}
""",
    ),

    # 7f. g_vs20_tex: mov oPos, v0; mov oT0, v1
    "g_vs20_tex": (
        "vert",
        GLSL_VS_HEADER + """
layout(location = 0) out vec4 out_t0;

void main() {
    uint mask   = u.vertex_decl_mask;
    uint stride = max(u.vertex_stride, 32u);
    uint exp_pos, exp_norm, exp_diff, exp_spec, exp_tex;
    uint norm_off, diff_off, spec_off, tex0_off;
    decode_vdecl(mask, stride,
                 exp_pos, exp_norm, exp_diff, exp_spec, exp_tex,
                 norm_off, diff_off, spec_off, tex0_off);

    uint64_t vbase = u.vb_va + uint64_t(uint(gl_VertexIndex)) * uint64_t(stride);
    vec4 v0 = (exp_pos >= 16u) ? load_f4(vbase, 0u) : vec4(load_f3(vbase, 0u), 1.0);
    vec4 v1;
    if (exp_tex >= 16u) {
        v1 = load_f4(vbase, min(tex0_off, stride - 16u));
    } else if (exp_tex >= 12u) {
        v1 = vec4(load_f3(vbase, min(tex0_off, stride - 12u)), 1.0);
    } else {
        v1 = vec4(load_f2(vbase, min(tex0_off, stride - 8u)), 0.0, 1.0);
    }

    gl_Position = vec4(v0.x, -v0.y, v0.z, v0.w);
    out_t0 = v1;
}
""",
    ),

    # 7g. g_ps20_multitex: texld r0, t0, s0; texld r1, t0, s1; lrp r2, c0, r0, r1; mov oC0, r2
    "g_ps20_multitex": (
        "frag",
        GLSL_FS_EPILOGUE_HEADER + """
layout(set = 0, binding = 0) uniform sampler2D u_s0;
layout(set = 0, binding = 1) uniform sampler2D u_s1;
layout(location = 0) in vec4 in_t0;

void main() {
    vec4 r0 = texture(u_s0, in_t0.xy);
    vec4 r1 = texture(u_s1, in_t0.xy);
    Vec4Buf cb = Vec4Buf(fs_u.ps_const_va);
    vec4 c0 = cb.v[0];
    /* D3D9 lrp(c0, r0, r1) = c0 * r0 + (1 - c0) * r1 = mix(r1, r0, c0) */
    vec4 r2 = mix(r1, r0, c0);
    g7_r3d_fs_epilogue(r2);
}
""",
    ),

    # 7h. g_ps20_cubemap: texld r0, t0, s0 (cube); mov oC0, r0
    "g_ps20_cubemap": (
        "frag",
        GLSL_FS_EPILOGUE_HEADER + """
layout(set = 0, binding = 0) uniform samplerCube u_s0;
layout(location = 0) in vec4 in_t0;

void main() {
    vec4 r0 = texture(u_s0, in_t0.xyz);
    g7_r3d_fs_epilogue(r0);
}
""",
    ),

    # 7i. g_vs30_dyn: mad o0, v0, c0, c1; mov o1, v1
    "g_vs30_dyn": (
        "vert",
        GLSL_VS_HEADER + """
layout(location = 0) out vec4 out_o1;

void main() {
    uint mask   = u.vertex_decl_mask;
    uint stride = max(u.vertex_stride, 32u);
    uint exp_pos, exp_norm, exp_diff, exp_spec, exp_tex;
    uint norm_off, diff_off, spec_off, tex0_off;
    decode_vdecl(mask, stride,
                 exp_pos, exp_norm, exp_diff, exp_spec, exp_tex,
                 norm_off, diff_off, spec_off, tex0_off);

    uint64_t vbase = u.vb_va + uint64_t(uint(gl_VertexIndex)) * uint64_t(stride);
    vec4 v0 = (exp_pos >= 16u) ? load_f4(vbase, 0u) : vec4(load_f3(vbase, 0u), 1.0);
    vec4 v1 = (exp_diff >= 16u)
              ? load_f4(vbase, min(diff_off, stride - 16u))
              : unpack_d3dcolor(load_u1(vbase, min(diff_off, stride - 4u)));

    Vec4Buf cb = Vec4Buf(u.vs_const_va);
    vec4 clip = v0 * cb.v[0] + cb.v[1];
    gl_Position = vec4(clip.x, -clip.y, clip.z, clip.w);
    out_o1 = v1;
}
""",
    ),

    # 7j. g_ps30_dyn: mad r0, v0, c0, c1; mov oC0, r0
    "g_ps30_dyn": (
        "frag",
        GLSL_FS_EPILOGUE_HEADER + """
layout(location = 0) in vec4 in_v0;

void main() {
    Vec4Buf cb = Vec4Buf(fs_u.ps_const_va);
    vec4 r0 = in_v0 * cb.v[0] + cb.v[1];
    g7_r3d_fs_epilogue(r0);
}
""",
    ),
}


# =============================================================================
# Standalone C Mesa G15C Compiler Driver (written to work_dir, linked against cache)
# =============================================================================

MESA_COMPILER_C = r"""/* SPDX-License-Identifier: MIT */
/*
 * Offline G15C (T6031 / AGX3B / HAL200) Render3D v2 Shader Bundle Compiler.
 * Built and run in /tmp by tools/agx-shaders/gen_render3d_bundle.py.
 */

#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/macros.h"
#include "util/ralloc.h"
#include "util/format/u_format.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/spirv/nir_spirv.h"
#include "spirv_info.h"

#include "agx_compile.h"
#include "agx_nir.h"
#include "agx_nir_texture.h"
#include "agx3_graphics_program.h"
#include "disasm.h"
#include "layout.h"
#include "agx_bg_eot_key.h"
#include "agx_bytes.h"
#include "agx_chip.h"
#include "agx_ioto_state_core.h"
#include "agx_pack.h"
#include "agx_tilebuffer.h"
#include "agx_uvs.h"
#include "agx_vdm_state_update_core.h"
#include "agx3_code_container_core.h"

#include "mesa_lead.h"

#define G15C_CORES_PER_CLUSTER 10u
#define G15C_NUM_CLUSTERS      4u

#define G7_3D_DATA_VA          UINT64_C(0x4400000000)
#define G7_3D_USC_CODE_VA      UINT64_C(0x10000400000)
#define G7_3D_IOTO_VA          UINT64_C(0x10000800000)

#define G7_3D_DATA_CLEAR_OFF        0x00000u
#define G7_3D_DATA_PBE_OFF          0x00040u
#define G7_3D_DATA_RT_TEX_OFF       0x00080u
#define G7_3D_DATA_RT_SMP_OFF       0x000A0u
#define G7_3D_DATA_BG_LOAD_PTRS_OFF 0x000B0u
#define G7_3D_DATA_PASS_OFF         0x000C0u
#define G7_3D_DATA_RODATA_OFF       0x00200u
#define G7_3D_DATA_DRAW0_OFF        0x01000u
#define G7_3D_DRAW_RES_OFF          0x00040u

#ifdef G7_MESA_STANDALONE_NO_LIBAGX
nir_alu_type agx_image_store_base_type(const nir_intrinsic_instr *intr);
nir_alu_type agx_image_store_base_type(const nir_intrinsic_instr *intr)
{
    (void)intr;
    fprintf(stderr, "r3d_compiler: fatal: image_store unsupported without libagx\n");
    abort();
}

bool agx_nir_pack_uniform_levels_ex(struct nir_shader *s, bool allow_half_stores);
bool agx_nir_pack_uniform_levels_ex(struct nir_shader *s, bool allow_half_stores)
{
    (void)s;
    (void)allow_half_stores;
    return false;
}
#endif

static uint32_t *read_spirv(const char *path, size_t *word_count_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "r3d_compiler: cannot open %s\n", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || (sz & 3) != 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    uint32_t *words = (uint32_t *)malloc((size_t)sz);
    if (!words) {
        fclose(f);
        return NULL;
    }
    if (fread(words, 1, (size_t)sz, f) != (size_t)sz) {
        free(words);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *word_count_out = (size_t)sz / 4u;
    return words;
}

static bool write_bin(const char *path, const void *data, size_t size)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return false;
    if (size > 0 && fwrite(data, 1, size, f) != size) {
        fclose(f);
        return false;
    }
    return fclose(f) == 0;
}

static struct agx_device_key make_g15c_dev_key(void)
{
    return (struct agx_device_key){
        .chip = AGX_CHIP_G15C,
        .encoding = AGX_ISA_ENCODING_AGX3B,
        .needs_g13x_coherency = U_TRISTATE_NO,
        .soft_fault = false,
        .shader_quad_control = false,
        .emit_agx3d = false,
    };
}

static unsigned type_size_vec4(const struct glsl_type *type, bool bindless)
{
    (void)bindless;
    return glsl_count_attribute_slots(type, false);
}

static bool audit_nir_zero_page(nir_shader *nir, const char *name)
{
    unsigned hits = 0u;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_load_const) {
                    nir_load_const_instr *lc = nir_instr_as_load_const(instr);
                    if (lc->def.bit_size == 64u) {
                        for (unsigned c = 0; c < lc->def.num_components; ++c) {
                            uint64_t v = lc->value[c].u64;
                            if (v >= UINT64_C(0x100000000) && v < UINT64_C(0x100004000)) {
                                fprintf(stderr, "r3d_compiler: FORBIDDEN NIR 0x100000000 in %s\n", name);
                                hits++;
                            }
                        }
                    }
                }
            }
        }
    }
    return hits == 0u;
}

static bool disassemble_and_audit(const char *asm_path, const char *name,
                                  const uint8_t *code, size_t size,
                                  unsigned *instrs_out,
                                  bool *has_lldcol_out,
                                  bool *has_lstcol_out,
                                  bool *has_movmsk_out,
                                  bool *has_smp_out,
                                  bool *has_txf_out)
{
    FILE *f = fopen(asm_path, "w");
    if (!f)
        return false;

    size_t offset = 0;
    unsigned count = 0;
    bool hit_stop = false;
    while (offset < size) {
        uint8_t buf[64] = {0};
        size_t avail = size - offset;
        if (avail > sizeof(buf))
            avail = sizeof(buf);
        memcpy(buf, code + offset, avail);
        fprintf(f, "%04zx: ", offset);
        signed dec = agx3b_disassemble_instr((BITSET_WORD *)buf, f, (unsigned)offset, avail, false);
        size_t len = dec < 0 ? (size_t)-dec : (size_t)dec;
        if (dec == 0 || len == 0 || len > avail) {
            fclose(f);
            fprintf(stderr, "r3d_compiler: AGX3B disasm failed at +%#zx in %s\n", offset, name);
            return false;
        }
        count++;
        if (len == 4 && agx_load_le32(buf) == UINT32_C(0x0000000e)) {
            hit_stop = true;
            offset += len;
            break;
        }
        offset += len;
    }
    fclose(f);
    if (!hit_stop) {
        fprintf(stderr, "r3d_compiler: %s never hit 0x0000000e stop\n", name);
        return false;
    }
    for (size_t i = offset; i < size; ++i) {
        if (code[i] != 0) {
            fprintf(stderr, "r3d_compiler: nonzero byte %02x after stop in %s+%#zx\n", code[i], name, i);
            return false;
        }
    }

    FILE *rf = fopen(asm_path, "r");
    if (!rf)
        return false;
    char line[512];
    bool has_lldcol = false, has_lstcol = false, has_movmsk = false;
    bool has_smp = false, has_txf = false;
    unsigned zp_hits = 0u;
    while (fgets(line, sizeof(line), rf)) {
        if (strstr(line, "100000000") != NULL) {
            fprintf(stderr, "r3d_compiler: FORBIDDEN 0x100000000 in %s: %s", name, line);
            zp_hits++;
        }
        if (strstr(line, "lldcol") != NULL) has_lldcol = true;
        if (strstr(line, "lstcol") != NULL) has_lstcol = true;
        if (strstr(line, "movmsk") != NULL) has_movmsk = true;
        if (strstr(line, "smp") != NULL && strstr(line, "pack_smp") == NULL) has_smp = true;
        if (strstr(line, "txf") != NULL) has_txf = true;
    }
    fclose(rf);

    if (instrs_out) *instrs_out = count;
    if (has_lldcol_out) *has_lldcol_out = has_lldcol;
    if (has_lstcol_out) *has_lstcol_out = has_lstcol;
    if (has_movmsk_out) *has_movmsk_out = has_movmsk;
    if (has_smp_out) *has_smp_out = has_smp;
    if (has_txf_out) *has_txf_out = has_txf;
    return zp_hits == 0u;
}

/* ---- NIR Lowering Passes ---- */

struct pc_ctx {
    unsigned max_halfs;
    unsigned used_max_halfs;
    bool error;
};

static bool lower_push_constant_to_preamble(nir_builder *b,
                                            nir_intrinsic_instr *intr,
                                            void *data)
{
    struct pc_ctx *ctx = (struct pc_ctx *)data;
    if (intr->intrinsic != nir_intrinsic_load_push_constant)
        return false;
    if (!nir_src_is_const(intr->src[0])) {
        fprintf(stderr, "r3d_compiler: non-const push constant offset\n");
        ctx->error = true;
        return false;
    }
    unsigned byte_off = nir_intrinsic_base(intr) + nir_src_as_uint(intr->src[0]);
    unsigned byte_len = intr->def.num_components * (intr->def.bit_size / 8u);
    if ((byte_off & 1u) != 0u || (byte_len & 1u) != 0u) {
        fprintf(stderr, "r3d_compiler: unaligned push constant off=%u len=%u\n", byte_off, byte_len);
        ctx->error = true;
        return false;
    }
    unsigned start_half = byte_off / 2u;
    unsigned end_half = (byte_off + byte_len) / 2u;
    if (end_half > ctx->max_halfs) {
        fprintf(stderr, "r3d_compiler: push constant half %u > %u\n", end_half, ctx->max_halfs);
        ctx->error = true;
        return false;
    }
    if (end_half > ctx->used_max_halfs)
        ctx->used_max_halfs = end_half;
    b->cursor = nir_before_instr(&intr->instr);
    nir_def *val = nir_load_preamble(b, intr->def.num_components,
                                     intr->def.bit_size, start_half);
    nir_def_replace(&intr->def, val);
    return true;
}

static bool mark_global_loads_speculatable(nir_builder *b,
                                           nir_intrinsic_instr *intr,
                                           void *data)
{
    (void)b;
    (void)data;
    if (intr->intrinsic == nir_intrinsic_load_global ||
        intr->intrinsic == nir_intrinsic_load_global_constant) {
        enum gl_access_qualifier acc = nir_intrinsic_access(intr);
        acc |= ACCESS_CAN_SPECULATE | ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE;
        nir_intrinsic_set_access(intr, acc);
        return true;
    }
    return false;
}

static bool lower_subpass_to_fbfetch(nir_shader *nir)
{
    bool progress = false;
    nir_function_impl *impl = nir_shader_get_entrypoint(nir);
    nir_foreach_block(block, impl) {
        nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
                continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            bool is_ia = (intr->intrinsic == nir_intrinsic_image_deref_input_attachment_load);
            if (!is_ia && intr->intrinsic != nir_intrinsic_image_deref_load)
                continue;
            nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
            if (!deref)
                continue;
            nir_variable *var = nir_deref_instr_get_variable(deref);
            if (!var)
                continue;
            const struct glsl_type *type = glsl_without_array(var->type);
            if (!glsl_type_is_image(type))
                continue;
            enum glsl_sampler_dim dim = glsl_get_sampler_dim(type);
            if (dim != GLSL_SAMPLER_DIM_SUBPASS && dim != GLSL_SAMPLER_DIM_SUBPASS_MS)
                continue;

            nir_io_semantics sem = {
                .location = FRAG_RESULT_DATA0 + var->data.index,
                .num_slots = 1,
                .fb_fetch_output = true,
            };
            nir_builder b = nir_builder_at(nir_before_instr(instr));
            nir_def *load = nir_load_output(
                &b, intr->def.num_components, intr->def.bit_size, nir_imm_int(&b, 0),
                .base = 0, .component = 0, .io_semantics = sem,
                .dest_type = nir_type_float | intr->def.bit_size);
            nir_def_replace(&intr->def, load);
            nir->info.outputs_read |= BITFIELD64_BIT(FRAG_RESULT_DATA0 + var->data.index);
            nir->info.fs.uses_fbfetch_output = true;
            progress = true;
        }
    }
    return progress;
}

struct tex_ctx {
    uint32_t sampler_mask;
    bool error;
};

static bool lower_tex_derefs(nir_builder *b, nir_tex_instr *tex, void *data)
{
    (void)b;
    struct tex_ctx *ctx = (struct tex_ctx *)data;
    int t_idx = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
    int s_idx = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);
    if (t_idx < 0 && s_idx < 0)
        return false;
    unsigned binding = 0u;
    if (t_idx >= 0) {
        nir_deref_instr *d = nir_src_as_deref(tex->src[t_idx].src);
        nir_variable *v = d ? nir_deref_instr_get_variable(d) : NULL;
        if (!v) { ctx->error = true; return false; }
        binding = (unsigned)v->data.binding;
        nir_tex_instr_remove_src(tex, (unsigned)t_idx);
    }
    s_idx = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);
    if (s_idx >= 0) {
        nir_deref_instr *d = nir_src_as_deref(tex->src[s_idx].src);
        nir_variable *v = d ? nir_deref_instr_get_variable(d) : NULL;
        if (!v || (unsigned)v->data.binding != binding) { ctx->error = true; return false; }
        nir_tex_instr_remove_src(tex, (unsigned)s_idx);
    }
    if (binding >= 8u) { ctx->error = true; return false; }
    tex->texture_index = binding;
    tex->sampler_index = binding;
    ctx->sampler_mask |= (UINT32_C(1) << binding);
    return true;
}

static bool move_tex_coord_to_backend1(nir_builder *b, nir_tex_instr *tex, void *data)
{
    (void)b;
    (void)data;
    if (nir_tex_instr_src_index(tex, nir_tex_src_backend1) >= 0)
        return false;
    int cidx = nir_tex_instr_src_index(tex, nir_tex_src_coord);
    if (cidx < 0)
        return false;
    nir_def *coord = nir_steal_tex_src(tex, nir_tex_src_coord);
    nir_tex_instr_add_src(tex, nir_tex_src_backend1, coord);
    return true;
}

static bool fold_shader_part_tests_zs(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
    (void)data;
    if (intr->intrinsic != nir_intrinsic_load_shader_part_tests_zs_agx)
        return false;
    b->cursor = nir_before_instr(&intr->instr);
    nir_def_replace(&intr->def, nir_imm_intN_t(b, UINT16_MAX, intr->def.bit_size));
    return true;
}

static bool drop_dead_vulkan_descriptors(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
    (void)data;
    if (intr->intrinsic != nir_intrinsic_vulkan_resource_index &&
        intr->intrinsic != nir_intrinsic_load_vulkan_descriptor &&
        intr->intrinsic != nir_intrinsic_vulkan_resource_reindex)
        return false;
    b->cursor = nir_before_instr(&intr->instr);
    nir_def_replace(&intr->def, nir_undef(b, intr->def.num_components, intr->def.bit_size));
    return true;
}

static bool pack_g15c_container(const struct agx_shader_part *part, bool fragment,
                                uint8_t **buf_out, size_t *size_out, size_t *entry_out)
{
    const size_t lead_size = AGX3_CONTAINER_LEAD; /* 0x340 */
    const size_t main_span = MAX2(part->info.main_size, part->info.binary_size);
    const size_t block_size = agx3_code_block_size(main_span);
    if (!part->binary || !block_size || part->info.has_preamble ||
        part->info.main_size == 0 || part->info.main_offset != 0 ||
        part->info.main_size > part->info.binary_size) {
        fprintf(stderr, "r3d_compiler: bad container geometry bin=%u main=%u@%u\n",
                part->info.binary_size, part->info.main_size, part->info.main_offset);
        return false;
    }
    size_t total = lead_size + block_size;
    uint8_t *dst = (uint8_t *)calloc(1u, total);
    if (!dst)
        return false;
    agx3_build_container_lead(dst, AGX_CHIP_G15C, G15C_CORES_PER_CLUSTER);
    /* Every G15C/G17P AGX3B sampled fragment shader MUST carry agx3_const_sampled_frag
     * (03 00 07 00 02 00 00 00 20 00 0e 00 00 00) at +0x380 per Mesa agx_linker.c:328. */
    uint8_t cprog[AGX3_CONTAINER_CONSTANT_PROGRAM_SIZE];
    agx3_build_container_constant_program(cprog, fragment,
                                          fragment && part->info.g17p_sampled_fragment);
    if (!agx3_build_code_block(dst + lead_size, block_size,
                               (const uint8_t *)part->binary + part->info.main_offset,
                               part->info.main_size, main_span, cprog, fragment)) {
        free(dst);
        return false;
    }
    *buf_out = dst;
    *size_out = total;
    *entry_out = lead_size + AGX3_CODE_BLOCK_ENTRY_OFFSET; /* 0x3c0 */
    return true;
}

static nir_shader *load_spv_to_nir(const char *spv_path, mesa_shader_stage stage,
                                   unsigned *used_pc_halfs_out, uint32_t *sampler_mask_out)
{
    size_t wc = 0;
    uint32_t *words = read_spirv(spv_path, &wc);
    if (!words)
        return NULL;

    const struct spirv_capabilities caps = {
        .Shader = true,
        .PhysicalStorageBufferAddresses = true,
        .Int64 = true,
        .InputAttachment = true,
    };
    const struct spirv_to_nir_options opts = {
        .environment = NIR_SPIRV_VULKAN,
        .capabilities = &caps,
        .ssbo_addr_format = nir_address_format_64bit_global,
        .phys_ssbo_addr_format = nir_address_format_64bit_global,
        .ubo_addr_format = nir_address_format_64bit_global,
        .push_const_addr_format = nir_address_format_32bit_offset,
        .shared_addr_format = nir_address_format_32bit_offset,
        .min_ssbo_alignment = 16,
        .min_ubo_alignment = 16,
    };

    nir_shader *nir = spirv_to_nir(words, wc, NULL, stage, "main", &opts, &agx_nir_options);
    free(words);
    if (!nir) {
        fprintf(stderr, "r3d_compiler: spirv_to_nir failed for %s\n", spv_path);
        return NULL;
    }

    NIR_PASS(_, nir, nir_lower_variable_initializers, nir_var_function_temp);
    NIR_PASS(_, nir, nir_lower_returns);
    NIR_PASS(_, nir, nir_inline_functions);
    nir_remove_non_entrypoints(nir);
    NIR_PASS(_, nir, nir_opt_deref);
    NIR_PASS(_, nir, nir_lower_global_vars_to_local);
    NIR_PASS(_, nir, nir_lower_var_copies);
    NIR_PASS(_, nir, nir_split_struct_vars, nir_var_function_temp);

    bool progress;
    do {
        progress = false;
        NIR_PASS(progress, nir, nir_lower_vars_to_ssa);
        NIR_PASS(progress, nir, nir_opt_copy_prop);
        NIR_PASS(progress, nir, nir_opt_dce);
        NIR_PASS(progress, nir, nir_opt_constant_folding);
    } while (progress);

    /* Lower subpassInput before lowering IO / removing uniforms. */
    if (stage == MESA_SHADER_FRAGMENT) {
        lower_subpass_to_fbfetch(nir);
        NIR_PASS(_, nir, nir_opt_dce);
    }

    NIR_PASS(_, nir, nir_lower_system_values);
    NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries,
             nir_shader_get_entrypoint(nir), nir_var_shader_out);
    NIR_PASS(_, nir, nir_lower_global_vars_to_local);
    NIR_PASS(_, nir, nir_lower_var_copies);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
             nir_address_format_32bit_offset);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global,
             nir_address_format_64bit_global);

    do {
        progress = false;
        NIR_PASS(progress, nir, nir_opt_copy_prop);
        NIR_PASS(progress, nir, nir_opt_constant_folding);
        NIR_PASS(progress, nir, nir_opt_dce);
    } while (progress);

    /* Mark every global buffer_reference load speculatable so Mesa NEVER emits 0x100000000! */
    NIR_PASS(_, nir, nir_shader_intrinsics_pass, mark_global_loads_speculatable,
             nir_metadata_control_flow, NULL);

    struct pc_ctx pctx = { .max_halfs = 32u, .used_max_halfs = 0u, .error = false };
    NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_push_constant_to_preamble,
             nir_metadata_control_flow, &pctx);
    if (pctx.error) { ralloc_free(nir); return NULL; }
    *used_pc_halfs_out = pctx.used_max_halfs;

    NIR_PASS(_, nir, nir_shader_intrinsics_pass, drop_dead_vulkan_descriptors,
             nir_metadata_control_flow, NULL);
    NIR_PASS(_, nir, nir_opt_dce);

    NIR_PASS(_, nir, nir_lower_io,
             nir_var_shader_in | nir_var_shader_out,
             type_size_vec4,
             nir_lower_io_lower_64bit_to_32 |
             nir_lower_io_use_interpolated_input_intrinsics);

    struct tex_ctx tctx = { .sampler_mask = 0u, .error = false };
    NIR_PASS(_, nir, nir_shader_tex_pass, lower_tex_derefs,
             nir_metadata_control_flow, &tctx);
    if (tctx.error) { ralloc_free(nir); return NULL; }
    *sampler_mask_out = tctx.sampler_mask;

    if (tctx.sampler_mask != 0u) {
        const nir_lower_tex_options tex_opts = {
            .lower_txp = ~0u,
            .lower_invalid_implicit_lod = true,
            .lower_txd_cube_map = true,
        };
        NIR_PASS(_, nir, nir_lower_tex, &tex_opts);
        nir_tex_src_type_constraints c32 = {
            [nir_tex_src_coord] = {true, 32},
            [nir_tex_src_ddx]   = {true, 32},
            [nir_tex_src_ddy]   = {true, 32},
        };
        nir_tex_src_type_constraints c16 = {
            [nir_tex_src_lod]  = {true, 16},
            [nir_tex_src_bias] = {true, 16},
        };
        NIR_PASS(_, nir, nir_legalize_16bit_sampler_srcs, c32);
        NIR_PASS(_, nir, nir_legalize_16bit_sampler_srcs, c16);
        NIR_PASS(_, nir, nir_opt_constant_folding);
        NIR_PASS(_, nir, nir_shader_tex_pass, move_tex_coord_to_backend1,
                 nir_metadata_control_flow, NULL);
    }

    nir_foreach_uniform_variable_safe(var, nir) {
        exec_node_remove(&var->node);
    }
    NIR_PASS(_, nir, nir_opt_dce);
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    nir_validate_shader(nir, "after load_spv_to_nir");
    return nir;
}

static int cmd_bg_clear(const char *out_dir, uint64_t usc_off, uint64_t ioto_off)
{
    const enum pipe_format rt0_fmt = PIPE_FORMAT_R8G8B8A8_UNORM;
    struct agx_tilebuffer_layout tib =
        agx_build_tilebuffer_layout_for_imageblock(&rt0_fmt, 1, 1, false, 64, 32768, 0);
    const struct agx_ioto_g17p_imageblock ib = {
        .sample_size_B = tib.sample_size_B, .nr_samples = tib.nr_samples, .tile_size_px = tib.tile_size
    };

    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &agx_nir_options, "g7_r3d_bg_clear");
    b.shader->info.fs.untyped_color_outputs = true;
    nir_def *col = nir_load_preamble(&b, 4, 32, 4);
    nir_store_output(&b, col, nir_imm_int(&b, 0),
                     .write_mask = 0xf, .src_type = nir_type_uint32,
                     .io_semantics.location = FRAG_RESULT_DATA0, .io_semantics.num_slots = 1);
    b.shader->info.outputs_written |= BITFIELD64_BIT(FRAG_RESULT_DATA0);
    agx_preprocess_nir(b.shader);
    unsigned bindless = 0;
#if G7_MESA_TIB_X_ALPHA_ONE
    NIR_PASS(_, b.shader, agx_nir_lower_tilebuffer_with_conversions, &tib,
             NULL, &bindless, NULL, NULL, false, false, false, true, false, false);
#else
    NIR_PASS(_, b.shader, agx_nir_lower_tilebuffer_with_conversions, &tib,
             NULL, &bindless, NULL, NULL, false, false, false, true, false);
#endif
    NIR_PASS(_, b.shader, agx_nir_lower_g17p_tile_samples, tib.nr_samples);

    struct agx_shader_key key = {
        .dev = make_g15c_dev_key(),
        .reserved_preamble = AGX3_G17P_RT0_CLEAR_PUSH_HALFS,
        .no_preamble = true,
        .fs = { .ignore_tib_dependencies = true, .background = true, .nr_samples = 1 },
    };
    struct agx_shader_part part = {0};
    if (!agx_compile_shader_nir(b.shader, &key, &part)) {
        fprintf(stderr, "r3d_compiler: bg_clear compile failed\n");
        return 1;
    }
    ralloc_free(b.shader);
    if (!agx3_g17p_rt0_bg_shader_resources_match(AGX3_G17P_RT0_BG_CLEAR,
                                                 part.info.push_count, part.info.uses_txf)) {
        fprintf(stderr, "r3d_compiler: bg_clear resource mismatch\n");
        return 2;
    }

    uint8_t *cont = NULL;
    size_t csize = 0, entry = 0;
    if (!pack_g15c_container(&part, true, &cont, &csize, &entry))
        return 3;

    const struct agx3_g17p_rt0_bg_program_desc desc = {
        .program_va = G7_3D_IOTO_VA + ioto_off,
        .shader_va = G7_3D_USC_CODE_VA + usc_off + entry,
        .clear_value_va = G7_3D_DATA_VA + G7_3D_DATA_CLEAR_OFF,
        .shader_binary_size = part.info.main_size,
        .nr_gprs = part.info.nr_gprs,
        .staging_halfs = part.info.agx3_staging_halfs,
        .clear_push_halfs = part.info.push_count,
        .staging_known = part.info.agx3_staging_known,
        .op = AGX3_G17P_RT0_BG_CLEAR,
        .imageblock = ib,
    };
    struct agx3_g17p_rt0_bg_program ioto = {0};
    uint64_t rsrc_spec = 0;
    if (!agx3_g17p_rt0_bg_program_generate(AGX_CHIP_G15C, &desc, &ioto) ||
        !agx3_g17p_rt0_bg_resource_spec(AGX_CHIP_G15C, AGX3_G17P_RT0_BG_CLEAR, &rsrc_spec)) {
        fprintf(stderr, "r3d_compiler: bg_clear IOTO failed\n");
        return 4;
    }

    char p_code[512], p_ioto[512], p_asm[512];
    snprintf(p_code, sizeof(p_code), "%s/bg_clear.code.bin", out_dir);
    snprintf(p_ioto, sizeof(p_ioto), "%s/bg_clear.ioto.bin", out_dir);
    snprintf(p_asm,  sizeof(p_asm),  "%s/bg_clear.agx3b.asm", out_dir);
    unsigned instrs = 0;
    bool has_lldcol = false, has_lstcol = false, has_movmsk = false, has_smp = false, has_txf = false;
    if (!disassemble_and_audit(p_asm, "bg_clear", cont + entry, csize - entry,
                               &instrs, &has_lldcol, &has_lstcol, &has_movmsk, &has_smp, &has_txf) ||
        !has_lstcol) {
        fprintf(stderr, "r3d_compiler: bg_clear audit failed (lstcol=%u)\n", has_lstcol);
        return 5;
    }
    if (!write_bin(p_code, cont, csize) || !write_bin(p_ioto, ioto.bytes, ioto.length))
        return 6;

    printf("{\"name\":\"bg_clear\",\"size\":%zu,\"entry_off\":%zu,\"main_bytes\":%u,"
           "\"instr_count\":%u,\"reg_count\":%u,\"staging_halfs\":%u,\"output_count\":1,"
           "\"ioto_bytes\":%u,\"ioto_has_patch\":0,\"ioto_patch_off\":0,\"ioto_patch_half\":0,\"reserved_halfs\":%u,"
           "\"rsrc_spec\":\"0x%" PRIx64 "\",\"has_lstcol\":%u,\"has_txf\":%u}\n",
           csize, entry, part.info.main_size, instrs, part.info.nr_gprs,
           part.info.agx3_staging_halfs, ioto.length, AGX3_G17P_RT0_CLEAR_PUSH_HALFS,
           rsrc_spec, has_lstcol ? 1u : 0u, has_txf ? 1u : 0u);
    free(cont);
    free(part.binary);
    return 0;
}

static int cmd_bg_load(const char *out_dir, uint64_t usc_off, uint64_t ioto_off)
{
    const enum pipe_format rt0_fmt = PIPE_FORMAT_R8G8B8A8_UNORM;
    struct agx_tilebuffer_layout tib =
        agx_build_tilebuffer_layout_for_imageblock(&rt0_fmt, 1, 1, false, 64, 32768, 0);
    const struct agx_ioto_g17p_imageblock ib = {
        .sample_size_B = tib.sample_size_B, .nr_samples = tib.nr_samples, .tile_size_px = tib.tile_size
    };

    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &agx_nir_options, "g7_r3d_bg_load");
    b.shader->info.internal = true;
    b.shader->info.fs.untyped_color_outputs = true;

    nir_def *coord = nir_u2u32(&b, nir_load_pixel_coord(&b));
    nir_tex_instr *txf = nir_tex_instr_create(b.shader, 1);
    txf->op = nir_texop_txf;
    txf->sampler_dim = GLSL_SAMPLER_DIM_2D;
    txf->coord_components = 2;
    txf->is_array = false;
    txf->dest_type = nir_type_uint32;
    txf->texture_index = 0;
    txf->sampler_index = 0;
    txf->backend_flags = AGX_TEXTURE_FLAG_NO_CLAMP;
    txf->src[0] = nir_tex_src_for_ssa(nir_tex_src_backend1, coord);
    nir_def_init(&txf->instr, &txf->def, 4, 32);
    nir_builder_instr_insert(&b, &txf->instr);

    nir_store_output(&b, &txf->def, nir_imm_int(&b, 0),
                     .write_mask = 0xf, .src_type = nir_type_uint32,
                     .io_semantics.location = FRAG_RESULT_DATA0, .io_semantics.num_slots = 1);
    b.shader->info.outputs_written |= BITFIELD64_BIT(FRAG_RESULT_DATA0);

    agx_preprocess_nir(b.shader);
    unsigned bindless = 0;
#if G7_MESA_TIB_X_ALPHA_ONE
    NIR_PASS(_, b.shader, agx_nir_lower_tilebuffer_with_conversions, &tib,
             NULL, &bindless, NULL, NULL, false, false, false, true, false, false);
#else
    NIR_PASS(_, b.shader, agx_nir_lower_tilebuffer_with_conversions, &tib,
             NULL, &bindless, NULL, NULL, false, false, false, true, false);
#endif
    NIR_PASS(_, b.shader, agx_nir_lower_g17p_tile_samples, tib.nr_samples);

    struct agx_shader_key key = {
        .dev = make_g15c_dev_key(),
        .reserved_preamble = 0,
        .no_preamble = true,
        .fs = { .ignore_tib_dependencies = true, .background = true, .nr_samples = 1 },
    };
    struct agx_shader_part part = {0};
    if (!agx_compile_shader_nir(b.shader, &key, &part)) {
        fprintf(stderr, "r3d_compiler: bg_load compile failed\n");
        return 1;
    }
    ralloc_free(b.shader);
    if (!agx3_g17p_rt0_bg_shader_resources_match(AGX3_G17P_RT0_BG_RELOAD,
                                                 part.info.push_count, part.info.uses_txf)) {
        fprintf(stderr, "r3d_compiler: bg_load mismatch push=%u txf=%u\n",
                part.info.push_count, part.info.uses_txf);
        return 2;
    }

    uint8_t *cont = NULL;
    size_t csize = 0, entry = 0;
    if (!pack_g15c_container(&part, true, &cont, &csize, &entry))
        return 3;

    const struct agx3_g17p_rt0_bg_program_desc desc = {
        .program_va = G7_3D_IOTO_VA + ioto_off,
        .shader_va = G7_3D_USC_CODE_VA + usc_off + entry,
        .texture_pointer_va = G7_3D_DATA_VA + G7_3D_DATA_BG_LOAD_PTRS_OFF + 0x0u,
        .sampler_pointer_va = G7_3D_DATA_VA + G7_3D_DATA_BG_LOAD_PTRS_OFF + 0x8u,
        .shader_binary_size = part.info.main_size,
        .nr_gprs = part.info.nr_gprs,
        .staging_halfs = part.info.agx3_staging_halfs,
        .staging_known = part.info.agx3_staging_known,
        .op = AGX3_G17P_RT0_BG_RELOAD,
        .imageblock = ib,
    };
    struct agx3_g17p_rt0_bg_program ioto = {0};
    uint64_t rsrc_spec = 0;
    if (!agx3_g17p_rt0_bg_program_generate(AGX_CHIP_G15C, &desc, &ioto) ||
        !agx3_g17p_rt0_bg_resource_spec(AGX_CHIP_G15C, AGX3_G17P_RT0_BG_RELOAD, &rsrc_spec)) {
        fprintf(stderr, "r3d_compiler: bg_load IOTO failed\n");
        return 4;
    }

    char p_code[512], p_ioto[512], p_asm[512];
    snprintf(p_code, sizeof(p_code), "%s/bg_load.code.bin", out_dir);
    snprintf(p_ioto, sizeof(p_ioto), "%s/bg_load.ioto.bin", out_dir);
    snprintf(p_asm,  sizeof(p_asm),  "%s/bg_load.agx3b.asm", out_dir);
    unsigned instrs = 0;
    bool has_lldcol = false, has_lstcol = false, has_movmsk = false, has_smp = false, has_txf = false;
    if (!disassemble_and_audit(p_asm, "bg_load", cont + entry, csize - entry,
                               &instrs, &has_lldcol, &has_lstcol, &has_movmsk, &has_smp, &has_txf) ||
        !has_lstcol || (!has_txf && !has_smp)) {
        fprintf(stderr, "r3d_compiler: bg_load audit failed (lstcol=%u txf=%u smp=%u)\n",
                has_lstcol, has_txf, has_smp);
        return 5;
    }
    if (!write_bin(p_code, cont, csize) || !write_bin(p_ioto, ioto.bytes, ioto.length))
        return 6;

    printf("{\"name\":\"bg_load\",\"size\":%zu,\"entry_off\":%zu,\"main_bytes\":%u,"
           "\"instr_count\":%u,\"reg_count\":%u,\"staging_halfs\":%u,\"output_count\":1,"
           "\"ioto_bytes\":%u,\"ioto_has_patch\":0,\"ioto_patch_off\":0,\"ioto_patch_half\":0,\"reserved_halfs\":8,"
           "\"rsrc_spec\":\"0x%" PRIx64 "\",\"has_lstcol\":%u,\"has_txf\":%u,\"has_smp\":%u}\n",
           csize, entry, part.info.main_size, instrs, part.info.nr_gprs,
           part.info.agx3_staging_halfs, ioto.length, rsrc_spec,
           has_lstcol ? 1u : 0u, has_txf ? 1u : 0u, has_smp ? 1u : 0u);
    free(cont);
    free(part.binary);
    return 0;
}

static int cmd_eot_store(const char *out_dir, uint64_t usc_off, uint64_t ioto_off)
{
    const enum pipe_format rt0_fmt = PIPE_FORMAT_R8G8B8A8_UNORM;
    struct agx_tilebuffer_layout tib =
        agx_build_tilebuffer_layout_for_imageblock(&rt0_fmt, 1, 1, false, 64, 32768, 0);
    const struct agx_ioto_g17p_imageblock ib = {
        .sample_size_B = tib.sample_size_B, .nr_samples = tib.nr_samples, .tile_size_px = tib.tile_size
    };

    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &agx_nir_options, "g7_r3d_eot_store");
    nir_def *xy = nir_trim_vector(&b, nir_load_global_invocation_id(&b, 32), 2);
    nir_image_store_block_agx(&b, nir_imm_intN_t(&b, 0, 16), nir_imm_int(&b, 0), xy,
                              .format = agx_tilebuffer_physical_format(&tib, 0),
                              .image_dim = GLSL_SAMPLER_DIM_2D,
                              .image_array = false,
                              .explicit_coord = true);
    agx_preprocess_nir(b.shader);

    struct agx_shader_key key = { .dev = make_g15c_dev_key(), .no_preamble = true };
    agx_g17p_configure_rt0_eot_key(rt0_fmt, &key);
    struct agx_shader_part part = {0};
    if (!agx_compile_shader_nir(b.shader, &key, &part)) {
        fprintf(stderr, "r3d_compiler: eot_store compile failed\n");
        return 1;
    }
    ralloc_free(b.shader);

    uint8_t *cont = NULL;
    size_t csize = 0, entry = 0;
    if (!pack_g15c_container(&part, true, &cont, &csize, &entry))
        return 3;

    const struct agx3_g17p_rt0_eot_program_desc desc = {
        .program_va = G7_3D_IOTO_VA + ioto_off,
        .shader_va = G7_3D_USC_CODE_VA + usc_off + entry,
        .pbe_argument_va = G7_3D_DATA_VA + G7_3D_DATA_PBE_OFF,
        .imageblock_offset_B = 0,
        .attachment_count = 1,
        .shader_binary_size = part.info.binary_size,
        .nr_gprs = part.info.nr_gprs,
        .staging_halfs = part.info.agx3_staging_halfs,
        .imageblock = ib,
    };
    struct agx3_g17p_rt0_eot_program ioto = {0};
    if (!agx3_g17p_rt0_eot_program_generate(AGX_CHIP_G15C, &desc, &ioto)) {
        fprintf(stderr, "r3d_compiler: eot_store IOTO failed\n");
        return 4;
    }

    char p_code[512], p_ioto[512], p_asm[512];
    snprintf(p_code, sizeof(p_code), "%s/eot_store.code.bin", out_dir);
    snprintf(p_ioto, sizeof(p_ioto), "%s/eot_store.ioto.bin", out_dir);
    snprintf(p_asm,  sizeof(p_asm),  "%s/eot_store.agx3b.asm", out_dir);
    unsigned instrs = 0;
    if (!disassemble_and_audit(p_asm, "eot_store", cont + entry, csize - entry,
                               &instrs, NULL, NULL, NULL, NULL, NULL))
        return 5;
    if (!write_bin(p_code, cont, csize) || !write_bin(p_ioto, ioto.bytes, ioto.length))
        return 6;

    printf("{\"name\":\"eot_store\",\"size\":%zu,\"entry_off\":%zu,\"main_bytes\":%u,"
           "\"instr_count\":%u,\"reg_count\":%u,\"staging_halfs\":%u,\"output_count\":1,"
           "\"ioto_bytes\":%u,\"ioto_has_patch\":0,\"ioto_patch_off\":0,\"ioto_patch_half\":0,\"reserved_halfs\":8,"
           "\"rsrc_spec\":\"0x%" PRIx64 "\"}\n",
           csize, entry, part.info.main_size, instrs, part.info.nr_gprs,
           part.info.agx3_staging_halfs, ioto.length, (uint64_t)AGX_IOTO_G17P_EOT_RESOURCE_SPEC);
    free(cont);
    free(part.binary);
    return 0;
}

static int cmd_compile_pair(const char *name,
                            const char *vs_name, const char *vs_spv,
                            uint64_t vs_usc_off, uint64_t vs_ioto_off,
                            const char *fs_name, const char *fs_spv,
                            uint64_t fs_usc_off, uint64_t fs_ioto_off,
                            int require_epilogue,
                            const char *out_dir)
{
    const enum pipe_format rt0_fmt = PIPE_FORMAT_R8G8B8A8_UNORM;
    struct agx_tilebuffer_layout tib =
        agx_build_tilebuffer_layout_for_imageblock(&rt0_fmt, 1, 1, false, 64, 32768, 0);
    const struct agx_ioto_g17p_imageblock ib = {
        .sample_size_B = tib.sample_size_B, .nr_samples = tib.nr_samples, .tile_size_px = tib.tile_size
    };

    /* ---- 1. Vertex Shader ---- */
    unsigned vs_pc_halfs = 0;
    uint32_t vs_smp_mask = 0;
    nir_shader *vs_nir = load_spv_to_nir(vs_spv, MESA_SHADER_VERTEX, &vs_pc_halfs, &vs_smp_mask);
    if (!vs_nir)
        return 10;
    agx_preprocess_nir_native(vs_nir, AGX_CHIP_G15C);
    NIR_PASS(_, vs_nir, nir_lower_io_to_scalar, nir_var_shader_out, NULL, NULL);
    vs_nir->info.known_interpolation_qualifiers = true;
    vs_nir->info.perspective_varyings = vs_nir->info.outputs_written;
    vs_nir->info.linear_varyings = 0;

    struct agx_unlinked_uvs_layout uvs = {0};
    NIR_PASS(_, vs_nir, agx_nir_lower_uvs, &uvs, false, false, -1);
    nir_validate_shader(vs_nir, "after vs uvs");

    unsigned vs_res_halfs = vs_pc_halfs > 0 ? 32u : 0u;
    struct agx_shader_key vs_key = {
        .dev = make_g15c_dev_key(),
        .reserved_preamble = (uint16_t)vs_res_halfs,
        .no_preamble = true,
        .has_scratch = false,
        .promote_constants = false,
    };
    struct agx_shader_part vs_part = {0};
    if (!agx_compile_shader_nir(vs_nir, &vs_key, &vs_part)) {
        fprintf(stderr, "r3d_compiler: VS %s compile failed\n", vs_name);
        return 11;
    }
    if (!audit_nir_zero_page(vs_nir, vs_name))
        return 12;
    ralloc_free(vs_nir);
    if (vs_part.info.has_preamble || vs_part.info.scratch_size ||
        vs_part.info.agx3_spectpr_scratch_size || !vs_part.info.agx3_staging_known) {
        fprintf(stderr, "r3d_compiler: VS %s unsupported shape scratch=%u spectpr=%u\n",
                vs_name, vs_part.info.scratch_size, vs_part.info.agx3_spectpr_scratch_size);
        return 13;
    }

    uint8_t *vs_cont = NULL;
    size_t vs_csize = 0, vs_entry = 0;
    if (!pack_g15c_container(&vs_part, false, &vs_cont, &vs_csize, &vs_entry))
        return 14;

    struct agx3_ioto_uniform_range vs_ranges[2];
    size_t vs_rcnt = 0;
    if (vs_res_halfs > 0) {
        vs_ranges[vs_rcnt++] = (struct agx3_ioto_uniform_range){
            .start_halfs = 0u,
            .size_halfs = (uint16_t)vs_res_halfs,
            .address = G7_3D_DATA_VA + G7_3D_DATA_DRAW0_OFF,
        };
    }
    uint32_t vs_rodata_bytes = (uint32_t)vs_part.info.rodata.size_16 * 2u;
    if (vs_rodata_bytes > 0) {
        vs_ranges[vs_rcnt++] = (struct agx3_ioto_uniform_range){
            .start_halfs = vs_part.info.rodata.base_uniform,
            .size_halfs = vs_part.info.rodata.size_16,
            .address = G7_3D_DATA_VA + G7_3D_DATA_RODATA_OFF,
        };
    }
    const struct agx3_g17p_graphics_program_desc vs_pdesc = {
        .program_va = G7_3D_IOTO_VA + vs_ioto_off,
        .shader_va = G7_3D_USC_CODE_VA + vs_usc_off + vs_entry,
        .uniform_ranges = vs_rcnt ? vs_ranges : NULL,
        .uniform_range_count = vs_rcnt,
        .shader_binary_size = vs_part.info.main_size,
        .nr_gprs = vs_part.info.nr_gprs,
        .compiler_d_valid = true,
        .compiler_d = (uint32_t)vs_part.info.agx3_staging_halfs * 2u,
        .fragment = false,
        .patchable = false,
        .patchable_mask = (vs_res_halfs > 0) ? UINT64_C(1) : UINT64_C(0),
    };
    struct agx3_g17p_graphics_program_template vs_tpl = {0};
    if (!agx3_g17p_graphics_program_template_generate(AGX_CHIP_G15C, &vs_pdesc, &vs_tpl)) {
        fprintf(stderr, "r3d_compiler: VS %s IOTO template failed\n", vs_name);
        return 15;
    }
    uint32_t vs_reloc_off = 0;
    uint16_t vs_reloc_half = 0;
    if (vs_res_halfs > 0) {
        if (vs_tpl.relocation_count != 1 ||
            vs_tpl.relocations[0].low_length != 8 ||
            vs_tpl.relocations[0].high_length != 8) {
            fprintf(stderr, "r3d_compiler: VS %s unexpected reloc count=%u lo=%u hi=%u\n",
                    vs_name, vs_tpl.relocation_count,
                    vs_tpl.relocation_count ? vs_tpl.relocations[0].low_length : 0,
                    vs_tpl.relocation_count ? vs_tpl.relocations[0].high_length : 0);
            return 16;
        }
        vs_reloc_off = (uint32_t)vs_tpl.relocations[0].offset;
        vs_reloc_half = vs_tpl.relocations[0].dest_half;
    }

    /* ---- 2. Fragment Shader ---- */
    unsigned fs_pc_halfs = 0;
    uint32_t fs_smp_mask = 0;
    nir_shader *fs_nir = load_spv_to_nir(fs_spv, MESA_SHADER_FRAGMENT, &fs_pc_halfs, &fs_smp_mask);
    if (!fs_nir)
        return 20;

    if (fs_nir->info.fs.uses_discard) {
        NIR_PASS(_, fs_nir, agx_nir_lower_discard_zs_emit);
        NIR_PASS(_, fs_nir, agx_nir_lower_sample_mask_deferred_g17p, NULL);
        NIR_PASS(_, fs_nir, nir_shader_intrinsics_pass,
                 fold_shader_part_tests_zs, nir_metadata_control_flow, NULL);
    }

    agx_preprocess_nir_native(fs_nir, AGX_CHIP_G15C);
    NIR_PASS(_, fs_nir, agx_nir_lower_interpolation, false);

    unsigned fs_bindless = 0;
    uint8_t colormasks[8] = {0xf, 0, 0, 0, 0, 0, 0, 0};
    bool translucent = false;
#if G7_MESA_TIB_X_ALPHA_ONE
    NIR_PASS(_, fs_nir, agx_nir_lower_tilebuffer_with_conversions, &tib,
             colormasks, &fs_bindless, NULL, &translucent, false,
             false, false, true, false, false);
#else
    NIR_PASS(_, fs_nir, agx_nir_lower_tilebuffer_with_conversions, &tib,
             colormasks, &fs_bindless, NULL, &translucent, false,
             false, false, true, false);
#endif
    NIR_PASS(_, fs_nir, agx_nir_lower_g17p_tile_samples, tib.nr_samples);
    nir_validate_shader(fs_nir, "after fs tib");

    unsigned fs_res_halfs = (fs_pc_halfs > 0 || fs_smp_mask != 0) ? 32u : 0u;
    struct agx_shader_key fs_key = {
        .dev = make_g15c_dev_key(),
        .reserved_preamble = (uint16_t)fs_res_halfs,
        .no_preamble = true,
        .has_scratch = false,
        .promote_constants = false,
        .fs = { .nr_samples = 1 },
    };
    struct agx_shader_part fs_part = {0};
    if (!agx_compile_shader_nir(fs_nir, &fs_key, &fs_part)) {
        fprintf(stderr, "r3d_compiler: FS %s compile failed\n", fs_name);
        return 21;
    }
    if (!audit_nir_zero_page(fs_nir, fs_name))
        return 22;
    ralloc_free(fs_nir);
    if (fs_part.info.has_preamble || fs_part.info.scratch_size ||
        fs_part.info.agx3_spectpr_scratch_size || !fs_part.info.agx3_staging_known) {
        fprintf(stderr, "r3d_compiler: FS %s unsupported shape scratch=%u spectpr=%u\n",
                fs_name, fs_part.info.scratch_size, fs_part.info.agx3_spectpr_scratch_size);
        return 23;
    }

    uint8_t *fs_cont = NULL;
    size_t fs_csize = 0, fs_entry = 0;
    if (!pack_g15c_container(&fs_part, true, &fs_cont, &fs_csize, &fs_entry))
        return 24;

    struct agx3_ioto_uniform_range fs_ranges[2];
    size_t fs_rcnt = 0;
    if (fs_res_halfs > 0) {
        fs_ranges[fs_rcnt++] = (struct agx3_ioto_uniform_range){
            .start_halfs = 0u,
            .size_halfs = (uint16_t)fs_res_halfs,
            .address = G7_3D_DATA_VA + G7_3D_DATA_DRAW0_OFF + G7_3D_DRAW_RES_OFF,
        };
    }
    uint32_t fs_rodata_bytes = (uint32_t)fs_part.info.rodata.size_16 * 2u;
    if (fs_rodata_bytes > 0) {
        fs_ranges[fs_rcnt++] = (struct agx3_ioto_uniform_range){
            .start_halfs = fs_part.info.rodata.base_uniform,
            .size_halfs = fs_part.info.rodata.size_16,
            .address = G7_3D_DATA_VA + G7_3D_DATA_RODATA_OFF,
        };
    }
    const uint8_t fs_cc = fs_part.info.agx3_colour_link.colour_classes
                              ? fs_part.info.agx3_colour_link.colour_classes : 1u;
    const struct agx3_g17p_graphics_program_desc fs_pdesc = {
        .program_va = G7_3D_IOTO_VA + fs_ioto_off,
        .shader_va = G7_3D_USC_CODE_VA + fs_usc_off + fs_entry,
        .uniform_ranges = fs_rcnt ? fs_ranges : NULL,
        .uniform_range_count = fs_rcnt,
        .shader_binary_size = fs_part.info.main_size,
        .nr_gprs = fs_part.info.nr_gprs,
        .compiler_d_valid = true,
        .compiler_d = (uint32_t)fs_part.info.agx3_staging_halfs * 2u,
        .fragment = true,
        .writes_sample_mask = fs_part.info.writes_sample_mask,
        .colour_classes = fs_cc,
        .imageblock = ib,
        .patchable = false,
        .patchable_mask = (fs_res_halfs > 0) ? UINT64_C(1) : UINT64_C(0),
    };
    struct agx3_g17p_graphics_program_template fs_tpl = {0};
    if (!agx3_g17p_graphics_program_template_generate(AGX_CHIP_G15C, &fs_pdesc, &fs_tpl)) {
        fprintf(stderr, "r3d_compiler: FS %s IOTO template failed\n", fs_name);
        return 25;
    }
    uint32_t fs_reloc_off = 0;
    uint16_t fs_reloc_half = 0;
    if (fs_res_halfs > 0) {
        if (fs_tpl.relocation_count != 1 ||
            fs_tpl.relocations[0].low_length != 8 ||
            fs_tpl.relocations[0].high_length != 8) {
            fprintf(stderr, "r3d_compiler: FS %s unexpected reloc count=%u\n",
                    fs_name, fs_tpl.relocation_count);
            return 26;
        }
        fs_reloc_off = (uint32_t)fs_tpl.relocations[0].offset;
        fs_reloc_half = fs_tpl.relocations[0].dest_half;
    }

    /* ---- 3. Link VS + FS varyings -> VIT + VDM state update ---- */
    struct agx_varyings_vs linked_vs = {0};
    agx_assign_uvs(&linked_vs, &uvs, 0, 0);

    uint8_t vit[256] = {0};
    unsigned vit_bytes = 0;
    bool gen_prim_id = false;
    if (fs_part.info.varyings.fs.nr_bindings > 0) {
        vit_bytes = AGX_CF_BINDING_HEADER_LENGTH +
                    fs_part.info.varyings.fs.nr_bindings * AGX_CF_BINDING_LENGTH;
        if (vit_bytes > sizeof(vit))
            return 30;
        agx_link_varyings_vs_fs(vit, &linked_vs, uvs.user_size,
                                &fs_part.info.varyings.fs, 0, 0, &gen_prim_id);
        if (gen_prim_id)
            return 31;
    }

    const struct agx_g17p_vertex_compile_info vs_ci = {
        .hardware_vertex = true,
        .uvs_written = uvs.written,
        .position_off = uvs.group_offs[UVS_POSITION],
        .varyings_off = uvs.group_offs[UVS_VARYINGS],
        .psiz_off = uvs.group_offs[UVS_PSIZ],
        .layer_viewport_off = uvs.group_offs[UVS_LAYER_VIEWPORT],
        .clip_off = uvs.group_offs[UVS_CLIP_DIST],
        .uvs_size = uvs.size,
        .user_size = uvs.user_size,
    };
    struct agx_vdm_state_update_program_info vdm_prog = {0};
    if (!agx_g17p_vertex_program_info(AGX_CHIP_G15C, &vs_ci, &vdm_prog)) {
        fprintf(stderr, "r3d_compiler: VDM prog info failed for %s\n", vs_name);
        return 32;
    }
    struct agx_vdm_state_update_draw_info vdm_draw = {
        .source_layout = vdm_prog.source_layout,
        .draw_path = AGX_VDM_STATE_UPDATE_DRAW_DIRECT_NONINDEXED,
        .rasterization_enabled = true,
        .template_info = vdm_prog.template_info,
    };
    vdm_draw.template_info.pipeline = G7_3D_IOTO_VA + vs_ioto_off;
    struct agx_vdm_state_update vdm_state = {0};
    if (!agx_vdm_state_update_draw_pack(AGX_CHIP_G15C, &vdm_draw, &vdm_state) ||
        vdm_state.length != 28u) {
        fprintf(stderr, "r3d_compiler: VDM state pack failed for %s\n", vs_name);
        return 33;
    }

    struct agx_fragment_control_packed fc_packed = {0};
    agx_pack(&fc_packed, FRAGMENT_CONTROL, cfg) {
        cfg.tag_write_disable = fs_part.info.tag_write_disable;
        /* Per Mesa agx_ppp_hal200_graphics_core.h:228-255 (linked_native_mask =
         * 0xe2600000), G15C/G17P HAL200 leaves bit 26 clear on filled triangles
         * even for sampled fragments with implicit texture gradients. */
        cfg.disable_tri_merging = false;
        cfg.pass_type = fs_part.info.writes_sample_mask
                            ? (fs_part.info.reads_tib ? AGX_PASS_TYPE_TRANSLUCENT_PUNCH_THROUGH
                                                      : AGX_PASS_TYPE_PUNCH_THROUGH)
                            : (fs_part.info.reads_tib ? AGX_PASS_TYPE_TRANSLUCENT
                                                      : AGX_PASS_TYPE_OPAQUE);
    }

    /* ---- 4. Disassemble & Audit Both Stages ---- */
    char p_vs_code[512], p_vs_ioto[512], p_vs_asm[512], p_vs_ro[512];
    char p_fs_code[512], p_fs_ioto[512], p_fs_asm[512], p_fs_ro[512], p_vit[512];
    snprintf(p_vs_code, sizeof(p_vs_code), "%s/%s.code.bin", out_dir, vs_name);
    snprintf(p_vs_ioto, sizeof(p_vs_ioto), "%s/%s.ioto.bin", out_dir, vs_name);
    snprintf(p_vs_asm,  sizeof(p_vs_asm),  "%s/%s.agx3b.asm", out_dir, vs_name);
    snprintf(p_vs_ro,   sizeof(p_vs_ro),   "%s/%s.rodata.bin", out_dir, vs_name);
    snprintf(p_fs_code, sizeof(p_fs_code), "%s/%s.code.bin", out_dir, fs_name);
    snprintf(p_fs_ioto, sizeof(p_fs_ioto), "%s/%s.ioto.bin", out_dir, fs_name);
    snprintf(p_fs_asm,  sizeof(p_fs_asm),  "%s/%s.agx3b.asm", out_dir, fs_name);
    snprintf(p_fs_ro,   sizeof(p_fs_ro),   "%s/%s.rodata.bin", out_dir, fs_name);
    snprintf(p_vit,     sizeof(p_vit),     "%s/%s.vit.bin", out_dir, name);

    unsigned vs_instrs = 0, fs_instrs = 0;
    bool fs_lldcol = false, fs_lstcol = false, fs_movmsk = false, fs_smp = false, fs_txf = false;
    if (!disassemble_and_audit(p_vs_asm, vs_name, vs_cont + vs_entry, vs_csize - vs_entry,
                               &vs_instrs, NULL, NULL, NULL, NULL, NULL))
        return 40;
    if (!disassemble_and_audit(p_fs_asm, fs_name, fs_cont + fs_entry, fs_csize - fs_entry,
                               &fs_instrs, &fs_lldcol, &fs_lstcol, &fs_movmsk, &fs_smp, &fs_txf))
        return 41;
    if (!fs_lstcol) {
        fprintf(stderr, "r3d_compiler: FS %s missing lstcol!\n", fs_name);
        return 42;
    }
    if (require_epilogue && (!fs_lldcol || !fs_movmsk)) {
        fprintf(stderr, "r3d_compiler: FS %s missing inline blend/alpha-test (lldcol=%u movmsk=%u)\n",
                fs_name, fs_lldcol, fs_movmsk);
        return 43;
    }
    if (fs_smp_mask != 0u && !fs_smp) {
        fprintf(stderr, "r3d_compiler: textured FS %s missing smp instruction!\n", fs_name);
        return 44;
    }

    if (!write_bin(p_vs_code, vs_cont, vs_csize) ||
        !write_bin(p_vs_ioto, vs_tpl.program.bytes, vs_tpl.program.length) ||
        !write_bin(p_fs_code, fs_cont, fs_csize) ||
        !write_bin(p_fs_ioto, fs_tpl.program.bytes, fs_tpl.program.length))
        return 45;
    if (vs_rodata_bytes > 0 &&
        !write_bin(p_vs_ro, (const uint8_t *)vs_part.binary + vs_part.info.rodata.offset, vs_rodata_bytes))
        return 46;
    if (fs_rodata_bytes > 0 &&
        !write_bin(p_fs_ro, (const uint8_t *)fs_part.binary + fs_part.info.rodata.offset, fs_rodata_bytes))
        return 47;
    if (vit_bytes > 0 && !write_bin(p_vit, vit, vit_bytes))
        return 48;

    uint32_t fs_flags =
        (fs_part.info.writes_sample_mask ? 1u : 0u) |
        (fs_part.info.reads_tib ? 2u : 0u) |
        (fs_part.info.uses_txf ? 4u : 0u) |
        (fs_part.info.uses_sampler_heap ? 8u : 0u) |
        (fs_part.info.early_fragment_tests ? 16u : 0u);

    printf("{\"pair\":\"%s\","
           "\"vs\":{\"name\":\"%s\",\"size\":%zu,\"entry_off\":%zu,\"main_bytes\":%u,"
           "\"instr_count\":%u,\"reg_count\":%u,\"staging_halfs\":%u,\"output_count\":%u,"
           "\"uvs_user_size\":%u,\"vs_osel\":\"0x%08x\","
           "\"ioto_bytes\":%u,\"ioto_has_patch\":%u,\"ioto_patch_off\":%u,\"ioto_patch_half\":%u,"
           "\"reserved_halfs\":%u,\"rodata_bytes\":%u,\"sampled_mask\":%u},"
           "\"fs\":{\"name\":\"%s\",\"size\":%zu,\"entry_off\":%zu,\"main_bytes\":%u,"
           "\"instr_count\":%u,\"reg_count\":%u,\"staging_halfs\":%u,\"output_count\":1,"
           "\"fs_cf_bindings\":%u,\"fs_reads_z\":%u,\"fs_flags\":%u,\"colour_classes\":%u,"
           "\"ioto_bytes\":%u,\"ioto_has_patch\":%u,\"ioto_patch_off\":%u,\"ioto_patch_half\":%u,"
           "\"reserved_halfs\":%u,\"rodata_bytes\":%u,\"sampled_mask\":%u,"
           "\"has_lldcol\":%u,\"has_lstcol\":%u,\"has_movmsk\":%u,\"has_smp\":%u},"
           "\"link\":{\"vit_bytes\":%u,\"counts_32\":\"0x%08x\",\"counts_16\":\"0x%08x\","
           "\"fs_fragment_control\":\"0x%08x\",\"vdm_state_words\":[",
           name,
           vs_name, vs_csize, vs_entry, vs_part.info.main_size,
           vs_instrs, vs_part.info.nr_gprs, vs_part.info.agx3_staging_halfs, uvs.size,
           uvs.user_size, uvs.osel.opaque[0],
           vs_tpl.program.length, vs_res_halfs > 0 ? 1u : 0u, vs_reloc_off, vs_reloc_half,
           vs_res_halfs, vs_rodata_bytes, vs_smp_mask,
           fs_name, fs_csize, fs_entry, fs_part.info.main_size,
           fs_instrs, fs_part.info.nr_gprs, fs_part.info.agx3_staging_halfs,
           fs_part.info.varyings.fs.nr_bindings, fs_part.info.varyings.fs.reads_z ? 1u : 0u,
           fs_flags, fs_cc,
           fs_tpl.program.length, fs_res_halfs > 0 ? 1u : 0u, fs_reloc_off, fs_reloc_half,
           fs_res_halfs, fs_rodata_bytes, fs_smp_mask,
           fs_lldcol ? 1u : 0u, fs_lstcol ? 1u : 0u, fs_movmsk ? 1u : 0u, fs_smp ? 1u : 0u,
           vit_bytes, linked_vs.counts_32.opaque[0], linked_vs.counts_16.opaque[0],
           fc_packed.opaque[0]);
    for (unsigned i = 0; i < 7u; ++i) {
        printf("\"0x%08x\"%s", agx_load_le32(&vdm_state.bytes[4u * i]), i < 6u ? "," : "");
    }
    printf("]}}\n");

    free(vs_cont);
    free(fs_cont);
    free(vs_part.binary);
    free(fs_part.binary);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s bg_clear|bg_load|eot_store|pair ...\n", argv[0]);
        return 1;
    }
    glsl_type_singleton_init_or_ref();
    int rc = 1;
    if (strcmp(argv[1], "bg_clear") == 0 && argc == 5) {
        rc = cmd_bg_clear(argv[2], strtoull(argv[3], NULL, 0), strtoull(argv[4], NULL, 0));
    } else if (strcmp(argv[1], "bg_load") == 0 && argc == 5) {
        rc = cmd_bg_load(argv[2], strtoull(argv[3], NULL, 0), strtoull(argv[4], NULL, 0));
    } else if (strcmp(argv[1], "eot_store") == 0 && argc == 5) {
        rc = cmd_eot_store(argv[2], strtoull(argv[3], NULL, 0), strtoull(argv[4], NULL, 0));
    } else if (strcmp(argv[1], "pair") == 0 && argc == 13) {
        rc = cmd_compile_pair(argv[2],
                              argv[3], argv[4], strtoull(argv[5], NULL, 0), strtoull(argv[6], NULL, 0),
                              argv[7], argv[8], strtoull(argv[9], NULL, 0), strtoull(argv[10], NULL, 0),
                              atoi(argv[11]), argv[12]);
    } else {
        fprintf(stderr, "r3d_compiler: bad arguments (argc=%d cmd=%s)\n", argc, argv[1]);
    }
    glsl_type_singleton_decref();
    return rc;
}
"""


# =============================================================================
# Helpers: Parse Exact D3D9 Bytecode Arrays & Build Mesa Compiler Binary
# =============================================================================

def extract_c_u32_array(path: Path, symbol: str) -> list[int]:
    text = path.read_text(encoding="utf-8")
    m = re.search(
        rf"static\s+const\s+uint32_t\s+{re.escape(symbol)}\s*\[[^\]]*\]\s*=\s*\{{([^}}]+)\}};",
        text,
        re.DOTALL,
    )
    if not m:
        raise RuntimeError(f"Could not find uint32_t array '{symbol}' in {path}")
    body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.DOTALL)
    body = re.sub(r"//.*", "", body)
    words = [int(tok, 16) for tok in re.findall(r"0x[0-9A-Fa-f]+", body)]
    if not words:
        raise RuntimeError(f"Array '{symbol}' in {path} parsed 0 words")
    return words


def bytecode_sha256(words: list[int]) -> tuple[bytes, int]:
    raw = struct.pack("<" + "I" * len(words), *words)
    return hashlib.sha256(raw).digest(), len(raw)


def ensure_mesa_cache(mesa_src: Path, mesa_cache: Path) -> None:
    if (mesa_cache / "libg7_aurora_agx.a").is_file() and (mesa_cache / "meson-build").is_dir():
        return
    prime_script = GLASS7_ROOT / "firmware" / "agx" / "render" / "compile_g15c_render.py"
    prime_out = mesa_cache / "prime_out"
    cmd = [
        sys.executable,
        str(prime_script),
        "--mesa-src",
        str(mesa_src),
        "--mesa-cache",
        str(mesa_cache),
        "--out",
        str(prime_out),
        "--force",
    ]
    print(f"[gen_render3d_bundle] Priming Mesa G15C cache at {mesa_cache} ...")
    subprocess.run(cmd, check=True)


def build_bundle_compiler(mesa_src: Path, mesa_cache: Path, work_dir: Path) -> Path:
    src_c = work_dir / "g7_r3d_bundle_compiler.c"
    bin_path = work_dir / "g7_r3d_bundle_compiler"
    src_c.write_text(MESA_COMPILER_C, encoding="utf-8")

    # Detect tilebuffer signature (same check as compile_g15c_render.py)
    tib_h = (mesa_src / "src" / "aurora" / "lib" / "agx_tilebuffer.h").read_text(encoding="utf-8")
    has_x_alpha = 1 if "x_alpha_one" in tib_h else 0

    meson_build = mesa_cache / "meson-build"
    agx_gen = mesa_cache / "agx-gen"
    agx_lib = mesa_src / "src" / "aurora" / "lib"

    # Extract standalone G15C container-lead helper from Aurora Mesa agx_linker.c
    linker_text = (agx_lib / "agx_linker.c").read_text(encoding="utf-8")
    lead_parts = []
    for start, end, close_tok, optional in (
        ("#define AGX3_CONTAINER_LEAD", "agx3_fill_helper_table(", "\n}", False),
        ("static void\nagx3_fill_helper_terminals(", "agx3_fill_helper_terminals(", "\n}", False),
        ("static const uint8_t agx3_nop_06_64[64]", "agx3_nop_06_64[64]", "\n};", True),
        ("void\nagx3_build_container_lead(", "agx3_build_container_lead(", "\n}", False),
        ("void\nagx3_build_usc_base_page(", "agx3_build_usc_base_page(", "\n}", False),
    ):
        idx = linker_text.find(start)
        if idx < 0:
            if optional:
                continue
            raise RuntimeError(f"missing {start!r} in {agx_lib / 'agx_linker.c'}")
        stop = linker_text.index(close_tok, linker_text.index(end, idx))
        chunk = ("static " if start.startswith("void") else "") + linker_text[idx : stop + len(close_tok)]
        lead_parts.append(chunk)
    (work_dir / "mesa_lead.h").write_text("\n".join(lead_parts) + "\n", encoding="utf-8")

    # Extract exact configured compiler & linker flags from meson's spirv2nir target.
    ninja = shutil.which("ninja") or "ninja"
    commands = subprocess.run(
        [ninja, "-t", "commands", "src/compiler/spirv/spirv2nir"],
        cwd=meson_build,
        check=True,
        capture_output=True,
        text=True,
    ).stdout
    cc_cmd = next(
        shlex.split(line)
        for line in commands.splitlines()
        if "spirv2nir.c.o" in line and "-c" in shlex.split(line)
    )
    ld_cmd = next(
        shlex.split(line)
        for line in commands.splitlines()
        if "spirv2nir.c.o" in line and "-c" not in shlex.split(line)
    )
    raw_cc = [
        f
        for f in cc_cmd[: cc_cmd.index("-MD")]
        if f not in ("-Werror", "-Werror=pointer-arith", "-Werror=gnu-empty-initializer", "-Wgnu-pointer-arith")
    ]
    cc_flags: list[str] = []
    i = 0
    while i < len(raw_cc):
        tok = raw_cc[i]
        if tok == "-I" and i + 1 < len(raw_cc):
            p = Path(raw_cc[i + 1])
            cc_flags.extend(["-I", str(p if p.is_absolute() else (meson_build / p).resolve())])
            i += 2
        elif tok.startswith("-I") and len(tok) > 2:
            p = Path(tok[2:])
            cc_flags.append("-I" + str(p if p.is_absolute() else (meson_build / p).resolve()))
            i += 1
        else:
            cc_flags.append(tok)
            i += 1

    ld_extra: list[str] = []
    for tok in ld_cmd:
        if (
            "SPIRV" in tok
            or tok.startswith("-L")
            or tok.startswith("-Wl,-rpath")
            or tok in ("-lc++", "-lstdc++", "-lz", "-lm", "-pthread", "-lzstd")
        ):
            ld_extra.append(tok)

    libs = [
        mesa_cache / "libg7_aurora_agx.a",
        meson_build / "src/compiler/spirv/libvtn.a",
        meson_build / "src/compiler/nir/libnir.a",
        meson_build / "src/compiler/libcompiler.a",
        meson_build / "src/util/libmesa_util.a",
        meson_build / "src/util/libmesa_util_simd.a",
        meson_build / "src/util/blake3/libblake3.a",
        meson_build / "src/c11/impl/libmesa_util_c11.a",
    ]
    for lib in libs:
        if not lib.is_file():
            raise RuntimeError(f"Missing Mesa archive {lib} in {mesa_cache}")

    cmd = [
        *cc_flags,
        "-Wno-unused-parameter",
        "-DG7_MESA_STANDALONE_NO_LIBAGX=1",
        f"-DG7_MESA_TIB_X_ALPHA_ONE={has_x_alpha}",
        f"-I{work_dir}",
        f"-I{agx_gen}",
        f"-I{agx_gen / 'aurora' / 'genxml'}",
        f"-I{mesa_src / 'src' / 'aurora' / 'compiler'}",
        f"-I{mesa_src / 'src' / 'aurora' / 'isa'}",
        f"-I{mesa_src / 'src' / 'aurora' / 'lib'}",
        f"-I{mesa_src / 'src' / 'aurora' / 'layout'}",
        str(src_c),
        *[str(lib) for lib in libs],
        *ld_extra,
        "-lm",
        "-lz",
        "-lpthread",
        "-o",
        str(bin_path),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"Failed to compile g7_r3d_bundle_compiler:\n{res.stderr}")
    return bin_path


def compile_glsl_to_spv(name: str, stage: str, src: str, work_dir: Path) -> Path:
    glsl_path = work_dir / f"{name}.{stage}"
    spv_path = work_dir / f"{name}.spv"
    glsl_path.write_text(src, encoding="utf-8")
    subprocess.run(
        ["glslangValidator", "-V", "--target-env", "vulkan1.2", "-S", stage, str(glsl_path), "-o", str(spv_path)],
        check=True,
        capture_output=True,
        text=True,
    )
    subprocess.run(
        ["spirv-val", "--target-env", "vulkan1.2", str(spv_path)],
        check=True,
        capture_output=True,
        text=True,
    )
    return spv_path


def fmt_byte_array(var_name: str, data: bytes) -> str:
    lines = [f"static const uint8_t {var_name}[{max(len(data), 1)}] = {{"]
    if not data:
        lines.append("    0x00u")
    else:
        for i in range(0, len(data), 16):
            chunk = data[i : i + 16]
            row = ", ".join(f"0x{b:02x}u" for b in chunk)
            comma = "," if (i + 16) < len(data) else ""
            lines.append(f"    {row}{comma}")
    lines.append("};")
    return "\n".join(lines)


def fmt_sha256_init(digest: bytes) -> str:
    parts = [f"0x{b:02x}u" for b in digest]
    return "{ " + ", ".join(parts[:16]) + ",\n      " + ", ".join(parts[16:]) + " }"


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate Glass7 Render3D v2 AGX3B shader bundle header.")
    ap.add_argument("--mesa-src", type=Path, default=DEFAULT_MESA_SRC)
    ap.add_argument("--mesa-cache", type=Path, default=DEFAULT_MESA_CACHE)
    ap.add_argument("--work-dir", type=Path, default=DEFAULT_WORK_DIR)
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT_H)
    args = ap.parse_args()

    args.work_dir.mkdir(parents=True, exist_ok=True)
    ensure_mesa_cache(args.mesa_src, args.mesa_cache)
    compiler_bin = build_bundle_compiler(args.mesa_src, args.mesa_cache, args.work_dir)

    # 1. Compile all GLSL shaders to validated Vulkan 1.2 SPIR-V
    spv_paths: dict[str, Path] = {}
    for name, (stage, src) in SHADERS_GLSL.items():
        spv_paths[name] = compile_glsl_to_spv(name, stage, src, args.work_dir)

    # 2. Extract exact D3D9 shader bytecode SHA-256 keys from source headers/benchmarks
    d3dprobe_h = GLASS7_ROOT / "tools" / "d3dprobe" / "g7d3d_abi.h"
    bench_c = GLASS7_ROOT / "drivers" / "graphics" / "wddm" / "g73d_bench.c"

    pinned_specs = [
        # (name, stage: 0=VS/1=PS, source_file, array_symbol, default_pair_name)
        ("g7d3d_vs20",     0, d3dprobe_h, "g7d3d_vs20_bytecode", "g7d3d_20"),
        ("g7d3d_ps20",     1, d3dprobe_h, "g7d3d_ps20_bytecode", "g7d3d_20"),
        ("g_vs20_cube",    0, bench_c,    "g_vs20_cube",         "bench_cube"),
        ("g_vs20_col",     0, bench_c,    "g_vs20_col",          "bench_col"),
        ("g_ps20_tint",    1, bench_c,    "g_ps20_tint",         "bench_col"),
        ("g_vs20_tex",     0, bench_c,    "g_vs20_tex",          "bench_multitex"),
        ("g_ps20_multitex",1, bench_c,    "g_ps20_multitex",     "bench_multitex"),
        ("g_ps20_cubemap", 1, bench_c,    "g_ps20_cubemap",      "bench_cubemap"),
        ("g_vs30_dyn",     0, bench_c,    "g_vs30_dyn",          "bench_sm3_dyn"),
        ("g_ps30_dyn",     1, bench_c,    "g_ps30_dyn",          "bench_sm3_dyn"),
    ]
    pinned_bc: dict[str, dict] = {}
    for name, stage, fpath, sym, pair_name in pinned_specs:
        words = extract_c_u32_array(fpath, sym)
        sha, nbytes = bytecode_sha256(words)
        pinned_bc[name] = {
            "name": name,
            "stage": stage,
            "d3d9_ver": words[0],
            "bc_sha256": sha,
            "bc_bytes": nbytes,
            "pair_name": pair_name,
        }

    # 3. Assign deterministic 16 KiB-aligned canonical USC code slots & 1 KiB IOTO slots
    #    inside G7_3D_USC_CODE_VA (2 MiB) and G7_3D_IOTO_VA (256 KiB).
    #    Matches g7_render3d.h:
    #      BG_CLEAR  IOTO = 0x0000
    #      EOT_STORE IOTO = 0x0400
    #      BG_LOAD   IOTO = 0x0800
    #      PROG_BASE IOTO = 0x1000 + idx * 0x400
    usc_slot_order = [
        "bg_clear", "bg_load", "eot_store",
        "partial_clear_vs", "partial_clear_fs",
        "ffp_vs", "ffp_ps",
        "g7d3d_vs20", "g7d3d_ps20",
        "g_vs20_cube", "g_vs20_col", "g_ps20_tint",
        "g_vs20_tex", "g_ps20_multitex", "g_ps20_cubemap",
        "g_vs30_dyn", "g_ps30_dyn",
        "ffp_col_vs", "ffp_col_ps",
        "ffp_tex_vs", "ffp_tex_ps",
    ]
    usc_offsets = {name: i * 0x4000 for i, name in enumerate(usc_slot_order)}
    ioto_offsets = {
        "bg_clear": 0x0000,
        "eot_store": 0x0400,
        "bg_load": 0x0800,
    }
    prog_slot = 0
    for name in usc_slot_order:
        if name not in ioto_offsets:
            ioto_offsets[name] = 0x1000 + prog_slot * 0x400
            prog_slot += 1

    # 4. Run Mesa G15C compiler for BG clear, BG load, EOT store
    def run_compiler(argv: list[str]) -> str:
        res = subprocess.run(argv, capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(f"Command failed ({res.returncode}): {' '.join(argv)}\nSTDERR:\n{res.stderr}\nSTDOUT:\n{res.stdout}")
        return res.stdout

    blobs: dict[str, dict] = {}
    for cmd_name in ("bg_clear", "bg_load", "eot_store"):
        stdout = run_compiler(
            [str(compiler_bin), cmd_name, str(args.work_dir),
             hex(usc_offsets[cmd_name]), hex(ioto_offsets[cmd_name])]
        )
        info = json.loads(stdout.strip())
        info["canonical_usc_off"] = usc_offsets[cmd_name]
        info["canonical_ioto_off"] = ioto_offsets[cmd_name]
        info["code_bytes_data"] = (args.work_dir / f"{cmd_name}.code.bin").read_bytes()
        info["ioto_bytes_data"] = (args.work_dir / f"{cmd_name}.ioto.bin").read_bytes()
        info["rodata_bytes_data"] = b""
        blobs[cmd_name] = info

    # 5. Compile & link all 10 VS+PS pairs
    pair_specs = [
        # (pair_name, vs_name, fs_name, require_epilogue)
        ("partial_clear", "partial_clear_vs", "partial_clear_fs", 0),
        ("ffp",           "ffp_vs",           "ffp_ps",           1),
        ("g7d3d_20",      "g7d3d_vs20",       "g7d3d_ps20",       1),
        ("bench_cube",    "g_vs20_cube",      "g_ps20_tint",      1),
        ("bench_col",     "g_vs20_col",       "g_ps20_tint",      1),
        ("bench_multitex","g_vs20_tex",       "g_ps20_multitex",  1),
        ("bench_cubemap", "g_vs20_tex",       "g_ps20_cubemap",   1),
        ("bench_sm3_dyn", "g_vs30_dyn",       "g_ps30_dyn",       1),
        ("ffp_col",       "ffp_col_vs",       "ffp_col_ps",       1),
        ("ffp_tex",       "ffp_tex_vs",       "ffp_tex_ps",       1),
    ]
    pairs: dict[str, dict] = {}
    for pair_name, vs_name, fs_name, req_epi in pair_specs:
        stdout = run_compiler(
            [
                str(compiler_bin), "pair", pair_name,
                vs_name, str(spv_paths[vs_name]), hex(usc_offsets[vs_name]), hex(ioto_offsets[vs_name]),
                fs_name, str(spv_paths[fs_name]), hex(usc_offsets[fs_name]), hex(ioto_offsets[fs_name]),
                str(req_epi), str(args.work_dir),
            ]
        )
        res = json.loads(stdout.strip())
        for stage_key, sname in (("vs", vs_name), ("fs", fs_name)):
            sinfo = res[stage_key]
            sinfo["canonical_usc_off"] = usc_offsets[sname]
            sinfo["canonical_ioto_off"] = ioto_offsets[sname]
            sinfo["code_bytes_data"] = (args.work_dir / f"{sname}.code.bin").read_bytes()
            sinfo["ioto_bytes_data"] = (args.work_dir / f"{sname}.ioto.bin").read_bytes()
            ro_path = args.work_dir / f"{sname}.rodata.bin"
            sinfo["rodata_bytes_data"] = ro_path.read_bytes() if (sinfo.get("rodata_bytes", 0) > 0 and ro_path.is_file()) else b""
            blobs[sname] = sinfo

        vit_path = args.work_dir / f"{pair_name}.vit.bin"
        link = res["link"]
        link["vit_bytes_data"] = vit_path.read_bytes() if (link["vit_bytes"] > 0 and vit_path.is_file()) else b""
        link["vs_name"] = vs_name
        link["fs_name"] = fs_name
        pairs[pair_name] = link

    # 6. Emit clean freestanding firmware/agx/render/g7_render3d_shaders.h
    out_lines: list[str] = []
    out_lines.append("/* SPDX-License-Identifier: MIT */")
    out_lines.append("/*")
    out_lines.append(" * AUTO-GENERATED by tools/agx-shaders/gen_render3d_bundle.py")
    out_lines.append(" * Target: Apple Silicon G15C (T6031 / AGX3B / HAL200) via Aurora Mesa.")
    out_lines.append(" * STRICT FREESTANDING C11: ZERO float/double, ZERO libc headers.")
    out_lines.append(" * Every shader container uses hardware-authentic 0x340 lead + 0x3c0 entry,")
    out_lines.append(" * verified via agx3b_disassemble_instr() with 0 errors and 0 0x100000000 loads.")
    out_lines.append(" */")
    out_lines.append("#ifndef G7_RENDER3D_SHADERS_H")
    out_lines.append("#define G7_RENDER3D_SHADERS_H")
    out_lines.append("")
    out_lines.append("#include <stddef.h>")
    out_lines.append("#include <stdint.h>")
    out_lines.append("")
    out_lines.append("#define G7_R3D_SHADER_CONTAINER_LEAD   UINT32_C(0x340)")
    out_lines.append("#define G7_R3D_SHADER_ENTRY_OFFSET     UINT32_C(0x3c0)")
    out_lines.append("#define G7_R3D_SHADER_STOP_WORD        UINT32_C(0x0000000e)")
    out_lines.append("")
    out_lines.append("/* g7_r3d_shader_blob_t::fs_flags bits */")
    out_lines.append("#define G7_R3D_SH_FLAG_WRITES_MASK     (UINT32_C(1) << 0)")
    out_lines.append("#define G7_R3D_SH_FLAG_READS_TIB       (UINT32_C(1) << 1)")
    out_lines.append("#define G7_R3D_SH_FLAG_USES_TXF        (UINT32_C(1) << 2)")
    out_lines.append("#define G7_R3D_SH_FLAG_USES_SMP_HEAP   (UINT32_C(1) << 3)")
    out_lines.append("#define G7_R3D_SH_FLAG_EARLY_TESTS     (UINT32_C(1) << 4)")
    out_lines.append("#define G7_R3D_SH_FLAG_NO_TRI_MERGE    (UINT32_C(1) << 5)")
    out_lines.append("")
    out_lines.append("typedef struct g7_r3d_shader_blob {")
    out_lines.append("    const char    *name;")
    out_lines.append("    const uint8_t *code;")
    out_lines.append("    uint32_t       entry_off;")
    out_lines.append("    uint32_t       size;")
    out_lines.append("    uint32_t       main_bytes;")
    out_lines.append("    uint32_t       instr_count;")
    out_lines.append("    uint32_t       reg_count;")
    out_lines.append("    uint32_t       staging_halfs;")
    out_lines.append("    uint32_t       output_count;")
    out_lines.append("    uint32_t       uvs_user_size;")
    out_lines.append("    uint32_t       vs_osel;")
    out_lines.append("    uint32_t       fs_cf_bindings;")
    out_lines.append("    uint32_t       fs_reads_z;")
    out_lines.append("    uint32_t       fs_flags;")
    out_lines.append("    uint32_t       colour_classes;")
    out_lines.append("    uint32_t       sampled_mask;")
    out_lines.append("    const uint8_t *ioto;")
    out_lines.append("    uint32_t       ioto_bytes;")
    out_lines.append("    uint32_t       ioto_patch_off;")
    out_lines.append("    uint16_t       ioto_patch_half;")
    out_lines.append("    uint16_t       reserved_halfs;")
    out_lines.append("    uint32_t       ioto_has_patch;")
    out_lines.append("    uint32_t       canonical_usc_off;")
    out_lines.append("    uint32_t       canonical_ioto_off;")
    out_lines.append("    uint64_t       rsrc_spec;")
    out_lines.append("    const uint8_t *rodata;")
    out_lines.append("    uint32_t       rodata_bytes;")
    out_lines.append("    uint8_t        sha256[32];")
    out_lines.append("} g7_r3d_shader_blob_t;")
    out_lines.append("")
    out_lines.append("typedef struct g7_r3d_pinned_shader {")
    out_lines.append("    const char                 *name;")
    out_lines.append("    uint32_t                    stage;        /* 0 = VS, 1 = PS */")
    out_lines.append("    uint32_t                    d3d9_ver;")
    out_lines.append("    uint32_t                    bc_bytes;")
    out_lines.append("    uint8_t                     bc_sha256[32];")
    out_lines.append("    const g7_r3d_shader_blob_t *blob;")
    out_lines.append("    uint32_t                    vdm_state_words[7];")
    out_lines.append("    uint32_t                    counts_32;")
    out_lines.append("    uint32_t                    counts_16;")
    out_lines.append("    const uint8_t              *vit;")
    out_lines.append("    uint32_t                    vit_bytes;")
    out_lines.append("} g7_r3d_pinned_shader_t;")
    out_lines.append("")
    out_lines.append("typedef struct g7_r3d_linked_pair {")
    out_lines.append("    const char                 *name;")
    out_lines.append("    const g7_r3d_shader_blob_t *vs;")
    out_lines.append("    const g7_r3d_shader_blob_t *fs;")
    out_lines.append("    const uint8_t              *vit;")
    out_lines.append("    uint32_t                    vit_bytes;")
    out_lines.append("    uint32_t                    counts_32;")
    out_lines.append("    uint32_t                    counts_16;")
    out_lines.append("    uint32_t                    fs_fragment_control;")
    out_lines.append("    uint32_t                    vdm_state_words[7];")
    out_lines.append("} g7_r3d_linked_pair_t;")
    out_lines.append("")

    # Emit static byte arrays + g7_r3d_sh_<name> descriptor structs for all 21 shaders
    for sname in usc_slot_order:
        b = blobs[sname]
        code_bytes = b["code_bytes_data"]
        ioto_bytes = b["ioto_bytes_data"]
        ro_bytes = b["rodata_bytes_data"]
        sha = hashlib.sha256(code_bytes).digest()

        out_lines.append(f"/* ---- Shader: {sname} (AGX3B {b['main_bytes']}B, {b['instr_count']} insns, {b['reg_count']} GPRs) ---- */")
        out_lines.append(fmt_byte_array(f"g7_r3d_sh_{sname}_code", code_bytes))
        out_lines.append(fmt_byte_array(f"g7_r3d_sh_{sname}_ioto", ioto_bytes))
        if ro_bytes:
            out_lines.append(fmt_byte_array(f"g7_r3d_sh_{sname}_rodata", ro_bytes))
        out_lines.append("")
        rsrc_spec = int(b.get("rsrc_spec", "0x0"), 0) if isinstance(b.get("rsrc_spec"), str) else int(b.get("rsrc_spec", 0))
        vs_osel = int(b.get("vs_osel", "0x0"), 0) if isinstance(b.get("vs_osel"), str) else int(b.get("vs_osel", 0))
        out_lines.append(f"static const g7_r3d_shader_blob_t g7_r3d_sh_{sname} = {{")
        out_lines.append(f"    \"{sname}\",")
        out_lines.append(f"    g7_r3d_sh_{sname}_code,")
        out_lines.append(f"    UINT32_C(0x{b['entry_off']:x}),")
        out_lines.append(f"    UINT32_C({len(code_bytes)}),")
        out_lines.append(f"    UINT32_C({b['main_bytes']}),")
        out_lines.append(f"    UINT32_C({b['instr_count']}),")
        out_lines.append(f"    UINT32_C({b['reg_count']}),")
        out_lines.append(f"    UINT32_C({b['staging_halfs']}),")
        out_lines.append(f"    UINT32_C({b['output_count']}),")
        out_lines.append(f"    UINT32_C({b.get('uvs_user_size', 0)}),")
        out_lines.append(f"    UINT32_C(0x{vs_osel:08x}),")
        out_lines.append(f"    UINT32_C({b.get('fs_cf_bindings', 0)}),")
        out_lines.append(f"    UINT32_C({b.get('fs_reads_z', 0)}),")
        out_lines.append(f"    UINT32_C(0x{b.get('fs_flags', 0):x}),")
        out_lines.append(f"    UINT32_C({b.get('colour_classes', 1)}),")
        out_lines.append(f"    UINT32_C(0x{b.get('sampled_mask', 0):x}),")
        out_lines.append(f"    g7_r3d_sh_{sname}_ioto,")
        out_lines.append(f"    UINT32_C({len(ioto_bytes)}),")
        out_lines.append(f"    UINT32_C({b['ioto_patch_off']}),")
        out_lines.append(f"    UINT16_C({b['ioto_patch_half']}),")
        out_lines.append(f"    UINT16_C({b['reserved_halfs']}),")
        out_lines.append(f"    UINT32_C({b.get('ioto_has_patch', 0)}),")
        out_lines.append(f"    UINT32_C(0x{b['canonical_usc_off']:x}),")
        out_lines.append(f"    UINT32_C(0x{b['canonical_ioto_off']:x}),")
        out_lines.append(f"    UINT64_C(0x{rsrc_spec:016x}),")
        out_lines.append(f"    {f'g7_r3d_sh_{sname}_rodata' if ro_bytes else 'NULL'},")
        out_lines.append(f"    UINT32_C({len(ro_bytes)}),")
        out_lines.append(f"    {fmt_sha256_init(sha)}")
        out_lines.append("};")
        out_lines.append("")

    # Emit linked pair VIT arrays
    for pair_name, _, _, _ in pair_specs:
        link = pairs[pair_name]
        if link["vit_bytes_data"]:
            out_lines.append(fmt_byte_array(f"g7_r3d_pair_{pair_name}_vit", link["vit_bytes_data"]))
            out_lines.append("")

    # Emit g7_r3d_linked_pairs[]
    out_lines.append(f"#define G7_R3D_LINKED_PAIR_COUNT {len(pair_specs)}u")
    out_lines.append(f"static const g7_r3d_linked_pair_t g7_r3d_linked_pairs[{len(pair_specs)}] = {{")
    for idx, (pair_name, vs_name, fs_name, _) in enumerate(pair_specs):
        link = pairs[pair_name]
        vdm_str = ", ".join(f"UINT32_C({w})" for w in link["vdm_state_words"])
        vit_sym = f"g7_r3d_pair_{pair_name}_vit" if link["vit_bytes_data"] else "NULL"
        comma = "," if idx + 1 < len(pair_specs) else ""
        out_lines.append(f"    {{ \"{pair_name}\", &g7_r3d_sh_{vs_name}, &g7_r3d_sh_{fs_name},")
        out_lines.append(f"      {vit_sym}, UINT32_C({link['vit_bytes']}),")
        out_lines.append(f"      UINT32_C({link['counts_32']}), UINT32_C({link['counts_16']}),")
        out_lines.append(f"      UINT32_C({link['fs_fragment_control']}),")
        out_lines.append(f"      {{ {vdm_str} }} }}{comma}")
    out_lines.append("};")
    out_lines.append("")

    # Emit g7_r3d_pinned_shaders[] (all 10 SM 2.0 / SM 3.0 pinned shaders keyed by bytecode SHA-256)
    out_lines.append(f"#define G7_R3D_PINNED_SHADER_COUNT {len(pinned_specs)}u")
    out_lines.append(f"static const g7_r3d_pinned_shader_t g7_r3d_pinned_shaders[{len(pinned_specs)}] = {{")
    for idx, (name, stage, _, _, pair_name) in enumerate(pinned_specs):
        p = pinned_bc[name]
        link = pairs[pair_name]
        vdm_str = ", ".join(f"UINT32_C({w})" for w in link["vdm_state_words"])
        vit_sym = f"g7_r3d_pair_{pair_name}_vit" if link["vit_bytes_data"] else "NULL"
        comma = "," if idx + 1 < len(pinned_specs) else ""
        out_lines.append(f"    {{ \"{name}\", UINT32_C({stage}), UINT32_C(0x{p['d3d9_ver']:08x}), UINT32_C({p['bc_bytes']}),")
        out_lines.append(f"      {fmt_sha256_init(p['bc_sha256'])},")
        out_lines.append(f"      &g7_r3d_sh_{name},")
        out_lines.append(f"      {{ {vdm_str} }},")
        out_lines.append(f"      UINT32_C({link['counts_32']}), UINT32_C({link['counts_16']}),")
        out_lines.append(f"      {vit_sym}, UINT32_C({link['vit_bytes']}) }}{comma}")
    out_lines.append("};")
    out_lines.append("")

    # Emit compact freestanding lookup helper (pure integer, zero libc!)
    out_lines.append("static inline const g7_r3d_pinned_shader_t *g7_r3d_find_pinned_shader(")
    out_lines.append("    const uint8_t bc_sha256[32], uint32_t stage)")
    out_lines.append("{")
    out_lines.append("    uint32_t i, j;")
    out_lines.append("    if (bc_sha256 == NULL)")
    out_lines.append("        return NULL;")
    out_lines.append("    for (i = 0u; i < G7_R3D_PINNED_SHADER_COUNT; ++i) {")
    out_lines.append("        uint32_t diff = 0u;")
    out_lines.append("        if (g7_r3d_pinned_shaders[i].stage != stage)")
    out_lines.append("            continue;")
    out_lines.append("        for (j = 0u; j < 32u; ++j)")
    out_lines.append("            diff |= (uint32_t)(g7_r3d_pinned_shaders[i].bc_sha256[j] ^ bc_sha256[j]);")
    out_lines.append("        if (diff == 0u)")
    out_lines.append("            return &g7_r3d_pinned_shaders[i];")
    out_lines.append("    }")
    out_lines.append("    return NULL;")
    out_lines.append("}")
    out_lines.append("")
    out_lines.append("#endif /* G7_RENDER3D_SHADERS_H */")
    out_lines.append("")

    header_text = "\n".join(out_lines)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(header_text, encoding="utf-8")
    out_sha = hashlib.sha256(header_text.encode("utf-8")).hexdigest()

    # Summary JSON in work_dir
    summary = {
        "out_header": str(args.out),
        "out_sha256": out_sha,
        "shader_count": len(usc_slot_order),
        "pinned_count": len(pinned_specs),
        "pair_count": len(pair_specs),
        "shaders": {
            s: {
                "size": len(blobs[s]["code_bytes_data"]),
                "main_bytes": blobs[s]["main_bytes"],
                "instr_count": blobs[s]["instr_count"],
                "reg_count": blobs[s]["reg_count"],
                "ioto_bytes": len(blobs[s]["ioto_bytes_data"]),
                "ioto_patch_off": blobs[s]["ioto_patch_off"],
                "ioto_patch_half": blobs[s]["ioto_patch_half"],
                "has_lldcol": blobs[s].get("has_lldcol", 0),
                "has_lstcol": blobs[s].get("has_lstcol", 0),
                "has_movmsk": blobs[s].get("has_movmsk", 0),
                "has_smp": blobs[s].get("has_smp", 0),
                "has_txf": blobs[s].get("has_txf", 0),
            }
            for s in usc_slot_order
        },
    }
    (args.work_dir / "bundle_summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(f"OK generated {args.out} ({len(usc_slot_order)} shaders, {len(pinned_specs)} pinned, SHA-256={out_sha})")
    for s in usc_slot_order:
        b = blobs[s]
        print(f"  {s:18s}: code={len(b['code_bytes_data']):5d}B main={b['main_bytes']:4d}B "
              f"insns={b['instr_count']:3d} gprs={b['reg_count']:2d} "
              f"ioto={len(b['ioto_bytes_data']):3d}B patch={b.get('ioto_has_patch',0)}:{b['ioto_patch_off']}@{b['ioto_patch_half']} "
              f"rodata={len(b['rodata_bytes_data'])}B")
    return 0


if __name__ == "__main__":
    sys.exit(main())
