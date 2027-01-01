// SPDX-License-Identifier: MIT
// Host macOS Metal 3D fixed-function, multi-texture (8 stages + cubemaps),
// alpha-test, fog/specular, sRGB, and partial-clear shader library for
// Glass7 Render3D v2 (1:1 twin of G15C 3D pipeline).

#include <metal_stdlib>
using namespace metal;

// Canonical vertex attribute layout shared with dynamic SM 2.0/3.0 VS.
struct G7R3dVertIn {
    float4 position     [[attribute(0)]];
    float4 normal       [[attribute(1)]];
    float4 color0       [[attribute(2)]];
    float4 color1       [[attribute(3)]];
    float4 tex0         [[attribute(4)]];
    float4 tex1         [[attribute(5)]];
    float4 tex2         [[attribute(6)]];
    float4 tex3         [[attribute(7)]];
    float4 tex4         [[attribute(8)]];
    float4 tex5         [[attribute(9)]];
    float4 tex6         [[attribute(10)]];
    float4 tex7         [[attribute(11)]];
    float4 tangent      [[attribute(12)]];
    float4 binormal     [[attribute(13)]];
    float4 blendweight  [[attribute(14)]];
    float4 blendindices [[attribute(15)]];
};

// Canonical VS -> PS inter-stage interface shared across fixed-function,
// SM 2.0, and SM 3.0 shaders so any VS pairs seamlessly with any PS.
struct G7R3dVaryings {
    float4 position [[position]];
    float4 color0   [[user(locn0)]];
    float4 color1   [[user(locn1)]];
    float4 tex0     [[user(locn2)]];
    float4 tex1     [[user(locn3)]];
    float4 tex2     [[user(locn4)]];
    float4 tex3     [[user(locn5)]];
    float4 tex4     [[user(locn6)]];
    float4 tex5     [[user(locn7)]];
    float4 tex6     [[user(locn8)]];
    float4 tex7     [[user(locn9)]];
    float  fog      [[user(locn10)]];
};

struct G7R3dVsUniforms {
    float4   wvp[4];       // Row-major 4x4 WVP matrix for fixed-function VS
    float4   viewport;     // (vp_x, vp_y, vp_w, vp_h)
    uint32_t flags;        // G7_R3D_VS_FLAG_*
    uint32_t bool_mask;    // D3D9 b0..b15
    uint32_t fog_mode;     // 0=none, 1=exp, 2=exp2, 3=linear
    uint32_t pad0;
    float4   fog_params;   // (start, end, density, 0)
    int4     i_consts[16]; // D3D9 i0..i15
};

struct G7R3dTssStage {
    uint32_t color_op;
    uint32_t color_arg; // arg1 | (arg2 << 8) | (arg0 << 16) | (tc_idx << 24)
    uint32_t alpha_op;
    uint32_t alpha_arg; // arg1 | (arg2 << 8) | (arg0 << 16) | (flags << 24)
};

struct G7R3dPsUniforms {
    uint32_t      alpha_test_enable;
    uint32_t      alpha_func;
    float         alpha_ref;
    uint32_t      flags;            // G7_R3D_PS_FLAG_*
    uint32_t      tex_bound_mask;   // bits 0..7
    uint32_t      tex_is_cube_mask; // bits 0..7
    uint32_t      tex_srgb_mask;    // bits 0..7
    uint32_t      bool_mask;        // D3D9 b0..b15
    float4        texture_factor;
    float4        fog_color;
    float4        fog_params;       // (start, end, density, mode)
    float4        viewport;         // (vp_x, vp_y, vp_w, vp_h)
    G7R3dTssStage tss[8];
    int4          i_consts[16];     // D3D9 i0..i15
};

struct G7R3dClearUniforms {
    float4 color;
    float  depth;
    float  pad[3];
};

static_assert(sizeof(G7R3dVsUniforms) == 368u, "G7R3dVsUniforms size mismatch");
static_assert(sizeof(G7R3dTssStage) == 16u, "G7R3dTssStage size mismatch");
static_assert(sizeof(G7R3dPsUniforms) == 480u, "G7R3dPsUniforms size mismatch");
static_assert(sizeof(G7R3dClearUniforms) == 32u, "G7R3dClearUniforms size mismatch");

constant uint G7_R3D_VS_FLAG_POSITIONT  = 1u << 0u;
constant uint G7_R3D_VS_FLAG_HALF_PIXEL = 1u << 1u;
constant uint G7_R3D_VS_FLAG_NDC_Y_FLIP = 1u << 2u;
constant uint G7_R3D_VS_FLAG_USE_WVP    = 1u << 3u;
constant uint G7_R3D_VS_FLAG_FOG_ENABLE = 1u << 4u;

constant uint G7_R3D_PS_FLAG_FOG_ENABLE      = 1u << 0u;
constant uint G7_R3D_PS_FLAG_SPECULAR_ENABLE = 1u << 1u;
constant uint G7_R3D_PS_FLAG_SRGB_WRITE      = 1u << 2u;
constant uint G7_R3D_PS_FLAG_XRGB_RT         = 1u << 3u;

// Comparison functions matching render3d_abi.h (G7_3D_CMP_* 0..7)
constant uint G7_CMP_NEVER        = 0u;
constant uint G7_CMP_LESS         = 1u;
constant uint G7_CMP_EQUAL        = 2u;
constant uint G7_CMP_LESSEQUAL    = 3u;
constant uint G7_CMP_GREATER      = 4u;
constant uint G7_CMP_NOTEQUAL     = 5u;
constant uint G7_CMP_GREATEREQUAL = 6u;
constant uint G7_CMP_ALWAYS       = 7u;

// D3DTEXTUREOP
constant uint G7_TOP_DISABLE           = 1u;
constant uint G7_TOP_SELECTARG1        = 2u;
constant uint G7_TOP_SELECTARG2        = 3u;
constant uint G7_TOP_MODULATE          = 4u;
constant uint G7_TOP_MODULATE2X        = 5u;
constant uint G7_TOP_MODULATE4X        = 6u;
constant uint G7_TOP_ADD               = 7u;
constant uint G7_TOP_ADDSIGNED         = 8u;
constant uint G7_TOP_ADDSIGNED2X       = 9u;
constant uint G7_TOP_SUBTRACT          = 10u;
constant uint G7_TOP_ADDSMOOTH         = 11u;
constant uint G7_TOP_BLENDDIFFUSEALPHA = 12u;
constant uint G7_TOP_BLENDTEXTUREALPHA = 13u;
constant uint G7_TOP_BLENDFACTORALPHA  = 14u;
constant uint G7_TOP_BLENDCURRENTALPHA = 16u;
constant uint G7_TOP_MULTIPLYADD       = 25u;
constant uint G7_TOP_LERP              = 26u;

// D3DTA_*
constant uint G7_TA_DIFFUSE        = 0u;
constant uint G7_TA_CURRENT        = 1u;
constant uint G7_TA_TEXTURE        = 2u;
constant uint G7_TA_TFACTOR        = 3u;
constant uint G7_TA_SPECULAR       = 4u;
constant uint G7_TA_TEMP           = 5u;
constant uint G7_TA_CONSTANT       = 6u;
constant uint G7_TA_SELECTMASK     = 0x0Fu;
constant uint G7_TA_COMPLEMENT     = 0x10u;
constant uint G7_TA_ALPHAREPLICATE = 0x20u;

static inline float3 g7_srgb_to_linear(float3 c) {
    float3 lo = c / 12.92f;
    float3 hi = pow(max((c + 0.055f) / 1.055f, float3(0.0f)), float3(2.4f));
    return select(hi, lo, c <= 0.04045f);
}

static inline float3 g7_linear_to_srgb(float3 c) {
    float3 x = saturate(c);
    float3 lo = x * 12.92f;
    float3 hi = 1.055f * pow(x, float3(1.0f / 2.4f)) - 0.055f;
    return select(hi, lo, x <= 0.0031308f);
}

static inline bool g7_alpha_test_pass(float a, uint func, float ref) {
    // Compare in quantized 8-bit space matching D3D9 ALPHAREF (0..255).
    float qa = floor(saturate(a) * 255.0f + 0.5f);
    float qr = floor(saturate(ref) * 255.0f + 0.5f);
    switch (func) {
        case G7_CMP_NEVER:        return false;
        case G7_CMP_LESS:         return qa <  qr;
        case G7_CMP_EQUAL:        return qa == qr;
        case G7_CMP_LESSEQUAL:    return qa <= qr;
        case G7_CMP_GREATER:      return qa >  qr;
        case G7_CMP_NOTEQUAL:     return qa != qr;
        case G7_CMP_GREATEREQUAL: return qa >= qr;
        case G7_CMP_ALWAYS:
        default:                  return true;
    }
}

static inline float4 g7_tss_select_arg(uint arg_spec,
                                       float4 current,
                                       float4 diffuse,
                                       float4 specular,
                                       float4 texel,
                                       float4 tfactor,
                                       float4 temp_reg) {
    float4 v;
    switch (arg_spec & G7_TA_SELECTMASK) {
        case G7_TA_DIFFUSE:  v = diffuse;  break;
        case G7_TA_CURRENT:  v = current;  break;
        case G7_TA_TEXTURE:  v = texel;    break;
        case G7_TA_TFACTOR:  v = tfactor;  break;
        case G7_TA_SPECULAR: v = specular; break;
        case G7_TA_TEMP:     v = temp_reg; break;
        case G7_TA_CONSTANT: v = tfactor;  break;
        default:             v = current;  break;
    }
    if ((arg_spec & G7_TA_ALPHAREPLICATE) != 0u) {
        v = float4(v.a);
    }
    if ((arg_spec & G7_TA_COMPLEMENT) != 0u) {
        v = float4(1.0f) - v;
    }
    return v;
}

static inline float3 g7_tss_eval_rgb(uint op, float3 a0, float3 a1, float3 a2,
                                     float diffuse_a, float tex_a, float factor_a, float cur_a) {
    switch (op) {
        case G7_TOP_SELECTARG1:        return a1;
        case G7_TOP_SELECTARG2:        return a2;
        case G7_TOP_MODULATE:          return a1 * a2;
        case G7_TOP_MODULATE2X:        return saturate(a1 * a2 * 2.0f);
        case G7_TOP_MODULATE4X:        return saturate(a1 * a2 * 4.0f);
        case G7_TOP_ADD:               return saturate(a1 + a2);
        case G7_TOP_ADDSIGNED:         return saturate(a1 + a2 - 0.5f);
        case G7_TOP_ADDSIGNED2X:       return saturate((a1 + a2 - 0.5f) * 2.0f);
        case G7_TOP_SUBTRACT:          return saturate(a1 - a2);
        case G7_TOP_ADDSMOOTH:         return saturate(a1 + a2 - a1 * a2);
        case G7_TOP_BLENDDIFFUSEALPHA: return mix(a2, a1, diffuse_a);
        case G7_TOP_BLENDTEXTUREALPHA: return mix(a2, a1, tex_a);
        case G7_TOP_BLENDFACTORALPHA:  return mix(a2, a1, factor_a);
        case G7_TOP_BLENDCURRENTALPHA: return mix(a2, a1, cur_a);
        case G7_TOP_MULTIPLYADD:       return saturate(a0 + a1 * a2);
        case G7_TOP_LERP:              return mix(a2, a1, a0);
        default:                       return a1;
    }
}

static inline float g7_tss_eval_alpha(uint op, float a0, float a1, float a2,
                                      float diffuse_a, float tex_a, float factor_a, float cur_a) {
    switch (op) {
        case G7_TOP_SELECTARG1:        return a1;
        case G7_TOP_SELECTARG2:        return a2;
        case G7_TOP_MODULATE:          return a1 * a2;
        case G7_TOP_MODULATE2X:        return saturate(a1 * a2 * 2.0f);
        case G7_TOP_MODULATE4X:        return saturate(a1 * a2 * 4.0f);
        case G7_TOP_ADD:               return saturate(a1 + a2);
        case G7_TOP_ADDSIGNED:         return saturate(a1 + a2 - 0.5f);
        case G7_TOP_ADDSIGNED2X:       return saturate((a1 + a2 - 0.5f) * 2.0f);
        case G7_TOP_SUBTRACT:          return saturate(a1 - a2);
        case G7_TOP_ADDSMOOTH:         return saturate(a1 + a2 - a1 * a2);
        case G7_TOP_BLENDDIFFUSEALPHA: return mix(a2, a1, diffuse_a);
        case G7_TOP_BLENDTEXTUREALPHA: return mix(a2, a1, tex_a);
        case G7_TOP_BLENDFACTORALPHA:  return mix(a2, a1, factor_a);
        case G7_TOP_BLENDCURRENTALPHA: return mix(a2, a1, cur_a);
        case G7_TOP_MULTIPLYADD:       return saturate(a0 + a1 * a2);
        case G7_TOP_LERP:              return mix(a2, a1, a0);
        default:                       return a1;
    }
}

// ---- Fixed-Function Vertex Shader ------------------------------------------

vertex G7R3dVaryings g7_r3d_ff_vs(G7R3dVertIn in [[stage_in]],
                                  constant G7R3dVsUniforms &u [[buffer(5)]]) {
    G7R3dVaryings out;
    float4 pos;

    if ((u.flags & G7_R3D_VS_FLAG_POSITIONT) != 0u) {
        // Pre-transformed D3D9 screen-space vertex (x, y, z, rhw).
        float sx = in.position.x;
        float sy = in.position.y;
        if ((u.flags & G7_R3D_VS_FLAG_HALF_PIXEL) != 0u) {
            sx += 0.5f;
            sy += 0.5f;
        }
        float vp_w = max(u.viewport.z, 1.0f);
        float vp_h = max(u.viewport.w, 1.0f);
        float ndc_x = ((sx - u.viewport.x) / vp_w) * 2.0f - 1.0f;
        float ndc_y = 1.0f - ((sy - u.viewport.y) / vp_h) * 2.0f;
        float rhw = in.position.w;
        float clip_w = (abs(rhw) > 1e-12f) ? (1.0f / rhw) : 1.0f;
        pos = float4(ndc_x * clip_w, ndc_y * clip_w, in.position.z * clip_w, clip_w);
    } else {
        if ((u.flags & G7_R3D_VS_FLAG_USE_WVP) != 0u) {
            float4 p = float4(in.position.xyz, 1.0f);
            pos = float4(dot(p, u.wvp[0]),
                         dot(p, u.wvp[1]),
                         dot(p, u.wvp[2]),
                         dot(p, u.wvp[3]));
        } else {
            pos = in.position;
        }
        if ((u.flags & G7_R3D_VS_FLAG_NDC_Y_FLIP) != 0u) {
            pos.y = -pos.y;
        }
        if ((u.flags & G7_R3D_VS_FLAG_HALF_PIXEL) != 0u) {
            float vp_w = max(u.viewport.z, 1.0f);
            float vp_h = max(u.viewport.w, 1.0f);
            pos.x += pos.w / vp_w;
            pos.y -= pos.w / vp_h;
        }
    }

    out.position = pos;
    out.color0   = in.color0;
    out.color1   = in.color1;
    out.tex0     = in.tex0;
    out.tex1     = in.tex1;
    out.tex2     = in.tex2;
    out.tex3     = in.tex3;
    out.tex4     = in.tex4;
    out.tex5     = in.tex5;
    out.tex6     = in.tex6;
    out.tex7     = in.tex7;

    float fog_f = 1.0f;
    if ((u.flags & G7_R3D_VS_FLAG_FOG_ENABLE) != 0u) {
        float d = max(pos.w, 0.0f);
        if (u.fog_mode == 3u) {
            float denom = u.fog_params.y - u.fog_params.x;
            fog_f = (abs(denom) > 1e-6f) ? saturate((u.fog_params.y - d) / denom) : 1.0f;
        } else if (u.fog_mode == 1u) {
            fog_f = saturate(exp(-d * u.fog_params.z));
        } else if (u.fog_mode == 2u) {
            float dd = d * u.fog_params.z;
            fog_f = saturate(exp(-(dd * dd)));
        }
    }
    out.fog = fog_f;
    return out;
}

// ---- Fixed-Function 8-Stage Multi-Texture Pixel Shader ---------------------

fragment float4 g7_r3d_ff_fs(
    G7R3dVaryings in [[stage_in]],
    constant G7R3dPsUniforms &u [[buffer(0)]],
    array<texture2d<float>, 8>   tex2d   [[texture(0)]],
    array<texturecube<float>, 8> texcube [[texture(8)]],
    array<sampler, 8>            samp    [[sampler(0)]]) {

    float4 tc[8] = {
        in.tex0, in.tex1, in.tex2, in.tex3,
        in.tex4, in.tex5, in.tex6, in.tex7
    };

    float4 current  = in.color0;
    float4 diffuse  = in.color0;
    float4 specular = in.color1;
    float4 tfactor  = u.texture_factor;
    float4 temp_reg = float4(0.0f);

    for (uint s = 0u; s < 8u; ++s) {
        uint cop = u.tss[s].color_op;
        if (cop == G7_TOP_DISABLE || cop == 0u) {
            break;
        }

        uint carg = u.tss[s].color_arg;
        uint aarg = u.tss[s].alpha_arg;
        uint aop  = u.tss[s].alpha_op;
        uint tc_idx = (carg >> 24u) & 7u;

        float4 texel = float4(1.0f);
        if ((u.tex_bound_mask & (1u << s)) != 0u) {
            if ((u.tex_is_cube_mask & (1u << s)) != 0u) {
                texel = texcube[s].sample(samp[s], tc[tc_idx].xyz);
            } else {
                texel = tex2d[s].sample(samp[s], tc[tc_idx].xy);
            }
            if ((u.tex_srgb_mask & (1u << s)) != 0u) {
                texel.rgb = g7_srgb_to_linear(texel.rgb);
            }
        }

        float4 c_a1 = g7_tss_select_arg( carg        & 0xFFu, current, diffuse, specular, texel, tfactor, temp_reg);
        float4 c_a2 = g7_tss_select_arg((carg >> 8u) & 0xFFu, current, diffuse, specular, texel, tfactor, temp_reg);
        float4 c_a0 = g7_tss_select_arg((carg >> 16u)& 0xFFu, current, diffuse, specular, texel, tfactor, temp_reg);

        float3 res_rgb = g7_tss_eval_rgb(cop, c_a0.rgb, c_a1.rgb, c_a2.rgb,
                                         diffuse.a, texel.a, tfactor.a, current.a);

        float res_a = current.a;
        if (aop != G7_TOP_DISABLE && aop != 0u) {
            float4 a_a1 = g7_tss_select_arg( aarg        & 0xFFu, current, diffuse, specular, texel, tfactor, temp_reg);
            float4 a_a2 = g7_tss_select_arg((aarg >> 8u) & 0xFFu, current, diffuse, specular, texel, tfactor, temp_reg);
            float4 a_a0 = g7_tss_select_arg((aarg >> 16u)& 0xFFu, current, diffuse, specular, texel, tfactor, temp_reg);
            res_a = g7_tss_eval_alpha(aop, a_a0.a, a_a1.a, a_a2.a,
                                      diffuse.a, texel.a, tfactor.a, current.a);
        }

        current = float4(res_rgb, res_a);
    }

    if ((u.flags & G7_R3D_PS_FLAG_SPECULAR_ENABLE) != 0u) {
        current.rgb = saturate(current.rgb + specular.rgb);
    }

    if ((u.flags & G7_R3D_PS_FLAG_FOG_ENABLE) != 0u) {
        current.rgb = mix(u.fog_color.rgb, current.rgb, saturate(in.fog));
    }

    if (u.alpha_test_enable != 0u) {
        if (!g7_alpha_test_pass(current.a, u.alpha_func, u.alpha_ref)) {
            discard_fragment();
        }
    }

    if ((u.flags & G7_R3D_PS_FLAG_SRGB_WRITE) != 0u) {
        current.rgb = g7_linear_to_srgb(current.rgb);
    }

    if ((u.flags & G7_R3D_PS_FLAG_XRGB_RT) != 0u) {
        current.a = 1.0f;
    }

    return current;
}

// ---- Partial-Rect Scissor Clear Quad Shaders -------------------------------

struct G7R3dClearOut {
    float4 position [[position]];
};

vertex G7R3dClearOut g7_r3d_clear_vs(uint vid [[vertex_id]],
                                     constant G7R3dClearUniforms &u [[buffer(0)]]) {
    // Full-screen triangle covering NDC [-1, 1] x [-1, 1] at exact clear depth.
    float2 pts[3] = {
        float2(-1.0f, -1.0f),
        float2( 3.0f, -1.0f),
        float2(-1.0f,  3.0f)
    };
    G7R3dClearOut out;
    out.position = float4(pts[vid % 3u], u.depth, 1.0f);
    return out;
}

fragment float4 g7_r3d_clear_fs(constant G7R3dClearUniforms &u [[buffer(0)]]) {
    return u.color;
}
