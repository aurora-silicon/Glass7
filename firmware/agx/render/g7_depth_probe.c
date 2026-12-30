/* SPDX-License-Identifier: MIT */
/*
 * Freestanding ARM64 3-pass G15C fixed-function Z hardware occlusion self-test
 * builder and exact pixel/Z32F verifier for Glass7.
 *
 * Zero floating-point types/instructions, zero _fltused, zero CRT allocation.
 */

#include "g7_depth_probe.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef G7R_HAS_DEPTH_API
#error "G15C depth probe requires the render depth API"
#endif

#define NDC_ZERO     UINT32_C(0x00000000) /*  0.0f */
#define NDC_NEG_075  UINT32_C(0xbf400000) /* -0.75f -> px  16 */
#define NDC_POS_075  UINT32_C(0x3f400000) /* +0.75f -> px 112 */
#define NDC_NEG_100  UINT32_C(0xbf800000) /* -1.0f  -> px   0 */
#define NDC_POS_100  UINT32_C(0x3f800000) /* +1.0f  -> px 128 */
#define NDC_POS_300  UINT32_C(0x40400000) /* +3.0f  -> px 256 */

static uint32_t read_le32_vol(const volatile uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

int g7r_depth_probe_in_tri_a(uint32_t x, uint32_t y)
{
    int32_t dx;

    if (x >= G7R_DEPTH_PROBE_WIDTH || y >= G7R_DEPTH_PROBE_HEIGHT)
        return 0;
    dx = (int32_t)(2u * x + 1u) - 128;
    if (dx < 0)
        dx = -dx;
    return (y >= 16u) && (2 * dx < (int32_t)(224u - (2u * y + 1u)));
}

int g7r_depth_probe_in_tri_b(uint32_t x, uint32_t y)
{
    int32_t dx;

    if (x >= G7R_DEPTH_PROBE_WIDTH || y >= G7R_DEPTH_PROBE_HEIGHT)
        return 0;
    dx = (int32_t)(2u * x + 1u) - 128;
    if (dx < 0)
        dx = -dx;
    return (y < 112u) && (2 * dx < (int32_t)((2u * y + 1u) - 32u));
}

uint32_t g7r_depth_probe_expected_color(uint32_t pass, uint32_t x, uint32_t y)
{
    int a = g7r_depth_probe_in_tri_a(x, y);
    int b = g7r_depth_probe_in_tri_b(x, y);

    switch (pass) {
    case G7R_DEPTH_PROBE_PASS_LESS:
        if (a)
            return G7R_DEPTH_PROBE_RED;
        if (b)
            return G7R_DEPTH_PROBE_GREEN;
        return G7R_DEPTH_PROBE_BLUE;

    case G7R_DEPTH_PROBE_PASS_ALWAYS:
        if (b)
            return G7R_DEPTH_PROBE_GREEN;
        if (a)
            return G7R_DEPTH_PROBE_RED;
        return G7R_DEPTH_PROBE_BLUE;

    case G7R_DEPTH_PROBE_PASS_ZLOAD:
        if (a && !b)
            return G7R_DEPTH_PROBE_BLUE;
        return G7R_DEPTH_PROBE_YELLOW;

    default:
        return 0u;
    }
}

uint32_t g7r_depth_probe_expected_z32f(uint32_t pass, uint32_t x, uint32_t y)
{
    int a = g7r_depth_probe_in_tri_a(x, y);
    int b = g7r_depth_probe_in_tri_b(x, y);

    switch (pass) {
    case G7R_DEPTH_PROBE_PASS_LESS:
        if (a)
            return G7R_DEPTH_F32_QUARTER;
        if (b)
            return G7R_DEPTH_F32_3QTR;
        return G7R_DEPTH_F32_ONE;

    case G7R_DEPTH_PROBE_PASS_ALWAYS:
    case G7R_DEPTH_PROBE_PASS_ZLOAD:
        if (b)
            return G7R_DEPTH_F32_3QTR;
        if (a)
            return G7R_DEPTH_F32_QUARTER;
        return G7R_DEPTH_F32_ONE;

    default:
        return 0u;
    }
}

static void set_vertex(struct g7_render_vertex *v,
                       uint32_t x, uint32_t y, uint32_t z, uint32_t w,
                       uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
    v->pos_bits[0] = x;
    v->pos_bits[1] = y;
    v->pos_bits[2] = z;
    v->pos_bits[3] = w;
    v->color_bits[0] = r;
    v->color_bits[1] = g;
    v->color_bits[2] = b;
    v->color_bits[3] = a;
}

int g7r_depth_probe_build_pass(uint32_t pass,
                               struct g7_depth_probe_pass_data *out)
{
    if (out == NULL || pass >= G7R_DEPTH_PROBE_PASS_COUNT)
        return 0;

    memset(out, 0, sizeof(*out));

    out->frame.width = G7R_DEPTH_PROBE_WIDTH;
    out->frame.height = G7R_DEPTH_PROBE_HEIGHT;
    out->frame.stride_B = G7R_DEPTH_PROBE_STRIDE_B;
    out->frame.pixel_format = G7R_FMT_BGRA8_UNORM;
    out->frame.clear_rgba_bits[0] = NDC_ZERO;
    out->frame.clear_rgba_bits[1] = NDC_ZERO;
    out->frame.clear_rgba_bits[2] = NDC_POS_100;
    out->frame.clear_rgba_bits[3] = NDC_POS_100;
    out->frame.vertices = out->vertices;
    out->frame.draws = out->draws;
    out->frame.no_vertex_clustering = 1u;
    out->frame.depth.enable = 1u;

    if (pass == G7R_DEPTH_PROBE_PASS_LESS || pass == G7R_DEPTH_PROBE_PASS_ALWAYS) {
        uint32_t cmp = (pass == G7R_DEPTH_PROBE_PASS_LESS)
                           ? G7R_DEPTH_CMP_LESS
                           : G7R_DEPTH_CMP_ALWAYS;

        set_vertex(&out->vertices[0], NDC_NEG_075, NDC_NEG_075, G7R_DEPTH_F32_QUARTER, NDC_POS_100,
                   NDC_POS_100, NDC_ZERO, NDC_ZERO, NDC_POS_100);
        set_vertex(&out->vertices[1], NDC_POS_075, NDC_NEG_075, G7R_DEPTH_F32_QUARTER, NDC_POS_100,
                   NDC_POS_100, NDC_ZERO, NDC_ZERO, NDC_POS_100);
        set_vertex(&out->vertices[2], NDC_ZERO,    NDC_POS_075, G7R_DEPTH_F32_QUARTER, NDC_POS_100,
                   NDC_POS_100, NDC_ZERO, NDC_ZERO, NDC_POS_100);

        set_vertex(&out->vertices[3], NDC_NEG_075, NDC_POS_075, G7R_DEPTH_F32_3QTR, NDC_POS_100,
                   NDC_ZERO, NDC_POS_100, NDC_ZERO, NDC_POS_100);
        set_vertex(&out->vertices[4], NDC_POS_075, NDC_POS_075, G7R_DEPTH_F32_3QTR, NDC_POS_100,
                   NDC_ZERO, NDC_POS_100, NDC_ZERO, NDC_POS_100);
        set_vertex(&out->vertices[5], NDC_ZERO,    NDC_NEG_075, G7R_DEPTH_F32_3QTR, NDC_POS_100,
                   NDC_ZERO, NDC_POS_100, NDC_ZERO, NDC_POS_100);

        out->draws[0].primitive = G7R_PRIM_TRIANGLES;
        out->draws[0].vertex_start = 0u;
        out->draws[0].vertex_count = 3u;
        out->draws[0].instance_count = 1u;
        out->draws[0].depth.test_enable = 1u;
        out->draws[0].depth.write_enable = 1u;
        out->draws[0].depth.compare = cmp;

        out->draws[1].primitive = G7R_PRIM_TRIANGLES;
        out->draws[1].vertex_start = 3u;
        out->draws[1].vertex_count = 3u;
        out->draws[1].instance_count = 1u;
        out->draws[1].depth.test_enable = 1u;
        out->draws[1].depth.write_enable = 1u;
        out->draws[1].depth.compare = cmp;

        out->frame.vertex_count = 6u;
        out->frame.draw_count = 2u;
        out->frame.depth.load_enable = 0u;
        out->frame.depth.store_enable = 1u;
        out->frame.depth.clear_bits = G7R_DEPTH_F32_ONE;
        return 1;
    }

    set_vertex(&out->vertices[0], NDC_NEG_100, NDC_NEG_100, G7R_DEPTH_F32_HALF, NDC_POS_100,
               NDC_POS_100, NDC_POS_100, NDC_ZERO, NDC_POS_100);
    set_vertex(&out->vertices[1], NDC_POS_300, NDC_NEG_100, G7R_DEPTH_F32_HALF, NDC_POS_100,
               NDC_POS_100, NDC_POS_100, NDC_ZERO, NDC_POS_100);
    set_vertex(&out->vertices[2], NDC_NEG_100, NDC_POS_300, G7R_DEPTH_F32_HALF, NDC_POS_100,
               NDC_POS_100, NDC_POS_100, NDC_ZERO, NDC_POS_100);

    out->draws[0].primitive = G7R_PRIM_TRIANGLES;
    out->draws[0].vertex_start = 0u;
    out->draws[0].vertex_count = 3u;
    out->draws[0].instance_count = 1u;
    out->draws[0].depth.test_enable = 1u;
    out->draws[0].depth.write_enable = 0u;
    out->draws[0].depth.compare = G7R_DEPTH_CMP_LESS;

    out->frame.vertex_count = 3u;
    out->frame.draw_count = 1u;
    out->frame.depth.load_enable = 1u;
    out->frame.depth.store_enable = 0u;
    out->frame.depth.clear_bits = G7R_DEPTH_F32_ZERO;
    return 1;
}

int g7r_depth_probe_verify_pass(uint32_t pass,
                                const volatile uint32_t *color_cpu,
                                const volatile uint8_t *depth_cpu,
                                uint32_t check_depth,
                                struct g7_depth_probe_check *out)
{
    struct g7_depth_probe_check res;
    uint32_t x, y;

    if (color_cpu == NULL || pass >= G7R_DEPTH_PROBE_PASS_COUNT)
        return 0;
    if (check_depth && depth_cpu == NULL)
        return 0;

    memset(&res, 0, sizeof(res));

    for (y = 0u; y < G7R_DEPTH_PROBE_HEIGHT; ++y) {
        for (x = 0u; x < G7R_DEPTH_PROBE_WIDTH; ++x) {
            uint32_t got_c = color_cpu[y * G7R_DEPTH_PROBE_WIDTH + x];
            uint32_t want_c = g7r_depth_probe_expected_color(pass, x, y);
            if (got_c != want_c)
                res.wrong_color++;

            if (check_depth) {
                uint64_t z_off = 0u;
                uint32_t got_z = 0u;
                uint32_t want_z = g7r_depth_probe_expected_z32f(pass, x, y);
                if (!g7r_depth_tiled_z32f_offset_B(G7R_DEPTH_PROBE_WIDTH,
                                                   G7R_DEPTH_PROBE_HEIGHT,
                                                   x, y, &z_off))
                    return 0;
                got_z = read_le32_vol(depth_cpu + z_off);
                if (got_z != want_z)
                    res.wrong_depth++;
            }
        }
    }

    res.sample_overlap_color   = color_cpu[64u * G7R_DEPTH_PROBE_WIDTH + 64u];
    res.sample_near_only_color = color_cpu[20u * G7R_DEPTH_PROBE_WIDTH + 24u];
    res.sample_far_only_color  = color_cpu[108u * G7R_DEPTH_PROBE_WIDTH + 24u];
    res.sample_bg_color        = color_cpu[0u];

    if (depth_cpu != NULL) {
        uint64_t off = 0u;
        if (g7r_depth_tiled_z32f_offset_B(G7R_DEPTH_PROBE_WIDTH, G7R_DEPTH_PROBE_HEIGHT,
                                          64u, 64u, &off))
            res.sample_overlap_z = read_le32_vol(depth_cpu + off);
        if (g7r_depth_tiled_z32f_offset_B(G7R_DEPTH_PROBE_WIDTH, G7R_DEPTH_PROBE_HEIGHT,
                                          24u, 20u, &off))
            res.sample_near_only_z = read_le32_vol(depth_cpu + off);
        if (g7r_depth_tiled_z32f_offset_B(G7R_DEPTH_PROBE_WIDTH, G7R_DEPTH_PROBE_HEIGHT,
                                          24u, 108u, &off))
            res.sample_far_only_z = read_le32_vol(depth_cpu + off);
        if (g7r_depth_tiled_z32f_offset_B(G7R_DEPTH_PROBE_WIDTH, G7R_DEPTH_PROBE_HEIGHT,
                                          0u, 0u, &off))
            res.sample_bg_z = read_le32_vol(depth_cpu + off);
    }

    if (out != NULL)
        *out = res;
    return (res.wrong_color == 0u && res.wrong_depth == 0u) ? 1 : 0;
}
