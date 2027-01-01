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

#ifdef G7_PINNED_SM2
#include "../../../tools/agx-shaders/g7_agx_shader_abi.h"
_Static_assert(G7S_VS_CONST_GPU_VA == UINT64_C(0x4000000400) &&
               G7S_PS_CONST_GPU_VA == UINT64_C(0x4000000600), "SM2 constant ABI mismatch");
/* Fixed GPU VAs from the pinned compiler manifest. The BSP owns this
 * mapping until power-off. submit_frame cleans DATA before the kick and
 * waits for retirement before another job can change either c0. */
static uint8_t *triangle_data;
static void triangle_uniforms(uint32_t sm2, uint32_t add)
{
    uint32_t *vs = (uint32_t *)(triangle_data + G7S_VS_CONST_OFF);
    uint32_t *ps = (uint32_t *)(triangle_data + G7S_PS_CONST_OFF);
    vs[0] = sm2 ? triangle_ratio(G7_TRI_SCALE_X(sm2), 256) : 0x3f800000u;
    vs[1] = sm2 ? triangle_ratio(G7_TRI_SCALE_Y(sm2), 256) : 0x3f800000u;
    vs[2] = vs[3] = 0x3f800000u;
    ps[0] = triangle_ratio((add >> 16) & 255u, 256);
    ps[1] = triangle_ratio((add >> 8) & 255u, 256);
    ps[2] = triangle_ratio(add & 255u, 256);
    ps[3] = 0;
}
#endif

int g7_agx_triangle(G7_TRIANGLE *t)
{
    static uint32_t next = 1;
    struct g7_render_submit_status st;
    const uint32_t one = UINT32_C(0x3f800000);
    static struct g7_render_vertex vertices[3u * G7_TRI_BATCH];
    if (!t || t->cmd.magic != G7_TRI_ID || !t->cmd.count || t->cmd.count > G7_TRI_BATCH)
        return -1;
    if (!G7_TRI_PROGRAM_OK(&t->cmd)) return -1;
    const uint32_t sm2 = t->cmd.program;
#ifdef G7_PINNED_SM2
    if (!triangle_data) return -1;
#else
    if (sm2) return -1;
#endif
    const uint32_t color = sm2 ? t->cmd.diffuse : t->cmd.color;
    const uint32_t divisor = sm2 ? 256u : 255u;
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
        int32_t y = (int32_t)(xy >> 16) - 1024;
#ifdef G7_PINNED_SM2
        /* The pinned vertex shader flips clip Y. Only legacy draws
         * arrive in screen coordinates and need that flip cancelled. */
        if (!sm2) y = -y;
#endif
        vertices[i] = (struct g7_render_vertex){
            {triangle_ratio((int32_t)(xy & 65535u) - 1024, 1024),
             triangle_ratio(y, 1024), sm2 ? 0 : 0x3f000000u, one},
            {triangle_ratio((color >> 16) & 255, divisor),
             triangle_ratio((color >> 8) & 255, divisor),
             triangle_ratio(color & 255, divisor), one}
        };
    }
#ifdef G7_PINNED_SM2
    triangle_uniforms(sm2, t->cmd.add);
#endif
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
    if (sm2) {
        g7_agx_log("sm2-draw", next, t->cmd.diffuse, t->cmd.add);
        if (sm2 != G7_TRI_SM2)
            g7_agx_log("sm2-scale", next, G7_TRI_SCALE_X(sm2), G7_TRI_SCALE_Y(sm2));
        g7_agx_log("sm2-input", next, n, g7_tri_input_hash(&t->cmd));
    }
    next++;
    return 0;
}
