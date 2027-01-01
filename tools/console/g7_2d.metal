// SPDX-License-Identifier: MIT
// Host macOS Metal 2D/Quad/Blur8 compute kernels — exact 1:1 twin of the
// native G15C AGX3B compute shaders (g7_2d_blt.comp, g7_2d_quad.comp,
// g7_2d_blur8.comp) consuming the identical accel2d_abi.h GPU descriptors.

#include <metal_stdlib>
using namespace metal;

struct G7_2D_GPU_BLT_DESC {
    uint64_t self_va;
    uint64_t src_va;
    uint64_t dst_va;
    uint32_t src_w;
    uint32_t src_h;
    uint32_t src_pitch_px;
    uint32_t dst_w;
    uint32_t dst_h;
    uint32_t dst_pitch_px;
    int32_t  clip_x0;
    int32_t  clip_y0;
    uint32_t disp_w;
    uint32_t disp_h;
    int32_t  src_x0;
    int32_t  src_y0;
    int32_t  dst_x0;
    int32_t  dst_y0;
    uint32_t sw;
    uint32_t sh;
    uint32_t dw;
    uint32_t dh;
    uint32_t flags;
    uint32_t pad[3];
};

struct G7_2D_GPU_QUAD_DESC {
    uint64_t self_va;
    uint64_t src_va;
    uint64_t dst_va;
    uint32_t src_w;
    uint32_t src_h;
    uint32_t src_pitch_px;
    uint32_t dst_w;
    uint32_t dst_h;
    uint32_t dst_pitch_px;
    int32_t  clip_x0;
    int32_t  clip_y0;
    uint32_t disp_w;
    uint32_t disp_h;
    uint32_t v0_bits[4];
    uint32_t v1_bits[4];
    uint32_t v2_bits[4];
    uint32_t const_argb;
    uint32_t border_argb;
    uint32_t flags;
    uint32_t mode_pack;
    uint32_t mr;
    uint32_t mg;
    uint32_t mb;
    uint32_t ma;
    int32_t  force_a;
    uint32_t blend;
    uint32_t pad[2];
};

struct G7_2D_GPU_BLUR8_DESC {
    uint64_t self_va;
    uint64_t src_va;
    uint64_t dst_va;
    uint32_t src_w;
    uint32_t src_h;
    uint32_t src_pitch_px;
    uint32_t dst_w;
    uint32_t dst_h;
    uint32_t dst_pitch_px;
    int32_t  clip_x0;
    int32_t  clip_y0;
    uint32_t disp_w;
    uint32_t disp_h;
    int32_t  dst_x0;
    int32_t  dst_y0;
    uint32_t flags;
    uint32_t border_argb;
    int32_t  force_a;
    uint32_t blend;
    uint32_t uv_base_bits[2];
    uint32_t du_dx_bits;
    uint32_t dv_dy_bits;
    uint32_t du_dy_bits;
    uint32_t dv_dx_bits;
    uint32_t tap_du_bits[8];
    uint32_t tap_dv_bits[8];
    uint32_t tap_weight_bits[8][4];
    uint32_t const_add_bits[4];
};

static_assert(sizeof(G7_2D_GPU_BLT_DESC) == 112u, "G7_2D_GPU_BLT_DESC size mismatch");
static_assert(sizeof(G7_2D_GPU_QUAD_DESC) == 160u, "G7_2D_GPU_QUAD_DESC size mismatch");
static_assert(sizeof(G7_2D_GPU_BLUR8_DESC) == 320u, "G7_2D_GPU_BLUR8_DESC size mismatch");

constant uint BLT_FLAG_LINEAR       = 1u << 0u;
constant uint BLT_FLAG_MIRROR_X     = 1u << 1u;
constant uint BLT_FLAG_MIRROR_Y     = 1u << 2u;
constant uint BLT_FLAG_SRC_XRGB     = 1u << 3u;
constant uint BLT_FLAG_DST_XRGB     = 1u << 4u;
constant uint BLT_FLAG_FORCE_OPAQUE = 1u << 5u;

constant uint QUAD_FLAG_IS_RECT     = 1u << 0u;
constant uint QUAD_FLAG_SRC_XRGB    = 1u << 1u;
constant uint QUAD_FLAG_DST_XRGB    = 1u << 2u;

constant uint QUAD_MODE_SOLID       = 0u;
constant uint QUAD_MODE_TEX_MUL     = 2u;

constant uint BLUR_FLAG_SRC_XRGB    = 1u << 0u;
constant uint BLUR_FLAG_DST_XRGB    = 1u << 1u;
constant uint BLUR_FLAG_ADDR_U_WRAP = 1u << 2u;
constant uint BLUR_FLAG_ADDR_V_WRAP = 1u << 3u;

constant uint BLEND_OPAQUE          = 0u;
constant uint BLEND_STRAIGHT        = 2u;

static inline uint div255_2x8(uint rb) {
    rb += 0x00800080u;
    return ((rb + ((rb >> 8u) & 0x00FF00FFu)) >> 8u) & 0x00FF00FFu;
}

static inline uint add_sat_2x8(uint a, uint b) {
    uint sum = a + b;
    uint ov = sum & 0x01000100u;
    return (sum | (ov - (ov >> 8u))) & 0x00FF00FFu;
}

static inline uint bilinear_argb(uint p00, uint p10, uint p01, uint p11, uint ix, uint iy) {
    uint omx = 256u - ix;
    uint omy = 256u - iy;
    uint top_rb = (((p00 & 0x00FF00FFu) * omx + (p10 & 0x00FF00FFu) * ix + 0x00800080u) >> 8u) & 0x00FF00FFu;
    uint bot_rb = (((p01 & 0x00FF00FFu) * omx + (p11 & 0x00FF00FFu) * ix + 0x00800080u) >> 8u) & 0x00FF00FFu;
    uint res_rb = ((top_rb * omy + bot_rb * iy + 0x00800080u) >> 8u) & 0x00FF00FFu;
    uint top_ag = ((((p00 >> 8u) & 0x00FF00FFu) * omx + ((p10 >> 8u) & 0x00FF00FFu) * ix + 0x00800080u) >> 8u) & 0x00FF00FFu;
    uint bot_ag = ((((p01 >> 8u) & 0x00FF00FFu) * omx + ((p11 >> 8u) & 0x00FF00FFu) * ix + 0x00800080u) >> 8u) & 0x00FF00FFu;
    uint res_ag = ((top_ag * omy + bot_ag * iy + 0x00800080u) >> 8u) & 0x00FF00FFu;
    return res_rb | (res_ag << 8u);
}

static inline float edge_canon(float2 a, float2 b, float2 p) {
    bool swap_ab = (b.y < a.y) || (b.y == a.y && b.x < a.x);
    float2 lo = swap_ab ? b : a;
    float2 hi = swap_ab ? a : b;
    float raw = (hi.x - lo.x) * (p.y - lo.y) - (hi.y - lo.y) * (p.x - lo.x);
    return swap_ab ? -raw : raw;
}

static inline bool edge_is_top_left(float2 a, float2 b) {
    return (b.y < a.y) || (b.y == a.y && b.x > a.x);
}

static inline bool wrap_or_clamp_coord(thread float &c, uint addr_mode) {
    if ((as_type<uint>(c) & 0x7F800000u) == 0x7F800000u) {
        return false;
    }
    if (!(c >= 0.0f && c <= 1.0f)) {
        if (addr_mode == 0u) {
            c = (c < 0.0f) ? 0.0f : 1.0f;
        } else if (c >= 16777216.0f || c <= -16777216.0f) {
            c = 0.0f;
        } else {
            c = c - floor(c);
            if (c < 0.0f || c >= 1.0f) {
                c = 0.0f;
            }
        }
    } else if (c == 1.0f && addr_mode != 0u) {
        c = 0.0f;
    }
    return true;
}

static inline void blt_linear_axis(uint dst_idx, uint dst_len, uint src_len, bool mirror,
                                   thread uint &i0, thread uint &i1, thread uint &w) {
    uint idx = mirror ? (dst_len - 1u - dst_idx) : dst_idx;
    uint lhs = (2u * idx + 1u) * src_len;
    uint den = 2u * dst_len;
    if (src_len <= 1u || lhs <= dst_len) {
        i0 = 0u;
        i1 = 0u;
        w = 0u;
        return;
    }
    uint num = lhs - dst_len;
    uint max_num = (src_len - 1u) * den;
    if (num >= max_num) {
        i0 = src_len - 1u;
        i1 = src_len - 1u;
        w = 0u;
        return;
    }
    i0 = num / den;
    uint rem = num - i0 * den;
    i1 = i0 + 1u;
    w = (rem * 256u + dst_len) / den;
    if (w > 256u) {
        w = 256u;
    }
}

kernel void g7_2d_blt(device const uint *src [[buffer(0)]],
                      device uint *dst [[buffer(1)]],
                      constant G7_2D_GPU_BLT_DESC &d [[buffer(2)]],
                      uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= d.disp_w || gid.y >= d.disp_h ||
        d.sw == 0u || d.sh == 0u || d.dw == 0u || d.dh == 0u) {
        return;
    }

    int px = d.clip_x0 + int(gid.x);
    int py = d.clip_y0 + int(gid.y);
    uint ox = uint(px - d.dst_x0);
    uint oy = uint(py - d.dst_y0);

    bool mirror_x = (d.flags & BLT_FLAG_MIRROR_X) != 0u;
    bool mirror_y = (d.flags & BLT_FLAG_MIRROR_Y) != 0u;
    bool do_linear = ((d.flags & BLT_FLAG_LINEAR) != 0u) && (d.sw != d.dw || d.sh != d.dh);
    uint alpha_or = ((d.flags & (BLT_FLAG_SRC_XRGB | BLT_FLAG_DST_XRGB | BLT_FLAG_FORCE_OPAQUE)) != 0u)
                        ? 0xFF000000u : 0u;

    uint out_px;
    if (!do_linear) {
        uint ux = (ox * d.sw) / d.dw;
        uint uy = (oy * d.sh) / d.dh;
        if (mirror_x) ux = d.sw - 1u - ux;
        if (mirror_y) uy = d.sh - 1u - uy;
        uint sx = uint(d.src_x0) + ux;
        uint sy = uint(d.src_y0) + uy;
        out_px = src[sy * d.src_pitch_px + sx] | alpha_or;
    } else {
        uint x0, x1, wx;
        uint y0, y1, wy;
        blt_linear_axis(ox, d.dw, d.sw, mirror_x, x0, x1, wx);
        blt_linear_axis(oy, d.dh, d.sh, mirror_y, y0, y1, wy);

        uint sx0 = uint(d.src_x0) + x0;
        uint sx1 = uint(d.src_x0) + x1;
        uint sy0 = uint(d.src_y0) + y0;
        uint sy1 = uint(d.src_y0) + y1;

        uint row0 = sy0 * d.src_pitch_px;
        uint row1 = sy1 * d.src_pitch_px;
        uint p00 = src[row0 + sx0];
        uint p10 = src[row0 + sx1];
        uint p01 = src[row1 + sx0];
        uint p11 = src[row1 + sx1];

        uint iwx = 256u - wx;
        uint iwy = 256u - wy;

        uint b0 = (p00 & 0xFFu) * iwx + (p10 & 0xFFu) * wx;
        uint b1 = (p01 & 0xFFu) * iwx + (p11 & 0xFFu) * wx;
        uint g0 = ((p00 >> 8u) & 0xFFu) * iwx + ((p10 >> 8u) & 0xFFu) * wx;
        uint g1 = ((p01 >> 8u) & 0xFFu) * iwx + ((p11 >> 8u) & 0xFFu) * wx;
        uint r0 = ((p00 >> 16u) & 0xFFu) * iwx + ((p10 >> 16u) & 0xFFu) * wx;
        uint r1 = ((p01 >> 16u) & 0xFFu) * iwx + ((p11 >> 16u) & 0xFFu) * wx;
        uint a0 = (p00 >> 24u) * iwx + (p10 >> 24u) * wx;
        uint a1 = (p01 >> 24u) * iwx + (p11 >> 24u) * wx;

        uint ob  = (b0 * iwy + b1 * wy + 32768u) >> 16u;
        uint og  = (g0 * iwy + g1 * wy + 32768u) >> 16u;
        uint or_ = (r0 * iwy + r1 * wy + 32768u) >> 16u;
        uint oa  = (a0 * iwy + a1 * wy + 32768u) >> 16u;

        out_px = ((oa << 24u) | (or_ << 16u) | (og << 8u) | ob) | alpha_or;
    }

    dst[uint(py) * d.dst_pitch_px + uint(px)] = out_px;
}

kernel void g7_2d_quad(device const uint *src [[buffer(0)]],
                       device uint *dst [[buffer(1)]],
                       constant G7_2D_GPU_QUAD_DESC &d [[buffer(2)]],
                       uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= d.disp_w || gid.y >= d.disp_h) {
        return;
    }

    float4 v0 = float4(as_type<float>(d.v0_bits[0]), as_type<float>(d.v0_bits[1]),
                       as_type<float>(d.v0_bits[2]), as_type<float>(d.v0_bits[3]));
    float4 v1 = float4(as_type<float>(d.v1_bits[0]), as_type<float>(d.v1_bits[1]),
                       as_type<float>(d.v1_bits[2]), as_type<float>(d.v1_bits[3]));
    float4 v2 = float4(as_type<float>(d.v2_bits[0]), as_type<float>(d.v2_bits[1]),
                       as_type<float>(d.v2_bits[2]), as_type<float>(d.v2_bits[3]));

    uint mode     = d.mode_pack & 0xFFu;
    uint filter_m = (d.mode_pack >> 8u) & 0xFFu;
    uint addr_u   = (d.mode_pack >> 16u) & 0xFFu;
    uint addr_v   = (d.mode_pack >> 24u) & 0xFFu;

    bool is_rect     = (d.flags & QUAD_FLAG_IS_RECT) != 0u;
    bool src_is_xrgb = (d.flags & QUAD_FLAG_SRC_XRGB) != 0u;
    bool dst_is_xrgb = (d.flags & QUAD_FLAG_DST_XRGB) != 0u;

    int px = d.clip_x0 + int(gid.x);
    int py = d.clip_y0 + int(gid.y);
    float2 p = float2(float(px), float(py));

    float u = 0.0f;
    float v = 0.0f;

    if (is_rect) {
        float rx0 = v0.x;
        float ry0 = v0.y;
        float rx1 = v1.x;
        float ry1 = v2.y;
        if (rx1 <= rx0 || ry1 <= ry0 ||
            p.x < rx0 || p.x >= rx1 || p.y < ry0 || p.y >= ry1) {
            return;
        }
        float s = (p.x - rx0) / (rx1 - rx0);
        float t = (p.y - ry0) / (ry1 - ry0);
        u = v0.z + (v1.z - v0.z) * s + (v2.z - v0.z) * t;
        v = v0.w + (v1.w - v0.w) * s + (v2.w - v0.w) * t;
    } else {
        float area2 = (v1.x - v0.x) * (v2.y - v0.y) - (v1.y - v0.y) * (v2.x - v0.x);
        if (area2 == 0.0f) {
            return;
        }
        if (area2 < 0.0f) {
            float4 tmp = v1;
            v1 = v2;
            v2 = tmp;
            area2 = -area2;
        }
        bool tl0 = edge_is_top_left(v1.xy, v2.xy);
        bool tl1 = edge_is_top_left(v2.xy, v0.xy);
        bool tl2 = edge_is_top_left(v0.xy, v1.xy);

        float e0 = edge_canon(v1.xy, v2.xy, p);
        float e1 = edge_canon(v2.xy, v0.xy, p);
        float e2 = edge_canon(v0.xy, v1.xy, p);

        if ((e0 < 0.0f || (e0 == 0.0f && !tl0)) ||
            (e1 < 0.0f || (e1 == 0.0f && !tl1)) ||
            (e2 < 0.0f || (e2 == 0.0f && !tl2))) {
            return;
        }

        float inv_area = 1.0f / area2;
        float w1 = e1 * inv_area;
        float w2 = e2 * inv_area;
        u = v0.z + (v1.z - v0.z) * w1 + (v2.z - v0.z) * w2;
        v = v0.w + (v1.w - v0.w) * w1 + (v2.w - v0.w) * w2;
    }

    uint src_px = d.const_argb;
    if (mode != QUAD_MODE_SOLID) {
        if (d.src_w == 0u || d.src_h == 0u) {
            return;
        }
        if (!wrap_or_clamp_coord(u, addr_u) || !wrap_or_clamp_coord(v, addr_v)) {
            src_px = d.border_argb;
        } else {
            if (filter_m == 0u) {
                int tx = int(u * float(d.src_w));
                int ty = int(v * float(d.src_h));
                tx = clamp(tx, 0, int(d.src_w) - 1);
                ty = clamp(ty, 0, int(d.src_h) - 1);
                src_px = src[uint(ty) * d.src_pitch_px + uint(tx)];
            } else {
                float fx = u * float(d.src_w) - 0.5f;
                float fy = v * float(d.src_h) - 0.5f;
                int x0 = int(floor(fx));
                int y0 = int(floor(fy));
                float wx = clamp(fx - float(x0), 0.0f, 1.0f);
                float wy = clamp(fy - float(y0), 0.0f, 1.0f);
                int x1;
                int y1;
                if (addr_u == 0u) {
                    x1 = clamp(x0 + 1, 0, int(d.src_w) - 1);
                    x0 = clamp(x0, 0, int(d.src_w) - 1);
                } else {
                    if (x0 < 0) x0 = int(d.src_w) - 1;
                    else if (x0 >= int(d.src_w)) x0 = 0;
                    x1 = (x0 + 1 < int(d.src_w)) ? (x0 + 1) : 0;
                }
                if (addr_v == 0u) {
                    y1 = clamp(y0 + 1, 0, int(d.src_h) - 1);
                    y0 = clamp(y0, 0, int(d.src_h) - 1);
                } else {
                    if (y0 < 0) y0 = int(d.src_h) - 1;
                    else if (y0 >= int(d.src_h)) y0 = 0;
                    y1 = (y0 + 1 < int(d.src_h)) ? (y0 + 1) : 0;
                }
                uint row0 = uint(y0) * d.src_pitch_px;
                uint row1 = uint(y1) * d.src_pitch_px;
                uint p00 = src[row0 + uint(x0)];
                uint p10 = src[row0 + uint(x1)];
                uint p01 = src[row1 + uint(x0)];
                uint p11 = src[row1 + uint(x1)];
                uint ix = uint(wx * 256.0f + 0.5f);
                uint iy = uint(wy * 256.0f + 0.5f);
                src_px = bilinear_argb(p00, p10, p01, p11, ix, iy);
            }
            if (src_is_xrgb) {
                src_px |= 0xFF000000u;
            }
        }
    }

    uint eff_mr = (mode == QUAD_MODE_TEX_MUL) ? d.mr : 256u;
    uint eff_mg = (mode == QUAD_MODE_TEX_MUL) ? d.mg : 256u;
    uint eff_mb = (mode == QUAD_MODE_TEX_MUL) ? d.mb : 256u;
    uint eff_ma = (mode == QUAD_MODE_TEX_MUL) ? d.ma : 256u;
    {
        uint r = (((src_px >> 16u) & 0xFFu) * eff_mr + 128u) >> 8u;
        uint g = (((src_px >>  8u) & 0xFFu) * eff_mg + 128u) >> 8u;
        uint b = (( src_px         & 0xFFu) * eff_mb + 128u) >> 8u;
        uint a = (((src_px >> 24u) & 0xFFu) * eff_ma + 128u) >> 8u;
        src_px = (a << 24u) | (r << 16u) | (g << 8u) | b;
    }

    if (d.force_a >= 0) {
        src_px = (src_px & 0x00FFFFFFu) | (uint(d.force_a) << 24u);
    }

    uint dst_idx = uint(py) * d.dst_pitch_px + uint(px);
    uint dp = dst[dst_idx];
    uint sa = src_px >> 24u;
    uint inv_sa = (d.blend == BLEND_OPAQUE) ? 0u : (255u - sa);
    uint s_rb = src_px & 0x00FF00FFu;
    uint s_ag = (src_px >> 8u) & 0x00FF00FFu;
    if (d.blend == BLEND_STRAIGHT) {
        s_rb = div255_2x8(s_rb * sa);
        s_ag = div255_2x8(s_ag * sa);
    }
    uint d_rb = div255_2x8((dp & 0x00FF00FFu) * inv_sa);
    uint d_ag = div255_2x8(((dp >> 8u) & 0x00FF00FFu) * inv_sa);
    uint out_rb = add_sat_2x8(s_rb, d_rb);
    uint out_ag = add_sat_2x8(s_ag, d_ag);
    uint out_px = out_rb | (out_ag << 8u);
    if (dst_is_xrgb) {
        out_px |= 0xFF000000u;
    }

    dst[dst_idx] = out_px;
}

static inline float4 sample_tap_rgba(device const uint *src,
                                     uint src_w, uint src_h, uint src_pitch_px,
                                     float u, float v, uint addr_u, uint addr_v,
                                     bool src_is_xrgb, uint border_argb) {
    uint px;
    if (!wrap_or_clamp_coord(u, addr_u) || !wrap_or_clamp_coord(v, addr_v)) {
        px = border_argb;
    } else {
        float fx = u * float(src_w) - 0.5f;
        float fy = v * float(src_h) - 0.5f;
        int x0 = int(floor(fx));
        int y0 = int(floor(fy));
        float wx = clamp(fx - float(x0), 0.0f, 1.0f);
        float wy = clamp(fy - float(y0), 0.0f, 1.0f);
        int x1;
        int y1;
        if (addr_u == 0u) {
            x1 = clamp(x0 + 1, 0, int(src_w) - 1);
            x0 = clamp(x0, 0, int(src_w) - 1);
        } else {
            if (x0 < 0) x0 = int(src_w) - 1;
            else if (x0 >= int(src_w)) x0 = 0;
            x1 = (x0 + 1 < int(src_w)) ? (x0 + 1) : 0;
        }
        if (addr_v == 0u) {
            y1 = clamp(y0 + 1, 0, int(src_h) - 1);
            y0 = clamp(y0, 0, int(src_h) - 1);
        } else {
            if (y0 < 0) y0 = int(src_h) - 1;
            else if (y0 >= int(src_h)) y0 = 0;
            y1 = (y0 + 1 < int(src_h)) ? (y0 + 1) : 0;
        }
        uint row0 = uint(y0) * src_pitch_px;
        uint row1 = uint(y1) * src_pitch_px;
        uint p00 = src[row0 + uint(x0)];
        uint p10 = src[row0 + uint(x1)];
        uint p01 = src[row1 + uint(x0)];
        uint p11 = src[row1 + uint(x1)];
        uint ix = uint(wx * 256.0f + 0.5f);
        uint iy = uint(wy * 256.0f + 0.5f);
        px = bilinear_argb(p00, p10, p01, p11, ix, iy);
        if (src_is_xrgb) {
            px |= 0xFF000000u;
        }
    }
    const float inv255 = 1.0f / 255.0f;
    return float4(
        float((px >> 16u) & 255u) * inv255,
        float((px >>  8u) & 255u) * inv255,
        float( px         & 255u) * inv255,
        float( px >> 24u)         * inv255
    );
}

kernel void g7_2d_blur8(device const uint *src [[buffer(0)]],
                        device uint *dst [[buffer(1)]],
                        constant G7_2D_GPU_BLUR8_DESC &d [[buffer(2)]],
                        uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= d.disp_w || gid.y >= d.disp_h || d.src_w == 0u || d.src_h == 0u) {
        return;
    }

    bool src_is_xrgb = (d.flags & BLUR_FLAG_SRC_XRGB) != 0u;
    bool dst_is_xrgb = (d.flags & BLUR_FLAG_DST_XRGB) != 0u;
    uint addr_u = ((d.flags & BLUR_FLAG_ADDR_U_WRAP) != 0u) ? 1u : 0u;
    uint addr_v = ((d.flags & BLUR_FLAG_ADDR_V_WRAP) != 0u) ? 1u : 0u;

    int px = d.clip_x0 + int(gid.x);
    int py = d.clip_y0 + int(gid.y);
    float dx = float(px - d.dst_x0);
    float dy = float(py - d.dst_y0);

    float uv_base_x = as_type<float>(d.uv_base_bits[0]);
    float uv_base_y = as_type<float>(d.uv_base_bits[1]);
    float du_dx     = as_type<float>(d.du_dx_bits);
    float dv_dy     = as_type<float>(d.dv_dy_bits);
    float du_dy     = as_type<float>(d.du_dy_bits);
    float dv_dx     = as_type<float>(d.dv_dx_bits);

    float u0 = uv_base_x + dx * du_dx + dy * du_dy;
    float v0 = uv_base_y + dx * dv_dx + dy * dv_dy;

    float4 acc = float4(as_type<float>(d.const_add_bits[0]),
                        as_type<float>(d.const_add_bits[1]),
                        as_type<float>(d.const_add_bits[2]),
                        as_type<float>(d.const_add_bits[3]));

    for (uint t = 0u; t < 8u; ++t) {
        float tu = u0 + as_type<float>(d.tap_du_bits[t]);
        float tv = v0 + as_type<float>(d.tap_dv_bits[t]);
        float4 wt = float4(as_type<float>(d.tap_weight_bits[t][0]),
                           as_type<float>(d.tap_weight_bits[t][1]),
                           as_type<float>(d.tap_weight_bits[t][2]),
                           as_type<float>(d.tap_weight_bits[t][3]));
        acc += sample_tap_rgba(src, d.src_w, d.src_h, d.src_pitch_px,
                               tu, tv, addr_u, addr_v, src_is_xrgb, d.border_argb) * wt;
    }

    float4 sat = clamp(acc, 0.0f, 1.0f);
    uint cr = uint(sat.r * 255.0f + 0.5f);
    uint cg = uint(sat.g * 255.0f + 0.5f);
    uint cb = uint(sat.b * 255.0f + 0.5f);
    uint ca = uint(sat.a * 255.0f + 0.5f);
    uint src_px = (ca << 24u) | (cr << 16u) | (cg << 8u) | cb;
    if (d.force_a >= 0) {
        src_px = (src_px & 0x00FFFFFFu) | (uint(d.force_a) << 24u);
    }

    uint dst_idx = uint(py) * d.dst_pitch_px + uint(px);
    uint dp = dst[dst_idx];
    uint sa = src_px >> 24u;
    uint inv_sa = (d.blend == BLEND_OPAQUE) ? 0u : (255u - sa);
    uint s_rb = src_px & 0x00FF00FFu;
    uint s_ag = (src_px >> 8u) & 0x00FF00FFu;
    if (d.blend == BLEND_STRAIGHT) {
        s_rb = div255_2x8(s_rb * sa);
        s_ag = div255_2x8(s_ag * sa);
    }
    uint d_rb = div255_2x8((dp & 0x00FF00FFu) * inv_sa);
    uint d_ag = div255_2x8(((dp >> 8u) & 0x00FF00FFu) * inv_sa);
    uint out_rb = add_sat_2x8(s_rb, d_rb);
    uint out_ag = add_sat_2x8(s_ag, d_ag);
    uint out_px = out_rb | (out_ag << 8u);
    if (dst_is_xrgb) {
        out_px |= 0xFF000000u;
    }

    dst[dst_idx] = out_px;
}
