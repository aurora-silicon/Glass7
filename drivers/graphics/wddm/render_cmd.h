/* SPDX-License-Identifier: MIT
 * Shared UMD/KMD command packet for DxgkDdiRender cross-process surface blits
 * (windowed D3D9/D3D9Ex redirected present under Windows 7 Aero DWM) and
 * GPU-accelerated 2D StretchRect / Quad2D / Blur8 batches + coherency escapes.
 *
 * Pure integer types only (no float/double) so -mno-sse kernel builds never
 * emit FP instructions or reference _fltused. */
#pragma once

#include "accel2d_abi.h"

/* ---- Legacy 1:1 DxgkDdiRender Blt Packet ('G7B1') ----------------------- */

#define G7_RENDER_MAGIC      0x31423747u /* 'G7B1' */
#define G7_RENDER_OP_BLT     1u
#define G7_RENDER_MAX_RECTS  256u

typedef struct {
    INT32  src_x;
    INT32  src_y;
    INT32  dst_x;
    INT32  dst_y;
    UINT32 width;
    UINT32 height;
} G7_RENDER_BLT_RECT;

typedef struct {
    UINT32 magic;         /* G7_RENDER_MAGIC */
    UINT32 opcode;        /* G7_RENDER_OP_BLT */
    UINT32 src_alloc_idx; /* 0-based index into pAllocationList */
    UINT32 dst_alloc_idx; /* 0-based index into pAllocationList */
    UINT32 force_opaque;  /* non-zero => OR 0xFF000000u into dst pixels */
    UINT32 rect_count;    /* 1 .. G7_RENDER_MAX_RECTS */
} G7_RENDER_BLT_HDR;

#define G7_RENDER_CMD_BYTES(n) \
    ((UINT)(sizeof(G7_RENDER_BLT_HDR) + (SIZE_T)(n) * sizeof(G7_RENDER_BLT_RECT)))

/* ---- Batched Accel2D DxgkDdiRender Command Stream ('G7D2') -------------- */

#define G7_RENDER_2D_MAGIC        0x32443747u /* 'G7D2' */
#define G7_RENDER_OP_STRETCH      2u
#define G7_RENDER_OP_QUAD2D       3u
#define G7_RENDER_OP_BLUR8        4u
#define G7_RENDER_2D_MAX_OPS      G7_2D_MAX_BATCH_OPS
#define G7_RENDER_2D_NO_ALLOC     0xFFFFFFFFu
#define G7_RENDER_2D_MAX_OP_BYTES 28672u /* 28 KiB ops + header + 64 surfs <= 32 KiB priv */

typedef struct {
    UINT32 magic;    /* G7_RENDER_2D_MAGIC */
    UINT32 op_count; /* 1 .. G7_RENDER_2D_MAX_OPS */
    UINT32 op_bytes; /* 16-byte aligned byte size of packed ops following header */
    UINT32 flags;    /* Reserved, must be 0 */
} G7_RENDER_2D_HDR;

typedef struct {
    UINT16 opcode;        /* G7_RENDER_OP_STRETCH / QUAD2D / BLUR8 */
    UINT16 size_bytes;    /* Exact sizeof(G7_RENDER_CMD_*) */
    UINT32 flags;         /* G7_2D_BLT_* / G7_2D_QUAD_* / G7_2D_BLUR_* */
    UINT32 src_alloc_idx; /* 0-based index into pAllocationList, or G7_RENDER_2D_NO_ALLOC */
    UINT32 dst_alloc_idx; /* 0-based index into pAllocationList */
} G7_RENDER_OP_HDR;

typedef struct {
    G7_RENDER_OP_HDR hdr;
    G7_2D_RECT       src_rect;
    G7_2D_RECT       dst_rect;
    G7_2D_RECT       clip_rect;
} G7_RENDER_CMD_STRETCH;

typedef struct {
    G7_RENDER_OP_HDR hdr;
    G7_2D_RECT       clip_rect;
    UINT32           v0_bits[4];
    UINT32           v1_bits[4];
    UINT32           v2_bits[4];
    UINT32           const_argb;
    UINT32           border_argb;
    UINT16           mul_rgba[4];
    INT32            force_a;
    UINT8            mode;
    UINT8            filter;
    UINT8            addr_u;
    UINT8            addr_v;
    UINT8            blend;
    UINT8            pad[3];
    UINT32           reserved;
} G7_RENDER_CMD_QUAD2D;

typedef struct {
    G7_RENDER_OP_HDR hdr;
    G7_2D_RECT       dst_rect;
    G7_2D_RECT       clip_rect;
    UINT32           uv_base_bits[2];
    UINT32           du_dx_bits;
    UINT32           dv_dy_bits;
    UINT32           du_dy_bits;
    UINT32           dv_dx_bits;
    UINT32           border_argb;
    INT32            force_a;
    UINT8            blend;
    UINT8            pad[3];
    UINT32           reserved[3];
    UINT32           tap_du_bits[8];
    UINT32           tap_dv_bits[8];
    UINT32           tap_weight_bits[8][4];
    UINT32           const_add_bits[4];
} G7_RENDER_CMD_BLUR8;

G7_2D_STATIC_ASSERT(sizeof(G7_RENDER_2D_HDR) == 16u, "G7_RENDER_2D_HDR must be 16 bytes");
G7_2D_STATIC_ASSERT(sizeof(G7_RENDER_OP_HDR) == sizeof(G7_2D_OP_HDR),
                    "G7_RENDER_OP_HDR must match G7_2D_OP_HDR");
G7_2D_STATIC_ASSERT(sizeof(G7_RENDER_CMD_STRETCH) == sizeof(G7_2D_CMD_BLT),
                    "G7_RENDER_CMD_STRETCH must match G7_2D_CMD_BLT");
G7_2D_STATIC_ASSERT(sizeof(G7_RENDER_CMD_QUAD2D) == sizeof(G7_2D_CMD_QUAD2D),
                    "G7_RENDER_CMD_QUAD2D must match G7_2D_CMD_QUAD2D");
G7_2D_STATIC_ASSERT(sizeof(G7_RENDER_CMD_BLUR8) == sizeof(G7_2D_CMD_BLUR8),
                    "G7_RENDER_CMD_BLUR8 must match G7_2D_CMD_BLUR8");

/* ---- Accel2D Coherency & Capability Escape ('G72S') --------------------- */

#define G7_2D_SYNC_MAGIC         0x47373253u /* 'G72S' (disjoint from G7_TRI_ID 0x47375433) */
#define G7_2D_ESC_QUERY_CAPS     1u
#define G7_2D_ESC_SYNC_READ      2u
#define G7_2D_ESC_MARK_CPU_DIRTY 3u

typedef struct {
    UINT32 magic;       /* G7_2D_SYNC_MAGIC */
    UINT32 op;          /* G7_2D_ESC_* */
    UINT32 hAllocation; /* D3DKMT_HANDLE (0 => flush all on SYNC_READ) */
    UINT32 caps_out;    /* out: live G7_2D_CAP_* bitmask (0 if disabled/faulted) */
    UINT32 status_out;  /* out: G7_2D_OK or G7_2D_ERR_* */
    UINT32 reserved;    /* must be 0 */
} G7_2D_SYNC_ESCAPE;

G7_2D_STATIC_ASSERT(sizeof(G7_2D_SYNC_ESCAPE) == 24u, "G7_2D_SYNC_ESCAPE must be 24 bytes");
