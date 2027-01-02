#!/usr/bin/env python3
"""
Host E2E Verifier for Glass7 Render3D v2 AGX3B Shader Bundle & Freestanding Runtime
SM 2.0 -> AGX3B Compiler.

Verifies:
  1. Every build-time shader in firmware/agx/render/g7_render3d_shaders.h (21 shaders,
     10 pinned SM 2.0/3.0 entries, 10 linked pairs):
       - Disassembled through Mesa's agx3b_disassemble_instr() -> 0 decode errors
       - 0 forbidden 0x100000000 zero-page loads
       - Hardware-authentic 0x340 lead, 0x3c0 entry, 0x0000000e stop, zero tail
       - Exact SHA-256 attestation of both code containers and pinned D3D9 bytecodes
       - Required native ops present (lldcol, lstcol, movmsk, smp)
       - Exact IOTO LDIMM64 patch-site verification
  2. Runtime freestanding SM 2.0 -> AGX3B compiler (g7_3d_agx3b_emit.c + g7_3d_agx_shader.c):
       - Compiles g7d3d_vs20/ps20 + all 6 SM 2.0 g73d_bench shaders + full opcode-coverage
         VS & PS shaders (all 24 straight-line SM 2.0 opcodes, modifiers, swizzles, _sat,
         texld 2D/Cube, texkill, D3DCOLOR)
       - Disassembles every emitted AGX3B container via agx3b_disassemble_instr() ->
         0 decode errors, 0 0x100000000 loads, required ops verified
       - Exercises 64-entry SHA-256 LRU cache (NIST SHA-256 vectors, hits, key separation,
         eviction of oldest LRU entry)
       - Exercises structured adversarial + 600 deterministic fuzz bytecode streams ->
         100% clean soft-reject (< 0) on malformed/unsupported inputs, 0 crashes
  3. Freestanding ARM64 Windows COFF Audit:
       - Compiles g7_3d_agx3b_emit.c, g7_3d_agx_shader.c, and a TU using g7_render3d_shaders.h
         with clang --target=aarch64-unknown-windows -ffreestanding -fno-builtin
         -mstrict-align -mgeneral-regs-only -O2 -Wall -Werror
       - Audits via llvm-nm and llvm-objdump -d:
           * 0 _fltused
           * 0 __chkstk
           * 0 undefined libc symbols
           * 0 FP/NEON instructions
           * max stack frame < 2048 bytes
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

GLASS7_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_MESA_SRC = GLASS7_ROOT.parent / "mesa"
DEFAULT_MESA_CACHE = Path(tempfile.gettempdir()) / "g7_r3d_mesa_cache"
DEFAULT_WORK_DIR = Path(tempfile.gettempdir()) / "g7_r3d_shader_verify"

LLVM_BIN = Path("/opt/homebrew/opt/llvm/bin")


VERIFY_HOST_C = r"""/* SPDX-License-Identifier: MIT */
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/bitset.h"
#include "disasm.h"

#include "g7_render3d_shaders.h"
#include "g7_3d_agx3b_emit.h"
#include "g7_3d_agx_shader.h"

/* Include exact D3D9 bytecode definitions from Glass7 sources! */
#define G7D3D_PROGRAMS_ONLY 1
#include "g7d3d_abi.h"

/* Bench SM 2.0 & SM 3.0 bytecodes (identical to drivers/graphics/wddm/g73d_bench.c) */
static const uint32_t g_vs20_cube[] = {
    0xFFFE0200u,
    0x0200001Fu, 0x80000000u, 0x900F0000u,
    0x0200001Fu, 0x80000003u, 0x900F0001u,
    0x0200001Fu, 0x8000000Au, 0x900F0002u,
    0x03000009u, 0xC0010000u, 0x90E40000u, 0xA0E40000u,
    0x03000009u, 0xC0020000u, 0x90E40000u, 0xA0E40001u,
    0x03000009u, 0xC0040000u, 0x90E40000u, 0xA0E40002u,
    0x03000009u, 0xC0080000u, 0x90E40000u, 0xA0E40003u,
    0x03000008u, 0x80010000u, 0x90E40001u, 0xA0E40004u,
    0x0300000Bu, 0x80010000u, 0x80000000u, 0xA0000005u,
    0x04000004u, 0x80010000u, 0x80000000u, 0xA0AA0005u, 0xA0550005u,
    0x03000005u, 0x80070001u, 0x90E40002u, 0x80000000u,
    0x02000001u, 0x80080001u, 0x90FF0002u,
    0x02000001u, 0xD00F0000u, 0x80E40001u,
    0x0000FFFFu
};

static const uint32_t g_vs20_col[] = {
    0xFFFE0200u,
    0x0200001Fu, 0x80000000u, 0x900F0000u,
    0x0200001Fu, 0x8000000Au, 0x900F0001u,
    0x03000005u, 0x800F0000u, 0x90E40000u, 0xA0E40000u,
    0x03000002u, 0xC00F0000u, 0x80E40000u, 0xA0E40001u,
    0x02000001u, 0xD00F0000u, 0x90E40001u,
    0x0000FFFFu
};

static const uint32_t g_ps20_tint[] = {
    0xFFFF0200u,
    0x0200001Fu, 0x80000000u, 0x900F0000u,
    0x03000005u, 0x800F0000u, 0x90E40000u, 0xA0E40000u,
    0x03000002u, 0x800F0000u, 0x80E40000u, 0xA0E40001u,
    0x02000001u, 0x800F0800u, 0x80E40000u,
    0x0000FFFFu
};

static const uint32_t g_vs20_tex[] = {
    0xFFFE0200u,
    0x0200001Fu, 0x80000000u, 0x900F0000u,
    0x0200001Fu, 0x80000005u, 0x900F0001u,
    0x02000001u, 0xC00F0000u, 0x90E40000u,
    0x02000001u, 0xE00F0000u, 0x90E40001u,
    0x0000FFFFu
};

static const uint32_t g_ps20_multitex[] = {
    0xFFFF0200u,
    0x0200001Fu, 0x80000000u, 0xB0030000u,
    0x0200001Fu, 0x90000000u, 0xA00F0800u,
    0x0200001Fu, 0x90000000u, 0xA00F0801u,
    0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u,
    0x03000042u, 0x800F0001u, 0xB0E40000u, 0xA0E40801u,
    0x04000012u, 0x800F0002u, 0xA0E40000u, 0x80E40000u, 0x80E40001u,
    0x02000001u, 0x800F0800u, 0x80E40002u,
    0x0000FFFFu
};

static const uint32_t g_ps20_cubemap[] = {
    0xFFFF0200u,
    0x0200001Fu, 0x80000000u, 0xB0070000u,
    0x0200001Fu, 0x98000000u, 0xA00F0800u,
    0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u,
    0x02000001u, 0x800F0800u, 0x80E40000u,
    0x0000FFFFu
};

static const uint32_t g_vs30_dyn[] = {
    0xFFFE0300u,
    0x0200001Fu, 0x80000000u, 0x900F0000u,
    0x0200001Fu, 0x8000000Au, 0x900F0001u,
    0x0200001Fu, 0x80000000u, 0xE00F0000u,
    0x0200001Fu, 0x8000000Au, 0xE00F0001u,
    0x03000005u, 0x800F0000u, 0x90E40000u, 0xA0E40000u,
    0x03000002u, 0xE00F0000u, 0x80E40000u, 0xA0E40001u,
    0x02000001u, 0xE00F0001u, 0x90E40001u,
    0x0000FFFFu
};

static const uint32_t g_ps30_dyn[] = {
    0xFFFF0300u,
    0x0200001Fu, 0x8000000Au, 0x900F0000u,
    0x03000005u, 0x800F0000u, 0x90E40000u, 0xA0E40000u,
    0x03000002u, 0x800F0000u, 0x80E40000u, 0xA0E40001u,
    0x02000001u, 0x800F0800u, 0x80E40000u,
    0x0000FFFFu
};

/* Comprehensive SM 2.0 VS exercising ALL arithmetic/unary/comparison/def/comment/sat/neg/abs/swizzle */
static const uint32_t g_synth_vs20_allops[] = {
    0xFFFE0200u,
    0x0002FFFEu, 0xDEADBEEFu, 0xCAFEBABEu, /* 2-word comment */
    0x00000000u,                           /* nop */
    0x0200001Fu, 0x80000000u, 0x900F0000u, /* dcl_position v0 */
    0x0200001Fu, 0x8000000Au, 0x900F0001u, /* dcl_color    v1 */
    0x0200001Fu, 0x8001000Au, 0x900F0002u, /* dcl_color1   v2 (D3DCOLOR specular) */
    0x05000051u, 0xA00F000Au, 0x3F800000u, 0x3F000000u, 0x3E800000u, 0x00000000u, /* def c10 */
    0x02000001u, 0x800F0000u, 0x90E40000u, /* mov r0, v0 */
    0x03000002u, 0x800F0001u, 0x81E40000u, 0xABE4000Au, /* add r1, -r0, |c10| */
    0x03000003u, 0x801F0002u, 0x80E40001u, 0x9CE40001u, /* sub_sat r2, r1, -|v1| */
    0x03000005u, 0x800F0003u, 0x801B0002u, 0xA0E40000u, /* mul r3, r2.wzyx, c0 */
    0x04000004u, 0x800F0003u, 0x80E40003u, 0x80E40001u, 0x80E40002u, /* mad r3, r3, r1, r2 */
    0x03000008u, 0x80010004u, 0x80E40003u, 0x90E40001u, /* dp3 r4.x, r3, v1 */
    0x03000009u, 0x80020004u, 0x80E40003u, 0xA0E40001u, /* dp4 r4.y, r3, c1 */
    0x04000059u, 0x80040004u, 0x80E40003u, 0x80E40001u, 0xA000000Au, /* dp2add r4.z, r3, r1, c10.x */
    0x02000006u, 0x80080004u, 0x80000004u, /* rcp r4.w, r4.x */
    0x02000007u, 0x80010005u, 0x80550004u, /* rsq r5.x, r4.y */
    0x02000013u, 0x800F0005u, 0x80E40004u, /* frc r5, r4 */
    0x0200000Eu, 0x80020005u, 0x80000005u, /* exp r5.y, r5.x */
    0x0200000Fu, 0x80040005u, 0x80550005u, /* log r5.z, r5.y */
    0x02000023u, 0x800F0006u, 0x80E40005u, /* abs r6, r5 */
    0x0300000Au, 0x800F0006u, 0x80E40006u, 0x80E40003u, /* min r6, r6, r3 */
    0x0300000Bu, 0x800F0006u, 0x80E40006u, 0xA0E4000Au, /* max r6, r6, c10 */
    0x0300000Cu, 0x800F0007u, 0x80E40006u, 0x80E40003u, /* slt r7, r6, r3 */
    0x0300000Du, 0x800F0002u, 0x80E40006u, 0x80E40003u, /* sge r2, r6, r3 */
    0x04000058u, 0x800F0007u, 0x80E40007u, 0x80E40002u, 0x90E40002u, /* cmp r7, r7, r2, v2 */
    0x04000012u, 0x801F0007u, 0xA0E4000Au, 0x80E40007u, 0x80E40006u, /* lrp_sat r7, c10, r7, r6 */
    0x02000001u, 0xC00F0000u, 0x80E40003u, /* mov oPos, r3 */
    0x02000001u, 0xD00F0000u, 0x80E40007u, /* mov oD0, r7 */
    0x02000001u, 0xE00F0000u, 0x80E40005u, /* mov oT0, r5 */
    0x0000FFFFu
};

/* Comprehensive SM 2.0 PS exercising texld 2D + texld Cube + texkill + cmp/lrp/frc/exp/log/sat */
static const uint32_t g_synth_ps20_allops[] = {
    0xFFFF0200u,
    0x0200001Fu, 0x80000000u, 0x900F0000u, /* dcl v0 */
    0x0200001Fu, 0x80000000u, 0xB0070000u, /* dcl t0.xyz */
    0x0200001Fu, 0x90000000u, 0xA00F0800u, /* dcl_2d s0 */
    0x0200001Fu, 0x98000000u, 0xA00F0801u, /* dcl_cube s1 */
    0x05000051u, 0xA00F0005u, 0x3F000000u, 0x3F000000u, 0x3F000000u, 0x3F800000u, /* def c5 */
    0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u, /* texld r0, t0, s0 */
    0x03000042u, 0x800F0001u, 0xB0E40000u, 0xA0E40801u, /* texld r1, t0, s1 */
    0x03000003u, 0x800F0002u, 0x80E40000u, 0xA0E40005u, /* sub r2, r0, c5 */
    0x01000041u, 0x80E40002u,                           /* texkill r2 */
    0x04000012u, 0x801F0003u, 0x90E40000u, 0x80E40000u, 0x80E40001u, /* lrp_sat r3, v0, r0, r1 */
    0x04000058u, 0x800F0003u, 0x80E40002u, 0x80E40003u, 0xA0E40000u, /* cmp r3, r2, r3, c0 */
    0x02000001u, 0x800F0800u, 0x80E40003u, /* mov oC0, r3 */
    0x0000FFFFu
};

static uint32_t ld_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void patch_ioto_ldimm_ref(uint16_t dest_half, uint32_t imm, uint8_t out[8])
{
    uint64_t dest = (uint64_t)(UINT16_C(0x800c) | (((dest_half >> 1) & 0xfu) << 4)) |
                    ((uint64_t)(UINT16_C(0x0002) | ((dest_half & 1u) << 2) |
                                (((dest_half >> 5) & 3u) << 6) |
                                (((dest_half >> 7) & 1u) << 3)) << 16);
    uint64_t val  = (uint64_t)((imm & 0x7fu) << 8) |
                    ((uint64_t)(((imm >> 25) & 0x7fu) << 9) << 16) |
                    ((uint64_t)((((imm >> 7) & 0xfu) << 1) |
                                (((imm >> 11) & 3u) << 10)) << 32) |
                    ((uint64_t)(((imm >> 13) & 0xfu) |
                                (((imm >> 17) & 0xffu) << 4)) << 48);
    uint64_t w = dest | val;
    for (int i = 0; i < 8; ++i) out[i] = (uint8_t)((w >> (i * 8)) & 0xffu);
}

typedef struct {
    unsigned instrs;
    unsigned zp_hits;
    bool has_lldcol;
    bool has_lstcol;
    bool has_movmsk;
    bool has_smp;
    bool has_uvsw;
    bool has_rld;
    bool has_lddev;
    bool has_pixwait;
    bool has_pixrel;
    bool has_branch_before_interp_or_smp;
} audit_res_t;

static bool verify_agx3b_container(const char *tag, const uint8_t *code,
                                   uint32_t size, uint32_t entry_off,
                                   const char *work_dir, audit_res_t *ar)
{
    memset(ar, 0, sizeof(*ar));
    if (!code || size < 0x400u || (size & 63u) != 0u || entry_off != 0x3c0u) {
        fprintf(stderr, "FAIL [%s]: bad container size=%u entry=0x%x\n", tag, size, entry_off);
        return false;
    }
    uint32_t lead = ld_le32(code);
    uint32_t bsz  = ld_le32(code + 0x340u);
    if (lead != 0x340u) {
        fprintf(stderr, "FAIL [%s]: lead=0x%x != 0x340\n", tag, lead);
        return false;
    }
    if (bsz < 0x80u || (bsz & 63u) != 0u || 0x340u + bsz != size) {
        fprintf(stderr, "FAIL [%s]: block_size=0x%x vs total=0x%x\n", tag, bsz, size);
        return false;
    }

    char asm_path[512];
    snprintf(asm_path, sizeof(asm_path), "%s/disasm_%s.asm", work_dir, tag);
    FILE *f = fopen(asm_path, "w");
    if (!f) return false;

    const uint8_t *body = code + entry_off;
    size_t body_sz = size - entry_off;
    size_t off = 0;
    bool hit_stop = false;
    while (off < body_sz) {
        uint8_t buf[64] = {0};
        size_t avail = body_sz - off;
        if (avail > sizeof(buf)) avail = sizeof(buf);
        memcpy(buf, body + off, avail);
        fprintf(f, "%04zx: ", off);
        signed dec = agx3b_disassemble_instr((BITSET_WORD *)buf, f, (unsigned)off, avail, false);
        size_t len = dec < 0 ? (size_t)-dec : (size_t)dec;
        if (dec == 0 || len == 0 || len > avail) {
            fclose(f);
            fprintf(stderr, "FAIL [%s]: agx3b_disassemble_instr failed at +0x%zx (byte0=0x%02x)\n",
                    tag, off, body[off]);
            return false;
        }
        ar->instrs++;
        if (len == 4 && ld_le32(buf) == 0x0000000eu) {
            hit_stop = true;
            off += len;
            break;
        }
        off += len;
    }
    fclose(f);
    if (!hit_stop) {
        fprintf(stderr, "FAIL [%s]: never hit 0x0000000e stop\n", tag);
        return false;
    }
    for (size_t i = off; i < body_sz; ++i) {
        if (body[i] != 0u) {
            fprintf(stderr, "FAIL [%s]: nonzero tail byte 0x%02x at +0x%zx\n", tag, body[i], i);
            return false;
        }
    }

    FILE *rf = fopen(asm_path, "r");
    if (!rf) return false;
    char line[512];
    bool seen_branch = false;
    while (fgets(line, sizeof(line), rf)) {
        if (strstr(line, "100000000") != NULL) ar->zp_hits++;
        if (strstr(line, "lldcol")    != NULL) ar->has_lldcol = true;
        if (strstr(line, "lstcol")    != NULL) ar->has_lstcol = true;
        if (strstr(line, "movmsk")    != NULL) ar->has_movmsk = true;
        if (strstr(line, "smp")       != NULL && strstr(line, "pack_smp") == NULL) {
            ar->has_smp = true;
            if (seen_branch) ar->has_branch_before_interp_or_smp = true;
        }
        if (strstr(line, "f32interp") != NULL && seen_branch)
            ar->has_branch_before_interp_or_smp = true;
        if (strstr(line, ": bn") != NULL || strstr(line, "  bn ") != NULL || strstr(line, "\tbn ") != NULL)
            seen_branch = true;
        if (strstr(line, "uvsw")      != NULL) ar->has_uvsw = true;
        if (strstr(line, "rld")       != NULL) ar->has_rld = true;
        if (strstr(line, "lddev")     != NULL) ar->has_lddev = true;
        if (strstr(line, "pixwait")   != NULL) ar->has_pixwait = true;
        if (strstr(line, "pixrel")    != NULL) ar->has_pixrel = true;
    }
    fclose(rf);

    if (ar->zp_hits != 0u) {
        fprintf(stderr, "FAIL [%s]: %u forbidden 0x100000000 zero-page loads!\n", tag, ar->zp_hits);
        return false;
    }
    return true;
}

static uint32_t xorshift32(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <work_dir>\n", argv[0]);
        return 1;
    }
    const char *work_dir = argv[1];
    unsigned build_shaders_ok = 0;
    unsigned runtime_shaders_ok = 0;
    unsigned total_disasm_insns = 0;
    unsigned adv_rejected = 0;
    unsigned fuzz_tested = 0;
    unsigned fuzz_rejected = 0;
    unsigned fuzz_valid_disasm = 0;

    /* ---- 1. Verify NIST SHA-256 vectors on freestanding g7_3d_shader_sha256 ---- */
    {
        static const uint8_t exp_empty[32] = {
            0xe3,0xb0,0xc4,0x42,0x98,0xfc,0x1c,0x14,0x9a,0xfb,0xf4,0xc8,0x99,0x6f,0xb9,0x24,
            0x27,0xae,0x41,0xe4,0x64,0x9b,0x93,0x4c,0xa4,0x95,0x99,0x1b,0x78,0x52,0xb8,0x55
        };
        static const uint8_t exp_abc[32] = {
            0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
            0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
        };
        uint8_t got[32];
        g7_3d_shader_sha256((const uint8_t *)"", 0, got);
        if (memcmp(got, exp_empty, 32) != 0) { fprintf(stderr, "FAIL: SHA-256 empty\n"); return 2; }
        g7_3d_shader_sha256((const uint8_t *)"abc", 3, got);
        if (memcmp(got, exp_abc, 32) != 0) { fprintf(stderr, "FAIL: SHA-256 abc\n"); return 2; }
    }

    /* ---- 2. Verify ALL 21 build-time shaders in g7_render3d_shaders.h ---- */
    const g7_r3d_shader_blob_t *all_blobs[] = {
        &g7_r3d_sh_bg_clear, &g7_r3d_sh_bg_load, &g7_r3d_sh_eot_store,
        &g7_r3d_sh_partial_clear_vs, &g7_r3d_sh_partial_clear_fs,
        &g7_r3d_sh_ffp_vs, &g7_r3d_sh_ffp_ps,
        &g7_r3d_sh_g7d3d_vs20, &g7_r3d_sh_g7d3d_ps20,
        &g7_r3d_sh_g_vs20_cube, &g7_r3d_sh_g_vs20_col, &g7_r3d_sh_g_ps20_tint,
        &g7_r3d_sh_g_vs20_tex, &g7_r3d_sh_g_ps20_multitex, &g7_r3d_sh_g_ps20_cubemap,
        &g7_r3d_sh_g_vs30_dyn, &g7_r3d_sh_g_ps30_dyn,
        &g7_r3d_sh_ffp_col_vs, &g7_r3d_sh_ffp_col_ps,
        &g7_r3d_sh_ffp_tex_vs, &g7_r3d_sh_ffp_tex_ps
    };
    const size_t n_blobs = sizeof(all_blobs) / sizeof(all_blobs[0]);
    for (size_t i = 0; i < n_blobs; ++i) {
        const g7_r3d_shader_blob_t *b = all_blobs[i];
        audit_res_t ar;
        uint8_t sha[32];
        g7_3d_shader_sha256(b->code, b->size, sha);
        if (memcmp(sha, b->sha256, 32) != 0) {
            fprintf(stderr, "FAIL: build-time SHA-256 mismatch on %s\n", b->name);
            return 3;
        }
        if (!verify_agx3b_container(b->name, b->code, b->size, b->entry_off, work_dir, &ar))
            return 4;
        if (ar.instrs != b->instr_count) {
            fprintf(stderr, "FAIL: instr_count mismatch on %s (%u vs %u)\n",
                    b->name, ar.instrs, b->instr_count);
            return 5;
        }
        /* Check required ops & block-0 varying interpolation/sampling invariant */
        if (strcmp(b->name, "bg_clear") == 0 && !ar.has_lstcol) return 6;
        if (strcmp(b->name, "bg_load") == 0 && (!ar.has_lstcol || !ar.has_smp)) return 6;
        if (strcmp(b->name, "ffp_ps") == 0 ||
            strcmp(b->name, "ffp_col_ps") == 0 ||
            strcmp(b->name, "ffp_tex_ps") == 0 ||
            strcmp(b->name, "g7d3d_ps20") == 0 ||
            strcmp(b->name, "g_ps20_tint") == 0 ||
            strcmp(b->name, "g_ps20_multitex") == 0 ||
            strcmp(b->name, "g_ps20_cubemap") == 0 ||
            strcmp(b->name, "g_ps30_dyn") == 0) {
            if (!ar.has_lldcol || !ar.has_lstcol || !ar.has_movmsk) {
                fprintf(stderr, "FAIL: PS %s missing inline blend/alpha-test!\n", b->name);
                return 7;
            }
            if (ar.has_branch_before_interp_or_smp) {
                fprintf(stderr, "FAIL: PS %s has branch before f32interp/smp!\n", b->name);
                return 7;
            }
        }
        /* Verify sampled vs non-sampled fragment constant program at +0x380 */
        {
            static const uint8_t cprog_sampled[14] = {
                0x03u, 0x00u, 0x07u, 0x00u, 0x02u, 0x00u, 0x00u,
                0x00u, 0x20u, 0x00u, 0x0eu, 0x00u, 0x00u, 0x00u
            };
            static const uint8_t cprog_stop[4] = { 0x0eu, 0x00u, 0x00u, 0x00u };
            if (strcmp(b->name, "ffp_ps") == 0 ||
                strcmp(b->name, "ffp_tex_ps") == 0 ||
                strcmp(b->name, "g_ps20_multitex") == 0 ||
                strcmp(b->name, "g_ps20_cubemap") == 0) {
                if (memcmp(b->code + 0x380u, cprog_sampled, 14u) != 0) {
                    fprintf(stderr, "FAIL: sampled FS %s missing agx3_const_sampled_frag\n", b->name);
                    return 7;
                }
            } else if (strcmp(b->name, "ffp_col_ps") == 0 ||
                       strcmp(b->name, "g7d3d_ps20") == 0 ||
                       strcmp(b->name, "g_ps20_tint") == 0 ||
                       strcmp(b->name, "g_ps30_dyn") == 0 ||
                       strcmp(b->name, "partial_clear_fs") == 0) {
                if (memcmp(b->code + 0x380u, cprog_stop, 4u) != 0) {
                    fprintf(stderr, "FAIL: unsampled FS %s missing agx3_const_frag_stop\n", b->name);
                    return 7;
                }
            }
        }
        /* Verify patchable IOTO LDIMM64 matches exact draw0 VA! */
        if (b->ioto_has_patch) {
            uint8_t expect[16];
            bool is_fs = (b->fs_flags != 0u || strstr(b->name, "_ps") != NULL);
            uint64_t va = is_fs ? UINT64_C(0x4400001040) : UINT64_C(0x4400001000);
            patch_ioto_ldimm_ref(b->ioto_patch_half, (uint32_t)(va & 0xffffffffu), expect);
            patch_ioto_ldimm_ref((uint16_t)(b->ioto_patch_half + 2u), (uint32_t)(va >> 32), expect + 8);
            if (b->ioto_patch_off + 16u > b->ioto_bytes ||
                memcmp(b->ioto + b->ioto_patch_off, expect, 16) != 0) {
                fprintf(stderr, "FAIL: IOTO LDIMM64 patch mismatch on %s\n", b->name);
                return 8;
            }
        }
        total_disasm_insns += ar.instrs;
        build_shaders_ok++;
    }

    /* ---- 3. Verify pinned bytecode SHA-256 lookup table ---- */
    struct { const char *name; const uint32_t *bc; uint32_t words; uint32_t stage; } pinned_checks[] = {
        { "g7d3d_vs20",      g7d3d_vs20_bytecode, 15, 0 },
        { "g7d3d_ps20",      g7d3d_ps20_bytecode, 12, 1 },
        { "g_vs20_cube",     g_vs20_cube,     sizeof(g_vs20_cube)/4, 0 },
        { "g_vs20_col",      g_vs20_col,      sizeof(g_vs20_col)/4, 0 },
        { "g_ps20_tint",     g_ps20_tint,     sizeof(g_ps20_tint)/4, 1 },
        { "g_vs20_tex",      g_vs20_tex,      sizeof(g_vs20_tex)/4, 0 },
        { "g_ps20_multitex", g_ps20_multitex, sizeof(g_ps20_multitex)/4, 1 },
        { "g_ps20_cubemap",  g_ps20_cubemap,  sizeof(g_ps20_cubemap)/4, 1 },
        { "g_vs30_dyn",      g_vs30_dyn,      sizeof(g_vs30_dyn)/4, 0 },
        { "g_ps30_dyn",      g_ps30_dyn,      sizeof(g_ps30_dyn)/4, 1 },
    };
    for (size_t i = 0; i < sizeof(pinned_checks)/sizeof(pinned_checks[0]); ++i) {
        uint8_t sha[32];
        g7_3d_shader_sha256((const uint8_t *)pinned_checks[i].bc, pinned_checks[i].words * 4u, sha);
        const g7_r3d_pinned_shader_t *p = g7_r3d_find_pinned_shader(sha, pinned_checks[i].stage);
        if (!p || strcmp(p->name, pinned_checks[i].name) != 0) {
            fprintf(stderr, "FAIL: pinned lookup failed for %s\n", pinned_checks[i].name);
            return 9;
        }
        /* Wrong stage must return NULL */
        if (g7_r3d_find_pinned_shader(sha, pinned_checks[i].stage ^ 1u) != NULL) {
            fprintf(stderr, "FAIL: pinned lookup matched wrong stage for %s\n", pinned_checks[i].name);
            return 9;
        }
    }

    /* ---- 4. Runtime SM 2.0 -> AGX3B Compiler E2E + Mesa Disassembly ---- */
    static const uint32_t g_rt_multi_ps[] = {
        0xFFFF0200u, /* ps_2_0: exact D3DCHECK multi_ps (t0.xy + t1.xy, s0 + s1) */
        0x0200001Fu, 0x80000000u, 0xB0030000u, /* dcl t0.xy */
        0x0200001Fu, 0x80000000u, 0xB0030001u, /* dcl t1.xy */
        0x0200001Fu, 0x90000000u, 0xA00F0800u, /* dcl_2d s0 */
        0x0200001Fu, 0x90000000u, 0xA00F0801u, /* dcl_2d s1 */
        0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u, /* texld r0, t0, s0 */
        0x03000042u, 0x800F0001u, 0xB0E40001u, 0xA0E40801u, /* texld r1, t1, s1 */
        0x03000002u, 0x800F0000u, 0x80E40000u, 0x80E40001u, /* add r0, r0, r1 */
        0x02000001u, 0x800F0800u, 0x80E40000u,              /* mov oC0, r0 */
        0x0000FFFFu
    };
    static const uint32_t g_rt_eight_ps[] = {
        0xFFFF0200u, /* ps_2_0: exact D3DCHECK eight_ps (t0..t7 + r0..r7 + oC0) */
        0x0200001Fu, 0x80000000u, 0xB0030000u, /* dcl t0.xy */
        0x0200001Fu, 0x80000000u, 0xB0030001u, /* dcl t1.xy */
        0x0200001Fu, 0x80000000u, 0xB0030002u, /* dcl t2.xy */
        0x0200001Fu, 0x80000000u, 0xB0030003u, /* dcl t3.xy */
        0x0200001Fu, 0x80000000u, 0xB0030004u, /* dcl t4.xy */
        0x0200001Fu, 0x80000000u, 0xB0030005u, /* dcl t5.xy */
        0x0200001Fu, 0x80000000u, 0xB0030006u, /* dcl t6.xy */
        0x0200001Fu, 0x80000000u, 0xB0030007u, /* dcl t7.xy */
        0x0200001Fu, 0x90000000u, 0xA00F0800u, /* dcl_2d s0 */
        0x0200001Fu, 0x90000000u, 0xA00F0801u, /* dcl_2d s1 */
        0x0200001Fu, 0x90000000u, 0xA00F0802u, /* dcl_2d s2 */
        0x0200001Fu, 0x90000000u, 0xA00F0803u, /* dcl_2d s3 */
        0x0200001Fu, 0x90000000u, 0xA00F0804u, /* dcl_2d s4 */
        0x0200001Fu, 0x90000000u, 0xA00F0805u, /* dcl_2d s5 */
        0x0200001Fu, 0x90000000u, 0xA00F0806u, /* dcl_2d s6 */
        0x0200001Fu, 0x90000000u, 0xA00F0807u, /* dcl_2d s7 */
        0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u, /* texld r0, t0, s0 */
        0x03000042u, 0x800F0001u, 0xB0E40001u, 0xA0E40801u, /* texld r1, t1, s1 */
        0x03000042u, 0x800F0002u, 0xB0E40002u, 0xA0E40802u, /* texld r2, t2, s2 */
        0x03000042u, 0x800F0003u, 0xB0E40003u, 0xA0E40803u, /* texld r3, t3, s3 */
        0x03000042u, 0x800F0004u, 0xB0E40004u, 0xA0E40804u, /* texld r4, t4, s4 */
        0x03000042u, 0x800F0005u, 0xB0E40005u, 0xA0E40805u, /* texld r5, t5, s5 */
        0x03000042u, 0x800F0006u, 0xB0E40006u, 0xA0E40806u, /* texld r6, t6, s6 */
        0x03000042u, 0x800F0007u, 0xB0E40007u, 0xA0E40807u, /* texld r7, t7, s7 */
        0x03000002u, 0x800F0000u, 0x80E40000u, 0x80E40001u, /* add r0, r0, r1 */
        0x03000002u, 0x800F0000u, 0x80E40000u, 0x80E40002u, /* add r0, r0, r2 */
        0x03000002u, 0x800F0000u, 0x80E40000u, 0x80E40003u, /* add r0, r0, r3 */
        0x03000002u, 0x800F0000u, 0x80E40000u, 0x80E40004u, /* add r0, r0, r4 */
        0x03000002u, 0x800F0000u, 0x80E40000u, 0x80E40005u, /* add r0, r0, r5 */
        0x03000002u, 0x800F0000u, 0x80E40000u, 0x80E40006u, /* add r0, r0, r6 */
        0x03000002u, 0x800F0000u, 0x80E40000u, 0x80E40007u, /* add r0, r0, r7 */
        0x02000001u, 0x800F0800u, 0x80E40000u,              /* mov oC0, r0 */
        0x0000FFFFu
    };
    static const uint32_t g_rt_grid_ps[] = {
        0xFFFF0200u,
        0x0200001Fu, 0x80000000u, 0x900F0000u,              /* dcl v0 */
        0x0200001Fu, 0x80000000u, 0xB0030001u,              /* dcl t1.xy */
        0x0200001Fu, 0x90000000u, 0xA00F0801u,              /* dcl_2d s1 */
        0x03000042u, 0x800F0000u, 0xB0E40001u, 0xA0E40801u, /* texld r0, t1, s1 */
        0x03000005u, 0x800F0800u, 0x80E40000u, 0x90E40000u, /* mul oC0, r0, v0 */
        0x0000FFFFu
    };
    static const uint32_t g_rt_spec_vs[] = {
        0xFFFE0200u,
        0x0200001Fu, 0x80000000u, 0x900F0000u,              /* dcl_position v0 */
        0x0200001Fu, 0x8000000Au, 0x900F0001u,              /* dcl_color0 v1 */
        0x0200001Fu, 0x8001000Au, 0x900F0002u,              /* dcl_color1 v2 */
        0x02000001u, 0xC00F0000u, 0x90E40000u,              /* mov oPos, v0 */
        0x03000002u, 0xD00F0000u, 0x90E40001u, 0x90E40002u, /* add oD0, v1, v2 */
        0x0000FFFFu
    };

    struct {
        const char *name;
        const uint32_t *bc;
        uint32_t words;
        int is_ps;
        uint32_t vdecl;
        uint32_t stride;
        uint32_t tmask;
        bool expect_smp;
    } rt_tests[] = {
        { "rt_g7d3d_vs20",       g7d3d_vs20_bytecode, 15, 0, 0x09u, 32u, 0u, false },
        { "rt_g7d3d_ps20",       g7d3d_ps20_bytecode, 12, 1, 0x09u, 32u, 0u, false },
        { "rt_vs20_cube",        g_vs20_cube, sizeof(g_vs20_cube)/4, 0, 0x0Du, 48u, 0u, false },
        { "rt_vs20_col",         g_vs20_col,  sizeof(g_vs20_col)/4,  0, 0x09u, 32u, 0u, false },
        { "rt_ps20_tint",        g_ps20_tint, sizeof(g_ps20_tint)/4, 1, 0x09u, 32u, 0u, false },
        { "rt_vs20_tex",         g_vs20_tex,  sizeof(g_vs20_tex)/4,  0, 0x21u, 32u, 0u, false },
        { "rt_ps20_multitex",    g_ps20_multitex, sizeof(g_ps20_multitex)/4, 1, 0x21u, 32u, 0x3u, true },
        { "rt_ps20_cubemap",     g_ps20_cubemap,  sizeof(g_ps20_cubemap)/4,  1, 0x21u, 32u, 0x1u, true },
        { "rt_synth_vs20_all",   g_synth_vs20_allops, sizeof(g_synth_vs20_allops)/4, 0, 0x19u, 0u, 0u, false },
        { "rt_synth_ps20_all",   g_synth_ps20_allops, sizeof(g_synth_ps20_allops)/4, 1, 0x29u, 0u, 0x3u, true },
        { "rt_multi_ps",         g_rt_multi_ps, sizeof(g_rt_multi_ps)/4, 1, 0x0062u, 32u, 0x03u, true },
        { "rt_eight_ps",         g_rt_eight_ps, sizeof(g_rt_eight_ps)/4, 1, 0x1FE2u, 80u, 0xFFu, true },
        { "rt_grid_ps",          g_rt_grid_ps,  sizeof(g_rt_grid_ps)/4,  1, 0x006Au, 36u, 0x02u, true },
        { "rt_spec_vs",          g_rt_spec_vs,  sizeof(g_rt_spec_vs)/4,  0, 0x0019u, 24u, 0x00u, false },
    };

    static uint8_t out_buf[32768];
    for (size_t i = 0; i < sizeof(rt_tests)/sizeof(rt_tests[0]); ++i) {
        g7_3d_compiled_shader_t meta;
        audit_res_t ar;
        memset(&meta, 0, sizeof(meta));
        int rc = g7_3d_agx_compile_sm2(rt_tests[i].bc, rt_tests[i].words,
                                       rt_tests[i].is_ps, rt_tests[i].vdecl,
                                       rt_tests[i].stride, rt_tests[i].tmask,
                                       out_buf, sizeof(out_buf), &meta);
        if (rc != 0) {
            fprintf(stderr, "FAIL: runtime compile %s returned %d\n", rt_tests[i].name, rc);
            return 10;
        }
        if (meta.code_bytes > G7_3D_SHADER_CACHE_SLOT_BYTES) {
            fprintf(stderr, "FAIL: runtime %s code_bytes=%u exceeds 8KiB cache slot\n",
                    rt_tests[i].name, meta.code_bytes);
            return 10;
        }
        if (!verify_agx3b_container(rt_tests[i].name, out_buf, meta.code_bytes,
                                    meta.entry_offset, work_dir, &ar))
            return 11;
        if (!rt_tests[i].is_ps) {
            if (!ar.has_uvsw || !ar.has_rld || !ar.has_lddev) {
                fprintf(stderr, "FAIL: runtime VS %s missing uvsw/rld/lddev\n", rt_tests[i].name);
                return 12;
            }
        } else {
            static const uint8_t pixwait_entry[6] = { 0x87u, 0x02u, 0x54u, 0x00u, 0x06u, 0x00u };
            if (memcmp(out_buf + meta.entry_offset, pixwait_entry, 6u) != 0) {
                fprintf(stderr, "FAIL: runtime PS %s missing pixwait 512 at +0x0000\n", rt_tests[i].name);
                return 13;
            }
            if (!ar.has_pixwait || !ar.has_pixrel || !ar.has_movmsk ||
                !ar.has_lldcol || !ar.has_lstcol || (meta.flags & 3u) != 3u) {
                fprintf(stderr, "FAIL: runtime PS %s missing epilogue ops\n", rt_tests[i].name);
                return 13;
            }
            if (rt_tests[i].expect_smp && (!ar.has_smp || meta.sampled_mask == 0u)) {
                fprintf(stderr, "FAIL: runtime PS %s missing smp!\n", rt_tests[i].name);
                return 14;
            }
        }
        total_disasm_insns += ar.instrs;
        runtime_shaders_ok++;
    }

    /* ---- 4b. Synthesized Branchless FFP VS Verification (Mesa agx3_decode) ---- */
    {
        const struct {
            const char *name;
            uint32_t vdecl;
            uint32_t stride;
            uint8_t  v_mask;
            uint8_t  t_mask;
            uint32_t exp_out;
        } ffp_vs_tests[] = {
            { "ffp_vs_linear_rhw", 0x0022u, 24u, 0x0u, 0x01u, 8u },
            { "ffp_vs_eight_ps",   0x1FE2u, 80u, 0x0u, 0xFFu, 36u },
            { "ffp_vs_grid",       0x006Au, 36u, 0x1u, 0x02u, 12u },
            { "ffp_vs_cube_f3",    0x0022u, 28u, 0x0u, 0x01u, 8u },
            { "ffp_vs_wvp",        0x0029u, 24u, 0x1u, 0x01u, 12u },
        };
        for (size_t i = 0; i < sizeof(ffp_vs_tests)/sizeof(ffp_vs_tests[0]); ++i) {
            g7_3d_compiled_shader_t meta;
            audit_res_t ar;
            memset(&meta, 0, sizeof(meta));
            int rc = g7_3d_agx_compile_ffp_vs(ffp_vs_tests[i].vdecl, ffp_vs_tests[i].stride,
                                              ffp_vs_tests[i].v_mask, ffp_vs_tests[i].t_mask,
                                              out_buf, G7_3D_SHADER_CACHE_SLOT_BYTES, &meta);
            if (rc != 0 || meta.output_count != ffp_vs_tests[i].exp_out) {
                fprintf(stderr, "FAIL: synth FFP VS %s rc=%d out=%u exp=%u\n",
                        ffp_vs_tests[i].name, rc, meta.output_count, ffp_vs_tests[i].exp_out);
                return 14;
            }
            if (!verify_agx3b_container(ffp_vs_tests[i].name, out_buf, meta.code_bytes,
                                        meta.entry_offset, work_dir, &ar))
                return 14;
            if (!ar.has_uvsw || !ar.has_rld || !ar.has_lddev) {
                fprintf(stderr, "FAIL: synth FFP VS %s missing uvsw/rld/lddev\n", ffp_vs_tests[i].name);
                return 14;
            }
            total_disasm_insns += ar.instrs;
            runtime_shaders_ok++;
        }
    }

    /* ---- 5. 64-Entry SHA-256 LRU Cache Verification ---- */
    {
        static uint8_t arena[G7_3D_SHADER_CACHE_ENTRIES * 16384u];
        static g7_3d_shader_cache_t cache;
        if (g7_3d_shader_cache_init(&cache, arena, sizeof(arena), 16384u) != 0) {
            fprintf(stderr, "FAIL: cache init\n");
            return 15;
        }
        uint32_t dyn_vs[20];
        memcpy(dyn_vs, g7d3d_vs20_bytecode, sizeof(g7d3d_vs20_bytecode));
        /* Insert 70 distinct shaders (differing by vdecl_mask / tex_mask) -> 6 evictions! */
        for (uint32_t k = 0; k < 70u; ++k) {
            const uint8_t *ptr = NULL;
            uint32_t slot = 999u;
            g7_3d_compiled_shader_t meta;
            int hit = -1;
            int rc = g7_3d_shader_cache_get_or_compile(&cache, dyn_vs, 15u, 0,
                                                       0x09u, 32u, k, &ptr, &slot, &meta, &hit);
            if (rc != 0 || hit != 0 || ptr == NULL || slot >= 64u) {
                fprintf(stderr, "FAIL: cache insert %u rc=%d hit=%d\n", k, rc, hit);
                return 16;
            }
        }
        if (cache.misses != 70u || cache.evictions != 6u || cache.hits != 0u) {
            fprintf(stderr, "FAIL: cache stats m=%u e=%u h=%u\n",
                    cache.misses, cache.evictions, cache.hits);
            return 17;
        }
        /* Re-query shader 69 -> must HIT! Re-query shader 0 (evicted) -> must MISS & evict! */
        {
            const uint8_t *ptr = NULL;
            uint32_t slot = 999u;
            g7_3d_compiled_shader_t meta;
            int hit = -1;
            if (g7_3d_shader_cache_get_or_compile(&cache, dyn_vs, 15u, 0, 0x09u, 32u, 69u,
                                                  &ptr, &slot, &meta, &hit) != 0 || hit != 1) {
                fprintf(stderr, "FAIL: cache expected hit for key 69\n");
                return 18;
            }
            if (g7_3d_shader_cache_get_or_compile(&cache, dyn_vs, 15u, 0, 0x09u, 32u, 0u,
                                                  &ptr, &slot, &meta, &hit) != 0 || hit != 0) {
                fprintf(stderr, "FAIL: cache expected miss for evicted key 0\n");
                return 19;
            }
        }
    }

    /* ---- 6. Structured Adversarial Bytecode Soft-Rejects ---- */
    {
        g7_3d_compiled_shader_t meta;
        /* NULL / tiny / OOB buffer cap */
        if (g7_3d_agx_compile_sm2(NULL, 10, 0, 9, 32, 0, out_buf, sizeof(out_buf), &meta) >= 0) return 20; adv_rejected++;
        if (g7_3d_agx_compile_sm2(g7d3d_vs20_bytecode, 0, 0, 9, 32, 0, out_buf, sizeof(out_buf), &meta) >= 0) return 20; adv_rejected++;
        if (g7_3d_agx_compile_sm2(g7d3d_vs20_bytecode, 1, 0, 9, 32, 0, out_buf, sizeof(out_buf), &meta) >= 0) return 20; adv_rejected++;
        if (g7_3d_agx_compile_sm2(g7d3d_vs20_bytecode, 15, 0, 9, 32, 0, out_buf, 0x300u, &meta) >= 0) return 20; adv_rejected++;
        if (g7_3d_agx_compile_sm2(g7d3d_vs20_bytecode, 15, 0, 9, 32, 0, out_buf, 0x410u, &meta) >= 0) return 20; adv_rejected++;
        /* Wrong stage / SM 3.0 / SM 1.1 */
        if (g7_3d_agx_compile_sm2(g7d3d_ps20_bytecode, 12, 0, 9, 32, 0, out_buf, sizeof(out_buf), &meta) >= 0) return 21; adv_rejected++;
        if (g7_3d_agx_compile_sm2(g7d3d_vs20_bytecode, 15, 1, 9, 32, 0, out_buf, sizeof(out_buf), &meta) >= 0) return 21; adv_rejected++;
        if (g7_3d_agx_compile_sm2(g_vs30_dyn, sizeof(g_vs30_dyn)/4, 0, 9, 32, 0, out_buf, sizeof(out_buf), &meta) >= 0) return 21; adv_rejected++;
        if (g7_3d_agx_compile_sm2(g_ps30_dyn, sizeof(g_ps30_dyn)/4, 1, 9, 32, 0, out_buf, sizeof(out_buf), &meta) >= 0) return 21; adv_rejected++;

        /* Unsupported control-flow opcodes: if(0x28), ifc(0x29), loop(0x1B), rep(0x26), call(0x19), callnz(0x1A), break(0x2C) */
        const uint32_t bad_ops[] = { 0x01000028u, 0x02000029u, 0x0200001Bu, 0x01000026u, 0x01000019u, 0x0200001Au, 0x0000002Cu };
        for (size_t i = 0; i < sizeof(bad_ops)/sizeof(bad_ops[0]); ++i) {
            uint32_t prog[12] = {
                0xFFFE0200u,
                0x02000001u, 0xC00F0000u, 0x90E40000u,
                bad_ops[i], 0x80E40000u, 0x80E40000u,
                0x0000FFFFu
            };
            if (g7_3d_agx_compile_sm2(prog, 8, 0, 9, 32, 0, out_buf, sizeof(out_buf), &meta) >= 0) {
                fprintf(stderr, "FAIL: adversarial op 0x%x was NOT rejected!\n", bad_ops[i]);
                return 22;
            }
            adv_rejected++;
        }

        /* Relative addressing, predication, OOB r12, OOB PS c32, MRT oC1, missing END, texld in VS, texkill in VS, truncated comment */
        const uint32_t rel_addr[]   = { 0xFFFE0200u, 0x02000001u, 0xC00F0000u, 0xA0E42000u, 0x0000FFFFu };
        const uint32_t predicated[] = { 0xFFFE0200u, 0x12000001u, 0xC00F0000u, 0x90E40000u, 0x0000FFFFu };
        const uint32_t oob_r12[]    = { 0xFFFE0200u, 0x02000001u, 0x800F000Cu, 0x90E40000u, 0x02000001u, 0xC00F0000u, 0x80E4000Cu, 0x0000FFFFu };
        const uint32_t oob_psc32[]  = { 0xFFFF0200u, 0x02000001u, 0x800F0800u, 0xA0E40020u, 0x0000FFFFu };
        const uint32_t mrt_oc1[]    = { 0xFFFF0200u, 0x02000001u, 0x800F0801u, 0x90E40000u, 0x0000FFFFu };
        const uint32_t no_end[]     = { 0xFFFE0200u, 0x02000001u, 0xC00F0000u, 0x90E40000u };
        const uint32_t texld_vs[]   = { 0xFFFE0200u, 0x03000042u, 0xC00F0000u, 0x90E40000u, 0xA0E40800u, 0x0000FFFFu };
        const uint32_t texkill_vs[] = { 0xFFFE0200u, 0x01000041u, 0x90E40000u, 0x02000001u, 0xC00F0000u, 0x90E40000u, 0x0000FFFFu };
        const uint32_t trunc_cmt[]  = { 0xFFFE0200u, 0x7FFFFFFEu, 0x0000FFFFu };
        const uint32_t texldp_ps[]  = { 0xFFFF0200u, 0x03010042u, 0x800F0800u, 0xB0E40000u, 0xA0E40800u, 0x0000FFFFu };
        const struct { const uint32_t *p; uint32_t n; int ps; } adv[] = {
            { rel_addr, 5, 0 }, { predicated, 5, 0 }, { oob_r12, 8, 0 }, { oob_psc32, 5, 1 },
            { mrt_oc1, 5, 1 }, { no_end, 4, 0 }, { texld_vs, 6, 0 }, { texkill_vs, 7, 0 },
            { trunc_cmt, 3, 0 }, { texldp_ps, 6, 1 }
        };
        for (size_t i = 0; i < sizeof(adv)/sizeof(adv[0]); ++i) {
            if (g7_3d_agx_compile_sm2(adv[i].p, adv[i].n, adv[i].ps, 9, 32, 0,
                                      out_buf, sizeof(out_buf), &meta) >= 0) {
                fprintf(stderr, "FAIL: adversarial case %zu was NOT rejected!\n", i);
                return 23;
            }
            adv_rejected++;
        }
    }

    /* ---- 7. 600 Deterministic Fuzz Bytecode Streams ---- */
    {
        uint32_t rng = 0x73D5A201u;
        uint32_t fuzz_buf[64];
        for (unsigned iter = 0; iter < 600u; ++iter) {
            g7_3d_compiled_shader_t meta;
            int is_ps = (int)(iter & 1u);
            uint32_t len;
            if (iter < 300u) {
                /* Mutate a valid shader randomly */
                const uint32_t *src = is_ps ? g_ps20_multitex : g_vs20_cube;
                len = is_ps ? (uint32_t)(sizeof(g_ps20_multitex)/4) : (uint32_t)(sizeof(g_vs20_cube)/4);
                memcpy(fuzz_buf, src, len * 4u);
                uint32_t idx = xorshift32(&rng) % len;
                fuzz_buf[idx] ^= (1u << (xorshift32(&rng) & 31u)) | (xorshift32(&rng) & 0xffu);
            } else {
                /* Purely random bytecode stream with valid/invalid header */
                len = 2u + (xorshift32(&rng) % 40u);
                fuzz_buf[0] = (iter & 2u) ? (is_ps ? 0xFFFF0200u : 0xFFFE0200u) : xorshift32(&rng);
                for (uint32_t j = 1u; j + 1u < len; ++j)
                    fuzz_buf[j] = xorshift32(&rng);
                fuzz_buf[len - 1u] = (iter & 4u) ? 0x0000FFFFu : xorshift32(&rng);
            }
            fuzz_tested++;
            int rc = g7_3d_agx_compile_sm2(fuzz_buf, len, is_ps, 0x2Fu, 32u, 0x3u,
                                           out_buf, sizeof(out_buf), &meta);
            if (rc < 0) {
                fuzz_rejected++;
            } else {
                /* Any mutated shader that remained valid SM 2.0 MUST produce 100% valid AGX3B! */
                audit_res_t ar;
                if (!verify_agx3b_container("fuzz_valid", out_buf, meta.code_bytes,
                                            meta.entry_offset, work_dir, &ar)) {
                    fprintf(stderr, "FAIL: fuzz iter %u compiled to invalid AGX3B!\n", iter);
                    return 24;
                }
                fuzz_valid_disasm++;
            }
        }
    }

    printf("{\"build_shaders_verified\":%u,\"pinned_shaders_verified\":10,"
           "\"runtime_shaders_verified\":%u,\"total_agx3b_insns_disassembled\":%u,"
           "\"zero_page_loads\":0,\"decode_errors\":0,"
           "\"adversarial_rejected\":%u,\"fuzz_tested\":%u,"
           "\"fuzz_rejected\":%u,\"fuzz_valid_disasm\":%u,\"lru_cache_ok\":true}\n",
           build_shaders_ok, runtime_shaders_ok, total_disasm_insns,
           adv_rejected, fuzz_tested, fuzz_rejected, fuzz_valid_disasm);
    return 0;
}
"""


HEADER_AUDIT_TU_C = r"""/* Standalone freestanding translation unit auditing g7_render3d_shaders.h */
#include "g7_render3d_shaders.h"

uint32_t g7_audit_shaders_header(const uint8_t sha[32], uint32_t stage)
{
    const g7_r3d_pinned_shader_t *p = g7_r3d_find_pinned_shader(sha, stage);
    if (p != NULL && p->blob != NULL)
        return p->blob->size + p->blob->entry_off + p->blob->reg_count;
    return g7_r3d_sh_bg_clear.size + g7_r3d_sh_bg_load.size +
           g7_r3d_sh_eot_store.size + g7_r3d_sh_ffp_vs.size + g7_r3d_sh_ffp_ps.size;
}
"""


def audit_arm64_freestanding_obj(clang: str, llvm_nm: str, llvm_objdump: str,
                                 src_c: Path, obj_path: Path, include_dirs: list[Path],
                                 allowed_undef_prefix: str = "") -> dict:
    cmd = [
        clang,
        "--target=aarch64-unknown-windows",
        "-ffreestanding",
        "-fno-builtin",
        "-mstrict-align",
        "-mgeneral-regs-only",
        "-O2",
        "-Wall",
        "-Werror",
        *[f"-I{d}" for d in include_dirs],
        "-c",
        str(src_c),
        "-o",
        str(obj_path),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"Freestanding ARM64 compile failed for {src_c}:\n{res.stderr}")

    # 1. Symbol audit via llvm-nm -u
    nm_out = subprocess.run([llvm_nm, "-u", str(obj_path)], check=True, capture_output=True, text=True).stdout
    undef_syms = [line.strip().split()[-1] for line in nm_out.splitlines() if line.strip()]
    bad_undef = [
        s for s in undef_syms
        if not (allowed_undef_prefix and s.startswith(allowed_undef_prefix))
    ]
    nm_all = subprocess.run([llvm_nm, str(obj_path)], check=True, capture_output=True, text=True).stdout
    has_fltused = "_fltused" in nm_all
    has_chkstk = "__chkstk" in nm_all

    # 2. Disassembly audit via llvm-objdump -d (0 FP/NEON insns + exact per-func stack < 2048 B)
    dis_out = subprocess.run([llvm_objdump, "-d", str(obj_path)], check=True, capture_output=True, text=True).stdout
    fp_hits: list[str] = []
    max_stack = 0
    cur_func = ""
    cur_stack = 0
    max_stack_func = ""
    func_hdr_re = re.compile(r"^[0-9a-fA-F]+\s+<([^>]+)>:")
    fp_re = re.compile(
        r"\b(fadd|fsub|fmul|fdiv|fmadd|fmsub|fcvt\w*|scvtf|ucvtf|fmov|fcmp\w*|fcsel|fabs|fneg|fsqrt|"
        r"ld1|st1|dup|ins|umov|smov|addv|cmeq|cmgt|tbl|ext)\b|"
        r"\b[qds][0-9]+\b|\bv[0-9]+\.",
        re.IGNORECASE,
    )
    sp_sub_re = re.compile(r"\bsub\s+sp,\s*sp,\s*#(0x[0-9a-fA-F]+|\d+)", re.IGNORECASE)
    sp_predec_re = re.compile(r"\[\s*sp,\s*#-(0x[0-9a-fA-F]+|\d+)\s*\]!", re.IGNORECASE)
    for line in dis_out.splitlines():
        fm = func_hdr_re.match(line.strip())
        if fm:
            if cur_stack > max_stack:
                max_stack = cur_stack
                max_stack_func = cur_func
            cur_func = fm.group(1)
            cur_stack = 0
            continue
        if "\t" not in line:
            continue
        parts = line.split("\t")
        if len(parts) < 2:
            continue
        asm = " ".join(p.strip() for p in parts[1:] if p.strip())
        if fp_re.search(asm):
            fp_hits.append(f"{cur_func}: {asm}")
        m = sp_sub_re.search(asm)
        if m:
            cur_stack += int(m.group(1), 0)
        m2 = sp_predec_re.search(asm)
        if m2:
            cur_stack += int(m2.group(1), 0)
    if cur_stack > max_stack:
        max_stack = cur_stack
        max_stack_func = cur_func

    if has_fltused or has_chkstk or bad_undef or fp_hits or max_stack >= 2048:
        raise RuntimeError(
            f"Freestanding ARM64 audit FAILED for {src_c.name}: "
            f"fltused={has_fltused} chkstk={has_chkstk} bad_undef={bad_undef} "
            f"fp_hits={fp_hits[:5]} max_stack={max_stack} ({max_stack_func})"
        )

    return {
        "file": src_c.name,
        "fltused": 0,
        "chkstk": 0,
        "bad_undef": 0,
        "fp_neon_insns": 0,
        "max_stack_bytes": max_stack,
        "max_stack_func": max_stack_func,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="E2E verify Glass7 Render3D v2 AGX3B shaders & SM 2.0 compiler.")
    ap.add_argument("--mesa-src", type=Path, default=DEFAULT_MESA_SRC)
    ap.add_argument("--mesa-cache", type=Path, default=DEFAULT_MESA_CACHE)
    ap.add_argument("--work-dir", type=Path, default=DEFAULT_WORK_DIR)
    args = ap.parse_args()

    args.work_dir.mkdir(parents=True, exist_ok=True)
    render_dir = GLASS7_ROOT / "firmware" / "agx" / "render"
    d3dprobe_dir = GLASS7_ROOT / "tools" / "d3dprobe"
    shaders_h = render_dir / "g7_render3d_shaders.h"
    emit_c = render_dir / "g7_3d_agx3b_emit.c"
    shader_c = render_dir / "g7_3d_agx_shader.c"

    for p in (shaders_h, emit_c, shader_c):
        if not p.is_file():
            raise RuntimeError(f"Missing required file: {p}")

    # 1. Build & run host E2E verifier linked against Mesa agx3b_disasm.c
    host_c = args.work_dir / "verify_host.c"
    host_bin = args.work_dir / "verify_host"
    host_c.write_text(VERIFY_HOST_C, encoding="utf-8")

    agx_gen = args.mesa_cache / "agx-gen"
    agx3b_disasm_c = agx_gen / "agx3b_disasm.c"
    if not agx3b_disasm_c.is_file():
        raise RuntimeError(f"Missing Mesa agx3b_disasm.c at {agx3b_disasm_c}; run gen_render3d_bundle.py first")

    host_clang = shutil.which("clang") or str(LLVM_BIN / "clang")
    build_cmd = [
        host_clang,
        "-O2",
        "-std=gnu11",
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
        "-Wno-unused-variable",
        f"-I{render_dir}",
        f"-I{d3dprobe_dir}",
        f"-I{args.mesa_src / 'include'}",
        f"-I{args.mesa_src / 'src'}",
        f"-I{args.mesa_src / 'src' / 'aurora' / 'isa'}",
        f"-I{agx_gen}",
        str(host_c),
        str(emit_c),
        str(shader_c),
        str(agx3b_disasm_c),
        "-o",
        str(host_bin),
    ]
    res = subprocess.run(build_cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"Failed to build host verifier:\n{res.stderr}")

    run_res = subprocess.run([str(host_bin), str(args.work_dir)], capture_output=True, text=True)
    if run_res.returncode != 0:
        raise RuntimeError(
            f"Host E2E verifier FAILED (rc={run_res.returncode}):\n"
            f"STDERR:\n{run_res.stderr}\nSTDOUT:\n{run_res.stdout}"
        )
    host_metrics = json.loads(run_res.stdout.strip())

    # 2. Freestanding ARM64 Windows COFF audit on emit.c, shader.c, and shaders.h
    llvm_clang = str(LLVM_BIN / "clang") if (LLVM_BIN / "clang").is_file() else host_clang
    llvm_nm = str(LLVM_BIN / "llvm-nm") if (LLVM_BIN / "llvm-nm").is_file() else shutil.which("llvm-nm")
    llvm_objdump = str(LLVM_BIN / "llvm-objdump") if (LLVM_BIN / "llvm-objdump").is_file() else shutil.which("llvm-objdump")
    if not llvm_nm or not llvm_objdump:
        raise RuntimeError("Missing llvm-nm or llvm-objdump for ARM64 COFF audit")

    hdr_tu = args.work_dir / "audit_shaders_h.c"
    hdr_tu.write_text(HEADER_AUDIT_TU_C, encoding="utf-8")

    audits = [
        audit_arm64_freestanding_obj(
            llvm_clang, llvm_nm, llvm_objdump, emit_c,
            args.work_dir / "g7_3d_agx3b_emit.obj", [render_dir],
        ),
        audit_arm64_freestanding_obj(
            llvm_clang, llvm_nm, llvm_objdump, shader_c,
            args.work_dir / "g7_3d_agx_shader.obj", [render_dir],
            allowed_undef_prefix="g7_agx3b_",
        ),
        audit_arm64_freestanding_obj(
            llvm_clang, llvm_nm, llvm_objdump, hdr_tu,
            args.work_dir / "audit_shaders_h.obj", [render_dir],
        ),
    ]

    # 3. Compute exact SHA-256 of g7_render3d_shaders.h & write verifiable receipt
    header_sha256 = hashlib.sha256(shaders_h.read_bytes()).hexdigest()
    receipt = {
        "status": "PASS",
        "executed_on_device": False,
        "g7_render3d_shaders_h_sha256": header_sha256,
        "disassembly_and_runtime": host_metrics,
        "freestanding_arm64_coff_audit": audits,
    }
    receipt_path = args.work_dir / "receipt.json"
    receipt_path.write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")

    print(json.dumps(receipt, indent=2))
    print(f"OK ALL CHECKS PASSED (receipt: {receipt_path})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
