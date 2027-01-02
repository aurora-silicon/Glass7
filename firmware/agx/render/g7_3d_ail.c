/* SPDX-License-Identifier: MIT */
/*
 * Freestanding pure-integer ARM64 G15C AGX_LAYOUT_GPU (2) 16 KiB Morton
 * block-tiled texture layout & uploader for Glass7 Render3D v2.
 *
 * Cross-checked equation-for-equation against Aurora Mesa:
 *   - mesa/src/aurora/layout/layout_core.c (ail_get_max_tile_size)
 *   - mesa/src/aurora/layout/layout.c      (ail_initialize_gpu_tiled, ail_make_miptree)
 *   - mesa/src/aurora/layout/layout.h      (ail_get_tiled_element_B, ail_space_bits)
 *   - mesa/src/aurora/layout/tiling.cc     (Morton Z-order in NxN and 2NxN tiles)
 *
 * Zero floating-point types/instructions, zero heap allocations, stack frames
 * strictly < 1 KiB, zero _fltused, zero __chkstk.
 */

#include "g7_3d_ail.h"

#include <stddef.h>
#include <stdint.h>

/* Exact 256-byte Morton interleaving LUT for 7-bit tile coordinates [0..127].
 * Every AGX 16 KiB tile has width_el <= 128 and height_el <= 128, so in-tile
 * coordinates x_in = x_el & (tile_w - 1) and y_in = y_el & (tile_h - 1) are
 * guaranteed to lie in [0..127]. */
static const uint16_t g7_ail_morton128_lut[128] = {
    0x0000u, 0x0001u, 0x0004u, 0x0005u, 0x0010u, 0x0011u, 0x0014u, 0x0015u,
    0x0040u, 0x0041u, 0x0044u, 0x0045u, 0x0050u, 0x0051u, 0x0054u, 0x0055u,
    0x0100u, 0x0101u, 0x0104u, 0x0105u, 0x0110u, 0x0111u, 0x0114u, 0x0115u,
    0x0140u, 0x0141u, 0x0144u, 0x0145u, 0x0150u, 0x0151u, 0x0154u, 0x0155u,
    0x0400u, 0x0401u, 0x0404u, 0x0405u, 0x0410u, 0x0411u, 0x0414u, 0x0415u,
    0x0440u, 0x0441u, 0x0444u, 0x0445u, 0x0450u, 0x0451u, 0x0454u, 0x0455u,
    0x0500u, 0x0501u, 0x0504u, 0x0505u, 0x0510u, 0x0511u, 0x0514u, 0x0515u,
    0x0540u, 0x0541u, 0x0544u, 0x0545u, 0x0550u, 0x0551u, 0x0554u, 0x0555u,
    0x1000u, 0x1001u, 0x1004u, 0x1005u, 0x1010u, 0x1011u, 0x1014u, 0x1015u,
    0x1040u, 0x1041u, 0x1044u, 0x1045u, 0x1050u, 0x1051u, 0x1054u, 0x1055u,
    0x1100u, 0x1101u, 0x1104u, 0x1105u, 0x1110u, 0x1111u, 0x1114u, 0x1115u,
    0x1140u, 0x1141u, 0x1144u, 0x1145u, 0x1150u, 0x1151u, 0x1154u, 0x1155u,
    0x1400u, 0x1401u, 0x1404u, 0x1405u, 0x1410u, 0x1411u, 0x1414u, 0x1415u,
    0x1440u, 0x1441u, 0x1444u, 0x1445u, 0x1450u, 0x1451u, 0x1454u, 0x1455u,
    0x1500u, 0x1501u, 0x1504u, 0x1505u, 0x1510u, 0x1511u, 0x1514u, 0x1515u,
    0x1540u, 0x1541u, 0x1544u, 0x1545u, 0x1550u, 0x1551u, 0x1554u, 0x1555u,
};

_Static_assert(sizeof(g7_ail_morton128_lut) == 256u,
               "Morton LUT must be exactly 256 bytes");

static uint32_t ail_minify(uint32_t dim, uint32_t level)
{
    uint32_t v = (level < 32u) ? (dim >> level) : 0u;
    return v ? v : 1u;
}

static uint32_t ail_div_up(uint32_t a, uint32_t b)
{
    return (a + b - 1u) / b;
}

static uint32_t ail_next_pow2(uint32_t v)
{
    uint32_t r = 1u;
    while (r < v)
        r <<= 1;
    return r;
}

static uint32_t ail_log2_floor(uint32_t v)
{
    uint32_t bit = 0u;
    while (v > 1u) {
        v >>= 1;
        bit++;
    }
    return bit;
}

static uint64_t ail_align_up_u64(uint64_t v, uint64_t align)
{
    return (v + align - 1u) & ~(align - 1u);
}

static void ail_zero_bytes(void *dst_v, size_t n)
{
    uint8_t *d = (uint8_t *)dst_v;
    size_t i;
    for (i = 0u; i < n; ++i)
        d[i] = 0u;
}

/* Strict-alignment safe, pure-integer element copy for blocksize_B in {1,4,8,16}. */
static void ail_copy_el(uint8_t *dst, const uint8_t *src, uint32_t blocksize_B)
{
    if (blocksize_B == 1u) {
        dst[0] = src[0];
        return;
    }
    if (blocksize_B == 4u && ((((uintptr_t)dst | (uintptr_t)src) & 3u) == 0u)) {
        *(uint32_t *)(void *)dst = *(const uint32_t *)(const void *)src;
        return;
    }
    if (blocksize_B == 8u && ((((uintptr_t)dst | (uintptr_t)src) & 7u) == 0u)) {
        *(uint64_t *)(void *)dst = *(const uint64_t *)(const void *)src;
        return;
    }
    if (blocksize_B == 16u && ((((uintptr_t)dst | (uintptr_t)src) & 7u) == 0u)) {
        uint64_t *d64 = (uint64_t *)(void *)dst;
        const uint64_t *s64 = (const uint64_t *)(const void *)src;
        d64[0] = s64[0];
        d64[1] = s64[1];
        return;
    }
    {
        uint32_t i;
        for (i = 0u; i < blocksize_B; ++i)
            dst[i] = src[i];
    }
}

/* Exact Mesa ail_get_max_tile_size(blocksize_B): every tile is 16 KiB. */
static int ail_max_tile_for_blocksize(uint32_t blocksize_B,
                                      uint32_t *tw_out, uint32_t *th_out)
{
    switch (blocksize_B) {
    case 1u:  *tw_out = 128u; *th_out = 128u; return 1;
    case 2u:  *tw_out = 128u; *th_out =  64u; return 1;
    case 4u:  *tw_out =  64u; *th_out =  64u; return 1;
    case 8u:  *tw_out =  64u; *th_out =  32u; return 1;
    case 16u: *tw_out =  32u; *th_out =  32u; return 1;
    default:  return 0;
    }
}

static int ail_format_info(uint32_t fmt, uint32_t *bw_out, uint32_t *bh_out,
                           uint32_t *bs_out, uint8_t *comp_out)
{
    switch (fmt) {
    case G7_3D_TEX_FMT_L8:
    case G7_3D_TEX_FMT_A8:
        *bw_out = 1u; *bh_out = 1u; *bs_out = 1u; *comp_out = 0u;
        return 1;
    case G7_3D_TEX_FMT_BGRA8:
    case G7_3D_TEX_FMT_XRGB8:
        *bw_out = 1u; *bh_out = 1u; *bs_out = 4u; *comp_out = 0u;
        return 1;
    case G7_3D_TEX_FMT_DXT1:
        *bw_out = 4u; *bh_out = 4u; *bs_out = 8u; *comp_out = 1u;
        return 1;
    case G7_3D_TEX_FMT_DXT3:
    case G7_3D_TEX_FMT_DXT5:
        *bw_out = 4u; *bh_out = 4u; *bs_out = 16u; *comp_out = 1u;
        return 1;
    default:
        return 0;
    }
}

int g7_3d_ail_compute_layout(uint32_t kind, uint32_t fmt,
                             uint32_t width_px, uint32_t height_px,
                             uint32_t depth_or_faces, uint32_t mip_levels,
                             g7_3d_ail_layout_t *out)
{
    uint32_t bw_px = 0u, bh_px = 0u, blocksize_B = 0u;
    uint8_t is_comp = 0u;
    uint32_t max_tw = 0u, max_th = 0u;
    uint32_t w_el, h_el;
    uint32_t stx_tiles, sty_tiles, sarea_tiles;
    uint32_t pot_level = 0u, pot_w_px, pot_h_px;
    uint32_t alloc_levels, max_possible_mips;
    uint32_t l, large_end;
    uint32_t potw_el, poth_el;
    uint64_t offset_B = 0u;
    uint8_t pal;

    if (out == NULL)
        return 0;
    ail_zero_bytes(out, sizeof(*out));

    if (width_px == 0u || width_px > G7_3D_MAX_WIDTH ||
        height_px == 0u || height_px > G7_3D_MAX_HEIGHT ||
        mip_levels == 0u || mip_levels > G7_3D_MAX_MIP_LEVELS)
        return 0;

    switch (kind) {
    case G7_3D_TEX_KIND_2D:
        if (depth_or_faces != 1u)
            return 0;
        max_possible_mips = g7_3d_max_mips(width_px, height_px, 1u);
        break;
    case G7_3D_TEX_KIND_CUBE:
        if (depth_or_faces != 6u || width_px != height_px)
            return 0;
        max_possible_mips = g7_3d_max_mips(width_px, height_px, 1u);
        break;
    case G7_3D_TEX_KIND_VOL:
        if (depth_or_faces == 0u || depth_or_faces > G7_3D_MAX_VOL_DEPTH)
            return 0;
        max_possible_mips = g7_3d_max_mips(width_px, height_px, depth_or_faces);
        break;
    default:
        return 0;
    }

    if (mip_levels > max_possible_mips)
        return 0;

    if (!ail_format_info(fmt, &bw_px, &bh_px, &blocksize_B, &is_comp) ||
        !ail_max_tile_for_blocksize(blocksize_B, &max_tw, &max_th))
        return 0;

    /* Per Mesa ail_make_miptree(): hardware layer strides assume full mip chain
     * whenever levels > 1 (single-level textures allocate only level 0). */
    if (mip_levels > 1u) {
        uint32_t major_px = (width_px > height_px) ? width_px : height_px;
        if (kind == G7_3D_TEX_KIND_VOL && depth_or_faces > major_px)
            major_px = depth_or_faces;
        alloc_levels = ail_log2_floor(major_px) + 1u;
    } else {
        alloc_levels = 1u;
    }
    if (alloc_levels == 0u || alloc_levels > G7_3D_AIL_MAX_MIPS)
        return 0;

    w_el = ail_div_up(width_px, bw_px);
    h_el = ail_div_up(height_px, bh_px);
    stx_tiles = ail_div_up(w_el, max_tw);
    sty_tiles = ail_div_up(h_el, max_th);
    sarea_tiles = stx_tiles * sty_tiles;

    /* Determine first mip level entering the small POT miptail. */
    pot_w_px = bw_px * w_el;
    pot_h_px = bh_px * h_el;
    for (;;) {
        uint32_t pw_el = ail_div_up(pot_w_px, bw_px);
        uint32_t ph_el = ail_div_up(pot_h_px, bh_px);
        if (pw_el < max_tw || ph_el < max_th)
            break;
        pot_w_px = ail_minify(pot_w_px, 1u);
        pot_h_px = ail_minify(pot_h_px, 1u);
        pot_level++;
        if (pot_level >= G7_3D_AIL_MAX_MIPS)
            break;
    }

    /* Phase 1: Large 16 KiB block-tiled miptree [0 .. min(pot_level, alloc_levels)). */
    large_end = (pot_level < alloc_levels) ? pot_level : alloc_levels;
    for (l = 0u; l < large_end; ++l) {
        uint32_t tiles = sarea_tiles >> (2u * l);
        uint32_t lmask = (l == 0u) ? 0u : ((UINT32_C(1) << l) - 1u);
        int pad_left   = (stx_tiles & lmask) != 0u;
        int pad_bottom = (sty_tiles & lmask) != 0u;
        int pad_corner = pad_left && pad_bottom;
        uint64_t size_el, level_bytes;

        if (pad_left)
            tiles += (sty_tiles >> l);
        if (pad_bottom)
            tiles += (stx_tiles >> l);
        if (pad_corner)
            tiles += 1u;

        size_el = (uint64_t)tiles * (uint64_t)max_tw * (uint64_t)max_th;
        level_bytes = size_el * (uint64_t)blocksize_B;
        if (offset_B > UINT64_MAX - level_bytes - G7_3D_AIL_CACHELINE_SIZE)
            return 0;

        out->level_offsets_B[l] = offset_B;
        offset_B = ail_align_up_u64(offset_B + level_bytes, G7_3D_AIL_CACHELINE_SIZE);

        out->stride_el[l] = ail_div_up(ail_minify(width_px, l), bw_px);
        if (is_comp && pad_left)
            out->stride_el[l]++;
        out->tile_w_el[l] = max_tw;
        out->tile_h_el[l] = max_th;
    }

    /* Phase 2: Small POT miptree [pot_level .. alloc_levels). */
    if (is_comp) {
        /* Compressed formats round up to POT *before* minifying. */
        potw_el = ail_minify(ail_next_pow2(w_el), pot_level);
        poth_el = ail_minify(ail_next_pow2(h_el), pot_level);
    } else {
        potw_el = ail_next_pow2(ail_minify(w_el, pot_level));
        poth_el = ail_next_pow2(ail_minify(h_el, pot_level));
    }

    for (l = pot_level; l < alloc_levels; ++l) {
        uint64_t size_el = (uint64_t)potw_el * (uint64_t)poth_el;
        uint64_t level_bytes = size_el * (uint64_t)blocksize_B;
        uint32_t tdim;

        if (offset_B > UINT64_MAX - level_bytes - G7_3D_AIL_CACHELINE_SIZE)
            return 0;

        out->level_offsets_B[l] = offset_B;
        offset_B = ail_align_up_u64(offset_B + level_bytes, G7_3D_AIL_CACHELINE_SIZE);

        if (is_comp) {
            uint32_t minor = (potw_el < poth_el) ? potw_el : poth_el;
            tdim = ail_next_pow2(minor);
        } else {
            uint32_t minor = (w_el < h_el) ? w_el : h_el;
            tdim = ail_next_pow2(ail_minify(minor, l));
        }

        out->tile_w_el[l] = tdim;
        out->tile_h_el[l] = tdim;
        out->stride_el[l] = ail_div_up(ail_minify(width_px, l), bw_px);

        potw_el = ail_minify(potw_el, 1u);
        poth_el = ail_minify(poth_el, 1u);
    }

    out->level_offsets_B[alloc_levels] = offset_B;

    /* Layer stride & page_aligned_layers (G15C Gen9 AIL policy). */
    pal = (alloc_levels != 1u && offset_B > G7_3D_AIL_PAGE_SIZE) ? 1u : 0u;
    if (depth_or_faces == 1u)
        pal = 0u;

    out->kind                = kind;
    out->fmt                 = fmt;
    out->width_px            = width_px;
    out->height_px           = height_px;
    out->layers              = depth_or_faces;
    out->guest_levels        = mip_levels;
    out->alloc_levels        = alloc_levels;
    out->block_w_px          = bw_px;
    out->block_h_px          = bh_px;
    out->blocksize_B         = blocksize_B;
    out->is_compressed       = is_comp;
    out->page_aligned_layers = pal;
    out->pot_level           = (pot_level < alloc_levels) ? pot_level : alloc_levels;
    out->layer_stride_B      = pal ? ail_align_up_u64(offset_B, G7_3D_AIL_PAGE_SIZE) : offset_B;

    if (out->layer_stride_B > (UINT64_MAX - G7_3D_AIL_CACHELINE_SIZE) / (uint64_t)depth_or_faces)
        return 0;
    out->size_B = ail_align_up_u64(out->layer_stride_B * (uint64_t)depth_or_faces,
                                   G7_3D_AIL_CACHELINE_SIZE);
    return (out->size_B != 0u) ? 1 : 0;
}

int g7_3d_ail_element_offset_B(const g7_3d_ail_layout_t *layout,
                               uint32_t layer, uint32_t level,
                               uint32_t x_el, uint32_t y_el,
                               uint64_t *offset_out)
{
    uint32_t lvl_w_el, lvl_h_el;
    uint32_t tw, th, tiles_per_row, tile_idx, in_tile;
    uint64_t off;

    if (layout == NULL || offset_out == NULL ||
        layer >= layout->layers || level >= layout->alloc_levels)
        return 0;

    lvl_w_el = ail_div_up(ail_minify(layout->width_px, level), layout->block_w_px);
    lvl_h_el = ail_div_up(ail_minify(layout->height_px, level), layout->block_h_px);
    if (x_el >= lvl_w_el || y_el >= lvl_h_el)
        return 0;

    tw = layout->tile_w_el[level];
    th = layout->tile_h_el[level];
    if (tw == 0u || th == 0u || tw > 128u || th > 128u)
        return 0;

    tiles_per_row = ail_div_up(layout->stride_el[level], tw);
    tile_idx = (y_el / th) * tiles_per_row + (x_el / tw);
    in_tile = (uint32_t)g7_ail_morton128_lut[x_el & (tw - 1u)] |
              ((uint32_t)g7_ail_morton128_lut[y_el & (th - 1u)] << 1);

    off = (uint64_t)layer * layout->layer_stride_B +
          layout->level_offsets_B[level] +
          ((uint64_t)tile_idx * (uint64_t)tw * (uint64_t)th + (uint64_t)in_tile) *
              (uint64_t)layout->blocksize_B;
    if (off + layout->blocksize_B > layout->size_B)
        return 0;

    *offset_out = off;
    return 1;
}

static int ail_xfer_subresource(const g7_3d_ail_layout_t *layout,
                                uint32_t layer, uint32_t level,
                                uint8_t *tiled_base, uint64_t tiled_cap_B,
                                uint8_t *linear_buf, uint32_t linear_pitch_B,
                                int to_tiled)
{
    uint32_t lvl_w_el, lvl_h_el, tw, th, tiles_per_row, bs;
    uint32_t x_el, y_el;
    uint64_t base_off, tile_area_B;

    if (layout == NULL || tiled_base == NULL || linear_buf == NULL ||
        tiled_cap_B < layout->size_B ||
        layer >= layout->layers || level >= layout->alloc_levels)
        return 0;

    lvl_w_el = ail_div_up(ail_minify(layout->width_px, level), layout->block_w_px);
    lvl_h_el = ail_div_up(ail_minify(layout->height_px, level), layout->block_h_px);
    bs = layout->blocksize_B;
    if ((uint64_t)lvl_w_el * (uint64_t)bs > (uint64_t)linear_pitch_B)
        return 0;

    tw = layout->tile_w_el[level];
    th = layout->tile_h_el[level];
    if (tw == 0u || th == 0u || tw > 128u || th > 128u)
        return 0;

    tiles_per_row = ail_div_up(layout->stride_el[level], tw);
    base_off = (uint64_t)layer * layout->layer_stride_B + layout->level_offsets_B[level];
    tile_area_B = (uint64_t)tw * (uint64_t)th * (uint64_t)bs;

    for (y_el = 0u; y_el < lvl_h_el; ++y_el) {
        uint32_t ty = y_el / th;
        uint32_t ym = (uint32_t)g7_ail_morton128_lut[y_el & (th - 1u)] << 1;
        uint64_t row_tile_base = base_off + (uint64_t)ty * (uint64_t)tiles_per_row * tile_area_B;
        uint8_t *lin_row = linear_buf + (size_t)y_el * (size_t)linear_pitch_B;

        for (x_el = 0u; x_el < lvl_w_el; ++x_el) {
            uint32_t tx = x_el / tw;
            uint32_t in_tile = (uint32_t)g7_ail_morton128_lut[x_el & (tw - 1u)] | ym;
            uint64_t dst_off = row_tile_base + (uint64_t)tx * tile_area_B +
                               (uint64_t)in_tile * (uint64_t)bs;
            if (dst_off + bs > tiled_cap_B)
                return 0;
            if (to_tiled)
                ail_copy_el(tiled_base + dst_off, lin_row + (size_t)x_el * (size_t)bs, bs);
            else
                ail_copy_el(lin_row + (size_t)x_el * (size_t)bs, tiled_base + dst_off, bs);
        }
    }
    return 1;
}

int g7_3d_ail_tile_subresource(const g7_3d_ail_layout_t *layout,
                               uint32_t layer, uint32_t level,
                               uint8_t *tiled_base, uint64_t tiled_cap_B,
                               const uint8_t *linear_src, uint32_t linear_pitch_B)
{
    return ail_xfer_subresource(layout, layer, level, tiled_base, tiled_cap_B,
                                (uint8_t *)(uintptr_t)linear_src, linear_pitch_B, 1);
}

int g7_3d_ail_detile_subresource(const g7_3d_ail_layout_t *layout,
                                 uint32_t layer, uint32_t level,
                                 const uint8_t *tiled_base, uint64_t tiled_cap_B,
                                 uint8_t *linear_dst, uint32_t linear_pitch_B)
{
    return ail_xfer_subresource(layout, layer, level,
                                (uint8_t *)(uintptr_t)tiled_base, tiled_cap_B,
                                linear_dst, linear_pitch_B, 0);
}

static int ail_upload_slice_from_guest(const g7_3d_ail_layout_t *layout,
                                       uint32_t layer, uint32_t level,
                                       uint8_t *tiled_base, uint64_t tiled_cap_B,
                                       uint64_t slice_gpa,
                                       g7_3d_ail_guest_read_fn read_fn, void *read_ctx,
                                       uint64_t *bytes_consumed_io)
{
    uint8_t chunk[256];
    uint32_t lvl_w_el = ail_div_up(ail_minify(layout->width_px, level), layout->block_w_px);
    uint32_t lvl_h_el = ail_div_up(ail_minify(layout->height_px, level), layout->block_h_px);
    uint32_t bs = layout->blocksize_B;
    uint32_t max_chunk_els = (uint32_t)sizeof(chunk) / bs;
    uint32_t tw = layout->tile_w_el[level];
    uint32_t th = layout->tile_h_el[level];
    uint32_t tiles_per_row = ail_div_up(layout->stride_el[level], tw);
    uint64_t base_off = (uint64_t)layer * layout->layer_stride_B + layout->level_offsets_B[level];
    uint64_t tile_area_B = (uint64_t)tw * (uint64_t)th * (uint64_t)bs;
    uint64_t cursor = 0u;
    uint32_t y_el;

    if (max_chunk_els == 0u || tw == 0u || th == 0u || tw > 128u || th > 128u)
        return 0;

    for (y_el = 0u; y_el < lvl_h_el; ++y_el) {
        uint32_t ty = y_el / th;
        uint32_t ym = (uint32_t)g7_ail_morton128_lut[y_el & (th - 1u)] << 1;
        uint64_t row_tile_base = base_off + (uint64_t)ty * (uint64_t)tiles_per_row * tile_area_B;
        uint32_t x_el = 0u;

        while (x_el < lvl_w_el) {
            uint32_t n_els = lvl_w_el - x_el;
            uint32_t n_bytes, k;
            if (n_els > max_chunk_els)
                n_els = max_chunk_els;
            n_bytes = n_els * bs;
            if (read_fn(read_ctx, slice_gpa + cursor, chunk, n_bytes) != 0)
                return 0;
            for (k = 0u; k < n_els; ++k) {
                uint32_t cx = x_el + k;
                uint32_t tx = cx / tw;
                uint32_t in_tile = (uint32_t)g7_ail_morton128_lut[cx & (tw - 1u)] | ym;
                uint64_t dst_off = row_tile_base + (uint64_t)tx * tile_area_B +
                                   (uint64_t)in_tile * (uint64_t)bs;
                if (dst_off + bs > tiled_cap_B)
                    return 0;
                ail_copy_el(tiled_base + dst_off, chunk + (size_t)k * (size_t)bs, bs);
            }
            cursor += (uint64_t)n_bytes;
            x_el += n_els;
        }
    }

    *bytes_consumed_io += cursor;
    return 1;
}

int g7_3d_ail_upload_from_guest(const g7_3d_ail_layout_t *layout,
                                uint8_t *tiled_base, uint64_t tiled_cap_B,
                                uint64_t guest_gpa, uint32_t guest_total_bytes,
                                g7_3d_ail_guest_read_fn read_fn, void *read_ctx)
{
    uint64_t expected_min = 0u;
    uint64_t consumed = 0u;

    if (layout == NULL || tiled_base == NULL || read_fn == NULL ||
        tiled_cap_B < layout->size_B || guest_gpa == 0u)
        return 0;

    if (!g7_3d_tex_mip_bytes(layout->kind, layout->fmt,
                             layout->width_px, layout->height_px,
                             layout->layers, layout->guest_levels, &expected_min))
        return 0;
    if ((uint64_t)guest_total_bytes < expected_min ||
        guest_gpa > UINT64_MAX - (uint64_t)guest_total_bytes)
        return 0;

    if (layout->kind == G7_3D_TEX_KIND_VOL) {
        uint32_t l;
        for (l = 0u; l < layout->guest_levels; ++l) {
            uint32_t md = ail_minify(layout->layers, l);
            uint32_t z;
            for (z = 0u; z < md; ++z) {
                if (!ail_upload_slice_from_guest(layout, z, l, tiled_base, tiled_cap_B,
                                                 guest_gpa + consumed, read_fn, read_ctx,
                                                 &consumed))
                    return 0;
            }
        }
    } else {
        /* 2D (layers=1) and Cube (layers=6): face-major, mip-minor tightly packed. */
        uint32_t f, l;
        for (f = 0u; f < layout->layers; ++f) {
            for (l = 0u; l < layout->guest_levels; ++l) {
                if (!ail_upload_slice_from_guest(layout, f, l, tiled_base, tiled_cap_B,
                                                 guest_gpa + consumed, read_fn, read_ctx,
                                                 &consumed))
                    return 0;
            }
        }
    }

    return (consumed == expected_min) ? 1 : 0;
}
