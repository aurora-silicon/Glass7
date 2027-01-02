// SPDX-License-Identifier: MIT
// Host macOS Metal 1:1 3D Render3D Twin & Dynamic SM 2.0/3.0 -> MSL Runtime.
//
// Consumes P2A's locked render3d_abi.h ('G7D3') wire protocol and atomic
// validator 1:1, executing real arbitrary-resolution, depth/stencil-tested,
// alpha-blended, 8-texture/mipmap/cubemap/hardware-DXT(BC1/2/3), indexed, and
// dynamically compiled SM 2.0/3.0 3D workloads natively on Apple Silicon Metal.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <CommonCrypto/CommonDigest.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "render3d_metal.h"

/* ---- Internal Limits & Uniform Layouts ---------------------------------- */

#define G7_R3D_MAX_BUFS           256u
#define G7_R3D_MAX_TEXS           256u
#define G7_R3D_MAX_DS             64u
#define G7_R3D_SHADER_CACHE_MAX   128u
#define G7_R3D_PSO_CACHE_MAX      256u
#define G7_R3D_CLEAR_PSO_MAX      16u
#define G7_R3D_DSS_CACHE_MAX      64u
#define G7_R3D_SAMPLER_CACHE_MAX  128u
#define G7_R3D_CONST_RING_BYTES   (4u * 1024u * 1024u) /* 4 MiB, 256-B aligned */
#define G7_R3D_FAN_RING_BYTES     (1u * 1024u * 1024u) /* 1 MiB transient IB */
#define G7_R3D_MAX_FLOW_DEPTH     32u

typedef struct G7R3dVsUniformsHost {
    float    wvp[16];
    float    viewport[4];
    uint32_t flags;
    uint32_t bool_mask;
    uint32_t fog_mode;
    uint32_t pad0;
    float    fog_params[4];
    int32_t  i_consts[16][4];
} G7R3dVsUniformsHost;

typedef struct G7R3dTssStageHost {
    uint32_t color_op;
    uint32_t color_arg;
    uint32_t alpha_op;
    uint32_t alpha_arg;
} G7R3dTssStageHost;

typedef struct G7R3dPsUniformsHost {
    uint32_t          alpha_test_enable;
    uint32_t          alpha_func;
    float             alpha_ref;
    uint32_t          flags;
    uint32_t          tex_bound_mask;
    uint32_t          tex_is_cube_mask;
    uint32_t          tex_srgb_mask;
    uint32_t          bool_mask;
    float             texture_factor[4];
    float             fog_color[4];
    float             fog_params[4];
    float             viewport[4];
    G7R3dTssStageHost tss[8];
    int32_t           i_consts[16][4];
} G7R3dPsUniformsHost;

typedef struct G7R3dClearUniformsHost {
    float color[4];
    float depth;
    float pad[3];
} G7R3dClearUniformsHost;

G7_3D_STATIC_ASSERT(sizeof(G7R3dVsUniformsHost) == 368u, "VsUniforms layout mismatch");
G7_3D_STATIC_ASSERT(sizeof(G7R3dTssStageHost) == 16u, "TssStage layout mismatch");
G7_3D_STATIC_ASSERT(sizeof(G7R3dPsUniformsHost) == 480u, "PsUniforms layout mismatch");
G7_3D_STATIC_ASSERT(sizeof(G7R3dClearUniformsHost) == 32u, "ClearUniforms layout mismatch");

#define G7_R3D_VS_FLAG_POSITIONT       (1u << 0u)
#define G7_R3D_VS_FLAG_HALF_PIXEL      (1u << 1u)
#define G7_R3D_VS_FLAG_NDC_Y_FLIP      (1u << 2u)
#define G7_R3D_VS_FLAG_USE_WVP         (1u << 3u)
#define G7_R3D_VS_FLAG_FOG_ENABLE      (1u << 4u)

#define G7_R3D_PS_FLAG_FOG_ENABLE      (1u << 0u)
#define G7_R3D_PS_FLAG_SPECULAR_ENABLE (1u << 1u)
#define G7_R3D_PS_FLAG_SRGB_WRITE      (1u << 2u)
#define G7_R3D_PS_FLAG_XRGB_RT         (1u << 3u)

/* Fixed-function TSS constants matching g7_render3d.metal */
#define G7_FF_TOP_DISABLE    1u
#define G7_FF_TOP_SELECTARG1 2u
#define G7_FF_TOP_SELECTARG2 3u
#define G7_FF_TOP_MODULATE   4u
#define G7_FF_TA_DIFFUSE     0u
#define G7_FF_TA_TEXTURE     2u

/* ---- Resource & Cache Record Classes (ARC-safe) ------------------------- */

@interface G7R3dBufSlot : NSObject
@property (nonatomic, assign) uint32_t resId;
@property (nonatomic, assign) uint32_t kind;
@property (nonatomic, assign) uint32_t stride;
@property (nonatomic, assign) uint32_t size;
@property (nonatomic, assign) uint64_t usedInCmdGen;
@property (nonatomic, strong) id<MTLBuffer> buffer;
@end
@implementation G7R3dBufSlot
@end

@interface G7R3dTexSlot : NSObject
@property (nonatomic, assign) uint32_t resId;
@property (nonatomic, assign) uint32_t kind;       /* G7_3D_TEX_KIND_* */
@property (nonatomic, assign) uint32_t format;     /* G7_3D_TEX_FMT_* or G7_3D_RT_FMT_* */
@property (nonatomic, assign) uint32_t width;
@property (nonatomic, assign) uint32_t height;
@property (nonatomic, assign) uint32_t depth;
@property (nonatomic, assign) uint32_t mipLevels;
@property (nonatomic, assign) uint32_t pitch;
@property (nonatomic, assign) uint32_t rtFlags;
@property (nonatomic, assign) uint64_t guestGpa;
@property (nonatomic, assign) BOOL srgb;
@property (nonatomic, assign) BOOL isRenderTarget;
@property (nonatomic, assign) BOOL isRgbaOrder;
@property (nonatomic, assign) uint64_t usedInCmdGen;
@property (nonatomic, strong) id<MTLTexture> baseTex;
@property (nonatomic, strong) id<MTLTexture> sampleView;
@end
@implementation G7R3dTexSlot
@end

@interface G7R3dDsSlot : NSObject
@property (nonatomic, assign) uint32_t resId;
@property (nonatomic, assign) uint32_t width;
@property (nonatomic, assign) uint32_t height;
@property (nonatomic, assign) uint32_t rtFmt;
@property (nonatomic, assign) MTLPixelFormat mtlFormat;
@property (nonatomic, assign) BOOL hasStencil;
@property (nonatomic, strong) id<MTLTexture> texture;
@end
@implementation G7R3dDsSlot
@end

@interface G7R3dShaderEntry : NSObject {
@public
    uint8_t sha256[32];
}
@property (nonatomic, assign) uint64_t uid;
@property (nonatomic, assign) uint32_t stage; /* 0=VS, 1=PS */
@property (nonatomic, assign) uint32_t samplerCubeMask;
@property (nonatomic, assign) BOOL writesDepth;
@property (nonatomic, assign) uint64_t lastUse;
@property (nonatomic, strong) id<MTLLibrary> library;
@property (nonatomic, strong) id<MTLFunction> function;
@end
@implementation G7R3dShaderEntry
@end

typedef struct G7R3dPsoKey {
    uint64_t vs_uid;
    uint64_t ps_uid;
    uint32_t rt_mtl_fmt;
    uint32_t ds_mtl_fmt;
    uint32_t vertex_decl_mask;
    uint32_t vertex_stride;
    uint8_t  ds_has_stencil;
    uint8_t  blend_enable;
    uint8_t  blend_src;
    uint8_t  blend_dst;
    uint8_t  blend_op;
    uint8_t  blend_src_alpha;
    uint8_t  blend_dst_alpha;
    uint8_t  blend_op_alpha;
    uint8_t  color_write_mask;
    uint8_t  pad[3];
} G7R3dPsoKey;

@interface G7R3dPsoEntry : NSObject {
@public
    G7R3dPsoKey key;
}
@property (nonatomic, assign) uint64_t lastUse;
@property (nonatomic, strong) id<MTLRenderPipelineState> pso;
@end
@implementation G7R3dPsoEntry
@end

typedef struct G7R3dClearPsoKey {
    uint32_t rt_mtl_fmt;
    uint32_t ds_mtl_fmt;
    uint8_t  ds_has_stencil;
    uint8_t  color_write_mask;
    uint8_t  pad[2];
} G7R3dClearPsoKey;

@interface G7R3dClearPsoEntry : NSObject {
@public
    G7R3dClearPsoKey key;
}
@property (nonatomic, strong) id<MTLRenderPipelineState> pso;
@end
@implementation G7R3dClearPsoEntry
@end

typedef struct G7R3dDssKey {
    uint8_t depth_enable;
    uint8_t depth_write;
    uint8_t depth_func;
    uint8_t stencil_enable;
    uint8_t stencil_func;
    uint8_t stencil_read_mask;
    uint8_t stencil_write_mask;
    uint8_t stencil_fail_op;
    uint8_t stencil_zfail_op;
    uint8_t stencil_pass_op;
    uint8_t pad[2];
} G7R3dDssKey;

@interface G7R3dDssEntry : NSObject {
@public
    G7R3dDssKey key;
}
@property (nonatomic, assign) uint64_t lastUse;
@property (nonatomic, strong) id<MTLDepthStencilState> dss;
@end
@implementation G7R3dDssEntry
@end

typedef struct G7R3dSamplerKey {
    uint8_t addr_u;
    uint8_t addr_v;
    uint8_t addr_w;
    uint8_t min_filter;
    uint8_t mag_filter;
    uint8_t mip_filter;
    uint8_t max_aniso;
    uint8_t border_kind;
} G7R3dSamplerKey;

@interface G7R3dSamplerEntry : NSObject {
@public
    G7R3dSamplerKey key;
}
@property (nonatomic, assign) uint64_t lastUse;
@property (nonatomic, strong) id<MTLSamplerState> sampler;
@end
@implementation G7R3dSamplerEntry
@end

/* ---- Software BC1 / BC2 / BC3 Fallback Decoder -------------------------- */

static void g7_unpack_rgb565(uint16_t c, uint8_t out[3])
{
    uint32_t r = (c >> 11u) & 31u;
    uint32_t g = (c >> 5u) & 63u;
    uint32_t b = c & 31u;
    out[0] = (uint8_t)((r << 3u) | (r >> 2u));
    out[1] = (uint8_t)((g << 2u) | (g >> 4u));
    out[2] = (uint8_t)((b << 3u) | (b >> 2u));
}

static void g7_decode_bc_block_rgb(const uint8_t *blk, int is_bc1, uint8_t palette[4][4])
{
    uint16_t c0 = (uint16_t)blk[0] | ((uint16_t)blk[1] << 8u);
    uint16_t c1 = (uint16_t)blk[2] | ((uint16_t)blk[3] << 8u);
    uint8_t rgb0[3], rgb1[3];
    g7_unpack_rgb565(c0, rgb0);
    g7_unpack_rgb565(c1, rgb1);

    palette[0][0] = rgb0[2]; palette[0][1] = rgb0[1]; palette[0][2] = rgb0[0]; palette[0][3] = 255u;
    palette[1][0] = rgb1[2]; palette[1][1] = rgb1[1]; palette[1][2] = rgb1[0]; palette[1][3] = 255u;
    if (!is_bc1 || c0 > c1) {
        for (int k = 0; k < 3; ++k) {
            palette[2][k] = (uint8_t)((2u * palette[0][k] + palette[1][k] + 1u) / 3u);
            palette[3][k] = (uint8_t)((palette[0][k] + 2u * palette[1][k] + 1u) / 3u);
        }
        palette[2][3] = 255u;
        palette[3][3] = 255u;
    } else {
        for (int k = 0; k < 3; ++k) {
            palette[2][k] = (uint8_t)((palette[0][k] + palette[1][k]) >> 1u);
            palette[3][k] = 0u;
        }
        palette[2][3] = 255u;
        palette[3][3] = 0u;
    }
}

static void g7_decode_bc_to_bgra8(uint32_t fmt,
                                  const uint8_t *src,
                                  uint32_t src_pitch,
                                  uint32_t mip_w,
                                  uint32_t mip_h,
                                  uint8_t *dst_bgra)
{
    uint32_t blocks_x = (mip_w + 3u) / 4u;
    uint32_t blocks_y = (mip_h + 3u) / 4u;
    uint32_t blk_bytes = (fmt == G7_3D_TEX_FMT_DXT1) ? 8u : 16u;

    for (uint32_t by = 0u; by < blocks_y; ++by) {
        const uint8_t *row = src + (size_t)by * src_pitch;
        for (uint32_t bx = 0u; bx < blocks_x; ++bx) {
            const uint8_t *b = row + (size_t)bx * blk_bytes;
            const uint8_t *cblk = (fmt == G7_3D_TEX_FMT_DXT1) ? b : (b + 8u);
            uint8_t pal[4][4];
            g7_decode_bc_block_rgb(cblk, fmt == G7_3D_TEX_FMT_DXT1, pal);
            uint32_t cidx = (uint32_t)cblk[4] | ((uint32_t)cblk[5] << 8u) |
                            ((uint32_t)cblk[6] << 16u) | ((uint32_t)cblk[7] << 24u);

            uint8_t a_lut[8];
            uint64_t a_bits = 0u;
            if (fmt == G7_3D_TEX_FMT_DXT5) {
                a_lut[0] = b[0];
                a_lut[1] = b[1];
                if (a_lut[0] > a_lut[1]) {
                    for (int k = 1; k <= 6; ++k)
                        a_lut[k + 1] = (uint8_t)(((7 - k) * a_lut[0] + k * a_lut[1] + 3) / 7);
                } else {
                    for (int k = 1; k <= 4; ++k)
                        a_lut[k + 1] = (uint8_t)(((5 - k) * a_lut[0] + k * a_lut[1] + 2) / 5);
                    a_lut[6] = 0u;
                    a_lut[7] = 255u;
                }
                for (int k = 0; k < 6; ++k)
                    a_bits |= ((uint64_t)b[2 + k]) << (k * 8);
            }

            for (uint32_t py = 0u; py < 4u; ++py) {
                uint32_t y = by * 4u + py;
                if (y >= mip_h) continue;
                uint16_t dxt3_row = (fmt == G7_3D_TEX_FMT_DXT3)
                                        ? (uint16_t)((uint16_t)b[py * 2u] | ((uint16_t)b[py * 2u + 1u] << 8u))
                                        : 0u;
                for (uint32_t px = 0u; px < 4u; ++px) {
                    uint32_t x = bx * 4u + px;
                    if (x >= mip_w) continue;
                    uint32_t pi = py * 4u + px;
                    uint32_t ci = (cidx >> (pi * 2u)) & 3u;
                    uint8_t *out = dst_bgra + ((size_t)y * mip_w + x) * 4u;
                    out[0] = pal[ci][0];
                    out[1] = pal[ci][1];
                    out[2] = pal[ci][2];
                    if (fmt == G7_3D_TEX_FMT_DXT1) {
                        out[3] = pal[ci][3];
                    } else if (fmt == G7_3D_TEX_FMT_DXT3) {
                        uint32_t a4 = (dxt3_row >> (px * 4u)) & 0xFu;
                        out[3] = (uint8_t)((a4 << 4u) | a4);
                    } else {
                        uint32_t ai = (uint32_t)((a_bits >> (pi * 3u)) & 7u);
                        out[3] = a_lut[ai];
                    }
                }
            }
        }
    }
}

/* ---- Direct3D 9 SM 2.0 / SM 3.0 Bytecode -> MSL Runtime Translator ------ */

#define D3D9_OP_MASK            0x0000FFFFu
#define D3D9_CTRL_SHIFT         16u
#define D3D9_CTRL_MASK          0x00FF0000u
#define D3D9_INSTLEN_SHIFT      24u
#define D3D9_INSTLEN_MASK       0x0F000000u
#define D3D9_INST_RSVD_MASK     0xB0000000u
#define D3D9_COMMENT_MASK       0x7FFF0000u
#define D3D9_COMMENT_SHIFT      16u
#define D3D9_PARAM_BIT          0x80000000u
#define D3D9_ADDRMODE_REL       0x00002000u
#define D3D9_REGNUM_MASK        0x000007FFu
#define D3D9_REGTYPE_MASK1      0x70000000u
#define D3D9_REGTYPE_SHIFT1     28u
#define D3D9_REGTYPE_MASK2      0x00001800u
#define D3D9_REGTYPE_SHIFT2     8u
#define D3D9_WRITEMASK_SHIFT    16u
#define D3D9_WRITEMASK_ALL      0x000F0000u
#define D3D9_DSTMOD_SAT         0x00100000u
#define D3D9_SWIZZLE_SHIFT      16u
#define D3D9_SWIZZLE_MASK       0x00FF0000u
#define D3D9_SRCMOD_SHIFT       24u
#define D3D9_SRCMOD_MASK        0x0F000000u
#define D3D9_DCL_TEX_MASK       0x78000000u
#define D3D9_DCL_TEX_2D         0x10000000u
#define D3D9_DCL_TEX_CUBE       0x18000000u

#define D3D9_RT_TEMP            0u
#define D3D9_RT_INPUT           1u
#define D3D9_RT_CONST           2u
#define D3D9_RT_TEXTURE         3u
#define D3D9_RT_RASTOUT         4u
#define D3D9_RT_ATTROUT         5u
#define D3D9_RT_TEXCRDOUT       6u
#define D3D9_RT_CONSTINT        7u
#define D3D9_RT_COLOROUT        8u
#define D3D9_RT_DEPTHOUT        9u
#define D3D9_RT_SAMPLER         10u
#define D3D9_RT_CONSTBOOL       14u
#define D3D9_RT_MISCTYPE        17u

#define D3D9_USAGE_POSITION     0u
#define D3D9_USAGE_BLENDWEIGHT  1u
#define D3D9_USAGE_BLENDINDICES 2u
#define D3D9_USAGE_NORMAL       3u
#define D3D9_USAGE_TEXCOORD     5u
#define D3D9_USAGE_TANGENT      6u
#define D3D9_USAGE_BINORMAL     7u
#define D3D9_USAGE_POSITIONT    9u
#define D3D9_USAGE_COLOR        10u
#define D3D9_USAGE_FOG          11u

#define D3D9_OP_NOP             0x0000u
#define D3D9_OP_MOV             0x0001u
#define D3D9_OP_ADD             0x0002u
#define D3D9_OP_SUB             0x0003u
#define D3D9_OP_MAD             0x0004u
#define D3D9_OP_MUL             0x0005u
#define D3D9_OP_RCP             0x0006u
#define D3D9_OP_RSQ             0x0007u
#define D3D9_OP_DP3             0x0008u
#define D3D9_OP_DP4             0x0009u
#define D3D9_OP_MIN             0x000Au
#define D3D9_OP_MAX             0x000Bu
#define D3D9_OP_SLT             0x000Cu
#define D3D9_OP_SGE             0x000Du
#define D3D9_OP_EXP             0x000Eu
#define D3D9_OP_LOG             0x000Fu
#define D3D9_OP_LIT             0x0010u
#define D3D9_OP_DST             0x0011u
#define D3D9_OP_LRP             0x0012u
#define D3D9_OP_FRC             0x0013u
#define D3D9_OP_M4x4            0x0014u
#define D3D9_OP_M4x3            0x0015u
#define D3D9_OP_M3x4            0x0016u
#define D3D9_OP_M3x3            0x0017u
#define D3D9_OP_M3x2            0x0018u
#define D3D9_OP_DCL             0x001Fu
#define D3D9_OP_POW             0x0020u
#define D3D9_OP_CRS             0x0021u
#define D3D9_OP_SGN             0x0022u
#define D3D9_OP_ABS             0x0023u
#define D3D9_OP_NRM             0x0024u
#define D3D9_OP_SINCOS          0x0025u
#define D3D9_OP_REP             0x0026u
#define D3D9_OP_ENDREP          0x0027u
#define D3D9_OP_IF              0x0028u
#define D3D9_OP_IFC             0x0029u
#define D3D9_OP_ELSE            0x002Au
#define D3D9_OP_ENDIF           0x002Bu
#define D3D9_OP_BREAK           0x002Cu
#define D3D9_OP_BREAKC          0x002Du
#define D3D9_OP_MOVA            0x002Eu
#define D3D9_OP_DEFB            0x002Fu
#define D3D9_OP_DEFI            0x0030u
#define D3D9_OP_TEXKILL         0x0041u
#define D3D9_OP_TEX             0x0042u
#define D3D9_OP_EXPP            0x004Eu
#define D3D9_OP_LOGP            0x004Fu
#define D3D9_OP_CND             0x0050u
#define D3D9_OP_DEF             0x0051u
#define D3D9_OP_CMP             0x0058u
#define D3D9_OP_DP2ADD_LEGACY   0x0059u /* Glass7 d3d9_bc.py compat when inst_len==4 */
#define D3D9_OP_DP2ADD          0x005Au /* Official Microsoft d3d9types.h DP2ADD */
#define D3D9_OP_DSX             0x005Bu
#define D3D9_OP_DSY             0x005Cu
#define D3D9_OP_TEXLDL          0x005Fu
#define D3D9_OP_COMMENT         0xFFFEu
#define D3D9_OP_END             0xFFFFu

static inline uint32_t d3d9_reg_type(uint32_t tok)
{
    return ((tok & D3D9_REGTYPE_MASK1) >> D3D9_REGTYPE_SHIFT1) |
           ((tok & D3D9_REGTYPE_MASK2) >> D3D9_REGTYPE_SHIFT2);
}

static inline uint32_t d3d9_reg_num(uint32_t tok)
{
    return tok & D3D9_REGNUM_MASK;
}

static const char *d3d9_vs_input_field(uint32_t usage, uint32_t usage_idx)
{
    switch (usage) {
    case D3D9_USAGE_POSITION:
    case D3D9_USAGE_POSITIONT: return (usage_idx == 0u) ? "in.position" : NULL;
    case D3D9_USAGE_NORMAL:    return (usage_idx == 0u) ? "in.normal" : NULL;
    case D3D9_USAGE_COLOR:
        if (usage_idx == 0u) return "in.color0";
        if (usage_idx == 1u) return "in.color1";
        return NULL;
    case D3D9_USAGE_TEXCOORD:
        switch (usage_idx) {
        case 0u: return "in.tex0"; case 1u: return "in.tex1";
        case 2u: return "in.tex2"; case 3u: return "in.tex3";
        case 4u: return "in.tex4"; case 5u: return "in.tex5";
        case 6u: return "in.tex6"; case 7u: return "in.tex7";
        default: return NULL;
        }
    case D3D9_USAGE_TANGENT:      return (usage_idx == 0u) ? "in.tangent" : NULL;
    case D3D9_USAGE_BINORMAL:     return (usage_idx == 0u) ? "in.binormal" : NULL;
    case D3D9_USAGE_BLENDWEIGHT:  return (usage_idx == 0u) ? "in.blendweight" : NULL;
    case D3D9_USAGE_BLENDINDICES: return (usage_idx == 0u) ? "in.blendindices" : NULL;
    default: return NULL;
    }
}

static const char *d3d9_varying_field(uint32_t usage, uint32_t usage_idx, BOOL is_vs_out)
{
    switch (usage) {
    case D3D9_USAGE_POSITION:
    case D3D9_USAGE_POSITIONT:
        if (usage_idx != 0u) return NULL;
        return is_vs_out ? "out.position" : "in.position";
    case D3D9_USAGE_COLOR:
        if (usage_idx == 0u) return is_vs_out ? "out.color0" : "in.color0";
        if (usage_idx == 1u) return is_vs_out ? "out.color1" : "in.color1";
        return NULL;
    case D3D9_USAGE_TEXCOORD:
        switch (usage_idx) {
        case 0u: return is_vs_out ? "out.tex0" : "in.tex0";
        case 1u: return is_vs_out ? "out.tex1" : "in.tex1";
        case 2u: return is_vs_out ? "out.tex2" : "in.tex2";
        case 3u: return is_vs_out ? "out.tex3" : "in.tex3";
        case 4u: return is_vs_out ? "out.tex4" : "in.tex4";
        case 5u: return is_vs_out ? "out.tex5" : "in.tex5";
        case 6u: return is_vs_out ? "out.tex6" : "in.tex6";
        case 7u: return is_vs_out ? "out.tex7" : "in.tex7";
        default: return NULL;
        }
    case D3D9_USAGE_FOG:
        if (usage_idx != 0u) return NULL;
        return is_vs_out ? "out.fog" : "float4(in.fog, 0.0f, 0.0f, 1.0f)";
    default:
        return NULL;
    }
}

typedef struct G7Sm23Translated {
    BOOL     ok;
    uint32_t sampler_cube_mask;
    BOOL     writes_depth;
} G7Sm23Translated;

static NSString *d3d9_format_swizzle(uint32_t tok)
{
    static const char ch[4] = {'x', 'y', 'z', 'w'};
    uint32_t swz = (tok & D3D9_SWIZZLE_MASK) >> D3D9_SWIZZLE_SHIFT;
    char buf[6] = {'.', ch[(swz >> 0) & 3u], ch[(swz >> 2) & 3u],
                        ch[(swz >> 4) & 3u], ch[(swz >> 6) & 3u], '\0'};
    return [NSString stringWithUTF8String:buf];
}

static NSString *d3d9_format_wmask(uint32_t wmask)
{
    static const char ch[4] = {'x', 'y', 'z', 'w'};
    char buf[6];
    int p = 0;
    buf[p++] = '.';
    for (int i = 0; i < 4; ++i) {
        if ((wmask & (1u << i)) != 0u)
            buf[p++] = ch[i];
    }
    buf[p] = '\0';
    return [NSString stringWithUTF8String:buf];
}

static NSString *d3d9_apply_srcmod(NSString *expr, uint32_t mod, BOOL *ok)
{
    switch (mod) {
    case 0x0u: return expr;
    case 0x1u: return [NSString stringWithFormat:@"(-(%@))", expr];
    case 0x2u: return [NSString stringWithFormat:@"((%@) - 0.5f)", expr];
    case 0x3u: return [NSString stringWithFormat:@"(-((%@) - 0.5f))", expr];
    case 0x4u: return [NSString stringWithFormat:@"(((%@) - 0.5f) * 2.0f)", expr];
    case 0x5u: return [NSString stringWithFormat:@"(-(((%@) - 0.5f) * 2.0f))", expr];
    case 0x6u: return [NSString stringWithFormat:@"(1.0f - (%@))", expr];
    case 0x7u: return [NSString stringWithFormat:@"((%@) * 2.0f)", expr];
    case 0x8u: return [NSString stringWithFormat:@"(-((%@) * 2.0f))", expr];
    case 0xBu: return [NSString stringWithFormat:@"abs(%@)", expr];
    case 0xCu: return [NSString stringWithFormat:@"(-abs(%@))", expr];
    default:
        *ok = NO;
        return @"float4(0.0f)";
    }
}

static NSString *d3d9_src_reg_base(uint32_t tok,
                                   BOOL is_ps,
                                   BOOL is_sm3,
                                   BOOL has_rel,
                                   const uint8_t def_const_present[256],
                                   const char *const vs_in_map[16],
                                   const char *const ps_in_map[16],
                                   BOOL *ok)
{
    if ((tok & D3D9_PARAM_BIT) == 0u) { *ok = NO; return @"float4(0.0f)"; }
    uint32_t rt = d3d9_reg_type(tok);
    uint32_t rn = d3d9_reg_num(tok);

    switch (rt) {
    case D3D9_RT_TEMP:
        if (rn >= 32u || has_rel) { *ok = NO; return @"float4(0.0f)"; }
        return [NSString stringWithFormat:@"r[%u]", rn];

    case D3D9_RT_CONST:
        if (rn >= 256u) { *ok = NO; return @"float4(0.0f)"; }
        if (has_rel) {
            if (is_ps) { *ok = NO; return @"float4(0.0f)"; }
            return [NSString stringWithFormat:@"c_buf[clamp(%d + a0.x, 0, 255)]", (int)rn];
        }
        if (def_const_present[rn])
            return [NSString stringWithFormat:@"dc_%u", rn];
        return [NSString stringWithFormat:@"c_buf[%u]", rn];

    case D3D9_RT_INPUT:
        if (rn >= 16u || has_rel) { *ok = NO; return @"float4(0.0f)"; }
        if (!is_ps) {
            if (!vs_in_map[rn]) {
                static const char *fb[4] = {"in.position", "in.normal", "in.color0", "in.tex0"};
                if (rn < 4u) return [NSString stringWithUTF8String:fb[rn]];
                *ok = NO; return @"float4(0.0f)";
            }
            return [NSString stringWithUTF8String:vs_in_map[rn]];
        } else {
            if (is_sm3) {
                if (!ps_in_map[rn]) { *ok = NO; return @"float4(0.0f)"; }
                return [NSString stringWithUTF8String:ps_in_map[rn]];
            } else {
                if (rn == 0u) return @"in.color0";
                if (rn == 1u) return @"in.color1";
                *ok = NO; return @"float4(0.0f)";
            }
        }

    case D3D9_RT_TEXTURE:
        if (!is_ps || rn >= 8u || has_rel) { *ok = NO; return @"float4(0.0f)"; }
        return [NSString stringWithFormat:@"in.tex%u", rn];

    case D3D9_RT_MISCTYPE:
        if (!is_ps || !is_sm3 || has_rel) { *ok = NO; return @"float4(0.0f)"; }
        if (rn == 0u) return @"float4(in.position.xy - 0.5f, 0.0f, 0.0f)";
        if (rn == 1u) return @"float4(is_front ? 1.0f : -1.0f, 0.0f, 0.0f, 0.0f)";
        *ok = NO; return @"float4(0.0f)";

    default:
        *ok = NO;
        return @"float4(0.0f)";
    }
}

static NSString *d3d9_emit_src(uint32_t tok,
                               BOOL is_ps,
                               BOOL is_sm3,
                               BOOL has_rel,
                               const uint8_t def_const_present[256],
                               const char *const vs_in_map[16],
                               const char *const ps_in_map[16],
                               BOOL *ok)
{
    NSString *base = d3d9_src_reg_base(tok, is_ps, is_sm3, has_rel,
                                       def_const_present, vs_in_map, ps_in_map, ok);
    if (!*ok) return @"float4(0.0f)";
    NSString *swz = d3d9_format_swizzle(tok);
    NSString *expr = [NSString stringWithFormat:@"(%@)%@", base, swz];
    uint32_t mod = (tok & D3D9_SRCMOD_MASK) >> D3D9_SRCMOD_SHIFT;
    return d3d9_apply_srcmod(expr, mod, ok);
}

static NSString *d3d9_dst_reg_name(uint32_t tok,
                                   BOOL is_ps,
                                   BOOL is_sm3,
                                   BOOL *is_scalar_depth,
                                   BOOL *is_scalar_fog,
                                   BOOL *writes_pos,
                                   uint32_t *vs_o_written_mask,
                                   BOOL *writes_color0,
                                   BOOL *ok)
{
    *is_scalar_depth = NO;
    *is_scalar_fog = NO;
    if ((tok & D3D9_PARAM_BIT) == 0u || (tok & D3D9_ADDRMODE_REL) != 0u) {
        *ok = NO; return @"r[0]";
    }
    uint32_t rt = d3d9_reg_type(tok);
    uint32_t rn = d3d9_reg_num(tok);
    uint32_t wmask = (tok & D3D9_WRITEMASK_ALL) >> D3D9_WRITEMASK_SHIFT;
    if (wmask == 0u) { *ok = NO; return @"r[0]"; }

    if (rt == D3D9_RT_TEMP) {
        if (rn >= 32u) { *ok = NO; return @"r[0]"; }
        return [NSString stringWithFormat:@"r[%u]", rn];
    }

    if (is_ps) {
        if (rt == D3D9_RT_COLOROUT && rn == 0u) { *writes_color0 = YES; return @"oC0"; }
        if (rt == D3D9_RT_DEPTHOUT && rn == 0u) { *is_scalar_depth = YES; return @"oDepth"; }
        *ok = NO; return @"r[0]";
    } else {
        if (rt == D3D9_RT_RASTOUT) {
            if (rn == 0u) { *writes_pos = YES; return @"out.position"; }
            if (rn == 1u) { *is_scalar_fog = YES; return @"out.fog"; }
            if (rn == 2u) { return @"oPts"; }
            *ok = NO; return @"r[0]";
        }
        if (rt == D3D9_RT_ATTROUT) {
            if (rn == 0u) return @"out.color0";
            if (rn == 1u) return @"out.color1";
            *ok = NO; return @"r[0]";
        }
        if (rt == D3D9_RT_TEXCRDOUT) {
            if (is_sm3) {
                if (rn >= 12u) { *ok = NO; return @"r[0]"; }
                *vs_o_written_mask |= (1u << rn);
                return [NSString stringWithFormat:@"o_reg[%u]", rn];
            } else {
                if (rn >= 8u) { *ok = NO; return @"r[0]"; }
                return [NSString stringWithFormat:@"out.tex%u", rn];
            }
        }
        *ok = NO; return @"r[0]";
    }
}

static void d3d9_emit_store(NSMutableString *body,
                            uint32_t dst_tok,
                            NSString *rhs_expr,
                            BOOL is_ps,
                            BOOL is_sm3,
                            BOOL *writes_pos,
                            uint32_t *vs_o_written_mask,
                            BOOL *writes_color0,
                            BOOL *writes_depth,
                            BOOL *ok)
{
    BOOL is_depth = NO, is_fog = NO;
    NSString *dst_name = d3d9_dst_reg_name(dst_tok, is_ps, is_sm3, &is_depth, &is_fog,
                                           writes_pos, vs_o_written_mask, writes_color0, ok);
    if (!*ok) return;
    uint32_t wmask = (dst_tok & D3D9_WRITEMASK_ALL) >> D3D9_WRITEMASK_SHIFT;
    BOOL sat = (dst_tok & D3D9_DSTMOD_SAT) != 0u;
    NSString *val = sat ? [NSString stringWithFormat:@"saturate(%@)", rhs_expr] : rhs_expr;

    if (is_depth) {
        *writes_depth = YES;
        [body appendFormat:@"  { float4 _t = (%@); oDepth = _t.x; }\n", val];
    } else if (is_fog) {
        [body appendFormat:@"  { float4 _t = (%@); out.fog = _t.x; }\n", val];
    } else if (wmask == 0xFu) {
        [body appendFormat:@"  %@ = (%@);\n", dst_name, val];
    } else {
        NSString *wm = d3d9_format_wmask(wmask);
        [body appendFormat:@"  { float4 _t = (%@); %@%@ = _t%@; }\n", val, dst_name, wm, wm];
    }
}

static const char *d3d9_cmp_op_str(uint32_t cmp_code)
{
    switch (cmp_code) {
    case 1u: return ">";
    case 2u: return "==";
    case 3u: return ">=";
    case 4u: return "<";
    case 5u: return "!=";
    case 6u: return "<=";
    default: return NULL;
    }
}

static NSString *g7_translate_d3d9_sm23_to_msl(const uint32_t *words,
                                               uint32_t word_count,
                                               uint32_t expected_stage, /* 0=VS, 1=PS */
                                               G7Sm23Translated *meta_out)
{
    memset(meta_out, 0, sizeof(*meta_out));
    if (!words || word_count < 2u || word_count > (G7_3D_MAX_SHADER_BC_BYTES / 4u))
        return nil;

    uint32_t ver = words[0];
    BOOL is_ps = NO;
    BOOL is_sm3 = NO;
    if (ver == 0xFFFE0101u || ver == 0xFFFE0200u || ver == 0xFFFE0201u || ver == 0xFFFE0300u) {
        is_ps = NO;
        is_sm3 = (ver == 0xFFFE0300u);
    } else if (ver == 0xFFFF0200u || ver == 0xFFFF0201u || ver == 0xFFFF0300u) {
        is_ps = YES;
        is_sm3 = (ver == 0xFFFF0300u);
    } else {
        return nil;
    }

    if ((expected_stage == 0u && is_ps) || (expected_stage == 1u && !is_ps))
        return nil;

    uint8_t  def_const_present[256] = {0};
    uint32_t def_const_bits[256][4];
    uint8_t  def_bool_present[16] = {0};
    uint8_t  def_bool_val[16] = {0};
    uint8_t  def_int_present[16] = {0};
    int32_t  def_int_val[16][4];

    const char *vs_in_map[16] = {0};
    const char *vs_out_map[12] = {0};
    BOOL        vs_out_is_fog[12] = {0};
    int         vs_out_pos_reg = -1;
    const char *ps_in_map[16] = {0};
    uint8_t     sampler_kind[8] = {0}; /* 0=2D, 1=CUBE */
    uint32_t    sampler_cube_mask = 0u;

    NSMutableString *body = [NSMutableString stringWithCapacity:4096];
    BOOL     ok = YES;
    BOOL     found_end = NO;
    BOOL     writes_pos = NO;
    uint32_t vs_o_written_mask = 0u;
    BOOL     writes_color0 = NO;
    BOOL     writes_depth = NO;

    uint8_t  flow_stack[G7_R3D_MAX_FLOW_DEPTH];
    uint32_t flow_sp = 0u;
    uint32_t rep_counter = 0u;

    uint32_t idx = 1u;
    while (idx < word_count && ok) {
        uint32_t tok = words[idx++];
        if (tok == D3D9_OP_END) {
            if (idx != word_count) ok = NO;
            found_end = YES;
            break;
        }

        uint32_t op = tok & D3D9_OP_MASK;
        if (op == D3D9_OP_COMMENT) {
            if ((tok & D3D9_PARAM_BIT) != 0u) { ok = NO; break; }
            uint32_t cwords = (tok & D3D9_COMMENT_MASK) >> D3D9_COMMENT_SHIFT;
            if (cwords > word_count - idx) { ok = NO; break; }
            idx += cwords;
            continue;
        }

        if ((tok & D3D9_INST_RSVD_MASK) != 0u) { ok = NO; break; }

        uint32_t ctrl = (tok & D3D9_CTRL_MASK) >> D3D9_CTRL_SHIFT;
        uint32_t inst_len = (tok & D3D9_INSTLEN_MASK) >> D3D9_INSTLEN_SHIFT;

        if (ver == 0xFFFE0101u && inst_len == 0u && op != D3D9_OP_NOP) {
            switch (op) {
            case D3D9_OP_MOV: case D3D9_OP_RCP: case D3D9_OP_RSQ:
            case D3D9_OP_FRC: case D3D9_OP_EXP: case D3D9_OP_EXPP:
            case D3D9_OP_LOG: case D3D9_OP_LOGP: case D3D9_OP_LIT:
            case D3D9_OP_MOVA: inst_len = 2u; break;
            case D3D9_OP_ADD: case D3D9_OP_SUB: case D3D9_OP_MUL:
            case D3D9_OP_DP3: case D3D9_OP_DP4: case D3D9_OP_MIN:
            case D3D9_OP_MAX: case D3D9_OP_SLT: case D3D9_OP_SGE:
            case D3D9_OP_DST: case D3D9_OP_M4x4: case D3D9_OP_M4x3:
            case D3D9_OP_M3x4: case D3D9_OP_M3x3: case D3D9_OP_M3x2: inst_len = 3u; break;
            case D3D9_OP_MAD: inst_len = 4u; break;
            case D3D9_OP_DEF: inst_len = 5u; break;
            default: ok = NO; break;
            }
            if (!ok) break;
        }

        if (inst_len > word_count - idx) { ok = NO; break; }
        uint32_t next_idx = idx + inst_len;

        if (op == D3D9_OP_NOP) { idx = next_idx; continue; }

        if (op == D3D9_OP_DCL) {
            if (inst_len != 2u) { ok = NO; break; }
            uint32_t dcl_tok = words[idx];
            uint32_t dst_tok = words[idx + 1u];
            if ((dcl_tok & D3D9_PARAM_BIT) == 0u || (dst_tok & D3D9_PARAM_BIT) == 0u) {
                ok = NO; break;
            }
            uint32_t rt = d3d9_reg_type(dst_tok);
            uint32_t rn = d3d9_reg_num(dst_tok);

            if (rt == D3D9_RT_SAMPLER) {
                if (rn >= 8u) { ok = NO; break; }
                uint32_t ttype = dcl_tok & D3D9_DCL_TEX_MASK;
                if (ttype == D3D9_DCL_TEX_CUBE) {
                    sampler_kind[rn] = 1u;
                    sampler_cube_mask |= (1u << rn);
                } else if (ttype == D3D9_DCL_TEX_2D || ttype == 0u) {
                    sampler_kind[rn] = 0u;
                } else {
                    ok = NO; break;
                }
            } else if (!is_ps && rt == D3D9_RT_INPUT) {
                if (rn >= 16u) { ok = NO; break; }
                const char *fld = d3d9_vs_input_field(dcl_tok & 0x1Fu, (dcl_tok >> 16u) & 0x0Fu);
                if (!fld) { ok = NO; break; }
                vs_in_map[rn] = fld;
            } else if (!is_ps && is_sm3 && rt == D3D9_RT_TEXCRDOUT) {
                if (rn >= 12u) { ok = NO; break; }
                uint32_t usage = dcl_tok & 0x1Fu;
                uint32_t uidx  = (dcl_tok >> 16u) & 0x0Fu;
                const char *fld = d3d9_varying_field(usage, uidx, YES);
                if (!fld) { ok = NO; break; }
                vs_out_map[rn] = fld;
                vs_out_is_fog[rn] = (usage == D3D9_USAGE_FOG);
                if (usage == D3D9_USAGE_POSITION || usage == D3D9_USAGE_POSITIONT)
                    vs_out_pos_reg = (int)rn;
            } else if (is_ps && is_sm3 && rt == D3D9_RT_INPUT) {
                if (rn >= 16u) { ok = NO; break; }
                const char *fld = d3d9_varying_field(dcl_tok & 0x1Fu, (dcl_tok >> 16u) & 0x0Fu, NO);
                if (!fld) { ok = NO; break; }
                ps_in_map[rn] = fld;
            } else if (is_ps && (rt == D3D9_RT_INPUT || rt == D3D9_RT_TEXTURE || rt == D3D9_RT_MISCTYPE)) {
                if (rt == D3D9_RT_INPUT && rn >= 2u) { ok = NO; break; }
                if (rt == D3D9_RT_TEXTURE && rn >= 8u) { ok = NO; break; }
                if (rt == D3D9_RT_MISCTYPE && rn >= 2u) { ok = NO; break; }
            } else {
                ok = NO; break;
            }
            idx = next_idx;
            continue;
        }

        if (op == D3D9_OP_DEF) {
            if (inst_len != 5u) { ok = NO; break; }
            uint32_t dst_tok = words[idx];
            if ((dst_tok & D3D9_PARAM_BIT) == 0u || d3d9_reg_type(dst_tok) != D3D9_RT_CONST) {
                ok = NO; break;
            }
            uint32_t rn = d3d9_reg_num(dst_tok);
            if (rn >= 256u) { ok = NO; break; }
            for (int c = 0; c < 4; ++c) {
                uint32_t bits = words[idx + 1u + (uint32_t)c];
                if (!g7_3d_f32_bits_finite(bits)) { ok = NO; break; }
                def_const_bits[rn][c] = bits;
            }
            def_const_present[rn] = 1u;
            idx = next_idx;
            continue;
        }

        if (op == D3D9_OP_DEFB) {
            if (inst_len != 2u) { ok = NO; break; }
            uint32_t dst_tok = words[idx];
            if ((dst_tok & D3D9_PARAM_BIT) == 0u || d3d9_reg_type(dst_tok) != D3D9_RT_CONSTBOOL) {
                ok = NO; break;
            }
            uint32_t rn = d3d9_reg_num(dst_tok);
            if (rn >= 16u) { ok = NO; break; }
            def_bool_present[rn] = 1u;
            def_bool_val[rn] = (words[idx + 1u] != 0u) ? 1u : 0u;
            idx = next_idx;
            continue;
        }

        if (op == D3D9_OP_DEFI) {
            if (inst_len != 5u) { ok = NO; break; }
            uint32_t dst_tok = words[idx];
            if ((dst_tok & D3D9_PARAM_BIT) == 0u || d3d9_reg_type(dst_tok) != D3D9_RT_CONSTINT) {
                ok = NO; break;
            }
            uint32_t rn = d3d9_reg_num(dst_tok);
            if (rn >= 16u) { ok = NO; break; }
            def_int_present[rn] = 1u;
            for (int c = 0; c < 4; ++c)
                def_int_val[rn][c] = (int32_t)words[idx + 1u + (uint32_t)c];
            idx = next_idx;
            continue;
        }

        uint32_t cur = idx;
        #define READ_SRC_OP(out_str) do { \
            if (cur >= next_idx) { ok = NO; break; } \
            uint32_t _st = words[cur++]; \
            BOOL _rel = (_st & D3D9_ADDRMODE_REL) != 0u; \
            if (_rel) { if (cur >= next_idx) { ok = NO; break; } cur++; } \
            out_str = d3d9_emit_src(_st, is_ps, is_sm3, _rel, def_const_present, vs_in_map, ps_in_map, &ok); \
        } while (0)

        /* Control Flow */
        if (op == D3D9_OP_IF) {
            if (inst_len != 1u || flow_sp >= G7_R3D_MAX_FLOW_DEPTH) { ok = NO; break; }
            uint32_t btok = words[cur];
            if ((btok & D3D9_PARAM_BIT) == 0u || d3d9_reg_type(btok) != D3D9_RT_CONSTBOOL) {
                ok = NO; break;
            }
            uint32_t bn = d3d9_reg_num(btok);
            if (bn >= 16u) { ok = NO; break; }
            flow_stack[flow_sp++] = 1u;
            [body appendFormat:@"  if (b_reg[%u]) {\n", bn];
            idx = next_idx;
            continue;
        }
        if (op == D3D9_OP_IFC) {
            if (flow_sp >= G7_R3D_MAX_FLOW_DEPTH) { ok = NO; break; }
            const char *cmp_s = d3d9_cmp_op_str(ctrl & 7u);
            if (!cmp_s) { ok = NO; break; }
            NSString *s0 = nil, *s1 = nil;
            READ_SRC_OP(s0);
            if (ok) READ_SRC_OP(s1);
            if (!ok || cur != next_idx) { ok = NO; break; }
            flow_stack[flow_sp++] = 1u;
            [body appendFormat:@"  if ((%@).x %s (%@).x) {\n", s0, cmp_s, s1];
            idx = next_idx;
            continue;
        }
        if (op == D3D9_OP_ELSE) {
            if (inst_len != 0u || flow_sp == 0u || flow_stack[flow_sp - 1u] != 1u) { ok = NO; break; }
            flow_stack[flow_sp - 1u] = 2u;
            [body appendString:@"  } else {\n"];
            idx = next_idx;
            continue;
        }
        if (op == D3D9_OP_ENDIF) {
            if (inst_len != 0u || flow_sp == 0u ||
                (flow_stack[flow_sp - 1u] != 1u && flow_stack[flow_sp - 1u] != 2u)) { ok = NO; break; }
            flow_sp--;
            [body appendString:@"  }\n"];
            idx = next_idx;
            continue;
        }
        if (op == D3D9_OP_REP) {
            if (inst_len != 1u || flow_sp >= G7_R3D_MAX_FLOW_DEPTH) { ok = NO; break; }
            uint32_t itok = words[cur];
            if ((itok & D3D9_PARAM_BIT) == 0u || d3d9_reg_type(itok) != D3D9_RT_CONSTINT) {
                ok = NO; break;
            }
            uint32_t inum = d3d9_reg_num(itok);
            if (inum >= 16u) { ok = NO; break; }
            flow_stack[flow_sp++] = 3u;
            uint32_t rid = rep_counter++;
            [body appendFormat:@"  for (int _rep_%u = 0, _repn_%u = clamp(i_reg[%u].x, 0, 255); _rep_%u < _repn_%u; ++_rep_%u) {\n",
                               rid, rid, inum, rid, rid, rid];
            idx = next_idx;
            continue;
        }
        if (op == D3D9_OP_ENDREP) {
            if (inst_len != 0u || flow_sp == 0u || flow_stack[flow_sp - 1u] != 3u) { ok = NO; break; }
            flow_sp--;
            [body appendString:@"  }\n"];
            idx = next_idx;
            continue;
        }
        if (op == D3D9_OP_BREAK) {
            if (inst_len != 0u) { ok = NO; break; }
            [body appendString:@"    break;\n"];
            idx = next_idx;
            continue;
        }
        if (op == D3D9_OP_BREAKC) {
            const char *cmp_s = d3d9_cmp_op_str(ctrl & 7u);
            if (!cmp_s) { ok = NO; break; }
            NSString *s0 = nil, *s1 = nil;
            READ_SRC_OP(s0);
            if (ok) READ_SRC_OP(s1);
            if (!ok || cur != next_idx) { ok = NO; break; }
            [body appendFormat:@"    if ((%@).x %s (%@).x) break;\n", s0, cmp_s, s1];
            idx = next_idx;
            continue;
        }

        if (op == D3D9_OP_TEXKILL) {
            if (!is_ps || inst_len != 1u) { ok = NO; break; }
            uint32_t ttok = words[cur++];
            NSString *s0 = d3d9_src_reg_base(ttok, is_ps, is_sm3, NO, def_const_present, vs_in_map, ps_in_map, &ok);
            if (!ok) break;
            [body appendFormat:@"  if (any((%@).xyz < 0.0f)) { discard_fragment(); }\n", s0];
            idx = next_idx;
            continue;
        }

        if (cur >= next_idx) { ok = NO; break; }
        uint32_t dst_tok = words[cur++];

        if (op == D3D9_OP_MOVA) {
            if (is_ps || d3d9_reg_type(dst_tok) != D3D9_RT_TEXTURE || d3d9_reg_num(dst_tok) != 0u) {
                ok = NO; break;
            }
            NSString *s0 = nil;
            READ_SRC_OP(s0);
            if (!ok || cur != next_idx) { ok = NO; break; }
            [body appendFormat:@"  a0 = int4(round(%@));\n", s0];
            idx = next_idx;
            continue;
        }

        if (op == D3D9_OP_TEX || op == D3D9_OP_TEXLDL) {
            if (op == D3D9_OP_TEX && !is_ps) { ok = NO; break; }
            NSString *coord = nil;
            READ_SRC_OP(coord);
            if (!ok || cur >= next_idx) { ok = NO; break; }
            uint32_t stok = words[cur++];
            if ((stok & D3D9_PARAM_BIT) == 0u || d3d9_reg_type(stok) != D3D9_RT_SAMPLER || cur != next_idx) {
                ok = NO; break;
            }
            uint32_t snum = d3d9_reg_num(stok);
            if (snum >= 8u) { ok = NO; break; }
            BOOL is_cube = (sampler_kind[snum] == 1u);
            NSString *samp_expr = nil;
            if (op == D3D9_OP_TEXLDL) {
                samp_expr = is_cube
                    ? [NSString stringWithFormat:@"texcube[%u].sample(samp[%u], (%@).xyz, level((%@).w))", snum, snum, coord, coord]
                    : [NSString stringWithFormat:@"tex2d[%u].sample(samp[%u], (%@).xy, level((%@).w))", snum, snum, coord, coord];
            } else if (ctrl == 1u) {
                samp_expr = is_cube
                    ? [NSString stringWithFormat:@"texcube[%u].sample(samp[%u], (%@).xyz / (%@).w)", snum, snum, coord, coord]
                    : [NSString stringWithFormat:@"tex2d[%u].sample(samp[%u], (%@).xy / (%@).w)", snum, snum, coord, coord];
            } else if (ctrl == 2u) {
                samp_expr = is_cube
                    ? [NSString stringWithFormat:@"texcube[%u].sample(samp[%u], (%@).xyz, bias((%@).w))", snum, snum, coord, coord]
                    : [NSString stringWithFormat:@"tex2d[%u].sample(samp[%u], (%@).xy, bias((%@).w))", snum, snum, coord, coord];
            } else if (ctrl == 0u) {
                samp_expr = is_cube
                    ? [NSString stringWithFormat:@"texcube[%u].sample(samp[%u], (%@).xyz)", snum, snum, coord]
                    : [NSString stringWithFormat:@"tex2d[%u].sample(samp[%u], (%@).xy)", snum, snum, coord];
            } else {
                ok = NO; break;
            }
            NSString *sswz = d3d9_format_swizzle(stok);
            NSString *full_samp = [NSString stringWithFormat:@"(%@)%@", samp_expr, sswz];
            d3d9_emit_store(body, dst_tok, full_samp, is_ps, is_sm3,
                            &writes_pos, &vs_o_written_mask, &writes_color0, &writes_depth, &ok);
            idx = next_idx;
            continue;
        }

        if (op == D3D9_OP_M4x4 || op == D3D9_OP_M4x3 || op == D3D9_OP_M3x4 ||
            op == D3D9_OP_M3x3 || op == D3D9_OP_M3x2) {
            uint32_t rows = (op == D3D9_OP_M4x4 || op == D3D9_OP_M3x4) ? 4u
                          : (op == D3D9_OP_M4x3 || op == D3D9_OP_M3x3) ? 3u : 2u;
            BOOL is_dp4 = (op == D3D9_OP_M4x4 || op == D3D9_OP_M4x3);
            NSString *s0 = nil;
            READ_SRC_OP(s0);
            if (!ok || cur >= next_idx) { ok = NO; break; }
            uint32_t mtok = words[cur++];
            BOOL mrel = (mtok & D3D9_ADDRMODE_REL) != 0u;
            if (mrel) { if (cur >= next_idx) { ok = NO; break; } cur++; }
            if (cur != next_idx || (mtok & D3D9_PARAM_BIT) == 0u) { ok = NO; break; }
            uint32_t mrt = d3d9_reg_type(mtok);
            uint32_t mrn = d3d9_reg_num(mtok);
            if (mrt != D3D9_RT_CONST && mrt != D3D9_RT_TEMP) { ok = NO; break; }
            uint32_t limit = (mrt == D3D9_RT_CONST) ? 256u : 32u;
            if (mrn + rows > limit) { ok = NO; break; }

            NSString *row_expr[4];
            for (uint32_t r = 0u; r < 4u; ++r) {
                if (r < rows) {
                    uint32_t rtok = (mtok & ~D3D9_REGNUM_MASK) | ((mrn + r) & D3D9_REGNUM_MASK);
                    NSString *mreg = d3d9_emit_src(rtok, is_ps, is_sm3, mrel,
                                                   def_const_present, vs_in_map, ps_in_map, &ok);
                    row_expr[r] = is_dp4
                        ? [NSString stringWithFormat:@"dot((%@), (%@))", s0, mreg]
                        : [NSString stringWithFormat:@"dot((%@).xyz, (%@).xyz)", s0, mreg];
                } else {
                    row_expr[r] = @"0.0f";
                }
            }
            NSString *res = [NSString stringWithFormat:@"float4(%@, %@, %@, %@)",
                                                       row_expr[0], row_expr[1], row_expr[2], row_expr[3]];
            d3d9_emit_store(body, dst_tok, res, is_ps, is_sm3,
                            &writes_pos, &vs_o_written_mask, &writes_color0, &writes_depth, &ok);
            idx = next_idx;
            continue;
        }

        if (op == D3D9_OP_SINCOS) {
            NSString *s0 = nil;
            READ_SRC_OP(s0);
            if (!ok) break;
            while (cur < next_idx && ok) {
                NSString *unused = nil;
                READ_SRC_OP(unused);
                (void)unused;
            }
            if (!ok || cur != next_idx) { ok = NO; break; }
            NSString *res = [NSString stringWithFormat:@"g7_sincos((%@).x)", s0];
            d3d9_emit_store(body, dst_tok, res, is_ps, is_sm3,
                            &writes_pos, &vs_o_written_mask, &writes_color0, &writes_depth, &ok);
            idx = next_idx;
            continue;
        }

        if (op == D3D9_OP_MOV || op == D3D9_OP_FRC || op == D3D9_OP_ABS ||
            op == D3D9_OP_RCP || op == D3D9_OP_RSQ || op == D3D9_OP_EXP ||
            op == D3D9_OP_EXPP || op == D3D9_OP_LOG || op == D3D9_OP_LOGP ||
            op == D3D9_OP_NRM || op == D3D9_OP_LIT || op == D3D9_OP_DSX ||
            op == D3D9_OP_DSY) {
            NSString *s0 = nil;
            READ_SRC_OP(s0);
            if (!ok || cur != next_idx) { ok = NO; break; }
            NSString *res = nil;
            switch (op) {
            case D3D9_OP_MOV:  res = s0; break;
            case D3D9_OP_FRC:  res = [NSString stringWithFormat:@"fract(%@)", s0]; break;
            case D3D9_OP_ABS:  res = [NSString stringWithFormat:@"abs(%@)", s0]; break;
            case D3D9_OP_RCP:  res = [NSString stringWithFormat:@"float4(g7_rcp((%@).x))", s0]; break;
            case D3D9_OP_RSQ:  res = [NSString stringWithFormat:@"float4(g7_rsq((%@).x))", s0]; break;
            case D3D9_OP_EXP:
            case D3D9_OP_EXPP: res = [NSString stringWithFormat:@"float4(g7_exp2((%@).x))", s0]; break;
            case D3D9_OP_LOG:
            case D3D9_OP_LOGP: res = [NSString stringWithFormat:@"float4(g7_log2((%@).x))", s0]; break;
            case D3D9_OP_NRM:  res = [NSString stringWithFormat:@"g7_nrm(%@)", s0]; break;
            case D3D9_OP_LIT:  res = [NSString stringWithFormat:@"g7_lit(%@)", s0]; break;
            case D3D9_OP_DSX:
                if (!is_ps) { ok = NO; break; }
                res = [NSString stringWithFormat:@"dfdx(%@)", s0]; break;
            case D3D9_OP_DSY:
                if (!is_ps) { ok = NO; break; }
                res = [NSString stringWithFormat:@"dfdy(%@)", s0]; break;
            default: ok = NO; break;
            }
            if (!ok) break;
            d3d9_emit_store(body, dst_tok, res, is_ps, is_sm3,
                            &writes_pos, &vs_o_written_mask, &writes_color0, &writes_depth, &ok);
            idx = next_idx;
            continue;
        }

        if (op == D3D9_OP_ADD || op == D3D9_OP_SUB || op == D3D9_OP_MUL ||
            op == D3D9_OP_DP3 || op == D3D9_OP_DP4 || op == D3D9_OP_MIN ||
            op == D3D9_OP_MAX || op == D3D9_OP_SLT || op == D3D9_OP_SGE ||
            op == D3D9_OP_POW || op == D3D9_OP_CRS || op == D3D9_OP_DST) {
            NSString *s0 = nil, *s1 = nil;
            READ_SRC_OP(s0);
            if (ok) READ_SRC_OP(s1);
            if (!ok || cur != next_idx) { ok = NO; break; }
            NSString *res = nil;
            switch (op) {
            case D3D9_OP_ADD: res = [NSString stringWithFormat:@"((%@) + (%@))", s0, s1]; break;
            case D3D9_OP_SUB: res = [NSString stringWithFormat:@"((%@) - (%@))", s0, s1]; break;
            case D3D9_OP_MUL: res = [NSString stringWithFormat:@"((%@) * (%@))", s0, s1]; break;
            case D3D9_OP_DP3: res = [NSString stringWithFormat:@"float4(dot((%@).xyz, (%@).xyz))", s0, s1]; break;
            case D3D9_OP_DP4: res = [NSString stringWithFormat:@"float4(dot((%@), (%@)))", s0, s1]; break;
            case D3D9_OP_MIN: res = [NSString stringWithFormat:@"min((%@), (%@))", s0, s1]; break;
            case D3D9_OP_MAX: res = [NSString stringWithFormat:@"max((%@), (%@))", s0, s1]; break;
            case D3D9_OP_SLT: res = [NSString stringWithFormat:@"select(float4(0.0f), float4(1.0f), (%@) < (%@))", s0, s1]; break;
            case D3D9_OP_SGE: res = [NSString stringWithFormat:@"select(float4(0.0f), float4(1.0f), (%@) >= (%@))", s0, s1]; break;
            case D3D9_OP_POW: res = [NSString stringWithFormat:@"float4(g7_pow((%@).x, (%@).x))", s0, s1]; break;
            case D3D9_OP_CRS: res = [NSString stringWithFormat:@"float4(cross((%@).xyz, (%@).xyz), 0.0f)", s0, s1]; break;
            case D3D9_OP_DST: res = [NSString stringWithFormat:@"float4(1.0f, (%@).y * (%@).y, (%@).z, (%@).w)", s0, s1, s0, s1]; break;
            default: ok = NO; break;
            }
            if (!ok) break;
            d3d9_emit_store(body, dst_tok, res, is_ps, is_sm3,
                            &writes_pos, &vs_o_written_mask, &writes_color0, &writes_depth, &ok);
            idx = next_idx;
            continue;
        }

        if (op == D3D9_OP_MAD || op == D3D9_OP_LRP || op == D3D9_OP_CMP ||
            op == D3D9_OP_CND || op == D3D9_OP_DP2ADD || op == D3D9_OP_SGN ||
            (op == D3D9_OP_DP2ADD_LEGACY && inst_len == 4u)) {
            NSString *s0 = nil, *s1 = nil, *s2 = nil;
            READ_SRC_OP(s0);
            if (ok) READ_SRC_OP(s1);
            if (ok) READ_SRC_OP(s2);
            if (!ok || cur != next_idx) { ok = NO; break; }
            NSString *res = nil;
            switch (op) {
            case D3D9_OP_MAD:
                res = [NSString stringWithFormat:@"((%@) * (%@) + (%@))", s0, s1, s2]; break;
            case D3D9_OP_LRP:
                res = [NSString stringWithFormat:@"mix((%@), (%@), (%@))", s2, s1, s0]; break;
            case D3D9_OP_CMP:
                res = [NSString stringWithFormat:@"select((%@), (%@), (%@) >= 0.0f)", s2, s1, s0]; break;
            case D3D9_OP_CND:
                res = [NSString stringWithFormat:@"select((%@), (%@), (%@) > 0.5f)", s2, s1, s0]; break;
            case D3D9_OP_DP2ADD:
            case D3D9_OP_DP2ADD_LEGACY:
                res = [NSString stringWithFormat:@"float4(dot((%@).xy, (%@).xy) + (%@).x)", s0, s1, s2]; break;
            case D3D9_OP_SGN:
                res = [NSString stringWithFormat:@"sign(%@)", s0]; break;
            default: ok = NO; break;
            }
            if (!ok) break;
            d3d9_emit_store(body, dst_tok, res, is_ps, is_sm3,
                            &writes_pos, &vs_o_written_mask, &writes_color0, &writes_depth, &ok);
            idx = next_idx;
            continue;
        }

        #undef READ_SRC_OP

        ok = NO;
        break;
    }

    if (!ok || !found_end || flow_sp != 0u) return nil;
    if (!is_ps && !is_sm3 && !writes_pos) return nil;
    if (!is_ps && is_sm3 && (vs_out_pos_reg < 0 || (vs_o_written_mask & (1u << (uint32_t)vs_out_pos_reg)) == 0u))
        return nil;
    if (is_ps && !writes_color0) return nil;

    NSMutableString *msl = [NSMutableString stringWithCapacity:8192];
    [msl appendString:
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n\n"
        @"struct G7R3dVertIn {\n"
        @"    float4 position     [[attribute(0)]];\n"
        @"    float4 normal       [[attribute(1)]];\n"
        @"    float4 color0       [[attribute(2)]];\n"
        @"    float4 color1       [[attribute(3)]];\n"
        @"    float4 tex0         [[attribute(4)]];\n"
        @"    float4 tex1         [[attribute(5)]];\n"
        @"    float4 tex2         [[attribute(6)]];\n"
        @"    float4 tex3         [[attribute(7)]];\n"
        @"    float4 tex4         [[attribute(8)]];\n"
        @"    float4 tex5         [[attribute(9)]];\n"
        @"    float4 tex6         [[attribute(10)]];\n"
        @"    float4 tex7         [[attribute(11)]];\n"
        @"    float4 tangent      [[attribute(12)]];\n"
        @"    float4 binormal     [[attribute(13)]];\n"
        @"    float4 blendweight  [[attribute(14)]];\n"
        @"    float4 blendindices [[attribute(15)]];\n"
        @"};\n\n"
        @"struct G7R3dVaryings {\n"
        @"    float4 position [[position]];\n"
        @"    float4 color0   [[user(locn0)]];\n"
        @"    float4 color1   [[user(locn1)]];\n"
        @"    float4 tex0     [[user(locn2)]];\n"
        @"    float4 tex1     [[user(locn3)]];\n"
        @"    float4 tex2     [[user(locn4)]];\n"
        @"    float4 tex3     [[user(locn5)]];\n"
        @"    float4 tex4     [[user(locn6)]];\n"
        @"    float4 tex5     [[user(locn7)]];\n"
        @"    float4 tex6     [[user(locn8)]];\n"
        @"    float4 tex7     [[user(locn9)]];\n"
        @"    float  fog      [[user(locn10)]];\n"
        @"};\n\n"
        @"struct G7R3dVsUniforms {\n"
        @"    float4   wvp[4];\n"
        @"    float4   viewport;\n"
        @"    uint32_t flags;\n"
        @"    uint32_t bool_mask;\n"
        @"    uint32_t fog_mode;\n"
        @"    uint32_t pad0;\n"
        @"    float4   fog_params;\n"
        @"    int4     i_consts[16];\n"
        @"};\n\n"
        @"struct G7R3dTssStage {\n"
        @"    uint32_t color_op;\n"
        @"    uint32_t color_arg;\n"
        @"    uint32_t alpha_op;\n"
        @"    uint32_t alpha_arg;\n"
        @"};\n\n"
        @"struct G7R3dPsUniforms {\n"
        @"    uint32_t      alpha_test_enable;\n"
        @"    uint32_t      alpha_func;\n"
        @"    float         alpha_ref;\n"
        @"    uint32_t      flags;\n"
        @"    uint32_t      tex_bound_mask;\n"
        @"    uint32_t      tex_is_cube_mask;\n"
        @"    uint32_t      tex_srgb_mask;\n"
        @"    uint32_t      bool_mask;\n"
        @"    float4        texture_factor;\n"
        @"    float4        fog_color;\n"
        @"    float4        fog_params;\n"
        @"    float4        viewport;\n"
        @"    G7R3dTssStage tss[8];\n"
        @"    int4          i_consts[16];\n"
        @"};\n\n"
        @"static inline float g7_rcp(float x) { return (x == 0.0f) ? FLT_MAX : (1.0f / x); }\n"
        @"static inline float g7_rsq(float x) { float a = abs(x); return (a == 0.0f) ? FLT_MAX : rsqrt(a); }\n"
        @"static inline float g7_exp2(float x) { return exp2(clamp(x, -126.0f, 127.0f)); }\n"
        @"static inline float g7_log2(float x) { float a = abs(x); return (a == 0.0f) ? -FLT_MAX : log2(a); }\n"
        @"static inline float g7_pow(float a, float b) {\n"
        @"    float x = abs(a);\n"
        @"    if (b == 0.0f) return 1.0f;\n"
        @"    if (x == 0.0f) return (b > 0.0f) ? 0.0f : FLT_MAX;\n"
        @"    return exp2(clamp(b * log2(x), -126.0f, 127.0f));\n"
        @"}\n"
        @"static inline float4 g7_nrm(float4 v) {\n"
        @"    float d = dot(v.xyz, v.xyz);\n"
        @"    return (d > 0.0f) ? (v * rsqrt(d)) : float4(0.0f);\n"
        @"}\n"
        @"static inline float4 g7_sincos(float a) { return float4(cos(a), sin(a), 0.0f, 1.0f); }\n"
        @"static inline float4 g7_lit(float4 v) {\n"
        @"    float p = clamp(v.w, -128.0f, 128.0f);\n"
        @"    float diff = max(v.x, 0.0f);\n"
        @"    float spec = (v.x > 0.0f && v.y > 0.0f) ? pow(v.y, p) : 0.0f;\n"
        @"    return float4(1.0f, diff, spec, 1.0f);\n"
        @"}\n"
        @"static inline bool g7_alpha_test_pass(float a, uint func, float ref) {\n"
        @"    float qa = floor(saturate(a) * 255.0f + 0.5f);\n"
        @"    float qr = floor(saturate(ref) * 255.0f + 0.5f);\n"
        @"    switch (func) {\n"
        @"        case 0u: return false;\n"
        @"        case 1u: return qa <  qr;\n"
        @"        case 2u: return qa == qr;\n"
        @"        case 3u: return qa <= qr;\n"
        @"        case 4u: return qa >  qr;\n"
        @"        case 5u: return qa != qr;\n"
        @"        case 6u: return qa >= qr;\n"
        @"        default: return true;\n"
        @"    }\n"
        @"}\n"
        @"static inline float3 g7_linear_to_srgb(float3 c) {\n"
        @"    float3 x = saturate(c);\n"
        @"    return select(1.055f * pow(x, float3(1.0f / 2.4f)) - 0.055f, x * 12.92f, x <= 0.0031308f);\n"
        @"}\n\n"
    ];

    if (!is_ps) {
        [msl appendString:
            @"vertex G7R3dVaryings g7_sm_vs_main(\n"
            @"    G7R3dVertIn in [[stage_in]],\n"
            @"    constant G7R3dVsUniforms &u [[buffer(5)]],\n"
            @"    constant float4 *c_buf [[buffer(6)]],\n"
            @"    array<texture2d<float>, 8>   tex2d   [[texture(0)]],\n"
            @"    array<texturecube<float>, 8> texcube [[texture(8)]],\n"
            @"    array<sampler, 8>            samp    [[sampler(0)]]) {\n"
            @"  (void)tex2d; (void)texcube; (void)samp; (void)c_buf;\n"
            @"  G7R3dVaryings out;\n"
            @"  out.position = float4(0.0f, 0.0f, 0.0f, 1.0f);\n"
            @"  out.color0 = float4(1.0f); out.color1 = float4(0.0f);\n"
            @"  out.tex0 = float4(0.0f); out.tex1 = float4(0.0f); out.tex2 = float4(0.0f); out.tex3 = float4(0.0f);\n"
            @"  out.tex4 = float4(0.0f); out.tex5 = float4(0.0f); out.tex6 = float4(0.0f); out.tex7 = float4(0.0f);\n"
            @"  out.fog = 1.0f;\n"
            @"  float4 r[32]; for (uint _i = 0u; _i < 32u; ++_i) r[_i] = float4(0.0f);\n"
            @"  float4 o_reg[12]; for (uint _i = 0u; _i < 12u; ++_i) o_reg[_i] = float4(0.0f);\n"
            @"  float4 oPts = float4(1.0f); (void)oPts; (void)o_reg;\n"
            @"  int4 a0 = int4(0); (void)a0;\n"
            @"  bool b_reg[16]; int4 i_reg[16];\n"
            @"  for (uint _i = 0u; _i < 16u; ++_i) {\n"
            @"    b_reg[_i] = ((u.bool_mask >> _i) & 1u) != 0u;\n"
            @"    i_reg[_i] = u.i_consts[_i];\n"
            @"  }\n"
        ];
    } else {
        if (writes_depth) {
            [msl appendString:
                @"struct G7R3dPsOut {\n"
                @"    float4 color [[color(0)]];\n"
                @"    float  depth [[depth(any)]];\n"
                @"};\n"
                @"fragment G7R3dPsOut g7_sm_ps_main(\n"
            ];
        } else {
            [msl appendString:@"fragment float4 g7_sm_ps_main(\n"];
        }
        [msl appendString:
            @"    G7R3dVaryings in [[stage_in]],\n"
            @"    bool is_front [[front_facing]],\n"
            @"    constant G7R3dPsUniforms &u [[buffer(0)]],\n"
            @"    constant float4 *c_buf [[buffer(1)]],\n"
            @"    array<texture2d<float>, 8>   tex2d   [[texture(0)]],\n"
            @"    array<texturecube<float>, 8> texcube [[texture(8)]],\n"
            @"    array<sampler, 8>            samp    [[sampler(0)]]) {\n"
            @"  (void)is_front; (void)tex2d; (void)texcube; (void)samp; (void)c_buf;\n"
            @"  float4 r[32]; for (uint _i = 0u; _i < 32u; ++_i) r[_i] = float4(0.0f);\n"
            @"  float4 oC0 = float4(0.0f, 0.0f, 0.0f, 1.0f);\n"
            @"  float  oDepth = in.position.z; (void)oDepth;\n"
            @"  bool b_reg[16]; int4 i_reg[16];\n"
            @"  for (uint _i = 0u; _i < 16u; ++_i) {\n"
            @"    b_reg[_i] = ((u.bool_mask >> _i) & 1u) != 0u;\n"
            @"    i_reg[_i] = u.i_consts[_i];\n"
            @"  }\n"
        ];
    }

    for (uint32_t c = 0u; c < 256u; ++c) {
        if (def_const_present[c]) {
            [msl appendFormat:@"  const float4 dc_%u = float4(as_type<float>(0x%08Xu), as_type<float>(0x%08Xu), as_type<float>(0x%08Xu), as_type<float>(0x%08Xu));\n",
                              c, def_const_bits[c][0], def_const_bits[c][1],
                              def_const_bits[c][2], def_const_bits[c][3]];
        }
    }
    for (uint32_t b = 0u; b < 16u; ++b) {
        if (def_bool_present[b])
            [msl appendFormat:@"  b_reg[%u] = %s;\n", b, def_bool_val[b] ? "true" : "false"];
    }
    for (uint32_t k = 0u; k < 16u; ++k) {
        if (def_int_present[k]) {
            [msl appendFormat:@"  i_reg[%u] = int4(%d, %d, %d, %d);\n",
                              k, def_int_val[k][0], def_int_val[k][1],
                              def_int_val[k][2], def_int_val[k][3]];
        }
    }

    [msl appendString:body];

    if (!is_ps) {
        if (is_sm3) {
            for (uint32_t o = 0u; o < 12u; ++o) {
                if (vs_out_map[o]) {
                    if (vs_out_is_fog[o])
                        [msl appendFormat:@"  %s = o_reg[%u].x;\n", vs_out_map[o], o];
                    else
                        [msl appendFormat:@"  %s = o_reg[%u];\n", vs_out_map[o], o];
                }
            }
        }
        [msl appendString:
            @"  if ((u.flags & 4u) != 0u) { out.position.y = -out.position.y; }\n"
            @"  if ((u.flags & 2u) != 0u) {\n"
            @"    out.position.x += out.position.w / max(u.viewport.z, 1.0f);\n"
            @"    out.position.y -= out.position.w / max(u.viewport.w, 1.0f);\n"
            @"  }\n"
            @"  return out;\n"
            @"}\n"
        ];
    } else {
        [msl appendString:
            @"  if ((u.flags & 1u) != 0u) { oC0.rgb = mix(u.fog_color.rgb, oC0.rgb, saturate(in.fog)); }\n"
            @"  if (u.alpha_test_enable != 0u) {\n"
            @"    if (!g7_alpha_test_pass(oC0.a, u.alpha_func, u.alpha_ref)) { discard_fragment(); }\n"
            @"  }\n"
            @"  if ((u.flags & 4u) != 0u) { oC0.rgb = g7_linear_to_srgb(oC0.rgb); }\n"
            @"  if ((u.flags & 8u) != 0u) { oC0.a = 1.0f; }\n"
        ];
        if (writes_depth)
            [msl appendString:@"  G7R3dPsOut _po; _po.color = oC0; _po.depth = oDepth; return _po;\n}\n"];
        else
            [msl appendString:@"  return oC0;\n}\n"];
    }

    meta_out->ok = YES;
    meta_out->sampler_cube_mask = sampler_cube_mask;
    meta_out->writes_depth = writes_depth;
    return msl;
}

/* ---- render3d_abi.h -> Metal Enum Mappers ------------------------------- */

static MTLCompareFunction g7_map_cmp(uint32_t cmp)
{
    switch (cmp) {
    case G7_3D_CMP_NEVER:    return MTLCompareFunctionNever;
    case G7_3D_CMP_LESS:     return MTLCompareFunctionLess;
    case G7_3D_CMP_EQUAL:    return MTLCompareFunctionEqual;
    case G7_3D_CMP_LEQUAL:   return MTLCompareFunctionLessEqual;
    case G7_3D_CMP_GREATER:  return MTLCompareFunctionGreater;
    case G7_3D_CMP_NOTEQUAL: return MTLCompareFunctionNotEqual;
    case G7_3D_CMP_GEQUAL:   return MTLCompareFunctionGreaterEqual;
    case G7_3D_CMP_ALWAYS:
    default:                 return MTLCompareFunctionAlways;
    }
}

static MTLStencilOperation g7_map_stencil_op(uint32_t op)
{
    switch (op) {
    case G7_3D_STENCIL_ZERO:     return MTLStencilOperationZero;
    case G7_3D_STENCIL_REPLACE:  return MTLStencilOperationReplace;
    case G7_3D_STENCIL_INCRSAT:  return MTLStencilOperationIncrementClamp;
    case G7_3D_STENCIL_DECRSAT:  return MTLStencilOperationDecrementClamp;
    case G7_3D_STENCIL_INVERT:   return MTLStencilOperationInvert;
    case G7_3D_STENCIL_INCRWRAP: return MTLStencilOperationIncrementWrap;
    case G7_3D_STENCIL_DECRWRAP: return MTLStencilOperationDecrementWrap;
    case G7_3D_STENCIL_KEEP:
    default:                     return MTLStencilOperationKeep;
    }
}

static MTLBlendFactor g7_map_blend_factor(uint32_t f)
{
    switch (f) {
    case G7_3D_BLEND_ZERO:         return MTLBlendFactorZero;
    case G7_3D_BLEND_ONE:          return MTLBlendFactorOne;
    case G7_3D_BLEND_SRCCOLOR:     return MTLBlendFactorSourceColor;
    case G7_3D_BLEND_INVSRCCOLOR:  return MTLBlendFactorOneMinusSourceColor;
    case G7_3D_BLEND_SRCALPHA:     return MTLBlendFactorSourceAlpha;
    case G7_3D_BLEND_INVSRCALPHA:  return MTLBlendFactorOneMinusSourceAlpha;
    case G7_3D_BLEND_DESTALPHA:    return MTLBlendFactorDestinationAlpha;
    case G7_3D_BLEND_INVDESTALPHA: return MTLBlendFactorOneMinusDestinationAlpha;
    case G7_3D_BLEND_DESTCOLOR:    return MTLBlendFactorDestinationColor;
    case G7_3D_BLEND_INVDESTCOLOR: return MTLBlendFactorOneMinusDestinationColor;
    case G7_3D_BLEND_SRCALPHASAT:  return MTLBlendFactorSourceAlphaSaturated;
    case G7_3D_BLEND_FACTOR:       return MTLBlendFactorBlendColor;
    case G7_3D_BLEND_INVFACTOR:    return MTLBlendFactorOneMinusBlendColor;
    default:                       return MTLBlendFactorOne;
    }
}

static MTLBlendOperation g7_map_blend_op(uint32_t op)
{
    switch (op) {
    case G7_3D_BLENDOP_SUBTRACT:    return MTLBlendOperationSubtract;
    case G7_3D_BLENDOP_REVSUBTRACT: return MTLBlendOperationReverseSubtract;
    case G7_3D_BLENDOP_MIN:         return MTLBlendOperationMin;
    case G7_3D_BLENDOP_MAX:         return MTLBlendOperationMax;
    case G7_3D_BLENDOP_ADD:
    default:                        return MTLBlendOperationAdd;
    }
}

static MTLSamplerAddressMode g7_map_addr_mode(uint32_t m)
{
    switch (m) {
    case G7_3D_ADDR_WRAP:   return MTLSamplerAddressModeRepeat;
    case G7_3D_ADDR_MIRROR: return MTLSamplerAddressModeMirrorRepeat;
    case G7_3D_ADDR_BORDER: return MTLSamplerAddressModeClampToBorderColor;
    case G7_3D_ADDR_CLAMP:
    default:                return MTLSamplerAddressModeClampToEdge;
    }
}

static uint8_t g7_classify_border_color(uint32_t argb)
{
    uint32_t a = (argb >> 24u) & 0xFFu;
    if (a == 0u) return 0u;
    uint32_t r = (argb >> 16u) & 0xFFu;
    uint32_t g = (argb >> 8u)  & 0xFFu;
    uint32_t b = argb & 0xFFu;
    return ((r + g + b) >= 384u) ? 2u : 1u;
}

static void g7_argb_to_float4(uint32_t argb, float out[4])
{
    const float inv = 1.0f / 255.0f;
    out[0] = (float)((argb >> 16u) & 0xFFu) * inv;
    out[1] = (float)((argb >>  8u) & 0xFFu) * inv;
    out[2] = (float)( argb         & 0xFFu) * inv;
    out[3] = (float)((argb >> 24u) & 0xFFu) * inv;
}

/* Build canonical MTLVertexDescriptor from G7_3D_VDECL_* bitmask + vertex_stride. */
static MTLVertexDescriptor *g7_build_vertex_descriptor(uint32_t decl_mask, uint32_t stride)
{
    BOOL has_rhw  = (decl_mask & G7_3D_VDECL_RHW) != 0u;
    BOOL has_pos  = !has_rhw && ((decl_mask & G7_3D_VDECL_POS) != 0u);
    BOOL has_norm = (decl_mask & G7_3D_VDECL_NORMAL) != 0u;
    BOOL has_diff = (decl_mask & G7_3D_VDECL_DIFFUSE) != 0u;
    BOOL has_spec = (decl_mask & G7_3D_VDECL_SPECULAR) != 0u;
    uint32_t n_tex = 0u;
    for (uint32_t t = 0u; t < 8u; ++t) {
        if ((decl_mask & (G7_3D_VDECL_TEX0 << t)) != 0u) n_tex++;
    }

    uint32_t pos_bytes  = has_rhw ? 16u : (has_pos ? 12u : 0u);
    uint32_t norm_bytes = has_norm ? 12u : 0u;
    uint32_t diff_bytes = has_diff ? 4u : 0u;
    uint32_t spec_bytes = has_spec ? 4u : 0u;
    uint32_t tex_bytes  = 8u; /* default float2 */

    uint32_t base = pos_bytes + norm_bytes + diff_bytes + spec_bytes + n_tex * tex_bytes;
    if (stride > base) {
        uint32_t extra = stride - base;
        if (has_diff && extra == 12u) {
            diff_bytes = 16u; /* float4 diffuse */
        } else if (has_pos && has_norm && has_diff && extra == 20u) {
            pos_bytes = 16u; norm_bytes = 16u; diff_bytes = 16u; /* float4 pos + normal + diffuse */
        } else if (has_pos && has_diff && extra == 16u) {
            pos_bytes = 16u; diff_bytes = 16u; /* float4 pos + float4 diffuse */
        } else if (has_pos && n_tex > 0u && extra == 4u + n_tex * 8u) {
            pos_bytes = 16u; tex_bytes = 16u; /* float4 pos + float4 texcoords */
        } else if (n_tex > 0u && extra == n_tex * 4u) {
            tex_bytes = 12u; /* float3 texcoords (e.g., cubemap directions) */
        } else if (n_tex > 0u && extra == n_tex * 8u) {
            tex_bytes = 16u; /* float4 texcoords */
        } else if (has_pos && extra == 4u) {
            pos_bytes = 16u; /* float4 pos */
        } else if (has_diff && n_tex > 0u && extra == 12u + n_tex * 8u) {
            diff_bytes = 16u; tex_bytes = 16u;
        }
    }

    uint32_t total = pos_bytes + norm_bytes + diff_bytes + spec_bytes + n_tex * tex_bytes;
    if (total > stride)
        return nil;

    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    BOOL assigned[16] = {0};
    uint32_t off = 0u;

    if (has_rhw || has_pos) {
        vd.attributes[0].format = (pos_bytes == 16u) ? MTLVertexFormatFloat4 : MTLVertexFormatFloat3;
        vd.attributes[0].offset = off;
        vd.attributes[0].bufferIndex = 0;
        assigned[0] = YES;
        off += pos_bytes;
    }
    if (has_norm) {
        vd.attributes[1].format = (norm_bytes == 16u) ? MTLVertexFormatFloat4 : MTLVertexFormatFloat3;
        vd.attributes[1].offset = off;
        vd.attributes[1].bufferIndex = 0;
        assigned[1] = YES;
        off += norm_bytes;
    }
    if (has_diff) {
        vd.attributes[2].format = (diff_bytes == 16u) ? MTLVertexFormatFloat4 : MTLVertexFormatUChar4Normalized_BGRA;
        vd.attributes[2].offset = off;
        vd.attributes[2].bufferIndex = 0;
        assigned[2] = YES;
        off += diff_bytes;
    }
    if (has_spec) {
        vd.attributes[3].format = MTLVertexFormatUChar4Normalized_BGRA;
        vd.attributes[3].offset = off;
        vd.attributes[3].bufferIndex = 0;
        assigned[3] = YES;
        off += spec_bytes;
    }
    MTLVertexFormat texFmt = (tex_bytes == 16u) ? MTLVertexFormatFloat4
                           : (tex_bytes == 12u) ? MTLVertexFormatFloat3 : MTLVertexFormatFloat2;
    for (uint32_t t = 0u; t < 8u; ++t) {
        if ((decl_mask & (G7_3D_VDECL_TEX0 << t)) != 0u) {
            vd.attributes[4u + t].format = texFmt;
            vd.attributes[4u + t].offset = off;
            vd.attributes[4u + t].bufferIndex = 0;
            assigned[4u + t] = YES;
            off += tex_bytes;
        }
    }

    vd.layouts[0].stride = stride;
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    vd.layouts[0].stepRate = 1;

    BOOL needsDefault = NO;
    for (uint32_t a = 0u; a < 16u; ++a) {
        if (!assigned[a]) {
            vd.attributes[a].format = MTLVertexFormatFloat4;
            vd.attributes[a].offset = a * 16u;
            vd.attributes[a].bufferIndex = 4;
            needsDefault = YES;
        }
    }
    if (needsDefault) {
        vd.layouts[4].stride = 16u * 16u;
        vd.layouts[4].stepFunction = MTLVertexStepFunctionConstant;
        vd.layouts[4].stepRate = 0;
    }
    return vd;
}

/* ---- Core Metal Render3D Engine Class ----------------------------------- */

@interface G7R3dMetalEngine : NSObject {
@public
    g7_r3d_host_ops hostOps;

    id<MTLDevice>              device;
    id<MTLCommandQueue>        queue;
    id<MTLLibrary>             builtinLib;
    id<MTLFunction>            fnFfVs;
    id<MTLFunction>            fnFfFs;
    id<MTLFunction>            fnClearVs;
    id<MTLFunction>            fnClearFs;
    id<MTLBuffer>              defaultVertBuf;
    id<MTLBuffer>              constRingBuf;
    id<MTLBuffer>              fanRingBuf;
    id<MTLTexture>             dummyTex2d;
    id<MTLTexture>             dummyTexCube;
    id<MTLSamplerState>        defaultSampler;

    BOOL     supportsBC;
    BOOL     supportsD24S8;
    uint32_t caps;

    NSMutableArray<G7R3dBufSlot *>       *buffers;
    NSMutableArray<G7R3dTexSlot *>       *textures;
    NSMutableArray<G7R3dDsSlot *>        *depthStencils;
    NSMutableArray<G7R3dShaderEntry *>   *shaderCache;
    NSMutableArray<G7R3dPsoEntry *>      *psoCache;
    NSMutableArray<G7R3dClearPsoEntry *> *clearPsoCache;
    NSMutableArray<G7R3dDssEntry *>      *dssCache;
    NSMutableArray<G7R3dSamplerEntry *>  *samplerCache;

    uint64_t lruClock;
    uint64_t nextShaderUid;

    id<MTLCommandBuffer>        curCmd;
    id<MTLRenderCommandEncoder> curEnc;
    uint64_t                    curCmdGen;
    uint32_t                    constRingOff;
    uint32_t                    fanRingOff;

    G7R3dTexSlot *boundRt;
    G7R3dDsSlot  *boundDs;
    uint32_t      pendingClearMask;
    float         pendingClearRgba[4];
    double        pendingClearDepth;
    uint32_t      pendingClearStencil;

    G7R3dShaderEntry *boundVs; /* nil => built-in FFP VS */
    G7R3dShaderEntry *boundPs; /* nil => built-in FFP PS */
    float             vsConsts[G7_3D_MAX_CONST_VEC4][4];
    float             psConsts[G7_3D_MAX_CONST_VEC4][4];
    BOOL              ffUseWvp;

    /* Current state from OP_SET_STATE */
    float               vpX, vpY, vpW, vpH, vpMinZ, vpMaxZ;
    BOOL                vpExplicit;
    uint8_t             scissorEnable;
    uint32_t            scissorX, scissorY, scissorW, scissorH;
    G7R3dDssKey         dssState;
    uint8_t             stencilRef;
    uint8_t             blendEnable;
    uint8_t             blendSrc, blendDst, blendOp;
    uint8_t             blendSrcAlpha, blendDstAlpha, blendOpAlpha;
    uint8_t             colorWriteMask;
    uint32_t            blendFactorArgb;
    uint8_t             cullMode;
    uint8_t             frontFaceCcw;
    uint8_t             alphaTestEnable;
    uint8_t             alphaTestFunc;
    uint32_t            alphaTestRef;
    G7_3D_SAMPLER_STATE samplers[G7_3D_MAX_SAMPLERS];

    /* Status & telemetry */
    uint32_t status;
    uint32_t lastErr;
    uint32_t batchCount;
    uint32_t drawCount;
    uint32_t faultCount;
    uint32_t resetCount;
    uint32_t completedSeq;
    uint64_t gpuUs;

    uint32_t shaderCacheHits;
    uint32_t shaderCacheMisses;
    uint32_t shaderCacheEvictions;
    uint32_t psoCacheHits;
    uint32_t psoCacheMisses;
    uint32_t bcHwUploads;
    uint32_t bcSwUploads;
}
@end

@implementation G7R3dMetalEngine

- (void)resetRenderStateToDefaults
{
    boundRt = nil;
    boundDs = nil;
    pendingClearMask = 0u;
    memset(pendingClearRgba, 0, sizeof(pendingClearRgba));
    pendingClearDepth = 1.0;
    pendingClearStencil = 0u;

    boundVs = nil;
    boundPs = nil;
    memset(vsConsts, 0, sizeof(vsConsts));
    memset(psConsts, 0, sizeof(psConsts));
    ffUseWvp = NO;

    vpX = 0.0f; vpY = 0.0f; vpW = 0.0f; vpH = 0.0f;
    vpMinZ = 0.0f; vpMaxZ = 1.0f;
    vpExplicit = NO;
    scissorEnable = 0u;
    scissorX = scissorY = scissorW = scissorH = 0u;

    memset(&dssState, 0, sizeof(dssState));
    dssState.depth_enable = 1u;
    dssState.depth_write = 1u;
    dssState.depth_func = G7_3D_CMP_LEQUAL;
    dssState.stencil_enable = 0u;
    dssState.stencil_func = G7_3D_CMP_ALWAYS;
    dssState.stencil_read_mask = 0xFFu;
    dssState.stencil_write_mask = 0xFFu;
    dssState.stencil_fail_op = G7_3D_STENCIL_KEEP;
    dssState.stencil_zfail_op = G7_3D_STENCIL_KEEP;
    dssState.stencil_pass_op = G7_3D_STENCIL_KEEP;
    stencilRef = 0u;

    blendEnable = 0u;
    blendSrc = G7_3D_BLEND_ONE;
    blendDst = G7_3D_BLEND_ZERO;
    blendOp = G7_3D_BLENDOP_ADD;
    blendSrcAlpha = G7_3D_BLEND_ONE;
    blendDstAlpha = G7_3D_BLEND_ZERO;
    blendOpAlpha = G7_3D_BLENDOP_ADD;
    colorWriteMask = 0x0Fu;
    blendFactorArgb = 0xFFFFFFFFu;

    cullMode = G7_3D_CULL_NONE;
    frontFaceCcw = 0u;
    alphaTestEnable = 0u;
    alphaTestFunc = G7_3D_CMP_ALWAYS;
    alphaTestRef = 0u;

    memset(samplers, 0, sizeof(samplers));
    for (uint32_t i = 0u; i < G7_3D_MAX_SAMPLERS; ++i) {
        samplers[i].max_aniso = 1u;
    }
}

- (uint32_t)initWithDevice:(id<MTLDevice>)dev
                     queue:(id<MTLCommandQueue>)q
                shaderPath:(const char *)shaderPath
                   hostOps:(const g7_r3d_host_ops *)ops
{
    if (ops) hostOps = *ops;

    device = dev ? dev : MTLCreateSystemDefaultDevice();
    if (!device) return G7_3D_ERR_GPU_FAULT;
    queue = q ? q : [device newCommandQueue];
    if (!queue) return G7_3D_ERR_GPU_FAULT;

    supportsBC = [device supportsBCTextureCompression];
    supportsD24S8 = NO; /* Apple Silicon uses Depth32Float_Stencil8 natively */

    NSMutableArray<NSString *> *candidates = [NSMutableArray arrayWithCapacity:6];
    BOOL hasExplicitPath = (shaderPath && shaderPath[0] != '\0' &&
                            strcmp(shaderPath, "g7_render3d.metal") != 0);
    if (hasExplicitPath) {
        [candidates addObject:[NSString stringWithUTF8String:shaderPath]];
    }
    {
        const char *envPath = getenv("G7_RENDER3D_METAL_PATH");
        if (envPath && envPath[0] != '\0') {
            [candidates addObject:[NSString stringWithUTF8String:envPath]];
        }
    }
    if (shaderPath && shaderPath[0] != '\0' && !hasExplicitPath) {
        [candidates addObject:[NSString stringWithUTF8String:shaderPath]];
    }
    {
        uint32_t exeSize = 0u;
        _NSGetExecutablePath(NULL, &exeSize);
        if (exeSize > 0u) {
            char *exeBuf = (char *)malloc(exeSize);
            if (exeBuf) {
                if (_NSGetExecutablePath(exeBuf, &exeSize) == 0) {
                    NSString *exePath = [[NSString stringWithUTF8String:exeBuf] stringByResolvingSymlinksInPath];
                    NSString *exeDir = [exePath stringByDeletingLastPathComponent];
                    if (exeDir.length > 0) {
                        [candidates addObject:[exeDir stringByAppendingPathComponent:@"g7_render3d.metal"]];
                    }
                }
                free(exeBuf);
            }
        }
    }
    [candidates addObject:@"g7_render3d.metal"];
    [candidates addObject:@"tools/console/g7_render3d.metal"];

    NSString *src = nil;
    NSError *err = nil;
    for (NSString *path in candidates) {
        src = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:&err];
        if (src) break;
    }
    if (!src) {
        fprintf(stderr, "[G73D-METAL] failed to load g7_render3d.metal: %s\n",
                err ? err.localizedDescription.UTF8String : "not found");
        return G7_3D_ERR_STATE;
    }

    MTLCompileOptions *opts = [MTLCompileOptions new];
#if defined(__MAC_15_0)
    if (@available(macOS 15.0, *)) {
        opts.mathMode = MTLMathModeSafe;
    }
#else
    opts.fastMathEnabled = NO;
#endif
    builtinLib = [device newLibraryWithSource:src options:opts error:&err];
    if (!builtinLib) {
        fprintf(stderr, "[G73D-METAL] builtin shader compile failed: %s\n",
                err ? err.localizedDescription.UTF8String : "unknown");
        return G7_3D_ERR_ENCODE;
    }

    fnFfVs    = [builtinLib newFunctionWithName:@"g7_r3d_ff_vs"];
    fnFfFs    = [builtinLib newFunctionWithName:@"g7_r3d_ff_fs"];
    fnClearVs = [builtinLib newFunctionWithName:@"g7_r3d_clear_vs"];
    fnClearFs = [builtinLib newFunctionWithName:@"g7_r3d_clear_fs"];
    if (!fnFfVs || !fnFfFs || !fnClearVs || !fnClearFs)
        return G7_3D_ERR_ENCODE;

    defaultVertBuf = [device newBufferWithLength:16u * 16u options:MTLResourceStorageModeShared];
    constRingBuf   = [device newBufferWithLength:G7_R3D_CONST_RING_BYTES options:MTLResourceStorageModeShared];
    fanRingBuf     = [device newBufferWithLength:G7_R3D_FAN_RING_BYTES options:MTLResourceStorageModeShared];
    if (!defaultVertBuf || !constRingBuf || !fanRingBuf)
        return G7_3D_ERR_GPU_FAULT;

    float *dv = (float *)defaultVertBuf.contents;
    memset(dv, 0, 16u * 16u);
    dv[0 * 4 + 3] = 1.0f; /* POSITION */
    dv[1 * 4 + 2] = 1.0f; /* NORMAL */
    dv[2 * 4 + 0] = 1.0f; dv[2 * 4 + 1] = 1.0f; dv[2 * 4 + 2] = 1.0f; dv[2 * 4 + 3] = 1.0f; /* COLOR0 = white */
    for (int t = 4; t <= 11; ++t) dv[t * 4 + 3] = 1.0f; /* TEXCOORD0..7 */

    {
        MTLTextureDescriptor *td2 = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:1 height:1 mipmapped:NO];
        td2.storageMode = MTLStorageModeShared;
        td2.usage = MTLTextureUsageShaderRead;
        dummyTex2d = [device newTextureWithDescriptor:td2];

        MTLTextureDescriptor *tdc = [MTLTextureDescriptor
            textureCubeDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm size:1 mipmapped:NO];
        tdc.storageMode = MTLStorageModeShared;
        tdc.usage = MTLTextureUsageShaderRead;
        dummyTexCube = [device newTextureWithDescriptor:tdc];

        uint32_t white = 0xFFFFFFFFu;
        [dummyTex2d replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
                      mipmapLevel:0 slice:0 withBytes:&white bytesPerRow:4 bytesPerImage:0];
        for (NSUInteger f = 0; f < 6; ++f) {
            [dummyTexCube replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
                            mipmapLevel:0 slice:f withBytes:&white bytesPerRow:4 bytesPerImage:0];
        }

        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest;
        sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
        defaultSampler = [device newSamplerStateWithDescriptor:sd];
        if (!dummyTex2d || !dummyTexCube || !defaultSampler)
            return G7_3D_ERR_GPU_FAULT;
    }

    buffers       = [NSMutableArray arrayWithCapacity:32];
    textures      = [NSMutableArray arrayWithCapacity:32];
    depthStencils = [NSMutableArray arrayWithCapacity:8];
    shaderCache   = [NSMutableArray arrayWithCapacity:32];
    psoCache      = [NSMutableArray arrayWithCapacity:32];
    clearPsoCache = [NSMutableArray arrayWithCapacity:8];
    dssCache      = [NSMutableArray arrayWithCapacity:16];
    samplerCache  = [NSMutableArray arrayWithCapacity:32];

    lruClock = 1u;
    nextShaderUid = 1u;
    curCmdGen = 1u;
    /* Metal G73D and Metal G72D maintain independent MTLTexture pools; clear
     * G7_3D_CAP_SHARED_VM_WITH_2D so KMD enforces guest-RAM sync on 2D<->3D. */
    caps = G7_3D_CAPS_ALL_V2 & ~G7_3D_CAP_SHARED_VM_WITH_2D;
    {
        /* Win7 WinSAT crashes with STATUS_HEAP_CORRUPTION (0xC0000374) when
         * SM 3.0 is advertised; gate G7_3D_CAP_SM3_DYNAMIC behind opt-in env. */
        const char *enSm3 = getenv("G7_3D_ENABLE_SM3");
        if (!enSm3 || strcmp(enSm3, "1") != 0)
            caps &= ~G7_3D_CAP_SM3_DYNAMIC;
    }

    [self resetRenderStateToDefaults];
    status = G7_3D_STATUS_IDLE;
    lastErr = G7_3D_OK;
    return G7_3D_OK;
}

/* ---- Lookup Helpers ----------------------------------------------------- */

- (G7R3dBufSlot *)findBuffer:(uint32_t)resId
{
    for (G7R3dBufSlot *b in buffers) if (b.resId == resId) return b;
    return nil;
}

- (G7R3dTexSlot *)findTexture:(uint32_t)resId
{
    for (G7R3dTexSlot *t in textures) if (t.resId == resId) return t;
    return nil;
}

- (G7R3dDsSlot *)findDs:(uint32_t)resId
{
    for (G7R3dDsSlot *d in depthStencils) if (d.resId == resId) return d;
    return nil;
}

/* ---- Command Buffer & Render Pass Lifecycle ----------------------------- */

- (void)abortUncommittedWork
{
    if (curEnc) { [curEnc endEncoding]; curEnc = nil; }
    curCmd = nil;
    constRingOff = 0u;
    fanRingOff = 0u;
    curCmdGen++;
}

- (void)endActiveEncoder
{
    if (curEnc) { [curEnc endEncoding]; curEnc = nil; }
}

- (uint32_t)flushPendingClearOnly
{
    if (pendingClearMask == 0u || (!boundRt && !boundDs))
        return G7_3D_OK;
    [self endActiveEncoder];
    if (!curCmd) {
        curCmd = [queue commandBuffer];
        if (!curCmd) return G7_3D_ERR_GPU_FAULT;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    if (boundRt) {
        rpd.colorAttachments[0].texture = boundRt.baseTex;
        rpd.colorAttachments[0].loadAction =
            (pendingClearMask & G7_3D_CLEAR_COLOR) ? MTLLoadActionClear : MTLLoadActionLoad;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(
            pendingClearRgba[0], pendingClearRgba[1], pendingClearRgba[2], pendingClearRgba[3]);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        boundRt.usedInCmdGen = curCmdGen;
    }
    if (boundDs) {
        rpd.depthAttachment.texture = boundDs.texture;
        rpd.depthAttachment.loadAction =
            (pendingClearMask & G7_3D_CLEAR_DEPTH) ? MTLLoadActionClear : MTLLoadActionLoad;
        rpd.depthAttachment.clearDepth = pendingClearDepth;
        rpd.depthAttachment.storeAction = MTLStoreActionStore;
        if (boundDs.hasStencil) {
            rpd.stencilAttachment.texture = boundDs.texture;
            rpd.stencilAttachment.loadAction =
                (pendingClearMask & G7_3D_CLEAR_STENCIL) ? MTLLoadActionClear : MTLLoadActionLoad;
            rpd.stencilAttachment.clearStencil = pendingClearStencil;
            rpd.stencilAttachment.storeAction = MTLStoreActionStore;
        }
    }
    id<MTLRenderCommandEncoder> enc = [curCmd renderCommandEncoderWithDescriptor:rpd];
    if (!enc) return G7_3D_ERR_GPU_FAULT;
    [enc endEncoding];
    pendingClearMask = 0u;
    return G7_3D_OK;
}

- (uint32_t)commitAndWait
{
    uint32_t err = [self flushPendingClearOnly];
    if (err != G7_3D_OK) { [self abortUncommittedWork]; return err; }
    [self endActiveEncoder];
    if (!curCmd) return G7_3D_OK;

    id<MTLCommandBuffer> cmd = curCmd;
    curCmd = nil;
    [cmd commit];
    [cmd waitUntilCompleted];
    constRingOff = 0u;
    fanRingOff = 0u;
    curCmdGen++;

    if (cmd.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "[G73D-METAL] command buffer fault status=%ld err=%s\n",
                (long)cmd.status,
                cmd.error ? cmd.error.localizedDescription.UTF8String : "none");
        status = G7_3D_STATUS_FAULT;
        lastErr = G7_3D_ERR_GPU_FAULT;
        faultCount++;
        return G7_3D_ERR_GPU_FAULT;
    }

    if (cmd.GPUEndTime > cmd.GPUStartTime)
        gpuUs += (uint64_t)((cmd.GPUEndTime - cmd.GPUStartTime) * 1e6);
    return G7_3D_OK;
}

- (uint32_t)ensureRenderEncoder
{
    if (curEnc) return G7_3D_OK;
    if (!boundRt && !boundDs) return G7_3D_ERR_STATE;

    if (!curCmd) {
        curCmd = [queue commandBuffer];
        if (!curCmd) return G7_3D_ERR_GPU_FAULT;
    }

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    if (boundRt) {
        rpd.colorAttachments[0].texture = boundRt.baseTex;
        rpd.colorAttachments[0].loadAction =
            (pendingClearMask & G7_3D_CLEAR_COLOR) ? MTLLoadActionClear : MTLLoadActionLoad;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(
            pendingClearRgba[0], pendingClearRgba[1], pendingClearRgba[2], pendingClearRgba[3]);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        boundRt.usedInCmdGen = curCmdGen;
    }
    if (boundDs) {
        rpd.depthAttachment.texture = boundDs.texture;
        rpd.depthAttachment.loadAction =
            (pendingClearMask & G7_3D_CLEAR_DEPTH) ? MTLLoadActionClear : MTLLoadActionLoad;
        rpd.depthAttachment.clearDepth = pendingClearDepth;
        rpd.depthAttachment.storeAction = MTLStoreActionStore;
        if (boundDs.hasStencil) {
            rpd.stencilAttachment.texture = boundDs.texture;
            rpd.stencilAttachment.loadAction =
                (pendingClearMask & G7_3D_CLEAR_STENCIL) ? MTLLoadActionClear : MTLLoadActionLoad;
            rpd.stencilAttachment.clearStencil = pendingClearStencil;
            rpd.stencilAttachment.storeAction = MTLStoreActionStore;
        }
    }

    curEnc = [curCmd renderCommandEncoderWithDescriptor:rpd];
    if (!curEnc) return G7_3D_ERR_GPU_FAULT;
    pendingClearMask = 0u;
    return G7_3D_OK;
}

- (uint32_t)allocConstRingBytes:(uint32_t)bytes offsetOut:(uint32_t *)offOut
{
    uint32_t aligned = (bytes + 255u) & ~255u;
    if (aligned > G7_R3D_CONST_RING_BYTES) return G7_3D_ERR_OVERFLOW;
    if (constRingOff + aligned > G7_R3D_CONST_RING_BYTES) {
        uint32_t err = [self commitAndWait];
        if (err != G7_3D_OK) return err;
    }
    *offOut = constRingOff;
    constRingOff += aligned;
    return G7_3D_OK;
}

/* ---- Caches: DSS, Sampler, ClearPSO, PSO, Shader ------------------------ */

- (id<MTLDepthStencilState>)getOrCreateDss:(const G7R3dDssKey *)k
{
    for (G7R3dDssEntry *e in dssCache) {
        if (memcmp(&e->key, k, sizeof(*k)) == 0) { e.lastUse = ++lruClock; return e.dss; }
    }

    MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
    if (k->depth_enable) {
        d.depthCompareFunction = g7_map_cmp(k->depth_func);
        d.depthWriteEnabled = (k->depth_write != 0u);
    } else {
        d.depthCompareFunction = MTLCompareFunctionAlways;
        d.depthWriteEnabled = NO;
    }
    if (k->stencil_enable) {
        MTLStencilDescriptor *s = [MTLStencilDescriptor new];
        s.stencilCompareFunction = g7_map_cmp(k->stencil_func);
        s.readMask = k->stencil_read_mask;
        s.writeMask = k->stencil_write_mask;
        s.stencilFailureOperation = g7_map_stencil_op(k->stencil_fail_op);
        s.depthFailureOperation = g7_map_stencil_op(k->stencil_zfail_op);
        s.depthStencilPassOperation = g7_map_stencil_op(k->stencil_pass_op);
        d.frontFaceStencil = s;
        d.backFaceStencil = s;
    }

    id<MTLDepthStencilState> dss = [device newDepthStencilStateWithDescriptor:d];
    if (!dss) return nil;

    if (dssCache.count >= G7_R3D_DSS_CACHE_MAX) {
        NSUInteger ev = 0; uint64_t best = UINT64_MAX;
        for (NSUInteger i = 0; i < dssCache.count; ++i)
            if (dssCache[i].lastUse < best) { best = dssCache[i].lastUse; ev = i; }
        [dssCache removeObjectAtIndex:ev];
    }
    G7R3dDssEntry *e = [G7R3dDssEntry new];
    e->key = *k; e.lastUse = ++lruClock; e.dss = dss;
    [dssCache addObject:e];
    return dss;
}

- (id<MTLSamplerState>)getOrCreateSampler:(const G7_3D_SAMPLER_STATE *)sd
{
    G7R3dSamplerKey k;
    k.addr_u      = sd->addr_u;
    k.addr_v      = sd->addr_v;
    k.addr_w      = sd->addr_w;
    k.min_filter  = sd->min_filter;
    k.mag_filter  = sd->mag_filter;
    k.mip_filter  = sd->mip_filter;
    k.max_aniso   = (sd->max_aniso < 1u) ? 1u : ((sd->max_aniso > 16u) ? 16u : sd->max_aniso);
    k.border_kind = g7_classify_border_color(sd->border_argb);

    for (G7R3dSamplerEntry *e in samplerCache) {
        if (memcmp(&e->key, &k, sizeof(k)) == 0) { e.lastUse = ++lruClock; return e.sampler; }
    }

    MTLSamplerDescriptor *msd = [MTLSamplerDescriptor new];
    msd.minFilter = (k.min_filter == G7_3D_FILTER_LINEAR) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    msd.magFilter = (k.mag_filter == G7_3D_FILTER_LINEAR) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    if (k.mip_filter == G7_3D_MIP_LINEAR)      msd.mipFilter = MTLSamplerMipFilterLinear;
    else if (k.mip_filter == G7_3D_MIP_POINT)  msd.mipFilter = MTLSamplerMipFilterNearest;
    else                                       msd.mipFilter = MTLSamplerMipFilterNotMipmapped;

    msd.maxAnisotropy = k.max_aniso;
    if (k.max_aniso > 1u && msd.mipFilter == MTLSamplerMipFilterNotMipmapped)
        msd.mipFilter = MTLSamplerMipFilterLinear;

    msd.sAddressMode = g7_map_addr_mode(k.addr_u);
    msd.tAddressMode = g7_map_addr_mode(k.addr_v);
    msd.rAddressMode = g7_map_addr_mode(k.addr_w);
    if (k.border_kind == 0u)      msd.borderColor = MTLSamplerBorderColorTransparentBlack;
    else if (k.border_kind == 2u) msd.borderColor = MTLSamplerBorderColorOpaqueWhite;
    else                          msd.borderColor = MTLSamplerBorderColorOpaqueBlack;

    id<MTLSamplerState> s = [device newSamplerStateWithDescriptor:msd];
    if (!s) return defaultSampler;

    if (samplerCache.count >= G7_R3D_SAMPLER_CACHE_MAX) {
        NSUInteger ev = 0; uint64_t best = UINT64_MAX;
        for (NSUInteger i = 0; i < samplerCache.count; ++i)
            if (samplerCache[i].lastUse < best) { best = samplerCache[i].lastUse; ev = i; }
        [samplerCache removeObjectAtIndex:ev];
    }
    G7R3dSamplerEntry *e = [G7R3dSamplerEntry new];
    e->key = k; e.lastUse = ++lruClock; e.sampler = s;
    [samplerCache addObject:e];
    return s;
}

- (id<MTLRenderPipelineState>)getOrCreateClearPso:(const G7R3dClearPsoKey *)k
{
    for (G7R3dClearPsoEntry *e in clearPsoCache) {
        if (memcmp(&e->key, k, sizeof(*k)) == 0) return e.pso;
    }
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = fnClearVs;
    p.fragmentFunction = fnClearFs;
    if (k->rt_mtl_fmt != MTLPixelFormatInvalid) {
        p.colorAttachments[0].pixelFormat = (MTLPixelFormat)k->rt_mtl_fmt;
        p.colorAttachments[0].writeMask = (MTLColorWriteMask)k->color_write_mask;
    }
    p.depthAttachmentPixelFormat = (MTLPixelFormat)k->ds_mtl_fmt;
    p.stencilAttachmentPixelFormat = k->ds_has_stencil ? (MTLPixelFormat)k->ds_mtl_fmt : MTLPixelFormatInvalid;
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:p error:&err];
    if (!pso) return nil;
    if (clearPsoCache.count >= G7_R3D_CLEAR_PSO_MAX) [clearPsoCache removeObjectAtIndex:0];
    G7R3dClearPsoEntry *e = [G7R3dClearPsoEntry new];
    e->key = *k; e.pso = pso;
    [clearPsoCache addObject:e];
    return pso;
}

- (id<MTLRenderPipelineState>)getOrCreatePso:(const G7R3dPsoKey *)k
                                     vsFunc:(id<MTLFunction>)vsFn
                                     psFunc:(id<MTLFunction>)psFn
{
    for (G7R3dPsoEntry *e in psoCache) {
        if (memcmp(&e->key, k, sizeof(*k)) == 0) {
            e.lastUse = ++lruClock;
            psoCacheHits++;
            return e.pso;
        }
    }

    MTLVertexDescriptor *vd = g7_build_vertex_descriptor(k->vertex_decl_mask, k->vertex_stride);
    if (!vd) return nil;

    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = vsFn;
    p.fragmentFunction = psFn;
    p.vertexDescriptor = vd;

    if (k->rt_mtl_fmt != MTLPixelFormatInvalid) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = p.colorAttachments[0];
        ca.pixelFormat = (MTLPixelFormat)k->rt_mtl_fmt;
        MTLColorWriteMask wm = MTLColorWriteMaskNone;
        if (k->color_write_mask & 1u) wm |= MTLColorWriteMaskRed;
        if (k->color_write_mask & 2u) wm |= MTLColorWriteMaskGreen;
        if (k->color_write_mask & 4u) wm |= MTLColorWriteMaskBlue;
        if (k->color_write_mask & 8u) wm |= MTLColorWriteMaskAlpha;
        ca.writeMask = wm;

        if (k->blend_enable) {
            ca.blendingEnabled = YES;
            ca.sourceRGBBlendFactor = g7_map_blend_factor(k->blend_src);
            ca.destinationRGBBlendFactor = g7_map_blend_factor(k->blend_dst);
            ca.rgbBlendOperation = g7_map_blend_op(k->blend_op);
            ca.sourceAlphaBlendFactor = g7_map_blend_factor(k->blend_src_alpha);
            ca.destinationAlphaBlendFactor = g7_map_blend_factor(k->blend_dst_alpha);
            ca.alphaBlendOperation = g7_map_blend_op(k->blend_op_alpha);
        }
    }

    p.depthAttachmentPixelFormat = (MTLPixelFormat)k->ds_mtl_fmt;
    p.stencilAttachmentPixelFormat = k->ds_has_stencil ? (MTLPixelFormat)k->ds_mtl_fmt : MTLPixelFormatInvalid;

    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:p error:&err];
    if (!pso) {
        fprintf(stderr, "[G73D-METAL] PSO creation failed: %s\n",
                err ? err.localizedDescription.UTF8String : "unknown");
        return nil;
    }

    if (psoCache.count >= G7_R3D_PSO_CACHE_MAX) {
        NSUInteger ev = 0; uint64_t best = UINT64_MAX;
        for (NSUInteger i = 0; i < psoCache.count; ++i)
            if (psoCache[i].lastUse < best) { best = psoCache[i].lastUse; ev = i; }
        [psoCache removeObjectAtIndex:ev];
    }
    G7R3dPsoEntry *e = [G7R3dPsoEntry new];
    e->key = *k; e.lastUse = ++lruClock; e.pso = pso;
    [psoCache addObject:e];
    psoCacheMisses++;
    return pso;
}

- (G7R3dShaderEntry *)findCachedShaderStage:(uint32_t)stage sha256:(const uint8_t[32])digest
{
    for (G7R3dShaderEntry *e in shaderCache) {
        if (e.stage == stage && memcmp(e->sha256, digest, 32u) == 0) {
            e.lastUse = ++lruClock;
            shaderCacheHits++;
            return e;
        }
    }
    return nil;
}

- (G7R3dShaderEntry *)getOrCompileShaderStage:(uint32_t)stage
                                     bytecode:(const uint8_t *)bytes
                                   byteLength:(uint32_t)len
                                       errOut:(uint32_t *)errOut
{
    if (!bytes || len < 8u || (len & 3u) != 0u || len > G7_3D_MAX_SHADER_BC_BYTES) {
        *errOut = G7_3D_ERR_ENCODE;
        return nil;
    }

    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes, (CC_LONG)len, digest);

    G7R3dShaderEntry *cached = [self findCachedShaderStage:stage sha256:digest];
    if (cached) {
        *errOut = G7_3D_OK;
        return cached;
    }

    G7Sm23Translated meta;
    NSString *msl = g7_translate_d3d9_sm23_to_msl((const uint32_t *)bytes, len / 4u, stage, &meta);
    if (!msl || !meta.ok) {
        *errOut = G7_3D_ERR_ENCODE;
        return nil;
    }

    MTLCompileOptions *opts = [MTLCompileOptions new];
#if defined(__MAC_15_0)
    if (@available(macOS 15.0, *)) {
        opts.mathMode = MTLMathModeSafe;
    }
#else
    opts.fastMathEnabled = NO;
#endif

    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:msl options:opts error:&err];
    if (!lib) {
        fprintf(stderr, "[G73D-METAL] dynamic SM2/3 MSL compile failed: %s\n%s\n",
                err ? err.localizedDescription.UTF8String : "unknown",
                msl.UTF8String);
        *errOut = G7_3D_ERR_ENCODE;
        return nil;
    }

    NSString *fnName = (stage == 0u) ? @"g7_sm_vs_main" : @"g7_sm_ps_main";
    id<MTLFunction> fn = [lib newFunctionWithName:fnName];
    if (!fn) { *errOut = G7_3D_ERR_ENCODE; return nil; }

    if (shaderCache.count >= G7_R3D_SHADER_CACHE_MAX) {
        NSUInteger ev = 0; uint64_t best = UINT64_MAX;
        for (NSUInteger i = 0; i < shaderCache.count; ++i) {
            if (shaderCache[i] == boundVs || shaderCache[i] == boundPs) continue;
            if (shaderCache[i].lastUse < best) { best = shaderCache[i].lastUse; ev = i; }
        }
        uint64_t deadUid = shaderCache[ev].uid;
        [shaderCache removeObjectAtIndex:ev];
        shaderCacheEvictions++;
        for (NSInteger i = (NSInteger)psoCache.count - 1; i >= 0; --i) {
            G7R3dPsoEntry *pe = psoCache[(NSUInteger)i];
            if (pe->key.vs_uid == deadUid || pe->key.ps_uid == deadUid)
                [psoCache removeObjectAtIndex:(NSUInteger)i];
        }
    }

    G7R3dShaderEntry *entry = [G7R3dShaderEntry new];
    memcpy(entry->sha256, digest, 32u);
    entry.uid = nextShaderUid++;
    entry.stage = stage;
    entry.samplerCubeMask = meta.sampler_cube_mask;
    entry.writesDepth = meta.writes_depth;
    entry.lastUse = ++lruClock;
    entry.library = lib;
    entry.function = fn;
    [shaderCache addObject:entry];
    shaderCacheMisses++;
    *errOut = G7_3D_OK;
    return entry;
}

/* ---- Opcode Handlers (1..9 matching render3d_abi.h 1:1) ----------------- */

- (uint32_t)handleBindRt:(const G7_3D_CMD_BIND_RT *)c
{
    uint32_t err = [self flushPendingClearOnly];
    if (err != G7_3D_OK) return err;
    [self endActiveEncoder];

    if (c->color.surf_id == 0u) {
        boundRt = nil;
    } else {
        const G7_3D_RT_DESC *cd = &c->color;
        BOOL srgb = (cd->flags & G7_3D_RT_FLAG_SRGB) != 0u;
        BOOL isRgba = (cd->fmt == G7_3D_RT_FMT_RGBA8);
        uint32_t texFmt = (cd->fmt == G7_3D_RT_FMT_XRGB8) ? G7_3D_TEX_FMT_XRGB8 : G7_3D_TEX_FMT_BGRA8;

        G7R3dTexSlot *slot = [self findTexture:cd->surf_id];
        BOOL needAlloc = (!slot || slot.width != cd->w || slot.height != cd->h ||
                          slot.format != texFmt || slot.srgb != srgb || slot.isRgbaOrder != isRgba);
        if (needAlloc) {
            if (!slot) {
                if (textures.count >= G7_R3D_MAX_TEXS) return G7_3D_ERR_RESOURCE_EXHAUST;
                slot = [G7R3dTexSlot new];
                slot.resId = cd->surf_id;
                [textures addObject:slot];
            } else if (slot.usedInCmdGen == curCmdGen) {
                err = [self commitAndWait];
                if (err != G7_3D_OK) return err;
            }
            MTLPixelFormat pf = isRgba
                ? (srgb ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm)
                : (srgb ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm);

            MTLTextureDescriptor *td = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:pf width:cd->w height:cd->h mipmapped:NO];
            td.storageMode = MTLStorageModeShared;
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [device newTextureWithDescriptor:td];
            if (!tex) return G7_3D_ERR_GPU_FAULT;

            slot.kind = G7_3D_TEX_KIND_2D;
            slot.format = texFmt;
            slot.width = cd->w;
            slot.height = cd->h;
            slot.depth = 1u;
            slot.mipLevels = 1u;
            slot.srgb = srgb;
            slot.isRgbaOrder = isRgba;
            slot.isRenderTarget = YES;
            slot.baseTex = tex;
            if (cd->fmt == G7_3D_RT_FMT_XRGB8) {
                MTLTextureSwizzleChannels swz = MTLTextureSwizzleChannelsMake(
                    MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                    MTLTextureSwizzleBlue, MTLTextureSwizzleOne);
                slot.sampleView = [tex newTextureViewWithPixelFormat:pf
                                                         textureType:MTLTextureType2D
                                                              levels:NSMakeRange(0, 1)
                                                              slices:NSMakeRange(0, 1)
                                                             swizzle:swz];
            } else {
                slot.sampleView = tex;
            }
        }
        slot.pitch = cd->pitch;
        slot.rtFlags = cd->flags;
        slot.guestGpa = cd->gpa;

        if ((cd->flags & G7_3D_RT_FLAG_CPU_DIRTY) != 0u && cd->gpa != 0u) {
            if (!hostOps.guest_read) return G7_3D_ERR_GUEST_MEM;
            if ((cd->flags & G7_3D_RT_FLAG_SHARED_2D) != 0u && hostOps.sync_2d_surface) {
                if (hostOps.sync_2d_surface(hostOps.ctx, cd->surf_id, G7_3D_SYNC2D_TO_CPU) != 0)
                    return G7_3D_ERR_STATE;
            }
            if (slot.usedInCmdGen == curCmdGen) {
                err = [self commitAndWait];
                if (err != G7_3D_OK) return err;
            }
            uint64_t total = (uint64_t)cd->h * (uint64_t)cd->pitch;
            uint8_t *tmp = (uint8_t *)malloc((size_t)total);
            if (!tmp) return G7_3D_ERR_GPU_FAULT;
            if (hostOps.guest_read(hostOps.ctx, cd->gpa, tmp, (uint32_t)total) != 0) {
                free(tmp);
                return G7_3D_ERR_GUEST_MEM;
            }
            [slot.baseTex replaceRegion:MTLRegionMake2D(0, 0, cd->w, cd->h)
                            mipmapLevel:0 slice:0 withBytes:tmp bytesPerRow:cd->pitch bytesPerImage:0];
            free(tmp);
        }

        boundRt = slot;
        vpX = 0.0f; vpY = 0.0f; vpW = (float)cd->w; vpH = (float)cd->h;
        vpMinZ = 0.0f; vpMaxZ = 1.0f;
        vpExplicit = NO;
    }

    if (c->depth.surf_id == 0u) {
        boundDs = nil;
    } else {
        const G7_3D_RT_DESC *dd = &c->depth;
        MTLPixelFormat mtlDsFmt;
        BOOL hasStencil = NO;
        switch (dd->fmt) {
        case G7_3D_RT_FMT_D24S8:
            /* Apple Silicon natively promotes D24S8 -> Depth32Float_Stencil8 */
            mtlDsFmt = MTLPixelFormatDepth32Float_Stencil8;
            hasStencil = YES;
            break;
        case G7_3D_RT_FMT_D32F_S8:
            mtlDsFmt = MTLPixelFormatDepth32Float_Stencil8;
            hasStencil = YES;
            break;
        case G7_3D_RT_FMT_D32F:
            mtlDsFmt = MTLPixelFormatDepth32Float;
            hasStencil = NO;
            break;
        default:
            return G7_3D_ERR_FORMAT;
        }

        G7R3dDsSlot *ds = [self findDs:dd->surf_id];
        BOOL needDs = (!ds || ds.width != dd->w || ds.height != dd->h || ds.mtlFormat != mtlDsFmt);
        if (needDs) {
            if (!ds) {
                if (depthStencils.count >= G7_R3D_MAX_DS) return G7_3D_ERR_RESOURCE_EXHAUST;
                ds = [G7R3dDsSlot new];
                ds.resId = dd->surf_id;
                [depthStencils addObject:ds];
            }
            MTLTextureDescriptor *dtd = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:mtlDsFmt width:dd->w height:dd->h mipmapped:NO];
            dtd.storageMode = MTLStorageModePrivate;
            dtd.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> dt = [device newTextureWithDescriptor:dtd];
            if (!dt) return G7_3D_ERR_GPU_FAULT;
            ds.width = dd->w;
            ds.height = dd->h;
            ds.rtFmt = dd->fmt;
            ds.mtlFormat = mtlDsFmt;
            ds.hasStencil = hasStencil;
            ds.texture = dt;
        }
        boundDs = ds;
    }

    return G7_3D_OK;
}

- (uint32_t)handleClear:(const G7_3D_CMD_CLEAR *)c
{
    if (!boundRt && !boundDs) return G7_3D_ERR_STATE;

    float rgba[4];
    g7_argb_to_float4(c->color_argb, rgba);
    float depthVal = g7_3d_bits_to_f32(c->depth_f32_bits);
    if (depthVal < 0.0f) depthVal = 0.0f;
    if (depthVal > 1.0f) depthVal = 1.0f;

    uint32_t rtW = boundRt ? boundRt.width : boundDs.width;
    uint32_t rtH = boundRt ? boundRt.height : boundDs.height;
    uint32_t cf = c->hdr.flags;

    BOOL isSubRect = ((cf & G7_3D_CLEAR_USE_RECT) != 0u);
    if (isSubRect && c->rect_x == 0u && c->rect_y == 0u && c->rect_w >= rtW && c->rect_h >= rtH)
        isSubRect = NO;

    if (!isSubRect) {
        [self endActiveEncoder];
        if ((cf & G7_3D_CLEAR_COLOR) && boundRt) {
            pendingClearMask |= G7_3D_CLEAR_COLOR;
            memcpy(pendingClearRgba, rgba, sizeof(rgba));
        }
        if ((cf & G7_3D_CLEAR_DEPTH) && boundDs) {
            pendingClearMask |= G7_3D_CLEAR_DEPTH;
            pendingClearDepth = (double)depthVal;
        }
        if ((cf & G7_3D_CLEAR_STENCIL) && boundDs && boundDs.hasStencil) {
            pendingClearMask |= G7_3D_CLEAR_STENCIL;
            pendingClearStencil = c->stencil_u8;
        }
        return G7_3D_OK;
    }

    /* Sub-rectangle scissor clear quad */
    uint32_t x0 = c->rect_x;
    uint32_t y0 = c->rect_y;
    uint32_t x1 = (x0 + c->rect_w > rtW) ? rtW : (x0 + c->rect_w);
    uint32_t y1 = (y0 + c->rect_h > rtH) ? rtH : (y0 + c->rect_h);
    if (x0 >= x1 || y0 >= y1) return G7_3D_OK;

    uint32_t err = [self ensureRenderEncoder];
    if (err != G7_3D_OK) return err;

    G7R3dClearPsoKey ck;
    memset(&ck, 0, sizeof(ck));
    ck.rt_mtl_fmt = boundRt ? (uint32_t)boundRt.baseTex.pixelFormat : (uint32_t)MTLPixelFormatInvalid;
    ck.ds_mtl_fmt = boundDs ? (uint32_t)boundDs.mtlFormat : (uint32_t)MTLPixelFormatInvalid;
    ck.ds_has_stencil = (boundDs && boundDs.hasStencil) ? 1u : 0u;
    ck.color_write_mask = (cf & G7_3D_CLEAR_COLOR) ? (uint8_t)MTLColorWriteMaskAll : 0u;

    id<MTLRenderPipelineState> cpso = [self getOrCreateClearPso:&ck];
    if (!cpso) return G7_3D_ERR_ENCODE;

    G7R3dDssKey dk;
    memset(&dk, 0, sizeof(dk));
    if ((cf & G7_3D_CLEAR_DEPTH) && boundDs) {
        dk.depth_enable = 1u;
        dk.depth_write = 1u;
        dk.depth_func = G7_3D_CMP_ALWAYS;
    }
    if ((cf & G7_3D_CLEAR_STENCIL) && boundDs && boundDs.hasStencil) {
        dk.stencil_enable = 1u;
        dk.stencil_func = G7_3D_CMP_ALWAYS;
        dk.stencil_read_mask = 0xFFu;
        dk.stencil_write_mask = 0xFFu;
        dk.stencil_fail_op = G7_3D_STENCIL_REPLACE;
        dk.stencil_zfail_op = G7_3D_STENCIL_REPLACE;
        dk.stencil_pass_op = G7_3D_STENCIL_REPLACE;
    }
    id<MTLDepthStencilState> cdss = [self getOrCreateDss:&dk];
    if (!cdss) return G7_3D_ERR_ENCODE;

    G7R3dClearUniformsHost cu;
    memset(&cu, 0, sizeof(cu));
    memcpy(cu.color, rgba, sizeof(rgba));
    cu.depth = depthVal;

    [curEnc setViewport:(MTLViewport){0.0, 0.0, (double)rtW, (double)rtH, 0.0, 1.0}];
    [curEnc setScissorRect:(MTLScissorRect){x0, y0, x1 - x0, y1 - y0}];
    [curEnc setCullMode:MTLCullModeNone];
    [curEnc setRenderPipelineState:cpso];
    [curEnc setDepthStencilState:cdss];
    [curEnc setStencilReferenceValue:c->stencil_u8];
    [curEnc setVertexBytes:&cu length:sizeof(cu) atIndex:0];
    [curEnc setFragmentBytes:&cu length:sizeof(cu) atIndex:0];
    [curEnc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    return G7_3D_OK;
}

- (uint32_t)handleUploadBuf:(const G7_3D_CMD_UPLOAD_BUF *)c
{
    if (!hostOps.guest_read) return G7_3D_ERR_GUEST_MEM;

    G7R3dBufSlot *slot = [self findBuffer:c->buf_id];
    if (slot && slot.usedInCmdGen == curCmdGen) {
        uint32_t err = [self commitAndWait];
        if (err != G7_3D_OK) return err;
    }

    if (!slot) {
        if (buffers.count >= G7_R3D_MAX_BUFS) return G7_3D_ERR_RESOURCE_EXHAUST;
        slot = [G7R3dBufSlot new];
        slot.resId = c->buf_id;
        [buffers addObject:slot];
    }

    uint32_t allocSize = (c->size_bytes < 256u) ? 256u : c->size_bytes;
    if (!slot.buffer || slot.buffer.length < allocSize) {
        id<MTLBuffer> nb = [device newBufferWithLength:allocSize options:MTLResourceStorageModeShared];
        if (!nb) return G7_3D_ERR_GPU_FAULT;
        memset(nb.contents, 0, allocSize);
        slot.buffer = nb;
    }

    if (hostOps.guest_read(hostOps.ctx, c->gpa, slot.buffer.contents, c->size_bytes) != 0)
        return G7_3D_ERR_GUEST_MEM;

    slot.kind = c->kind;
    slot.stride = c->stride;
    slot.size = c->size_bytes;
    return G7_3D_OK;
}

- (uint32_t)handleUploadTex:(const G7_3D_CMD_UPLOAD_TEX *)c
{
    if ((c->flags & G7_3D_TEX_FLAG_SHARED_2D) != 0u) {
        G7R3dTexSlot *existing = [self findTexture:c->tex_id];
        if (existing) return G7_3D_OK;
    }

    if (!hostOps.guest_read) return G7_3D_ERR_GUEST_MEM;

    BOOL isBC = (g7_3d_tex_fmt_is_bc(c->fmt) != 0);
    BOOL srgb = (c->flags & G7_3D_TEX_FLAG_SRGB) != 0u;
    BOOL useHwBC = (isBC && supportsBC);

    MTLPixelFormat mtlFmt = MTLPixelFormatInvalid;
    switch (c->fmt) {
    case G7_3D_TEX_FMT_BGRA8:
    case G7_3D_TEX_FMT_XRGB8: mtlFmt = srgb ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm; break;
    case G7_3D_TEX_FMT_L8:
    case G7_3D_TEX_FMT_A8:    mtlFmt = MTLPixelFormatR8Unorm; break;
    case G7_3D_TEX_FMT_DXT1:
        mtlFmt = useHwBC ? (srgb ? MTLPixelFormatBC1_RGBA_sRGB : MTLPixelFormatBC1_RGBA)
                         : (srgb ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm);
        break;
    case G7_3D_TEX_FMT_DXT3:
        mtlFmt = useHwBC ? (srgb ? MTLPixelFormatBC2_RGBA_sRGB : MTLPixelFormatBC2_RGBA)
                         : (srgb ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm);
        break;
    case G7_3D_TEX_FMT_DXT5:
        mtlFmt = useHwBC ? (srgb ? MTLPixelFormatBC3_RGBA_sRGB : MTLPixelFormatBC3_RGBA)
                         : (srgb ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm);
        break;
    default: return G7_3D_ERR_FORMAT;
    }

    uint8_t *guestData = (uint8_t *)malloc(c->total_bytes);
    if (!guestData) return G7_3D_ERR_GPU_FAULT;
    if (hostOps.guest_read(hostOps.ctx, c->gpa, guestData, c->total_bytes) != 0) {
        free(guestData);
        return G7_3D_ERR_GUEST_MEM;
    }

    G7R3dTexSlot *slot = [self findTexture:c->tex_id];
    if (slot && slot.usedInCmdGen == curCmdGen) {
        uint32_t err = [self commitAndWait];
        if (err != G7_3D_OK) { free(guestData); return err; }
    }

    uint32_t depth = (c->kind == G7_3D_TEX_KIND_VOL) ? c->depth_or_faces : 1u;
    BOOL needAlloc = (!slot || slot.kind != c->kind || slot.format != c->fmt ||
                      slot.width != c->w || slot.height != c->h ||
                      slot.depth != depth || slot.mipLevels != c->mip_levels ||
                      slot.srgb != srgb);
    if (needAlloc) {
        if (!slot) {
            if (textures.count >= G7_R3D_MAX_TEXS) { free(guestData); return G7_3D_ERR_RESOURCE_EXHAUST; }
            slot = [G7R3dTexSlot new];
            slot.resId = c->tex_id;
            [textures addObject:slot];
        }
        MTLTextureDescriptor *td = nil;
        if (c->kind == G7_3D_TEX_KIND_CUBE) {
            td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:mtlFmt
                                                                       size:c->w
                                                                  mipmapped:(c->mip_levels > 1u)];
        } else if (c->kind == G7_3D_TEX_KIND_VOL) {
            td = [MTLTextureDescriptor new];
            td.textureType = MTLTextureType3D;
            td.pixelFormat = mtlFmt;
            td.width = c->w; td.height = c->h; td.depth = depth;
        } else {
            td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:mtlFmt
                                                                    width:c->w
                                                                   height:c->h
                                                                mipmapped:(c->mip_levels > 1u)];
        }
        td.mipmapLevelCount = c->mip_levels;
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead |
                   ((c->kind == G7_3D_TEX_KIND_2D && !useHwBC &&
                     (c->fmt == G7_3D_TEX_FMT_BGRA8 || c->fmt == G7_3D_TEX_FMT_XRGB8))
                        ? MTLTextureUsageRenderTarget : 0);

        id<MTLTexture> tex = [device newTextureWithDescriptor:td];
        if (!tex) { free(guestData); return G7_3D_ERR_GPU_FAULT; }

        slot.kind = c->kind;
        slot.format = c->fmt;
        slot.width = c->w;
        slot.height = c->h;
        slot.depth = depth;
        slot.mipLevels = c->mip_levels;
        slot.srgb = srgb;
        slot.isRgbaOrder = NO;
        slot.baseTex = tex;

        MTLTextureType vt = (c->kind == G7_3D_TEX_KIND_CUBE) ? MTLTextureTypeCube
                          : (c->kind == G7_3D_TEX_KIND_VOL)  ? MTLTextureType3D : MTLTextureType2D;
        NSUInteger slices = (c->kind == G7_3D_TEX_KIND_CUBE) ? 6u : 1u;

        if (c->fmt == G7_3D_TEX_FMT_L8) {
            MTLTextureSwizzleChannels swz = MTLTextureSwizzleChannelsMake(
                MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                MTLTextureSwizzleRed, MTLTextureSwizzleOne);
            slot.sampleView = [tex newTextureViewWithPixelFormat:mtlFmt textureType:vt
                                                          levels:NSMakeRange(0, c->mip_levels)
                                                          slices:NSMakeRange(0, slices)
                                                         swizzle:swz];
        } else if (c->fmt == G7_3D_TEX_FMT_A8) {
            MTLTextureSwizzleChannels swz = MTLTextureSwizzleChannelsMake(
                MTLTextureSwizzleZero, MTLTextureSwizzleZero,
                MTLTextureSwizzleZero, MTLTextureSwizzleRed);
            slot.sampleView = [tex newTextureViewWithPixelFormat:mtlFmt textureType:vt
                                                          levels:NSMakeRange(0, c->mip_levels)
                                                          slices:NSMakeRange(0, slices)
                                                         swizzle:swz];
        } else if (c->fmt == G7_3D_TEX_FMT_XRGB8) {
            MTLTextureSwizzleChannels swz = MTLTextureSwizzleChannelsMake(
                MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                MTLTextureSwizzleBlue, MTLTextureSwizzleOne);
            slot.sampleView = [tex newTextureViewWithPixelFormat:mtlFmt textureType:vt
                                                          levels:NSMakeRange(0, c->mip_levels)
                                                          slices:NSMakeRange(0, slices)
                                                         swizzle:swz];
        } else {
            slot.sampleView = tex;
        }
    }

    /* Walk tightly packed face-major, mip-minor payload matching g7_3d_tex_mip_bytes */
    uint32_t faces = (c->kind == G7_3D_TEX_KIND_CUBE) ? 6u : 1u;
    size_t off = 0u;

    for (uint32_t face = 0u; face < faces; ++face) {
        uint32_t mw = c->w, mh = c->h, md = depth;
        for (uint32_t lvl = 0u; lvl < c->mip_levels; ++lvl) {
            uint32_t rowPitch = 0u;
            size_t sliceBytes = 0u;
            if (isBC) {
                uint32_t blkB = (c->fmt == G7_3D_TEX_FMT_DXT1) ? 8u : 16u;
                uint32_t bx = (mw + 3u) / 4u;
                uint32_t by = (mh + 3u) / 4u;
                rowPitch = bx * blkB;
                sliceBytes = (size_t)rowPitch * (size_t)by;
            } else {
                uint32_t bpp = (c->fmt == G7_3D_TEX_FMT_L8 || c->fmt == G7_3D_TEX_FMT_A8) ? 1u : 4u;
                rowPitch = mw * bpp;
                sliceBytes = (size_t)rowPitch * (size_t)mh;
            }
            size_t lvlBytes = sliceBytes * (size_t)md;
            if (off + lvlBytes > c->total_bytes) {
                free(guestData);
                return G7_3D_ERR_BOUNDS;
            }

            if (isBC && !useHwBC) {
                uint8_t *dec = (uint8_t *)malloc((size_t)mw * (size_t)mh * 4u);
                if (!dec) { free(guestData); return G7_3D_ERR_GPU_FAULT; }
                g7_decode_bc_to_bgra8(c->fmt, guestData + off, rowPitch, mw, mh, dec);
                [slot.baseTex replaceRegion:MTLRegionMake2D(0, 0, mw, mh)
                                mipmapLevel:lvl slice:face
                                  withBytes:dec bytesPerRow:mw * 4u bytesPerImage:0];
                free(dec);
                bcSwUploads++;
            } else if (c->kind == G7_3D_TEX_KIND_VOL) {
                [slot.baseTex replaceRegion:MTLRegionMake3D(0, 0, 0, mw, mh, md)
                                mipmapLevel:lvl slice:0
                                  withBytes:guestData + off
                                bytesPerRow:rowPitch
                              bytesPerImage:sliceBytes];
                if (isBC) bcHwUploads++;
            } else {
                [slot.baseTex replaceRegion:MTLRegionMake2D(0, 0, mw, mh)
                                mipmapLevel:lvl slice:face
                                  withBytes:guestData + off
                                bytesPerRow:rowPitch
                              bytesPerImage:0];
                if (isBC) bcHwUploads++;
            }

            off += lvlBytes;
            if (mw > 1u) mw >>= 1u;
            if (mh > 1u) mh >>= 1u;
            if (md > 1u) md >>= 1u;
        }
    }

    free(guestData);
    return G7_3D_OK;
}

- (uint32_t)handleSetShader:(const G7_3D_CMD_SET_SHADER *)c
{
    BOOL isFfp = (c->flags & G7_3D_SHADER_FLAG_FFP) != 0u;

    /* Vertex Shader */
    if (c->vs_bc_bytes > 0u) {
        if (!hostOps.guest_read) return G7_3D_ERR_GUEST_MEM;
        uint8_t *bc = (uint8_t *)malloc(c->vs_bc_bytes);
        if (!bc) return G7_3D_ERR_GPU_FAULT;
        if (hostOps.guest_read(hostOps.ctx, c->vs_bc_gpa, bc, c->vs_bc_bytes) != 0) {
            free(bc);
            return G7_3D_ERR_GUEST_MEM;
        }
        uint32_t cerr = G7_3D_OK;
        G7R3dShaderEntry *se = [self getOrCompileShaderStage:0u bytecode:bc byteLength:c->vs_bc_bytes errOut:&cerr];
        free(bc);
        if (!se || cerr != G7_3D_OK) return cerr ? cerr : G7_3D_ERR_ENCODE;
        boundVs = se;
        ffUseWvp = NO;
    } else if (isFfp) {
        boundVs = nil;
    } else {
        G7R3dShaderEntry *cached = [self findCachedShaderStage:0u sha256:c->vs_sha256];
        if (cached) {
            boundVs = cached;
            ffUseWvp = NO;
        } else {
            return G7_3D_ERR_UNPINNED_SHADER;
        }
    }

    /* Pixel Shader */
    if (c->ps_bc_bytes > 0u) {
        if (!hostOps.guest_read) return G7_3D_ERR_GUEST_MEM;
        uint8_t *bc = (uint8_t *)malloc(c->ps_bc_bytes);
        if (!bc) return G7_3D_ERR_GPU_FAULT;
        if (hostOps.guest_read(hostOps.ctx, c->ps_bc_gpa, bc, c->ps_bc_bytes) != 0) {
            free(bc);
            return G7_3D_ERR_GUEST_MEM;
        }
        uint32_t cerr = G7_3D_OK;
        G7R3dShaderEntry *se = [self getOrCompileShaderStage:1u bytecode:bc byteLength:c->ps_bc_bytes errOut:&cerr];
        free(bc);
        if (!se || cerr != G7_3D_OK) return cerr ? cerr : G7_3D_ERR_ENCODE;
        boundPs = se;
    } else if (isFfp) {
        boundPs = nil;
    } else {
        G7R3dShaderEntry *cached = [self findCachedShaderStage:1u sha256:c->ps_sha256];
        if (cached) {
            boundPs = cached;
        } else {
            return G7_3D_ERR_UNPINNED_SHADER;
        }
    }

    /* Upload VS & PS float4 constant registers from guest GPAs */
    if (c->vs_const_vec4_count > 0u) {
        if (!hostOps.guest_read) return G7_3D_ERR_GUEST_MEM;
        if (hostOps.guest_read(hostOps.ctx, c->vs_const_gpa, vsConsts,
                               c->vs_const_vec4_count * 16u) != 0)
            return G7_3D_ERR_GUEST_MEM;
        if (!boundVs && c->vs_const_vec4_count >= 4u)
            ffUseWvp = YES;
    } else if (!boundVs) {
        ffUseWvp = NO;
    }

    if (c->ps_const_vec4_count > 0u) {
        if (!hostOps.guest_read) return G7_3D_ERR_GUEST_MEM;
        if (hostOps.guest_read(hostOps.ctx, c->ps_const_gpa, psConsts,
                               c->ps_const_vec4_count * 16u) != 0)
            return G7_3D_ERR_GUEST_MEM;
    }

    return G7_3D_OK;
}

- (uint32_t)handleSetState:(const G7_3D_CMD_SET_STATE *)c
{
    vpX    = g7_3d_bits_to_f32(c->vp_x_bits);
    vpY    = g7_3d_bits_to_f32(c->vp_y_bits);
    vpW    = g7_3d_bits_to_f32(c->vp_w_bits);
    vpH    = g7_3d_bits_to_f32(c->vp_h_bits);
    vpMinZ = g7_3d_bits_to_f32(c->vp_minz_bits);
    vpMaxZ = g7_3d_bits_to_f32(c->vp_maxz_bits);
    vpExplicit = YES;

    scissorEnable = c->scissor_enable;
    scissorX = c->scissor_x;
    scissorY = c->scissor_y;
    scissorW = c->scissor_w;
    scissorH = c->scissor_h;

    dssState.depth_enable       = c->depth_enable;
    dssState.depth_write        = c->depth_write;
    dssState.depth_func         = c->depth_func;
    dssState.stencil_enable     = c->stencil_enable;
    dssState.stencil_func       = c->stencil_func;
    dssState.stencil_read_mask  = c->stencil_read_mask;
    dssState.stencil_write_mask = c->stencil_write_mask;
    dssState.stencil_fail_op    = c->stencil_fail_op;
    dssState.stencil_zfail_op   = c->stencil_zfail_op;
    dssState.stencil_pass_op    = c->stencil_pass_op;
    stencilRef = c->stencil_ref;

    blendEnable     = c->blend_enable;
    blendSrc        = c->blend_src;
    blendDst        = c->blend_dst;
    blendOp         = c->blend_op;
    blendSrcAlpha   = c->blend_src_alpha;
    blendDstAlpha   = c->blend_dst_alpha;
    blendOpAlpha    = c->blend_op_alpha;
    colorWriteMask  = c->color_write_mask;
    blendFactorArgb = c->blend_factor_argb;

    cullMode        = c->cull_mode;
    frontFaceCcw    = c->front_face_ccw;
    alphaTestEnable = c->alpha_test_enable;
    alphaTestFunc   = c->alpha_test_func;
    alphaTestRef    = c->alpha_test_ref;

    memcpy(samplers, c->samplers, sizeof(samplers));
    return G7_3D_OK;
}

- (uint32_t)handleDraw:(const G7_3D_CMD_DRAW *)c drawsAdded:(uint32_t *)drawsOut
{
    if (!boundRt && !boundDs) return G7_3D_ERR_STATE;

    uint32_t elemCount = 0u;
    if (!g7_3d_prim_vertex_count(c->prim_type, c->prim_count, &elemCount))
        return G7_3D_ERR_DRAW_INVALID;

    G7R3dBufSlot *vb = [self findBuffer:c->vb_id];
    if (!vb || vb.kind != G7_3D_BUF_KIND_VB) return G7_3D_ERR_RESOURCE_UNKNOWN;

    G7R3dBufSlot *ib = nil;
    uint32_t ibByteOff = 0u;
    MTLIndexType mtlIdxType = MTLIndexTypeUInt16;

    if (c->indexed) {
        ib = [self findBuffer:c->ib_id];
        if (!ib || ib.kind != G7_3D_BUF_KIND_IB) return G7_3D_ERR_RESOURCE_UNKNOWN;
        uint32_t idxBytes = c->ib_fmt_u32 ? 4u : 2u;
        mtlIdxType = c->ib_fmt_u32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
        uint64_t end64 = ((uint64_t)c->start_index + (uint64_t)elemCount) * (uint64_t)idxBytes;
        if (end64 > ib.size) return G7_3D_ERR_BOUNDS;
        ibByteOff = c->start_index * idxBytes;
    } else {
        uint64_t need = ((uint64_t)c->start_index + (uint64_t)elemCount) * (uint64_t)c->vertex_stride;
        if (need > vb.size) return G7_3D_ERR_BOUNDS;
    }

    uint32_t rtW = boundRt ? boundRt.width : boundDs.width;
    uint32_t rtH = boundRt ? boundRt.height : boundDs.height;

    MTLScissorRect sc = {0, 0, rtW, rtH};
    if (scissorEnable) {
        uint32_t sx0 = scissorX;
        uint32_t sy0 = scissorY;
        uint32_t sx1 = (sx0 + scissorW > rtW) ? rtW : (sx0 + scissorW);
        uint32_t sy1 = (sy0 + scissorH > rtH) ? rtH : (sy0 + scissorH);
        if (sx0 >= sx1 || sy0 >= sy1) {
            (*drawsOut)++;
            return G7_3D_OK;
        }
        sc = (MTLScissorRect){sx0, sy0, sx1 - sx0, sy1 - sy0};
    }

    /* PSO lookup / creation */
    G7R3dPsoKey pk;
    memset(&pk, 0, sizeof(pk));
    pk.vs_uid           = boundVs ? boundVs.uid : 0u;
    pk.ps_uid           = boundPs ? boundPs.uid : 0u;
    pk.rt_mtl_fmt       = boundRt ? (uint32_t)boundRt.baseTex.pixelFormat : (uint32_t)MTLPixelFormatInvalid;
    pk.ds_mtl_fmt       = boundDs ? (uint32_t)boundDs.mtlFormat : (uint32_t)MTLPixelFormatInvalid;
    pk.ds_has_stencil   = (boundDs && boundDs.hasStencil) ? 1u : 0u;
    pk.vertex_decl_mask = c->vertex_decl_mask;
    pk.vertex_stride    = c->vertex_stride;
    pk.blend_enable     = blendEnable;
    pk.blend_src        = blendSrc;
    pk.blend_dst        = blendDst;
    pk.blend_op         = blendOp;
    pk.blend_src_alpha  = blendSrcAlpha;
    pk.blend_dst_alpha  = blendDstAlpha;
    pk.blend_op_alpha   = blendOpAlpha;
    pk.color_write_mask = colorWriteMask;

    id<MTLFunction> vsFn = boundVs ? boundVs.function : fnFfVs;
    id<MTLFunction> psFn = boundPs ? boundPs.function : fnFfFs;
    id<MTLRenderPipelineState> pso = [self getOrCreatePso:&pk vsFunc:vsFn psFunc:psFn];
    if (!pso) return G7_3D_ERR_ENCODE;

    G7R3dDssKey effDss = dssState;
    if (!boundDs) {
        effDss.depth_enable = 0u;
        effDss.depth_write = 0u;
        effDss.stencil_enable = 0u;
    } else if (!boundDs.hasStencil) {
        effDss.stencil_enable = 0u;
    }
    id<MTLDepthStencilState> dss = [self getOrCreateDss:&effDss];
    if (!dss) return G7_3D_ERR_ENCODE;

    /* Ring snapshots for uniforms & c[256] */
    uint32_t vsUOff = 0u, psUOff = 0u, vsCOff = 0u, psCOff = 0u;
    uint32_t err = [self allocConstRingBytes:sizeof(G7R3dVsUniformsHost) offsetOut:&vsUOff];
    if (err != G7_3D_OK) return err;
    err = [self allocConstRingBytes:sizeof(G7R3dPsUniformsHost) offsetOut:&psUOff];
    if (err != G7_3D_OK) return err;
    err = [self allocConstRingBytes:sizeof(vsConsts) offsetOut:&vsCOff];
    if (err != G7_3D_OK) return err;
    err = [self allocConstRingBytes:sizeof(psConsts) offsetOut:&psCOff];
    if (err != G7_3D_OK) return err;

    /* Expand G7_3D_PRIM_TRIFAN into transient triangle-list index buffer */
    BOOL expandedFan = NO;
    uint32_t fanIbOff = 0u;
    uint32_t fanIdxCount = 0u;
    if (c->prim_type == G7_3D_PRIM_TRIFAN) {
        fanIdxCount = c->prim_count * 3u;
        uint32_t fanBytes = (fanIdxCount * 4u + 15u) & ~15u;
        if (fanBytes > G7_R3D_FAN_RING_BYTES) return G7_3D_ERR_OVERFLOW;
        if (fanRingOff + fanBytes > G7_R3D_FAN_RING_BYTES) {
            err = [self commitAndWait];
            if (err != G7_3D_OK) return err;
        }
        fanIbOff = fanRingOff;
        fanRingOff += fanBytes;
        uint32_t *dstIdx = (uint32_t *)(((uint8_t *)fanRingBuf.contents) + fanIbOff);
        if (!c->indexed) {
            for (uint32_t t = 0u; t < c->prim_count; ++t) {
                dstIdx[t * 3u + 0u] = c->start_index;
                dstIdx[t * 3u + 1u] = c->start_index + t + 1u;
                dstIdx[t * 3u + 2u] = c->start_index + t + 2u;
            }
        } else if (!c->ib_fmt_u32) {
            const uint16_t *s16 = (const uint16_t *)(((const uint8_t *)ib.buffer.contents) + ibByteOff);
            for (uint32_t t = 0u; t < c->prim_count; ++t) {
                dstIdx[t * 3u + 0u] = (uint32_t)((int32_t)s16[0] + c->base_vertex);
                dstIdx[t * 3u + 1u] = (uint32_t)((int32_t)s16[t + 1u] + c->base_vertex);
                dstIdx[t * 3u + 2u] = (uint32_t)((int32_t)s16[t + 2u] + c->base_vertex);
            }
        } else {
            const uint32_t *s32 = (const uint32_t *)(((const uint8_t *)ib.buffer.contents) + ibByteOff);
            for (uint32_t t = 0u; t < c->prim_count; ++t) {
                dstIdx[t * 3u + 0u] = (uint32_t)((int32_t)s32[0] + c->base_vertex);
                dstIdx[t * 3u + 1u] = (uint32_t)((int32_t)s32[t + 1u] + c->base_vertex);
                dstIdx[t * 3u + 2u] = (uint32_t)((int32_t)s32[t + 2u] + c->base_vertex);
            }
        }
        expandedFan = YES;
    }

    err = [self ensureRenderEncoder];
    if (err != G7_3D_OK) return err;

    float effVpX = vpExplicit ? vpX : 0.0f;
    float effVpY = vpExplicit ? vpY : 0.0f;
    float effVpW = vpExplicit ? vpW : (float)rtW;
    float effVpH = vpExplicit ? vpH : (float)rtH;

    G7R3dVsUniformsHost vu;
    memset(&vu, 0, sizeof(vu));
    if (ffUseWvp) {
        memcpy(vu.wvp, vsConsts[0], 64u);
        vu.flags |= G7_R3D_VS_FLAG_USE_WVP;
    } else {
        vu.wvp[0] = vu.wvp[5] = vu.wvp[10] = vu.wvp[15] = 1.0f;
    }
    vu.viewport[0] = effVpX; vu.viewport[1] = effVpY;
    vu.viewport[2] = effVpW; vu.viewport[3] = effVpH;
    if ((c->vertex_decl_mask & G7_3D_VDECL_RHW) != 0u)
        vu.flags |= G7_R3D_VS_FLAG_POSITIONT | G7_R3D_VS_FLAG_HALF_PIXEL;

    G7R3dPsUniformsHost pu;
    memset(&pu, 0, sizeof(pu));
    pu.alpha_test_enable = alphaTestEnable;
    pu.alpha_func = alphaTestFunc;
    pu.alpha_ref = (float)alphaTestRef / 255.0f;
    if (boundRt && boundRt.format == G7_3D_TEX_FMT_XRGB8)
        pu.flags |= G7_R3D_PS_FLAG_XRGB_RT;
    pu.texture_factor[0] = pu.texture_factor[1] = pu.texture_factor[2] = pu.texture_factor[3] = 1.0f;
    pu.viewport[0] = effVpX; pu.viewport[1] = effVpY;
    pu.viewport[2] = effVpW; pu.viewport[3] = effVpH;

    id<MTLTexture> tex2dSlots[8];
    id<MTLTexture> texCubeSlots[8];
    id<MTLSamplerState> sampSlots[8];

    for (uint32_t i = 0u; i < G7_3D_MAX_SAMPLERS; ++i) {
        tex2dSlots[i] = dummyTex2d;
        texCubeSlots[i] = dummyTexCube;
        sampSlots[i] = defaultSampler;

        if (samplers[i].tex_id != 0u) {
            G7R3dTexSlot *ts = [self findTexture:samplers[i].tex_id];
            if (ts) {
                pu.tex_bound_mask |= (1u << i);
                if (ts.kind == G7_3D_TEX_KIND_CUBE) {
                    pu.tex_is_cube_mask |= (1u << i);
                    texCubeSlots[i] = ts.sampleView ? ts.sampleView : ts.baseTex;
                } else if (ts.kind == G7_3D_TEX_KIND_2D) {
                    tex2dSlots[i] = ts.sampleView ? ts.sampleView : ts.baseTex;
                }
                if (samplers[i].srgb && !ts.srgb)
                    pu.tex_srgb_mask |= (1u << i);
                ts.usedInCmdGen = curCmdGen;
                sampSlots[i] = [self getOrCreateSampler:&samplers[i]];
            }
        }
    }

    /* Default FFP TSS stage 0: MODULATE(TEX, DIFFUSE) if s0 bound, else SELECTARG2(DIFFUSE) */
    if ((pu.tex_bound_mask & 1u) != 0u) {
        pu.tss[0].color_op = G7_FF_TOP_MODULATE;
        pu.tss[0].color_arg = G7_FF_TA_TEXTURE | (G7_FF_TA_DIFFUSE << 8u);
        pu.tss[0].alpha_op = G7_FF_TOP_MODULATE;
        pu.tss[0].alpha_arg = G7_FF_TA_TEXTURE | (G7_FF_TA_DIFFUSE << 8u);
    } else {
        pu.tss[0].color_op = G7_FF_TOP_SELECTARG1;
        pu.tss[0].color_arg = G7_FF_TA_DIFFUSE;
        pu.tss[0].alpha_op = G7_FF_TOP_SELECTARG1;
        pu.tss[0].alpha_arg = G7_FF_TA_DIFFUSE;
    }
    for (uint32_t i = 1u; i < G7_3D_MAX_SAMPLERS; ++i)
        pu.tss[i].color_op = G7_FF_TOP_DISABLE;

    uint8_t *ringBase = (uint8_t *)constRingBuf.contents;
    memcpy(ringBase + vsUOff, &vu, sizeof(vu));
    memcpy(ringBase + psUOff, &pu, sizeof(pu));
    memcpy(ringBase + vsCOff, vsConsts, sizeof(vsConsts));
    memcpy(ringBase + psCOff, psConsts, sizeof(psConsts));

    [curEnc setRenderPipelineState:pso];
    [curEnc setDepthStencilState:dss];
    [curEnc setStencilReferenceValue:stencilRef];
    [curEnc setViewport:(MTLViewport){(double)effVpX, (double)effVpY,
                                      (double)effVpW, (double)effVpH,
                                      (double)vpMinZ, (double)vpMaxZ}];
    [curEnc setScissorRect:sc];
    [curEnc setFrontFacingWinding:(frontFaceCcw ? MTLWindingCounterClockwise : MTLWindingClockwise)];
    if (cullMode == G7_3D_CULL_BACK)       [curEnc setCullMode:MTLCullModeBack];
    else if (cullMode == G7_3D_CULL_FRONT) [curEnc setCullMode:MTLCullModeFront];
    else                                   [curEnc setCullMode:MTLCullModeNone];

    float bf[4];
    g7_argb_to_float4(blendFactorArgb, bf);
    [curEnc setBlendColorRed:bf[0] green:bf[1] blue:bf[2] alpha:bf[3]];

    vb.usedInCmdGen = curCmdGen;
    [curEnc setVertexBuffer:vb.buffer offset:0 atIndex:0];
    [curEnc setVertexBuffer:defaultVertBuf offset:0 atIndex:4];
    [curEnc setVertexBuffer:constRingBuf offset:vsUOff atIndex:5];
    [curEnc setVertexBuffer:constRingBuf offset:vsCOff atIndex:6];

    [curEnc setFragmentBuffer:constRingBuf offset:psUOff atIndex:0];
    [curEnc setFragmentBuffer:constRingBuf offset:psCOff atIndex:1];

    for (uint32_t i = 0u; i < G7_3D_MAX_SAMPLERS; ++i) {
        [curEnc setFragmentTexture:tex2dSlots[i] atIndex:i];
        [curEnc setFragmentTexture:texCubeSlots[i] atIndex:(8u + i)];
        [curEnc setFragmentSamplerState:sampSlots[i] atIndex:i];
        if (boundVs) {
            [curEnc setVertexTexture:tex2dSlots[i] atIndex:i];
            [curEnc setVertexTexture:texCubeSlots[i] atIndex:(8u + i)];
            [curEnc setVertexSamplerState:sampSlots[i] atIndex:i];
        }
    }

    if (expandedFan) {
        [curEnc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                           indexCount:fanIdxCount
                            indexType:MTLIndexTypeUInt32
                          indexBuffer:fanRingBuf
                    indexBufferOffset:fanIbOff];
    } else {
        MTLPrimitiveType mtlPrim = (c->prim_type == G7_3D_PRIM_TRISTRIP)
                                       ? MTLPrimitiveTypeTriangleStrip
                                       : MTLPrimitiveTypeTriangle;
        if (c->indexed) {
            ib.usedInCmdGen = curCmdGen;
            [curEnc drawIndexedPrimitives:mtlPrim
                               indexCount:elemCount
                                indexType:mtlIdxType
                              indexBuffer:ib.buffer
                        indexBufferOffset:ibByteOff
                            instanceCount:1
                               baseVertex:c->base_vertex
                             baseInstance:0];
        } else {
            [curEnc drawPrimitives:mtlPrim vertexStart:c->start_index vertexCount:elemCount];
        }
    }

    (*drawsOut)++;
    return G7_3D_OK;
}

- (uint32_t)readbackSurface:(G7R3dTexSlot *)slot
                     dstGpa:(uint64_t)dstGpa
                          w:(uint32_t)w
                          h:(uint32_t)h
                      pitch:(uint32_t)pitch
                        fmt:(uint32_t)fmt
{
    if (!slot) return G7_3D_ERR_RESOURCE_UNKNOWN;
    if (w > slot.width || h > slot.height) return G7_3D_ERR_DIMENSIONS;
    if (dstGpa == 0u || !hostOps.guest_write) return G7_3D_ERR_GUEST_MEM;

    uint32_t err = [self commitAndWait];
    if (err != G7_3D_OK) return err;

    uint64_t rowBytes = (uint64_t)w * 4u;
    uint64_t tightBytes = rowBytes * (uint64_t)h;
    uint8_t *tmp = (uint8_t *)malloc((size_t)tightBytes);
    if (!tmp) return G7_3D_ERR_GPU_FAULT;

    [slot.baseTex getBytes:tmp
               bytesPerRow:(NSUInteger)rowBytes
             bytesPerImage:0
                fromRegion:MTLRegionMake2D(0, 0, w, h)
               mipmapLevel:0
                     slice:0];

    if (fmt == G7_3D_RT_FMT_XRGB8) {
        uint32_t *px = (uint32_t *)tmp;
        uint64_t cnt = (uint64_t)w * (uint64_t)h;
        for (uint64_t i = 0u; i < cnt; ++i) px[i] |= 0xFF000000u;
    }

    if (pitch == rowBytes) {
        int rc = hostOps.guest_write(hostOps.ctx, dstGpa, tmp, (uint32_t)tightBytes);
        free(tmp);
        if (rc != 0) return G7_3D_ERR_GUEST_MEM;
    } else {
        for (uint32_t y = 0u; y < h; ++y) {
            int rc = hostOps.guest_write(hostOps.ctx,
                                         dstGpa + (uint64_t)y * (uint64_t)pitch,
                                         tmp + (size_t)y * (size_t)rowBytes,
                                         (uint32_t)rowBytes);
            if (rc != 0) { free(tmp); return G7_3D_ERR_GUEST_MEM; }
        }
        free(tmp);
    }

    if ((slot.rtFlags & G7_3D_RT_FLAG_SHARED_2D) != 0u && hostOps.sync_2d_surface) {
        hostOps.sync_2d_surface(hostOps.ctx, slot.resId, G7_3D_SYNC2D_FROM_CPU);
    }
    return G7_3D_OK;
}

- (uint32_t)handleSyncRead:(const G7_3D_CMD_SYNC_READ *)c
{
    G7R3dTexSlot *slot = [self findTexture:c->surf_id];
    return [self readbackSurface:slot dstGpa:c->dst_gpa w:c->w h:c->h pitch:c->pitch fmt:c->fmt];
}

- (uint32_t)handleDiscardRes:(const G7_3D_CMD_DISCARD_RES *)c
{
    uint32_t err = [self commitAndWait];
    if (err != G7_3D_OK) return err;

    if (c->res_kind == G7_3D_RES_KIND_BUF) {
        for (NSInteger i = (NSInteger)buffers.count - 1; i >= 0; --i)
            if (buffers[(NSUInteger)i].resId == c->res_id) [buffers removeObjectAtIndex:(NSUInteger)i];
    } else if (c->res_kind == G7_3D_RES_KIND_RT || c->res_kind == G7_3D_RES_KIND_TEX) {
        for (NSInteger i = (NSInteger)textures.count - 1; i >= 0; --i) {
            if (textures[(NSUInteger)i].resId == c->res_id) {
                if (boundRt == textures[(NSUInteger)i]) boundRt = nil;
                [textures removeObjectAtIndex:(NSUInteger)i];
            }
        }
    } else if (c->res_kind == G7_3D_RES_KIND_DEPTH) {
        for (NSInteger i = (NSInteger)depthStencils.count - 1; i >= 0; --i) {
            if (depthStencils[(NSUInteger)i].resId == c->res_id) {
                if (boundDs == depthStencils[(NSUInteger)i]) boundDs = nil;
                [depthStencils removeObjectAtIndex:(NSUInteger)i];
            }
        }
    }
    return G7_3D_OK;
}

/* ---- Atomic Batch Validation & Execution -------------------------------- */

- (uint32_t)submitBatch:(const uint8_t *)data
                  bytes:(uint32_t)bytes
            expectedSeq:(uint32_t)expectedSeq
{
    if (status == G7_3D_STATUS_FAULT)
        return G7_3D_ERR_GPU_FAULT;

    uint32_t validatedDraws = 0u;
    uint32_t err = g7_3d_validate_batch(data, bytes, &validatedDraws);
    if (err != G7_3D_OK) {
        lastErr = err;
        faultCount++;
        status = G7_3D_STATUS_IDLE | G7_3D_STATUS_FAULT;
        return err;
    }

    G7_3D_CMD_HEADER hdr;
    memcpy(&hdr, data, sizeof(hdr));
    if (expectedSeq != 0u && hdr.seq != expectedSeq) {
        lastErr = G7_3D_ERR_HEADER;
        faultCount++;
        status = G7_3D_STATUS_IDLE | G7_3D_STATUS_FAULT;
        return G7_3D_ERR_HEADER;
    }

    status = G7_3D_STATUS_BUSY;
    uint32_t batchDraws = 0u;
    uint32_t off = (uint32_t)sizeof(G7_3D_CMD_HEADER);

    for (uint32_t i = 0u; i < hdr.op_count; ++i) {
        G7_3D_OP_HDR oh;
        memcpy(&oh, data + off, sizeof(oh));

        switch (oh.opcode) {
        case G7_3D_OP_CLEAR: {
            G7_3D_CMD_CLEAR c; memcpy(&c, data + off, sizeof(c));
            err = [self handleClear:&c];
            break;
        }
        case G7_3D_OP_BIND_RT: {
            G7_3D_CMD_BIND_RT c; memcpy(&c, data + off, sizeof(c));
            err = [self handleBindRt:&c];
            break;
        }
        case G7_3D_OP_UPLOAD_BUF: {
            G7_3D_CMD_UPLOAD_BUF c; memcpy(&c, data + off, sizeof(c));
            err = [self handleUploadBuf:&c];
            break;
        }
        case G7_3D_OP_UPLOAD_TEX: {
            G7_3D_CMD_UPLOAD_TEX c; memcpy(&c, data + off, sizeof(c));
            err = [self handleUploadTex:&c];
            break;
        }
        case G7_3D_OP_SET_SHADER: {
            G7_3D_CMD_SET_SHADER c; memcpy(&c, data + off, sizeof(c));
            err = [self handleSetShader:&c];
            break;
        }
        case G7_3D_OP_SET_STATE: {
            G7_3D_CMD_SET_STATE c; memcpy(&c, data + off, sizeof(c));
            err = [self handleSetState:&c];
            break;
        }
        case G7_3D_OP_DRAW: {
            G7_3D_CMD_DRAW c; memcpy(&c, data + off, sizeof(c));
            err = [self handleDraw:&c drawsAdded:&batchDraws];
            break;
        }
        case G7_3D_OP_SYNC_READ: {
            G7_3D_CMD_SYNC_READ c; memcpy(&c, data + off, sizeof(c));
            err = [self handleSyncRead:&c];
            break;
        }
        case G7_3D_OP_DISCARD_RES: {
            G7_3D_CMD_DISCARD_RES c; memcpy(&c, data + off, sizeof(c));
            err = [self handleDiscardRes:&c];
            break;
        }
        default:
            err = G7_3D_ERR_OP_UNKNOWN;
            break;
        }

        if (err != G7_3D_OK) {
            [self abortUncommittedWork];
            pendingClearMask = 0u;
            lastErr = err;
            if (err != G7_3D_ERR_GPU_FAULT) {
                faultCount++;
                status = G7_3D_STATUS_IDLE | G7_3D_STATUS_FAULT;
            }
            return err;
        }
        off += oh.size_bytes;
    }

    err = [self commitAndWait];
    if (err != G7_3D_OK) return err;

    /* Optional end-of-batch RT sync / shared 2D handoff */
    if ((hdr.flags & G7_3D_BATCH_FLAG_SYNC_RT_AFTER) != 0u &&
        boundRt && boundRt.guestGpa != 0u) {
        uint32_t rtFmt = boundRt.isRgbaOrder ? G7_3D_RT_FMT_RGBA8
                       : (boundRt.format == G7_3D_TEX_FMT_XRGB8 ? G7_3D_RT_FMT_XRGB8 : G7_3D_RT_FMT_BGRA8);
        err = [self readbackSurface:boundRt dstGpa:boundRt.guestGpa
                                  w:boundRt.width h:boundRt.height
                              pitch:boundRt.pitch fmt:rtFmt];
        if (err != G7_3D_OK) {
            lastErr = err;
            faultCount++;
            status = G7_3D_STATUS_IDLE | G7_3D_STATUS_FAULT;
            return err;
        }
    } else if ((hdr.flags & G7_3D_BATCH_FLAG_SHARED_2D_HANDOFF) != 0u &&
               boundRt && hostOps.sync_2d_surface) {
        hostOps.sync_2d_surface(hostOps.ctx, boundRt.resId, G7_3D_SYNC2D_FROM_CPU);
    }

    batchCount++;
    drawCount += batchDraws;
    completedSeq = (expectedSeq != 0u) ? expectedSeq : hdr.seq;
    lastErr = G7_3D_OK;
    status = G7_3D_STATUS_IDLE;
    return G7_3D_OK;
}

- (uint32_t)resetEngine
{
    [self abortUncommittedWork];
    [buffers removeAllObjects];
    [textures removeAllObjects];
    [depthStencils removeAllObjects];
    [self resetRenderStateToDefaults];
    /* Preserve cumulative lifetime counters (batchCount, drawCount, faultCount,
     * gpuUs) across RESET so exit telemetry reflects true GPU activity. */
    resetCount++;
    completedSeq = 0u;
    lastErr = G7_3D_OK;
    status = G7_3D_STATUS_IDLE;
    return G7_3D_OK;
}

@end

/* ---- Public C API Wrappers ---------------------------------------------- */

struct g7_r3d_ctx {
    void *engineRef;
};

g7_r3d_ctx *g7_r3d_metal_create(void *mtl_device_ptr,
                                void *mtl_queue_ptr,
                                const char *shader_path,
                                const g7_r3d_host_ops *host_ops,
                                uint32_t *err_out)
{
    @autoreleasepool {
        id<MTLDevice> dev = (__bridge id<MTLDevice>)mtl_device_ptr;
        id<MTLCommandQueue> q = (__bridge id<MTLCommandQueue>)mtl_queue_ptr;
        G7R3dMetalEngine *eng = [G7R3dMetalEngine new];
        uint32_t err = [eng initWithDevice:dev queue:q shaderPath:shader_path hostOps:host_ops];
        if (err_out) *err_out = err;
        if (err != G7_3D_OK) return NULL;

        g7_r3d_ctx *ctx = (g7_r3d_ctx *)calloc(1, sizeof(g7_r3d_ctx));
        if (!ctx) {
            if (err_out) *err_out = G7_3D_ERR_GPU_FAULT;
            return NULL;
        }
        ctx->engineRef = (void *)CFBridgingRetain(eng);
        return ctx;
    }
}

void g7_r3d_metal_destroy(g7_r3d_ctx *ctx)
{
    @autoreleasepool {
        if (!ctx) return;
        if (ctx->engineRef) {
            G7R3dMetalEngine *eng = (G7R3dMetalEngine *)CFBridgingRelease(ctx->engineRef);
            [eng abortUncommittedWork];
            ctx->engineRef = NULL;
        }
        free(ctx);
    }
}

uint32_t g7_r3d_metal_reset(g7_r3d_ctx *ctx)
{
    @autoreleasepool {
        if (!ctx || !ctx->engineRef) return G7_3D_ERR_STATE;
        G7R3dMetalEngine *eng = (__bridge G7R3dMetalEngine *)ctx->engineRef;
        return [eng resetEngine];
    }
}

uint32_t g7_r3d_metal_submit_batch(g7_r3d_ctx *ctx,
                                   const void *batch_data,
                                   uint32_t batch_bytes,
                                   uint32_t expected_seq)
{
    @autoreleasepool {
        if (!ctx || !ctx->engineRef) return G7_3D_ERR_STATE;
        G7R3dMetalEngine *eng = (__bridge G7R3dMetalEngine *)ctx->engineRef;
        return [eng submitBatch:(const uint8_t *)batch_data bytes:batch_bytes expectedSeq:expected_seq];
    }
}

uint32_t g7_r3d_metal_get_caps(const g7_r3d_ctx *ctx)
{
    if (!ctx || !ctx->engineRef) return 0u;
    G7R3dMetalEngine *eng = (__bridge G7R3dMetalEngine *)ctx->engineRef;
    return eng->caps;
}

void g7_r3d_metal_get_stats(const g7_r3d_ctx *ctx, g7_r3d_metal_stats *out)
{
    @autoreleasepool {
        if (!out) return;
        memset(out, 0, sizeof(*out));
        if (!ctx || !ctx->engineRef) return;
        G7R3dMetalEngine *eng = (__bridge G7R3dMetalEngine *)ctx->engineRef;

        out->initialized = 1u;
        out->caps = eng->caps;
        out->status = eng->status;
        out->last_err = eng->lastErr;
        out->batch_count = eng->batchCount;
        out->draw_count = eng->drawCount;
        out->fault_count = eng->faultCount;
        out->completed_seq = eng->completedSeq;
        out->gpu_us = eng->gpuUs;

        out->shader_cache_hits = eng->shaderCacheHits;
        out->shader_cache_misses = eng->shaderCacheMisses;
        out->shader_cache_entries = (uint32_t)eng->shaderCache.count;
        out->shader_cache_evictions = eng->shaderCacheEvictions;
        out->pso_cache_hits = eng->psoCacheHits;
        out->pso_cache_misses = eng->psoCacheMisses;
        out->pso_cache_entries = (uint32_t)eng->psoCache.count;
        out->dss_cache_entries = (uint32_t)eng->dssCache.count;
        out->sampler_cache_entries = (uint32_t)eng->samplerCache.count;

        out->supports_bc_compression = eng->supportsBC ? 1u : 0u;
        out->bc_hw_uploads = eng->bcHwUploads;
        out->bc_sw_uploads = eng->bcSwUploads;
        out->depth24_stencil8_supported = eng->supportsD24S8 ? 1u : 0u;
        out->active_buffers = (uint32_t)eng->buffers.count;
        out->active_textures = (uint32_t)eng->textures.count;
        out->active_ds = (uint32_t)eng->depthStencils.count;

        uint32_t rts = 0u;
        for (G7R3dTexSlot *t in eng->textures) {
            if (t.isRenderTarget) rts++;
        }
        out->active_rts = rts;

        if (eng->device && eng->device.name) {
            snprintf(out->device_name, sizeof(out->device_name), "%s",
                     eng->device.name.UTF8String);
        }
    }
}
