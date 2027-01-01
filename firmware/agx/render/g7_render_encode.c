/* SPDX-License-Identifier: MIT */
/*
 * Freestanding ARM64 G15C (J516c / T6031 / HAL200) native VDM, PPP, Gen9 PBE,
 * and drm_asahi_cmd_render / agxw_g17_uapi_cmd_render encoder for Glass7.
 *
 * Strictly zero floating-point types/instructions, zero _fltused, zero CRT
 * allocation, zero large stack frames.
 */

#include "g7_render.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

_Static_assert((G7R_VDM_VA & (G7R_PAGE_SIZE - 1u)) == 0u, "VDM VA aligned");
_Static_assert(G7R_VDM_VA >= G7R_COMPACT_BASE + UINT64_C(0x800000) &&
               G7R_VDM_VA + G7R_VDM_SIZE <= G7R_COMPACT_BASE + UINT64_C(0x2000000),
               "VDM arena must stay in Mesa compact +8MiB..+32MiB aperture");
_Static_assert(G7R_VDM_BIND_BASE_OFF + G7R_MAX_DRAWS * G7R_VDM_BIND_STRIDE <=
               G7R_VDM_SELECTOR_BASE_OFF, "bind states fit before selectors");
_Static_assert(G7R_VDM_SELECTOR_BASE_OFF + G7R_MAX_DRAWS * 8u <=
               G7R_VDM_SCISSOR_BASE_OFF, "selectors fit before scissors");
_Static_assert(G7R_VDM_SCISSOR_BASE_OFF + G7R_MAX_DRAWS * 16u <=
               G7R_VDM_DBIAS_BASE_OFF, "scissors fit before depth bias");
_Static_assert(G7R_VDM_DBIAS_BASE_OFF + G7R_MAX_DRAWS * 12u <=
               G7R_VDM_OCLQRY_OFF, "depth bias fits before OQ scratch");
_Static_assert(G7R_VDM_STREAM_OFF + G7R_VDM_STREAM_CAP == G7R_VDM_SIZE,
               "VDM stream reaches end of 16 KiB arena");
_Static_assert(G7R_VERTEX_BUF_OFF + G7R_VERTEX_BUF_SIZE == G7R_DATA_SIZE,
               "vertex buffer reaches end of 64 KiB data arena");
_Static_assert((G7R_COLOR_VA & 0xfu) == 0u && G7R_COLOR_VA < (UINT64_C(1) << 44),
               "linear Gen9 PBE color VA must be 16-B aligned and < 44 bits");
_Static_assert((uint64_t)G7R_MAX_WIDTH * (uint64_t)G7R_MAX_HEIGHT * 4u <= G7R_COLOR_SIZE,
               "max linear RT0 must fit inside 4 MiB color buffer");
_Static_assert((G7R_VIT_OFF & 63u) == 0u, "VIT must be 64-B aligned");
_Static_assert((G7R_PBE_OFF & 31u) == 0u, "PBE descriptor must be 32-B aligned");
_Static_assert((G7R_USC_VS_IOTO_OFF & 63u) == 0u &&
               (G7R_USC_FS_IOTO_OFF & 63u) == 0u &&
               (G7R_USC_BG_IOTO_OFF & 63u) == 0u &&
               (G7R_USC_EOT_IOTO_OFF & 63u) == 0u,
               "all Ioto stage programs must be 64-B aligned");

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

static uint32_t msb_u32(uint32_t v)
{
    uint32_t bit = 0u;
    while (v > 1u) {
        v >>= 1;
        bit++;
    }
    return bit;
}

uint32_t g7r_u32_half_to_f32_bits(uint32_t twice_val)
{
    uint32_t k;
    uint32_t exp;
    uint32_t frac;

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

static uint32_t msb_u64(uint64_t v)
{
    uint32_t bit = 0u;
    while (v > 1u) {
        v >>= 1;
        bit++;
    }
    return bit;
}

/* Exact round-to-nearest-even IEEE-754 binary32 for (-1)^neg * (num / den),
 * strictly integer-only (zero FP instructions, zero _fltused).
 * Requires num <= 0x7fffffff and 1 <= den <= 0x7fffffff. */
static uint32_t ratio_to_f32_bits(uint64_t num, uint64_t den, uint32_t negative)
{
    int32_t exp_unbiased;
    uint64_t a;
    uint64_t b;
    uint64_t scaled;
    uint64_t q;
    uint64_t r;
    uint64_t two_r;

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

int g7r_f32_bits_is_finite(uint32_t bits)
{
    return (bits & UINT32_C(0x7fffffff)) < UINT32_C(0x7f800000);
}

uint32_t g7r_u8_unorm_to_f32_bits(uint8_t value)
{
    if (value == 0u)
        return UINT32_C(0x00000000);
    if (value == 255u)
        return UINT32_C(0x3f800000);
    return ratio_to_f32_bits((uint64_t)value, UINT64_C(255), 0u);
}

uint32_t g7r_px_to_ndc_f32_bits(int32_t coord_px, uint32_t dim_px)
{
    int64_t diff;
    uint32_t negative;
    uint64_t mag;

    if (dim_px == 0u || dim_px > 16384u)
        return 0u;
    diff = (int64_t)coord_px * 2 - (int64_t)dim_px;
    if (diff == 0)
        return UINT32_C(0x00000000);
    negative = (diff < 0) ? 1u : 0u;
    mag = negative ? (uint64_t)(-diff) : (uint64_t)diff;
    if (mag > UINT64_C(0x7fffffff))
        return 0u;
    return ratio_to_f32_bits(mag, (uint64_t)dim_px, negative);
}

uint32_t g7r_fixed16_to_ndc_f32_bits(int32_t coord_16, uint32_t dim_px)
{
    uint64_t dim_16;
    int64_t diff;
    uint32_t negative;
    uint64_t mag;

    if (dim_px == 0u || dim_px > 16384u)
        return 0u;
    dim_16 = (uint64_t)dim_px * UINT64_C(16);
    diff = (int64_t)coord_16 * 2 - (int64_t)dim_16;
    if (diff == 0)
        return UINT32_C(0x00000000);
    negative = (diff < 0) ? 1u : 0u;
    mag = negative ? (uint64_t)(-diff) : (uint64_t)diff;
    if (mag > UINT64_C(0x7fffffff))
        return 0u;
    return ratio_to_f32_bits(mag, dim_16, negative);
}

void g7r_argb8888_to_rgba_f32_bits(uint32_t argb, uint32_t out_rgba_bits[4])
{
    if (out_rgba_bits == NULL)
        return;
    out_rgba_bits[0] = g7r_u8_unorm_to_f32_bits((uint8_t)((argb >> 16) & 0xffu));
    out_rgba_bits[1] = g7r_u8_unorm_to_f32_bits((uint8_t)((argb >> 8) & 0xffu));
    out_rgba_bits[2] = g7r_u8_unorm_to_f32_bits((uint8_t)(argb & 0xffu));
    out_rgba_bits[3] = g7r_u8_unorm_to_f32_bits((uint8_t)((argb >> 24) & 0xffu));
}

uint32_t g7r_isp_merge_upper_bits(uint32_t dim)
{
    const uint64_t mant_num = UINT64_C(0xddb3d9); /* 1.732051f exact significand */
    uint32_t shift;
    uint64_t num;
    uint64_t q;
    uint64_t r;
    uint64_t two_r;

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

static int meta_valid(const struct g7_render_program_meta *m)
{
    if (m == NULL)
        return 0;
    if (m->magic != G7R_BUNDLE_MAGIC || m->version != G7R_BUNDLE_VERSION)
        return 0;
    if (m->uvs_size < 4u || m->uvs_size > 139u || m->uvs_user_size > 125u)
        return 0;
    if (((m->counts_32 | m->counts_16) & UINT32_C(0xff000000)) != 0u)
        return 0;
    if (m->vit_bytes > G7R_VIT_MAX_BYTES || m->rodata_bytes > G7R_RODATA_MAX_BYTES)
        return 0;
    if (m->fs_cf_bindings != 0u && m->vit_bytes < 4u)
        return 0;
    if (m->vs_ioto_bytes == 0u || m->vs_ioto_bytes > G7R_USC_IOTO_SLOT_CAP ||
        m->fs_ioto_bytes == 0u || m->fs_ioto_bytes > G7R_USC_IOTO_SLOT_CAP ||
        m->bg_ioto_bytes == 0u || m->bg_ioto_bytes > G7R_USC_IOTO_SLOT_CAP ||
        m->eot_ioto_bytes == 0u || m->eot_ioto_bytes > G7R_USC_IOTO_SLOT_CAP)
        return 0;
    if (m->tile_sample_size_B != 8u || m->tile_width_px != 32u ||
        m->tile_height_px != 32u || m->samples != 1u)
        return 0;
    if (m->eot_rsrc_spec != 0u || m->bg_rsrc_spec == 0u)
        return 0;
    if (m->vdm_state_words[0] != G7R_VDM_STATE_UPDATE_HEADER)
        return 0;
    if (m->fs_depth_layout > 3u)
        return 0;
    return 1;
}

int g7_render_validate_bundle(const struct g7_render_program_bundle *bundle)
{
    if (bundle == NULL || !meta_valid(&bundle->meta))
        return G7R_ENCODE_ERR_BUNDLE;
    if (bundle->usc_helper_page == NULL || bundle->usc_code_image == NULL)
        return G7R_ENCODE_ERR_BUNDLE;
    if (bundle->meta.vit_bytes != 0u && bundle->vit == NULL)
        return G7R_ENCODE_ERR_BUNDLE;
    if (bundle->meta.rodata_bytes != 0u && bundle->rodata == NULL)
        return G7R_ENCODE_ERR_BUNDLE;
    return G7R_ENCODE_OK;
}

int g7_render_install_program(const struct g7_render_program_bundle *bundle,
                              void *vdm_cpu, void *data_cpu,
                              void *usc_helper_cpu, void *usc_code_cpu)
{
    uint8_t *vdm = (uint8_t *)vdm_cpu;
    uint8_t *data = (uint8_t *)data_cpu;

    if (vdm == NULL || data == NULL || usc_helper_cpu == NULL || usc_code_cpu == NULL)
        return G7R_ENCODE_ERR_ARGUMENT;
    if (g7_render_validate_bundle(bundle) != G7R_ENCODE_OK)
        return G7R_ENCODE_ERR_BUNDLE;

    memset(vdm, 0, (size_t)G7R_VDM_SIZE);
    memset(data, 0, (size_t)G7R_DATA_SIZE);

    st_le32(vdm + G7R_VDM_INIT_PPP_OFF + 0u, G7R_PPP_W_CLAMP_CULL2_GEN6);
    st_le32(vdm + G7R_VDM_INIT_PPP_OFF + 4u, G7R_PPP_W_CLAMP_DEFAULT);
    st_le32(vdm + G7R_VDM_INIT_PPP_OFF + 8u, G7R_PPP_CULL2_DEFAULT);

    st_le64(data + G7R_VS_UNIFORM_OFF, G7R_DATA_VA + G7R_VERTEX_BUF_OFF);

    if (bundle->meta.vit_bytes != 0u)
        memcpy(data + G7R_VIT_OFF, bundle->vit, (size_t)bundle->meta.vit_bytes);
    if (bundle->meta.rodata_bytes != 0u)
        memcpy(data + G7R_RODATA_OFF, bundle->rodata, (size_t)bundle->meta.rodata_bytes);

    memcpy(usc_helper_cpu, bundle->usc_helper_page, (size_t)G7R_USC_HELPER_SIZE);
    memcpy(usc_code_cpu, bundle->usc_code_image, (size_t)G7R_USC_CODE_SIZE);
    return G7R_ENCODE_OK;
}

static int pack_gen9_linear_pbe(uint16_t width, uint16_t height, uint32_t stride_B,
                                uint32_t pixel_format, uint64_t buffer_va,
                                uint8_t out[32])
{
    uint8_t swz_r, swz_g, swz_b, swz_a;
    uint64_t w0;
    uint64_t w1;

    if (width == 0u || height == 0u || stride_B < 16u || (stride_B & 15u) != 0u ||
        stride_B - 16u >= (UINT32_C(1) << 21) ||
        buffer_va == 0u || (buffer_va & 15u) != 0u || (buffer_va >> 44) != 0u)
        return 0;

    if (pixel_format == G7R_FMT_BGRA8_UNORM) {
        swz_r = 2u; swz_g = 1u; swz_b = 0u; swz_a = 3u;
    } else if (pixel_format == G7R_FMT_RGBA8_UNORM) {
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

    w1 = buffer_va >> 4;
    w1 |= (uint64_t)(stride_B - 16u) << 40; /* Gen9 linear stride bits 44..60 */

    st_le64(out + 0u, w0);
    st_le64(out + 8u, w1);
    return 1;
}

static int primitive_to_object_type(uint32_t prim, uint32_t *obj_type_out)
{
    switch (prim) {
    case G7R_PRIM_TRIANGLES:
    case G7R_PRIM_TRIANGLE_STRIP:
    case G7R_PRIM_TRIANGLE_FAN:
        *obj_type_out = 0u;
        return 1;
    case G7R_PRIM_LINES:
    case G7R_PRIM_LINE_STRIP:
        *obj_type_out = 1u;
        return 1;
    case G7R_PRIM_POINTS:
        *obj_type_out = 2u;
        return 1;
    default:
        return 0;
    }
}

static void encode_draw_state(const struct g7_render_program_meta *meta,
                              const struct g7_render_frame *frame,
                              const struct g7_render_draw *draw,
                              uint32_t draw_index,
                              uint32_t object_type,
                              uint8_t *vdm_cpu,
                              uint8_t bind_tail_out[68],
                              uint32_t *selector_compact_out)
{
    const uint32_t bind_off = G7R_VDM_BIND_BASE_OFF + draw_index * G7R_VDM_BIND_STRIDE;
    const uint32_t sel_off  = G7R_VDM_SELECTOR_BASE_OFF + draw_index * 8u;
    const uint32_t sc_off   = G7R_VDM_SCISSOR_BASE_OFF + draw_index * 16u;
    const uint32_t db_off   = G7R_VDM_DBIAS_BASE_OFF + draw_index * 12u;
    const uint32_t compact_base = (uint32_t)(G7R_VDM_VA - G7R_COMPACT_BASE);
    const uint32_t grp_compact = compact_base + bind_off;

    uint8_t *bg = vdm_cpu + bind_off;
    uint8_t *vp = bg + 0x80u;
    uint8_t *vr = bg + 0xa8u;
    uint8_t *sel = vdm_cpu + sel_off;
    uint8_t *sc = vdm_cpu + sc_off;
    uint8_t *db = vdm_cpu + db_off;

    const uint16_t vp_x = draw->viewport_w ? draw->viewport_x : 0u;
    const uint16_t vp_y = draw->viewport_w ? draw->viewport_y : 0u;
    const uint16_t vp_w = draw->viewport_w ? draw->viewport_w : frame->width;
    const uint16_t vp_h = draw->viewport_w ? draw->viewport_h : frame->height;

    uint16_t sc_min_x = draw->scissor_enable ? draw->scissor_min_x : vp_x;
    uint16_t sc_min_y = draw->scissor_enable ? draw->scissor_min_y : vp_y;
    uint16_t sc_max_x = draw->scissor_enable ? draw->scissor_max_x : (uint16_t)(vp_x + vp_w);
    uint16_t sc_max_y = draw->scissor_enable ? draw->scissor_max_y : (uint16_t)(vp_y + vp_h);
    if (sc_min_x < vp_x) sc_min_x = vp_x;
    if (sc_min_y < vp_y) sc_min_y = vp_y;
    if (sc_max_x > (uint16_t)(vp_x + vp_w)) sc_max_x = (uint16_t)(vp_x + vp_w);
    if (sc_max_y > (uint16_t)(vp_y + vp_h)) sc_max_y = (uint16_t)(vp_y + vp_h);
    if (sc_max_x < sc_min_x) sc_max_x = sc_min_x;
    if (sc_max_y < sc_min_y) sc_max_y = sc_min_y;

    st_le16(sc + 0u, sc_max_x);
    st_le16(sc + 2u, sc_min_x);
    st_le16(sc + 4u, sc_max_y);
    st_le16(sc + 6u, sc_min_y);
    st_le32(sc + 8u, UINT32_C(0x00000000));
    st_le32(sc + 12u, UINT32_C(0x3f800000));

    st_le32(db + 0u, 0u);
    st_le32(db + 4u, 0u);
    st_le32(db + 8u, 0u);

    st_le32(sel + 0u, G7R_DRAW_STATE_SELECTOR_WORD0);
    st_le16(sel + 4u, (uint16_t)draw_index);
    st_le16(sel + 6u, (uint16_t)draw_index);
    *selector_compact_out = compact_base + sel_off;

    memset(bg, 0, 0x80u + 40u + 20u);

    const uint64_t vit_va = meta->fs_cf_bindings ? (G7R_DATA_VA + G7R_VIT_OFF) : 0u;
    const uint64_t fs_ioto_va = G7R_USC_CODE_VA + G7R_USC_FS_IOTO_OFF;
    const uint32_t fs_prog_hi = (uint32_t)((fs_ioto_va >> 38) << 22);
    const uint32_t fs_prog_lo = (uint32_t)((fs_ioto_va >> 6) & UINT32_C(0xffffffff));

    st_le32(bg + 0x00u, G7R_PPP_FS_HEADER);
    st_le32(bg + 0x04u, (meta->fs_cf_bindings << 16) | (uint32_t)(vit_va >> 32));
    st_le32(bg + 0x08u, (uint32_t)vit_va);
    st_le32(bg + 0x0cu, 0u);
    st_le32(bg + 0x10u, fs_prog_hi);
    st_le32(bg + 0x14u, fs_prog_lo);
    st_le32(bg + 0x18u, 0u);

    const uint32_t prim_tri_merge_disable = (object_type != 0u) ? (UINT32_C(1) << 26) : 0u;
    const uint32_t primary_fc =
        UINT32_C(0x00040200) |
        (draw->scissor_enable ? UINT32_C(0x00010000) : 0u) |
        prim_tri_merge_disable;
    const uint32_t secondary_fc =
        UINT32_C(0x00000200) |
        (meta->fs_fragment_control & UINT32_C(0xe2600000)) |
        ((meta->fs_disable_tri_merging || prim_tri_merge_disable) ? (UINT32_C(1) << 26) : 0u);

    const uint32_t output_select =
        meta->vs_osel |
        (meta->fs_cf_bindings ? (UINT32_C(1) << 16) : 0u) |
        (meta->fs_reads_z ? (UINT32_C(1) << 21) : 0u);

    st_le32(bg + 0x1cu, G7R_PPP_OUTPUT_HEADER);
    st_le32(bg + 0x20u, output_select);
    st_le32(bg + 0x24u, 0u);
    st_le32(bg + 0x28u, 0u);
    st_le32(bg + 0x2cu, meta->uvs_size);

    {
        uint32_t prim_face = UINT32_C(0x07200f00);
        (void)g7r_depth_face_pack(draw->depth.test_enable, draw->depth.write_enable,
                                  draw->depth.compare, prim_face, &prim_face);
        st_le32(bg + 0x30u, G7R_PPP_PRIMARY_FACE_HEADER);
        st_le32(bg + 0x34u, primary_fc);
        st_le32(bg + 0x38u, prim_face);
        st_le32(bg + 0x3cu, UINT32_C(0x0e000000));
        st_le32(bg + 0x40u, prim_face);
    }
    st_le32(bg + 0x44u, UINT32_C(0x0e000000));
    st_le32(bg + 0x48u, 0u);

    const uint32_t depth_mode = meta->fs_early_tests ? 3u : meta->fs_depth_layout;
    const uint32_t sec_face =
        (UINT32_C(0x07e00000) & ~UINT32_C(0x00c00000)) |
        ((depth_mode & 3u) << 22) |
        ((object_type & 0xfu) << 28);

    st_le32(bg + 0x4cu, G7R_PPP_SECONDARY_FACE_HEADER);
    st_le32(bg + 0x50u, secondary_fc);
    st_le32(bg + 0x54u, sec_face);
    st_le32(bg + 0x58u, sec_face);
    st_le32(bg + 0x5cu, UINT32_C(0x0001ffff));

    st_le32(bg + 0x60u, G7R_PPP_W_CLAMP_CULL2_GEN6);
    st_le32(bg + 0x64u, G7R_PPP_W_CLAMP_DEFAULT);
    st_le32(bg + 0x68u, G7R_PPP_CULL2_DEFAULT);

    const uint32_t cull_word =
        UINT32_C(0x00000480) |
        (draw->cull_mode & 3u) |
        ((draw->front_face_ccw ? UINT32_C(1) : UINT32_C(0)) << 16);
    st_le32(bg + 0x6cu, G7R_PPP_CULL_HEADER);
    st_le32(bg + 0x70u, cull_word);

    const uint32_t rc_min_x = (uint32_t)(sc_min_x / 32u);
    const uint32_t rc_min_y = (uint32_t)(sc_min_y / 32u);
    const uint32_t rc_max_x_tiles = (sc_max_x > 0u) ? (((uint32_t)sc_max_x + 31u) / 32u) : 1u;
    const uint32_t rc_max_y_tiles = (sc_max_y > 0u) ? (((uint32_t)sc_max_y + 31u) / 32u) : 1u;
    const uint32_t rc_lo =
        ((rc_max_x_tiles - 1u) & 0x1ffu) |
        ((rc_min_x & 0x1ffu) << 16) |
        (UINT32_C(1) << 31);
    const uint32_t rc_hi =
        ((rc_max_y_tiles - 1u) & 0x1ffu) |
        ((rc_min_y & 0x1ffu) << 16);

    st_le32(vp + 0u,  G7R_PPP_VIEWPORT_GEN6_1VP);
    st_le32(vp + 4u,  rc_lo);
    st_le32(vp + 8u,  rc_hi);
    st_le32(vp + 12u, 0u);
    st_le32(vp + 16u, g7r_u32_half_to_f32_bits(2u * (uint32_t)vp_x + (uint32_t)vp_w));
    st_le32(vp + 20u, g7r_u32_half_to_f32_bits((uint32_t)vp_w));
    st_le32(vp + 24u, g7r_u32_half_to_f32_bits(2u * (uint32_t)vp_y + (uint32_t)vp_h));
    st_le32(vp + 28u, g7r_u32_half_to_f32_bits((uint32_t)vp_h));
    st_le32(vp + 32u, UINT32_C(0x00000000));
    st_le32(vp + 36u, UINT32_C(0x3f800000));

    st_le32(vr + 0u,  G7R_VARYING_RECORD_WORD0);
    st_le32(vr + 4u,  meta->counts_32);
    st_le32(vr + 8u,  meta->counts_16);
    st_le32(vr + 12u, 0u);
    st_le32(vr + 16u, 0u);

    st_le32(bind_tail_out + 0u,  G7R_VDM_BIND_TAIL_HEADER);
    st_le32(bind_tail_out + 4u,  grp_compact + 0xa8u); st_le32(bind_tail_out + 8u,  0x700u);
    st_le32(bind_tail_out + 12u, grp_compact + 0x00u); st_le32(bind_tail_out + 16u, 0x500u);
    st_le32(bind_tail_out + 20u, grp_compact + 0x1cu); st_le32(bind_tail_out + 24u, 0x700u);
    st_le32(bind_tail_out + 28u, grp_compact + 0x30u); st_le32(bind_tail_out + 32u, 0x500u);
    st_le32(bind_tail_out + 36u, grp_compact + 0x4cu); st_le32(bind_tail_out + 40u, 0xa00u);
    st_le32(bind_tail_out + 44u, grp_compact + 0x80u); st_le32(bind_tail_out + 48u, 0x300u);
    st_le32(bind_tail_out + 52u, grp_compact + 0x60u); st_le32(bind_tail_out + 56u, 0x200u);
    st_le32(bind_tail_out + 60u, grp_compact + 0x6cu); st_le32(bind_tail_out + 64u, 0x200u);
}

int g7_render_encode_frame(const struct g7_render_program_meta *meta,
                           const struct g7_render_frame *frame,
                           void *vdm_cpu, void *data_cpu,
                           uint8_t cmd_out[G7R_RENDER_CMD_BYTES],
                           uint32_t *vdm_bytes_out)
{
    uint32_t stride_B;
    uint8_t pbe_desc[32];
    struct g7_depth_zls_packet zls_pkt;
    uint32_t obj_types[G7R_MAX_DRAWS];
    uint32_t i;
    uint32_t vdm_pos;
    uint8_t *vdm = (uint8_t *)vdm_cpu;
    uint8_t *data = (uint8_t *)data_cpu;

    if (frame == NULL || vdm == NULL || data == NULL || cmd_out == NULL)
        return G7R_ENCODE_ERR_ARGUMENT;
    if (!meta_valid(meta))
        return G7R_ENCODE_ERR_BUNDLE;

    if (frame->width < G7R_MIN_WIDTH || frame->width > G7R_MAX_WIDTH ||
        frame->height < G7R_MIN_HEIGHT || frame->height > G7R_MAX_HEIGHT)
        return G7R_ENCODE_ERR_DIMENSIONS;

    stride_B = frame->stride_B ? frame->stride_B : ((uint32_t)frame->width * 4u);
    if (stride_B < (uint32_t)frame->width * 4u || (stride_B & 15u) != 0u ||
        (uint64_t)stride_B * (uint64_t)frame->height > G7R_COLOR_SIZE)
        return G7R_ENCODE_ERR_STRIDE;

    if (!pack_gen9_linear_pbe(frame->width, frame->height, stride_B,
                              frame->pixel_format, G7R_COLOR_VA, pbe_desc))
        return G7R_ENCODE_ERR_STRIDE;

    if (frame->no_vertex_clustering > 1u)
        return G7R_ENCODE_ERR_ARGUMENT;
    for (i = 0u; i < 4u; ++i) {
        if (!g7r_f32_bits_is_finite(frame->clear_rgba_bits[i]))
            return G7R_ENCODE_ERR_ARGUMENT;
    }

    if (frame->depth.enable > 1u || frame->depth.load_enable > 1u ||
        frame->depth.store_enable > 1u)
        return G7R_ENCODE_ERR_DEPTH;
    if (!frame->depth.enable &&
        (frame->depth.load_enable != 0u || frame->depth.store_enable != 0u))
        return G7R_ENCODE_ERR_DEPTH;

    if (!g7r_depth_pack_frame_zls(frame->width, frame->height,
                                  G7R_DEPTH_VA, G7R_DEPTH_SIZE,
                                  &frame->depth, &zls_pkt))
        return G7R_ENCODE_ERR_DEPTH;

    if (frame->texcoord_bits[1] && !frame->texcoord_bits[0])
        return G7R_ENCODE_ERR_STRIDE;
    const uint32_t planes = (frame->texcoord_bits[0] != NULL) + (frame->texcoord_bits[1] != NULL);
    const size_t vertex_bytes = sizeof(struct g7_render_vertex) + planes * 16u;
    if (frame->vertex_count > G7R_VERTEX_BUF_SIZE / vertex_bytes || frame->draw_count > G7R_MAX_DRAWS)
        return G7R_ENCODE_ERR_OVERFLOW;
    if (frame->vertex_count > 0u && frame->vertices == NULL)
        return G7R_ENCODE_ERR_ARGUMENT;
    if (frame->draw_count > 0u && frame->draws == NULL)
        return G7R_ENCODE_ERR_ARGUMENT;

    for (i = 0u; i < frame->vertex_count; ++i) {
        uint32_t c;
        for (c = 0u; c < 4u; ++c) {
            if (!g7r_f32_bits_is_finite(frame->vertices[i].pos_bits[c]) ||
                !g7r_f32_bits_is_finite(frame->vertices[i].color_bits[c]))
                return G7R_ENCODE_ERR_DRAW;
            if ((planes >= 1 && !g7r_f32_bits_is_finite(frame->texcoord_bits[0][i][c])) ||
                (planes >= 2 && !g7r_f32_bits_is_finite(frame->texcoord_bits[1][i][c])))
                return G7R_ENCODE_ERR_DRAW;
        }
    }

    for (i = 0u; i < frame->draw_count; ++i) {
        const struct g7_render_draw *d = &frame->draws[i];
        if (!primitive_to_object_type(d->primitive, &obj_types[i]))
            return G7R_ENCODE_ERR_DRAW;
        if (d->vertex_count == 0u || d->instance_count == 0u ||
            d->vertex_start > frame->vertex_count ||
            d->vertex_count > frame->vertex_count - d->vertex_start)
            return G7R_ENCODE_ERR_DRAW;
        if (d->cull_mode > G7R_CULL_BACK || d->front_face_ccw > 1u ||
            d->scissor_enable > 1u)
            return G7R_ENCODE_ERR_DRAW;
        if (d->viewport_w != 0u || d->viewport_h != 0u) {
            if (d->viewport_w == 0u || d->viewport_h == 0u ||
                (uint32_t)d->viewport_x + (uint32_t)d->viewport_w > frame->width ||
                (uint32_t)d->viewport_y + (uint32_t)d->viewport_h > frame->height)
                return G7R_ENCODE_ERR_VIEWPORT;
        } else if (d->viewport_x != 0u || d->viewport_y != 0u) {
            return G7R_ENCODE_ERR_VIEWPORT;
        }
        if (d->scissor_enable) {
            if (d->scissor_max_x < d->scissor_min_x ||
                d->scissor_max_y < d->scissor_min_y ||
                d->scissor_max_x > frame->width ||
                d->scissor_max_y > frame->height)
                return G7R_ENCODE_ERR_SCISSOR;
        }
        if (d->depth.test_enable > 1u || d->depth.write_enable > 1u ||
            d->depth.compare > G7R_DEPTH_CMP_ALWAYS)
            return G7R_ENCODE_ERR_DEPTH;
        if (!frame->depth.enable &&
            (d->depth.test_enable || d->depth.write_enable))
            return G7R_ENCODE_ERR_DEPTH;
        if (!d->depth.test_enable && d->depth.write_enable)
            return G7R_ENCODE_ERR_DEPTH;
    }

    for (i = 0u; i < 4u; ++i)
        st_le32(data + G7R_CLEAR_COLOR_OFF + 4u * i, frame->clear_rgba_bits[i]);
    memcpy(data + G7R_PBE_OFF, pbe_desc, sizeof(pbe_desc));
    if (frame->vertex_count > 0u) {
        uint8_t *dst = data + G7R_VERTEX_BUF_OFF;
        if (!planes) {
            memcpy(dst, frame->vertices, frame->vertex_count * vertex_bytes);
        } else {
            for (i = 0; i < frame->vertex_count; ++i, dst += vertex_bytes) {
                memcpy(dst, &frame->vertices[i], sizeof(struct g7_render_vertex));
                for (uint32_t t = 0; t < planes; ++t)
                    memcpy(dst + sizeof(struct g7_render_vertex) + 16u * t,
                           frame->texcoord_bits[t][i], 16u);
            }
        }
    }

    if (frame->draw_count == 0u) {
        uint8_t *sc0 = vdm + G7R_VDM_SCISSOR_BASE_OFF;
        uint8_t *db0 = vdm + G7R_VDM_DBIAS_BASE_OFF;
        st_le16(sc0 + 0u, frame->width);
        st_le16(sc0 + 2u, 0u);
        st_le16(sc0 + 4u, frame->height);
        st_le16(sc0 + 6u, 0u);
        st_le32(sc0 + 8u, UINT32_C(0x00000000));
        st_le32(sc0 + 12u, UINT32_C(0x3f800000));
        memset(db0, 0, 12u);
    }

    uint8_t *stream = vdm + G7R_VDM_STREAM_OFF;
    vdm_pos = 0u;

    st_le32(stream + vdm_pos, G7R_VDM_BARRIER_G15C);
    vdm_pos += 4u;

    const uint32_t init_ppp_compact =
        (uint32_t)((G7R_VDM_VA - G7R_COMPACT_BASE) + G7R_VDM_INIT_PPP_OFF);
    st_le32(stream + vdm_pos + 0u, 3u << 8);
    st_le32(stream + vdm_pos + 4u, init_ppp_compact);
    vdm_pos += 8u;

    for (i = 0u; i < frame->draw_count; ++i) {
        const struct g7_render_draw *d = &frame->draws[i];
        uint8_t bind_tail[68];
        uint32_t selector_compact = 0u;
        uint32_t needed = (i > 0u ? 4u : 0u) + 28u + 68u + 4u + 16u + 4u;
        uint32_t w;

        if (vdm_pos + needed > G7R_VDM_STREAM_CAP)
            return G7R_ENCODE_ERR_OVERFLOW;

        encode_draw_state(meta, frame, d, i, obj_types[i], vdm,
                          bind_tail, &selector_compact);

        if (i > 0u) {
            st_le32(stream + vdm_pos, G7R_VDM_BARRIER_G15C);
            vdm_pos += 4u;
        }

        for (w = 0u; w < 7u; ++w)
            st_le32(stream + vdm_pos + 4u * w, meta->vdm_state_words[w]);
        vdm_pos += 28u;

        memcpy(stream + vdm_pos, bind_tail, sizeof(bind_tail));
        vdm_pos += 68u;

        st_le32(stream + vdm_pos, selector_compact);
        vdm_pos += 4u;

        st_le32(stream + vdm_pos + 0u,
                (G7R_VDM_DIRECT_DRAW_OPCODE << 16) | ((d->primitive & 0xffu) << 8));
        st_le32(stream + vdm_pos + 4u, d->vertex_count);
        st_le32(stream + vdm_pos + 8u, d->instance_count);
        st_le32(stream + vdm_pos + 12u, d->vertex_start);
        vdm_pos += 16u;
    }

    st_le32(stream + vdm_pos, G7R_VDM_STREAM_TERMINATE);
    vdm_pos += 4u;

    memset(cmd_out, 0, G7R_RENDER_CMD_BYTES);
    {
        const uint32_t bg_rsrc_lo = (uint32_t)meta->bg_rsrc_spec;
        const uint32_t bg_rsrc_hi = (uint32_t)(meta->bg_rsrc_spec >> 32);
        const uint32_t eot_rsrc_lo = (uint32_t)meta->eot_rsrc_spec;
        const uint32_t eot_rsrc_hi = (uint32_t)(meta->eot_rsrc_spec >> 32);
        const uint32_t bg_usc = (G7R_USC_CODE_OFFSET + G7R_USC_BG_IOTO_OFF) | 4u;
        const uint32_t eot_usc = (G7R_USC_CODE_OFFSET + G7R_USC_EOT_IOTO_OFF) | 4u;
        uint32_t flags = (1u << 1) /* PROCESS_EMPTY_TILES */;
        if (bg_rsrc_hi != 0u || eot_rsrc_hi != 0u)
            flags |= (1u << 4); /* RSRC_SPEC_HI */
        if (frame->no_vertex_clustering)
            flags |= (1u << 2); /* NO_VERTEX_CLUSTERING */

        st_le32(cmd_out + 0u,   flags);
        st_le32(cmd_out + 4u,   zls_pkt.isp_zls_pixels);
        st_le64(cmd_out + 8u,   G7R_VDM_VA + G7R_VDM_STREAM_OFF);
        st_le64(cmd_out + 48u,  G7R_VDM_VA + G7R_VDM_SCISSOR_BASE_OFF);
        st_le64(cmd_out + 56u,  G7R_VDM_VA + G7R_VDM_DBIAS_BASE_OFF);
        st_le64(cmd_out + 64u,  G7R_VDM_VA + G7R_VDM_OCLQRY_OFF);
        st_le64(cmd_out + 72u,  zls_pkt.depth_base);
        st_le32(cmd_out + 88u,  zls_pkt.depth_stride);
        st_le64(cmd_out + 120u, zls_pkt.zls_ctrl);
        st_le64(cmd_out + 128u, G7R_PPP_MULTISAMPLECTL_1X);
        st_le32(cmd_out + 144u, G7R_CR_PPP_CTRL_DEFAULT);
        st_le16(cmd_out + 148u, frame->width);
        st_le16(cmd_out + 150u, frame->height);
        st_le16(cmd_out + 152u, 1u);
        st_le16(cmd_out + 154u, 0u);
        cmd_out[156] = (uint8_t)meta->tile_width_px;
        cmd_out[157] = (uint8_t)meta->tile_height_px;
        cmd_out[158] = (uint8_t)meta->samples;
        cmd_out[159] = (uint8_t)meta->tile_sample_size_B;
        st_le32(cmd_out + 160u, g7r_isp_merge_upper_bits(frame->width));
        st_le32(cmd_out + 164u, g7r_isp_merge_upper_bits(frame->height));
        st_le32(cmd_out + 168u, bg_usc);  st_le32(cmd_out + 172u, bg_rsrc_lo);
        st_le32(cmd_out + 176u, eot_usc); st_le32(cmd_out + 180u, eot_rsrc_lo);
        st_le32(cmd_out + 184u, bg_usc);  st_le32(cmd_out + 188u, bg_rsrc_lo);
        st_le32(cmd_out + 192u, eot_usc); st_le32(cmd_out + 196u, eot_rsrc_lo);
        st_le32(cmd_out + 200u, zls_pkt.isp_bgobjdepth);
        st_le32(cmd_out + 204u, G7R_ISP_BGOBJVALS_DEFAULT);
        st_le32(cmd_out + 240u, eot_rsrc_hi);
        st_le32(cmd_out + 244u, 0u);
        st_le32(cmd_out + 248u, bg_rsrc_hi);
        st_le32(cmd_out + 252u, bg_rsrc_hi);
    }

    if (vdm_bytes_out != NULL)
        *vdm_bytes_out = vdm_pos;
    return G7R_ENCODE_OK;
}
