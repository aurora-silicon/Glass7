/* SPDX-License-Identifier: MIT
 * BSP-only TA + fragment submission. The guest supplies no memory locations.
 * The readback is two-color lossless compression, never a CPU rasterizer. */
#include "../../../drivers/graphics/wddm/triangle.h"
static volatile const uint32_t *triangle_out;

/* Encode a bounded rational as binary32 without enabling FP in firmware.
 * Position inputs are exact powers-of-two fractions. Color quantization
 * error is much less than one UNORM8 step. */
static uint32_t triangle_ratio(int32_t n, uint32_t d)
{
    if (!n) return 0;
    uint32_t sign = n < 0 ? UINT32_C(0x80000000) : 0;
    uint32_t a = n < 0 ? (uint32_t)-n : (uint32_t)n;
    uint32_t exp = 127;
    while (a < d) {
        a <<= 1;
        exp--;
    }
    uint32_t mantissa = (uint32_t)((((uint64_t)a << 23) + d / 2) / d);
    return sign | (((exp - 1u) << 23) + mantissa);
}

int g7_agx_triangle(G7_TRIANGLE *t)
{
    static uint32_t next = 1;
    struct g7_render_submit_status st;
    const uint32_t one = UINT32_C(0x3f800000);
    static struct g7_render_vertex vertices[3u * G7_TRI_BATCH];
    if (!t || t->cmd.magic != G7_TRI_ID || !t->cmd.count || t->cmd.count > G7_TRI_BATCH)
        return -1;
    const uint32_t n = 3u * t->cmd.count;
    const struct g7_render_draw draw = {
        .primitive = G7R_PRIM_TRIANGLES, .vertex_count = n, .instance_count = 1u
    };
    const struct g7_render_frame f = {
        .width = 128u, .height = 128u, .stride_B = 512u,
        .pixel_format = G7R_FMT_BGRA8_UNORM,
        .vertices = vertices, .vertex_count = n, .draws = &draw, .draw_count = 1u,
        .no_vertex_clustering = 1u
    };
    if (!triangle_out || !pool.active || pool.fault || !gpu.running ||
        t->cmd.sequence != next || next > G7_TRI_MAX_FENCES || (t->cmd.color >> 24) != 255u)
        return -1;
    for (unsigned i = 0; i < n; i++) {
        uint32_t xy = t->cmd.xy[i];
        if (!G7_TRI_XY_OK(xy)) return -1;
        vertices[i] = (struct g7_render_vertex){
            {triangle_ratio((int32_t)(xy & 65535u) - 1024, 1024),
             triangle_ratio((int32_t)(xy >> 16) - 1024, 1024), 0x3f000000u, one},
            {triangle_ratio((t->cmd.color >> 16) & 255, 255),
             triangle_ratio((t->cmd.color >> 8) & 255, 255),
             triangle_ratio(t->cmd.color & 255, 255), one}
        };
    }
    /* The first two tags are reserved for the preflight draws. */
    int rc = g7_render_submit_frame(&f, next + 2u);
    g7_render_submit_get_status(&st);
    if (rc || st.faulted || pool.fault || st.retirements != next + 2u) {
        g7_agx_log("tri-fault", (uint32_t)rc, st.retirements, (uint32_t)st.last_upstream_status);
        return -2;
    }
    barrier(NULL);
    uint32_t count = 0, hash = 2166136261u;
    for (unsigned i = 0; i < G7_TRI_WORDS; i++) {
        uint32_t word = 0;
        for (unsigned b = 0; b < 32u; b++) {
            uint32_t pix = triangle_out[i * 32u + b];
            if (pix == 0) continue;
            if (pix != t->cmd.color) {
                g7_agx_log("tri-color", i * 32u + b, pix, t->cmd.color);
                return -3;
            }
            word |= 1u << b;
            count++;
        }
        t->mask[i] = word;
        hash = (hash ^ word) * 16777619u;
    }
    g7_agx_log("tri-retired", next, st.retirements, st.last_elapsed_us);
    g7_agx_log("tri-result", t->cmd.color, count, hash);
    next++;
    return 0;
}
