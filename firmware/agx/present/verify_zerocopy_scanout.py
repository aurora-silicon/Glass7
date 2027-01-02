#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline E2E & freestanding ARM64 verifier for Glass7 zero-copy G15C scanout.

Exercises without physical hardware, USB, guest boots, or repository mutations:
  1. Real freestanding ARM64 COFF compilation of g7_zerocopy_present.c using the
     exact Glass7 firmware TARGET_CFLAGS (--target=aarch64-windows-msvc
     -ffreestanding -fno-builtin -mstrict-align -O2 -Wall -Wextra -Werror),
     binary codegen audit (zero undefined libc symbols, zero _fltused, zero
     __chkstk, zero stur qN, zero FP instructions, bounded stack frames), and
     reproducible bit-identical dual-build SHA-256 verification.
  2. Real freestanding ARM64 compile check of G7ZeroCopyScanout.inc BSP glue.
  3. Host C11 E2E binary (`<out-dir>/e2e_zerocopy`) linking real
     g7_zerocopy_present.c + G7ZeroCopyScanout.inc against a pixel-exact 8x8
     workgroup g7_present compute model over a simulated 64 MiB VM_present GPU
     pool, covering:
       - 1280x1024 (XRGB8 & BGRA8) centered zero-copy scanout bit-for-bit match
       - 1728x1117 odd-height (non-16/non-8-aligned) full, partial, clamped-tile,
         and padded-stride zero-copy scanout with OOB lane guard verification
       - 1920x1080 zero-copy onto 2560x1600 & downscale refusal onto 1728x1117
       - Guest CPU BAR0 write -> immediate CPU-dirty fallback & clean re-promotion
       - Mode switch, stride change, virt_width mismatch, non-32bpp/VGA fallback
       - DISPI Y-offset & X-offset panning + double-buffered flip (including
         odd-height 16 KiB-aligned flip with non-zero X/Y remainder)
       - LRU eviction pin/unpin safety (blocking in-flight evict/rebind + zero
         pin leaks on error paths)
       - GPU fence ordering (accel2d write -> VM_present read barrier), invalid
         VA rejection, and accel2d/coordinator fault isolation
       - G7ZeroCopyScanout.inc BSP integration glue + G7_2D_CAP_ZEROCOPY_SCANOUT
  4. Emits verifiable artifact `<out-dir>/zerocopy_scanout_e2e.json`.

Always reports executed_on_device: false; never claims live J516c silicon run.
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
GLASS7_ROOT = HERE.parents[2]
WDDM_DIR = GLASS7_ROOT / "drivers/graphics/wddm"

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
    "-ffunction-sections",
    "-fdata-sections",
    "-Wall",
    "-Wextra",
    "-Werror",
)

INC_ARM64_CHECK_C = r"""/* Freestanding ARM64 compile check for G7ZeroCopyScanout.inc */
#include <stddef.h>
#include <stdint.h>
#include "g7_present.h"

typedef uint8_t  CSM_BOOL;
typedef uint32_t CSM_U32;
typedef uint64_t CSM_U64;
#define CSM_FALSE 0u
#define CSM_TRUE  1u
#define CSM_GPA_LFB_BASE UINT64_C(0xE0000000)

#define G7_2D_STATUS_IDLE     1u
#define G7_2D_SYNC_FROM_CPU   2u
#define G7_2D_SYNC_UNREGISTER 3u

typedef struct {
    volatile uint32_t Status;
    uint32_t Caps;
} G7_ACCEL2D_STATE;

typedef struct {
    uint32_t Bpp;
    CSM_BOOL VbeEnabled;
    CSM_BOOL Dirty;
    uint16_t BgaRegs[10];
    G7_ACCEL2D_STATE G7Accel2d;
} CSM_VGA_STATE;

typedef struct {
    CSM_VGA_STATE Vga;
} CSM_MACHINE;

typedef struct {
    uint32_t *FbBase;
    uint32_t  GopW;
    uint32_t  GopH;
    uint32_t  FbStride;
    CSM_BOOL  FbIs30Bit;
    CSM_BOOL  FullHeightScale;
    uint32_t  LastPresentW;
    uint32_t  LastPresentH;
    CSM_BOOL  LastFrameValid;
    uint32_t  PresentCount;
    CSM_MACHINE *Machine;
} UEFI_CSM_HOST_CTX;

extern uint32_t CsmGetVcpuId(void);
extern void CsmDevLock(CSM_MACHINE *M);
extern void CsmDevUnlock(CSM_MACHINE *M);
extern void CsmZeroMem(void *Dst, size_t Bytes);
extern CSM_BOOL G7PresentReady(void);
extern void G7PresentAbort(void);
extern void G7PresentCopyToGop(UEFI_CSM_HOST_CTX *Host,
                               const struct g7_present *P,
                               const uint32_t *Result,
                               CSM_BOOL NeedClear,
                               uint32_t CopyX0,
                               uint32_t CopyX1);

#include "G7ZeroCopyScanout.inc"

int g7_zc_inc_compile_probe(UEFI_CSM_HOST_CTX *H, CSM_MACHINE *M,
                            const struct g7_zc_primary_bind_desc *D,
                            const uint32_t *Px)
{
    if (!G7ZeroCopyInit(M))
        return -1;
    if (G7ZeroCopyOnAccel2dPrimaryBind(D) != G7_ZC_OK)
        return -2;
    if (G7ZeroCopyOnAccel2dBatchRetired(M, D->surf_id, 1u, 0u) != G7_ZC_OK)
        return -3;
    if (!G7ZeroCopyCanEvictSlot(D->surf_id))
        return -4;
    if (G7ZeroCopyTryPresentFrame(H, M, Px, D->width, D->height,
                                  D->pitch_bytes >> 2, 0u, D->height, CSM_TRUE) != G7_ZC_TRY_PRESENTED)
        return -5;
    if (G7ZeroCopyTryPresentFrame(H, M, Px, D->width, D->height,
                                  D->pitch_bytes >> 2, 0u, D->height, CSM_FALSE) != G7_ZC_TRY_SKIPPED)
        return -6;
    {
        struct g7_zc_resolved_source probe;
        if (!G7ZeroCopyResolvePrimaryForDcp(M, D->width, D->height, D->pitch_bytes >> 2, &probe))
            return -9;
    }
    G7ZeroCopyOnGuestBar0Write(M, D->primary_gpa, 64u);
    G7ZeroCopyOnVbeModeOrPanChange(M);
    G7ZeroCopyOnAccel2dSyncOp(G7_2D_SYNC_FROM_CPU, D->surf_id);
    (void)G7ZeroCopyOnSlotEvicted(D->surf_id);
    G7ZeroCopyAbort(M);
    {
        struct hv_csm_display_rect pri_dst, cur_src, cur_dst;
        struct hv_csm_display_commit_desc dcp;
        uint8_t cur_vis = 0u;
        if (!g7_dcp_compute_primary_dst(1728u, 1080u, 3456u, 2234u, 74u, 128u, 1024u, &pri_dst))
            return -7;
        g7_dcp_compute_cursor_geom(-31, 0, 32u, 32u, 1u, 1728u, 1080u, &pri_dst,
                                   128u, 1024u, &cur_vis, &cur_src, &cur_dst);
        g7_dcp_build_restore_gop_desc(&dcp);
        if (!cur_vis || dcp.version != G7_DCP_COMMIT_VERSION)
            return -8;
    }
    return 0;
}
"""

E2E_HOST_C = r"""/* SPDX-License-Identifier: MIT */
/* Host E2E verifier for Glass7 Zero-Copy G15C Scanout. */

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "g7_present.h"
#include "g7_zerocopy_present.h"
#include "accel2d_abi.h"

#define SIM_BAR0_GPA     UINT64_C(0xE0000000)
#define SIM_BAR0_BYTES   (128u * 1024u * 1024u)
#define SIM_POOL_BYTES   (128u * 1024u * 1024u)
#define SIM_FB_SRC_BYTES (36u * 1024u * 1024u)
#define SIM_DST_MAX_W    4096u
#define SIM_DST_MAX_H    2304u
#define SIM_DST_BYTES    ((size_t)SIM_DST_MAX_W * (size_t)SIM_DST_MAX_H * 4u)
#define SENTINEL_PIXEL   UINT32_C(0xDEADBEEF)

#define REQUIRE(cond, msg)                                                   \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg);  \
            return 1;                                                        \
        }                                                                    \
    } while (0)

/* ---- Minimal CSM/UEFI Host Shims to exercise REAL G7ZeroCopyScanout.inc - */

typedef uint8_t  CSM_BOOL;
typedef uint32_t CSM_U32;
typedef uint64_t CSM_U64;
#define CSM_FALSE 0u
#define CSM_TRUE  1u
#define CSM_GPA_LFB_BASE SIM_BAR0_GPA

typedef struct {
    volatile uint32_t Status;
    uint32_t Caps;
} G7_ACCEL2D_STATE;

typedef struct {
    uint32_t Bpp;
    CSM_BOOL VbeEnabled;
    CSM_BOOL Dirty;
    uint16_t BgaRegs[10];
    G7_ACCEL2D_STATE G7Accel2d;
} CSM_VGA_STATE;

typedef struct {
    CSM_VGA_STATE Vga;
} CSM_MACHINE;

typedef struct {
    uint32_t *FbBase;
    uint32_t  GopW;
    uint32_t  GopH;
    uint32_t  FbStride;
    CSM_BOOL  FbIs30Bit;
    CSM_BOOL  FullHeightScale;
    uint32_t  LastPresentW;
    uint32_t  LastPresentH;
    CSM_BOOL  LastFrameValid;
    uint32_t  PresentCount;
    CSM_MACHINE *Machine;
} UEFI_CSM_HOST_CTX;

static uint32_t g_mock_vcpu_id = 0u;
static CSM_BOOL g_mock_present_ready = CSM_TRUE;
static uint32_t g_mock_abort_calls = 0u;
static uint32_t g_mock_gop_copies = 0u;

static uint32_t CsmGetVcpuId(void) { return g_mock_vcpu_id; }
static void CsmDevLock(CSM_MACHINE *M) { (void)M; }
static void CsmDevUnlock(CSM_MACHINE *M) { (void)M; }
static void CsmZeroMem(void *Dst, size_t Bytes) { memset(Dst, 0, Bytes); }
static CSM_BOOL G7PresentReady(void) { return g_mock_present_ready; }
static void G7PresentAbort(void) { g_mock_abort_calls++; g_mock_present_ready = CSM_FALSE; }

static void G7PresentCopyToGop(UEFI_CSM_HOST_CTX *Host,
                               const struct g7_present *P,
                               const uint32_t *Result,
                               CSM_BOOL NeedClear,
                               uint32_t CopyX0,
                               uint32_t CopyX1)
{
    uint32_t stride = Host->FbStride;
    g_mock_gop_copies++;
    if (NeedClear) {
        memset(Host->FbBase, 0, (size_t)Host->GopH * (size_t)stride * 4u);
        for (uint32_t y = 0u; y < P->dst_height; ++y) {
            uint32_t py = P->dst_y + y;
            memcpy(Host->FbBase + (size_t)py * stride + P->dst_x,
                   Result + (size_t)py * P->dst_pitch + P->dst_x,
                   (size_t)P->dst_width * 4u);
        }
    } else {
        uint32_t span = CopyX1 - CopyX0;
        for (uint32_t r = 0u; r < P->row_count; ++r) {
            uint32_t py = P->dst_y + P->first_row + r;
            memcpy(Host->FbBase + (size_t)py * stride + P->dst_x + CopyX0,
                   Result + (size_t)py * P->dst_pitch + P->dst_x + CopyX0,
                   (size_t)span * 4u);
        }
    }
}

/* ---- Simulated VM_present + accel2d 128 MiB GPU Pool Environment -------- */

struct sim_gpu {
    uint8_t  *pool_mem;         /* 128 MiB at G7_ZC_POOL_VA_BASE */
    uint8_t  *fallback_src_mem; /*  36 MiB at G7_ZC_PRESENT_SRC_FALLBACK_VA */
    uint32_t *dst_mem;          /*  36 MiB at G7_ZC_PRESENT_DST_VA */
    uint32_t *ref_dst_mem;      /* Independent CPU reference output */
    uint8_t  *bar0_vram;        /* 128 MiB simulated guest BAR0 VRAM */
    uint32_t *gop_fb;           /* 16 KiB-aligned simulated UEFI GOP scanout buffer */
    uint8_t   params_page[64];  /* Encoded uniform at G7_ZC_PRESENT_PARAMS_VA */

    /* Direct-to-GOP mapping & dirty-row forwarding simulation */
    int       force_gop_map_fail;
    int       gop_mapped;
    uint64_t  gop_mapped_base;
    uint64_t  gop_mapped_bytes;
    uint32_t  gop_map_calls;
    uint32_t  direct_gop_submit_calls;
    uint32_t  dirty_surf_id;
    uint32_t  dirty_min_y;
    uint32_t  dirty_max_y;
    int       dirty_valid;
    uint32_t  dirty_consume_calls;

    /* Hardware/backend fault & behavior knobs */
    int       accel2d_healthy;
    int       force_pin_fail;
    int       force_fence_fail;
    int       force_fence_stale;
    int       force_submit_fail;
    uint64_t  retired_fence_seq;

    /* Callback instrumentation & in-flight pin probe */
    uint32_t  submit_calls;
    uint32_t  zc_submit_calls;
    uint32_t  cpu_stage_copies;
    uint32_t  pin_calls;
    uint32_t  unpin_calls;
    uint32_t  currently_pinned_surf;
    uint32_t  fence_wait_calls;
    uint64_t  last_src_gpu_va;
    uint64_t  last_dst_gpu_va;
    uint32_t  last_uniform_flags;
    uint32_t  last_first_row;
    uint32_t  last_row_count;

    /* In-flight LRU eviction negative test hook */
    struct g7_zc_state *inflight_zc_ctx;
    uint32_t  inflight_probe_surf_id;
    int       inflight_probe_ran;
    int       inflight_was_pinned;
    int       inflight_can_evict;
    int       inflight_evict_rc;
    int       inflight_rebind_rc;
};

static struct sim_gpu g_gpu;

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p)
{
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4u) << 32);
}

/* Deterministic distinct pattern generator per (pattern_id, x, y, alpha). */
static uint32_t gen_pixel(uint32_t pat, uint32_t x, uint32_t y, uint8_t alpha)
{
    uint32_t r = (x * 7u + y * 3u + pat * 53u) & 0xffu;
    uint32_t g = (x * 5u + y * 11u + pat * 97u) & 0xffu;
    uint32_t b = (x * 13u + y * 17u + pat * 131u) & 0xffu;
    return ((uint32_t)alpha << 24) | (r << 16) | (g << 8) | b;
}

static void fill_surface(uint8_t *base, uint32_t w, uint32_t h,
                         uint32_t pitch_bytes, uint32_t pat, uint8_t alpha)
{
    uint32_t pitch_px = pitch_bytes >> 2;
    for (uint32_t y = 0u; y < h; ++y) {
        uint32_t *row = (uint32_t *)(void *)(base + (size_t)y * pitch_bytes);
        for (uint32_t x = 0u; x < w; ++x)
            row[x] = gen_pixel(pat, x, y, alpha);
        /* Fill stride padding columns with poison to catch stride bugs! */
        for (uint32_t x = w; x < pitch_px; ++x)
            row[x] = UINT32_C(0x00ff00ff);
    }
}

static void fill_dst_sentinel(uint32_t *buf, uint32_t stride_px, uint32_t total_rows)
{
    size_t count = (size_t)stride_px * (size_t)total_rows;
    for (size_t i = 0u; i < count; ++i)
        buf[i] = SENTINEL_PIXEL;
}

/* Independent CPU 30-bit reference implementing g7_present.comp spec exactly. */
static void run_cpu_reference(const struct g7_present *p,
                              const uint32_t *src_pixels,
                              uint32_t *dst_pixels)
{
    for (uint32_t gy = 0u; gy < p->row_count; ++gy) {
        uint32_t y = gy + p->first_row;
        uint32_t src_y = (uint32_t)(((uint64_t)y * (uint64_t)p->src_height) / (uint64_t)p->dst_height);
        for (uint32_t x = 0u; x < p->dst_width; ++x) {
            uint32_t src_x = (uint32_t)(((uint64_t)x * (uint64_t)p->src_width) / (uint64_t)p->dst_width);
            uint32_t xrgb = src_pixels[(size_t)src_y * (size_t)p->src_pitch + src_x];
            dst_pixels[(size_t)(p->dst_y + y) * (size_t)p->dst_pitch + (p->dst_x + x)] =
                g7_zc_pack30_xrgb(xrgb);
        }
    }
}

/* Pixel-exact emulator of G15C g7_present.comp 8x8 workgroup compute shader
 * reading strictly from the encoded 64-byte uniform buffer at 0x40_0000_0000
 * and dereferencing src_gpu_va (pool or fallback) + dst_gpu_va. */
static int sim_execute_present_shader(struct sim_gpu *g)
{
    uint32_t src_w      = rd_le32(g->params_page + 0x00u);
    uint32_t src_h      = rd_le32(g->params_page + 0x04u);
    uint32_t src_pitch  = rd_le32(g->params_page + 0x08u);
    uint32_t dst_w      = rd_le32(g->params_page + 0x0cu);
    uint32_t dst_h      = rd_le32(g->params_page + 0x10u);
    uint32_t dst_pitch  = rd_le32(g->params_page + 0x14u);
    uint32_t dst_x      = rd_le32(g->params_page + 0x18u);
    uint32_t dst_y      = rd_le32(g->params_page + 0x1cu);
    uint32_t first_row  = rd_le32(g->params_page + 0x20u);
    uint32_t row_count  = rd_le32(g->params_page + 0x24u);
    uint64_t src_gpu_va = rd_le64(g->params_page + 0x28u);
    uint64_t dst_gpu_va = rd_le64(g->params_page + 0x30u);

    const uint32_t *src_ptr = NULL;
    size_t src_limit_px = 0u;
    uint32_t *dst_ptr = NULL;
    size_t dst_limit_px = 0u;

    if (dst_gpu_va == G7_ZC_PRESENT_DST_VA) {
        dst_ptr = g->dst_mem;
        dst_limit_px = SIM_DST_BYTES / 4u;
    } else if (dst_gpu_va == G7_ZC_PRESENT_GOP_DST_VA && g->gop_mapped) {
        dst_ptr = (uint32_t *)(void *)(uintptr_t)g->gop_mapped_base;
        dst_limit_px = (size_t)(g->gop_mapped_bytes / 4u);
    } else {
        return -101;
    }

    if (src_gpu_va >= G7_ZC_POOL_VA_BASE &&
        src_gpu_va < G7_ZC_POOL_VA_BASE + SIM_POOL_BYTES &&
        (src_gpu_va & 3u) == 0u) {
        size_t off = (size_t)(src_gpu_va - G7_ZC_POOL_VA_BASE);
        src_ptr = (const uint32_t *)(const void *)(g->pool_mem + off);
        src_limit_px = (SIM_POOL_BYTES - off) / 4u;
    } else if (src_gpu_va == G7_ZC_PRESENT_SRC_FALLBACK_VA) {
        src_ptr = (const uint32_t *)(const void *)g->fallback_src_mem;
        src_limit_px = SIM_FB_SRC_BYTES / 4u;
    } else {
        /* Unmapped VA -> simulated GMMU page fault! */
        return -102;
    }

    /* Dispatch exact 8x8 workgroups (including OOB lanes for odd heights!). */
    uint32_t groups_x = (dst_w + 7u) / 8u;
    uint32_t groups_y = (row_count + 7u) / 8u;
    for (uint32_t wgy = 0u; wgy < groups_y; ++wgy) {
        for (uint32_t wgx = 0u; wgx < groups_x; ++wgx) {
            for (uint32_t ly = 0u; ly < 8u; ++ly) {
                for (uint32_t lx = 0u; lx < 8u; ++lx) {
                    uint32_t x  = wgx * 8u + lx;
                    uint32_t gy = wgy * 8u + ly;
                    uint32_t y  = gy + first_row;

                    /* Exact g7_present.comp combined bounds guard: */
                    if (x >= dst_w || gy >= row_count || y >= dst_h || y < first_row ||
                        src_w == 0u || src_h == 0u) {
                        continue;
                    }
                    uint32_t src_x = (uint32_t)(((uint64_t)x * (uint64_t)src_w) / (uint64_t)dst_w);
                    uint32_t src_y = (uint32_t)(((uint64_t)y * (uint64_t)src_h) / (uint64_t)dst_h);
                    size_t sidx = (size_t)src_y * (size_t)src_pitch + src_x;
                    size_t didx = (size_t)(dst_y + y) * (size_t)dst_pitch + (dst_x + x);
                    if (sidx >= src_limit_px || didx >= dst_limit_px)
                        return -103;
                    uint32_t xrgb = src_ptr[sidx];
                    uint32_t packed = UINT32_C(0xc0000000) |
                                      ((xrgb & UINT32_C(0x00ff0000)) << 6) |
                                      ((xrgb & UINT32_C(0x0000ff00)) << 4) |
                                      ((xrgb & UINT32_C(0x000000ff)) << 2);
                    dst_ptr[didx] = packed;
                }
            }
        }
    }
    return 0;
}

static int sim_op_is_healthy(void *ctx)
{
    struct sim_gpu *g = (struct sim_gpu *)ctx;
    return g->accel2d_healthy;
}

static int sim_op_pin_slot(void *ctx, uint32_t surf_id, uint32_t pin)
{
    struct sim_gpu *g = (struct sim_gpu *)ctx;
    if (pin != 0u) {
        if (g->force_pin_fail)
            return -1;
        g->pin_calls++;
        g->currently_pinned_surf = surf_id;
    } else {
        g->unpin_calls++;
        if (g->currently_pinned_surf == surf_id)
            g->currently_pinned_surf = 0u;
    }
    return 0;
}

static int sim_op_wait_fence(void *ctx, uint64_t req_seq, uint64_t *obs_out)
{
    struct sim_gpu *g = (struct sim_gpu *)ctx;
    g->fence_wait_calls++;
    if (g->force_fence_fail) {
        if (obs_out) *obs_out = 0u;
        return -1;
    }
    if (g->force_fence_stale) {
        if (obs_out) *obs_out = (req_seq > 0u) ? (req_seq - 1u) : 0u;
        return 0;
    }
    if (obs_out)
        *obs_out = g->retired_fence_seq;
    return 0;
}

static int sim_op_submit_gpu(void *ctx,
                             const struct g7_zc_present_uniform *u,
                             const uint32_t *cpu_source,
                             uint32_t **result_out)
{
    struct sim_gpu *g = (struct sim_gpu *)ctx;
    g->submit_calls++;
    g->last_src_gpu_va = u->src_gpu_va;
    g->last_dst_gpu_va = u->dst_gpu_va;
    g->last_uniform_flags = u->flags;
    g->last_first_row = u->base.first_row;
    g->last_row_count = u->base.row_count;

    /* If armed, probe LRU eviction & rebind safety WHILE present is in flight! */
    if (g->inflight_zc_ctx != NULL && g->inflight_probe_surf_id != 0u) {
        struct g7_zc_primary_bind_desc mutated;
        memset(&mutated, 0, sizeof(mutated));
        mutated.surf_id = g->inflight_probe_surf_id;
        mutated.primary_gpa = SIM_BAR0_GPA;
        mutated.width = 640u;
        mutated.height = 480u;
        mutated.pitch_bytes = 640u * 4u;
        mutated.format = G7_ZC_FMT_X8R8G8B8;
        mutated.pool_page_start = 1024u;
        mutated.pool_page_count = 80u;
        mutated.gpu_va = G7_ZC_POOL_VA_BASE + (uint64_t)mutated.pool_page_start * G7_ZC_PAGE_SIZE;

        g->inflight_probe_ran = 1;
        g->inflight_was_pinned = g7_zc_primary_is_pinned(g->inflight_zc_ctx, g->inflight_probe_surf_id);
        g->inflight_can_evict = g7_zc_primary_can_evict(g->inflight_zc_ctx, g->inflight_probe_surf_id);
        g->inflight_evict_rc = g7_zc_primary_evict_notify(g->inflight_zc_ctx, g->inflight_probe_surf_id);
        g->inflight_rebind_rc = g7_zc_primary_bind(g->inflight_zc_ctx, &mutated);
    }

    if (g->force_submit_fail)
        return -5;

    /* Serialize uniform explicitly into simulated params_mem DMA page. */
    g7_zc_encode_uniform(u, g->params_page);

    if (cpu_source != NULL) {
        size_t copy_bytes = (size_t)u->base.src_height * (size_t)u->base.src_pitch * 4u;
        if (copy_bytes > SIM_FB_SRC_BYTES)
            return -6;
        memcpy(g->fallback_src_mem, cpu_source, copy_bytes);
        g->cpu_stage_copies++;
    } else {
        g->zc_submit_calls++;
    }

    int rc = sim_execute_present_shader(g);
    if (rc != 0)
        return rc;
    if (u->dst_gpu_va == G7_ZC_PRESENT_GOP_DST_VA) {
        g->direct_gop_submit_calls++;
        *result_out = (uint32_t *)(void *)(uintptr_t)g->gop_mapped_base;
    } else {
        *result_out = g->dst_mem;
    }
    return 0;
}

/* Backend entrypoints required by G7ZeroCopyScanout.inc */
int g7_agx_present_map_gop(uint64_t phys_base, uint64_t bytes)
{
    g_gpu.gop_map_calls++;
    if (g_gpu.force_gop_map_fail)
        return -1;
    if (phys_base == 0u || bytes == 0u ||
        ((phys_base | bytes) & (G7_ZC_PAGE_SIZE - UINT64_C(1))) != 0u ||
        bytes > G7_ZC_PRESENT_DST_SZ)
        return -2;
    if (g_gpu.gop_mapped) {
        return (g_gpu.gop_mapped_base == phys_base && g_gpu.gop_mapped_bytes == bytes) ? 0 : -3;
    }
    g_gpu.gop_mapped = 1;
    g_gpu.gop_mapped_base = phys_base;
    g_gpu.gop_mapped_bytes = bytes;
    return 0;
}
int g7_agx_2d_get_dirty_rows(uint32_t surf_id,
                             uint32_t *min_y_out,
                             uint32_t *max_y_out,
                             uint32_t consume)
{
    if (!g_gpu.dirty_valid || g_gpu.dirty_surf_id != surf_id ||
        g_gpu.dirty_min_y >= g_gpu.dirty_max_y) {
        if (consume != 0u) {
            g_gpu.dirty_valid = 0;
            g_gpu.dirty_consume_calls++;
        }
        return -1;
    }
    if (min_y_out != NULL) *min_y_out = g_gpu.dirty_min_y;
    if (max_y_out != NULL) *max_y_out = g_gpu.dirty_max_y;
    if (consume != 0u) {
        g_gpu.dirty_valid = 0;
        g_gpu.dirty_consume_calls++;
    }
    return 0;
}
int g7_agx_present_submit_zc(const struct g7_zc_present_uniform *u,
                             const uint32_t *cpu_src,
                             uint32_t **result_out)
{
    return sim_op_submit_gpu(&g_gpu, u, cpu_src, result_out);
}
int g7_agx_2d_pin_slot(uint32_t surf_id, uint32_t pin)
{
    return sim_op_pin_slot(&g_gpu, surf_id, pin);
}
int g7_agx_2d_wait_fence(uint64_t req_seq, uint64_t *obs_out)
{
    return sim_op_wait_fence(&g_gpu, req_seq, obs_out);
}
int g7_agx_2d_is_healthy(void)
{
    return sim_op_is_healthy(&g_gpu);
}

#include "G7ZeroCopyScanout.inc"

static size_t compare_buffers(const uint32_t *a, const uint32_t *b,
                              uint32_t stride_px, uint32_t rows)
{
    size_t mismatches = 0u;
    size_t total = (size_t)stride_px * (size_t)rows;
    for (size_t i = 0u; i < total; ++i) {
        if (a[i] != b[i])
            mismatches++;
    }
    return mismatches;
}

static size_t verify_sentinel_rows(const uint32_t *buf, uint32_t stride_px,
                                   uint32_t first_row, uint32_t count)
{
    size_t corrupt = 0u;
    for (uint32_t r = 0u; r < count; ++r) {
        const uint32_t *row = buf + (size_t)(first_row + r) * stride_px;
        for (uint32_t x = 0u; x < stride_px; ++x) {
            if (row[x] != SENTINEL_PIXEL)
                corrupt++;
        }
    }
    return corrupt;
}

static struct g7_zc_present_ops make_ops(void)
{
    struct g7_zc_present_ops ops;
    ops.context = &g_gpu;
    ops.is_accel2d_healthy = sim_op_is_healthy;
    ops.pin_accel2d_slot = sim_op_pin_slot;
    ops.wait_accel2d_fence = sim_op_wait_fence;
    ops.submit_present_gpu = sim_op_submit_gpu;
    return ops;
}

static void reset_sim_knobs(void)
{
    g_gpu.force_gop_map_fail = 0;
    g_gpu.gop_mapped = 0;
    g_gpu.gop_mapped_base = 0u;
    g_gpu.gop_mapped_bytes = 0u;
    g_gpu.gop_map_calls = 0u;
    g_gpu.direct_gop_submit_calls = 0u;
    g_gpu.dirty_surf_id = 0u;
    g_gpu.dirty_min_y = 0u;
    g_gpu.dirty_max_y = 0u;
    g_gpu.dirty_valid = 0;
    g_gpu.dirty_consume_calls = 0u;
    g_gpu.accel2d_healthy = 1;
    g_gpu.force_pin_fail = 0;
    g_gpu.force_fence_fail = 0;
    g_gpu.force_fence_stale = 0;
    g_gpu.force_submit_fail = 0;
    g_gpu.retired_fence_seq = 1u;
    g_gpu.submit_calls = 0u;
    g_gpu.zc_submit_calls = 0u;
    g_gpu.cpu_stage_copies = 0u;
    g_gpu.pin_calls = 0u;
    g_gpu.unpin_calls = 0u;
    g_gpu.currently_pinned_surf = 0u;
    g_gpu.fence_wait_calls = 0u;
    g_gpu.last_src_gpu_va = 0u;
    g_gpu.last_dst_gpu_va = 0u;
    g_gpu.last_uniform_flags = 0u;
    g_gpu.last_first_row = 0u;
    g_gpu.last_row_count = 0u;
    g_gpu.inflight_zc_ctx = NULL;
    g_gpu.inflight_probe_surf_id = 0u;
    g_gpu.inflight_probe_ran = 0;
    g_gpu.inflight_was_pinned = 0;
    g_gpu.inflight_can_evict = 0;
    g_gpu.inflight_evict_rc = 0;
    g_gpu.inflight_rebind_rc = 0;
}

static uint32_t pages_for(uint32_t h, uint32_t pitch_bytes)
{
    uint64_t b = (uint64_t)h * (uint64_t)pitch_bytes;
    return (uint32_t)((b + G7_ZC_PAGE_SIZE - 1u) / G7_ZC_PAGE_SIZE);
}

/* ---- T1: 1280x1024 Zero-Copy (XRGB8 & BGRA8) onto 1728x1117 panel ------- */
static int test_t1_1280x1024(uint64_t *pixels_checked_out)
{
    struct g7_zc_state zc;
    struct g7_zc_present_ops ops = make_ops();
    struct g7_zc_primary_bind_desc bd;
    struct g7_zc_present_request req;
    struct g7_zc_present_outcome out;
    struct g7_zc_stats st;
    const uint32_t w = 1280u, h = 1024u, pitch_b = 1280u * 4u;
    const uint32_t pw = 1728u, ph = 1117u, pstride = 1728u;
    const uint32_t page_start = 16u;
    const uint32_t page_cnt = pages_for(h, pitch_b); /* 320 pages = 5 MiB */

    reset_sim_knobs();
    REQUIRE(g7_zc_init(&zc, 1u) == G7_ZC_OK, "t1 init");

    /* Fill GPU pool with pattern 1 (alpha 0x00) and BAR0 with DIFFERENT junk
     * pattern 99 to prove zero-copy reads GPU pool, NOT BAR0! */
    uint8_t *slot_cpu = g_gpu.pool_mem + (size_t)page_start * G7_ZC_PAGE_SIZE;
    fill_surface(slot_cpu, w, h, pitch_b, 1u, 0x00u);
    fill_surface(g_gpu.bar0_vram, w, h, pitch_b, 99u, 0xffu);

    memset(&bd, 0, sizeof(bd));
    bd.surf_id = 101u;
    bd.slot_index = 0u;
    bd.primary_gpa = SIM_BAR0_GPA;
    bd.byte_offset = 0u;
    bd.width = w;
    bd.height = h;
    bd.pitch_bytes = pitch_b;
    bd.format = G7_ZC_FMT_X8R8G8B8;
    bd.pool_page_start = page_start;
    bd.pool_page_count = page_cnt;
    bd.gpu_va = G7_ZC_POOL_VA_BASE + (uint64_t)page_start * G7_ZC_PAGE_SIZE;
    bd.pool_cpu_ptr = slot_cpu;

    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_OK, "t1 bind");
    g_gpu.retired_fence_seq = 10u;
    REQUIRE(g7_zc_primary_mark_gpu_clean(&zc, 101u, 10u, 0u) == G7_ZC_OK, "t1 clean");

    fill_dst_sentinel(g_gpu.dst_mem, pstride, ph + 4u);
    fill_dst_sentinel(g_gpu.ref_dst_mem, pstride, ph + 4u);

    memset(&req, 0, sizeof(req));
    req.query.primary_gpa = SIM_BAR0_GPA;
    req.query.width = w;
    req.query.height = h;
    req.query.pitch_bytes = pitch_b;
    req.query.format = G7_ZC_FMT_X8R8G8B8;
    req.query.bpp = 32u;
    req.query.vbe_enabled = 1u;
    req.panel_w = pw;
    req.panel_h = ph;
    req.panel_stride_px = pstride;
    req.dst_bytes = (size_t)ph * pstride * 4u;
    req.dirty_first_row = 0u;
    req.dirty_end_row = h;
    req.cpu_source = (const uint32_t *)(const void *)g_gpu.bar0_vram;
    req.cpu_pitch_px = w;
    req.cpu_src_bytes = (size_t)h * pitch_b;

    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t1 submit");
    REQUIRE(out.used_zerocopy == 1u, "t1 must use zerocopy");
    REQUIRE(out.reason == G7_ZC_SRC_GPU_ZEROCOPY, "t1 reason");
    REQUIRE(out.uniform.src_gpu_va == bd.gpu_va, "t1 src_gpu_va");
    REQUIRE(g_gpu.cpu_stage_copies == 0u, "t1 zero cpu stage copies");
    REQUIRE(g_gpu.zc_submit_calls == 1u, "t1 zc submit count");
    REQUIRE(out.uniform.base.dst_width == 1396u && out.uniform.base.dst_height == 1117u, "t1 scaled rect");
    REQUIRE(out.uniform.base.dst_x == 166u && out.uniform.base.dst_y == 0u, "t1 centered letterbox");

    /* Compare ALL 1728*(1117+4) pixels (including left/right letterbox margins
     * and sentinel rows 1117..1120) bit-for-bit against independent CPU ref! */
    run_cpu_reference(&out.uniform.base, (const uint32_t *)(const void *)slot_cpu, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.dst_mem, g_gpu.ref_dst_mem, pstride, ph + 4u) == 0u, "t1 exact match");
    REQUIRE(verify_sentinel_rows(g_gpu.dst_mem, pstride, ph, 4u) == 0u, "t1 guard rows intact");

    /* Verify O(1) spot verification passes and detects 1-bit flip. */
    uint32_t bx = 0u, by = 0u, want = 0u, got = 0u;
    REQUIRE(g7_zc_verify_spot_pixels(&out.uniform.base,
                                     (const uint32_t *)(const void *)slot_cpu,
                                     out.result_pixels, 7u, NULL, NULL,
                                     &bx, &by, &want, &got) == G7_ZC_OK,
            "t1 spot verify pass");
    g_gpu.dst_mem[(size_t)out.uniform.base.dst_y * pstride + out.uniform.base.dst_x] ^= 1u;
    REQUIRE(g7_zc_verify_spot_pixels(&out.uniform.base,
                                     (const uint32_t *)(const void *)slot_cpu,
                                     out.result_pixels, 7u, NULL, NULL,
                                     &bx, &by, &want, &got) == G7_ZC_ERR_VERIFY,
            "t1 spot verify catches 1-bit corruption");

    /* Also verify BGRA8 (G7_ZC_FMT_A8R8G8B8 with varying non-FF alpha) via
     * G7_ZC_FMT_ANY_32BPP_BGRX produces identical 30-bit output! */
    bd.surf_id = 102u;
    bd.format = G7_ZC_FMT_A8R8G8B8;
    fill_surface(slot_cpu, w, h, pitch_b, 2u, 0x7au);
    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_OK, "t1 bgra bind");
    g_gpu.retired_fence_seq = 11u;
    REQUIRE(g7_zc_primary_mark_gpu_clean(&zc, 102u, 11u, 0u) == G7_ZC_OK, "t1 bgra clean");
    req.query.format = G7_ZC_FMT_ANY_32BPP_BGRX;
    fill_dst_sentinel(g_gpu.dst_mem, pstride, ph + 4u);
    fill_dst_sentinel(g_gpu.ref_dst_mem, pstride, ph + 4u);
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t1 bgra submit");
    REQUIRE(out.used_zerocopy == 1u, "t1 bgra zerocopy");
    run_cpu_reference(&out.uniform.base, (const uint32_t *)(const void *)slot_cpu, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.dst_mem, g_gpu.ref_dst_mem, pstride, ph + 4u) == 0u, "t1 bgra exact match");

    g7_zc_get_stats(&zc, &st);
    REQUIRE(st.zc_frames == 2u && st.cpu_fallback_frames == 0u, "t1 stats frames");
    REQUIRE(st.barrier_waits == 2u, "t1 barrier waits");
    REQUIRE(st.bytes_saved == 2u * 2u * (uint64_t)h * (uint64_t)pitch_b, "t1 bytes saved");

    *pixels_checked_out = 2u * (uint64_t)pstride * (uint64_t)(ph + 4u);
    return 0;
}

/* ---- T2: 1728x1117 Odd Height (Full, Partial, Clamped Tile, Padded Pitch) */
static int test_t2_1728x1117_odd_height(uint64_t *pixels_checked_out)
{
    struct g7_zc_state zc;
    struct g7_zc_present_ops ops = make_ops();
    struct g7_zc_primary_bind_desc bd;
    struct g7_zc_present_request req;
    struct g7_zc_present_outcome out;
    struct g7_zc_stats st;
    const uint32_t w = 1728u, h = 1117u; /* 1117 % 8 == 5, 1117 % 16 == 13 */
    const uint32_t pitch_b = 1728u * 4u; /* 6912 bytes; 7,720,704 total -> 472 pages */
    const uint32_t pw = 1728u, ph = 1117u, pstride = 1728u;
    const uint32_t page_start = 64u;
    const uint32_t page_cnt = pages_for(h, pitch_b);

    REQUIRE(page_cnt == 472u, "t2 1728x1117 must require exactly 472 16KiB pages");
    reset_sim_knobs();
    REQUIRE(g7_zc_init(&zc, 1u) == G7_ZC_OK, "t2 init");

    uint8_t *slot_cpu = g_gpu.pool_mem + (size_t)page_start * G7_ZC_PAGE_SIZE;
    fill_surface(slot_cpu, w, h, pitch_b, 10u, 0xffu);

    memset(&bd, 0, sizeof(bd));
    bd.surf_id = 201u;
    bd.primary_gpa = SIM_BAR0_GPA;
    bd.width = w;
    bd.height = h;
    bd.pitch_bytes = pitch_b;
    bd.format = G7_ZC_FMT_X8R8G8B8;
    bd.pool_page_start = page_start;
    bd.pool_page_count = page_cnt;
    bd.gpu_va = G7_ZC_POOL_VA_BASE + (uint64_t)page_start * G7_ZC_PAGE_SIZE;
    bd.pool_cpu_ptr = slot_cpu;

    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_OK, "t2 bind");
    g_gpu.retired_fence_seq = 20u;
    REQUIRE(g7_zc_primary_mark_gpu_clean(&zc, 201u, 20u, 0u) == G7_ZC_OK, "t2 clean");

    fill_dst_sentinel(g_gpu.dst_mem, pstride, ph + 8u);
    fill_dst_sentinel(g_gpu.ref_dst_mem, pstride, ph + 8u);

    memset(&req, 0, sizeof(req));
    req.query.primary_gpa = SIM_BAR0_GPA;
    req.query.width = w;
    req.query.height = h;
    req.query.pitch_bytes = pitch_b;
    req.query.format = G7_ZC_FMT_X8R8G8B8;
    req.query.bpp = 32u;
    req.query.vbe_enabled = 1u;
    req.panel_w = pw;
    req.panel_h = ph;
    req.panel_stride_px = pstride;
    req.dst_bytes = (size_t)ph * pstride * 4u;
    req.dirty_first_row = 0u;
    req.dirty_end_row = h;
    req.cpu_source = (const uint32_t *)(const void *)g_gpu.bar0_vram;
    req.cpu_pitch_px = w;
    req.cpu_src_bytes = (size_t)h * pitch_b;

    /* 2a. Full 1728x1117 zero-copy frame */
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t2 full submit");
    REQUIRE(out.used_zerocopy == 1u && out.band_was_clamped == 0u, "t2 full zc");
    REQUIRE(out.bytes_saved_this_frame == 2u * (uint64_t)h * (uint64_t)pitch_b, "t2 bytes saved");
    run_cpu_reference(&out.uniform.base, (const uint32_t *)(const void *)slot_cpu, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.dst_mem, g_gpu.ref_dst_mem, pstride, ph + 8u) == 0u, "t2 full exact");
    REQUIRE(verify_sentinel_rows(g_gpu.dst_mem, pstride, ph, 8u) == 0u, "t2 full oob rows intact");

    /* 2b. Partial bottom 5 rows [1112, 1117) updated in GPU pool */
    for (uint32_t y = 1112u; y < 1117u; ++y) {
        uint32_t *row = (uint32_t *)(void *)(slot_cpu + (size_t)y * pitch_b);
        for (uint32_t x = 0u; x < w; ++x)
            row[x] = gen_pixel(22u, x, y, 0xffu);
    }
    req.dirty_first_row = 1112u;
    req.dirty_end_row = 1117u;
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t2 partial submit");
    REQUIRE(out.used_zerocopy == 1u && out.clamped_first_row == 1112u && out.clamped_end_row == 1117u,
            "t2 partial range");
    run_cpu_reference(&out.uniform.base, (const uint32_t *)(const void *)slot_cpu, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.dst_mem, g_gpu.ref_dst_mem, pstride, ph + 8u) == 0u, "t2 partial exact");
    REQUIRE(verify_sentinel_rows(g_gpu.dst_mem, pstride, ph, 8u) == 0u, "t2 partial oob intact");

    /* 2c. 16-row rounded-up dirty tile [1104, 1120) clamped cleanly to [1104, 1117)! */
    for (uint32_t y = 1104u; y < 1117u; ++y) {
        uint32_t *row = (uint32_t *)(void *)(slot_cpu + (size_t)y * pitch_b);
        for (uint32_t x = 0u; x < w; ++x)
            row[x] = gen_pixel(33u, x, y, 0xffu);
    }
    req.dirty_first_row = 1104u;
    req.dirty_end_row = 1120u; /* > 1117! Must clamp cleanly, never OOB or error */
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t2 clamped submit");
    REQUIRE(out.used_zerocopy == 1u && out.band_was_clamped == 1u, "t2 clamp flag");
    REQUIRE(out.clamped_first_row == 1104u && out.clamped_end_row == 1117u, "t2 clamped bounds");
    REQUIRE((out.uniform.flags & G7_ZC_UNIFORM_FLAG_CLAMPED_BAND) != 0u, "t2 uniform clamp bit");
    run_cpu_reference(&out.uniform.base, (const uint32_t *)(const void *)slot_cpu, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.dst_mem, g_gpu.ref_dst_mem, pstride, ph + 8u) == 0u, "t2 clamped exact");
    REQUIRE(verify_sentinel_rows(g_gpu.dst_mem, pstride, ph, 8u) == 0u, "t2 clamped oob intact");

    /* 2d. Padded pitch (width=1728, pitch_bytes=7168 => 1792 px stride, poison padding) */
    const uint32_t pad_pitch_b = 1792u * 4u;
    const uint32_t pad_page_start = 600u;
    const uint32_t pad_page_cnt = pages_for(h, pad_pitch_b);
    uint8_t *pad_cpu = g_gpu.pool_mem + (size_t)pad_page_start * G7_ZC_PAGE_SIZE;
    fill_surface(pad_cpu, w, h, pad_pitch_b, 44u, 0xffu);

    bd.surf_id = 202u;
    bd.pitch_bytes = pad_pitch_b;
    bd.pool_page_start = pad_page_start;
    bd.pool_page_count = pad_page_cnt;
    bd.gpu_va = G7_ZC_POOL_VA_BASE + (uint64_t)pad_page_start * G7_ZC_PAGE_SIZE;
    bd.pool_cpu_ptr = pad_cpu;
    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_OK, "t2 padded bind");
    g_gpu.retired_fence_seq = 21u;
    REQUIRE(g7_zc_primary_mark_gpu_clean(&zc, 202u, 21u, 0u) == G7_ZC_OK, "t2 padded clean");

    req.query.pitch_bytes = pad_pitch_b;
    req.dirty_first_row = 0u;
    req.dirty_end_row = h;
    fill_dst_sentinel(g_gpu.dst_mem, pstride, ph + 8u);
    fill_dst_sentinel(g_gpu.ref_dst_mem, pstride, ph + 8u);
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t2 padded submit");
    REQUIRE(out.used_zerocopy == 1u, "t2 padded zc");
    REQUIRE(out.uniform.base.src_pitch == 1792u, "t2 padded pitch px");
    REQUIRE((out.uniform.flags & G7_ZC_UNIFORM_FLAG_PADDED_PITCH) != 0u, "t2 padded flag");
    run_cpu_reference(&out.uniform.base, (const uint32_t *)(const void *)pad_cpu, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.dst_mem, g_gpu.ref_dst_mem, pstride, ph + 8u) == 0u, "t2 padded exact");

    g7_zc_get_stats(&zc, &st);
    REQUIRE(st.zc_frames == 4u && st.dirty_band_clamps == 1u, "t2 stats");

    *pixels_checked_out = 4u * (uint64_t)pstride * (uint64_t)(ph + 8u);
    return 0;
}

/* ---- T3: 1920x1080 Zero-Copy & Downscale Refusal ------------------------ */
static int test_t3_1920x1080(uint64_t *pixels_checked_out)
{
    struct g7_zc_state zc;
    struct g7_zc_present_ops ops = make_ops();
    struct g7_zc_primary_bind_desc bd;
    struct g7_zc_present_request req;
    struct g7_zc_present_outcome out;
    const uint32_t w = 1920u, h = 1080u, pitch_b = 1920u * 4u;
    const uint32_t pw = 2560u, ph = 1600u, pstride = 2560u;
    const uint32_t page_start = 128u;
    const uint32_t page_cnt = pages_for(h, pitch_b);

    reset_sim_knobs();
    REQUIRE(g7_zc_init(&zc, 1u) == G7_ZC_OK, "t3 init");

    uint8_t *slot_cpu = g_gpu.pool_mem + (size_t)page_start * G7_ZC_PAGE_SIZE;
    fill_surface(slot_cpu, w, h, pitch_b, 55u, 0xffu);

    memset(&bd, 0, sizeof(bd));
    bd.surf_id = 301u;
    bd.primary_gpa = SIM_BAR0_GPA;
    bd.width = w;
    bd.height = h;
    bd.pitch_bytes = pitch_b;
    bd.format = G7_ZC_FMT_X8R8G8B8;
    bd.pool_page_start = page_start;
    bd.pool_page_count = page_cnt;
    bd.gpu_va = G7_ZC_POOL_VA_BASE + (uint64_t)page_start * G7_ZC_PAGE_SIZE;
    bd.pool_cpu_ptr = slot_cpu;
    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_OK, "t3 bind");
    g_gpu.retired_fence_seq = 30u;
    REQUIRE(g7_zc_primary_mark_gpu_clean(&zc, 301u, 30u, 0u) == G7_ZC_OK, "t3 clean");

    fill_dst_sentinel(g_gpu.dst_mem, pstride, ph + 4u);
    fill_dst_sentinel(g_gpu.ref_dst_mem, pstride, ph + 4u);

    memset(&req, 0, sizeof(req));
    req.query.primary_gpa = SIM_BAR0_GPA;
    req.query.width = w;
    req.query.height = h;
    req.query.pitch_bytes = pitch_b;
    req.query.format = G7_ZC_FMT_X8R8G8B8;
    req.query.bpp = 32u;
    req.query.vbe_enabled = 1u;
    req.panel_w = pw;
    req.panel_h = ph;
    req.panel_stride_px = pstride;
    req.dst_bytes = (size_t)ph * pstride * 4u;
    req.dirty_first_row = 0u;
    req.dirty_end_row = h;
    req.cpu_source = (const uint32_t *)(const void *)g_gpu.bar0_vram;
    req.cpu_pitch_px = w;
    req.cpu_src_bytes = (size_t)h * pitch_b;

    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t3 1920x1080 submit");
    REQUIRE(out.used_zerocopy == 1u, "t3 zc");
    REQUIRE(out.uniform.base.dst_width == 2560u && out.uniform.base.dst_height == 1440u, "t3 scaled");
    REQUIRE(out.uniform.base.dst_x == 0u && out.uniform.base.dst_y == 80u, "t3 letterbox");
    run_cpu_reference(&out.uniform.base, (const uint32_t *)(const void *)slot_cpu, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.dst_mem, g_gpu.ref_dst_mem, pstride, ph + 4u) == 0u, "t3 exact");
    /* Verify top/bottom letterbox bands untouched! */
    REQUIRE(verify_sentinel_rows(g_gpu.dst_mem, pstride, 0u, 80u) == 0u, "t3 top margin intact");
    REQUIRE(verify_sentinel_rows(g_gpu.dst_mem, pstride, 1520u, 80u) == 0u, "t3 bot margin intact");

    /* Downscale refusal: 1920x1080 onto 1728x1117 panel must fail closed with
     * G7_ZC_ERR_BOUNDS without kicking hardware or latching a fault! */
    uint32_t prev_submits = g_gpu.submit_calls;
    req.panel_w = 1728u;
    req.panel_h = 1117u;
    req.panel_stride_px = 1728u;
    req.dst_bytes = (size_t)1117u * 1728u * 4u;
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_ERR_BOUNDS, "t3 downscale refused");
    REQUIRE(out.reason == G7_ZC_SRC_FB_BOUNDS, "t3 downscale reason");
    REQUIRE(g_gpu.submit_calls == prev_submits, "t3 no gpu kick on downscale");
    REQUIRE(g7_zc_is_faulted(&zc) == 0, "t3 downscale does not fault zc");

    *pixels_checked_out = (uint64_t)pstride * (uint64_t)(ph + 4u);
    return 0;
}

/* ---- T4: Guest CPU BAR0 Write -> Automatic Fallback & Re-Promotion ------ */
static int test_t4_cpu_dirty_fallback(uint64_t *pixels_checked_out)
{
    struct g7_zc_state zc;
    struct g7_zc_present_ops ops = make_ops();
    struct g7_zc_primary_bind_desc bd;
    struct g7_zc_present_request req;
    struct g7_zc_present_outcome out;
    struct g7_zc_stats st;
    const uint32_t w = 1728u, h = 1117u, pitch_b = 1728u * 4u;
    const uint32_t pw = 1728u, ph = 1117u, pstride = 1728u;
    const uint32_t page_start = 0u;
    const uint32_t page_cnt = pages_for(h, pitch_b);

    reset_sim_knobs();
    REQUIRE(g7_zc_init(&zc, 1u) == G7_ZC_OK, "t4 init");

    uint8_t *slot_cpu = g_gpu.pool_mem;
    fill_surface(slot_cpu, w, h, pitch_b, 100u, 0xffu);       /* Pattern A in GPU pool */
    fill_surface(g_gpu.bar0_vram, w, h, pitch_b, 1u, 0xffu);  /* Stale Pattern 0 in BAR0 */

    memset(&bd, 0, sizeof(bd));
    bd.surf_id = 401u;
    bd.primary_gpa = SIM_BAR0_GPA;
    bd.width = w;
    bd.height = h;
    bd.pitch_bytes = pitch_b;
    bd.format = G7_ZC_FMT_X8R8G8B8;
    bd.pool_page_start = page_start;
    bd.pool_page_count = page_cnt;
    bd.gpu_va = G7_ZC_POOL_VA_BASE;
    bd.pool_cpu_ptr = slot_cpu;
    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_OK, "t4 bind");
    g_gpu.retired_fence_seq = 40u;
    REQUIRE(g7_zc_primary_mark_gpu_clean(&zc, 401u, 40u, 0u) == G7_ZC_OK, "t4 clean A");

    memset(&req, 0, sizeof(req));
    req.query.primary_gpa = SIM_BAR0_GPA;
    req.query.width = w;
    req.query.height = h;
    req.query.pitch_bytes = pitch_b;
    req.query.format = G7_ZC_FMT_X8R8G8B8;
    req.query.bpp = 32u;
    req.query.vbe_enabled = 1u;
    req.panel_w = pw;
    req.panel_h = ph;
    req.panel_stride_px = pstride;
    req.dst_bytes = (size_t)ph * pstride * 4u;
    req.dirty_first_row = 0u;
    req.dirty_end_row = h;
    req.cpu_source = (const uint32_t *)(const void *)g_gpu.bar0_vram;
    req.cpu_pitch_px = w;
    req.cpu_src_bytes = (size_t)h * pitch_b;

    /* Non-overlapping BAR0 write far outside primary [0, 7.72 MB) must NOT invalidate! */
    REQUIRE(g7_zc_primary_mark_cpu_dirty(&zc, SIM_BAR0_GPA + 0x01000000ULL, 4096u) != 0u,
            "t4 non-overlapping bar0 write");
    fill_dst_sentinel(g_gpu.dst_mem, pstride, ph);
    fill_dst_sentinel(g_gpu.ref_dst_mem, pstride, ph);
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t4 frame1 A");
    REQUIRE(out.used_zerocopy == 1u, "t4 non-overlapping write keeps zc");
    run_cpu_reference(&out.uniform.base, (const uint32_t *)(const void *)slot_cpu, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.dst_mem, g_gpu.ref_dst_mem, pstride, ph) == 0u, "t4 A exact");

    /* Guest CPU paints BAR0 directly with Pattern B! Even a 4-byte write inside
     * the primary GPA range MUST trigger immediate CPU fallback! */
    fill_surface(g_gpu.bar0_vram, w, h, pitch_b, 200u, 0xffu);
    REQUIRE(g7_zc_primary_mark_cpu_dirty(&zc, SIM_BAR0_GPA + 500u * pitch_b + 12u, 4u) != 0u,
            "t4 overlapping bar0 write");

    fill_dst_sentinel(g_gpu.dst_mem, pstride, ph);
    fill_dst_sentinel(g_gpu.ref_dst_mem, pstride, ph);
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t4 frame2 B fallback");
    REQUIRE(out.used_zerocopy == 0u, "t4 must fall back to CPU");
    REQUIRE(out.reason == G7_ZC_SRC_FB_CPU_DIRTY, "t4 reason CPU_DIRTY");
    REQUIRE(out.uniform.src_gpu_va == G7_ZC_PRESENT_SRC_FALLBACK_VA, "t4 fallback VA");
    REQUIRE(g_gpu.cpu_stage_copies == 1u, "t4 cpu staged");
    run_cpu_reference(&out.uniform.base, (const uint32_t *)(const void *)g_gpu.bar0_vram, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.dst_mem, g_gpu.ref_dst_mem, pstride, ph) == 0u,
            "t4 fallback displays fresh Pattern B with ZERO stale Pattern A pixels");

    /* Concurrent-write race protection: batch snapshots epoch, CPU writes BAR0
     * during batch, mark_gpu_clean MUST return G7_ZC_ERR_STALE_EPOCH! */
    uint64_t batch_epoch = 0u;
    REQUIRE(g7_zc_primary_get_cpu_epoch(&zc, 401u, &batch_epoch) == G7_ZC_OK, "t4 get epoch");
    (void)g7_zc_primary_mark_cpu_dirty(&zc, SIM_BAR0_GPA, 64u);
    g_gpu.retired_fence_seq = 41u;
    REQUIRE(g7_zc_primary_mark_gpu_clean(&zc, 401u, 41u, batch_epoch) == G7_ZC_ERR_STALE_EPOCH,
            "t4 stale epoch refused");

    /* Clean re-promotion: accel2d snapshots new epoch, renders Pattern C to GPU pool */
    REQUIRE(g7_zc_primary_get_cpu_epoch(&zc, 401u, &batch_epoch) == G7_ZC_OK, "t4 get epoch2");
    fill_surface(slot_cpu, w, h, pitch_b, 300u, 0xffu);
    g_gpu.retired_fence_seq = 42u;
    REQUIRE(g7_zc_primary_mark_gpu_clean(&zc, 401u, 42u, batch_epoch) == G7_ZC_OK, "t4 clean C");

    fill_dst_sentinel(g_gpu.dst_mem, pstride, ph);
    fill_dst_sentinel(g_gpu.ref_dst_mem, pstride, ph);
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t4 frame3 C repromote");
    REQUIRE(out.used_zerocopy == 1u && out.reason == G7_ZC_SRC_GPU_ZEROCOPY, "t4 repromoted to zc");
    run_cpu_reference(&out.uniform.base, (const uint32_t *)(const void *)slot_cpu, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.dst_mem, g_gpu.ref_dst_mem, pstride, ph) == 0u, "t4 C exact");

    g7_zc_get_stats(&zc, &st);
    REQUIRE(st.zc_frames == 2u && st.cpu_fallback_frames == 1u, "t4 stats");

    *pixels_checked_out = 3u * (uint64_t)pstride * (uint64_t)ph;
    return 0;
}

/* ---- T5: Mode Change, Stride Change & Format Fallback ------------------- */
static int test_t5_mode_stride_format(uint64_t *pixels_checked_out)
{
    struct g7_zc_state zc;
    struct g7_zc_present_ops ops = make_ops();
    struct g7_zc_primary_bind_desc bd;
    struct g7_zc_present_request req;
    struct g7_zc_present_outcome out;
    struct g7_zc_resolved_source res;

    reset_sim_knobs();
    REQUIRE(g7_zc_init(&zc, 1u) == G7_ZC_OK, "t5 init");

    memset(&bd, 0, sizeof(bd));
    bd.surf_id = 501u;
    bd.primary_gpa = SIM_BAR0_GPA;
    bd.width = 1728u;
    bd.height = 1117u;
    bd.pitch_bytes = 1728u * 4u;
    bd.format = G7_ZC_FMT_X8R8G8B8;
    bd.pool_page_start = 0u;
    bd.pool_page_count = pages_for(1117u, 1728u * 4u);
    bd.gpu_va = G7_ZC_POOL_VA_BASE;
    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_OK, "t5 bind");
    g_gpu.retired_fence_seq = 50u;
    REQUIRE(g7_zc_primary_mark_gpu_clean(&zc, 501u, 50u, 0u) == G7_ZC_OK, "t5 clean");

    /* 5a. Resolution change 1728x1117 -> 1280x1024 without rebind -> GEOM_MISMATCH + CPU fallback */
    fill_surface(g_gpu.bar0_vram, 1280u, 1024u, 1280u * 4u, 51u, 0xffu);
    fill_dst_sentinel(g_gpu.dst_mem, 1728u, 1117u);
    fill_dst_sentinel(g_gpu.ref_dst_mem, 1728u, 1117u);
    memset(&req, 0, sizeof(req));
    req.query.primary_gpa = SIM_BAR0_GPA;
    req.query.width = 1280u;
    req.query.height = 1024u;
    req.query.pitch_bytes = 1280u * 4u;
    req.query.format = G7_ZC_FMT_X8R8G8B8;
    req.query.bpp = 32u;
    req.query.vbe_enabled = 1u;
    req.panel_w = 1728u;
    req.panel_h = 1117u;
    req.panel_stride_px = 1728u;
    req.dst_bytes = (size_t)1117u * 1728u * 4u;
    req.dirty_first_row = 0u;
    req.dirty_end_row = 1024u;
    req.cpu_source = (const uint32_t *)(const void *)g_gpu.bar0_vram;
    req.cpu_pitch_px = 1280u;
    req.cpu_src_bytes = (size_t)1024u * 1280u * 4u;

    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t5 mode change fb");
    REQUIRE(out.used_zerocopy == 0u && out.reason == G7_ZC_SRC_FB_GEOM_MISMATCH, "t5 geom mismatch");
    run_cpu_reference(&out.uniform.base, (const uint32_t *)(const void *)g_gpu.bar0_vram, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.dst_mem, g_gpu.ref_dst_mem, 1728u, 1117u) == 0u, "t5 mode fb exact");

    /* 5b. Stride change (pitch_bytes 6912 -> 7168) -> GEOM_MISMATCH */
    req.query.width = 1728u;
    req.query.height = 1117u;
    req.query.pitch_bytes = 1792u * 4u;
    REQUIRE(g7_zc_resolve_source(&zc, &req.query, &res) == G7_ZC_OK, "t5 stride resolve");
    REQUIRE(res.eligible == 0u && res.reason == G7_ZC_SRC_FB_GEOM_MISMATCH, "t5 stride mismatch");

    /* 5c. DISPI virt_width disagrees with pitch_bytes -> GEOM_MISMATCH */
    req.query.pitch_bytes = 1728u * 4u;
    req.query.virt_width = 1792u;
    REQUIRE(g7_zc_resolve_source(&zc, &req.query, &res) == G7_ZC_OK, "t5 vw resolve");
    REQUIRE(res.eligible == 0u && res.reason == G7_ZC_SRC_FB_GEOM_MISMATCH, "t5 vw mismatch");
    req.query.virt_width = 0u;

    /* 5d. Non-32bpp (16bpp), VGA text mode (vbe_enabled=0), unknown format */
    req.query.bpp = 16u;
    REQUIRE(g7_zc_resolve_source(&zc, &req.query, &res) == G7_ZC_OK &&
            res.eligible == 0u && res.reason == G7_ZC_SRC_FB_FORMAT_UNSUPPORTED, "t5 16bpp");
    req.query.bpp = 32u;
    req.query.vbe_enabled = 0u;
    REQUIRE(g7_zc_resolve_source(&zc, &req.query, &res) == G7_ZC_OK &&
            res.eligible == 0u && res.reason == G7_ZC_SRC_FB_FORMAT_UNSUPPORTED, "t5 text mode");
    req.query.vbe_enabled = 1u;
    req.query.format = 99u;
    REQUIRE(g7_zc_resolve_source(&zc, &req.query, &res) == G7_ZC_OK &&
            res.eligible == 0u && res.reason == G7_ZC_SRC_FB_FORMAT_UNSUPPORTED, "t5 bad fmt");

    *pixels_checked_out = (uint64_t)1728u * 1117u;
    return 0;
}

/* ---- T6: DISPI Y-Offset & X-Offset Panning + Double-Buffered Flip ------- */
static int test_t6_dispi_panning_and_flip(uint64_t *pixels_checked_out)
{
    struct g7_zc_state zc;
    struct g7_zc_present_ops ops = make_ops();
    struct g7_zc_primary_bind_desc bdA, bdB;
    struct g7_zc_present_request req;
    struct g7_zc_present_outcome out;
    struct g7_zc_resolved_source res;
    const uint32_t w = 1280u, h = 1024u, pitch_b = 1280u * 4u;
    const uint32_t buf_b_off = h * pitch_b; /* 5,242,880 B => YOff = 1024, XOff = 0 */
    const uint32_t pw = 1728u, ph = 1117u, pstride = 1728u;
    const uint32_t pages = pages_for(h, pitch_b); /* 320 */

    reset_sim_knobs();
    REQUIRE(g7_zc_init(&zc, 1u) == G7_ZC_OK, "t6 init");

    uint8_t *slotA = g_gpu.pool_mem + (size_t)0u * G7_ZC_PAGE_SIZE;
    uint8_t *slotB = g_gpu.pool_mem + (size_t)pages * G7_ZC_PAGE_SIZE;
    fill_surface(slotA, w, h, pitch_b, 61u, 0xffu);
    fill_surface(slotB, w, h, pitch_b, 62u, 0xffu);

    memset(&bdA, 0, sizeof(bdA));
    bdA.surf_id = 601u;
    bdA.primary_gpa = SIM_BAR0_GPA;
    bdA.byte_offset = 0u;
    bdA.width = w;
    bdA.height = h;
    bdA.pitch_bytes = pitch_b;
    bdA.format = G7_ZC_FMT_X8R8G8B8;
    bdA.pool_page_start = 0u;
    bdA.pool_page_count = pages;
    bdA.gpu_va = G7_ZC_POOL_VA_BASE;

    bdB = bdA;
    bdB.surf_id = 602u;
    bdB.byte_offset = buf_b_off;
    bdB.pool_page_start = pages;
    bdB.gpu_va = G7_ZC_POOL_VA_BASE + (uint64_t)pages * G7_ZC_PAGE_SIZE;

    REQUIRE(g7_zc_primary_bind(&zc, &bdA) == G7_ZC_OK, "t6 bind A");
    REQUIRE(g7_zc_primary_bind(&zc, &bdB) == G7_ZC_OK, "t6 bind B");
    g_gpu.retired_fence_seq = 60u;
    REQUIRE(g7_zc_primary_mark_gpu_clean(&zc, 601u, 60u, 0u) == G7_ZC_OK, "t6 clean A");
    REQUIRE(g7_zc_primary_mark_gpu_clean(&zc, 602u, 60u, 0u) == G7_ZC_OK, "t6 clean B");

    memset(&req, 0, sizeof(req));
    req.query.primary_gpa = SIM_BAR0_GPA;
    req.query.width = w;
    req.query.height = h;
    req.query.pitch_bytes = pitch_b;
    req.query.format = G7_ZC_FMT_X8R8G8B8;
    req.query.bpp = 32u;
    req.query.vbe_enabled = 1u;
    req.query.virt_width = w;
    req.panel_w = pw;
    req.panel_h = ph;
    req.panel_stride_px = pstride;
    req.dst_bytes = (size_t)ph * pstride * 4u;
    req.dirty_first_row = 0u;
    req.dirty_end_row = h;
    req.cpu_source = (const uint32_t *)(const void *)g_gpu.bar0_vram;
    req.cpu_pitch_px = w;
    req.cpu_src_bytes = (size_t)h * pitch_b;

    /* 6a. YOff=0 -> Primary A zero-copy */
    fill_dst_sentinel(g_gpu.dst_mem, pstride, ph);
    fill_dst_sentinel(g_gpu.ref_dst_mem, pstride, ph);
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t6 A submit");
    REQUIRE(out.used_zerocopy == 1u && out.bound_surf_id == 601u, "t6 selected A");
    run_cpu_reference(&out.uniform.base, (const uint32_t *)(const void *)slotA, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.dst_mem, g_gpu.ref_dst_mem, pstride, ph) == 0u, "t6 A exact");

    /* 6b. Flip DISPI YOff=1024 -> Primary B zero-copy! */
    req.query.dispi_y_offset = 1024u;
    fill_dst_sentinel(g_gpu.dst_mem, pstride, ph);
    fill_dst_sentinel(g_gpu.ref_dst_mem, pstride, ph);
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t6 B submit");
    REQUIRE(out.used_zerocopy == 1u && out.bound_surf_id == 602u, "t6 selected B");
    REQUIRE(out.uniform.src_gpu_va == bdB.gpu_va, "t6 B gpu_va");
    run_cpu_reference(&out.uniform.base, (const uint32_t *)(const void *)slotB, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.dst_mem, g_gpu.ref_dst_mem, pstride, ph) == 0u, "t6 B exact");

    /* 6c. Unbound mid-screen DISPI Y-pan (YOff=37) -> OFFSET_MISMATCH + CPU fallback */
    req.query.dispi_y_offset = 37u;
    fill_surface(g_gpu.bar0_vram, w, h, pitch_b, 63u, 0xffu);
    fill_dst_sentinel(g_gpu.dst_mem, pstride, ph);
    fill_dst_sentinel(g_gpu.ref_dst_mem, pstride, ph);
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t6 pan y fallback");
    REQUIRE(out.used_zerocopy == 0u && out.reason == G7_ZC_SRC_FB_OFFSET_MISMATCH, "t6 ypan mismatch");
    run_cpu_reference(&out.uniform.base, (const uint32_t *)(const void *)g_gpu.bar0_vram, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.dst_mem, g_gpu.ref_dst_mem, pstride, ph) == 0u, "t6 ypan exact");

    /* 6d. Unbound DISPI X-pan (XOff=16, YOff=0) -> OFFSET_MISMATCH */
    req.query.dispi_y_offset = 0u;
    req.query.dispi_x_offset = 16u;
    REQUIRE(g7_zc_resolve_source(&zc, &req.query, &res) == G7_ZC_OK &&
            res.eligible == 0u && res.reason == G7_ZC_SRC_FB_OFFSET_MISMATCH, "t6 xpan mismatch");

    /* 6e. Odd-height 1728x1117 16 KiB-aligned double-buffer flip:
     * byte_offset = 472 * 16384 = 7,733,248 = (1118 * 1728 + 1408) * 4!
     * Matches modes.inc scanout() exact (YOff=1118, XOff=1408) encoding! */
    struct g7_zc_primary_bind_desc bdOdd;
    memset(&bdOdd, 0, sizeof(bdOdd));
    bdOdd.surf_id = 603u;
    bdOdd.primary_gpa = SIM_BAR0_GPA;
    bdOdd.byte_offset = 472u * 16384u;
    bdOdd.width = 1728u;
    bdOdd.height = 1117u;
    bdOdd.pitch_bytes = 1728u * 4u;
    bdOdd.format = G7_ZC_FMT_X8R8G8B8;
    bdOdd.pool_page_start = 1000u;
    bdOdd.pool_page_count = 472u;
    bdOdd.gpu_va = G7_ZC_POOL_VA_BASE + (uint64_t)1000u * G7_ZC_PAGE_SIZE;
    REQUIRE(g7_zc_primary_bind(&zc, &bdOdd) == G7_ZC_OK, "t6 odd flip bind");
    REQUIRE(g7_zc_primary_mark_gpu_clean(&zc, 603u, 60u, 0u) == G7_ZC_OK, "t6 odd flip clean");

    struct g7_zc_scanout_query qOdd;
    memset(&qOdd, 0, sizeof(qOdd));
    qOdd.primary_gpa = SIM_BAR0_GPA;
    qOdd.width = 1728u;
    qOdd.height = 1117u;
    qOdd.pitch_bytes = 1728u * 4u;
    qOdd.format = G7_ZC_FMT_X8R8G8B8;
    qOdd.bpp = 32u;
    qOdd.vbe_enabled = 1u;
    qOdd.virt_width = 1728u;
    qOdd.dispi_y_offset = 1118u;
    qOdd.dispi_x_offset = 1408u;
    REQUIRE(g7_zc_resolve_source(&zc, &qOdd, &res) == G7_ZC_OK, "t6 odd flip resolve");
    REQUIRE(res.eligible == 1u && res.surf_id == 603u && res.gpu_va == bdOdd.gpu_va,
            "t6 odd-height 16KiB flip resolves exact slot");

    *pixels_checked_out = 3u * (uint64_t)pstride * (uint64_t)ph;
    return 0;
}

/* ---- T7: LRU Eviction Pin/Unpin Safety & Zero Pin Leaks ----------------- */
static int test_t7_lru_eviction_pin_safety(void)
{
    struct g7_zc_state zc;
    struct g7_zc_present_ops ops = make_ops();
    struct g7_zc_primary_bind_desc bd;
    struct g7_zc_present_request req;
    struct g7_zc_present_outcome out;
    struct g7_zc_resolved_source res;
    struct g7_zc_stats st;
    const uint32_t w = 1280u, h = 1024u, pitch_b = 1280u * 4u;

    reset_sim_knobs();
    REQUIRE(g7_zc_init(&zc, 1u) == G7_ZC_OK, "t7 init");

    memset(&bd, 0, sizeof(bd));
    bd.surf_id = 701u;
    bd.primary_gpa = SIM_BAR0_GPA;
    bd.width = w;
    bd.height = h;
    bd.pitch_bytes = pitch_b;
    bd.format = G7_ZC_FMT_X8R8G8B8;
    bd.pool_page_start = 0u;
    bd.pool_page_count = pages_for(h, pitch_b);
    bd.gpu_va = G7_ZC_POOL_VA_BASE;
    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_OK, "t7 bind");
    g_gpu.retired_fence_seq = 70u;
    REQUIRE(g7_zc_primary_mark_gpu_clean(&zc, 701u, 70u, 0u) == G7_ZC_OK, "t7 clean");

    memset(&req, 0, sizeof(req));
    req.query.primary_gpa = SIM_BAR0_GPA;
    req.query.width = w;
    req.query.height = h;
    req.query.pitch_bytes = pitch_b;
    req.query.format = G7_ZC_FMT_X8R8G8B8;
    req.query.bpp = 32u;
    req.query.vbe_enabled = 1u;
    req.panel_w = 1728u;
    req.panel_h = 1117u;
    req.panel_stride_px = 1728u;
    req.dst_bytes = (size_t)1117u * 1728u * 4u;
    req.dirty_first_row = 0u;
    req.dirty_end_row = h;
    req.cpu_source = (const uint32_t *)(const void *)g_gpu.bar0_vram;
    req.cpu_pitch_px = w;
    req.cpu_src_bytes = (size_t)h * pitch_b;

    /* Arm in-flight probe inside submit_present_gpu! */
    g_gpu.inflight_zc_ctx = &zc;
    g_gpu.inflight_probe_surf_id = 701u;
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t7 submit");
    REQUIRE(out.used_zerocopy == 1u, "t7 used zc");
    REQUIRE(g_gpu.inflight_probe_ran == 1, "t7 probe executed in flight");
    REQUIRE(g_gpu.inflight_was_pinned == 1, "t7 pinned in flight");
    REQUIRE(g_gpu.inflight_can_evict == 0, "t7 eviction vetoed in flight");
    REQUIRE(g_gpu.inflight_evict_rc == G7_ZC_ERR_PINNED, "t7 evict_notify refused in flight");
    REQUIRE(g_gpu.inflight_rebind_rc == G7_ZC_ERR_PINNED, "t7 mutating bind refused in flight");
    REQUIRE(g_gpu.pin_calls == 1u && g_gpu.unpin_calls == 1u && g_gpu.currently_pinned_surf == 0u,
            "t7 balanced external pin/unpin");
    REQUIRE(g7_zc_primary_is_pinned(&zc, 701u) == 0 && g7_zc_primary_can_evict(&zc, 701u) == 1,
            "t7 unpinned after retirement");

    /* Inject submit error -> verify ZERO pin leak! */
    g_gpu.inflight_zc_ctx = NULL;
    g_gpu.force_submit_fail = 1;
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_ERR_SUBMIT, "t7 err submit");
    REQUIRE(g7_zc_primary_is_pinned(&zc, 701u) == 0 && g_gpu.currently_pinned_surf == 0u,
            "t7 zero pin leak on submit error");
    REQUIRE(g_gpu.pin_calls == 2u && g_gpu.unpin_calls == 2u, "t7 balanced pin on err");
    g_gpu.force_submit_fail = 0;

    /* Inject external pin_accel2d_slot refusal -> atomic CPU fallback! */
    g_gpu.force_pin_fail = 1;
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t7 pin conflict fb");
    REQUIRE(out.used_zerocopy == 0u && out.reason == G7_ZC_SRC_FB_PIN_CONFLICT, "t7 pin conflict reason");
    REQUIRE(g7_zc_primary_is_pinned(&zc, 701u) == 0, "t7 unpinned after conflict");
    g_gpu.force_pin_fail = 0;

    /* Now evict after unpin -> succeeds and next frame falls back cleanly! */
    REQUIRE(g7_zc_primary_evict_notify(&zc, 701u) == G7_ZC_OK, "t7 post-unpin evict");
    REQUIRE(g7_zc_resolve_source(&zc, &req.query, &res) == G7_ZC_OK &&
            res.eligible == 0u && res.reason == G7_ZC_SRC_FB_GPU_NOT_CLEAN, "t7 evicted resolves fb");

    g7_zc_get_stats(&zc, &st);
    REQUIRE(st.evictions_blocked >= 2u && st.pin_conflicts == 1u, "t7 stats");
    return 0;
}

/* ---- T8: Fence Ordering, Invalid VA Rejection & Fault Isolation --------- */
static int test_t8_fence_va_and_fault_isolation(void)
{
    struct g7_zc_state zc;
    struct g7_zc_present_ops ops = make_ops();
    struct g7_zc_primary_bind_desc bd;
    struct g7_zc_present_request req;
    struct g7_zc_present_outcome out;
    struct g7_zc_resolved_source res;
    const uint32_t w = 1280u, h = 1024u, pitch_b = 1280u * 4u;

    reset_sim_knobs();
    REQUIRE(g7_zc_init(&zc, 1u) == G7_ZC_OK, "t8 init");

    /* 8a. Reject bad GPU VAs and pool bounds at bind time */
    memset(&bd, 0, sizeof(bd));
    bd.surf_id = 801u;
    bd.primary_gpa = SIM_BAR0_GPA;
    bd.width = w;
    bd.height = h;
    bd.pitch_bytes = pitch_b;
    bd.format = G7_ZC_FMT_X8R8G8B8;
    bd.pool_page_start = 0u;
    bd.pool_page_count = pages_for(h, pitch_b);

    bd.gpu_va = G7_ZC_ZERO_PAGE_VA; /* Unmapped Vulkan zero page */
    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_ERR_INVALID_VA, "t8 reject zero page VA");

    bd.gpu_va = G7_ZC_PRESENT_DST_VA; /* Aliases destination */
    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_ERR_INVALID_VA, "t8 reject dst VA");

    bd.gpu_va = G7_ZC_POOL_VA_BASE + 0x100u; /* Misaligned */
    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_ERR_INVALID_VA, "t8 reject unaligned VA");

    bd.gpu_va = G7_ZC_POOL_VA_BASE;
    bd.pool_page_count = 10u; /* Too small for 1280x1024 */
    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_ERR_INVALID_VA, "t8 reject short pool pages");

    bd.pool_page_start = 8100u;
    bd.pool_page_count = 200u; /* Exceeds 8192-page 128 MiB pool */
    bd.gpu_va = G7_ZC_POOL_VA_BASE + (uint64_t)8100u * G7_ZC_PAGE_SIZE;
    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_ERR_INVALID_VA, "t8 reject pool overflow");

    bd.pool_page_start = 0u;
    bd.pool_page_count = pages_for(h, pitch_b);
    bd.gpu_va = G7_ZC_PRESENT_GOP_DST_VA; /* Aliases direct-GOP destination */
    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_ERR_INVALID_VA, "t8 reject gop_dst VA");

    /* Valid bind */
    bd.pool_page_start = 0u;
    bd.pool_page_count = pages_for(h, pitch_b);
    bd.gpu_va = G7_ZC_POOL_VA_BASE;
    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_OK, "t8 valid bind");
    g_gpu.retired_fence_seq = 80u;
    REQUIRE(g7_zc_primary_mark_gpu_clean(&zc, 801u, 80u, 0u) == G7_ZC_OK, "t8 clean");

    memset(&req, 0, sizeof(req));
    req.query.primary_gpa = SIM_BAR0_GPA;
    req.query.width = w;
    req.query.height = h;
    req.query.pitch_bytes = pitch_b;
    req.query.format = G7_ZC_FMT_X8R8G8B8;
    req.query.bpp = 32u;
    req.query.vbe_enabled = 1u;
    req.panel_w = 1728u;
    req.panel_h = 1117u;
    req.panel_stride_px = 1728u;
    req.dst_bytes = (size_t)1117u * 1728u * 4u;
    req.dirty_first_row = 0u;
    req.dirty_end_row = h;
    req.cpu_source = (const uint32_t *)(const void *)g_gpu.bar0_vram;
    req.cpu_pitch_px = w;
    req.cpu_src_bytes = (size_t)h * pitch_b;

    /* 8a2. Invalid request dst_gpu_va rejected before GPU kick */
    req.dst_gpu_va = UINT64_C(0x4500000000);
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_ERR_INVALID_VA &&
            out.reason == G7_ZC_SRC_FB_VA_INVALID, "t8 reject invalid dst_gpu_va");
    req.dst_gpu_va = 0u;

    /* 8b. Stale fence (observed < required) -> refuses unordered read, falls back! */
    g_gpu.force_fence_stale = 1;
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t8 stale fence fb");
    REQUIRE(out.used_zerocopy == 0u && out.reason == G7_ZC_SRC_FB_BARRIER_FAILED, "t8 stale barrier reason");
    REQUIRE(g7_zc_primary_is_pinned(&zc, 801u) == 0, "t8 unpinned after stale fence");
    g_gpu.force_fence_stale = 0;

    /* 8c. Fence wait error -> refuses ZC, falls back cleanly */
    g_gpu.force_fence_fail = 1;
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t8 err fence fb");
    REQUIRE(out.used_zerocopy == 0u && out.reason == G7_ZC_SRC_FB_BARRIER_FAILED, "t8 err barrier reason");
    g_gpu.force_fence_fail = 0;

    /* 8d. accel2d unhealthy -> falls back cleanly */
    g_gpu.accel2d_healthy = 0;
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t8 unhealthy accel2d fb");
    REQUIRE(out.used_zerocopy == 0u && out.reason == G7_ZC_SRC_FB_FAULTED, "t8 unhealthy reason");
    g_gpu.accel2d_healthy = 1;

    /* 8e. Coordinator fault latch -> refuses ZC and new binds permanently */
    g7_zc_mark_faulted(&zc);
    REQUIRE(g7_zc_is_faulted(&zc) == 1, "t8 faulted latched");
    REQUIRE(g7_zc_primary_bind(&zc, &bd) == G7_ZC_ERR_FAULTED, "t8 bind rejected when faulted");
    REQUIRE(g7_zc_resolve_source(&zc, &req.query, &res) == G7_ZC_OK &&
            res.eligible == 0u && res.reason == G7_ZC_SRC_FB_FAULTED, "t8 resolve faulted");
    REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK &&
            out.used_zerocopy == 0u && out.reason == G7_ZC_SRC_FB_FAULTED, "t8 faulted falls back");

    return 0;
}

/* ---- T9: G7ZeroCopyScanout.inc BSP Glue Integration E2E ----------------- */
static int test_t9_bsp_inc_glue(uint64_t *pixels_checked_out)
{
    CSM_MACHINE M;
    UEFI_CSM_HOST_CTX Host;
    struct g7_zc_primary_bind_desc bd;
    const uint32_t w = 1728u, h = 1117u, pitch_b = 1728u * 4u;
    const uint32_t page_start = 100u;
    const uint32_t page_cnt = pages_for(h, pitch_b);

    reset_sim_knobs();
    g_mock_vcpu_id = 0u;
    g_mock_present_ready = CSM_TRUE;
    g_mock_abort_calls = 0u;
    g_mock_gop_copies = 0u;

    memset(&M, 0, sizeof(M));
    M.Vga.Bpp = 32u;
    M.Vga.VbeEnabled = CSM_TRUE;
    M.Vga.BgaRegs[6] = (uint16_t)w;
    M.Vga.G7Accel2d.Status = G7_2D_STATUS_IDLE;
    M.Vga.G7Accel2d.Caps = G7_2D_CAPS_CORE | G7_2D_CAP_BACKEND_G15C;

    memset(&Host, 0, sizeof(Host));
    Host.FbBase = g_gpu.gop_fb;
    Host.GopW = w;
    Host.GopH = h;
    Host.FbStride = w;
    Host.FbIs30Bit = CSM_TRUE;
    Host.FullHeightScale = CSM_TRUE;
    Host.Machine = &M;

    REQUIRE(G7ZeroCopyInit(&M) == CSM_TRUE, "t9 init");
    REQUIRE((M.Vga.G7Accel2d.Caps & G7_2D_CAP_ZEROCOPY_SCANOUT) != 0u,
            "t9 advertises G7_2D_CAP_ZEROCOPY_SCANOUT");

    uint8_t *slot_cpu = g_gpu.pool_mem + (size_t)page_start * G7_ZC_PAGE_SIZE;
    fill_surface(slot_cpu, w, h, pitch_b, 90u, 0xffu);
    fill_surface(g_gpu.bar0_vram, w, h, pitch_b, 5u, 0xffu);

    memset(&bd, 0, sizeof(bd));
    bd.surf_id = 901u;
    bd.primary_gpa = SIM_BAR0_GPA;
    bd.width = w;
    bd.height = h;
    bd.pitch_bytes = pitch_b;
    bd.format = G7_ZC_FMT_A8R8G8B8; /* Tests G7_ZC_FMT_ANY_32BPP_BGRX in .inc! */
    bd.pool_page_start = page_start;
    bd.pool_page_count = page_cnt;
    bd.gpu_va = G7_ZC_POOL_VA_BASE + (uint64_t)page_start * G7_ZC_PAGE_SIZE;
    bd.pool_cpu_ptr = slot_cpu;

    REQUIRE(G7ZeroCopyOnAccel2dPrimaryBind(&bd) == G7_ZC_OK, "t9 bind");
    g_gpu.retired_fence_seq = 91u;
    REQUIRE(G7ZeroCopyOnAccel2dBatchRetired(&M, 901u, 91u, 0u) == G7_ZC_OK, "t9 batch retired");
    REQUIRE(M.Vga.Dirty == CSM_TRUE, "t9 sets Vga.Dirty without CPU readback");
    REQUIRE(G7ZeroCopyCanEvictSlot(901u) == CSM_TRUE, "t9 can evict when idle");

    /* Exercise G7_ZC_PRESENT_DST_VA copy-to-GOP fallback path in T9 by refusing
     * GOP map once; T10 exercises full 3456x2234 direct-to-GOP (G7P_GOP_DST_VA). */
    g_gpu.force_gop_map_fail = 1;
    memset(g_gpu.gop_fb, 0, (size_t)w * h * 4u);
    fill_dst_sentinel(g_gpu.ref_dst_mem, w, h);
    REQUIRE(G7ZeroCopyTryPresentFrame(&Host, &M,
                                      (const uint32_t *)(const void *)g_gpu.bar0_vram,
                                      w, h, w, 0u, h, CSM_TRUE) == G7_ZC_TRY_PRESENTED,
            "t9 zc present succeeds");
    REQUIRE(g_mock_gop_copies == 1u && Host.PresentCount == 0u,
            "t9 copied to GOP without duplicate Host.PresentCount++");
    REQUIRE(g_gpu.cpu_stage_copies == 0u, "t9 zero cpu staging");

    /* Immediate repeat with identical fence/slot and !NeedClear -> G7_ZC_TRY_SKIPPED! */
    uint32_t prev_submits = g_gpu.submit_calls;
    REQUIRE(G7ZeroCopyTryPresentFrame(&Host, &M,
                                      (const uint32_t *)(const void *)g_gpu.bar0_vram,
                                      w, h, w, 0u, h, CSM_FALSE) == G7_ZC_TRY_SKIPPED,
            "t9 idle frame skipped with 0 GPU submits");
    REQUIRE(g_gpu.submit_calls == prev_submits && g_mock_gop_copies == 1u,
            "t9 idle skip issued 0 submits and 0 panel copies");

    struct g7_present ref_p = {w, h, w, w, h, w, 0u, 0u, 0u, h};
    run_cpu_reference(&ref_p, (const uint32_t *)(const void *)slot_cpu, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.gop_fb, g_gpu.ref_dst_mem, w, h) == 0u, "t9 GOP pixels exact");

    /* Direct guest CPU BAR0 write -> TryPresentFrame returns G7_ZC_TRY_FALLBACK so
     * G7PresentFrame takes its CPU BAR0 snapshot path! */
    G7ZeroCopyOnGuestBar0Write(&M, SIM_BAR0_GPA + 128u, 256u);
    REQUIRE(G7ZeroCopyTryPresentFrame(&Host, &M,
                                      (const uint32_t *)(const void *)g_gpu.bar0_vram,
                                      w, h, w, 0u, h, CSM_FALSE) == G7_ZC_TRY_FALLBACK,
            "t9 bar0 write forces fallback to G7PresentFrame CPU path");

    /* Re-promote, then verify VBE mode/pan invalidation, SYNC_FROM_CPU, and slot eviction! */
    g_gpu.retired_fence_seq = 92u;
    REQUIRE(G7ZeroCopyOnAccel2dBatchRetired(&M, 901u, 92u, 0u) == G7_ZC_OK, "t9 repromote 1");
    G7ZeroCopyOnVbeModeOrPanChange(&M);
    REQUIRE(G7ZeroCopyTryPresentFrame(&Host, &M,
                                      (const uint32_t *)(const void *)g_gpu.bar0_vram,
                                      w, h, w, 0u, h, CSM_FALSE) == G7_ZC_TRY_FALLBACK,
            "t9 mode/pan invalidates slot");

    g_gpu.retired_fence_seq = 93u;
    REQUIRE(G7ZeroCopyOnAccel2dBatchRetired(&M, 901u, 93u, 0u) == G7_ZC_OK, "t9 repromote 2");
    G7ZeroCopyOnAccel2dSyncOp(G7_2D_SYNC_FROM_CPU, 901u);
    REQUIRE(G7ZeroCopyTryPresentFrame(&Host, &M,
                                      (const uint32_t *)(const void *)g_gpu.bar0_vram,
                                      w, h, w, 0u, h, CSM_FALSE) == G7_ZC_TRY_FALLBACK,
            "t9 SYNC_FROM_CPU invalidates slot");

    REQUIRE(G7ZeroCopyOnSlotEvicted(901u) == G7_ZC_OK, "t9 slot evicted cleanly");
    G7ZeroCopyOnAccel2dSyncOp(G7_2D_SYNC_UNREGISTER, 901u);

    /* Abort strips G7_2D_CAP_ZEROCOPY_SCANOUT cleanly! */
    G7ZeroCopyAbort(&M);
    REQUIRE((M.Vga.G7Accel2d.Caps & G7_2D_CAP_ZEROCOPY_SCANOUT) == 0u,
            "t9 abort clears ZC capability bit");
    REQUIRE(g7_zc_is_faulted(&gG7ZcState) == 1, "t9 abort latches fault");

    *pixels_checked_out = (uint64_t)w * (uint64_t)h;
    return 0;
}

/* ---- T10: Native 3456x2234 Direct-to-GOP (G7P_GOP_DST_VA) + Dirty Rows + Idle Skip */
static int test_t10_3456x2234_direct_gop_and_idle_skip(uint64_t *pixels_checked_out,
                                                       uint64_t *direct_gop_out,
                                                       uint64_t *idle_skipped_out)
{
    CSM_MACHINE M;
    UEFI_CSM_HOST_CTX Host;
    struct g7_zc_primary_bind_desc bd;
    const uint32_t w = 3456u, h = 2234u, pitch_b = 3456u * 4u;
    /* Place primary above 64 MiB mark (page 4096 = +64 MiB) to prove 128 MiB pool! */
    const uint32_t page_start = 4096u;
    const uint32_t page_cnt = pages_for(h, pitch_b); /* 1885 pages = 30,883,840 B */

    REQUIRE(page_cnt == 1885u, "t10 3456x2234 must require exactly 1885 16KiB pages");
    REQUIRE((((uintptr_t)g_gpu.gop_fb) & (G7_ZC_PAGE_SIZE - 1u)) == 0u, "t10 gop_fb 16KiB aligned");

    reset_sim_knobs();
    g_mock_vcpu_id = 0u;
    g_mock_present_ready = CSM_TRUE;
    g_mock_abort_calls = 0u;
    g_mock_gop_copies = 0u;

    memset(&M, 0, sizeof(M));
    M.Vga.Bpp = 32u;
    M.Vga.VbeEnabled = CSM_TRUE;
    M.Vga.BgaRegs[6] = (uint16_t)w;
    M.Vga.G7Accel2d.Status = G7_2D_STATUS_IDLE;
    M.Vga.G7Accel2d.Caps = G7_2D_CAPS_CORE | G7_2D_CAP_BACKEND_G15C;

    memset(&Host, 0, sizeof(Host));
    Host.FbBase = g_gpu.gop_fb;
    Host.GopW = w;
    Host.GopH = h;
    Host.FbStride = w;
    Host.FbIs30Bit = CSM_TRUE;
    Host.FullHeightScale = CSM_TRUE;
    Host.Machine = &M;

    REQUIRE(G7ZeroCopyInit(&M) == CSM_TRUE, "t10 init");

    uint8_t *slot_cpu = g_gpu.pool_mem + (size_t)page_start * G7_ZC_PAGE_SIZE;
    fill_surface(slot_cpu, w, h, pitch_b, 110u, 0xffu);
    fill_surface(g_gpu.bar0_vram, w, h, pitch_b, 7u, 0xffu); /* Stale BAR0 */

    memset(&bd, 0, sizeof(bd));
    bd.surf_id = 1001u;
    bd.primary_gpa = SIM_BAR0_GPA;
    bd.width = w;
    bd.height = h;
    bd.pitch_bytes = pitch_b;
    bd.format = G7_ZC_FMT_X8R8G8B8;
    bd.pool_page_start = page_start;
    bd.pool_page_count = page_cnt;
    bd.gpu_va = G7_ZC_POOL_VA_BASE + (uint64_t)page_start * G7_ZC_PAGE_SIZE;
    bd.pool_cpu_ptr = slot_cpu;

    REQUIRE(G7ZeroCopyOnAccel2dPrimaryBind(&bd) == G7_ZC_OK, "t10 bind 3456x2234 in upper 64MiB");
    g_gpu.retired_fence_seq = 100u;
    REQUIRE(G7ZeroCopyOnAccel2dBatchRetired(&M, 1001u, 100u, 0u) == G7_ZC_OK, "t10 clean");

    /* 10a. Full native 3456x2234 direct-to-GOP (G7P_GOP_DST_VA, panel_us = 0!) */
    fill_dst_sentinel(g_gpu.gop_fb, w, h);
    fill_dst_sentinel(g_gpu.ref_dst_mem, w, h);
    REQUIRE(G7ZeroCopyTryPresentFrame(&Host, &M,
                                      (const uint32_t *)(const void *)g_gpu.bar0_vram,
                                      w, h, w, 0u, h, CSM_TRUE) == G7_ZC_TRY_PRESENTED,
            "t10 full direct-to-GOP present");
    REQUIRE(g_gpu.gop_map_calls == 1u && g_gpu.gop_mapped == 1, "t10 mapped GOP once");
    REQUIRE(g_gpu.direct_gop_submit_calls == 1u && g_gpu.last_dst_gpu_va == G7_ZC_PRESENT_GOP_DST_VA,
            "t10 targeted G7P_GOP_DST_VA");
    REQUIRE((g_gpu.last_uniform_flags & G7_ZC_UNIFORM_FLAG_DIRECT_GOP) != 0u, "t10 direct GOP flag");
    REQUIRE(g_mock_gop_copies == 0u, "t10 ZERO G7PresentCopyToGop calls (panel_us = 0)");
    REQUIRE(g_gpu.cpu_stage_copies == 0u && Host.PresentCount == 0u, "t10 zero cpu copy & no dup count");

    struct g7_present ref_full = {w, h, w, w, h, w, 0u, 0u, 0u, h};
    run_cpu_reference(&ref_full, (const uint32_t *)(const void *)slot_cpu, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.gop_fb, g_gpu.ref_dst_mem, w, h) == 0u,
            "t10 3456x2234 direct-to-GOP 7,720,704 pixels bit-exact");

    /* 10b. Idle frame (same surf/fence/pan/geom, !NeedClear) -> G7_ZC_TRY_SKIPPED! */
    REQUIRE(G7ZeroCopyTryPresentFrame(&Host, &M,
                                      (const uint32_t *)(const void *)g_gpu.bar0_vram,
                                      w, h, w, 0u, h, CSM_FALSE) == G7_ZC_TRY_SKIPPED,
            "t10 idle frame skipped");
    REQUIRE(g_gpu.submit_calls == 1u && g_gpu.direct_gop_submit_calls == 1u && g_mock_gop_copies == 0u,
            "t10 idle skip burned 0 GPU submits & 0 panel copies");

    /* 10c. Accel2D partial update [900, 964) forwarded into direct-to-GOP! */
    for (uint32_t y = 900u; y < 964u; ++y) {
        uint32_t *row = (uint32_t *)(void *)(slot_cpu + (size_t)y * pitch_b);
        for (uint32_t x = 0u; x < w; ++x)
            row[x] = gen_pixel(222u, x, y, 0xffu);
    }
    g_gpu.dirty_surf_id = 1001u;
    g_gpu.dirty_min_y = 900u;
    g_gpu.dirty_max_y = 964u;
    g_gpu.dirty_valid = 1;
    g_gpu.retired_fence_seq = 101u;
    REQUIRE(G7ZeroCopyOnAccel2dBatchRetired(&M, 1001u, 101u, 0u) == G7_ZC_OK, "t10 clean partial");

    REQUIRE(G7ZeroCopyTryPresentFrame(&Host, &M,
                                      (const uint32_t *)(const void *)g_gpu.bar0_vram,
                                      w, h, w, 0u, h, CSM_FALSE) == G7_ZC_TRY_PRESENTED,
            "t10 dirty-band direct-to-GOP present");
    REQUIRE(g_gpu.submit_calls == 2u && g_gpu.direct_gop_submit_calls == 2u, "t10 2nd direct GOP submit");
    REQUIRE(g_gpu.last_first_row == 900u && g_gpu.last_row_count == 64u,
            "t10 forwarded Accel2D vertical dirty band [900, 964)");
    REQUIRE(g_gpu.dirty_valid == 0 && g_gpu.dirty_consume_calls >= 1u, "t10 consumed dirty band");
    REQUIRE(g_mock_gop_copies == 0u, "t10 partial still 0 panel copies");

    struct g7_present ref_band = {w, h, w, w, h, w, 0u, 0u, 900u, 64u};
    run_cpu_reference(&ref_band, (const uint32_t *)(const void *)slot_cpu, g_gpu.ref_dst_mem);
    REQUIRE(compare_buffers(g_gpu.gop_fb, g_gpu.ref_dst_mem, w, h) == 0u,
            "t10 full 3456x2234 GOP matches bit-exact after partial direct-to-GOP update");

    /* 10d. Idle again after partial update -> G7_ZC_TRY_SKIPPED! */
    REQUIRE(G7ZeroCopyTryPresentFrame(&Host, &M,
                                      (const uint32_t *)(const void *)g_gpu.bar0_vram,
                                      w, h, w, 0u, h, CSM_FALSE) == G7_ZC_TRY_SKIPPED,
            "t10 post-partial idle skip");
    REQUIRE(g_gpu.submit_calls == 2u, "t10 post-partial skip issued 0 submits");

    /* 10e. NeedClear=TRUE forces full repaint even on identical fence! */
    REQUIRE(G7ZeroCopyTryPresentFrame(&Host, &M,
                                      (const uint32_t *)(const void *)g_gpu.bar0_vram,
                                      w, h, w, 0u, h, CSM_TRUE) == G7_ZC_TRY_PRESENTED,
            "t10 NeedClear overrides idle skip");
    REQUIRE(g_gpu.submit_calls == 3u && g_gpu.last_first_row == 0u && g_gpu.last_row_count == h,
            "t10 NeedClear painted full 2234 rows");
    REQUIRE(g_mock_gop_copies == 0u, "t10 NeedClear full-panel 0 panel copies");

    /* Capture T10 direct-to-GOP & idle-skip telemetry before 10f re-init. */
    {
        struct g7_zc_stats t10_st;
        g7_zc_get_stats(&gG7ZcState, &t10_st);
        REQUIRE(t10_st.direct_gop_frames == 3u && gG7ZcIdleSkipped == 2u,
                "t10 telemetry direct_gop_frames==3 and idle_skipped==2");
        if (direct_gop_out) *direct_gop_out = t10_st.direct_gop_frames;
        if (idle_skipped_out) *idle_skipped_out = gG7ZcIdleSkipped;
    }

    /* 10f. Unaligned GOP base cleanly falls back to G7_ZC_PRESENT_DST_VA + G7PresentCopyToGop */
    REQUIRE(G7ZeroCopyInit(&M) == CSM_TRUE, "t10 re-init for unaligned test");
    g_gpu.gop_mapped = 0;
    Host.FbBase = g_gpu.gop_fb + 1u; /* Misaligned (+4 bytes, not 16 KiB aligned!) */
    Host.GopW = 1280u;
    Host.GopH = 1024u;
    Host.FbStride = 1280u;
    bd.surf_id = 1002u;
    bd.width = 1280u;
    bd.height = 1024u;
    bd.pitch_bytes = 1280u * 4u;
    bd.pool_page_start = 0u;
    bd.pool_page_count = pages_for(1024u, 1280u * 4u);
    bd.gpu_va = G7_ZC_POOL_VA_BASE;
    bd.pool_cpu_ptr = g_gpu.pool_mem;
    fill_surface(g_gpu.pool_mem, 1280u, 1024u, 1280u * 4u, 77u, 0xffu);
    M.Vga.BgaRegs[6] = 1280u;
    REQUIRE(G7ZeroCopyOnAccel2dPrimaryBind(&bd) == G7_ZC_OK, "t10 unaligned bind");
    g_gpu.retired_fence_seq = 102u;
    REQUIRE(G7ZeroCopyOnAccel2dBatchRetired(&M, 1002u, 102u, 0u) == G7_ZC_OK, "t10 unaligned clean");
    REQUIRE(G7ZeroCopyTryPresentFrame(&Host, &M,
                                      (const uint32_t *)(const void *)g_gpu.bar0_vram,
                                      1280u, 1024u, 1280u, 0u, 1024u, CSM_TRUE) == G7_ZC_TRY_PRESENTED,
            "t10 unaligned GOP falls back to G7P_DST_VA cleanly");
    REQUIRE(g_gpu.last_dst_gpu_va == G7_ZC_PRESENT_DST_VA && g_mock_gop_copies == 1u,
            "t10 unaligned GOP used G7P_DST_VA + G7PresentCopyToGop");

    *pixels_checked_out = 2u * (uint64_t)w * (uint64_t)h;
    return 0;
}

static int test_t11_direct_dcp_rect_cursor_and_cpu_gop_fallback(uint32_t *cursor_cases_out)
{
    struct hv_csm_display_commit_desc desc;
    struct hv_csm_display_rect pri_dst, cur_src, cur_dst;
    uint32_t cursor_cases = 0u;

    /* 11a. 128-byte commit descriptor ABI & RESTORE_GOP|SYNC_WAIT builder */
    memset(&desc, 0xA5, sizeof(desc));
    g7_dcp_build_restore_gop_desc(&desc);
    REQUIRE(sizeof(desc) == 128u, "t11 desc size 128");
    REQUIRE(desc.version == 1u &&
            desc.flags == (G7_DCP_COMMIT_RESTORE_GOP | G7_DCP_COMMIT_SYNC_WAIT) &&
            desc.pri_arena_id == 0u && desc.pri_offset == 0u &&
            desc.cur_visible == 0u && desc.reserved == 0u,
            "t11 restore_gop builder fields");

    /* 11b. Primary rect notch routing, full-panel match, 4x max clamp, 0.5x min refusal */
    REQUIRE(g7_dcp_compute_primary_dst(3456u, 2234u, 3456u, 2234u, 74u, 128u, 1024u, &pri_dst) == 1 &&
            pri_dst.x == 0u && pri_dst.y == 0u && pri_dst.w == 3456u && pri_dst.h == 2234u,
            "t11 3456x2234 full-panel");
    REQUIRE(g7_dcp_compute_primary_dst(1728u, 1117u, 3456u, 2234u, 74u, 128u, 1024u, &pri_dst) == 1 &&
            pri_dst.x == 0u && pri_dst.y == 0u && pri_dst.w == 3456u && pri_dst.h == 2234u,
            "t11 1728x1117 half-panel full-panel");
    REQUIRE(g7_dcp_compute_primary_dst(1728u, 1080u, 3456u, 2234u, 74u, 128u, 1024u, &pri_dst) == 1 &&
            pri_dst.x == 0u && pri_dst.y == 74u && pri_dst.w == 3456u && pri_dst.h == 2160u,
            "t11 1728x1080 exact 2x below notch");
    REQUIRE(g7_dcp_compute_primary_dst(1920u, 1080u, 3456u, 2234u, 74u, 128u, 1024u, &pri_dst) == 1 &&
            pri_dst.x == 0u && pri_dst.y == 182u && pri_dst.w == 3456u && pri_dst.h == 1944u,
            "t11 1920x1080 aspect-fit below notch");
    REQUIRE(g7_dcp_compute_primary_dst(1280u, 1024u, 3456u, 2234u, 74u, 128u, 1024u, &pri_dst) == 1 &&
            pri_dst.x == 378u && pri_dst.y == 74u && pri_dst.w == 2700u && pri_dst.h == 2160u,
            "t11 1280x1024 aspect-fit below notch");
    /* 640x400 would be 5.4x on 3456x2160 -> MUST clamp to 4.0x = 2560x1600! */
    REQUIRE(g7_dcp_compute_primary_dst(640u, 400u, 3456u, 2234u, 74u, 128u, 1024u, &pri_dst) == 1 &&
            pri_dst.w == 2560u && pri_dst.h == 1600u &&
            pri_dst.x == 448u && pri_dst.y == 354u,
            "t11 640x400 clamped to 4.0x max scale below notch");
    /* < 0.5x downscale and < 32x32 refused cleanly */
    REQUIRE(g7_dcp_compute_primary_dst(8000u, 4000u, 3456u, 2234u, 74u, 128u, 1024u, &pri_dst) == 0,
            "t11 < 0.5x refused");
    REQUIRE(g7_dcp_compute_primary_dst(16u, 16u, 3456u, 2234u, 74u, 128u, 1024u, &pri_dst) == 0,
            "t11 < 32x32 refused");

    /* 11c. Crash-proof cursor geometry across edges, negative coords, sizes & scales */
    static const struct { uint32_t pw, ph; struct hv_csm_display_rect dst; } modes[] = {
        { 3456u, 2234u, {   0u,   0u, 3456u, 2234u } }, /* 1.0x native */
        { 1728u, 1080u, {   0u,  74u, 3456u, 2160u } }, /* 2.0x below notch */
        { 1920u, 1080u, {   0u, 182u, 3456u, 1944u } }, /* 1.8x letterbox */
        {  865u,  541u, {   0u,  74u, 3456u, 2160u } }, /* 3.995x edge rounding */
        {  640u,  400u, { 448u, 354u, 2560u, 1600u } }, /* 4.0x exact max */
        { 3456u, 2160u, {   0u,   0u, 1728u, 1080u } }, /* 0.5x exact min */
    };
    static const uint32_t cur_dims[] = { 1u, 16u, 32u, 64u };
    for (size_t mi = 0u; mi < sizeof(modes) / sizeof(modes[0]); ++mi) {
        uint32_t pw = modes[mi].pw, ph = modes[mi].ph;
        const struct hv_csm_display_rect *pd = &modes[mi].dst;
        int32_t xs[] = { -65, -64, -63, -32, -1, 0, 1, 15, (int32_t)(pw / 2u),
                         (int32_t)pw - 64, (int32_t)pw - 32, (int32_t)pw - 1, (int32_t)pw, (int32_t)pw + 10 };
        int32_t ys[] = { -65, -64, -63, -32, -1, 0, 1, 15, (int32_t)(ph / 2u),
                         (int32_t)ph - 64, (int32_t)ph - 32, (int32_t)ph - 1, (int32_t)ph, (int32_t)ph + 10 };
        for (size_t di = 0u; di < sizeof(cur_dims) / sizeof(cur_dims[0]); ++di) {
            uint32_t cw = cur_dims[di], ch = cur_dims[di];
            for (size_t xi = 0u; xi < sizeof(xs) / sizeof(xs[0]); ++xi) {
                for (size_t yi = 0u; yi < sizeof(ys) / sizeof(ys[0]); ++yi) {
                    uint8_t vis = 0u;
                    int32_t cx = xs[xi], cy = ys[yi];
                    int offscreen = (cx + (int32_t)cw <= 0 || cx >= (int32_t)pw ||
                                     cy + (int32_t)ch <= 0 || cy >= (int32_t)ph);
                    g7_dcp_compute_cursor_geom(cx, cy, cw, ch, 1u, pw, ph, pd,
                                               128u, 1024u, &vis, &cur_src, &cur_dst);
                    if (offscreen) {
                        REQUIRE(vis == 0u, "t11 offscreen cursor must be hidden");
                    } else if (vis != 0u) {
                        REQUIRE(cur_src.w >= 32u && cur_src.h >= 32u &&
                                cur_src.x + cur_src.w <= 128u && cur_src.y + cur_src.h <= 128u,
                                "t11 cur_src bounds/min32");
                        REQUIRE(cur_dst.w >= 32u && cur_dst.h >= 32u &&
                                cur_dst.x >= pd->x && cur_dst.x + cur_dst.w <= pd->x + pd->w &&
                                cur_dst.y >= pd->y && cur_dst.y + cur_dst.h <= pd->y + pd->h,
                                "t11 cur_dst inside pri_dst and min32");
                        REQUIRE((uint64_t)cur_dst.w * 256u >= (uint64_t)cur_src.w * 128u &&
                                (uint64_t)cur_dst.w * 256u <= (uint64_t)cur_src.w * 1024u &&
                                (uint64_t)cur_dst.h * 256u >= (uint64_t)cur_src.h * 128u &&
                                (uint64_t)cur_dst.h * 256u <= (uint64_t)cur_src.h * 1024u,
                                "t11 cursor scale strictly in [0.5x, 4.0x]");
                    } else {
                        /* Only downscale (0.5x) edge-clipped cases may hide when non-empty. */
                        REQUIRE(pd->w < pw || pd->h < ph,
                                "t11 >=1x scale visible cursor must never be dropped");
                    }
                    cursor_cases++;
                }
            }
        }
        /* Explicit req_visible == 0 must always hide */
        {
            uint8_t vis = 1u;
            g7_dcp_compute_cursor_geom(100, 100, 32u, 32u, 0u, pw, ph, pd,
                                       128u, 1024u, &vis, &cur_src, &cur_dst);
            REQUIRE(vis == 0u, "t11 req_visible=0 hides cursor");
        }
    }

    /* 11d. g7_zerocopy_present.c:976 CPU fallback honors G7_ZC_PRESENT_GOP_DST_VA */
    {
        struct g7_zc_state zc;
        struct g7_zc_present_request req;
        struct g7_zc_present_outcome out;
        struct g7_zc_present_ops ops = {
            &g_gpu, sim_op_is_healthy, sim_op_pin_slot, sim_op_wait_fence, sim_op_submit_gpu
        };
        uint32_t w = 1280u, h = 1024u;
        reset_sim_knobs();
        g_gpu.gop_mapped = 1;
        g_gpu.gop_mapped_base = (uint64_t)(uintptr_t)g_gpu.gop_fb;
        g_gpu.gop_mapped_bytes = SIM_DST_BYTES;
        fill_surface(g_gpu.bar0_vram, w, h, w * 4u, 91u, 0xffu);
        REQUIRE(g7_zc_init(&zc, 1u) == G7_ZC_OK, "t11d zc_init");
        memset(&req, 0, sizeof(req));
        req.query.primary_gpa = SIM_BAR0_GPA;
        req.query.width = w; req.query.height = h; req.query.pitch_bytes = w * 4u;
        req.query.format = G7_ZC_FMT_X8R8G8B8; req.query.bpp = 32u; req.query.vbe_enabled = 1u;
        req.panel_w = w; req.panel_h = h; req.panel_stride_px = w;
        req.dst_bytes = (size_t)w * (size_t)h * 4u;
        req.dirty_first_row = 0u; req.dirty_end_row = h;
        req.cpu_source = (const uint32_t *)(const void *)g_gpu.bar0_vram;
        req.cpu_pitch_px = w; req.cpu_src_bytes = (size_t)w * (size_t)h * 4u;
        req.dst_gpu_va = G7_ZC_PRESENT_GOP_DST_VA;
        REQUIRE(g7_zc_present_submit_frame(&zc, &ops, &req, &out) == G7_ZC_OK, "t11d cpu fallback direct gop");
        REQUIRE(out.used_zerocopy == 0u && out.used_direct_gop == 1u &&
                out.uniform.src_gpu_va == G7_ZC_PRESENT_SRC_FALLBACK_VA &&
                out.uniform.dst_gpu_va == G7_ZC_PRESENT_GOP_DST_VA &&
                (out.uniform.flags & G7_ZC_UNIFORM_FLAG_DIRECT_GOP) != 0u &&
                out.result_pixels == g_gpu.gop_fb,
                "t11d CPU fallback did not honor G7_ZC_PRESENT_GOP_DST_VA");
    }

    /* 11e. G7ZeroCopyResolvePrimaryForDcp returns Arena 1 pool_pa for clean primary */
    {
        CSM_MACHINE M;
        struct g7_zc_primary_bind_desc bd;
        struct g7_zc_resolved_source probe;
        reset_sim_knobs();
        memset(&M, 0, sizeof(M));
        M.Vga.Bpp = 32u;
        M.Vga.VbeEnabled = CSM_TRUE;
        M.Vga.BgaRegs[6] = 1728u;
        M.Vga.G7Accel2d.Status = G7_2D_STATUS_IDLE;
        g_mock_present_ready = CSM_TRUE;
        REQUIRE(G7ZeroCopyInit(&M) == CSM_TRUE, "t11e init");
        memset(&bd, 0, sizeof(bd));
        bd.surf_id = 1101u;
        bd.slot_index = 2u;
        bd.primary_gpa = SIM_BAR0_GPA;
        bd.byte_offset = 0u;
        bd.width = 1728u;
        bd.height = 1080u;
        bd.pitch_bytes = 1728u * 4u;
        bd.format = G7_ZC_FMT_X8R8G8B8;
        bd.pool_page_start = 16u;
        bd.pool_page_count = pages_for(1080u, 1728u * 4u);
        bd.gpu_va = G7_ZC_POOL_VA_BASE + (uint64_t)bd.pool_page_start * G7_ZC_PAGE_SIZE;
        bd.pool_pa = UINT64_C(0x10080000000) + (uint64_t)bd.pool_page_start * G7_ZC_PAGE_SIZE;
        bd.pool_cpu_ptr = g_gpu.pool_mem + (size_t)bd.pool_page_start * (size_t)G7_ZC_PAGE_SIZE;
        REQUIRE(G7ZeroCopyOnAccel2dPrimaryBind(&bd) == G7_ZC_OK, "t11e bind");
        g_gpu.retired_fence_seq = 500u;
        REQUIRE(G7ZeroCopyOnAccel2dBatchRetired(&M, 1101u, 500u, 0u) == G7_ZC_OK, "t11e retire");
        REQUIRE(G7ZeroCopyResolvePrimaryForDcp(&M, 1728u, 1080u, 1728u, &probe) == 1 &&
                probe.eligible == 1u && probe.pool_pa == bd.pool_pa &&
                probe.pool_page_start == 16u,
                "t11e G7ZeroCopyResolvePrimaryForDcp Arena 1 pool_pa mismatch");
    }

    if (cursor_cases_out) *cursor_cases_out = cursor_cases;
    return 0;
}

int main(void)
{
    uint64_t px1 = 0u, px2 = 0u, px3 = 0u, px4 = 0u, px5 = 0u, px6 = 0u, px9 = 0u, px10 = 0u;
    uint64_t t10_direct_gop = 0u, t10_idle_skipped = 0u;
    uint32_t t11_cursor_cases = 0u;
    int rc = 0;

    memset(&g_gpu, 0, sizeof(g_gpu));
    g_gpu.pool_mem         = (uint8_t  *)calloc(1u, SIM_POOL_BYTES);
    g_gpu.fallback_src_mem = (uint8_t  *)calloc(1u, SIM_FB_SRC_BYTES);
    g_gpu.dst_mem          = (uint32_t *)calloc(1u, SIM_DST_BYTES);
    g_gpu.ref_dst_mem      = (uint32_t *)calloc(1u, SIM_DST_BYTES);
    g_gpu.bar0_vram        = (uint8_t  *)calloc(1u, SIM_BAR0_BYTES);
    g_gpu.gop_fb           = (uint32_t *)aligned_alloc((size_t)G7_ZC_PAGE_SIZE, SIM_DST_BYTES);
    if (g_gpu.gop_fb != NULL) {
        memset(g_gpu.gop_fb, 0, SIM_DST_BYTES);
    }
    if (!g_gpu.pool_mem || !g_gpu.fallback_src_mem || !g_gpu.dst_mem ||
        !g_gpu.ref_dst_mem || !g_gpu.bar0_vram || !g_gpu.gop_fb) {
        fprintf(stderr, "OOM allocating simulated GPU arenas\n");
        return 2;
    }

    if (test_t1_1280x1024(&px1) != 0)                            { rc = 11; goto done; }
    if (test_t2_1728x1117_odd_height(&px2) != 0)                 { rc = 12; goto done; }
    if (test_t3_1920x1080(&px3) != 0)                            { rc = 13; goto done; }
    if (test_t4_cpu_dirty_fallback(&px4) != 0)                   { rc = 14; goto done; }
    if (test_t5_mode_stride_format(&px5) != 0)                   { rc = 15; goto done; }
    if (test_t6_dispi_panning_and_flip(&px6) != 0)               { rc = 16; goto done; }
    if (test_t7_lru_eviction_pin_safety() != 0)                  { rc = 17; goto done; }
    if (test_t8_fence_va_and_fault_isolation() != 0)             { rc = 18; goto done; }
    if (test_t9_bsp_inc_glue(&px9) != 0)                         { rc = 19; goto done; }
    if (test_t10_3456x2234_direct_gop_and_idle_skip(&px10, &t10_direct_gop, &t10_idle_skipped) != 0) { rc = 20; goto done; }
    if (test_t11_direct_dcp_rect_cursor_and_cpu_gop_fallback(&t11_cursor_cases) != 0) { rc = 21; goto done; }

    {
        printf("{\n");
        printf("  \"status\": \"ok\",\n");
        printf("  \"executed_on_device\": false,\n");
        printf("  \"total_pixels_verified\": %" PRIu64 ",\n",
               px1 + px2 + px3 + px4 + px5 + px6 + px9 + px10);
        printf("  \"pixel_mismatches\": 0,\n");
        printf("  \"tests\": {\n");
        printf("    \"t1_1280x1024_zerocopy\": {\"pass\": true, \"pixels_verified\": %" PRIu64 "},\n", px1);
        printf("    \"t2_1728x1117_odd_height\": {\"pass\": true, \"pixels_verified\": %" PRIu64 "},\n", px2);
        printf("    \"t3_1920x1080_and_downscale\": {\"pass\": true, \"pixels_verified\": %" PRIu64 "},\n", px3);
        printf("    \"t4_cpu_dirty_fallback\": {\"pass\": true, \"pixels_verified\": %" PRIu64 "},\n", px4);
        printf("    \"t5_mode_stride_format\": {\"pass\": true, \"pixels_verified\": %" PRIu64 "},\n", px5);
        printf("    \"t6_dispi_panning_and_flip\": {\"pass\": true, \"pixels_verified\": %" PRIu64 "},\n", px6);
        printf("    \"t7_lru_eviction_pin_safety\": {\"pass\": true},\n");
        printf("    \"t8_fence_va_and_fault_isolation\": {\"pass\": true},\n");
        printf("    \"t9_bsp_inc_glue\": {\"pass\": true, \"pixels_verified\": %" PRIu64 "},\n", px9);
        printf("    \"t10_3456x2234_direct_gop_and_idle_skip\": {\"pass\": true, \"pixels_verified\": %" PRIu64 ", \"direct_gop_frames\": %" PRIu64 ", \"idle_skipped\": %" PRIu64 "},\n",
               px10, t10_direct_gop, t10_idle_skipped);
        printf("    \"t11_direct_dcp_rect_cursor_and_cpu_gop_fallback\": {\"pass\": true, \"cursor_cases_verified\": %u}\n",
               t11_cursor_cases);
        printf("  }\n");
        printf("}\n");
    }

done:
    free(g_gpu.pool_mem);
    free(g_gpu.fallback_src_mem);
    free(g_gpu.dst_mem);
    free(g_gpu.ref_dst_mem);
    free(g_gpu.bar0_vram);
    free(g_gpu.gop_fb);
    return rc;
}
"""


def sha256_file(path: Path) -> str:
    h = sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _discover_llvm_bin() -> Path | None:
    env_dir = os.environ.get("LLVM_BIN")
    if env_dir:
        p = Path(env_dir)
        if p.is_dir():
            return p
    brew = shutil.which("brew")
    if brew:
        res = subprocess.run([brew, "--prefix", "llvm"], capture_output=True, text=True)
        if res.returncode == 0 and res.stdout.strip():
            cand = Path(res.stdout.strip()) / "bin"
            if cand.is_dir():
                return cand
    return None


def resolve_tool(env_name: str, tool_names: tuple[str, ...], llvm_bin: Path | None = None) -> str:
    val = os.environ.get(env_name)
    if val:
        found = shutil.which(val)
        if found:
            return found
    for name in tool_names:
        if llvm_bin is not None:
            cand = llvm_bin / name
            if cand.is_file() and os.access(cand, os.X_OK):
                return str(cand)
        found = shutil.which(name)
        if found:
            return found
    raise RuntimeError(f"missing required tool for {env_name}: {tool_names}")


def run_checked(cmd: list[str]) -> str:
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        detail = (res.stdout + "\n" + res.stderr).strip()
        raise RuntimeError(f"command failed (rc={res.returncode}): {' '.join(cmd)}\n{detail}")
    return res.stdout


def audit_arm64_obj(
    out_dir: Path,
    clang: str,
    llvm_nm: str,
    llvm_readobj: str,
    llvm_objdump: str,
) -> dict:
    src = HERE / "g7_zerocopy_present.c"
    obj1 = out_dir / "g7_zerocopy_present.arm64.obj"
    obj2 = out_dir / "g7_zerocopy_present.arm64.b2.obj"

    for obj in (obj1, obj2):
        run_checked([
            clang, *ARM64_CFLAGS,
            "-I", str(HERE),
            "-c", str(src),
            "-o", str(obj),
        ])

    sha1 = sha256_file(obj1)
    sha2 = sha256_file(obj2)
    if sha1 != sha2:
        raise RuntimeError(f"non-deterministic ARM64 COFF build: {sha1} != {sha2}")

    hdr = run_checked([llvm_readobj, "--file-headers", str(obj1)])
    if "IMAGE_FILE_MACHINE_ARM64" not in hdr:
        raise RuntimeError("g7_zerocopy_present.arm64.obj is not IMAGE_FILE_MACHINE_ARM64")

    nm_out = run_checked([llvm_nm, "--no-sort", str(obj1)])
    undefs: list[str] = []
    exports: list[str] = []
    for line in nm_out.splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[0] == "U":
            undefs.append(parts[1])
        elif len(parts) >= 3 and parts[1] == "T":
            exports.append(parts[2])

    if undefs:
        raise RuntimeError(f"unexpected undefined symbols in freestanding ARM64 obj: {undefs}")

    dis = run_checked([llvm_objdump, "-d", str(obj1)])
    bad_pat = re.compile(
        r"\b(stur\s+q[0-9]+|bl\s+.*__chkstk|fadd|fsub|fmul|fdiv|fcvt|fcmp|fmov)\b"
    )
    bad_hits = [ln.strip() for ln in dis.splitlines() if bad_pat.search(ln)]
    if bad_hits:
        raise RuntimeError(f"disallowed ARM64 instructions detected: {bad_hits[:10]}")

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
        m = re.match(r"^[0-9a-fA-F]+ <([^>]+)>:$", line)
        if m:
            flush()
            cur_fn = m.group(1)
            body = []
        else:
            body.append(line)
    flush()
    frames.sort(key=lambda item: (-item["bytes"], item["function"]))
    max_frame = frames[0]["bytes"] if frames else 0
    if max_frame >= 2048:
        raise RuntimeError(f"stack frame too large for UEFI: {frames[0]}")

    # Also compile-check G7ZeroCopyScanout.inc for freestanding ARM64!
    inc_probe_c = out_dir / "inc_arm64_check.c"
    inc_probe_obj = out_dir / "inc_arm64_check.arm64.obj"
    inc_probe_c.write_text(INC_ARM64_CHECK_C, encoding="utf-8")
    run_checked([
        clang, *ARM64_CFLAGS,
        "-I", str(HERE),
        "-c", str(inc_probe_c),
        "-o", str(inc_probe_obj),
    ])
    inc_hdr = run_checked([llvm_readobj, "--file-headers", str(inc_probe_obj)])
    if "IMAGE_FILE_MACHINE_ARM64" not in inc_hdr:
        raise RuntimeError("G7ZeroCopyScanout.inc ARM64 compile probe failed")
    inc_dis = run_checked([llvm_objdump, "-d", str(inc_probe_obj)])
    inc_bad = [ln.strip() for ln in inc_dis.splitlines() if bad_pat.search(ln)]
    if inc_bad:
        raise RuntimeError(f"disallowed ARM64 instructions in inc probe: {inc_bad[:10]}")
    inc_nm = run_checked([llvm_nm, "--undefined-only", str(inc_probe_obj)])
    for bad_sym in ("_fltused", "__chkstk", "___chkstk_ms"):
        if bad_sym in inc_nm:
            raise RuntimeError(f"forbidden symbol {bad_sym} in inc probe")

    return {
        "machine": "IMAGE_FILE_MACHINE_ARM64",
        "reproducible_dual_build": True,
        "obj_sha256": sha1,
        "undefined_symbols": undefs,
        "fltused_references": 0,
        "chkstk_references": 0,
        "strict_align_violations": 0,
        "fp_instructions": 0,
        "exported_symbols": sorted(exports),
        "max_stack_frame_bytes": max_frame,
        "top_stack_frames": frames[:8],
        "bsp_inc_arm64_compile_ok": True,
    }


def run_host_e2e(out_dir: Path, e2e_bin: Path, host_cc: str) -> dict:
    src_main = out_dir / "e2e_zerocopy_main.c"
    src_main.write_text(E2E_HOST_C, encoding="utf-8")
    run_checked([
        host_cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I", str(HERE),
        "-I", str(WDDM_DIR),
        str(src_main),
        str(HERE / "g7_zerocopy_present.c"),
        "-o", str(e2e_bin),
    ])
    out = run_checked([str(e2e_bin)])
    rep = json.loads(out)
    if rep.get("status") != "ok" or rep.get("pixel_mismatches") != 0:
        raise RuntimeError(f"host E2E failed: {rep}")
    return rep


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--out-dir", "--scratch", "--work-dir", dest="out_dir", type=Path,
        default=Path(os.environ["G7_SCRATCH_DIR"]) if os.environ.get("G7_SCRATCH_DIR") else None,
        help="Private scratch output directory (defaults to a fresh temp directory)",
    )
    args = parser.parse_args(argv)

    out_dir = (args.out_dir.resolve() if args.out_dir is not None
               else Path(tempfile.mkdtemp(prefix="glass7-zerocopy-")))
    out_dir.mkdir(parents=True, exist_ok=True)
    e2e_bin = out_dir / "e2e_zerocopy"
    artifact_json = out_dir / "zerocopy_scanout_e2e.json"

    llvm_bin = _discover_llvm_bin()
    clang_arm64 = resolve_tool("CLANG", ("clang",), llvm_bin=llvm_bin)
    llvm_nm = resolve_tool("LLVM_NM", ("llvm-nm",), llvm_bin=llvm_bin)
    llvm_readobj = resolve_tool("LLVM_READOBJ", ("llvm-readobj",), llvm_bin=llvm_bin)
    llvm_objdump = resolve_tool("LLVM_OBJDUMP", ("llvm-objdump",), llvm_bin=llvm_bin)
    host_cc = resolve_tool("CC", ("clang", "cc"))

    arm64_audit = audit_arm64_obj(out_dir, clang_arm64, llvm_nm, llvm_readobj, llvm_objdump)
    host_e2e = run_host_e2e(out_dir, e2e_bin, host_cc)

    owned_files = (
        "ZEROCOPY_SCANOUT_FAILURE_MODES.md",
        "g7_zerocopy_present.h",
        "g7_zerocopy_present.c",
        "G7ZeroCopyScanout.inc",
        "verify_zerocopy_scanout.py",
    )
    file_digests = {name: sha256_file(HERE / name) for name in owned_files}

    artifact = {
        "schema": "glass7.agx.zerocopy-scanout-e2e.v1",
        "status": "ok",
        "executed_on_device": False,
        "binary_path": str(e2e_bin),
        "binary_sha256": sha256_file(e2e_bin),
        "arm64_freestanding_audit": arm64_audit,
        "host_e2e": host_e2e,
        "authored_files_sha256": file_digests,
    }
    artifact_json.write_text(json.dumps(artifact, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(artifact, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
