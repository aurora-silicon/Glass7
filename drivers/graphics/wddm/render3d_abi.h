/* SPDX-License-Identifier: MIT
 * Locked v2 General-Purpose G15C 3D TA/FS Render Engine wire ABI for Glass7.
 *
 * Consumed identically by:
 *   - Windows 7 WDDM UMD/KMD (MSVC / clang-cl, including -mno-sse -mno-mmx -mno-avx KMD)
 *   - Freestanding ARM64 UEFI G15C v2 3D render engine (zero float / zero _fltused)
 *   - Host offline/E2E verification harnesses
 *
 * STRICT FREESTANDING C11 CONTRACT:
 *   - ZERO floating-point types (float/double) anywhere in this header.
 *   - All floating-point values are transported as raw IEEE-754 binary32
 *     uint32_t bit patterns (*_bits) with pure-integer validation helpers.
 *   - Every wire structure is explicitly padded to an 8-byte multiple with
 *     zero implicit compiler padding holes and locked by _Static_assert.
 */
#ifndef G7_RENDER3D_ABI_H
#define G7_RENDER3D_ABI_H

#if defined(_KERNEL_MODE) && defined(_MSC_VER) && !defined(__clang__)
typedef signed char        int8_t;
typedef unsigned char      uint8_t;
typedef short              int16_t;
typedef unsigned short     uint16_t;
typedef int                int32_t;
typedef unsigned int       uint32_t;
typedef long long          int64_t;
typedef unsigned long long uint64_t;
typedef unsigned long long size_t;
#else
#include <stddef.h>
#include <stdint.h>
#endif

#if defined(__cplusplus)
#define G7_3D_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define G7_3D_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

#if defined(__cplusplus)
extern "C" {
#endif

/* ============================================================================
 * 1. BAR2 MMIO Register Window (+0x640..+0x67C)
 *    Disjoint from WDDM IRQ (+0x600..+0x60C), Accel2D (+0x610..+0x63C),
 *    and legacy triangle readback (+0x700..+0x7FC).
 * ============================================================================ */

#define G7_3D_ID                0x47373344u /* "G73D" */
#define G7_3D_VERSION           0x00020001u /* v2.1 */
#define G7_3D_RESET_MAGIC       0x52535433u /* "RST3" */

#define G7_3D_REG_BASE          0x640u
#define G7_3D_REG_ID            0x640u /* RO: G7_3D_ID ("G73D") */
#define G7_3D_REG_VERSION       0x644u /* RO: G7_3D_VERSION (0x00020001) */
#define G7_3D_REG_CAPS          0x648u /* RO: G7_3D_CAP_* bitmask */
#define G7_3D_REG_STATUS        0x64Cu /* RO: G7_3D_STATUS_* bitmask */
#define G7_3D_REG_RING_GPA_LO   0x650u /* RW: command buffer GPA [31:0] */
#define G7_3D_REG_RING_GPA_HI   0x654u /* RW: command buffer GPA [63:32] */
#define G7_3D_REG_RING_BYTES    0x658u /* RW: command buffer bytes (max 262144) */
#define G7_3D_REG_DOORBELL      0x65Cu /* WO: write target seq to execute batch */
#define G7_3D_REG_COMPLETED_SEQ 0x660u /* RO: last retired batch sequence */
#define G7_3D_REG_LAST_ERR      0x664u /* RO: last G7_3D_ERR_* code */
#define G7_3D_REG_BATCH_COUNT   0x668u /* RO: total retired batches */
#define G7_3D_REG_DRAW_COUNT    0x66Cu /* RO: total retired 3D draws */
#define G7_3D_REG_FAULT_COUNT   0x670u /* RO: total latched/rejected faults */
#define G7_3D_REG_GPU_US_LO     0x674u /* RO: cumulative GPU active microseconds [31:0] */
#define G7_3D_REG_GPU_US_HI     0x678u /* RO: cumulative GPU active microseconds [63:32] */
#define G7_3D_REG_RESET         0x67Cu /* WO: write G7_3D_RESET_MAGIC ("RST3") */
#define G7_3D_REG_END           0x67Cu

G7_3D_STATIC_ASSERT(G7_3D_REG_BASE == 0x640u, "render3d BAR2 base must be 0x640");
G7_3D_STATIC_ASSERT(G7_3D_REG_END == 0x67Cu, "render3d BAR2 end must be 0x67C");
G7_3D_STATIC_ASSERT(G7_3D_REG_BASE > 0x63Cu, "render3d must not overlap Accel2D regs");
G7_3D_STATIC_ASSERT(G7_3D_REG_END < 0x700u, "render3d must not overlap legacy triangle +0x700");

/* Capabilities (G7_3D_REG_CAPS) */
#define G7_3D_CAP_RENDER3D          (1u << 0)
#define G7_3D_CAP_DEPTH_STENCIL     (1u << 1)
#define G7_3D_CAP_ALPHA_BLEND       (1u << 2)
#define G7_3D_CAP_TEXTURES_8        (1u << 3)
#define G7_3D_CAP_DXT_BC123         (1u << 4)
#define G7_3D_CAP_CUBEMAP           (1u << 5)
#define G7_3D_CAP_SM2_DYNAMIC       (1u << 6)
#define G7_3D_CAP_SM3_DYNAMIC       (1u << 7)
#define G7_3D_CAP_SHARED_VM_WITH_2D (1u << 8)
#define G7_3D_CAP_RAM_STATUS        (1u << 9)
#define G7_3D_RAM_STATUS_OFF        0xFF00u /* +0xFF00 done_seq, +0xFF04 status, +0xFF08 last_err */
#define G7_3D_CAPS_ALL_V2           0x000001FFu

/* Engine Status bits (G7_3D_REG_STATUS) */
#define G7_3D_STATUS_BUSY           (1u << 0)
#define G7_3D_STATUS_FAULT          (1u << 1)
#define G7_3D_STATUS_IDLE           (1u << 2)

/* ============================================================================
 * 2. Command Stream Magic, Limits & Error Codes
 * ============================================================================ */

#define G7_RENDER_3D_MAGIC          0x33443747u /* "G7D3" */
#define G7_RENDER_3D_VERSION        1u

#define G7_3D_RING_MAX_BYTES        262144u     /* 256 KiB max command buffer */
#define G7_3D_MAX_OPS_PER_BATCH     512u
#define G7_3D_MAX_DRAWS_PER_PASS    64u
#define G7_3D_MAX_WIDTH             2048u
#define G7_3D_MAX_HEIGHT            2048u
#define G7_3D_MAX_PITCH             8192u       /* 2048 px * 4 B (16-B aligned) */
#define G7_3D_MAX_RT_BYTES          (16u * 1024u * 1024u)
#define G7_3D_MAX_BUF_BYTES         (16u * 1024u * 1024u)
#define G7_3D_MAX_TEX_BYTES         (16u * 1024u * 1024u)
#define G7_3D_MAX_VERTICES_PER_DRAW 65536u
#define G7_3D_MAX_INDICES_PER_DRAW  65536u
#define G7_3D_MAX_VERTEX_STRIDE     256u
#define G7_3D_MAX_SAMPLERS          8u
#define G7_3D_MAX_MIP_LEVELS        12u         /* floor(log2(2048)) + 1 */
#define G7_3D_MAX_VOL_DEPTH         256u
#define G7_3D_MAX_CONST_VEC4        256u
#define G7_3D_MAX_SHADER_BC_BYTES   65536u

/* Canonical IEEE-754 binary32 constants (integer bit patterns) */
#define G7_3D_F32_ZERO              0x00000000u /* 0.0f */
#define G7_3D_F32_ONE               0x3F800000u /* 1.0f */

/* Error codes (G7_3D_REG_LAST_ERR) */
#define G7_3D_OK                    0u
#define G7_3D_ERR_ARGUMENT          1u
#define G7_3D_ERR_STATE             2u
#define G7_3D_ERR_BUSY              3u
#define G7_3D_ERR_HEADER            4u
#define G7_3D_ERR_OP_UNKNOWN        5u
#define G7_3D_ERR_OP_SIZE           6u
#define G7_3D_ERR_BOUNDS            7u
#define G7_3D_ERR_ALIGNMENT         8u
#define G7_3D_ERR_DIMENSIONS        9u
#define G7_3D_ERR_PITCH             10u
#define G7_3D_ERR_FORMAT            11u
#define G7_3D_ERR_FLOAT             12u
#define G7_3D_ERR_OVERFLOW          13u
#define G7_3D_ERR_RESOURCE_UNKNOWN  14u
#define G7_3D_ERR_RESOURCE_EXHAUST  15u
#define G7_3D_ERR_UNPINNED_SHADER   16u
#define G7_3D_ERR_STATE_INVALID     17u
#define G7_3D_ERR_DRAW_INVALID      18u
#define G7_3D_ERR_GUEST_MEM         19u
#define G7_3D_ERR_UAT               20u
#define G7_3D_ERR_ENCODE            21u
#define G7_3D_ERR_GPU_SUBMIT        22u
#define G7_3D_ERR_GPU_TIMEOUT       23u
#define G7_3D_ERR_GPU_FAULT         24u

/* ============================================================================
 * 3. Opcodes, Formats, Resource Kinds & Render State Enums
 * ============================================================================ */

/* Command opcodes */
#define G7_3D_OP_CLEAR              1u
#define G7_3D_OP_BIND_RT            2u
#define G7_3D_OP_UPLOAD_BUF         3u
#define G7_3D_OP_UPLOAD_TEX         4u
#define G7_3D_OP_SET_SHADER         5u
#define G7_3D_OP_SET_STATE          6u
#define G7_3D_OP_DRAW               7u
#define G7_3D_OP_SYNC_READ          8u
#define G7_3D_OP_DISCARD_RES        9u

/* Batch header flags */
#define G7_3D_BATCH_FLAG_SYNC_RT_AFTER    (1u << 0)
#define G7_3D_BATCH_FLAG_SHARED_2D_HANDOFF (1u << 1)
#define G7_3D_BATCH_FLAGS_VALID           0x00000003u

/* Clear flags (G7_3D_OP_CLEAR hdr.flags) */
#define G7_3D_CLEAR_COLOR           (1u << 0)
#define G7_3D_CLEAR_DEPTH           (1u << 1)
#define G7_3D_CLEAR_STENCIL         (1u << 2)
#define G7_3D_CLEAR_USE_RECT        (1u << 3)
#define G7_3D_CLEAR_FLAGS_VALID     0x0000000Fu

/* Render target formats */
#define G7_3D_RT_FMT_NONE           0u
#define G7_3D_RT_FMT_BGRA8          1u /* A8R8G8B8 linear */
#define G7_3D_RT_FMT_XRGB8          2u /* X8R8G8B8 linear */
#define G7_3D_RT_FMT_RGBA8          3u /* A8B8G8R8 linear */
#define G7_3D_RT_FMT_D32F           4u /* GPU-tiled Z32_FLOAT */
#define G7_3D_RT_FMT_D24S8          5u /* Promoted to tiled Z32F + S8 planes */
#define G7_3D_RT_FMT_D32F_S8        6u /* GPU-tiled Z32_FLOAT + S8 */

/* Render target flags */
#define G7_3D_RT_FLAG_LOAD          (1u << 0)
#define G7_3D_RT_FLAG_STORE         (1u << 1)
#define G7_3D_RT_FLAG_SHARED_2D     (1u << 2) /* Surface lives in shared VM_present 2D pool */
#define G7_3D_RT_FLAG_CPU_DIRTY     (1u << 3)
#define G7_3D_RT_FLAG_SRGB          (1u << 4)
#define G7_3D_RT_FLAGS_VALID        0x0000001Fu

/* Buffer kinds & flags (G7_3D_OP_UPLOAD_BUF) */
#define G7_3D_BUF_KIND_VB           1u
#define G7_3D_BUF_KIND_IB           2u
#define G7_3D_BUF_FLAG_DYNAMIC      (1u << 0)
#define G7_3D_BUF_FLAG_CPU_DIRTY    (1u << 1)
#define G7_3D_BUF_FLAGS_VALID       0x00000003u

/* Texture kinds, formats & flags (G7_3D_OP_UPLOAD_TEX) */
#define G7_3D_TEX_KIND_2D           1u
#define G7_3D_TEX_KIND_CUBE         2u
#define G7_3D_TEX_KIND_VOL          3u

#define G7_3D_TEX_FMT_BGRA8         1u
#define G7_3D_TEX_FMT_XRGB8         2u
#define G7_3D_TEX_FMT_L8            3u
#define G7_3D_TEX_FMT_A8            4u
#define G7_3D_TEX_FMT_DXT1          5u /* BC1: 8 bytes per 4x4 block */
#define G7_3D_TEX_FMT_DXT3          6u /* BC2: 16 bytes per 4x4 block */
#define G7_3D_TEX_FMT_DXT5          7u /* BC3: 16 bytes per 4x4 block */

#define G7_3D_TEX_FLAG_SRGB         (1u << 0)
#define G7_3D_TEX_FLAG_SHARED_2D    (1u << 1) /* Zero-copy import from VM_present 2D/RT surface */
#define G7_3D_TEX_FLAG_LINEAR       (1u << 2)
#define G7_3D_TEX_FLAGS_VALID       0x00000007u

/* Shader flags (G7_3D_OP_SET_SHADER) */
#define G7_3D_SHADER_FLAG_PINNED    (1u << 0) /* Lookup pre-pinned AGX3B pair by SHA-256 */
#define G7_3D_SHADER_FLAG_SM2       (1u << 1)
#define G7_3D_SHADER_FLAG_SM3       (1u << 2)
#define G7_3D_SHADER_FLAG_FFP       (1u << 3)
#define G7_3D_SHADER_FLAGS_VALID    0x0000000Fu

/* Comparison functions (matches G15C HAL200 ZS Func 0..7) */
#define G7_3D_CMP_NEVER             0u
#define G7_3D_CMP_LESS              1u
#define G7_3D_CMP_EQUAL             2u
#define G7_3D_CMP_LEQUAL            3u
#define G7_3D_CMP_GREATER           4u
#define G7_3D_CMP_NOTEQUAL          5u
#define G7_3D_CMP_GEQUAL            6u
#define G7_3D_CMP_ALWAYS            7u

/* Stencil operations (matches G15C HAL200 Stencil Op 0..7) */
#define G7_3D_STENCIL_KEEP          0u
#define G7_3D_STENCIL_ZERO          1u
#define G7_3D_STENCIL_REPLACE       2u
#define G7_3D_STENCIL_INCRSAT       3u
#define G7_3D_STENCIL_DECRSAT       4u
#define G7_3D_STENCIL_INVERT        5u
#define G7_3D_STENCIL_INCRWRAP      6u
#define G7_3D_STENCIL_DECRWRAP      7u

/* Blend factors (D3D9-compatible) */
#define G7_3D_BLEND_ZERO            0u
#define G7_3D_BLEND_ONE             1u
#define G7_3D_BLEND_SRCCOLOR        2u
#define G7_3D_BLEND_INVSRCCOLOR     3u
#define G7_3D_BLEND_SRCALPHA        4u
#define G7_3D_BLEND_INVSRCALPHA     5u
#define G7_3D_BLEND_DESTALPHA       6u
#define G7_3D_BLEND_INVDESTALPHA    7u
#define G7_3D_BLEND_DESTCOLOR       8u
#define G7_3D_BLEND_INVDESTCOLOR    9u
#define G7_3D_BLEND_SRCALPHASAT     10u
#define G7_3D_BLEND_FACTOR          11u
#define G7_3D_BLEND_INVFACTOR       12u
#define G7_3D_BLEND_MAX             12u

/* Blend operations */
#define G7_3D_BLENDOP_ADD           0u
#define G7_3D_BLENDOP_SUBTRACT      1u
#define G7_3D_BLENDOP_REVSUBTRACT   2u
#define G7_3D_BLENDOP_MIN           3u
#define G7_3D_BLENDOP_MAX           4u

/* Cull modes (matches G15C PPP Cull bits [1:0]) */
#define G7_3D_CULL_NONE             0u
#define G7_3D_CULL_FRONT            1u
#define G7_3D_CULL_BACK             2u

/* Sampler address / filter modes */
#define G7_3D_ADDR_CLAMP            0u /* Clamp to edge */
#define G7_3D_ADDR_WRAP             1u /* Repeat */
#define G7_3D_ADDR_MIRROR           2u /* Mirrored repeat */
#define G7_3D_ADDR_BORDER           3u /* Clamp to border */
#define G7_3D_ADDR_MAX              3u

#define G7_3D_FILTER_POINT          0u
#define G7_3D_FILTER_LINEAR         1u
#define G7_3D_FILTER_MAX            1u

#define G7_3D_MIP_NONE              0u
#define G7_3D_MIP_POINT             1u
#define G7_3D_MIP_LINEAR            2u
#define G7_3D_MIP_MAX               2u

/* Draw primitive types */
#define G7_3D_PRIM_TRILIST          1u
#define G7_3D_PRIM_TRISTRIP         2u
#define G7_3D_PRIM_TRIFAN           3u

/* Vertex declaration mask bits (G7_3D_CMD_DRAW.vertex_decl_mask) */
#define G7_3D_VDECL_POS             (1u << 0)  /* float3/float4 position */
#define G7_3D_VDECL_RHW             (1u << 1)  /* pre-transformed XYZRHW */
#define G7_3D_VDECL_NORMAL          (1u << 2)  /* float3 normal */
#define G7_3D_VDECL_DIFFUSE         (1u << 3)  /* color0 (ARGB or float4) */
#define G7_3D_VDECL_SPECULAR        (1u << 4)  /* color1 */
#define G7_3D_VDECL_TEX0            (1u << 5)
#define G7_3D_VDECL_TEX1            (1u << 6)
#define G7_3D_VDECL_TEX2            (1u << 7)
#define G7_3D_VDECL_TEX3            (1u << 8)
#define G7_3D_VDECL_TEX4            (1u << 9)
#define G7_3D_VDECL_TEX5            (1u << 10)
#define G7_3D_VDECL_TEX6            (1u << 11)
#define G7_3D_VDECL_TEX7            (1u << 12)
#define G7_3D_VDECL_VALID_MASK      0x00001FFFu

/* Discard resource kinds (G7_3D_OP_DISCARD_RES) */
#define G7_3D_RES_KIND_RT           1u
#define G7_3D_RES_KIND_BUF          2u
#define G7_3D_RES_KIND_TEX          3u
#define G7_3D_RES_KIND_DEPTH        4u

/* ============================================================================
 * 4. Fixed Packed Command Buffer Structures (8-byte aligned, zero holes)
 * ============================================================================ */

typedef struct G7_3D_CMD_HEADER {
    uint32_t magic;       /* G7_RENDER_3D_MAGIC ("G7D3") */
    uint32_t version;     /* G7_RENDER_3D_VERSION (1) */
    uint32_t seq;         /* Monotonic guest sequence number */
    uint32_t flags;       /* G7_3D_BATCH_FLAG_* */
    uint32_t op_count;    /* 0..G7_3D_MAX_OPS_PER_BATCH */
    uint32_t total_bytes; /* sizeof(G7_3D_CMD_HEADER) + op bytes, 8-B aligned */
    uint32_t reserved[2]; /* Must be 0 */
} G7_3D_CMD_HEADER;

typedef struct G7_3D_OP_HDR {
    uint16_t opcode;      /* G7_3D_OP_* (1..9) */
    uint16_t size_bytes;  /* Exact sizeof(G7_3D_CMD_*), 8-B aligned */
    uint32_t flags;       /* Op-specific flags */
} G7_3D_OP_HDR;

/* Op 1: G7_3D_OP_CLEAR */
typedef struct G7_3D_CMD_CLEAR {
    G7_3D_OP_HDR hdr;            /* hdr.flags = G7_3D_CLEAR_* */
    uint32_t     color_argb;     /* ARGB8888 clear color */
    uint32_t     depth_f32_bits; /* IEEE-754 f32 clear depth */
    uint8_t      stencil_u8;     /* 8-bit clear stencil */
    uint8_t      pad[3];         /* Must be 0 */
    uint32_t     rect_x;         /* Clear rect origin X (when USE_RECT set) */
    uint32_t     rect_y;         /* Clear rect origin Y */
    uint32_t     rect_w;         /* Clear rect width */
    uint32_t     rect_h;         /* Clear rect height */
    uint32_t     reserved;       /* Must be 0 */
} G7_3D_CMD_CLEAR;

/* Op 2: G7_3D_OP_BIND_RT */
typedef struct G7_3D_RT_DESC {
    uint32_t surf_id; /* 0 = unbound; non-zero handle */
    uint32_t flags;   /* G7_3D_RT_FLAG_* */
    uint64_t gpa;     /* Guest physical backing address (0 if SHARED_2D/GPU-only) */
    uint32_t w;       /* 1..G7_3D_MAX_WIDTH */
    uint32_t h;       /* 1..G7_3D_MAX_HEIGHT */
    uint32_t pitch;   /* Linear row stride bytes (color) or 0 (tiled depth) */
    uint32_t fmt;     /* G7_3D_RT_FMT_* */
} G7_3D_RT_DESC;

typedef struct G7_3D_CMD_BIND_RT {
    G7_3D_OP_HDR  hdr;   /* hdr.flags = 0 */
    G7_3D_RT_DESC color; /* Color render target */
    G7_3D_RT_DESC depth; /* Optional depth/stencil target (surf_id == 0 if none) */
} G7_3D_CMD_BIND_RT;

/* Op 3: G7_3D_OP_UPLOAD_BUF */
typedef struct G7_3D_CMD_UPLOAD_BUF {
    G7_3D_OP_HDR hdr;        /* hdr.flags = G7_3D_BUF_FLAG_* */
    uint32_t     buf_id;     /* Non-zero buffer handle */
    uint32_t     kind;       /* G7_3D_BUF_KIND_VB or G7_3D_BUF_KIND_IB */
    uint64_t     gpa;        /* Guest physical address of source bytes */
    uint32_t     size_bytes; /* 1..G7_3D_MAX_BUF_BYTES */
    uint32_t     stride;     /* Vertex stride (VB) or 2/4 (IB) */
    uint32_t     flags;      /* G7_3D_BUF_FLAG_* */
    uint32_t     reserved;   /* Must be 0 */
} G7_3D_CMD_UPLOAD_BUF;

/* Op 4: G7_3D_OP_UPLOAD_TEX */
typedef struct G7_3D_CMD_UPLOAD_TEX {
    G7_3D_OP_HDR hdr;            /* hdr.flags = 0 */
    uint32_t     tex_id;         /* Non-zero texture handle */
    uint32_t     kind;           /* G7_3D_TEX_KIND_2D / CUBE / VOL */
    uint32_t     fmt;            /* G7_3D_TEX_FMT_* */
    uint32_t     w;              /* Level-0 width (1..2048) */
    uint32_t     h;              /* Level-0 height (1..2048) */
    uint32_t     depth_or_faces; /* 1 for 2D, 6 for CUBE, 1..256 for VOL */
    uint32_t     mip_levels;     /* 1..12 */
    uint32_t     flags;          /* G7_3D_TEX_FLAG_* */
    uint64_t     gpa;            /* Guest physical address of tightly packed mips */
    uint32_t     total_bytes;    /* Total byte size across all faces/mips */
    uint32_t     reserved;       /* Must be 0 */
} G7_3D_CMD_UPLOAD_TEX;

/* Op 5: G7_3D_OP_SET_SHADER */
typedef struct G7_3D_CMD_SET_SHADER {
    G7_3D_OP_HDR hdr;                 /* hdr.flags = 0 */
    uint8_t      vs_sha256[32];       /* Attested/pinned VS program SHA-256 */
    uint8_t      ps_sha256[32];       /* Attested/pinned PS program SHA-256 */
    uint64_t     vs_bc_gpa;           /* Optional guest VS bytecode GPA (0 if pinned) */
    uint32_t     vs_bc_bytes;         /* VS bytecode byte length */
    uint32_t     ps_bc_bytes;         /* PS bytecode byte length */
    uint64_t     ps_bc_gpa;           /* Optional guest PS bytecode GPA (0 if pinned) */
    uint64_t     vs_const_gpa;        /* Guest GPA of VS float4[vs_const_vec4_count] */
    uint64_t     ps_const_gpa;        /* Guest GPA of PS float4[ps_const_vec4_count] */
    uint32_t     vs_const_vec4_count; /* 0..G7_3D_MAX_CONST_VEC4 */
    uint32_t     ps_const_vec4_count; /* 0..G7_3D_MAX_CONST_VEC4 */
    uint32_t     flags;               /* G7_3D_SHADER_FLAG_* */
    uint32_t     reserved;            /* Must be 0 */
} G7_3D_CMD_SET_SHADER;

/* Op 6: G7_3D_OP_SET_STATE */
typedef struct G7_3D_SAMPLER_STATE {
    uint32_t tex_id;      /* 0 = unbound; non-zero texture handle */
    uint8_t  addr_u;      /* G7_3D_ADDR_* */
    uint8_t  addr_v;      /* G7_3D_ADDR_* */
    uint8_t  addr_w;      /* G7_3D_ADDR_* */
    uint8_t  min_filter;  /* G7_3D_FILTER_* */
    uint8_t  mag_filter;  /* G7_3D_FILTER_* */
    uint8_t  mip_filter;  /* G7_3D_MIP_* */
    uint8_t  max_aniso;   /* 1, 2, 4, 8, or 16 */
    uint8_t  srgb;        /* 0 or 1 */
    uint32_t border_argb; /* Border color ARGB8888 */
} G7_3D_SAMPLER_STATE;

typedef struct G7_3D_CMD_SET_STATE {
    G7_3D_OP_HDR        hdr;               /* hdr.flags = 0 */
    uint32_t            vp_x_bits;         /* IEEE-754 f32 viewport X */
    uint32_t            vp_y_bits;         /* IEEE-754 f32 viewport Y */
    uint32_t            vp_w_bits;         /* IEEE-754 f32 viewport W (> 0) */
    uint32_t            vp_h_bits;         /* IEEE-754 f32 viewport H (> 0) */
    uint32_t            vp_minz_bits;      /* IEEE-754 f32 MinZ in [0, 1] */
    uint32_t            vp_maxz_bits;      /* IEEE-754 f32 MaxZ in [MinZ, 1] */
    uint32_t            scissor_x;         /* Scissor rect origin X */
    uint32_t            scissor_y;         /* Scissor rect origin Y */
    uint32_t            scissor_w;         /* Scissor rect width */
    uint32_t            scissor_h;         /* Scissor rect height */
    uint8_t             scissor_enable;    /* 0 or 1 */
    uint8_t             depth_enable;      /* 0 or 1 */
    uint8_t             depth_write;       /* 0 or 1 */
    uint8_t             depth_func;        /* G7_3D_CMP_* (0..7) */
    uint8_t             stencil_enable;    /* 0 or 1 */
    uint8_t             stencil_func;      /* G7_3D_CMP_* (0..7) */
    uint8_t             stencil_fail_op;   /* G7_3D_STENCIL_* (0..7) */
    uint8_t             stencil_zfail_op;  /* G7_3D_STENCIL_* (0..7) */
    uint8_t             stencil_pass_op;   /* G7_3D_STENCIL_* (0..7) */
    uint8_t             stencil_ref;       /* 0..255 */
    uint8_t             stencil_read_mask; /* 0..255 */
    uint8_t             stencil_write_mask;/* 0..255 */
    uint8_t             blend_enable;      /* 0 or 1 */
    uint8_t             blend_src;         /* G7_3D_BLEND_* */
    uint8_t             blend_dst;         /* G7_3D_BLEND_* */
    uint8_t             blend_op;          /* G7_3D_BLENDOP_* */
    uint8_t             blend_src_alpha;   /* G7_3D_BLEND_* */
    uint8_t             blend_dst_alpha;   /* G7_3D_BLEND_* */
    uint8_t             blend_op_alpha;    /* G7_3D_BLENDOP_* */
    uint8_t             color_write_mask;  /* Bitmask [0..0xF]: R=1,G=2,B=4,A=8 */
    uint8_t             cull_mode;         /* G7_3D_CULL_* (0..2) */
    uint8_t             front_face_ccw;    /* 0 = CW, 1 = CCW */
    uint8_t             alpha_test_enable; /* 0 or 1 */
    uint8_t             alpha_test_func;   /* G7_3D_CMP_* (0..7) */
    uint32_t            alpha_test_ref;    /* 0..255 */
    uint32_t            blend_factor_argb; /* Constant blend factor ARGB8888 */
    G7_3D_SAMPLER_STATE samplers[G7_3D_MAX_SAMPLERS]; /* 8 sampler/texture bindings */
} G7_3D_CMD_SET_STATE;

/* Op 7: G7_3D_OP_DRAW */
typedef struct G7_3D_CMD_DRAW {
    G7_3D_OP_HDR hdr;              /* hdr.flags = 0 */
    uint32_t     prim_type;        /* G7_3D_PRIM_TRILIST / TRISTRIP / TRIFAN */
    uint32_t     indexed;          /* 0 = non-indexed, 1 = indexed */
    uint32_t     vb_id;            /* Non-zero vertex buffer handle */
    uint32_t     ib_id;            /* Non-zero index buffer handle when indexed!=0 */
    uint32_t     ib_fmt_u32;       /* 0 = U16 indices, 1 = U32 indices */
    uint32_t     vertex_stride;    /* Vertex stride in bytes (4..256, 4-B aligned) */
    uint32_t     vertex_decl_mask; /* G7_3D_VDECL_* bitmask */
    int32_t      base_vertex;      /* Signed base vertex index */
    uint32_t     start_index;      /* First vertex (non-indexed) or first index */
    uint32_t     prim_count;       /* Primitive count (>= 1) */
    uint32_t     num_vertices;     /* Referenced vertex range (1..65536) */
    uint32_t     reserved;         /* Must be 0 */
} G7_3D_CMD_DRAW;

/* Op 8: G7_3D_OP_SYNC_READ */
typedef struct G7_3D_CMD_SYNC_READ {
    G7_3D_OP_HDR hdr;      /* hdr.flags = 0 */
    uint32_t     surf_id;  /* Non-zero resident surface handle */
    uint32_t     pitch;    /* Destination row stride in bytes */
    uint64_t     dst_gpa;  /* Guest destination physical address */
    uint32_t     w;        /* Readback width (1..2048) */
    uint32_t     h;        /* Readback height (1..2048) */
    uint32_t     fmt;      /* G7_3D_RT_FMT_BGRA8 / XRGB8 / RGBA8 */
    uint32_t     reserved; /* Must be 0 */
} G7_3D_CMD_SYNC_READ;

/* Op 9: G7_3D_OP_DISCARD_RES */
typedef struct G7_3D_CMD_DISCARD_RES {
    G7_3D_OP_HDR hdr;      /* hdr.flags = 0 */
    uint32_t     res_kind; /* G7_3D_RES_KIND_RT / BUF / TEX / DEPTH */
    uint32_t     res_id;   /* Non-zero resource handle */
} G7_3D_CMD_DISCARD_RES;

/* Locked binary layout assertions */
G7_3D_STATIC_ASSERT(sizeof(G7_3D_CMD_HEADER)      == 32u,  "G7_3D_CMD_HEADER must be 32 bytes");
G7_3D_STATIC_ASSERT(sizeof(G7_3D_OP_HDR)          == 8u,   "G7_3D_OP_HDR must be 8 bytes");
G7_3D_STATIC_ASSERT(sizeof(G7_3D_CMD_CLEAR)       == 40u,  "G7_3D_CMD_CLEAR must be 40 bytes");
G7_3D_STATIC_ASSERT(sizeof(G7_3D_RT_DESC)         == 32u,  "G7_3D_RT_DESC must be 32 bytes");
G7_3D_STATIC_ASSERT(sizeof(G7_3D_CMD_BIND_RT)     == 72u,  "G7_3D_CMD_BIND_RT must be 72 bytes");
G7_3D_STATIC_ASSERT(sizeof(G7_3D_CMD_UPLOAD_BUF)  == 40u,  "G7_3D_CMD_UPLOAD_BUF must be 40 bytes");
G7_3D_STATIC_ASSERT(sizeof(G7_3D_CMD_UPLOAD_TEX)  == 56u,  "G7_3D_CMD_UPLOAD_TEX must be 56 bytes");
G7_3D_STATIC_ASSERT(sizeof(G7_3D_CMD_SET_SHADER)  == 128u, "G7_3D_CMD_SET_SHADER must be 128 bytes");
G7_3D_STATIC_ASSERT(sizeof(G7_3D_SAMPLER_STATE)   == 16u,  "G7_3D_SAMPLER_STATE must be 16 bytes");
G7_3D_STATIC_ASSERT(sizeof(G7_3D_CMD_SET_STATE)   == 208u, "G7_3D_CMD_SET_STATE must be 208 bytes");
G7_3D_STATIC_ASSERT(sizeof(G7_3D_CMD_DRAW)        == 56u,  "G7_3D_CMD_DRAW must be 56 bytes");
G7_3D_STATIC_ASSERT(sizeof(G7_3D_CMD_SYNC_READ)   == 40u,  "G7_3D_CMD_SYNC_READ must be 40 bytes");
G7_3D_STATIC_ASSERT(sizeof(G7_3D_CMD_DISCARD_RES) == 16u,  "G7_3D_CMD_DISCARD_RES must be 16 bytes");

/* ============================================================================
 * 5. Pure-Integer IEEE-754 Binary32 & ABI Validation Helpers (Header-Only)
 * ============================================================================ */

static inline void g7_3d_abi_copy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t i;
    for (i = 0u; i < n; ++i)
        d[i] = s[i];
}

static inline int g7_3d_f32_bits_finite(uint32_t bits)
{
    return (bits & 0x7F800000u) != 0x7F800000u;
}

static inline int32_t g7_3d_f32_bits_order_key(uint32_t bits)
{
    if ((bits & 0x80000000u) != 0u) {
        uint32_t mag = bits & 0x7FFFFFFFu;
        return (mag == 0u) ? 0 : -(int32_t)mag;
    }
    return (int32_t)bits;
}

static inline int g7_3d_f32_bits_le(uint32_t a, uint32_t b)
{
    if (!g7_3d_f32_bits_finite(a) || !g7_3d_f32_bits_finite(b))
        return 0;
    return g7_3d_f32_bits_order_key(a) <= g7_3d_f32_bits_order_key(b);
}

static inline int g7_3d_f32_bits_lt(uint32_t a, uint32_t b)
{
    if (!g7_3d_f32_bits_finite(a) || !g7_3d_f32_bits_finite(b))
        return 0;
    return g7_3d_f32_bits_order_key(a) < g7_3d_f32_bits_order_key(b);
}

/* Pure-integer floor(val) for non-negative finite IEEE-754 binary32 in [0, 65536]. */
static inline int g7_3d_f32_bits_to_u32_clamped(uint32_t bits, uint32_t *out)
{
    uint32_t exp_raw;
    int32_t exp;
    uint32_t mant;

    if (out == NULL || !g7_3d_f32_bits_finite(bits))
        return 0;
    if ((bits & 0x7FFFFFFFu) == 0u) {
        *out = 0u;
        return 1;
    }
    if ((bits & 0x80000000u) != 0u)
        return 0;
    exp_raw = (bits >> 23) & 0xFFu;
    exp = (int32_t)exp_raw - 127;
    if (exp < 0) {
        *out = 0u;
        return 1;
    }
    if (exp >= 16)
        return 0;
    mant = (bits & 0x007FFFFFu) | 0x00800000u;
    *out = mant >> (uint32_t)(23 - exp);
    return 1;
}

static inline int g7_3d_gpa_range_valid(uint64_t gpa, uint64_t bytes)
{
    if (bytes == 0u)
        return 1;
    if (gpa == 0u)
        return 0;
    if (gpa > UINT64_MAX - bytes)
        return 0;
    return 1;
}

static inline int g7_3d_rt_fmt_is_color(uint32_t fmt)
{
    return fmt == G7_3D_RT_FMT_BGRA8 ||
           fmt == G7_3D_RT_FMT_XRGB8 ||
           fmt == G7_3D_RT_FMT_RGBA8;
}

static inline int g7_3d_rt_fmt_is_depth(uint32_t fmt)
{
    return fmt == G7_3D_RT_FMT_D32F ||
           fmt == G7_3D_RT_FMT_D24S8 ||
           fmt == G7_3D_RT_FMT_D32F_S8;
}

static inline int g7_3d_rt_fmt_has_stencil(uint32_t fmt)
{
    return fmt == G7_3D_RT_FMT_D24S8 || fmt == G7_3D_RT_FMT_D32F_S8;
}

static inline int g7_3d_tex_fmt_is_bc(uint32_t fmt)
{
    return fmt == G7_3D_TEX_FMT_DXT1 ||
           fmt == G7_3D_TEX_FMT_DXT3 ||
           fmt == G7_3D_TEX_FMT_DXT5;
}

static inline uint32_t g7_3d_max_mips(uint32_t w, uint32_t h, uint32_t d)
{
    uint32_t m = w;
    uint32_t levels = 1u;
    if (h > m) m = h;
    if (d > m) m = d;
    while (m > 1u) {
        m >>= 1;
        levels++;
    }
    return levels;
}

/* Compute tightly packed byte size across all mip levels and faces/depth slices. */
static inline int g7_3d_tex_mip_bytes(uint32_t kind, uint32_t fmt,
                                      uint32_t w, uint32_t h,
                                      uint32_t depth_or_faces,
                                      uint32_t mip_levels,
                                      uint64_t *out_bytes)
{
    uint32_t mw = w;
    uint32_t mh = h;
    uint32_t md = (kind == G7_3D_TEX_KIND_VOL) ? depth_or_faces : 1u;
    uint32_t faces = (kind == G7_3D_TEX_KIND_CUBE) ? 6u : 1u;
    uint64_t total = 0u;
    uint32_t lvl;

    if (out_bytes == NULL || w == 0u || h == 0u || depth_or_faces == 0u || mip_levels == 0u)
        return 0;

    for (lvl = 0u; lvl < mip_levels; ++lvl) {
        uint64_t slice_bytes;
        uint64_t lvl_bytes;

        switch (fmt) {
        case G7_3D_TEX_FMT_BGRA8:
        case G7_3D_TEX_FMT_XRGB8:
            slice_bytes = (uint64_t)mw * (uint64_t)mh * 4u;
            break;
        case G7_3D_TEX_FMT_L8:
        case G7_3D_TEX_FMT_A8:
            slice_bytes = (uint64_t)mw * (uint64_t)mh;
            break;
        case G7_3D_TEX_FMT_DXT1: {
            uint64_t bx = ((uint64_t)mw + 3u) / 4u;
            uint64_t by = ((uint64_t)mh + 3u) / 4u;
            slice_bytes = bx * by * 8u;
            break;
        }
        case G7_3D_TEX_FMT_DXT3:
        case G7_3D_TEX_FMT_DXT5: {
            uint64_t bx = ((uint64_t)mw + 3u) / 4u;
            uint64_t by = ((uint64_t)mh + 3u) / 4u;
            slice_bytes = bx * by * 16u;
            break;
        }
        default:
            return 0;
        }

        lvl_bytes = slice_bytes * (uint64_t)md;
        if (total > UINT64_MAX - lvl_bytes)
            return 0;
        total += lvl_bytes;

        if (mw > 1u) mw >>= 1;
        if (mh > 1u) mh >>= 1;
        if (md > 1u) md >>= 1;
    }

    if (faces > 1u) {
        if (total > UINT64_MAX / (uint64_t)faces)
            return 0;
        total *= (uint64_t)faces;
    }

    *out_bytes = total;
    return 1;
}

static inline int g7_3d_prim_vertex_count(uint32_t prim_type, uint32_t prim_count,
                                          uint32_t *out_count)
{
    uint64_t n;

    if (out_count == NULL || prim_count == 0u)
        return 0;
    switch (prim_type) {
    case G7_3D_PRIM_TRILIST:
        n = (uint64_t)prim_count * 3u;
        break;
    case G7_3D_PRIM_TRISTRIP:
    case G7_3D_PRIM_TRIFAN:
        n = (uint64_t)prim_count + 2u;
        break;
    default:
        return 0;
    }
    if (n == 0u || n > G7_3D_MAX_VERTICES_PER_DRAW)
        return 0;
    *out_count = (uint32_t)n;
    return 1;
}

static inline uint32_t g7_3d_expected_op_size(uint16_t opcode)
{
    switch (opcode) {
    case G7_3D_OP_CLEAR:       return (uint32_t)sizeof(G7_3D_CMD_CLEAR);
    case G7_3D_OP_BIND_RT:     return (uint32_t)sizeof(G7_3D_CMD_BIND_RT);
    case G7_3D_OP_UPLOAD_BUF:  return (uint32_t)sizeof(G7_3D_CMD_UPLOAD_BUF);
    case G7_3D_OP_UPLOAD_TEX:  return (uint32_t)sizeof(G7_3D_CMD_UPLOAD_TEX);
    case G7_3D_OP_SET_SHADER:  return (uint32_t)sizeof(G7_3D_CMD_SET_SHADER);
    case G7_3D_OP_SET_STATE:   return (uint32_t)sizeof(G7_3D_CMD_SET_STATE);
    case G7_3D_OP_DRAW:        return (uint32_t)sizeof(G7_3D_CMD_DRAW);
    case G7_3D_OP_SYNC_READ:   return (uint32_t)sizeof(G7_3D_CMD_SYNC_READ);
    case G7_3D_OP_DISCARD_RES: return (uint32_t)sizeof(G7_3D_CMD_DISCARD_RES);
    default:                   return 0u;
    }
}

static inline uint32_t g7_3d_validate_header(const G7_3D_CMD_HEADER *hdr, uint32_t buf_bytes)
{
    if (hdr == NULL)
        return G7_3D_ERR_ARGUMENT;
    if (buf_bytes < (uint32_t)sizeof(G7_3D_CMD_HEADER) || buf_bytes > G7_3D_RING_MAX_BYTES)
        return G7_3D_ERR_BOUNDS;
    if (hdr->magic != G7_RENDER_3D_MAGIC || hdr->version != G7_RENDER_3D_VERSION)
        return G7_3D_ERR_HEADER;
    if ((hdr->flags & ~G7_3D_BATCH_FLAGS_VALID) != 0u)
        return G7_3D_ERR_HEADER;
    if (hdr->op_count > G7_3D_MAX_OPS_PER_BATCH)
        return G7_3D_ERR_OVERFLOW;
    if (hdr->total_bytes < (uint32_t)sizeof(G7_3D_CMD_HEADER) ||
        hdr->total_bytes > buf_bytes ||
        (hdr->total_bytes & 7u) != 0u)
        return G7_3D_ERR_BOUNDS;
    if (hdr->reserved[0] != 0u || hdr->reserved[1] != 0u)
        return G7_3D_ERR_HEADER;
    return G7_3D_OK;
}

static inline uint32_t g7_3d_validate_clear(const G7_3D_CMD_CLEAR *cmd)
{
    if (cmd == NULL)
        return G7_3D_ERR_ARGUMENT;
    if ((cmd->hdr.flags & ~G7_3D_CLEAR_FLAGS_VALID) != 0u)
        return G7_3D_ERR_STATE_INVALID;
    if ((cmd->hdr.flags & (G7_3D_CLEAR_COLOR | G7_3D_CLEAR_DEPTH | G7_3D_CLEAR_STENCIL)) == 0u)
        return G7_3D_ERR_STATE_INVALID;
    if (cmd->pad[0] != 0u || cmd->pad[1] != 0u || cmd->pad[2] != 0u || cmd->reserved != 0u)
        return G7_3D_ERR_STATE_INVALID;
    if ((cmd->hdr.flags & G7_3D_CLEAR_DEPTH) != 0u) {
        if (!g7_3d_f32_bits_le(G7_3D_F32_ZERO, cmd->depth_f32_bits) ||
            !g7_3d_f32_bits_le(cmd->depth_f32_bits, G7_3D_F32_ONE))
            return G7_3D_ERR_FLOAT;
    }
    if ((cmd->hdr.flags & G7_3D_CLEAR_USE_RECT) != 0u) {
        if (cmd->rect_w == 0u || cmd->rect_h == 0u ||
            cmd->rect_x > G7_3D_MAX_WIDTH || cmd->rect_y > G7_3D_MAX_HEIGHT ||
            cmd->rect_w > G7_3D_MAX_WIDTH - cmd->rect_x ||
            cmd->rect_h > G7_3D_MAX_HEIGHT - cmd->rect_y)
            return G7_3D_ERR_DIMENSIONS;
    }
    return G7_3D_OK;
}

static inline uint32_t g7_3d_validate_bind_rt(const G7_3D_CMD_BIND_RT *cmd)
{
    if (cmd == NULL)
        return G7_3D_ERR_ARGUMENT;
    if (cmd->hdr.flags != 0u)
        return G7_3D_ERR_STATE_INVALID;
    if (cmd->color.surf_id == 0u && cmd->depth.surf_id == 0u)
        return G7_3D_ERR_DIMENSIONS;

    if (cmd->color.surf_id != 0u) {
        uint64_t total;
        if ((cmd->color.flags & ~G7_3D_RT_FLAGS_VALID) != 0u)
            return G7_3D_ERR_STATE_INVALID;
        if (!g7_3d_rt_fmt_is_color(cmd->color.fmt))
            return G7_3D_ERR_FORMAT;
        if (cmd->color.w == 0u || cmd->color.w > G7_3D_MAX_WIDTH ||
            cmd->color.h == 0u || cmd->color.h > G7_3D_MAX_HEIGHT)
            return G7_3D_ERR_DIMENSIONS;
        if (cmd->color.pitch < cmd->color.w * 4u ||
            cmd->color.pitch > G7_3D_MAX_PITCH ||
            (cmd->color.pitch & 3u) != 0u)
            return G7_3D_ERR_PITCH;
        total = (uint64_t)cmd->color.pitch * (uint64_t)cmd->color.h;
        if (total == 0u || total > G7_3D_MAX_RT_BYTES)
            return G7_3D_ERR_OVERFLOW;
        if (cmd->color.gpa != 0u && !g7_3d_gpa_range_valid(cmd->color.gpa, total))
            return G7_3D_ERR_BOUNDS;
        if ((cmd->color.flags & G7_3D_RT_FLAG_CPU_DIRTY) != 0u &&
            (cmd->color.flags & G7_3D_RT_FLAG_SHARED_2D) == 0u &&
            cmd->color.gpa == 0u)
            return G7_3D_ERR_BOUNDS;
    } else {
        if (cmd->color.w != 0u || cmd->color.h != 0u || cmd->color.pitch != 0u ||
            cmd->color.fmt != G7_3D_RT_FMT_NONE || cmd->color.gpa != 0u || cmd->color.flags != 0u)
            return G7_3D_ERR_STATE_INVALID;
    }

    if (cmd->depth.surf_id != 0u) {
        if ((cmd->depth.flags & ~G7_3D_RT_FLAGS_VALID) != 0u)
            return G7_3D_ERR_STATE_INVALID;
        if (!g7_3d_rt_fmt_is_depth(cmd->depth.fmt))
            return G7_3D_ERR_FORMAT;
        if (cmd->depth.w == 0u || cmd->depth.w > G7_3D_MAX_WIDTH ||
            cmd->depth.h == 0u || cmd->depth.h > G7_3D_MAX_HEIGHT)
            return G7_3D_ERR_DIMENSIONS;
        if (cmd->color.surf_id != 0u &&
            (cmd->depth.w < cmd->color.w || cmd->depth.h < cmd->color.h))
            return G7_3D_ERR_DIMENSIONS;
        if (cmd->depth.pitch != 0u &&
            (cmd->depth.pitch < cmd->depth.w * 4u ||
             cmd->depth.pitch > G7_3D_MAX_PITCH ||
             (cmd->depth.pitch & 3u) != 0u))
            return G7_3D_ERR_PITCH;
        if (cmd->depth.gpa != 0u) {
            uint64_t bytes = (uint64_t)cmd->depth.w * (uint64_t)cmd->depth.h * 4u;
            if (!g7_3d_gpa_range_valid(cmd->depth.gpa, bytes))
                return G7_3D_ERR_BOUNDS;
        }
    } else {
        if (cmd->depth.w != 0u || cmd->depth.h != 0u || cmd->depth.pitch != 0u ||
            cmd->depth.fmt != G7_3D_RT_FMT_NONE || cmd->depth.gpa != 0u || cmd->depth.flags != 0u)
            return G7_3D_ERR_STATE_INVALID;
    }

    return G7_3D_OK;
}

static inline uint32_t g7_3d_validate_upload_buf(const G7_3D_CMD_UPLOAD_BUF *cmd)
{
    if (cmd == NULL)
        return G7_3D_ERR_ARGUMENT;
    if ((cmd->hdr.flags & ~G7_3D_BUF_FLAGS_VALID) != 0u ||
        (cmd->flags & ~G7_3D_BUF_FLAGS_VALID) != 0u ||
        cmd->reserved != 0u)
        return G7_3D_ERR_STATE_INVALID;
    if (cmd->buf_id == 0u)
        return G7_3D_ERR_RESOURCE_UNKNOWN;
    if (cmd->size_bytes == 0u || cmd->size_bytes > G7_3D_MAX_BUF_BYTES)
        return G7_3D_ERR_BOUNDS;
    if (!g7_3d_gpa_range_valid(cmd->gpa, (uint64_t)cmd->size_bytes))
        return G7_3D_ERR_BOUNDS;

    if (cmd->kind == G7_3D_BUF_KIND_VB) {
        if (cmd->stride < 4u || cmd->stride > G7_3D_MAX_VERTEX_STRIDE ||
            (cmd->stride & 3u) != 0u || cmd->size_bytes < cmd->stride)
            return G7_3D_ERR_ALIGNMENT;
    } else if (cmd->kind == G7_3D_BUF_KIND_IB) {
        if ((cmd->stride != 2u && cmd->stride != 4u) ||
            (cmd->size_bytes % cmd->stride) != 0u)
            return G7_3D_ERR_ALIGNMENT;
    } else {
        return G7_3D_ERR_FORMAT;
    }
    return G7_3D_OK;
}

static inline uint32_t g7_3d_validate_upload_tex(const G7_3D_CMD_UPLOAD_TEX *cmd)
{
    uint64_t min_bytes = 0u;
    uint32_t max_mips;

    if (cmd == NULL)
        return G7_3D_ERR_ARGUMENT;
    if (cmd->hdr.flags != 0u || (cmd->flags & ~G7_3D_TEX_FLAGS_VALID) != 0u ||
        cmd->reserved != 0u)
        return G7_3D_ERR_STATE_INVALID;
    if (cmd->tex_id == 0u)
        return G7_3D_ERR_RESOURCE_UNKNOWN;
    if (cmd->w == 0u || cmd->w > G7_3D_MAX_WIDTH ||
        cmd->h == 0u || cmd->h > G7_3D_MAX_HEIGHT)
        return G7_3D_ERR_DIMENSIONS;
    if (cmd->fmt < G7_3D_TEX_FMT_BGRA8 || cmd->fmt > G7_3D_TEX_FMT_DXT5)
        return G7_3D_ERR_FORMAT;
    if (g7_3d_tex_fmt_is_bc(cmd->fmt) && (cmd->flags & G7_3D_TEX_FLAG_LINEAR) != 0u)
        return G7_3D_ERR_FORMAT;

    if (cmd->kind == G7_3D_TEX_KIND_2D) {
        if (cmd->depth_or_faces != 1u)
            return G7_3D_ERR_DIMENSIONS;
        max_mips = g7_3d_max_mips(cmd->w, cmd->h, 1u);
    } else if (cmd->kind == G7_3D_TEX_KIND_CUBE) {
        if (cmd->depth_or_faces != 6u || cmd->w != cmd->h)
            return G7_3D_ERR_DIMENSIONS;
        max_mips = g7_3d_max_mips(cmd->w, cmd->h, 1u);
    } else if (cmd->kind == G7_3D_TEX_KIND_VOL) {
        if (cmd->depth_or_faces == 0u || cmd->depth_or_faces > G7_3D_MAX_VOL_DEPTH)
            return G7_3D_ERR_DIMENSIONS;
        max_mips = g7_3d_max_mips(cmd->w, cmd->h, cmd->depth_or_faces);
    } else {
        return G7_3D_ERR_FORMAT;
    }

    if (cmd->mip_levels == 0u || cmd->mip_levels > G7_3D_MAX_MIP_LEVELS ||
        cmd->mip_levels > max_mips)
        return G7_3D_ERR_DIMENSIONS;

    if (!g7_3d_tex_mip_bytes(cmd->kind, cmd->fmt, cmd->w, cmd->h,
                             cmd->depth_or_faces, cmd->mip_levels, &min_bytes))
        return G7_3D_ERR_OVERFLOW;

    if (cmd->total_bytes == 0u || (uint64_t)cmd->total_bytes < min_bytes ||
        cmd->total_bytes > G7_3D_MAX_TEX_BYTES)
        return G7_3D_ERR_BOUNDS;

    if ((cmd->flags & G7_3D_TEX_FLAG_SHARED_2D) == 0u) {
        if (!g7_3d_gpa_range_valid(cmd->gpa, (uint64_t)cmd->total_bytes))
            return G7_3D_ERR_BOUNDS;
    } else if (cmd->kind != G7_3D_TEX_KIND_2D || cmd->mip_levels != 1u ||
               (cmd->fmt != G7_3D_TEX_FMT_BGRA8 && cmd->fmt != G7_3D_TEX_FMT_XRGB8)) {
        return G7_3D_ERR_FORMAT;
    }
    return G7_3D_OK;
}

static inline uint32_t g7_3d_validate_set_shader(const G7_3D_CMD_SET_SHADER *cmd)
{
    uint32_t i;
    uint8_t vs_or = 0u;
    uint8_t ps_or = 0u;

    if (cmd == NULL)
        return G7_3D_ERR_ARGUMENT;
    if (cmd->hdr.flags != 0u || (cmd->flags & ~G7_3D_SHADER_FLAGS_VALID) != 0u ||
        cmd->reserved != 0u)
        return G7_3D_ERR_STATE_INVALID;
    for (i = 0u; i < 32u; ++i) {
        vs_or |= cmd->vs_sha256[i];
        ps_or |= cmd->ps_sha256[i];
    }
    if (vs_or == 0u || ps_or == 0u)
        return G7_3D_ERR_UNPINNED_SHADER;

    if (cmd->vs_bc_bytes > G7_3D_MAX_SHADER_BC_BYTES ||
        cmd->ps_bc_bytes > G7_3D_MAX_SHADER_BC_BYTES)
        return G7_3D_ERR_BOUNDS;
    if (cmd->vs_bc_bytes != 0u && !g7_3d_gpa_range_valid(cmd->vs_bc_gpa, cmd->vs_bc_bytes))
        return G7_3D_ERR_BOUNDS;
    if (cmd->ps_bc_bytes != 0u && !g7_3d_gpa_range_valid(cmd->ps_bc_gpa, cmd->ps_bc_bytes))
        return G7_3D_ERR_BOUNDS;

    if (cmd->vs_const_vec4_count > G7_3D_MAX_CONST_VEC4 ||
        cmd->ps_const_vec4_count > G7_3D_MAX_CONST_VEC4)
        return G7_3D_ERR_OVERFLOW;
    if (cmd->vs_const_vec4_count != 0u &&
        !g7_3d_gpa_range_valid(cmd->vs_const_gpa, (uint64_t)cmd->vs_const_vec4_count * 16u))
        return G7_3D_ERR_BOUNDS;
    if (cmd->ps_const_vec4_count != 0u &&
        !g7_3d_gpa_range_valid(cmd->ps_const_gpa, (uint64_t)cmd->ps_const_vec4_count * 16u))
        return G7_3D_ERR_BOUNDS;

    return G7_3D_OK;
}

static inline uint32_t g7_3d_validate_set_state(const G7_3D_CMD_SET_STATE *cmd)
{
    uint32_t vx = 0u, vy = 0u, vw = 0u, vh = 0u;
    uint32_t i;

    if (cmd == NULL)
        return G7_3D_ERR_ARGUMENT;
    if (cmd->hdr.flags != 0u)
        return G7_3D_ERR_STATE_INVALID;

    if (!g7_3d_f32_bits_finite(cmd->vp_x_bits) ||
        !g7_3d_f32_bits_finite(cmd->vp_y_bits) ||
        !g7_3d_f32_bits_finite(cmd->vp_w_bits) ||
        !g7_3d_f32_bits_finite(cmd->vp_h_bits) ||
        !g7_3d_f32_bits_finite(cmd->vp_minz_bits) ||
        !g7_3d_f32_bits_finite(cmd->vp_maxz_bits))
        return G7_3D_ERR_FLOAT;

    if (!g7_3d_f32_bits_lt(G7_3D_F32_ZERO, cmd->vp_w_bits) ||
        !g7_3d_f32_bits_lt(G7_3D_F32_ZERO, cmd->vp_h_bits))
        return G7_3D_ERR_DIMENSIONS;

    if (!g7_3d_f32_bits_to_u32_clamped(cmd->vp_x_bits, &vx) ||
        !g7_3d_f32_bits_to_u32_clamped(cmd->vp_y_bits, &vy) ||
        !g7_3d_f32_bits_to_u32_clamped(cmd->vp_w_bits, &vw) ||
        !g7_3d_f32_bits_to_u32_clamped(cmd->vp_h_bits, &vh) ||
        vx > G7_3D_MAX_WIDTH || vy > G7_3D_MAX_HEIGHT ||
        vw == 0u || vh == 0u ||
        vw > G7_3D_MAX_WIDTH - vx || vh > G7_3D_MAX_HEIGHT - vy)
        return G7_3D_ERR_DIMENSIONS;

    if (!g7_3d_f32_bits_le(G7_3D_F32_ZERO, cmd->vp_minz_bits) ||
        !g7_3d_f32_bits_le(cmd->vp_minz_bits, cmd->vp_maxz_bits) ||
        !g7_3d_f32_bits_le(cmd->vp_maxz_bits, G7_3D_F32_ONE))
        return G7_3D_ERR_FLOAT;

    if (cmd->scissor_enable > 1u)
        return G7_3D_ERR_STATE_INVALID;
    if (cmd->scissor_enable) {
        if (cmd->scissor_x > G7_3D_MAX_WIDTH || cmd->scissor_y > G7_3D_MAX_HEIGHT ||
            cmd->scissor_w > G7_3D_MAX_WIDTH - cmd->scissor_x ||
            cmd->scissor_h > G7_3D_MAX_HEIGHT - cmd->scissor_y)
            return G7_3D_ERR_DIMENSIONS;
    }

    if (cmd->depth_enable > 1u || cmd->depth_write > 1u ||
        cmd->depth_func > G7_3D_CMP_ALWAYS)
        return G7_3D_ERR_STATE_INVALID;
    if (cmd->stencil_enable > 1u || cmd->stencil_func > G7_3D_CMP_ALWAYS ||
        cmd->stencil_fail_op > G7_3D_STENCIL_DECRWRAP ||
        cmd->stencil_zfail_op > G7_3D_STENCIL_DECRWRAP ||
        cmd->stencil_pass_op > G7_3D_STENCIL_DECRWRAP)
        return G7_3D_ERR_STATE_INVALID;
    if (cmd->blend_enable > 1u ||
        cmd->blend_src > G7_3D_BLEND_MAX || cmd->blend_dst > G7_3D_BLEND_MAX ||
        cmd->blend_op > G7_3D_BLENDOP_MAX ||
        cmd->blend_src_alpha > G7_3D_BLEND_MAX ||
        cmd->blend_dst_alpha > G7_3D_BLEND_MAX ||
        cmd->blend_op_alpha > G7_3D_BLENDOP_MAX ||
        cmd->color_write_mask > 0x0Fu)
        return G7_3D_ERR_STATE_INVALID;
    if (cmd->cull_mode > G7_3D_CULL_BACK || cmd->front_face_ccw > 1u)
        return G7_3D_ERR_STATE_INVALID;
    if (cmd->alpha_test_enable > 1u || cmd->alpha_test_func > G7_3D_CMP_ALWAYS ||
        cmd->alpha_test_ref > 255u)
        return G7_3D_ERR_STATE_INVALID;

    for (i = 0u; i < G7_3D_MAX_SAMPLERS; ++i) {
        const G7_3D_SAMPLER_STATE *s = &cmd->samplers[i];
        if (s->addr_u > G7_3D_ADDR_MAX || s->addr_v > G7_3D_ADDR_MAX ||
            s->addr_w > G7_3D_ADDR_MAX ||
            s->min_filter > G7_3D_FILTER_MAX || s->mag_filter > G7_3D_FILTER_MAX ||
            s->mip_filter > G7_3D_MIP_MAX || s->srgb > 1u)
            return G7_3D_ERR_STATE_INVALID;
        if (s->tex_id != 0u) {
            uint8_t a = s->max_aniso;
            if (a != 0u && a != 1u && a != 2u && a != 4u && a != 8u && a != 16u)
                return G7_3D_ERR_STATE_INVALID;
        }
    }

    return G7_3D_OK;
}

static inline uint32_t g7_3d_validate_draw(const G7_3D_CMD_DRAW *cmd)
{
    uint32_t elem_count = 0u;

    if (cmd == NULL)
        return G7_3D_ERR_ARGUMENT;
    if (cmd->hdr.flags != 0u || cmd->reserved != 0u)
        return G7_3D_ERR_DRAW_INVALID;
    if (!g7_3d_prim_vertex_count(cmd->prim_type, cmd->prim_count, &elem_count))
        return G7_3D_ERR_DRAW_INVALID;
    if (cmd->indexed > 1u || cmd->ib_fmt_u32 > 1u)
        return G7_3D_ERR_DRAW_INVALID;
    if (cmd->vb_id == 0u)
        return G7_3D_ERR_RESOURCE_UNKNOWN;
    if (cmd->indexed) {
        if (cmd->ib_id == 0u)
            return G7_3D_ERR_RESOURCE_UNKNOWN;
        if (elem_count > G7_3D_MAX_INDICES_PER_DRAW)
            return G7_3D_ERR_OVERFLOW;
    } else {
        if (cmd->ib_id != 0u || cmd->ib_fmt_u32 != 0u)
            return G7_3D_ERR_DRAW_INVALID;
    }
    if (cmd->vertex_stride < 4u || cmd->vertex_stride > G7_3D_MAX_VERTEX_STRIDE ||
        (cmd->vertex_stride & 3u) != 0u)
        return G7_3D_ERR_ALIGNMENT;
    if (cmd->vertex_decl_mask == 0u ||
        (cmd->vertex_decl_mask & ~G7_3D_VDECL_VALID_MASK) != 0u ||
        (cmd->vertex_decl_mask & (G7_3D_VDECL_POS | G7_3D_VDECL_RHW)) == 0u)
        return G7_3D_ERR_DRAW_INVALID;
    if (cmd->num_vertices == 0u || cmd->num_vertices > G7_3D_MAX_VERTICES_PER_DRAW)
        return G7_3D_ERR_OVERFLOW;
    if (!cmd->indexed) {
        if (cmd->start_index > G7_3D_MAX_VERTICES_PER_DRAW ||
            elem_count > cmd->num_vertices)
            return G7_3D_ERR_BOUNDS;
    }
    return G7_3D_OK;
}

static inline uint32_t g7_3d_validate_sync_read(const G7_3D_CMD_SYNC_READ *cmd)
{
    uint64_t total;

    if (cmd == NULL)
        return G7_3D_ERR_ARGUMENT;
    if (cmd->hdr.flags != 0u || cmd->reserved != 0u)
        return G7_3D_ERR_STATE_INVALID;
    if (cmd->surf_id == 0u)
        return G7_3D_ERR_RESOURCE_UNKNOWN;
    if (!g7_3d_rt_fmt_is_color(cmd->fmt))
        return G7_3D_ERR_FORMAT;
    if (cmd->w == 0u || cmd->w > G7_3D_MAX_WIDTH ||
        cmd->h == 0u || cmd->h > G7_3D_MAX_HEIGHT)
        return G7_3D_ERR_DIMENSIONS;
    if (cmd->pitch < cmd->w * 4u || cmd->pitch > G7_3D_MAX_PITCH ||
        (cmd->pitch & 3u) != 0u)
        return G7_3D_ERR_PITCH;
    total = (uint64_t)cmd->pitch * (uint64_t)cmd->h;
    if (total == 0u || total > G7_3D_MAX_RT_BYTES)
        return G7_3D_ERR_OVERFLOW;
    if (!g7_3d_gpa_range_valid(cmd->dst_gpa, total))
        return G7_3D_ERR_BOUNDS;
    return G7_3D_OK;
}

static inline uint32_t g7_3d_validate_discard_res(const G7_3D_CMD_DISCARD_RES *cmd)
{
    if (cmd == NULL)
        return G7_3D_ERR_ARGUMENT;
    if (cmd->hdr.flags != 0u)
        return G7_3D_ERR_STATE_INVALID;
    if (cmd->res_id == 0u)
        return G7_3D_ERR_RESOURCE_UNKNOWN;
    if (cmd->res_kind < G7_3D_RES_KIND_RT || cmd->res_kind > G7_3D_RES_KIND_DEPTH)
        return G7_3D_ERR_FORMAT;
    return G7_3D_OK;
}

/* Complete atomic pre-validation of an entire guest command buffer. */
static inline uint32_t g7_3d_validate_batch(const void *buf, uint32_t buf_bytes,
                                            uint32_t *draw_count_out)
{
    const uint8_t *raw = (const uint8_t *)buf;
    G7_3D_CMD_HEADER hdr;
    uint32_t off;
    uint32_t op_idx;
    uint32_t draws = 0u;
    uint32_t err;

    if (draw_count_out != NULL)
        *draw_count_out = 0u;
    if (raw == NULL || buf_bytes < (uint32_t)sizeof(G7_3D_CMD_HEADER))
        return G7_3D_ERR_BOUNDS;

    g7_3d_abi_copy(&hdr, raw, sizeof(hdr));
    err = g7_3d_validate_header(&hdr, buf_bytes);
    if (err != G7_3D_OK)
        return err;

    off = (uint32_t)sizeof(G7_3D_CMD_HEADER);
    for (op_idx = 0u; op_idx < hdr.op_count; ++op_idx) {
        G7_3D_OP_HDR oh;
        uint32_t expect_sz;

        if (off > hdr.total_bytes || hdr.total_bytes - off < (uint32_t)sizeof(G7_3D_OP_HDR))
            return G7_3D_ERR_BOUNDS;
        g7_3d_abi_copy(&oh, raw + off, sizeof(oh));
        expect_sz = g7_3d_expected_op_size(oh.opcode);
        if (expect_sz == 0u)
            return G7_3D_ERR_OP_UNKNOWN;
        if ((uint32_t)oh.size_bytes != expect_sz || (expect_sz & 7u) != 0u)
            return G7_3D_ERR_OP_SIZE;
        if (hdr.total_bytes - off < expect_sz)
            return G7_3D_ERR_BOUNDS;

        switch (oh.opcode) {
        case G7_3D_OP_CLEAR: {
            G7_3D_CMD_CLEAR c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = g7_3d_validate_clear(&c);
            break;
        }
        case G7_3D_OP_BIND_RT: {
            G7_3D_CMD_BIND_RT c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = g7_3d_validate_bind_rt(&c);
            break;
        }
        case G7_3D_OP_UPLOAD_BUF: {
            G7_3D_CMD_UPLOAD_BUF c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = g7_3d_validate_upload_buf(&c);
            break;
        }
        case G7_3D_OP_UPLOAD_TEX: {
            G7_3D_CMD_UPLOAD_TEX c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = g7_3d_validate_upload_tex(&c);
            break;
        }
        case G7_3D_OP_SET_SHADER: {
            G7_3D_CMD_SET_SHADER c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = g7_3d_validate_set_shader(&c);
            break;
        }
        case G7_3D_OP_SET_STATE: {
            G7_3D_CMD_SET_STATE c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = g7_3d_validate_set_state(&c);
            break;
        }
        case G7_3D_OP_DRAW: {
            G7_3D_CMD_DRAW c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = g7_3d_validate_draw(&c);
            if (err == G7_3D_OK) {
                draws++;
                if (draws > G7_3D_MAX_DRAWS_PER_PASS)
                    err = G7_3D_ERR_OVERFLOW;
            }
            break;
        }
        case G7_3D_OP_SYNC_READ: {
            G7_3D_CMD_SYNC_READ c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = g7_3d_validate_sync_read(&c);
            break;
        }
        case G7_3D_OP_DISCARD_RES: {
            G7_3D_CMD_DISCARD_RES c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = g7_3d_validate_discard_res(&c);
            break;
        }
        default:
            err = G7_3D_ERR_OP_UNKNOWN;
            break;
        }

        if (err != G7_3D_OK)
            return err;
        off += expect_sz;
    }

    if (off != hdr.total_bytes)
        return G7_3D_ERR_BOUNDS;

    if (draw_count_out != NULL)
        *draw_count_out = draws;
    return G7_3D_OK;
}

#if defined(__cplusplus)
}
#endif

#endif /* G7_RENDER3D_ABI_H */
