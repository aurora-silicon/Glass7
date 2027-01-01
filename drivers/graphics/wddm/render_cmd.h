/* SPDX-License-Identifier: MIT
 * Shared UMD/KMD command packet for DxgkDdiRender cross-process surface blits
 * (windowed D3D9/D3D9Ex redirected present under Windows 7 Aero DWM). */
#pragma once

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
