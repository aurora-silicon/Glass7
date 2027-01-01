/* SPDX-License-Identifier: MIT */
/*
 * Freestanding ARM64 bounded fixed-triangle and solid-clear trial executor and
 * exact integer readback verifier for J516c G15C disposable hardware trials.
 *
 * Strictly zero floating-point types/instructions, zero _fltused, zero heap
 * allocation, and zero large stack frames.
 */

#include "g7_render_trial.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define G7R_FNV64_OFFSET UINT64_C(0xcbf29ce484222325)
#define G7R_FNV64_PRIME  UINT64_C(0x100000001b3)
#define G7R_FNV32_OFFSET UINT32_C(2166136261)
#define G7R_FNV32_PRIME  UINT32_C(16777619)

static uint64_t fnv64_u32(uint64_t h, uint32_t v)
{
    uint32_t i;
    for (i = 0u; i < 4u; ++i) {
        h ^= (uint64_t)((v >> (i * 8u)) & 0xffu);
        h *= G7R_FNV64_PRIME;
    }
    return h;
}

static int ptr_ranges_overlap(const void *a, uint64_t a_size,
                              const void *b, uint64_t b_size)
{
    uintptr_t a_base;
    uintptr_t b_base;

    if (a == NULL || b == NULL || a_size == 0u || b_size == 0u)
        return 0;
    a_base = (uintptr_t)a;
    b_base = (uintptr_t)b;
    if (a_size > (uint64_t)(UINTPTR_MAX - a_base) ||
        b_size > (uint64_t)(UINTPTR_MAX - b_base))
        return 1;
    return (a_base < b_base + (uintptr_t)b_size) &&
           (b_base < a_base + (uintptr_t)a_size);
}

static int is_top_left_edge(int64_t dx, int64_t dy)
{
    return (dy < 0) || (dy == 0 && dx > 0);
}

static int64_t edge_cross(int64_t ax, int64_t ay,
                          int64_t bx, int64_t by,
                          int64_t px, int64_t py)
{
    return (bx - ax) * (py - ay) - (by - ay) * (px - ax);
}

static int extract_fixed16_verts(const struct g7_render_trial_request *req,
                                 int64_t vx[3], int64_t vy[3],
                                 int64_t *area2_out)
{
    int64_t max_x16 = (int64_t)req->width * 16;
    int64_t max_y16 = (int64_t)req->height * 16;
    int64_t area2;
    uint32_t i;

    for (i = 0u; i < 3u; ++i) {
        if (req->kind == G7R_TRIAL_KIND_TRIANGLE) {
            if (req->tri_x[i] < 0 || req->tri_x[i] > (int32_t)req->width ||
                req->tri_y[i] < 0 || req->tri_y[i] > (int32_t)req->height)
                return 0;
            vx[i] = (int64_t)req->tri_x[i] * 16;
            vy[i] = (int64_t)req->tri_y[i] * 16;
        } else if (req->kind == G7R_TRIAL_KIND_TRIANGLE_FIXED16) {
            if (req->tri_x[i] < 0 || (int64_t)req->tri_x[i] > max_x16 ||
                req->tri_y[i] < 0 || (int64_t)req->tri_y[i] > max_y16)
                return 0;
            vx[i] = (int64_t)req->tri_x[i];
            vy[i] = (int64_t)req->tri_y[i];
        } else {
            return 0;
        }
    }

    area2 = (vx[1] - vx[0]) * (vy[2] - vy[0]) -
            (vy[1] - vy[0]) * (vx[2] - vx[0]);
    *area2_out = area2;
    return 1;
}

static int validate_request(const struct g7_render_trial_request *req,
                            uint32_t *stride_out)
{
    uint32_t stride_B;

    if (req == NULL)
        return G7R_TRIAL_ERR_ARGUMENT;
    if (req->magic != G7R_TRIAL_MAGIC || req->version != G7R_TRIAL_VERSION)
        return G7R_TRIAL_ERR_REQUEST;
    if (req->request_id == 0u)
        return G7R_TRIAL_ERR_REQUEST;
    if (req->kind > G7R_TRIAL_KIND_TRIANGLE_FIXED16)
        return G7R_TRIAL_ERR_REQUEST;
    if (req->width < G7R_MIN_WIDTH || req->width > G7R_MAX_WIDTH ||
        req->height < G7R_MIN_HEIGHT || req->height > G7R_MAX_HEIGHT)
        return G7R_TRIAL_ERR_REQUEST;
    if (req->pixel_format != G7R_FMT_BGRA8_UNORM &&
        req->pixel_format != G7R_FMT_RGBA8_UNORM)
        return G7R_TRIAL_ERR_REQUEST;
    if (req->cull_mode > G7R_CULL_BACK || req->front_face_ccw > 1u ||
        req->no_vertex_clustering > 1u)
        return G7R_TRIAL_ERR_REQUEST;

    stride_B = req->stride_B ? req->stride_B : ((uint32_t)req->width * 4u);
    if (stride_B < (uint32_t)req->width * 4u || (stride_B & 15u) != 0u ||
        (uint64_t)stride_B * (uint64_t)req->height > G7R_COLOR_SIZE)
        return G7R_TRIAL_ERR_REQUEST;

    if (req->kind != G7R_TRIAL_KIND_CLEAR) {
        int64_t vx[3];
        int64_t vy[3];
        int64_t area2 = 0;

        if (!extract_fixed16_verts(req, vx, vy, &area2))
            return G7R_TRIAL_ERR_REQUEST;
        if (area2 == 0)
            return G7R_TRIAL_ERR_REQUEST;
    }

    if (stride_out != NULL)
        *stride_out = stride_B;
    return G7R_TRIAL_OK;
}

uint32_t g7_render_trial_pack_pixel(uint32_t argb, uint32_t pixel_format)
{
    uint32_t a = (argb >> 24) & 0xffu;
    uint32_t r = (argb >> 16) & 0xffu;
    uint32_t g = (argb >> 8) & 0xffu;
    uint32_t b = argb & 0xffu;

    if (pixel_format == G7R_FMT_RGBA8_UNORM)
        return (a << 24) | (b << 16) | (g << 8) | r;
    return (a << 24) | (r << 16) | (g << 8) | b;
}

int g7_render_trial_preset_selftest(uint32_t pass,
                                    struct g7_render_trial_request *out)
{
    if (out == NULL || pass >= 2u)
        return G7R_TRIAL_ERR_ARGUMENT;

    memset(out, 0, sizeof(*out));
    out->magic = G7R_TRIAL_MAGIC;
    out->version = G7R_TRIAL_VERSION;
    out->request_id = pass + 1u;
    out->kind = G7R_TRIAL_KIND_TRIANGLE;
    out->width = 128u;
    out->height = 128u;
    out->stride_B = 512u;
    out->pixel_format = G7R_FMT_BGRA8_UNORM;
    out->clear_argb = pass ? UINT32_C(0xffff0000) : UINT32_C(0xff0000ff);
    out->tri_argb   = pass ? UINT32_C(0xff0000ff) : UINT32_C(0xffff0000);
    out->tri_x[0] = 16;  out->tri_y[0] = 16;
    out->tri_x[1] = 112; out->tri_y[1] = 16;
    out->tri_x[2] = 64;  out->tri_y[2] = 112;
    out->cull_mode = G7R_CULL_NONE;
    out->front_face_ccw = 0u;
    out->no_vertex_clustering = 1u;
    return G7R_TRIAL_OK;
}

int g7_render_trial_preset_d3dcheck(uint32_t pass,
                                    uint32_t request_id,
                                    struct g7_render_trial_request *out)
{
    if (out == NULL || request_id == 0u || pass >= 4u)
        return G7R_TRIAL_ERR_ARGUMENT;

    memset(out, 0, sizeof(*out));
    out->magic = G7R_TRIAL_MAGIC;
    out->version = G7R_TRIAL_VERSION;
    out->request_id = request_id;
    out->pixel_format = G7R_FMT_BGRA8_UNORM;
    out->cull_mode = G7R_CULL_NONE;
    out->front_face_ccw = 0u;
    out->no_vertex_clustering = 1u;

    if (pass == 0u) {
        /* Exact D3D9 upper-right triangle from d3dcheck.c + umd_triangle.inc:
         * (24,24), (104,24), (104,104) shifted by +0.5 px -> 392, 1672 in 1/16 px. */
        out->kind = G7R_TRIAL_KIND_TRIANGLE_FIXED16;
        out->width = 128u;
        out->height = 128u;
        out->stride_B = 512u;
        out->clear_argb = UINT32_C(0x00000000);
        out->tri_argb = UINT32_C(0xffe03020);
        out->tri_x[0] = 392;  out->tri_y[0] = 392;
        out->tri_x[1] = 1672; out->tri_y[1] = 392;
        out->tri_x[2] = 1672; out->tri_y[2] = 1672;
    } else if (pass == 1u) {
        /* Exact D3D9Ex lower-left triangle from d3dcheck.c + umd_triangle.inc:
         * (24,24), (104,104), (24,104) shifted by +0.5 px -> 392, 1672 in 1/16 px. */
        out->kind = G7R_TRIAL_KIND_TRIANGLE_FIXED16;
        out->width = 128u;
        out->height = 128u;
        out->stride_B = 512u;
        out->clear_argb = UINT32_C(0x00000000);
        out->tri_argb = UINT32_C(0xffe0a020);
        out->tri_x[0] = 392;  out->tri_y[0] = 392;
        out->tri_x[1] = 1672; out->tri_y[1] = 1672;
        out->tri_x[2] = 392;  out->tri_y[2] = 1672;
    } else if (pass == 2u) {
        /* Asymmetric 256x256 whole-pixel upper-right triangle on dark slate clear. */
        out->kind = G7R_TRIAL_KIND_TRIANGLE;
        out->width = 256u;
        out->height = 256u;
        out->stride_B = 1024u;
        out->clear_argb = UINT32_C(0xff102030);
        out->tri_argb = UINT32_C(0xffe03020);
        out->tri_x[0] = 48;  out->tri_y[0] = 48;
        out->tri_x[1] = 208; out->tri_y[1] = 48;
        out->tri_x[2] = 208; out->tri_y[2] = 208;
    } else {
        /* Solid clear-only 256x256 pass (draw_count = 0). */
        out->kind = G7R_TRIAL_KIND_CLEAR;
        out->width = 256u;
        out->height = 256u;
        out->stride_B = 1024u;
        out->clear_argb = UINT32_C(0xff224466);
    }
    return G7R_TRIAL_OK;
}

int g7_render_trial_build_frame(const struct g7_render_trial_request *req,
                                struct g7_render_trial_frame_data *out)
{
    uint32_t stride_B = 0u;
    int st;

    if (out == NULL)
        return G7R_TRIAL_ERR_ARGUMENT;

    st = validate_request(req, &stride_B);
    if (st != G7R_TRIAL_OK)
        return st;

    memset(out, 0, sizeof(*out));
    out->frame.width = req->width;
    out->frame.height = req->height;
    out->frame.stride_B = stride_B;
    out->frame.pixel_format = req->pixel_format;
    out->frame.no_vertex_clustering = req->no_vertex_clustering;
    g7r_argb8888_to_rgba_f32_bits(req->clear_argb, out->frame.clear_rgba_bits);

    if (req->kind != G7R_TRIAL_KIND_CLEAR) {
        uint32_t rgba[4];
        uint32_t i;

        g7r_argb8888_to_rgba_f32_bits(req->tri_argb, rgba);
        for (i = 0u; i < 3u; ++i) {
            if (req->kind == G7R_TRIAL_KIND_TRIANGLE) {
                out->vertices[i].pos_bits[0] =
                    g7r_px_to_ndc_f32_bits(req->tri_x[i], req->width);
                out->vertices[i].pos_bits[1] =
                    g7r_px_to_ndc_f32_bits(req->tri_y[i], req->height);
            } else {
                out->vertices[i].pos_bits[0] =
                    g7r_fixed16_to_ndc_f32_bits(req->tri_x[i], req->width);
                out->vertices[i].pos_bits[1] =
                    g7r_fixed16_to_ndc_f32_bits(req->tri_y[i], req->height);
            }
            out->vertices[i].pos_bits[2] = UINT32_C(0x3f000000); /* 0.5f */
            out->vertices[i].pos_bits[3] = UINT32_C(0x3f800000); /* 1.0f */
            out->vertices[i].color_bits[0] = rgba[0];
            out->vertices[i].color_bits[1] = rgba[1];
            out->vertices[i].color_bits[2] = rgba[2];
            out->vertices[i].color_bits[3] = rgba[3];
        }

        out->draw.primitive = G7R_PRIM_TRIANGLES;
        out->draw.vertex_start = 0u;
        out->draw.vertex_count = 3u;
        out->draw.instance_count = 1u;
        out->draw.cull_mode = req->cull_mode;
        out->draw.front_face_ccw = req->front_face_ccw;

        out->frame.vertices = out->vertices;
        out->frame.vertex_count = 3u;
        out->frame.draws = &out->draw;
        out->frame.draw_count = 1u;
    }

    return G7R_TRIAL_OK;
}

int g7_render_trial_verify_readback(const struct g7_render_trial_request *req,
                                    const void *color_cpu,
                                    struct g7_render_trial_receipt *receipt_io)
{
    uint32_t stride_B = 0u;
    uint32_t bg_px;
    uint32_t fg_px;
    int64_t vx[3] = {0, 0, 0};
    int64_t vy[3] = {0, 0, 0};
    int64_t area2 = 0;
    int draw_tri = 0;
    int tl01 = 0, tl12 = 0, tl20 = 0;
    uint64_t fnv64 = G7R_FNV64_OFFSET;
    uint32_t mask_fnv32 = G7R_FNV32_OFFSET;
    uint32_t mask_word = 0u;
    uint32_t mask_bit = 0u;
    uint32_t tri_px = 0u;
    uint32_t wrong = 0u;
    uint32_t first_x = 0u, first_y = 0u, first_got = 0u, first_want = 0u;
    uint32_t y, x;
    const uint8_t *base;
    int st;

    if (color_cpu == NULL || receipt_io == NULL)
        return G7R_TRIAL_ERR_ARGUMENT;

    st = validate_request(req, &stride_B);
    if (st != G7R_TRIAL_OK)
        return st;

    bg_px = g7_render_trial_pack_pixel(req->clear_argb, req->pixel_format);
    fg_px = g7_render_trial_pack_pixel(req->tri_argb, req->pixel_format);

    if (req->kind != G7R_TRIAL_KIND_CLEAR) {
        int is_front;
        int culled;

        if (!extract_fixed16_verts(req, vx, vy, &area2) || area2 == 0)
            return G7R_TRIAL_ERR_REQUEST;

        is_front = req->front_face_ccw ? (area2 < 0) : (area2 > 0);
        culled = (req->cull_mode == G7R_CULL_FRONT && is_front) ||
                 (req->cull_mode == G7R_CULL_BACK && !is_front);
        if (!culled) {
            if (area2 < 0) {
                int64_t tx = vx[1], ty = vy[1];
                vx[1] = vx[2]; vy[1] = vy[2];
                vx[2] = tx;    vy[2] = ty;
            }
            tl01 = is_top_left_edge(vx[1] - vx[0], vy[1] - vy[0]);
            tl12 = is_top_left_edge(vx[2] - vx[1], vy[2] - vy[1]);
            tl20 = is_top_left_edge(vx[0] - vx[2], vy[0] - vy[2]);
            draw_tri = 1;
        }
    }

    base = (const uint8_t *)color_cpu;
    for (y = 0u; y < req->height; ++y) {
        const volatile uint32_t *row =
            (const volatile uint32_t *)(const void *)(base + (size_t)y * stride_B);
        int64_t py = (int64_t)y * 16 + 8;

        for (x = 0u; x < req->width; ++x) {
            uint32_t got = row[x];
            int inside = 0;
            uint32_t want;

            if (draw_tri) {
                int64_t px = (int64_t)x * 16 + 8;
                int64_t e0 = edge_cross(vx[0], vy[0], vx[1], vy[1], px, py);
                int64_t e1 = edge_cross(vx[1], vy[1], vx[2], vy[2], px, py);
                int64_t e2 = edge_cross(vx[2], vy[2], vx[0], vy[0], px, py);
                if ((e0 > 0 || (e0 == 0 && tl01)) &&
                    (e1 > 0 || (e1 == 0 && tl12)) &&
                    (e2 > 0 || (e2 == 0 && tl20))) {
                    inside = 1;
                    tri_px++;
                }
            }

            want = inside ? fg_px : bg_px;
            fnv64 = fnv64_u32(fnv64, got);

            if (inside)
                mask_word |= (UINT32_C(1) << mask_bit);
            mask_bit++;
            if (mask_bit == 32u) {
                mask_fnv32 = (mask_fnv32 ^ mask_word) * G7R_FNV32_PRIME;
                mask_word = 0u;
                mask_bit = 0u;
            }

            if (got != want) {
                if (wrong == 0u) {
                    first_x = x;
                    first_y = y;
                    first_got = got;
                    first_want = want;
                }
                wrong++;
            }

            if (x == 0u && y == 0u)
                receipt_io->sample_bg = got;
            if (x == (uint32_t)(req->width / 2u) && y == (uint32_t)(req->height / 2u))
                receipt_io->sample_center = got;
        }
    }
    if (mask_bit != 0u)
        mask_fnv32 = (mask_fnv32 ^ mask_word) * G7R_FNV32_PRIME;

    receipt_io->magic = G7R_TRIAL_MAGIC;
    receipt_io->version = G7R_TRIAL_VERSION;
    receipt_io->request_id = req->request_id;
    receipt_io->kind = req->kind;
    receipt_io->width = req->width;
    receipt_io->height = req->height;
    receipt_io->pixel_format = req->pixel_format;
    receipt_io->total_pixels = (uint32_t)req->width * (uint32_t)req->height;
    receipt_io->expected_tri_pixels = tri_px;
    receipt_io->wrong_pixels = wrong;
    receipt_io->first_wrong_x = first_x;
    receipt_io->first_wrong_y = first_y;
    receipt_io->first_wrong_got = first_got;
    receipt_io->first_wrong_want = first_want;
    receipt_io->mask_fnv32 = mask_fnv32;
    receipt_io->surface_fnv64 = fnv64;
    receipt_io->status = (wrong == 0u) ? G7R_TRIAL_OK : G7R_TRIAL_ERR_VERIFY;

    return receipt_io->status;
}

int g7_render_trial_execute(const struct g7_render_trial_request *req,
                            void *dst_copy,
                            uint32_t dst_stride_B,
                            size_t dst_cap_bytes,
                            struct g7_render_trial_receipt *receipt_out)
{
    struct g7_render_trial_frame_data fd;
    struct g7_render_trial_receipt rcpt;
    struct g7_render_submit_status sub_st;
    const void *color_cpu = NULL;
    const void *priv_color;
    const void *priv_depth;
    uint32_t row_bytes;
    uint64_t dst_needed = 0u;
    int st;

    memset(&rcpt, 0, sizeof(rcpt));
    rcpt.magic = G7R_TRIAL_MAGIC;
    rcpt.version = G7R_TRIAL_VERSION;

    if (req == NULL) {
        rcpt.status = G7R_TRIAL_ERR_ARGUMENT;
        if (receipt_out != NULL)
            *receipt_out = rcpt;
        return rcpt.status;
    }

    rcpt.request_id = req->request_id;
    rcpt.kind = req->kind;
    rcpt.width = req->width;
    rcpt.height = req->height;
    rcpt.pixel_format = req->pixel_format;

    st = g7_render_trial_build_frame(req, &fd);
    if (st != G7R_TRIAL_OK) {
        rcpt.status = st;
        if (receipt_out != NULL)
            *receipt_out = rcpt;
        return st;
    }

    row_bytes = (uint32_t)req->width * 4u;
    if (dst_copy != NULL) {
        uint32_t eff_dst_stride = dst_stride_B ? dst_stride_B : row_bytes;
        if (eff_dst_stride < row_bytes) {
            rcpt.status = G7R_TRIAL_ERR_ARGUMENT;
            if (receipt_out != NULL)
                *receipt_out = rcpt;
            return rcpt.status;
        }
        dst_needed = (uint64_t)(req->height - 1u) * (uint64_t)eff_dst_stride +
                     (uint64_t)row_bytes;
        if (dst_needed > (uint64_t)dst_cap_bytes) {
            rcpt.status = G7R_TRIAL_ERR_ARGUMENT;
            if (receipt_out != NULL)
                *receipt_out = rcpt;
            return rcpt.status;
        }
        priv_color = g7_render_submit_color_cpu();
        priv_depth = g7_render_submit_depth_cpu();
        if (ptr_ranges_overlap(dst_copy, dst_needed, priv_color, G7R_COLOR_SIZE) ||
            ptr_ranges_overlap(dst_copy, dst_needed, priv_depth, G7R_DEPTH_SIZE)) {
            rcpt.status = G7R_TRIAL_ERR_ALIAS;
            if (receipt_out != NULL)
                *receipt_out = rcpt;
            return rcpt.status;
        }
        dst_stride_B = eff_dst_stride;
    }

    st = g7_render_submit_frame_readback(&fd.frame, req->request_id, &color_cpu);
    g7_render_submit_get_status(&sub_st);
    rcpt.submit_error = st;
    rcpt.upstream_status = sub_st.last_upstream_status;
    rcpt.generation = sub_st.last_generation;
    rcpt.retirements = sub_st.retirements;
    rcpt.polls = sub_st.last_polls;
    rcpt.vdm_bytes = sub_st.last_vdm_bytes;
    rcpt.ta_start = sub_st.last_ta_start;
    rcpt.ta_end = sub_st.last_ta_end;
    rcpt.frag_start = sub_st.last_frag_start;
    rcpt.frag_end = sub_st.last_frag_end;
    rcpt.elapsed_us = sub_st.last_elapsed_us;

    if (st != G7R_SUBMIT_OK || color_cpu == NULL || sub_st.faulted) {
        rcpt.status = G7R_TRIAL_ERR_SUBMIT;
        if (receipt_out != NULL)
            *receipt_out = rcpt;
        return rcpt.status;
    }

    st = g7_render_trial_verify_readback(req, color_cpu, &rcpt);
    if (st == G7R_TRIAL_OK && dst_copy != NULL) {
        const uint8_t *src_base = (const uint8_t *)color_cpu;
        uint8_t *dst_base = (uint8_t *)dst_copy;
        uint32_t y;

        for (y = 0u; y < req->height; ++y) {
            const volatile uint32_t *srow =
                (const volatile uint32_t *)(const void *)(src_base + (size_t)y * fd.frame.stride_B);
            uint32_t *drow =
                (uint32_t *)(void *)(dst_base + (size_t)y * dst_stride_B);
            uint32_t x;
            for (x = 0u; x < req->width; ++x)
                drow[x] = srow[x];
        }
    }

    if (receipt_out != NULL)
        *receipt_out = rcpt;
    return st;
}

int g7_render_trial_run_selftest(struct g7_render_trial_receipt receipts[2])
{
    uint32_t pass;

    for (pass = 0u; pass < 2u; ++pass) {
        struct g7_render_trial_request req;
        struct g7_render_trial_receipt rcpt;
        int st;

        st = g7_render_trial_preset_selftest(pass, &req);
        if (st != G7R_TRIAL_OK)
            return st;
        st = g7_render_trial_execute(&req, NULL, 0u, 0u, &rcpt);
        if (receipts != NULL)
            receipts[pass] = rcpt;
        if (st != G7R_TRIAL_OK)
            return st;
    }
    return G7R_TRIAL_OK;
}
