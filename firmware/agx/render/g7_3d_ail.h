/* SPDX-License-Identifier: MIT */
#ifndef G7_3D_AIL_H
#define G7_3D_AIL_H

/*
 * Freestanding pure-integer ARM64 Apple Image Layout (AIL) GPU-tiled
 * (AGX_LAYOUT_GPU = 2) 16 KiB Morton block-tiling layout calculator and
 * guest-linear -> GPU-tiled uploader for Glass7 Render3D v2.
 *
 * Matches Aurora Mesa mesa/src/aurora/layout/{layout.c,layout_core.c,tiling.cc}
 * equation-for-equation for uncompressed (L8/A8/BGRA8/XRGB8), block-compressed
 * (DXT1/BC1, DXT3/BC2, DXT5/BC3), mipmapped 2D, 6-face cubemaps, and 3D volume
 * textures.
 *
 * STRICT FREESTANDING C11:
 *   - ZERO floating-point types/instructions (zero _fltused)
 *   - ZERO heap allocations, stack frames < 1 KiB (zero __chkstk)
 *   - Exact 256-byte Morton interleaving LUT (128 x uint16_t)
 */

#include <stddef.h>
#include <stdint.h>

#include "render3d_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define G7_3D_AIL_PAGE_SIZE      UINT64_C(0x4000)
#define G7_3D_AIL_CACHELINE_SIZE UINT64_C(0x80)
#define G7_3D_AIL_MAX_MIPS       16u

typedef struct g7_3d_ail_layout {
    uint32_t kind;                /* G7_3D_TEX_KIND_2D / CUBE / VOL */
    uint32_t fmt;                 /* G7_3D_TEX_FMT_* */
    uint32_t width_px;
    uint32_t height_px;
    uint32_t layers;              /* 1 (2D), 6 (CUBE), depth (VOL) */
    uint32_t guest_levels;        /* Requested/uploaded mip levels (1..12) */
    uint32_t alloc_levels;        /* Hardware mip chain count (1 or log2+1) */
    uint32_t block_w_px;          /* 1 (uncompressed) or 4 (DXT1/3/5) */
    uint32_t block_h_px;          /* 1 (uncompressed) or 4 (DXT1/3/5) */
    uint32_t blocksize_B;         /* 1, 4, 8, or 16 bytes per element */
    uint8_t  is_compressed;       /* 1 for BC1/2/3 (DXT1/3/5), 0 otherwise */
    uint8_t  page_aligned_layers; /* 1 iff layer stride is 16 KiB aligned */
    uint8_t  pad[2];
    uint32_t pot_level;           /* First mip level in POT miptail */
    uint64_t layer_stride_B;      /* Stride between layers / cube faces */
    uint64_t size_B;              /* Total allocation size (128-B aligned) */
    uint64_t level_offsets_B[G7_3D_AIL_MAX_MIPS + 1u];
    uint32_t stride_el[G7_3D_AIL_MAX_MIPS];
    uint32_t tile_w_el[G7_3D_AIL_MAX_MIPS];
    uint32_t tile_h_el[G7_3D_AIL_MAX_MIPS];
} g7_3d_ail_layout_t;

/* Compute exact G15C AGX_LAYOUT_GPU (16 KiB block-tiled + POT miptail) layout.
 * Returns 1 on success, 0 on invalid arguments or overflow. */
int g7_3d_ail_compute_layout(uint32_t kind, uint32_t fmt,
                             uint32_t width_px, uint32_t height_px,
                             uint32_t depth_or_faces, uint32_t mip_levels,
                             g7_3d_ail_layout_t *out);

/* Return exact byte offset of element (x_el, y_el) in (layer, level).
 * Coordinates are in format elements (pixels for uncompressed, 4x4 blocks for BC1-3).
 * Returns 1 on success, 0 on OOB / invalid inputs. */
int g7_3d_ail_element_offset_B(const g7_3d_ail_layout_t *layout,
                               uint32_t layer, uint32_t level,
                               uint32_t x_el, uint32_t y_el,
                               uint64_t *offset_out);

/* Tile one linear subresource (layer, level) into GPU-tiled memory `tiled_base`.
 * Returns 1 on success, 0 on bounds or argument error. */
int g7_3d_ail_tile_subresource(const g7_3d_ail_layout_t *layout,
                               uint32_t layer, uint32_t level,
                               uint8_t *tiled_base, uint64_t tiled_cap_B,
                               const uint8_t *linear_src, uint32_t linear_pitch_B);

/* Detile one GPU-tiled subresource (layer, level) back into linear memory.
 * Returns 1 on success, 0 on bounds or argument error. */
int g7_3d_ail_detile_subresource(const g7_3d_ail_layout_t *layout,
                                 uint32_t layer, uint32_t level,
                                 const uint8_t *tiled_base, uint64_t tiled_cap_B,
                                 uint8_t *linear_dst, uint32_t linear_pitch_B);

/* Streaming guest-physical reader callback: returns 0 on success, nonzero on error. */
typedef int (*g7_3d_ail_guest_read_fn)(void *ctx, uint64_t gpa, void *dst, uint32_t bytes);

/* Stream-tile a tightly packed guest texture (D3D9 face-major, mip-minor for
 * 2D/Cube; mip-major, Z-slice-minor for 3D Vol) directly into `tiled_base`
 * using a bounded 256-byte stack staging buffer (zero heap, zero __chkstk).
 * Returns 1 on success, 0 on read error or bounds failure. */
int g7_3d_ail_upload_from_guest(const g7_3d_ail_layout_t *layout,
                                uint8_t *tiled_base, uint64_t tiled_cap_B,
                                uint64_t guest_gpa, uint32_t guest_total_bytes,
                                g7_3d_ail_guest_read_fn read_fn, void *read_ctx);

#ifdef __cplusplus
}
#endif

#endif /* G7_3D_AIL_H */
