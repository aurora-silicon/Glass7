/* SPDX-License-Identifier: MIT */
/*
 * Freestanding ARM64 G15C (J516c / T6031 / HAL200) v2 Dynamic TA/FS Render
 * Engine encoder for Glass7.
 *
 * Encodes arbitrary WxH (up to 2048x2048) G15C tile geometry, Gen9 linear PBE
 * descriptors, uncompressed GPU-tiled Z32F+S8 ZLS packets, 8-slot Gen9 Texture
 * + HAL200 Sampler tables (2D/Cube/Vol, BGRA8/XRGB8/L8/A8/BC1/BC2/BC3 + mips),
 * HAL200 PPP bind states (viewport/scissor/depth/stencil/blend Pass Type/cull),
 * and direct + indexed VDM streams with zero floating-point types/instructions,
 * zero _fltused, zero __chkstk, and zero heap allocations.
 */

#include "g7_render3d.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ---- Compile-time VA & internal arena layout invariants ----------------- */

_Static_assert((G7_3D_VDM_VA & (G7_3D_PAGE_SIZE - 1u)) == 0u, "VDM VA 16 KiB aligned");
_Static_assert(G7_3D_VDM_VA >= G7_3D_COMPACT_BASE + UINT64_C(0x800000) &&
               G7_3D_VDM_VA + G7_3D_VDM_SIZE <= G7_3D_COMPACT_BASE + UINT64_C(0x2000000),
               "VDM arena must stay in Mesa compact +8 MiB..+32 MiB aperture");
_Static_assert(G7_3D_VDM_BIND_BASE_OFF + G7_3D_MAX_DRAWS_PER_PASS * G7_3D_VDM_BIND_STRIDE <=
               G7_3D_VDM_SELECTOR_BASE_OFF, "bind groups fit before selectors");
_Static_assert(G7_3D_VDM_SELECTOR_BASE_OFF + G7_3D_MAX_DRAWS_PER_PASS * 8u <=
               G7_3D_VDM_SCISSOR_BASE_OFF, "selectors fit before scissors");
_Static_assert(G7_3D_VDM_SCISSOR_BASE_OFF + G7_3D_MAX_DRAWS_PER_PASS * 16u <=
               G7_3D_VDM_DBIAS_BASE_OFF, "scissors fit before depth bias");
_Static_assert(G7_3D_VDM_DBIAS_BASE_OFF + G7_3D_MAX_DRAWS_PER_PASS * 12u <=
               G7_3D_VDM_OCLQRY_OFF, "depth bias fits before OQ scratch");
_Static_assert(G7_3D_VDM_OCLQRY_OFF + 1024u <= G7_3D_VDM_STREAM_OFF,
               "OQ scratch fits before VDM stream");
_Static_assert(G7_3D_DATA_DRAWS_BASE_OFF +
               (uint64_t)G7_3D_MAX_DRAWS_PER_PASS * G7_3D_DRAW_DATA_STRIDE <= G7_3D_DATA_SIZE,
               "per-draw data slots fit inside 1 MiB data arena");
_Static_assert(G7_3D_DRAW_PS_CONST_OFF + (uint64_t)G7_3D_MAX_CONST_VEC4 * 16u <=
               G7_3D_DRAW_DATA_STRIDE, "VS/PS constants fit per-draw slot");
_Static_assert((G7_3D_DATA_PBE_OFF & 31u) == 0u &&
               (G7_3D_DATA_RT_TEX_OFF & 31u) == 0u &&
               G7_3D_DATA_RT_TEX_OFF == 0x00080u &&
               G7_3D_DATA_RT_SMP_OFF == 0x000A0u &&
               (G7_3D_DATA_RT_SMP_OFF & 7u) == 0u &&
               G7_3D_DATA_BG_LOAD_PTRS_OFF == 0x000B0u &&
               (G7_3D_DATA_BG_LOAD_PTRS_OFF & 7u) == 0u &&
               G7_3D_DATA_PASS_UNIF_OFF == 0x000C0u &&
               G7_3D_DATA_PBE_OFF + 32u <= G7_3D_DATA_RT_TEX_OFF &&
               G7_3D_DATA_RT_TEX_OFF + 32u <= G7_3D_DATA_RT_SMP_OFF &&
               G7_3D_DATA_RT_SMP_OFF + 8u <= G7_3D_DATA_BG_LOAD_PTRS_OFF &&
               G7_3D_DATA_BG_LOAD_PTRS_OFF + 16u <= G7_3D_DATA_PASS_UNIF_OFF &&
               G7_3D_DATA_PASS_UNIF_OFF + 64u <= G7_3D_DATA_VIT_OFF &&
               (G7_3D_DATA_VIT_OFF & 63u) == 0u &&
               (G7_3D_DRAW_TEX_TABLE_OFF & 63u) == 0u &&
               (G7_3D_DRAW_SMP_TABLE_OFF & 63u) == 0u &&
               (G7_3D_DRAW_VIT_OFF & 63u) == 0u &&
               (G7_3D_IOTO_SLOT_BYTES & 63u) == 0u,
               "all descriptor/VIT/IOTO offsets must satisfy hardware alignment");
_Static_assert((G7_3D_ZLS_ALLOWED_MASK & UINT64_C(1)) == 0u,
               "ZLS_CONTROL bit 0 is forbidden on G15C");

static const g7_agx_render3d_hal_t g7_default_g15c_hal = {
    .chip_id              = UINT32_C(0x6031),
    .desc_gen             = 9u,
    .isa_rev              = G7_AGX_ISA_AGX3B,
    .zls_pixel_bits       = 15u,
    .tex_tiled_layout_val = 2u,
    .container_lead_size  = G7_3D_AGX3_CONTAINER_LEAD_SIZE,
    .vdm_barrier_word     = G7_3D_VDM_BARRIER_G15C,
    .needs_uat_clean      = 1u,
    .pad                  = {0u, 0u, 0u},
};

/* ---- Little-endian serialization helpers -------------------------------- */

static void st_le16(uint8_t *dst, uint16_t v)
{
    dst[0] = (uint8_t)(v & 0xffu);
    dst[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void st_le32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xffu);
    dst[1] = (uint8_t)((v >> 8) & 0xffu);
    dst[2] = (uint8_t)((v >> 16) & 0xffu);
    dst[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void st_le64(uint8_t *dst, uint64_t v)
{
    st_le32(dst, (uint32_t)v);
    st_le32(dst + 4u, (uint32_t)(v >> 32));
}

static uint32_t ld_le32(const uint8_t *src)
{
    return (uint32_t)src[0] | ((uint32_t)src[1] << 8) |
           ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
}

static uint32_t msb_u32(uint32_t v)
{
    uint32_t bit = 0u;
    while (v > 1u) {
        v >>= 1;
        bit++;
    }
    return bit;
}

static uint32_t msb_u64(uint64_t v)
{
    uint32_t bit = 0u;
    while (v > 1u) {
        v >>= 1;
        bit++;
    }
    return bit;
}

static uint32_t next_pow2_u32(uint32_t v)
{
    uint32_t r = 1u;
    while (r < v)
        r <<= 1;
    return r;
}

static uint64_t align_up_u64(uint64_t v, uint64_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

static uint32_t morton_space_bits(uint32_t x)
{
    uint32_t accum = 0u;
    uint32_t i;
    for (i = 0u; i < 14u; ++i)
        accum |= (x & (UINT32_C(1) << i)) << i;
    return accum;
}

/* ---- Pure-integer IEEE-754 binary32 arithmetic (zero float / _fltused) -- */

uint32_t g7_3d_u32_half_to_f32_bits(uint32_t twice_val)
{
    uint32_t k, exp, frac;

    if (twice_val == 0u)
        return 0u;
    k = msb_u32(twice_val);
    exp = 126u + k;
    if (k <= 23u)
        frac = (twice_val << (23u - k)) & UINT32_C(0x7fffff);
    else
        frac = (twice_val >> (k - 23u)) & UINT32_C(0x7fffff);
    return (exp << 23) | frac;
}

static uint32_t ratio_to_f32_bits(uint64_t num, uint64_t den, uint32_t negative)
{
    int32_t exp_unbiased;
    uint64_t a, b, scaled, q, r, two_r;

    if (num == 0u || den == 0u ||
        num > UINT64_C(0x7fffffff) || den > UINT64_C(0x7fffffff))
        return 0u;

    exp_unbiased = (int32_t)msb_u64(num) - (int32_t)msb_u64(den);
    if (exp_unbiased >= 0) {
        if (num < (den << (uint32_t)exp_unbiased))
            exp_unbiased--;
    } else {
        if ((num << (uint32_t)(-exp_unbiased)) < den)
            exp_unbiased--;
    }

    if (exp_unbiased >= 0) {
        a = num;
        b = den << (uint32_t)exp_unbiased;
    } else {
        a = num << (uint32_t)(-exp_unbiased);
        b = den;
    }

    scaled = a << 23;
    q = scaled / b;
    r = scaled % b;
    two_r = r << 1;

    if (two_r > b || (two_r == b && (q & 1u) != 0u)) {
        q++;
        if (q == (UINT64_C(1) << 24)) {
            q >>= 1;
            exp_unbiased++;
        }
    }

    return ((negative ? UINT32_C(1) : UINT32_C(0)) << 31) |
           ((uint32_t)(127 + exp_unbiased) << 23) |
           ((uint32_t)q & UINT32_C(0x7fffff));
}

uint32_t g7_3d_u8_unorm_to_f32_bits(uint8_t value)
{
    if (value == 0u)
        return UINT32_C(0x00000000);
    if (value == 255u)
        return UINT32_C(0x3f800000);
    return ratio_to_f32_bits((uint64_t)value, UINT64_C(255), 0u);
}

void g7_3d_argb8888_to_rgba_f32_bits(uint32_t argb, uint32_t out_rgba[4])
{
    if (out_rgba == NULL)
        return;
    out_rgba[0] = g7_3d_u8_unorm_to_f32_bits((uint8_t)((argb >> 16) & 0xffu));
    out_rgba[1] = g7_3d_u8_unorm_to_f32_bits((uint8_t)((argb >> 8) & 0xffu));
    out_rgba[2] = g7_3d_u8_unorm_to_f32_bits((uint8_t)(argb & 0xffu));
    out_rgba[3] = g7_3d_u8_unorm_to_f32_bits((uint8_t)((argb >> 24) & 0xffu));
}

uint32_t g7_3d_isp_merge_upper_bits(uint32_t dim)
{
    const uint64_t mant_num = UINT64_C(0xddb3d9); /* 1.732051f exact significand */
    uint32_t shift;
    uint64_t num, q, r, two_r;

    if (dim == 0u || dim > 16384u)
        return 0u;

    shift = msb_u32(dim);
    if ((mant_num << shift) < ((uint64_t)dim << 23))
        shift++;

    num = mant_num << shift;
    q = num / (uint64_t)dim;
    r = num % (uint64_t)dim;
    two_r = r << 1;

    if (two_r > (uint64_t)dim || (two_r == (uint64_t)dim && (q & 1u) != 0u)) {
        q++;
        if (q == (UINT64_C(1) << 24)) {
            q >>= 1;
            shift--;
        }
    }

    return ((127u - shift) << 23) | ((uint32_t)q & UINT32_C(0x7fffff));
}

uint32_t g7_3d_f32_half(uint32_t bits)
{
    uint32_t sign = bits & UINT32_C(0x80000000);
    uint32_t exp = (bits >> 23) & 0xffu;
    uint32_t frac = bits & UINT32_C(0x007fffff);

    if (exp == 0xffu || (exp == 0u && frac == 0u))
        return bits;
    if (exp > 1u)
        return sign | ((exp - 1u) << 23) | frac;
    /* exp == 1 (smallest normal -> subnormal) or exp == 0 (subnormal) */
    {
        uint32_t sig = (exp == 1u) ? (UINT32_C(0x00800000) | frac) : frac;
        uint32_t lsb = sig & 1u;
        uint32_t half = sig >> 1;
        if (lsb != 0u && (half & 1u) != 0u)
            half++;
        return sign | half;
    }
}

uint32_t g7_3d_f32_add(uint32_t a_bits, uint32_t b_bits)
{
    uint32_t sa = a_bits >> 31;
    uint32_t sb = b_bits >> 31;
    uint32_t ea = (a_bits >> 23) & 0xffu;
    uint32_t eb = (b_bits >> 23) & 0xffu;
    uint32_t fa = a_bits & UINT32_C(0x007fffff);
    uint32_t fb = b_bits & UINT32_C(0x007fffff);
    int32_t exp_a, exp_b, exp_res;
    uint64_t ma, mb, mres;
    uint32_t sign_res;

    if (ea == 0xffu || eb == 0xffu)
        return UINT32_C(0x7fc00000);
    if (ea == 0u && fa == 0u)
        return (eb == 0u && fb == 0u) ? (a_bits & b_bits) : b_bits;
    if (eb == 0u && fb == 0u)
        return a_bits;

    exp_a = (ea == 0u) ? -126 : ((int32_t)ea - 127);
    exp_b = (eb == 0u) ? -126 : ((int32_t)eb - 127);
    ma = (uint64_t)((ea == 0u) ? fa : (fa | UINT32_C(0x00800000))) << 3;
    mb = (uint64_t)((eb == 0u) ? fb : (fb | UINT32_C(0x00800000))) << 3;

    /* Ensure |a| >= |b| */
    if (exp_a < exp_b || (exp_a == exp_b && ma < mb)) {
        int32_t te = exp_a; exp_a = exp_b; exp_b = te;
        uint64_t tm = ma; ma = mb; mb = tm;
        uint32_t ts = sa; sa = sb; sb = ts;
    }

    {
        uint32_t diff = (uint32_t)(exp_a - exp_b);
        if (diff >= 30u) {
            mb = (mb != 0u) ? 1u : 0u;
        } else if (diff > 0u) {
            uint64_t lost = mb & ((UINT64_C(1) << diff) - 1u);
            mb = (mb >> diff) | (lost != 0u ? 1u : 0u);
        }
    }

    sign_res = sa;
    exp_res = exp_a;
    if (sa == sb) {
        mres = ma + mb;
        if ((mres & (UINT64_C(1) << 27)) != 0u) {
            uint64_t sticky = mres & 1u;
            mres = (mres >> 1) | sticky;
            exp_res++;
        }
    } else {
        mres = ma - mb;
        if (mres == 0u)
            return 0u;
        while ((mres & (UINT64_C(1) << 26)) == 0u && exp_res > -126) {
            mres <<= 1;
            exp_res--;
        }
    }

    /* Round to nearest even using 3 guard/round/sticky bits */
    {
        uint64_t grs = mres & 7u;
        uint64_t sig = mres >> 3;
        if (grs > 4u || (grs == 4u && (sig & 1u) != 0u)) {
            sig++;
            if (sig == (UINT64_C(1) << 24)) {
                sig >>= 1;
                exp_res++;
            }
        }
        if (exp_res > 127)
            return (sign_res << 31) | UINT32_C(0x7f7fffff);
        if ((sig & (UINT64_C(1) << 23)) == 0u)
            return (sign_res << 31) | (uint32_t)(sig & UINT32_C(0x007fffff));
        return (sign_res << 31) | ((uint32_t)(exp_res + 127) << 23) |
               (uint32_t)(sig & UINT32_C(0x007fffff));
    }
}

uint32_t g7_3d_f32_sub(uint32_t a_bits, uint32_t b_bits)
{
    return g7_3d_f32_add(a_bits, b_bits ^ UINT32_C(0x80000000));
}

/* ---- Default VA map ----------------------------------------------------- */

void g7_render3d_default_va_map(struct g7_render3d_va_map *out)
{
    if (out == NULL)
        return;
    out->compact_base  = G7_3D_COMPACT_BASE;
    out->vdm_va        = G7_3D_VDM_VA;
    out->vdm_size      = G7_3D_VDM_SIZE;
    out->data_va       = G7_3D_DATA_VA;
    out->data_size     = G7_3D_DATA_SIZE;
    out->usc_helper_va = G7_3D_USC_HELPER_VA;
    out->usc_code_va   = G7_3D_USC_CODE_VA;
    out->usc_code_size = G7_3D_USC_CODE_SIZE;
    out->ioto_va       = G7_3D_IOTO_VA;
    out->ioto_size     = G7_3D_IOTO_SIZE;
}

/* ---- Dynamic G15C Tile Geometry Calculator ------------------------------ */

int g7_render3d_compute_tile_geometry(uint32_t width, uint32_t height,
                                      uint32_t utile_w, uint32_t utile_h,
                                      uint32_t samples, uint32_t sample_size_B,
                                      struct g7_render3d_tile_geometry *out)
{
    uint32_t tx, ty, bx, by, sx, sy;
    uint64_t e, tilemap_bytes, tpc_bytes, utile_bytes;

    if (out == NULL || width == 0u || height == 0u ||
        width > G7_3D_MAX_WIDTH || height > G7_3D_MAX_HEIGHT)
        return 0;
    if (!((utile_w == 32u && utile_h == 32u) ||
          (utile_w == 32u && utile_h == 16u) ||
          (utile_w == 16u && utile_h == 16u)))
        return 0;
    if (samples != 1u && samples != 2u && samples != 4u)
        return 0;
    if (sample_size_B == 0u || (sample_size_B & 7u) != 0u)
        return 0;

    utile_bytes = (uint64_t)sample_size_B * (uint64_t)utile_w *
                  (uint64_t)utile_h * (uint64_t)samples;
    if (utile_bytes > UINT64_C(65536))
        return 0;

    tx = (width + 31u) / 32u;
    ty = (height + 31u) / 32u;
    bx = (uint32_t)align_up_u64(((uint64_t)tx + 3u) / 4u, 4u);
    by = (uint32_t)align_up_u64(((uint64_t)ty + 3u) / 4u, 4u);
    sx = bx * (utile_w == 16u ? 2u : 1u);
    sy = by * (utile_h == 16u ? 2u : 1u);
    e = (4u * (uint64_t)sx) * (4u * (uint64_t)sy);

    tilemap_bytes = align_up_u64(5u * e, UINT64_C(0x1000));
    tpc_bytes = (uint64_t)G7_3D_G15C_CLUSTERS * e * 8u;
    if (tilemap_bytes > G7_3D_G15C_MAX_TILEMAP_BYTES ||
        tpc_bytes > G7_3D_G15C_MAX_TPC_BYTES)
        return 0;

    out->width              = width;
    out->height             = height;
    out->tiles_x            = tx;
    out->tiles_y            = ty;
    out->total_tiles        = tx * ty;
    out->macro_bx           = bx;
    out->macro_by           = by;
    out->utile_w            = utile_w;
    out->utile_h            = utile_h;
    out->samples            = samples;
    out->sample_size_B      = sample_size_B;
    out->merge_upper_x_bits = g7_3d_isp_merge_upper_bits(width);
    out->merge_upper_y_bits = g7_3d_isp_merge_upper_bits(height);
    out->isp_zls_pixels     = (width - 1u) | ((height - 1u) << 15);
    out->tilemap_bytes      = tilemap_bytes;
    out->tpc_bytes          = tpc_bytes;
    return 1;
}

/* ---- Gen9 Linear PBE Color Store Descriptor ----------------------------- */

int g7_render3d_pack_pbe_gen9(uint32_t width, uint32_t height,
                              uint32_t stride_B, uint32_t rt_fmt,
                              uint64_t color_va, uint8_t out[32])
{
    uint8_t swz_r, swz_g, swz_b, swz_a;
    uint64_t w0, w1;

    if (out == NULL || width == 0u || height == 0u ||
        width > G7_3D_MAX_WIDTH || height > G7_3D_MAX_HEIGHT)
        return 0;
    if (stride_B < width * 4u || stride_B < 16u || (stride_B & 15u) != 0u ||
        stride_B - 16u >= (UINT32_C(1) << 21))
        return 0;
    if (color_va == 0u || (color_va & 15u) != 0u || (color_va >> 44) != 0u)
        return 0;

    if (rt_fmt == G7_3D_RT_FMT_BGRA8 || rt_fmt == G7_3D_RT_FMT_XRGB8) {
        swz_r = 2u; swz_g = 1u; swz_b = 0u; swz_a = 3u;
    } else if (rt_fmt == G7_3D_RT_FMT_RGBA8) {
        swz_r = 0u; swz_g = 1u; swz_b = 2u; swz_a = 3u;
    } else {
        return 0;
    }

    memset(out, 0, 32u);
    w0 = UINT64_C(2);                       /* DIMENSION_2D = 2 */
    w0 |= UINT64_C(0) << 4;                 /* LAYOUT_LINEAR = 0 */
    w0 |= UINT64_C(0x28) << 6;              /* CHANNELS_R8G8B8A8 = 0x28 */
    w0 |= UINT64_C(0) << 13;                /* TYPE_UNORM = 0 */
    w0 |= (uint64_t)swz_r << 16;
    w0 |= (uint64_t)swz_g << 18;
    w0 |= (uint64_t)swz_b << 20;
    w0 |= (uint64_t)swz_a << 22;
    w0 |= (uint64_t)(width - 1u) << 24;
    w0 |= (uint64_t)(height - 1u) << 38;    /* Gen9 height_shift = 38 */

    w1 = color_va >> 4;
    w1 |= (uint64_t)(stride_B - 16u) << 40; /* Gen9 linear stride bits 40..60 */

    st_le64(out + 0u, w0);
    st_le64(out + 8u, w1);
    return 1;
}

/* ---- Uncompressed G15C ZLS Depth (Z32F 64x64) + Stencil (S8 128x128) ---- */

static int zls_plane_layout(uint32_t width, uint32_t height,
                            uint32_t tile_w, uint32_t tile_h,
                            uint32_t bytes_per_sample,
                            uint64_t *bytes_out, uint32_t *stride_out)
{
    uint64_t level0, layer_stride, pages;

    if (width == 0u || height == 0u ||
        width > G7_3D_MAX_WIDTH || height > G7_3D_MAX_HEIGHT)
        return 0;

    if (width >= tile_w && height >= tile_h) {
        uint64_t tx = ((uint64_t)width + tile_w - 1u) / tile_w;
        uint64_t ty = ((uint64_t)height + tile_h - 1u) / tile_h;
        level0 = tx * ty * G7_3D_PAGE_SIZE;
    } else {
        uint64_t pot_w = (uint64_t)next_pow2_u32(width);
        uint64_t pot_h = (uint64_t)next_pow2_u32(height);
        uint64_t raw = pot_w * pot_h * (uint64_t)bytes_per_sample;
        level0 = align_up_u64(raw, UINT64_C(128));
    }

    layer_stride = align_up_u64(level0, G7_3D_PAGE_SIZE);
    pages = layer_stride / G7_3D_PAGE_SIZE;
    if (pages == 0u || (pages - 1u) > (UINT32_MAX >> 14))
        return 0;

    if (bytes_out != NULL)
        *bytes_out = layer_stride;
    if (stride_out != NULL)
        *stride_out = (uint32_t)(((pages - 1u) << 14) | 1u);
    return 1;
}

int g7_render3d_zls_depth_layout(uint32_t width, uint32_t height,
                                 uint64_t *bytes_out, uint32_t *stride_out)
{
    return zls_plane_layout(width, height, 64u, 64u, 4u, bytes_out, stride_out);
}

int g7_render3d_zls_stencil_layout(uint32_t width, uint32_t height,
                                   uint64_t *bytes_out, uint32_t *stride_out)
{
    return zls_plane_layout(width, height, 128u, 128u, 1u, bytes_out, stride_out);
}

int g7_render3d_pack_zls(uint32_t width, uint32_t height,
                         const struct g7_render3d_zls_config *cfg,
                         struct g7_render3d_zls_packet *out)
{
    uint64_t z_bytes = 0u, s_bytes = 0u;
    uint32_t z_stride = 0u, s_stride = 0u;
    uint64_t ctrl = 0u;

    if (cfg == NULL || out == NULL || width == 0u || height == 0u ||
        width > G7_3D_MAX_WIDTH || height > G7_3D_MAX_HEIGHT)
        return 0;

    memset(out, 0, sizeof(*out));
    out->isp_bgobjdepth = G7_3D_F32_ONE;
    out->isp_bgobjvals  = G7_3D_ISP_BGOBJVALS_BASE;

    if (cfg->depth_va == 0u && cfg->stencil_va == 0u) {
        if (cfg->depth_load || cfg->depth_store || cfg->stencil_load || cfg->stencil_store)
            return 0;
        return 1;
    }

    if (cfg->depth_va != 0u) {
        if ((cfg->depth_va & (G7_3D_PAGE_SIZE - 1u)) != 0u ||
            cfg->depth_buf_bytes == 0u ||
            (cfg->depth_buf_bytes & (G7_3D_PAGE_SIZE - 1u)) != 0u)
            return 0;
        if (cfg->depth_load > 1u || cfg->depth_store > 1u)
            return 0;
        if (!g7_3d_f32_bits_finite(cfg->clear_depth_bits))
            return 0;
        if (!g7_render3d_zls_depth_layout(width, height, &z_bytes, &z_stride))
            return 0;
        if (z_bytes > cfg->depth_buf_bytes)
            return 0;
        out->depth_base = cfg->depth_va;
        out->depth_stride = z_stride;
        out->isp_bgobjdepth = cfg->clear_depth_bits;
        if (cfg->depth_load)
            ctrl |= G7_3D_ZLS_Z_LOAD;
        if (cfg->depth_store)
            ctrl |= G7_3D_ZLS_Z_STORE;
    } else if (cfg->depth_load || cfg->depth_store) {
        return 0;
    }

    if (cfg->stencil_va != 0u) {
        if ((cfg->stencil_va & (G7_3D_PAGE_SIZE - 1u)) != 0u ||
            cfg->stencil_buf_bytes == 0u ||
            (cfg->stencil_buf_bytes & (G7_3D_PAGE_SIZE - 1u)) != 0u)
            return 0;
        if (cfg->stencil_load > 1u || cfg->stencil_store > 1u)
            return 0;
        if (!g7_render3d_zls_stencil_layout(width, height, &s_bytes, &s_stride))
            return 0;
        if (s_bytes > cfg->stencil_buf_bytes)
            return 0;
        out->stencil_base = cfg->stencil_va;
        out->stencil_stride = s_stride;
        out->isp_bgobjvals = G7_3D_ISP_BGOBJVALS_BASE | (uint32_t)cfg->clear_stencil;
        if (cfg->stencil_load)
            ctrl |= G7_3D_ZLS_S_LOAD;
        if (cfg->stencil_store)
            ctrl |= G7_3D_ZLS_S_STORE;
    } else if (cfg->stencil_load || cfg->stencil_store) {
        return 0;
    }

    /* G15C HAL200 uses the 15-bit pair (width-1) | ((height-1) << 15). */
    out->isp_zls_pixels = (width - 1u) | ((height - 1u) << 15);
    out->zls_ctrl = ctrl;
    return 1;
}

static int zls_tiled_offset_B(uint32_t width, uint32_t height,
                              uint32_t full_tile_w, uint32_t full_tile_h,
                              uint32_t bytes_per_sample,
                              uint32_t x, uint32_t y, uint64_t *offset_out)
{
    uint32_t tile_w, tile_h, tiles_per_row, tile_idx, in_tile;

    if (offset_out == NULL || width == 0u || height == 0u ||
        width > G7_3D_MAX_WIDTH || height > G7_3D_MAX_HEIGHT ||
        x >= width || y >= height)
        return 0;

    if (width >= full_tile_w && height >= full_tile_h) {
        tile_w = full_tile_w;
        tile_h = full_tile_h;
    } else {
        uint32_t minor = width < height ? width : height;
        uint32_t dim = next_pow2_u32(minor);
        tile_w = dim;
        tile_h = dim;
    }

    tiles_per_row = (width + tile_w - 1u) / tile_w;
    tile_idx = (y / tile_h) * tiles_per_row + (x / tile_w);
    in_tile = morton_space_bits(x & (tile_w - 1u)) |
              (morton_space_bits(y & (tile_h - 1u)) << 1);
    *offset_out = ((uint64_t)tile_idx * (uint64_t)tile_w * (uint64_t)tile_h +
                   (uint64_t)in_tile) * (uint64_t)bytes_per_sample;
    return 1;
}

int g7_render3d_zls_tiled_z32f_offset_B(uint32_t width, uint32_t height,
                                        uint32_t x, uint32_t y,
                                        uint64_t *offset_out)
{
    return zls_tiled_offset_B(width, height, 64u, 64u, 4u, x, y, offset_out);
}

int g7_render3d_zls_tiled_s8_offset_B(uint32_t width, uint32_t height,
                                      uint32_t x, uint32_t y,
                                      uint64_t *offset_out)
{
    return zls_tiled_offset_B(width, height, 128u, 128u, 1u, x, y, offset_out);
}

/* ---- G15C Gen9 Texture Descriptor (32 B) & HAL200 Sampler (8 B) --------- */

int g7_render3d_pack_texture_gen9(const struct g7_render3d_tex_desc_params *p,
                                  uint8_t out[32])
{
    uint32_t dim, layout, channels;
    uint32_t swz_r, swz_g, swz_b, swz_a;
    uint32_t bpp = 4u;
    uint32_t has_levels, extended = 0u;
    uint64_t w0 = 0u, w1 = 0u, w2 = 0u, w3 = 0u;

    if (p == NULL || out == NULL)
        return 0;

    memset(out, 0, 32u);
    if (p->gpu_va == 0u)
        return 1; /* Reserved all-zero null texture descriptor */

    if ((p->gpu_va & 15u) != 0u || (p->gpu_va >> 44) != 0u)
        return 0;
    if (p->width == 0u || p->width > G7_3D_MAX_WIDTH ||
        p->height == 0u || p->height > G7_3D_MAX_HEIGHT ||
        p->mip_levels == 0u || p->mip_levels > G7_3D_MAX_MIP_LEVELS)
        return 0;

    switch (p->kind) {
    case G7_3D_TEX_KIND_2D:
        if (p->depth_or_faces == 0u ||
            (!p->linear && p->depth_or_faces != 1u) ||
            (p->linear && p->depth_or_faces > 0x800u))
            return 0;
        dim = (p->depth_or_faces > 1u) ? 3u : 2u; /* 2D Array or 2D */
        break;
    case G7_3D_TEX_KIND_CUBE:
        if (p->depth_or_faces != 6u || p->width != p->height)
            return 0;
        dim = 6u; /* Texture dimension: Cube */
        break;
    case G7_3D_TEX_KIND_VOL:
        if (p->depth_or_faces == 0u || p->depth_or_faces > G7_3D_MAX_VOL_DEPTH)
            return 0;
        dim = 5u; /* Texture dimension: 3D */
        break;
    default:
        return 0;
    }

    switch (p->fmt) {
    case G7_3D_TEX_FMT_BGRA8:
        channels = 0x28u; /* R8G8B8A8 */
        if (p->is_rgba_order) {
            swz_r = 0u; swz_g = 1u; swz_b = 2u; swz_a = 3u;
        } else {
            swz_r = 2u; swz_g = 1u; swz_b = 0u; swz_a = 3u;
        }
        bpp = 4u;
        break;
    case G7_3D_TEX_FMT_XRGB8:
        channels = 0x28u; /* R8G8B8A8 with A forced ONE (4) */
        swz_r = 2u; swz_g = 1u; swz_b = 0u; swz_a = 4u;
        bpp = 4u;
        break;
    case G7_3D_TEX_FMT_L8:
        channels = 0x00u; /* R8 swizzled RRR1 */
        swz_r = 0u; swz_g = 0u; swz_b = 0u; swz_a = 4u;
        bpp = 1u;
        break;
    case G7_3D_TEX_FMT_A8:
        channels = 0x00u; /* R8 swizzled 000R */
        swz_r = 5u; swz_g = 5u; swz_b = 5u; swz_a = 0u;
        bpp = 1u;
        break;
    case G7_3D_TEX_FMT_DXT1:
        channels = 0x74u; /* BC1 */
        swz_r = 0u; swz_g = 1u; swz_b = 2u; swz_a = 3u;
        bpp = 0u;
        break;
    case G7_3D_TEX_FMT_DXT3:
        channels = 0x75u; /* BC2 */
        swz_r = 0u; swz_g = 1u; swz_b = 2u; swz_a = 3u;
        bpp = 0u;
        break;
    case G7_3D_TEX_FMT_DXT5:
        channels = 0x76u; /* BC3 */
        swz_r = 0u; swz_g = 1u; swz_b = 2u; swz_a = 3u;
        bpp = 0u;
        break;
    default:
        return 0;
    }

    /* Single-mip uncompressed 2D textures may use Layout = 0 (AGX_LAYOUT_LINEAR).
     * All BC1-3, multi-mip, Cube, 3D Volume, and tiled 2D textures use
     * Layout = 2 (AGX_LAYOUT_GPU) on Gen9+ (M3-M6) or Layout = 1 on M1/M2 via HAL. */
    if (p->linear) {
        if (bpp == 0u || p->kind != G7_3D_TEX_KIND_2D || p->mip_levels != 1u)
            return 0;
        if (p->linear_stride_B < p->width * bpp || p->linear_stride_B < 16u ||
            (p->linear_stride_B & 15u) != 0u)
            return 0;
        if (((p->linear_stride_B - 16u) >> 4) > 0xffffu)
            return 0;
        if (p->depth_or_faces > 1u) {
            if (p->linear_layer_stride_B < 128u ||
                (p->linear_layer_stride_B & 127u) != 0u ||
                ((p->linear_layer_stride_B - 128u) >> 7) > UINT64_C(0x7ffffff))
                return 0;
        }
        layout = 0u; /* AGX_LAYOUT_LINEAR */
    } else {
        layout = (p->tiled_layout_val != 0u) ? (uint32_t)p->tiled_layout_val : 2u;
        if (layout != 1u && layout != 2u)
            return 0;
    }

    has_levels = (p->mip_levels > 1u) ? 1u : 0u;

    /* Word 0 (bits 0..63) per Mesa cmdbuf.xml Texture Gen9 */
    w0 |= (uint64_t)dim;
    w0 |= (uint64_t)layout << 4;
    w0 |= (uint64_t)channels << 6;
    w0 |= UINT64_C(0) << 13; /* Type = UNORM (0) */
    w0 |= (uint64_t)swz_r << 16;
    w0 |= (uint64_t)swz_g << 19;
    w0 |= (uint64_t)swz_b << 22;
    w0 |= (uint64_t)swz_a << 25;
    w0 |= (uint64_t)(p->width - 1u) << 28;
    w0 |= (uint64_t)(p->height - 1u) << 42;
    /* Samples [57:56] = 0 (1x) */
    if (has_levels)
        w0 |= UINT64_C(1) << 58; /* Has levels */
    /* Compressed [59] = 0 (no lossless accel buffer; BCn uses Channels 0x74..0x76) */

    /* Word 1 (bits 64..127) */
    w1 |= p->gpu_va >> 4;
    if (p->srgb)
        w1 |= UINT64_C(1) << 44; /* bit 108: sRGB */
    if (layout == 0u) {
        uint64_t stride_field = (uint64_t)((p->linear_stride_B - 16u) >> 4);
        w1 |= (stride_field & 0xffffu) << 46; /* bits 110..125 */
        if (p->depth_or_faces > 1u && p->linear_layer_stride_B >= 128u) {
            extended = 1u;
            w1 |= UINT64_C(1) << 63; /* bit 127: Extended */
        }
    } else {
        /* Per Mesa hk_image_view.c & test-hk-native-descriptor.c:
         * Cube Depth counts cubes (faces / 6 = 1 -> encoded 0);
         * 2D/3D Depth counts slices (depth_or_faces - 1). */
        uint32_t depth_val = (p->kind == G7_3D_TEX_KIND_CUBE)
                                 ? (p->depth_or_faces / 6u)
                                 : p->depth_or_faces;
        uint32_t plain_2d;
        uint32_t pal;

        w1 |= ((uint64_t)(depth_val - 1u) & 0xffffu) << 46; /* bits 110..125 */
        extended = has_levels;
        /* Per Mesa agx_native_descriptor.c: word1[62] MUST be clear for plain
         * single-layer, single-level 2D AGX_LAYOUT_GPU textures. */
        plain_2d = (p->kind == G7_3D_TEX_KIND_2D && layout == 2u &&
                    depth_val == 1u && !extended) ? 1u : 0u;
        pal = plain_2d ? 0u : (p->page_aligned_layers ? 1u : 0u);
        if (pal)
            w1 |= UINT64_C(1) << 62; /* bit 126: Page-aligned layers */
        if (extended)
            w1 |= UINT64_C(1) << 63; /* bit 127: Extended */
    }

    /* Word 2 (bits 128..191): linear array stride (if linear+extended) + First/Last level */
    if (layout == 0u && extended) {
        w2 |= (uint64_t)(p->depth_or_faces - 1u) & UINT64_C(0x7ff); /* bits 128..138 */
        w2 |= (((p->linear_layer_stride_B - 128u) >> 7) & UINT64_C(0x7ffffff)) << 11; /* bits 139..165 */
    }
    w2 |= (uint64_t)((p->mip_levels - 1u) & 0xfu) << 48; /* bits 176..179: Last level */

    /* Word 3 (bits 192..255): hardware-reserved / zero per Mesa AGX_TEXTURE_GEN9_pack. */
    w3 = 0u;

    st_le64(out + 0u,  w0);
    st_le64(out + 8u,  w1);
    st_le64(out + 16u, w2);
    st_le64(out + 24u, w3);
    return 1;
}

static uint32_t aniso_to_log2(uint8_t aniso)
{
    if (aniso <= 1u) return 0u;
    if (aniso == 2u) return 1u;
    if (aniso == 4u) return 2u;
    if (aniso == 8u) return 3u;
    if (aniso == 16u) return 4u;
    return 0xffu;
}

int g7_render3d_pack_sampler_hal200(const G7_3D_SAMPLER_STATE *s,
                                    uint32_t mip_levels,
                                    uint8_t out[8])
{
    uint32_t aniso_log2, max_lod, mip_filter, border;
    uint64_t w = 0u;

    if (s == NULL || out == NULL)
        return 0;
    if (s->addr_u > G7_3D_ADDR_MAX || s->addr_v > G7_3D_ADDR_MAX ||
        s->addr_w > G7_3D_ADDR_MAX ||
        s->min_filter > G7_3D_FILTER_MAX || s->mag_filter > G7_3D_FILTER_MAX ||
        s->mip_filter > G7_3D_MIP_MAX)
        return 0;

    aniso_log2 = aniso_to_log2(s->max_aniso);
    if (aniso_log2 == 0xffu)
        return 0;

    /* Per Mesa hk_sampler.c + agx_native_descriptor.c (AGX_CHIP_G15C = GEN4):
     * - For single-level textures (mip_levels <= 1), hardware clamps to level 0
     *   via the texture descriptor (has_levels=0, last_level=0). Packing
     *   max_lod=0 + AGX_MIP_FILTER_NONE suppresses minification & anisotropic
     *   footprint taps on G15C; keep max_lod=14.0 (0x380) and promote MIP_NONE
     *   to MIP_POINT so linear and anisotropic sampling execute authentically.
     * - For multi-level textures (mip_levels > 1): D3DTEXF_NONE clamps to mip 0
     *   (max_lod=0, MIP_NONE); POINT/LINEAR clamp max_lod to (mip_levels - 1). */
    if (mip_levels <= 1u) {
        max_lod = 0x380u; /* 14.0 in 4.6 fixed-point (VK_LOD_CLAMP_NONE) */
        mip_filter = (s->mip_filter == G7_3D_MIP_NONE) ? G7_3D_MIP_POINT : (uint32_t)s->mip_filter;
    } else if (s->mip_filter == G7_3D_MIP_NONE) {
        max_lod = 0u;
        mip_filter = G7_3D_MIP_NONE;
    } else {
        uint32_t ml = (mip_levels - 1u) << 6; /* 4.6 fixed-point LOD */
        max_lod = ml > 0x380u ? 0x380u : ml;
        mip_filter = (uint32_t)s->mip_filter;
    }
    border = (s->border_argb != 0u) ? 3u : 0u; /* 3=Custom, 0=Transparent black */

    /* Exact cmdbuf.xml Sampler (G15C AGX_SAMPLER_GENERATION_GEN4) bit layout */
    w |= (uint64_t)0u;                            /* [9:0]   Minimum LOD = 0.0 */
    w |= (uint64_t)(max_lod & 0x3ffu) << 10;      /* [19:10] Maximum LOD */
    w |= (uint64_t)(aniso_log2 & 7u) << 20;       /* [22:20] Maximum anisotropy */
    w |= (uint64_t)(s->mag_filter & 3u) << 23;    /* [24:23] Magnify */
    w |= (uint64_t)(s->min_filter & 3u) << 25;    /* [26:25] Minify */
    w |= (uint64_t)(mip_filter & 3u) << 27;       /* [28:27] Mip filter */
    w |= (uint64_t)(s->addr_u & 7u) << 29;        /* [31:29] Wrap S */
    w |= (uint64_t)(s->addr_v & 7u) << 32;        /* [34:32] Wrap T */
    w |= (uint64_t)(s->addr_w & 7u) << 35;        /* [37:35] Wrap R */
    w |= (uint64_t)(border & 3u) << 55;           /* [56:55] Border colour (GEN4) */

    st_le64(out, w);
    return 1;
}

/* Exact Mesa agx_ioto_load_pack_ldimm_long for patchable IOTO uniform loads. */
void g7_render3d_patch_ioto_ldimm(uint16_t dest_half, uint32_t imm, uint8_t out[8])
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
    st_le64(out, dest | val);
}

/* ---- Shader Program Validation (Attestation / Container Framing) -------- */

static int validate_agx3b_container(const uint8_t *code, uint32_t bytes)
{
    uint32_t lead, block_size, off;
    int found_stop = 0;

    if (code == NULL || bytes < G7_3D_AGX3_ENTRY_OFFSET + 64u || (bytes & 63u) != 0u)
        return 0;
    lead = ld_le32(code + 0u);
    if (lead != G7_3D_AGX3_CONTAINER_LEAD_SIZE)
        return 0;
    block_size = ld_le32(code + G7_3D_AGX3_ENTRY_OFFSET - 0x80u);
    if (block_size < 0x80u || (block_size & 63u) != 0u)
        return 0;
    if ((uint64_t)(G7_3D_AGX3_ENTRY_OFFSET - 0x80u) + (uint64_t)block_size > (uint64_t)bytes)
        return 0;

    /* Scan code body for terminal 0x0000000e stop word + zero tail padding. */
    {
        uint32_t code_end = (G7_3D_AGX3_ENTRY_OFFSET - 0x80u) + block_size;
        for (off = G7_3D_AGX3_ENTRY_OFFSET; off + 4u <= code_end; off += 2u) {
            if (ld_le32(code + off) == G7_3D_AGX3_STOP_WORD) {
                uint32_t tail;
                found_stop = 1;
                for (tail = off + 4u; tail < code_end; ++tail) {
                    if (code[tail] != 0u)
                        found_stop = 0;
                }
                if (found_stop)
                    break;
            }
        }
    }
    return found_stop;
}

static int ioto_reloc_active(uint8_t has_flag, uint32_t off)
{
    if (off == G7_3D_IOTO_RELOC_NONE)
        return 0;
    return (has_flag != 0u || off != 0u) ? 1 : 0;
}

static int shader_meta_valid(const struct g7_render3d_shader_meta *m)
{
    if (m == NULL)
        return 0;
    if (m->magic != G7_3D_SHADER_BUNDLE_MAGIC || m->version != G7_3D_SHADER_BUNDLE_VERSION)
        return 0;
    if (m->uvs_size < 4u || m->uvs_size > 139u || m->uvs_user_size > 125u)
        return 0;
    if (((m->counts_32 | m->counts_16) & UINT32_C(0xff000000)) != 0u)
        return 0;
    if (m->vit_bytes > G7_3D_DATA_VIT_MAX_BYTES ||
        m->rodata_bytes > G7_3D_DATA_RODATA_MAX_BYTES)
        return 0;
    if (m->fs_cf_bindings != 0u && m->vit_bytes < 4u)
        return 0;
    if (m->vs_ioto_bytes == 0u || m->vs_ioto_bytes > G7_3D_IOTO_SLOT_BYTES ||
        m->fs_ioto_bytes == 0u || m->fs_ioto_bytes > G7_3D_IOTO_SLOT_BYTES ||
        m->bg_ioto_bytes == 0u || m->bg_ioto_bytes > G7_3D_IOTO_SLOT_BYTES ||
        m->eot_ioto_bytes == 0u || m->eot_ioto_bytes > G7_3D_IOTO_SLOT_BYTES)
        return 0;
    if (ioto_reloc_active(m->vs_ioto_has_reloc, m->vs_ioto_reloc_off) &&
        (m->vs_ioto_reloc_off > m->vs_ioto_bytes ||
         m->vs_ioto_bytes - m->vs_ioto_reloc_off < 16u ||
         (m->vs_ioto_reloc_half & 1u) != 0u))
        return 0;
    if (ioto_reloc_active(m->fs_ioto_has_reloc, m->fs_ioto_reloc_off) &&
        (m->fs_ioto_reloc_off > m->fs_ioto_bytes ||
         m->fs_ioto_bytes - m->fs_ioto_reloc_off < 16u ||
         (m->fs_ioto_reloc_half & 1u) != 0u))
        return 0;
    if (m->tile_sample_size_B == 0u || (m->tile_sample_size_B & 7u) != 0u ||
        !((m->tile_width_px == 32u && m->tile_height_px == 32u) ||
          (m->tile_width_px == 32u && m->tile_height_px == 16u) ||
          (m->tile_width_px == 16u && m->tile_height_px == 16u)) ||
        m->samples != 1u)
        return 0;
    if (m->bg_rsrc_spec == 0u)
        return 0;
    if (m->vdm_state_words[0] != G7_3D_VDM_STATE_UPDATE_HEADER)
        return 0;
    if (m->fs_depth_layout > 3u)
        return 0;
    return 1;
}

uint32_t g7_render3d_validate_shader_program(const struct g7_render3d_shader_program *prog)
{
    uint32_t i;
    uint8_t vs_or = 0u, ps_or = 0u;

    if (prog == NULL)
        return G7_3D_ERR_ARGUMENT;
    for (i = 0u; i < 32u; ++i) {
        vs_or |= prog->vs_sha256[i];
        ps_or |= prog->ps_sha256[i];
    }
    if (vs_or == 0u || ps_or == 0u)
        return G7_3D_ERR_UNPINNED_SHADER;
    if (!shader_meta_valid(&prog->meta))
        return G7_3D_ERR_UNPINNED_SHADER;
    if (prog->vs_ioto == NULL || prog->fs_ioto == NULL ||
        prog->bg_ioto == NULL || prog->eot_ioto == NULL)
        return G7_3D_ERR_UNPINNED_SHADER;
    if (prog->meta.vit_bytes != 0u && prog->vit == NULL)
        return G7_3D_ERR_UNPINNED_SHADER;
    if (prog->meta.rodata_bytes != 0u && prog->rodata == NULL)
        return G7_3D_ERR_UNPINNED_SHADER;
    if (!validate_agx3b_container(prog->vs_code, prog->vs_code_bytes) ||
        !validate_agx3b_container(prog->fs_code, prog->fs_code_bytes) ||
        !validate_agx3b_container(prog->bg_code, prog->bg_code_bytes) ||
        !validate_agx3b_container(prog->eot_code, prog->eot_code_bytes))
        return G7_3D_ERR_UNPINNED_SHADER;
    return G7_3D_OK;
}

/* ---- Primitive mapping & per-draw PPP/Data encoding --------------------- */

static int prim_type_to_agx(uint32_t prim_type, uint8_t *agx_prim_out)
{
    switch (prim_type) {
    case G7_3D_PRIM_TRILIST:
        *agx_prim_out = 6u;  /* Triangles */
        return 1;
    case G7_3D_PRIM_TRISTRIP:
        *agx_prim_out = 9u;  /* Triangle strip */
        return 1;
    case G7_3D_PRIM_TRIFAN:
        *agx_prim_out = 11u; /* Triangle fan */
        return 1;
    default:
        return 0;
    }
}

static uint32_t pack_blend_summary(const G7_3D_CMD_SET_STATE *st,
                                   uint32_t rt_fmt, uint32_t rt_flags)
{
    return ((uint32_t)(st->blend_enable & 1u) << 0) |
           ((uint32_t)(st->blend_src & 0xfu) << 1) |
           ((uint32_t)(st->blend_dst & 0xfu) << 5) |
           ((uint32_t)(st->blend_op & 7u) << 9) |
           ((uint32_t)(st->color_write_mask & 0xfu) << 12) |
           ((uint32_t)(st->alpha_test_enable & 1u) << 16) |
           ((uint32_t)(st->alpha_test_func & 7u) << 17) |
           ((uint32_t)(st->alpha_test_ref & 0xffu) << 20) |
           ((rt_fmt == G7_3D_RT_FMT_XRGB8 ? 1u : 0u) << 28) |
           (((rt_flags & G7_3D_RT_FLAG_SRGB) != 0u ? 1u : 0u) << 29);
}

static uint32_t encode_draw_data_slot(const struct g7_render3d_pass_desc *pass,
                                      const struct g7_render3d_draw_desc *draw,
                                      uint32_t draw_idx,
                                      const struct g7_render3d_va_map *va,
                                      const g7_agx_render3d_hal_t *hal,
                                      uint8_t *data_cpu,
                                      uint32_t *bound_tex_out)
{
    const uint32_t slot_off = G7_3D_DATA_DRAWS_BASE_OFF + draw_idx * G7_3D_DRAW_DATA_STRIDE;
    const uint64_t slot_va  = va->data_va + (uint64_t)slot_off;
    uint8_t *slot_cpu = data_cpu + slot_off;
    uint8_t *tex_tbl = slot_cpu + G7_3D_DRAW_TEX_TABLE_OFF;
    uint8_t *smp_tbl = slot_cpu + G7_3D_DRAW_SMP_TABLE_OFF;
    uint8_t *brd_tbl = slot_cpu + G7_3D_DRAW_BORDER_OFF;
    uint32_t tex_mask = 0u;
    uint32_t bound_cnt = 0u;
    uint32_t s;

    memset(slot_cpu, 0, G7_3D_DRAW_DATA_STRIDE);

    /* Pack 8-slot G15C Texture Gen9 + HAL200 Sampler + Border tables */
    for (s = 0u; s < G7_3D_MAX_SAMPLERS; ++s) {
        const G7_3D_SAMPLER_STATE *smp = &draw->state.samplers[s];
        const struct g7_render3d_bound_tex *bt = &draw->textures[s];
        struct g7_render3d_tex_desc_params tp;
        uint32_t border_rgba[4];

        memset(&tp, 0, sizeof(tp));
        if (smp->tex_id != 0u && bt->gpu_va != 0u) {
            tp.gpu_va              = bt->gpu_va;
            tp.kind                = bt->kind;
            tp.fmt                 = bt->fmt;
            tp.width               = bt->width;
            tp.height              = bt->height;
            tp.depth_or_faces      = bt->depth_or_faces;
            tp.mip_levels          = bt->mip_levels;
            tp.linear_stride_B     = bt->linear_stride_B;
            tp.linear              = bt->linear;
            tp.srgb                = smp->srgb;
            tp.page_aligned_layers = bt->page_aligned_layers;
            tp.tiled_layout_val    = bt->tiled_layout_val ? bt->tiled_layout_val
                                                          : hal->tex_tiled_layout_val;
            tex_mask |= (UINT32_C(1) << s);
            bound_cnt++;
        } else if (smp->tex_id != 0u && bt->gpu_va == 0u) {
            return G7_3D_ERR_RESOURCE_UNKNOWN;
        }

        if (!g7_render3d_pack_texture_gen9(&tp, tex_tbl + s * 32u))
            return G7_3D_ERR_ENCODE;
        /* Per Mesa agx_native_descriptor.c (AGX_SAMPLER_GENERATION_GEN4_HAL200),
         * AGX3 sampler heap elements are 32 B apart (8-B descriptor + 24 B zero). */
        if (!g7_render3d_pack_sampler_hal200(smp, tp.gpu_va ? tp.mip_levels : 1u,
                                             smp_tbl + s * 32u))
            return G7_3D_ERR_ENCODE;

        g7_3d_argb8888_to_rgba_f32_bits(smp->border_argb, border_rgba);
        st_le32(brd_tbl + s * 16u + 0u,  border_rgba[0]);
        st_le32(brd_tbl + s * 16u + 4u,  border_rgba[1]);
        st_le32(brd_tbl + s * 16u + 8u,  border_rgba[2]);
        st_le32(brd_tbl + s * 16u + 12u, border_rgba[3]);
    }

    if (draw->vit_override != NULL && draw->shader.vit_bytes != 0u) {
        if (draw->shader.vit_bytes > G7_3D_DATA_VIT_MAX_BYTES)
            return G7_3D_ERR_OVERFLOW;
        memcpy(slot_cpu + G7_3D_DRAW_VIT_OFF, draw->vit_override,
               (size_t)draw->shader.vit_bytes);
    }

    if (draw->vs_const_vec4_count > 0u) {
        if (draw->vs_const_vec4_count > G7_3D_MAX_CONST_VEC4 || draw->vs_const_words == NULL)
            return G7_3D_ERR_BOUNDS;
        memcpy(slot_cpu + G7_3D_DRAW_VS_CONST_OFF, draw->vs_const_words,
               (size_t)draw->vs_const_vec4_count * 16u);
    }
    if (draw->ps_const_vec4_count > 0u) {
        if (draw->ps_const_vec4_count > G7_3D_MAX_CONST_VEC4 || draw->ps_const_words == NULL)
            return G7_3D_ERR_BOUNDS;
        memcpy(slot_cpu + G7_3D_DRAW_PS_CONST_OFF, draw->ps_const_words,
               (size_t)draw->ps_const_vec4_count * 16u);
    }

    /* Uniform header (64 B) */
    st_le64(slot_cpu + G7_3D_DRAW_UNIF_HDR_OFF + 0x00u, draw->vb_va);
    st_le64(slot_cpu + G7_3D_DRAW_UNIF_HDR_OFF + 0x08u, draw->indexed ? draw->ib_va : 0u);
    st_le64(slot_cpu + G7_3D_DRAW_UNIF_HDR_OFF + 0x10u, slot_va + G7_3D_DRAW_TEX_TABLE_OFF);
    st_le64(slot_cpu + G7_3D_DRAW_UNIF_HDR_OFF + 0x18u, slot_va + G7_3D_DRAW_SMP_TABLE_OFF);
    st_le64(slot_cpu + G7_3D_DRAW_UNIF_HDR_OFF + 0x20u, slot_va + G7_3D_DRAW_VS_CONST_OFF);
    st_le64(slot_cpu + G7_3D_DRAW_UNIF_HDR_OFF + 0x28u, slot_va + G7_3D_DRAW_PS_CONST_OFF);
    st_le32(slot_cpu + G7_3D_DRAW_UNIF_HDR_OFF + 0x30u, draw->vertex_stride);
    st_le32(slot_cpu + G7_3D_DRAW_UNIF_HDR_OFF + 0x34u, draw->vertex_decl_mask);
    st_le32(slot_cpu + G7_3D_DRAW_UNIF_HDR_OFF + 0x38u,
            pack_blend_summary(&draw->state, pass->color_fmt, pass->rt_flags));
    st_le32(slot_cpu + G7_3D_DRAW_UNIF_HDR_OFF + 0x3cu, draw->state.blend_factor_argb);

    /* Resource-pair header (64 B, Mesa-compatible tex/smp pointer pair at +0/+8) */
    st_le64(slot_cpu + G7_3D_DRAW_RES_PAIR_OFF + 0x00u, slot_va + G7_3D_DRAW_TEX_TABLE_OFF);
    st_le64(slot_cpu + G7_3D_DRAW_RES_PAIR_OFF + 0x08u, slot_va + G7_3D_DRAW_SMP_TABLE_OFF);
    st_le64(slot_cpu + G7_3D_DRAW_RES_PAIR_OFF + 0x10u, draw->vb_va);
    st_le64(slot_cpu + G7_3D_DRAW_RES_PAIR_OFF + 0x18u, slot_va + G7_3D_DRAW_VS_CONST_OFF);
    st_le64(slot_cpu + G7_3D_DRAW_RES_PAIR_OFF + 0x20u, slot_va + G7_3D_DRAW_PS_CONST_OFF);
    st_le32(slot_cpu + G7_3D_DRAW_RES_PAIR_OFF + 0x28u, tex_mask);
    st_le32(slot_cpu + G7_3D_DRAW_RES_PAIR_OFF + 0x2cu, draw->vs_const_vec4_count);
    st_le32(slot_cpu + G7_3D_DRAW_RES_PAIR_OFF + 0x30u, draw->ps_const_vec4_count);
    st_le32(slot_cpu + G7_3D_DRAW_RES_PAIR_OFF + 0x34u, 0u);

    if (bound_tex_out != NULL)
        *bound_tex_out = bound_cnt;
    return G7_3D_OK;
}

static uint32_t encode_draw_ppp_state(const struct g7_render3d_pass_desc *pass,
                                      const struct g7_render3d_draw_desc *draw,
                                      uint32_t draw_idx,
                                      const struct g7_render3d_va_map *va,
                                      uint8_t *vdm_cpu,
                                      uint8_t bind_tail_out[68],
                                      uint32_t *selector_compact_out)
{
    const uint32_t bind_off = G7_3D_VDM_BIND_BASE_OFF + draw_idx * G7_3D_VDM_BIND_STRIDE;
    const uint32_t sel_off  = G7_3D_VDM_SELECTOR_BASE_OFF + draw_idx * 8u;
    const uint32_t sc_off   = G7_3D_VDM_SCISSOR_BASE_OFF + draw_idx * 16u;
    const uint32_t db_off   = G7_3D_VDM_DBIAS_BASE_OFF + draw_idx * 12u;
    const uint32_t compact_base = (uint32_t)(va->vdm_va - va->compact_base);
    const uint32_t grp_compact  = compact_base + bind_off;

    uint8_t *bg  = vdm_cpu + bind_off;
    uint8_t *vp  = bg + 0x80u;
    uint8_t *vr  = bg + 0xa8u;
    uint8_t *sel = vdm_cpu + sel_off;
    uint8_t *sc  = vdm_cpu + sc_off;
    uint8_t *db  = vdm_cpu + db_off;

    const G7_3D_CMD_SET_STATE *st = &draw->state;
    const struct g7_render3d_shader_meta *m = &draw->shader;
    uint32_t vp_x_u = 0u, vp_y_u = 0u, vp_w_u = 0u, vp_h_u = 0u;
    uint32_t vp_x1, vp_y1;
    uint32_t sc_min_x, sc_min_y, sc_max_x, sc_max_y;
    uint32_t half_w, half_h, tx, ty, sz;
    uint64_t vit_va;
    uint32_t fs_prog_hi, fs_prog_lo;
    uint32_t primary_fc, secondary_fc, output_select;
    uint32_t z_func, z_disable_write, prim_face, stencil_word;
    uint32_t pass_type, depth_mode, sec_face, cull_word;
    uint32_t rc_min_x, rc_min_y, rc_max_x_tiles, rc_max_y_tiles, rc_lo, rc_hi;

    if (!g7_3d_f32_bits_to_u32_clamped(st->vp_x_bits, &vp_x_u) ||
        !g7_3d_f32_bits_to_u32_clamped(st->vp_y_bits, &vp_y_u) ||
        !g7_3d_f32_bits_to_u32_clamped(st->vp_w_bits, &vp_w_u) ||
        !g7_3d_f32_bits_to_u32_clamped(st->vp_h_bits, &vp_h_u))
        return G7_3D_ERR_DIMENSIONS;

    if (vp_w_u == 0u || vp_h_u == 0u ||
        vp_x_u > pass->width || vp_y_u > pass->height ||
        vp_w_u > pass->width - vp_x_u || vp_h_u > pass->height - vp_y_u)
        return G7_3D_ERR_DIMENSIONS;

    vp_x1 = vp_x_u + vp_w_u;
    vp_y1 = vp_y_u + vp_h_u;

    if (st->scissor_enable) {
        if (st->scissor_x > pass->width || st->scissor_y > pass->height ||
            st->scissor_w > pass->width - st->scissor_x ||
            st->scissor_h > pass->height - st->scissor_y)
            return G7_3D_ERR_DIMENSIONS;
        sc_min_x = st->scissor_x;
        sc_min_y = st->scissor_y;
        sc_max_x = st->scissor_x + st->scissor_w;
        sc_max_y = st->scissor_y + st->scissor_h;
    } else {
        sc_min_x = vp_x_u;
        sc_min_y = vp_y_u;
        sc_max_x = vp_x1;
        sc_max_y = vp_y1;
    }

    if (sc_min_x < vp_x_u) sc_min_x = vp_x_u;
    if (sc_min_y < vp_y_u) sc_min_y = vp_y_u;
    if (sc_max_x > vp_x1)  sc_max_x = vp_x1;
    if (sc_max_y > vp_y1)  sc_max_y = vp_y1;
    if (sc_max_x < sc_min_x) sc_max_x = sc_min_x;
    if (sc_max_y < sc_min_y) sc_max_y = sc_min_y;

    /* Scissor record (16 B): max_x, min_x, max_y, min_y, min_z, max_z */
    st_le16(sc + 0u, (uint16_t)sc_max_x);
    st_le16(sc + 2u, (uint16_t)sc_min_x);
    st_le16(sc + 4u, (uint16_t)sc_max_y);
    st_le16(sc + 6u, (uint16_t)sc_min_y);
    st_le32(sc + 8u,  st->vp_minz_bits);
    st_le32(sc + 12u, st->vp_maxz_bits);

    /* Depth bias record (12 B) */
    st_le32(db + 0u, 0u);
    st_le32(db + 4u, 0u);
    st_le32(db + 8u, 0u);

    /* Draw-state selector (8 B) */
    st_le32(sel + 0u, G7_3D_DRAW_STATE_SELECTOR_W0);
    st_le16(sel + 4u, (uint16_t)draw_idx);
    st_le16(sel + 6u, (uint16_t)draw_idx);
    *selector_compact_out = compact_base + sel_off;

    memset(bg, 0, G7_3D_VDM_BIND_STRIDE);

    /* Slot 1 (+0x00): FS record (28 B) */
    if (m->fs_cf_bindings != 0u) {
        if (draw->vit_override != NULL)
            vit_va = va->data_va + G7_3D_DATA_DRAWS_BASE_OFF +
                     (uint64_t)draw_idx * G7_3D_DRAW_DATA_STRIDE + G7_3D_DRAW_VIT_OFF;
        else
            vit_va = va->data_va + G7_3D_DATA_VIT_OFF;
    } else {
        vit_va = 0u;
    }
    fs_prog_hi = (uint32_t)((draw->fs_ioto_va >> 38) << 22);
    fs_prog_lo = (uint32_t)((draw->fs_ioto_va >> 6) & UINT32_C(0xffffffff));

    st_le32(bg + 0x00u, G7_3D_PPP_FS_HEADER);
    st_le32(bg + 0x04u, (m->fs_cf_bindings << 16) | (uint32_t)(vit_va >> 32));
    st_le32(bg + 0x08u, (uint32_t)vit_va);
    st_le32(bg + 0x0cu, 0u);
    st_le32(bg + 0x10u, fs_prog_hi);
    st_le32(bg + 0x14u, fs_prog_lo);
    st_le32(bg + 0x18u, 0u);

    /* Slot 2 (+0x1C): OUTPUT record (28 B, overlapping +0x30 PRIMARY_FACE hdr+fc) */
    output_select = (m->vs_osel & UINT32_C(0x007dffff)) |
                    (m->fs_cf_bindings ? (UINT32_C(1) << 16) : 0u) |
                    (m->fs_reads_z ? (UINT32_C(1) << 21) : 0u);
    st_le32(bg + 0x1cu, G7_3D_PPP_OUTPUT_HEADER);
    st_le32(bg + 0x20u, output_select);
    st_le32(bg + 0x24u, 0u);
    st_le32(bg + 0x28u, 0u); /* 1 viewport => count - 1 == 0 */
    st_le32(bg + 0x2cu, m->uvs_size);

    /* Slot 3 (+0x30): PRIMARY_FACE record (28 B): Depth + Stencil state.
     * Per Mesa agx_hal200_draw_state.c:210-226, filled triangles NEVER set
     * bit 26 (primitive_tri_merge_disable) even for sampled FS, and stencil
     * testing MUST set both bits 18 and 19 (0x000c0000). */
    primary_fc = UINT32_C(0x00040200) |
                 (st->scissor_enable ? UINT32_C(0x00010000) : 0u) |
                 (st->stencil_enable ? UINT32_C(0x000c0000) : 0u);

    z_func = st->depth_enable ? (uint32_t)st->depth_func : G7_3D_CMP_ALWAYS;
    z_disable_write = (st->depth_enable && st->depth_write) ? 0u : 1u;
    prim_face = ((uint32_t)st->stencil_ref & 0xffu) |
                (UINT32_C(0x0f) << 8) |
                (z_disable_write << 21) |
                ((z_func & 7u) << 24);

    if (st->stencil_enable) {
        stencil_word = ((uint32_t)st->stencil_write_mask & 0xffu) |
                       (((uint32_t)st->stencil_read_mask & 0xffu) << 8) |
                       (((uint32_t)st->stencil_pass_op & 7u) << 16) |
                       (((uint32_t)st->stencil_zfail_op & 7u) << 19) |
                       (((uint32_t)st->stencil_fail_op & 7u) << 22) |
                       (((uint32_t)st->stencil_func & 7u) << 25);
    } else {
        stencil_word = UINT32_C(0x0e000000); /* Compare=ALWAYS, ops=KEEP, masks=0 */
    }

    st_le32(bg + 0x30u, G7_3D_PPP_PRIMARY_FACE_HEADER);
    st_le32(bg + 0x34u, primary_fc);
    st_le32(bg + 0x38u, prim_face);
    st_le32(bg + 0x3cu, stencil_word);
    st_le32(bg + 0x40u, prim_face);
    st_le32(bg + 0x44u, stencil_word);
    st_le32(bg + 0x48u, 0u);

    /* Slot 4 (+0x4C): SECONDARY_FACE record (20 B): Pass Type (Blend/AlphaTest) */
    pass_type = G7_3D_PASS_OPAQUE;
    if (st->blend_enable && st->alpha_test_enable)
        pass_type = G7_3D_PASS_TRANSLUCENT_PUNCH_THRU;
    else if (st->blend_enable)
        pass_type = G7_3D_PASS_TRANSLUCENT;
    else if (st->alpha_test_enable)
        pass_type = G7_3D_PASS_PUNCH_THROUGH;

    /* Per Mesa agx_ppp_hal200_graphics_core.h:228-255 (linked_native_mask =
     * 0xe2600000), strip legacy linker bit 26 (disable_tri_merging) on filled
     * triangles. Per Mesa agx_linker.c:890, when color_write_mask == 0u,
     * set tag_write_disable (bit 21) AND force pass_type = OPAQUE (0). */
    secondary_fc = UINT32_C(0x00000200) |
                   ((pass_type & 3u) << 29) |
                   (m->fs_fragment_control & UINT32_C(0x60200200));
    if (st->color_write_mask == 0u) {
        secondary_fc = (secondary_fc & ~UINT32_C(0xe0000000)) | (UINT32_C(1) << 21);
    }
    /* Mask strictly to HAL200 validator canonical bits 0x60200200 (bit 26 clear). */
    secondary_fc &= UINT32_C(0x60200200);

    depth_mode = m->fs_early_tests ? 3u : m->fs_depth_layout;
    sec_face = (UINT32_C(0x07e00000) & ~UINT32_C(0x00c00000)) |
               ((depth_mode & 3u) << 22); /* object_type = 0 (Triangle) */

    st_le32(bg + 0x4cu, G7_3D_PPP_SECONDARY_FACE_HDR);
    st_le32(bg + 0x50u, secondary_fc);
    st_le32(bg + 0x54u, sec_face);
    st_le32(bg + 0x58u, sec_face);
    st_le32(bg + 0x5cu, UINT32_C(0x0001ffff));

    /* Slot 6 (+0x60): W_CLAMP + CULL2 (12 B) */
    st_le32(bg + 0x60u, G7_3D_PPP_W_CLAMP_CULL2_GEN6);
    st_le32(bg + 0x64u, G7_3D_PPP_W_CLAMP_DEFAULT);
    st_le32(bg + 0x68u, G7_3D_PPP_CULL2_DEFAULT);

    /* Slot 7 (+0x6C): CULL (8 B) */
    cull_word = UINT32_C(0x00000480) |
                ((uint32_t)st->cull_mode & 3u) |
                (((uint32_t)st->front_face_ccw & 1u) << 16);
    st_le32(bg + 0x6cu, G7_3D_PPP_CULL_HEADER);
    st_le32(bg + 0x70u, cull_word);

    /* Slot 5 (+0x80): VIEWPORT (40 B) with dynamic tile-grid region clip */
    rc_min_x = sc_min_x / 32u;
    rc_min_y = sc_min_y / 32u;
    rc_max_x_tiles = (sc_max_x > 0u) ? ((sc_max_x + 31u) / 32u) : 1u;
    rc_max_y_tiles = (sc_max_y > 0u) ? ((sc_max_y + 31u) / 32u) : 1u;
    if (rc_max_x_tiles <= rc_min_x) rc_max_x_tiles = rc_min_x + 1u;
    if (rc_max_y_tiles <= rc_min_y) rc_max_y_tiles = rc_min_y + 1u;

    rc_lo = ((rc_max_x_tiles - 1u) & 0x1ffu) |
            ((rc_min_x & 0x1ffu) << 16) |
            (UINT32_C(1) << 31);
    rc_hi = ((rc_max_y_tiles - 1u) & 0x1ffu) |
            ((rc_min_y & 0x1ffu) << 16);

    half_w = g7_3d_f32_half(st->vp_w_bits);
    half_h = g7_3d_f32_half(st->vp_h_bits);
    tx     = g7_3d_f32_add(st->vp_x_bits, half_w);
    ty     = g7_3d_f32_add(st->vp_y_bits, half_h);
    sz     = g7_3d_f32_sub(st->vp_maxz_bits, st->vp_minz_bits);

    st_le32(vp + 0u,  G7_3D_PPP_VIEWPORT_GEN6_1VP);
    st_le32(vp + 4u,  rc_lo);
    st_le32(vp + 8u,  rc_hi);
    st_le32(vp + 12u, 0u);
    st_le32(vp + 16u, tx);
    st_le32(vp + 20u, half_w);
    st_le32(vp + 24u, ty);
    st_le32(vp + 28u, half_h);
    st_le32(vp + 32u, st->vp_minz_bits);
    st_le32(vp + 36u, sz);

    /* Slot 0 (+0xA8): VARYING record (20 B) */
    st_le32(vr + 0u,  G7_3D_VARYING_RECORD_W0);
    st_le32(vr + 4u,  m->counts_32);
    st_le32(vr + 8u,  m->counts_16);
    st_le32(vr + 12u, 0u);
    st_le32(vr + 16u, 0u);

    /* 68-byte HAL200 VDM bind tail pointing to all 8 PPP slots */
    st_le32(bind_tail_out + 0u,  G7_3D_VDM_BIND_TAIL_HEADER);
    st_le32(bind_tail_out + 4u,  grp_compact + 0xa8u); st_le32(bind_tail_out + 8u,  0x700u);
    st_le32(bind_tail_out + 12u, grp_compact + 0x00u); st_le32(bind_tail_out + 16u, 0x500u);
    st_le32(bind_tail_out + 20u, grp_compact + 0x1cu); st_le32(bind_tail_out + 24u, 0x700u);
    st_le32(bind_tail_out + 28u, grp_compact + 0x30u); st_le32(bind_tail_out + 32u, 0x500u);
    st_le32(bind_tail_out + 36u, grp_compact + 0x4cu); st_le32(bind_tail_out + 40u, 0xa00u);
    st_le32(bind_tail_out + 44u, grp_compact + 0x80u); st_le32(bind_tail_out + 48u, 0x300u);
    st_le32(bind_tail_out + 52u, grp_compact + 0x60u); st_le32(bind_tail_out + 56u, 0x200u);
    st_le32(bind_tail_out + 60u, grp_compact + 0x6cu); st_le32(bind_tail_out + 64u, 0x200u);
    return G7_3D_OK;
}

/* ---- Full Multi-Draw Dynamic TA/FS Pass Encoder ------------------------- */

uint32_t g7_render3d_encode_pass(const struct g7_render3d_pass_desc *pass,
                                 const struct g7_render3d_va_map *va_map,
                                 void *vdm_cpu, void *data_cpu,
                                 uint8_t cmd_out[G7_3D_RENDER_CMD_BYTES],
                                 struct g7_render3d_encode_info *info_out)
{
    struct g7_render3d_va_map va;
    struct g7_render3d_tile_geometry geo;
    struct g7_render3d_zls_packet zls_pkt;
    const g7_agx_render3d_hal_t *hal;
    uint8_t pbe_desc[32];
    uint8_t rt_tex_desc[32];
    uint8_t rt_smp_desc[8];
    uint32_t clear_rgba[4];
    uint8_t *vdm = (uint8_t *)vdm_cpu;
    uint8_t *data = (uint8_t *)data_cpu;
    uint8_t *stream;
    uint32_t vdm_pos = 0u;
    uint32_t indexed_cnt = 0u, blend_cnt = 0u, depth_cnt = 0u, stencil_cnt = 0u;
    uint32_t total_bound_tex = 0u;
    uint32_t i;

    if (pass == NULL || vdm == NULL || data == NULL || cmd_out == NULL)
        return G7_3D_ERR_ARGUMENT;

    hal = (pass->hal != NULL) ? pass->hal : &g7_default_g15c_hal;

    if (va_map != NULL)
        va = *va_map;
    else
        g7_render3d_default_va_map(&va);

    if (va.vdm_va < va.compact_base + UINT64_C(0x800000) ||
        va.vdm_size < G7_3D_VDM_SIZE ||
        va.data_size < G7_3D_DATA_SIZE ||
        (va.vdm_va & (G7_3D_PAGE_SIZE - 1u)) != 0u ||
        (va.data_va & (G7_3D_PAGE_SIZE - 1u)) != 0u)
        return G7_3D_ERR_ALIGNMENT;

    if (pass->draw_count > G7_3D_MAX_DRAWS_PER_PASS)
        return G7_3D_ERR_OVERFLOW;
    if (pass->draw_count > 0u && pass->draws == NULL)
        return G7_3D_ERR_ARGUMENT;
    if (pass->no_vertex_clustering > 1u)
        return G7_3D_ERR_ARGUMENT;

    if (!g7_render3d_compute_tile_geometry(pass->width, pass->height,
                                           pass->tile_width_px ? pass->tile_width_px : 32u,
                                           pass->tile_height_px ? pass->tile_height_px : 32u,
                                           pass->samples ? pass->samples : 1u,
                                           pass->tile_sample_size_B ? pass->tile_sample_size_B : 8u,
                                           &geo))
        return G7_3D_ERR_DIMENSIONS;

    if (pass->color_fmt != G7_3D_RT_FMT_NONE) {
        struct g7_render3d_tex_desc_params rt_tp;
        G7_3D_SAMPLER_STATE rt_smp;
        if (!g7_render3d_pack_pbe_gen9(pass->width, pass->height,
                                       pass->color_stride_B, pass->color_fmt,
                                       pass->color_va, pbe_desc))
            return G7_3D_ERR_PITCH;
        /* Pack matching Gen9 linear Texture descriptor at +0x80 and HAL200 point-clamp
         * Sampler descriptor at +0xA0 for BG_LOAD tile reload (pointer pair at +0xB0/+0xB8). */
        memset(&rt_tp, 0, sizeof(rt_tp));
        rt_tp.gpu_va          = pass->color_va;
        rt_tp.kind            = G7_3D_TEX_KIND_2D;
        rt_tp.fmt             = (pass->color_fmt == G7_3D_RT_FMT_XRGB8)
                                    ? G7_3D_TEX_FMT_XRGB8
                                    : G7_3D_TEX_FMT_BGRA8;
        rt_tp.width           = pass->width;
        rt_tp.height          = pass->height;
        rt_tp.depth_or_faces  = 1u;
        rt_tp.mip_levels      = 1u;
        rt_tp.linear_stride_B = pass->color_stride_B;
        rt_tp.linear          = 1u;
        rt_tp.srgb            = 0u;
        rt_tp.is_rgba_order   = (pass->color_fmt == G7_3D_RT_FMT_RGBA8) ? 1u : 0u;
        if (!g7_render3d_pack_texture_gen9(&rt_tp, rt_tex_desc))
            return G7_3D_ERR_ENCODE;
        memset(&rt_smp, 0, sizeof(rt_smp));
        rt_smp.addr_u     = G7_3D_ADDR_CLAMP;
        rt_smp.addr_v     = G7_3D_ADDR_CLAMP;
        rt_smp.addr_w     = G7_3D_ADDR_CLAMP;
        rt_smp.min_filter = G7_3D_FILTER_POINT;
        rt_smp.mag_filter = G7_3D_FILTER_POINT;
        rt_smp.mip_filter = G7_3D_MIP_NONE;
        rt_smp.max_aniso  = 1u;
        if (!g7_render3d_pack_sampler_hal200(&rt_smp, 1u, rt_smp_desc))
            return G7_3D_ERR_ENCODE;
    } else {
        memset(pbe_desc, 0, sizeof(pbe_desc));
        memset(rt_tex_desc, 0, sizeof(rt_tex_desc));
        memset(rt_smp_desc, 0, sizeof(rt_smp_desc));
    }

    if (!g7_render3d_pack_zls(pass->width, pass->height, &pass->zls, &zls_pkt))
        return G7_3D_ERR_STATE_INVALID;
    if (zls_pkt.isp_zls_pixels != 0u && hal->zls_pixel_bits == 16u)
        zls_pkt.isp_zls_pixels = (pass->width - 1u) | ((pass->height - 1u) << 16);

    if (pass->bg_ioto_va < va.usc_helper_va ||
        pass->bg_ioto_va >= va.usc_helper_va + (UINT64_C(1) << 32) ||
        (pass->bg_ioto_va & 63u) != 0u ||
        pass->eot_ioto_va < va.usc_helper_va ||
        pass->eot_ioto_va >= va.usc_helper_va + (UINT64_C(1) << 32) ||
        (pass->eot_ioto_va & 63u) != 0u ||
        pass->bg_rsrc_spec == 0u)
        return G7_3D_ERR_UNPINNED_SHADER;

    /* Pre-validate every draw BEFORE mutating VDM or DATA memory */
    for (i = 0u; i < pass->draw_count; ++i) {
        const struct g7_render3d_draw_desc *d = &pass->draws[i];
        uint32_t elem_cnt = 0u;
        uint8_t agx_prim = 0u;

        if (!shader_meta_valid(&d->shader))
            return G7_3D_ERR_UNPINNED_SHADER;
        if (d->vs_ioto_va < va.usc_helper_va ||
            d->vs_ioto_va >= va.usc_helper_va + (UINT64_C(1) << 32) ||
            (d->vs_ioto_va & 63u) != 0u ||
            d->fs_ioto_va < va.usc_helper_va ||
            d->fs_ioto_va >= va.usc_helper_va + (UINT64_C(1) << 32) ||
            (d->fs_ioto_va & 63u) != 0u)
            return G7_3D_ERR_UNPINNED_SHADER;
        if (!prim_type_to_agx(d->prim_type, &agx_prim) ||
            !g7_3d_prim_vertex_count(d->prim_type, d->prim_count, &elem_cnt))
            return G7_3D_ERR_DRAW_INVALID;
        if (d->vb_va == 0u || d->vb_bytes == 0u ||
            d->vertex_stride < 4u || d->vertex_stride > G7_3D_MAX_VERTEX_STRIDE ||
            (d->vertex_stride & 3u) != 0u ||
            d->num_vertices == 0u || d->num_vertices > G7_3D_MAX_VERTICES_PER_DRAW ||
            d->instance_count == 0u)
            return G7_3D_ERR_DRAW_INVALID;
        if ((uint64_t)d->num_vertices * (uint64_t)d->vertex_stride > (uint64_t)d->vb_bytes)
            return G7_3D_ERR_BOUNDS;
        if (d->indexed) {
            uint64_t idx_elem_B = d->ib_fmt_u32 ? 4u : 2u;
            uint64_t start_B = (uint64_t)d->start_index * idx_elem_B;
            uint64_t count_B = (uint64_t)elem_cnt * idx_elem_B;
            if (d->ib_va == 0u || (d->ib_va & (idx_elem_B - 1u)) != 0u ||
                d->ib_va >= (UINT64_C(1) << 48) ||
                start_B >= (uint64_t)d->ib_bytes ||
                count_B > (uint64_t)d->ib_bytes - start_B)
                return G7_3D_ERR_BOUNDS;
        } else {
            if ((uint64_t)d->start_index + (uint64_t)elem_cnt > (uint64_t)d->num_vertices)
                return G7_3D_ERR_BOUNDS;
        }
        if ((d->state.depth_enable || d->state.depth_write) && pass->zls.depth_va == 0u)
            return G7_3D_ERR_STATE_INVALID;
        if (d->state.stencil_enable && pass->zls.stencil_va == 0u)
            return G7_3D_ERR_STATE_INVALID;
        if (g7_3d_validate_set_state(&d->state) != G7_3D_OK)
            return G7_3D_ERR_STATE_INVALID;
    }

    /* Populate pass-level clear color (+0x00), PBE (+0x40), BG_LOAD RT Texture (+0x80),
     * BG_LOAD RT Sampler (+0xA0), BG_LOAD pointer pair (+0xB0/+0xB8), and pass metadata (+0xC0). */
    g7_3d_argb8888_to_rgba_f32_bits(pass->clear_color_argb, clear_rgba);
    for (i = 0u; i < 4u; ++i)
        st_le32(data + G7_3D_DATA_CLEAR_COLOR_OFF + 4u * i, clear_rgba[i]);
    memcpy(data + G7_3D_DATA_PBE_OFF, pbe_desc, sizeof(pbe_desc));
    memcpy(data + G7_3D_DATA_RT_TEX_OFF, rt_tex_desc, sizeof(rt_tex_desc));
    memcpy(data + G7_3D_DATA_RT_SMP_OFF, rt_smp_desc, sizeof(rt_smp_desc));
    st_le64(data + G7_3D_DATA_BG_LOAD_PTRS_OFF + 0u, va.data_va + G7_3D_DATA_RT_TEX_OFF);
    st_le64(data + G7_3D_DATA_BG_LOAD_PTRS_OFF + 8u, va.data_va + G7_3D_DATA_RT_SMP_OFF);
    st_le32(data + G7_3D_DATA_PASS_UNIF_OFF + 0u,  pass->width);
    st_le32(data + G7_3D_DATA_PASS_UNIF_OFF + 4u,  pass->height);
    st_le32(data + G7_3D_DATA_PASS_UNIF_OFF + 8u,  pass->color_stride_B);
    st_le32(data + G7_3D_DATA_PASS_UNIF_OFF + 12u, pass->clear_color_enable);
    st_le64(data + G7_3D_DATA_PASS_UNIF_OFF + 16u, pass->color_va);
    st_le64(data + G7_3D_DATA_PASS_UNIF_OFF + 24u, zls_pkt.depth_base);
    st_le64(data + G7_3D_DATA_PASS_UNIF_OFF + 32u, zls_pkt.stencil_base);
    st_le32(data + G7_3D_DATA_PASS_UNIF_OFF + 40u, pass->rt_load_enable);
    st_le32(data + G7_3D_DATA_PASS_UNIF_OFF + 44u, pass->rt_flags);

    /* Init PPP record (12 B) at VDM offset 0 */
    st_le32(vdm + G7_3D_VDM_INIT_PPP_OFF + 0u, G7_3D_PPP_W_CLAMP_CULL2_GEN6);
    st_le32(vdm + G7_3D_VDM_INIT_PPP_OFF + 4u, G7_3D_PPP_W_CLAMP_DEFAULT);
    st_le32(vdm + G7_3D_VDM_INIT_PPP_OFF + 8u, G7_3D_PPP_CULL2_DEFAULT);

    if (pass->draw_count == 0u) {
        uint8_t *sc0 = vdm + G7_3D_VDM_SCISSOR_BASE_OFF;
        uint8_t *db0 = vdm + G7_3D_VDM_DBIAS_BASE_OFF;
        st_le16(sc0 + 0u, (uint16_t)pass->width);
        st_le16(sc0 + 2u, 0u);
        st_le16(sc0 + 4u, (uint16_t)pass->height);
        st_le16(sc0 + 6u, 0u);
        st_le32(sc0 + 8u,  G7_3D_F32_ZERO);
        st_le32(sc0 + 12u, G7_3D_F32_ONE);
        memset(db0, 0, 12u);
    }

    /* Emit VDM control stream */
    stream = vdm + G7_3D_VDM_STREAM_OFF;
    st_le32(stream + vdm_pos, hal->vdm_barrier_word);
    vdm_pos += 4u;

    {
        const uint32_t init_ppp_compact =
            (uint32_t)((va.vdm_va - va.compact_base) + G7_3D_VDM_INIT_PPP_OFF);
        st_le32(stream + vdm_pos + 0u, 3u << 8);
        st_le32(stream + vdm_pos + 4u, init_ppp_compact);
        vdm_pos += 8u;
    }

    for (i = 0u; i < pass->draw_count; ++i) {
        const struct g7_render3d_draw_desc *d = &pass->draws[i];
        uint8_t bind_tail[68];
        uint32_t selector_compact = 0u;
        uint32_t draw_tex_cnt = 0u;
        uint32_t elem_cnt = 0u;
        uint8_t agx_prim = 0u;
        uint32_t needed;
        uint32_t err;
        uint32_t vdm_state[7];
        uint32_t w;

        err = encode_draw_data_slot(pass, d, i, &va, hal, data, &draw_tex_cnt);
        if (err != G7_3D_OK)
            return err;
        total_bound_tex += draw_tex_cnt;

        err = encode_draw_ppp_state(pass, d, i, &va, vdm, bind_tail, &selector_compact);
        if (err != G7_3D_OK)
            return err;

        (void)prim_type_to_agx(d->prim_type, &agx_prim);
        (void)g7_3d_prim_vertex_count(d->prim_type, d->prim_count, &elem_cnt);

        /* Worst case: 4B barrier + 28B state + 68B bind_tail + 4B selector +
         * 36B indexed draw (8B restart + 28B index list) + 4B terminate */
        needed = (i > 0u ? 4u : 0u) + 28u + 68u + 4u + (d->indexed ? 36u : 16u) + 4u;
        if (vdm_pos + needed > G7_3D_VDM_STREAM_CAP)
            return G7_3D_ERR_OVERFLOW;

        if (i > 0u) {
            st_le32(stream + vdm_pos, hal->vdm_barrier_word);
            vdm_pos += 4u;
        }

        /* 7-word VDM State Update with live per-draw VS IOTO 48-bit pipeline pair */
        for (w = 0u; w < 7u; ++w)
            vdm_state[w] = d->shader.vdm_state_words[w];
        vdm_state[2] = (vdm_state[2] & UINT32_C(0x003fffff)) |
                       (uint32_t)((d->vs_ioto_va >> 38) << 22);
        vdm_state[3] = (uint32_t)((d->vs_ioto_va >> 6) & UINT32_C(0xffffffff));
        for (w = 0u; w < 7u; ++w)
            st_le32(stream + vdm_pos + 4u * w, vdm_state[w]);
        vdm_pos += 28u;

        memcpy(stream + vdm_pos, bind_tail, sizeof(bind_tail));
        vdm_pos += 68u;

        st_le32(stream + vdm_pos, selector_compact);
        vdm_pos += 4u;

        if (!d->indexed) {
            st_le32(stream + vdm_pos + 0u,
                    (G7_3D_VDM_DIRECT_DRAW_OPCODE << 16) | ((uint32_t)agx_prim << 8));
            st_le32(stream + vdm_pos + 4u,  elem_cnt);
            st_le32(stream + vdm_pos + 8u,  d->instance_count);
            st_le32(stream + vdm_pos + 12u, d->start_index);
            vdm_pos += 16u;
        } else {
            const uint32_t idx_size_enum = d->ib_fmt_u32 ? 2u : 1u; /* U32=2, U16=1 */
            const uint64_t idx_elem_B = d->ib_fmt_u32 ? 4u : 2u;
            const uint64_t ib_reloc = d->ib_va + (uint64_t)d->start_index * idx_elem_B;
            const uint64_t rem_B = (uint64_t)d->ib_bytes - (uint64_t)d->start_index * idx_elem_B;
            const uint64_t dwords = (rem_B + (ib_reloc & 3u) + 3u) >> 2;
            const uint32_t size_word = (uint32_t)(dwords - 1u);
            const uint32_t restart_idx = d->ib_fmt_u32 ? UINT32_C(0xffffffff) : UINT32_C(0xffff);
            const uint32_t idx_hdr =
                G7_3D_VDM_INDEXED_DRAW_FIXED |
                (uint32_t)((ib_reloc >> 32) & UINT64_C(0xff)) |
                ((uint32_t)agx_prim << 8) |
                (idx_size_enum << 17);

            /* Mandatory HAL200 restart State Update before every direct indexed draw */
            st_le32(stream + vdm_pos + 0u, G7_3D_VDM_RESTART_HEADER);
            st_le32(stream + vdm_pos + 4u, restart_idx);
            vdm_pos += 8u;

            /* 7-word HAL200 direct indexed Index List */
            st_le32(stream + vdm_pos + 0u,  idx_hdr);
            st_le32(stream + vdm_pos + 4u,  (uint32_t)ib_reloc);
            st_le32(stream + vdm_pos + 8u,  elem_cnt);
            st_le32(stream + vdm_pos + 12u, d->instance_count);
            st_le32(stream + vdm_pos + 16u, (uint32_t)d->base_vertex);
            st_le32(stream + vdm_pos + 20u, size_word);
            st_le32(stream + vdm_pos + 24u, (uint32_t)((ib_reloc >> 40) & UINT64_C(0xff)));
            vdm_pos += 28u;
            indexed_cnt++;
        }

        if (d->state.blend_enable)   blend_cnt++;
        if (d->state.depth_enable)   depth_cnt++;
        if (d->state.stencil_enable) stencil_cnt++;
    }

    st_le32(stream + vdm_pos, G7_3D_VDM_STREAM_TERMINATE);
    vdm_pos += 4u;

    /* Assemble 320-byte drm_asahi_cmd_render / agxw_g17_uapi_cmd_render packet */
    memset(cmd_out, 0, G7_3D_RENDER_CMD_BYTES);
    {
        const uint32_t bg_rsrc_lo  = (uint32_t)pass->bg_rsrc_spec;
        const uint32_t bg_rsrc_hi  = (uint32_t)(pass->bg_rsrc_spec >> 32);
        const uint32_t eot_rsrc_lo = (uint32_t)pass->eot_rsrc_spec;
        const uint32_t eot_rsrc_hi = (uint32_t)(pass->eot_rsrc_spec >> 32);
        const uint32_t bg_usc  = (uint32_t)(pass->bg_ioto_va - va.usc_helper_va) | 4u;
        const uint32_t eot_usc = (uint32_t)(pass->eot_ioto_va - va.usc_helper_va) | 4u;
        uint32_t flags = (1u << 1); /* PROCESS_EMPTY_TILES */
        if (bg_rsrc_hi != 0u || eot_rsrc_hi != 0u)
            flags |= (1u << 4); /* RSRC_SPEC_HI */
        if (pass->no_vertex_clustering)
            flags |= (1u << 2); /* NO_VERTEX_CLUSTERING */

        st_le32(cmd_out + 0u,   flags);
        st_le32(cmd_out + 4u,   zls_pkt.isp_zls_pixels);
        st_le64(cmd_out + 8u,   va.vdm_va + G7_3D_VDM_STREAM_OFF);
        st_le64(cmd_out + 48u,  va.vdm_va + G7_3D_VDM_SCISSOR_BASE_OFF);
        st_le64(cmd_out + 56u,  va.vdm_va + G7_3D_VDM_DBIAS_BASE_OFF);
        st_le64(cmd_out + 64u,  va.vdm_va + G7_3D_VDM_OCLQRY_OFF);
        st_le64(cmd_out + 72u,  zls_pkt.depth_base);
        st_le32(cmd_out + 88u,  zls_pkt.depth_stride);
        st_le64(cmd_out + 96u,  zls_pkt.stencil_base);
        st_le32(cmd_out + 112u, zls_pkt.stencil_stride);
        st_le64(cmd_out + 120u, zls_pkt.zls_ctrl);
        st_le64(cmd_out + 128u, G7_3D_PPP_MULTISAMPLECTL_1X);
        /* sampler_heap (+136) = 0, sampler_count (+154) = 0 on G15C (uniform resource pairs) */
        st_le32(cmd_out + 144u, G7_3D_CR_PPP_CTRL_DEFAULT);
        st_le16(cmd_out + 148u, (uint16_t)geo.width);
        st_le16(cmd_out + 150u, (uint16_t)geo.height);
        st_le16(cmd_out + 152u, 1u); /* layers = 1 */
        st_le16(cmd_out + 154u, 0u); /* sampler_count = 0 */
        cmd_out[156] = (uint8_t)geo.utile_w;
        cmd_out[157] = (uint8_t)geo.utile_h;
        cmd_out[158] = (uint8_t)geo.samples;
        cmd_out[159] = (uint8_t)geo.sample_size_B;
        st_le32(cmd_out + 160u, geo.merge_upper_x_bits);
        st_le32(cmd_out + 164u, geo.merge_upper_y_bits);
        st_le32(cmd_out + 168u, bg_usc);  st_le32(cmd_out + 172u, bg_rsrc_lo);
        st_le32(cmd_out + 176u, eot_usc); st_le32(cmd_out + 180u, eot_rsrc_lo);
        st_le32(cmd_out + 184u, bg_usc);  st_le32(cmd_out + 188u, bg_rsrc_lo);
        st_le32(cmd_out + 192u, eot_usc); st_le32(cmd_out + 196u, eot_rsrc_lo);
        st_le32(cmd_out + 200u, zls_pkt.isp_bgobjdepth);
        st_le32(cmd_out + 204u, zls_pkt.isp_bgobjvals);
        st_le32(cmd_out + 240u, eot_rsrc_hi);
        st_le32(cmd_out + 244u, 0u); /* partial EOT hi must be 0 per G15S gate */
        st_le32(cmd_out + 248u, bg_rsrc_hi);
        st_le32(cmd_out + 252u, bg_rsrc_hi);
    }

    if (info_out != NULL) {
        info_out->vdm_bytes       = vdm_pos;
        info_out->draw_count      = pass->draw_count;
        info_out->indexed_draws   = indexed_cnt;
        info_out->blend_draws     = blend_cnt;
        info_out->depth_draws     = depth_cnt;
        info_out->stencil_draws   = stencil_cnt;
        info_out->bound_tex_slots = total_bound_tex;
        info_out->geo             = geo;
        info_out->zls             = zls_pkt;
    }

    return G7_3D_OK;
}
