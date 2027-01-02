/* SPDX-License-Identifier: MIT */
#ifndef G7_RENDER3D_H
#define G7_RENDER3D_H

/*
 * Glass7 v2 General-Purpose G15C (J516c / T6031 / M3 Max / AGX3B / HAL200)
 * 3D TA/FS Render Engine contract.
 *
 * Lifts firmware/agx/render beyond the legacy 128x128 opaque-only single-target
 * restriction and attaches directly to VM_present's shared 42/42 UAT user VM
 * and agxw_g17_job (eliminating VM switches and enabling zero-copy 2D<->3D
 * surface handoff with g7_2d_submit and g7_present_submit).
 *
 * STRICT FREESTANDING C11:
 *   - ZERO floating-point types/instructions anywhere in this header or its
 *     translation units (zero _fltused, zero __chkstk, zero stur qN).
 */

#include <stddef.h>
#include <stdint.h>

#include "agxw_agx3_boot.h"
#include "agxw_agx3_job.h"
#include "g7_3d_ail.h"
#include "g7_agx_socs.h"
#include "g7_present_submit.h"
#include "render3d_abi.h"

#if defined(__cplusplus)
extern "C" {
#endif

/* ============================================================================
 * 1. Shared VM_present 42/42 GPU Virtual Address Map & Arena Geometry
 *    Strictly disjoint from KMD Holes, g7_present, g7_2d, legacy g7_render,
 *    and AGX_ZERO_PAGE_ADDRESS (0x1_0000_0000), with >=16 KiB unmapped guard
 *    pages surrounding every span. Total = 8 UAT mapping records (497 <= 512).
 * ============================================================================ */

#define G7_3D_PAGE_SIZE         UINT64_C(0x4000)
#define G7_3D_COMPACT_BASE      UINT64_C(0x1000000000)

#define G7_3D_VDM_VA            UINT64_C(0x1000900000) /* 256 KiB (16 pgs), GPU-RW */
#define G7_3D_VDM_SIZE          UINT64_C(0x00040000)

#define G7_3D_DATA_VA           UINT64_C(0x4400000000) /*   1 MiB (64 pgs), GPU-RW */
#define G7_3D_DATA_SIZE         UINT64_C(0x00100000)

#define G7_3D_RES_POOL_VA       UINT64_C(0x4404000000) /*  64 MiB (4096 pgs), GPU-RW */
#define G7_3D_RES_POOL_SIZE     UINT64_C(0x04000000)
#define G7_3D_RES_POOL_PAGES    ((uint32_t)(G7_3D_RES_POOL_SIZE / G7_3D_PAGE_SIZE))

#define G7_3D_USC_HELPER_VA     UINT64_C(0x10000000000) /* 16 KiB shared w/ VM_present */
#define G7_3D_USC_HELPER_SIZE   UINT64_C(0x00004000)

#define G7_3D_USC_CODE_VA       UINT64_C(0x10000400000) /*  2 MiB (128 pgs), GPU-RO/UX */
#define G7_3D_USC_CODE_SIZE     UINT64_C(0x00200000)

#define G7_3D_IOTO_VA           UINT64_C(0x10000800000) /* 256 KiB (16 pgs), GPU-RO/UX */
#define G7_3D_IOTO_SIZE         UINT64_C(0x00040000)

/* Private allocator roles for ops->allocate (never exposed to guest or AGX). */
#define G7_3D_MEM_RES_POOL      UINT32_C(0x47373350) /* "G73P": 64 MiB cached 3D resource pool */
#define G7_3D_MEM_VDM           UINT32_C(0x47373356) /* "G73V": 256 KiB VDM arena */
#define G7_3D_MEM_DATA          UINT32_C(0x47373344) /* "G73D": 1 MiB descriptor/uniform arena */
#define G7_3D_MEM_USC           UINT32_C(0x47373355) /* "G73U": 2 MiB USC shader cache */
#define G7_3D_MEM_IOTO          UINT32_C(0x47373349) /* "G73I": 256 KiB IOTO cache */

/* Compact VDM arena internal offsets (inside 256 KiB G7_3D_VDM_VA). */
#define G7_3D_VDM_INIT_PPP_OFF      0x00000u
#define G7_3D_VDM_BIND_BASE_OFF     0x00040u
#define G7_3D_VDM_BIND_STRIDE       0x00100u /* 64 draws * 256 B = 16 KiB */
#define G7_3D_VDM_SELECTOR_BASE_OFF 0x04100u /* 64 draws * 8 B = 512 B */
#define G7_3D_VDM_SCISSOR_BASE_OFF  0x04400u /* 64 draws * 16 B = 1024 B */
#define G7_3D_VDM_DBIAS_BASE_OFF    0x04800u /* 64 draws * 12 B = 768 B */
#define G7_3D_VDM_OCLQRY_OFF        0x04C00u /* 1024 B OQ scratch */
#define G7_3D_VDM_STREAM_OFF        0x05000u
#define G7_3D_VDM_STREAM_CAP        (G7_3D_VDM_SIZE - G7_3D_VDM_STREAM_OFF)

/* Descriptor / uniform arena internal offsets (inside 1 MiB G7_3D_DATA_VA). */
#define G7_3D_DATA_CLEAR_COLOR_OFF   0x00000u /* 16 B float4 clear RGBA (BG_CLEAR) */
#define G7_3D_DATA_PBE_OFF           0x00040u /* 32 B Gen9 linear PBE descriptor (EOT_STORE) */
#define G7_3D_DATA_RT_TEX_OFF        0x00080u /* 32 B Gen9 linear RT Texture descriptor (BG_LOAD) */
#define G7_3D_DATA_RT_SMP_OFF        0x000A0u /*  8 B HAL200 point-clamp Sampler descriptor (BG_LOAD) */
#define G7_3D_DATA_BG_LOAD_PTRS_OFF  0x000B0u /* 16 B {tex_desc_va, smp_desc_va} for BG_LOAD IOTO */
#define G7_3D_DATA_PASS_UNIF_OFF     0x000C0u /* 64 B pass metadata (width, height, ...; ffp_vs RHW) */
#define G7_3D_DATA_VIT_OFF           0x00100u /* 256 B default VIT (64-B aligned) */
#define G7_3D_DATA_VIT_MAX_BYTES     256u
#define G7_3D_DATA_RODATA_OFF        0x00200u /* 512 B rodata */
#define G7_3D_DATA_RODATA_MAX_BYTES  512u
#define G7_3D_DATA_DRAWS_BASE_OFF    0x01000u /* 64 draws * 12 KiB = 768 KiB */
#define G7_3D_DRAW_DATA_STRIDE       0x03000u

/* Per-draw data slot offsets (relative to G7_3D_DATA_DRAWS_BASE_OFF + i * STRIDE). */
#define G7_3D_DRAW_UNIF_HDR_OFF     0x0000u  /* 64 B G7_3D_GPU_DRAW_UNIFORMS */
#define G7_3D_DRAW_RES_PAIR_OFF     0x0040u  /* 64 B resource-pair pointer header */
#define G7_3D_DRAW_TEX_TABLE_OFF    0x0100u  /* 8 * 32 B = 256 B Texture Gen9 table */
#define G7_3D_DRAW_SMP_TABLE_OFF    0x0200u  /* 8 * 32 B = 256 B Sampler HAL200 table (AGX3 32-B stride) */
#define G7_3D_DRAW_BORDER_OFF       0x0300u  /* 8 * 16 B = 128 B border color table */
#define G7_3D_DRAW_VIT_OFF          0x0380u  /* 256 B per-draw VIT (64-B aligned) */
#define G7_3D_DRAW_VS_CONST_OFF     0x0500u  /* 256 * 16 B = 4096 B VS constants */
#define G7_3D_DRAW_PS_CONST_OFF     0x1500u  /* 256 * 16 B = 4096 B PS constants */

/* IOTO arena layout (inside 256 KiB G7_3D_IOTO_VA). */
#define G7_3D_IOTO_SLOT_BYTES       0x0400u  /* 1024 B per IOTO slot (64-B aligned) */
#define G7_3D_IOTO_BG_CLEAR_OFF     0x0000u
#define G7_3D_IOTO_EOT_STORE_OFF    0x0400u
#define G7_3D_IOTO_BG_LOAD_OFF      0x0800u
#define G7_3D_IOTO_PARTIAL_EOT_OFF  0x0C00u
#define G7_3D_IOTO_PROG_BASE_OFF    0x1000u
#define G7_3D_IOTO_MAX_PROG_SLOTS   252u

/* ============================================================================
 * 2. Canonical G15C / AGX3B / HAL200 Hardware Constants
 * ============================================================================ */

#define G7_3D_RENDER_CMD_BYTES         320u
#define G7_3D_AGX3_CONTAINER_LEAD_SIZE UINT32_C(0x340)
#define G7_3D_AGX3_ENTRY_OFFSET        UINT32_C(0x3c0)
#define G7_3D_AGX3_STOP_WORD           UINT32_C(0x0000000e)

/* Default build-time shader bundle & runtime SM 2.0 compiler ON under G7_RENDER3D=1. */
#if defined(G7_RENDER3D) && (G7_RENDER3D != 0)
#ifndef G7_3D_HAS_SHADER_BUNDLE
#define G7_3D_HAS_SHADER_BUNDLE 1
#endif
#ifndef G7_3D_HAS_RUNTIME_SHADER
#define G7_3D_HAS_RUNTIME_SHADER 1
#endif
#endif

/* Sentinel for explicit "no IOTO LDIMM relocation" (byte offset +0 is valid!). */
#define G7_3D_IOTO_RELOC_NONE          UINT32_MAX

/* RAM-resident completion status block at ring_page + 0xFF00 (+0=done_seq,
 * +4=status, +8=last_err). Bit 9 is strictly disjoint from SM3_DYNAMIC (bit 7)
 * and SHARED_VM_WITH_2D (bit 8). */
#ifndef G7_3D_CAP_RAM_STATUS
#define G7_3D_CAP_RAM_STATUS           (1u << 9)
#endif
#ifndef G7_3D_RAM_STATUS_OFF
#define G7_3D_RAM_STATUS_OFF           0xFF00u
#endif

/* Phase 1 runtime capability bitmasks:
 *   0x0000023F = RENDER3D | DEPTH_STENCIL | ALPHA_BLEND | TEXTURES_8 | DXT_BC123 | CUBEMAP | RAM_STATUS
 *   + G7_3D_CAP_SM2_DYNAMIC when compiled with G7_3D_HAS_RUNTIME_SHADER=1
 *   G7_3D_CAP_SHARED_VM_WITH_2D stays 0 by default for Phase 1 safety. */
#define G7_3D_CAPS_BASE_V2             (G7_3D_CAP_RENDER3D | G7_3D_CAP_DEPTH_STENCIL | \
                                        G7_3D_CAP_ALPHA_BLEND | G7_3D_CAP_TEXTURES_8 | \
                                        G7_3D_CAP_DXT_BC123 | G7_3D_CAP_CUBEMAP | \
                                        G7_3D_CAP_RAM_STATUS)
#if defined(G7_3D_HAS_RUNTIME_SHADER) && (G7_3D_HAS_RUNTIME_SHADER != 0)
#define G7_3D_CAPS_DEFAULT             (G7_3D_CAPS_BASE_V2 | G7_3D_CAP_SM2_DYNAMIC)
#else
#define G7_3D_CAPS_DEFAULT             G7_3D_CAPS_BASE_V2
#endif

#define G7_3D_VDM_BARRIER_G15C         UINT32_C(0x21000960)
#define G7_3D_VDM_STREAM_TERMINATE     UINT32_C(0xc0000000)
#define G7_3D_VDM_STATE_UPDATE_HEADER  UINT32_C(0x4000002e)
#define G7_3D_VDM_RESTART_HEADER       UINT32_C(0x40000001)
#define G7_3D_VDM_BIND_TAIL_HEADER     UINT32_C(0x00000500)
#define G7_3D_VDM_DIRECT_DRAW_OPCODE   UINT32_C(0x61c4)
#define G7_3D_VDM_INDEXED_DRAW_FIXED   UINT32_C(0x61f00000)
#define G7_3D_DRAW_STATE_SELECTOR_W0   UINT32_C(0x00000100)
#define G7_3D_VARYING_RECORD_W0        UINT32_C(0x10040000)

#define G7_3D_PPP_W_CLAMP_CULL2_GEN6   UINT32_C(0x00410000)
#define G7_3D_PPP_W_CLAMP_DEFAULT      UINT32_C(0x00000000)
#define G7_3D_PPP_CULL2_DEFAULT        UINT32_C(0x00000080)
#define G7_3D_PPP_FS_HEADER            UINT32_C(0x00800000)
#define G7_3D_PPP_OUTPUT_HEADER        UINT32_C(0x0c0a0000)
#define G7_3D_PPP_PRIMARY_FACE_HEADER  UINT32_C(0x010000b4)
#define G7_3D_PPP_SECONDARY_FACE_HDR   UINT32_C(0x02000048)
#define G7_3D_PPP_CULL_HEADER          UINT32_C(0x00200000)
#define G7_3D_PPP_VIEWPORT_GEN6_1VP    UINT32_C(0x00000c00)

#define G7_3D_CR_PPP_CTRL_DEFAULT      UINT32_C(0x00000202)
#define G7_3D_PPP_MULTISAMPLECTL_1X    UINT64_C(0x00000088)
#define G7_3D_ISP_BGOBJVALS_BASE       UINT32_C(0x00000300)

/* G15C ZLS_CONTROL bits (bit 0 and compressed stencil strictly forbidden on G15C). */
#define G7_3D_ZLS_S_LOAD               (UINT64_C(1) << 14)
#define G7_3D_ZLS_Z_LOAD               (UINT64_C(1) << 15)
#define G7_3D_ZLS_S_STORE              (UINT64_C(1) << 18)
#define G7_3D_ZLS_Z_STORE              (UINT64_C(1) << 19)
#define G7_3D_ZLS_ALLOWED_MASK         (G7_3D_ZLS_S_LOAD | G7_3D_ZLS_Z_LOAD | \
                                        G7_3D_ZLS_S_STORE | G7_3D_ZLS_Z_STORE)

/* G15C HAL200 Pass Type values (Fragment Control 2 bits [31:29]). */
#define G7_3D_PASS_OPAQUE                  0u
#define G7_3D_PASS_TRANSLUCENT             1u
#define G7_3D_PASS_PUNCH_THROUGH           2u
#define G7_3D_PASS_TRANSLUCENT_PUNCH_THRU  3u

/* G15C limits from agxw_g15_job.c */
#define G7_3D_G15C_CLUSTERS            4u
#define G7_3D_G15C_MAX_TPC_BYTES       UINT64_C(0x01000000) /* 16 MiB */
#define G7_3D_G15C_MAX_TILEMAP_BYTES   UINT64_C(0x00800000) /*  8 MiB */

/* Resource & shader cache capacities */
#define G7_3D_MAX_CACHED_RESOURCES     128u
#define G7_3D_MAX_PINNED_SHADERS       32u
#define G7_3D_MAX_RUNTIME_SHADERS      64u
#define G7_3D_SHADER_BUNDLE_MAGIC      UINT32_C(0x47375332) /* "G7S2" */
#define G7_3D_SHADER_BUNDLE_VERSION    UINT32_C(2)

/* Bounded poll deadlines (thermal-safe & WDDM TDR-safe) */
#define G7_3D_FAST_POLL_STEP_US        UINT32_C(10)
#define G7_3D_FAST_POLL_COUNT          UINT32_C(200)
#define G7_3D_POLL_STEP_US             UINT32_C(50)
#define G7_3D_STARTUP_TIMEOUT_US       UINT64_C(2000000) /* 2.0 s */
#define G7_3D_STARTUP_MAX_POLLS        UINT32_C(45000)
#define G7_3D_NORMAL_TIMEOUT_US        UINT64_C(500000)  /* 500 ms */
#define G7_3D_NORMAL_MAX_POLLS         UINT32_C(12000)

/* ============================================================================
 * 3. GPU Draw Uniform Block (Written into G7_3D_DATA_VA per Draw)
 * ============================================================================ */

typedef struct G7_3D_GPU_DRAW_UNIFORMS {
    uint64_t vb_va;            /* +0x00: Vertex buffer GPU VA */
    uint64_t ib_va;            /* +0x08: Index buffer GPU VA (0 if non-indexed) */
    uint64_t tex_table_va;     /* +0x10: 8-slot Texture Gen9 table GPU VA */
    uint64_t smp_table_va;     /* +0x18: 8-slot Sampler HAL200 table GPU VA */
    uint64_t vs_const_va;      /* +0x20: VS constant buffer GPU VA */
    uint64_t ps_const_va;      /* +0x28: PS constant buffer GPU VA */
    uint32_t vertex_stride;    /* +0x30 */
    uint32_t vertex_decl_mask; /* +0x34 */
    uint32_t blend_pack;       /* +0x38: blend_en|src|dst|op|mask|alpha_test */
    uint32_t blend_factor;     /* +0x3C: ARGB blend factor */
} G7_3D_GPU_DRAW_UNIFORMS;

G7_3D_STATIC_ASSERT(sizeof(G7_3D_GPU_DRAW_UNIFORMS) == 64u,
                    "G7_3D_GPU_DRAW_UNIFORMS must be 64 bytes");
G7_3D_STATIC_ASSERT(
    G7_3D_DRAW_TEX_TABLE_OFF -
        (G7_3D_DRAW_UNIF_HDR_OFF + offsetof(G7_3D_GPU_DRAW_UNIFORMS, blend_pack)) == 0xC8u,
    "blend_pack must sit at exact tex_table_va - 0xC8 for FS epilogue");
G7_3D_STATIC_ASSERT(
    G7_3D_DRAW_TEX_TABLE_OFF -
        (G7_3D_DRAW_UNIF_HDR_OFF + offsetof(G7_3D_GPU_DRAW_UNIFORMS, blend_factor)) == 0xC4u,
    "blend_factor must sit at exact tex_table_va - 0xC4 for FS epilogue");

/* ============================================================================
 * 4. Encoder Structures & Pure-Integer Hardware Descriptor APIs
 * ============================================================================ */

struct g7_render3d_va_map {
    uint64_t compact_base;
    uint64_t vdm_va;
    uint64_t vdm_size;
    uint64_t data_va;
    uint64_t data_size;
    uint64_t usc_helper_va;
    uint64_t usc_code_va;
    uint64_t usc_code_size;
    uint64_t ioto_va;
    uint64_t ioto_size;
};

struct g7_render3d_tile_geometry {
    uint32_t width;
    uint32_t height;
    uint32_t tiles_x;
    uint32_t tiles_y;
    uint32_t total_tiles;
    uint32_t macro_bx;
    uint32_t macro_by;
    uint32_t utile_w;
    uint32_t utile_h;
    uint32_t samples;
    uint32_t sample_size_B;
    uint32_t merge_upper_x_bits;
    uint32_t merge_upper_y_bits;
    uint32_t isp_zls_pixels;
    uint64_t tilemap_bytes;
    uint64_t tpc_bytes;
};

struct g7_render3d_zls_config {
    uint64_t depth_va;         /* 0 if unbound; 16 KiB aligned */
    uint64_t depth_buf_bytes;
    uint64_t stencil_va;       /* 0 if unbound; 16 KiB aligned */
    uint64_t stencil_buf_bytes;
    uint32_t depth_load;       /* 0 or 1 */
    uint32_t depth_store;      /* 0 or 1 */
    uint32_t stencil_load;     /* 0 or 1 */
    uint32_t stencil_store;    /* 0 or 1 */
    uint32_t clear_depth_bits; /* IEEE-754 f32 */
    uint8_t  clear_stencil;
    uint8_t  pad[3];
};

struct g7_render3d_zls_packet {
    uint32_t isp_zls_pixels;
    uint32_t isp_bgobjdepth;
    uint32_t isp_bgobjvals;
    uint32_t depth_stride;
    uint32_t stencil_stride;
    uint32_t pad;
    uint64_t depth_base;
    uint64_t stencil_base;
    uint64_t zls_ctrl;
};

struct g7_render3d_tex_desc_params {
    uint64_t gpu_va;                /* 0 = blank null descriptor; else 16-B aligned */
    uint32_t kind;                  /* G7_3D_TEX_KIND_2D / CUBE / VOL */
    uint32_t fmt;                   /* G7_3D_TEX_FMT_* */
    uint32_t width;
    uint32_t height;
    uint32_t depth_or_faces;        /* 1 (2D), 6 (CUBE), 1..256 (VOL) */
    uint32_t mip_levels;
    uint32_t linear_stride_B;       /* Used when linear!=0 (multiple of 16, >= width*bpp) */
    uint64_t linear_layer_stride_B; /* Optional linear array layer stride (128-B aligned) */
    uint8_t  linear;                /* 0 = GPU-tiled (2 on Gen9+, 1 on M1/M2), 1 = Linear */
    uint8_t  srgb;                  /* 0 or 1 */
    uint8_t  page_aligned_layers;   /* 1 iff multi-layer stride is 16 KiB aligned */
    uint8_t  tiled_layout_val;      /* 0 -> default 2 (AGX_LAYOUT_GPU); M1/M2 HAL passes 1 */
    uint8_t  is_rgba_order;         /* 0 = D3D9 BGRA/XRGB, 1 = raw RGBA8 (for RT BG_LOAD) */
    uint8_t  pad[3];
};

struct g7_render3d_shader_meta {
    uint32_t magic;                  /* G7_3D_SHADER_BUNDLE_MAGIC */
    uint32_t version;                /* G7_3D_SHADER_BUNDLE_VERSION */
    uint32_t uvs_size;               /* 4..139 */
    uint32_t uvs_user_size;          /* 0..125 */
    uint32_t vs_osel;                /* Output select base bits */
    uint32_t counts_32;              /* Smooth/flat/linear 32-bit varyings */
    uint32_t counts_16;              /* 16-bit varyings */
    uint32_t fs_cf_bindings;         /* CF binding count */
    uint32_t fs_reads_z;             /* 0 or 1 */
    uint32_t fs_fragment_control;    /* Shader-specific FC2 flags */
    uint32_t fs_early_tests;         /* 0 or 1 */
    uint32_t fs_depth_layout;        /* 0..3 */
    uint32_t fs_disable_tri_merging; /* 0 or 1 */
    uint32_t tile_sample_size_B;     /* 8 (default RGBA8) */
    uint32_t tile_width_px;          /* 32 */
    uint32_t tile_height_px;         /* 32 */
    uint32_t samples;                /* 1 */
    uint32_t vit_bytes;              /* 0..256 */
    uint32_t rodata_bytes;           /* 0..512 */
    uint32_t vs_ioto_bytes;          /* 1..1024 */
    uint32_t fs_ioto_bytes;          /* 1..1024 */
    uint32_t bg_ioto_bytes;          /* 1..1024 */
    uint32_t eot_ioto_bytes;         /* 1..1024 */
    uint32_t vs_ioto_reloc_off;      /* LDIMM relocation offset (active if vs_ioto_has_reloc!=0) */
    uint16_t vs_ioto_reloc_half;     /* Destination uniform half-register */
    uint16_t fs_ioto_reloc_half;
    uint32_t fs_ioto_reloc_off;      /* LDIMM relocation offset (active if fs_ioto_has_reloc!=0) */
    uint8_t  vs_ioto_has_reloc;      /* 1 = patch VS IOTO (supports offset +0!), 0 = legacy/none */
    uint8_t  fs_ioto_has_reloc;      /* 1 = patch FS IOTO (supports offset +0!), 0 = legacy/none */
    uint8_t  pad0[2];
    uint64_t bg_rsrc_spec;
    uint64_t eot_rsrc_spec;
    uint32_t vdm_state_words[7];     /* Template VDM State Update (word0 == 0x4000002e) */
};

struct g7_render3d_shader_program {
    uint8_t  vs_sha256[32];
    uint8_t  ps_sha256[32];
    struct g7_render3d_shader_meta meta;
    const uint8_t *vs_code;       /* Complete AGX3B container (+0x340 lead -> +0x3c0 entry) */
    uint32_t       vs_code_bytes;
    const uint8_t *fs_code;
    uint32_t       fs_code_bytes;
    const uint8_t *bg_code;
    uint32_t       bg_code_bytes;
    const uint8_t *eot_code;
    uint32_t       eot_code_bytes;
    const uint8_t *vs_ioto;
    const uint8_t *fs_ioto;
    const uint8_t *bg_ioto;
    const uint8_t *eot_ioto;
    const uint8_t *vit;
    const uint8_t *rodata;
};

struct g7_render3d_bound_tex {
    uint64_t gpu_va;         /* 0 if unbound */
    uint32_t kind;
    uint32_t fmt;
    uint32_t width;
    uint32_t height;
    uint32_t depth_or_faces;
    uint32_t mip_levels;
    uint32_t linear_stride_B;
    uint8_t  linear;
    uint8_t  page_aligned_layers;
    uint8_t  tiled_layout_val;
    uint8_t  pad;
};

struct g7_render3d_draw_desc {
    /* Resolved shader program pointers inside USC/IOTO window */
    struct g7_render3d_shader_meta shader;
    uint64_t vs_ioto_va;     /* 64-B aligned inside G7_3D_IOTO_VA */
    uint64_t fs_ioto_va;     /* 64-B aligned inside G7_3D_IOTO_VA */
    const uint8_t *vit_override; /* Optional per-draw VIT (shader.vit_bytes) */

    /* Pipeline raster/depth/stencil/blend/sampler state */
    G7_3D_CMD_SET_STATE state;

    /* Resolved vertex & index buffers */
    uint64_t vb_va;
    uint32_t vb_bytes;
    uint64_t ib_va;
    uint32_t ib_bytes;

    /* Draw geometry */
    uint32_t prim_type;        /* G7_3D_PRIM_TRILIST / TRISTRIP / TRIFAN */
    uint32_t indexed;          /* 0 or 1 */
    uint32_t ib_fmt_u32;       /* 0 = U16, 1 = U32 */
    uint32_t vertex_stride;
    uint32_t vertex_decl_mask;
    int32_t  base_vertex;
    uint32_t start_index;
    uint32_t prim_count;
    uint32_t num_vertices;
    uint32_t instance_count;   /* >= 1 */

    /* Resolved 8 texture descriptors */
    struct g7_render3d_bound_tex textures[G7_3D_MAX_SAMPLERS];

    /* Optional constant buffer payloads (copied into G7_3D_DATA_VA draw slot) */
    const uint32_t *vs_const_words; /* vs_const_vec4_count * 4 u32 words */
    uint32_t        vs_const_vec4_count;
    const uint32_t *ps_const_words; /* ps_const_vec4_count * 4 u32 words */
    uint32_t        ps_const_vec4_count;
};

struct g7_render3d_pass_desc {
    uint32_t width;
    uint32_t height;
    uint32_t color_stride_B;   /* 16-B aligned linear PBE stride, >= width * 4 */
    uint32_t color_fmt;        /* G7_3D_RT_FMT_BGRA8 / XRGB8 / RGBA8 / NONE */
    uint64_t color_va;         /* 16-B aligned GPU VA (< 44 bits) */
    uint32_t clear_color_enable;
    uint32_t clear_color_argb;
    uint32_t rt_load_enable;   /* 1 when BG_LOAD preserves prior RT pixels */
    uint32_t rt_flags;         /* G7_3D_RT_FLAG_* (e.g. SRGB) */
    uint32_t no_vertex_clustering;
    const g7_agx_render3d_hal_t *hal; /* Optional; NULL defaults to G15C (0x6031) */

    struct g7_render3d_zls_config zls;

    /* Pass-level BG clear & EOT store IOTO programs inside USC window */
    uint64_t bg_ioto_va;
    uint64_t bg_rsrc_spec;
    uint64_t eot_ioto_va;
    uint64_t eot_rsrc_spec;
    uint32_t tile_width_px;
    uint32_t tile_height_px;
    uint32_t samples;
    uint32_t tile_sample_size_B;

    const struct g7_render3d_draw_desc *draws;
    uint32_t draw_count;
};

struct g7_render3d_encode_info {
    uint32_t vdm_bytes;
    uint32_t draw_count;
    uint32_t indexed_draws;
    uint32_t blend_draws;
    uint32_t depth_draws;
    uint32_t stencil_draws;
    uint32_t bound_tex_slots;
    struct g7_render3d_tile_geometry geo;
    struct g7_render3d_zls_packet zls;
};

/* Pure-integer IEEE-754 helpers */
uint32_t g7_3d_u32_half_to_f32_bits(uint32_t twice_val);
uint32_t g7_3d_u8_unorm_to_f32_bits(uint8_t value);
void     g7_3d_argb8888_to_rgba_f32_bits(uint32_t argb, uint32_t out_rgba[4]);
uint32_t g7_3d_isp_merge_upper_bits(uint32_t dim);
uint32_t g7_3d_f32_half(uint32_t bits);
uint32_t g7_3d_f32_add(uint32_t a_bits, uint32_t b_bits);
uint32_t g7_3d_f32_sub(uint32_t a_bits, uint32_t b_bits);

/* Default VA map helper */
void g7_render3d_default_va_map(struct g7_render3d_va_map *out);

/* Dynamic G15C tile geometry, PBE, ZLS, Texture Gen9 & Sampler HAL200 encoders */
int g7_render3d_compute_tile_geometry(uint32_t width, uint32_t height,
                                      uint32_t utile_w, uint32_t utile_h,
                                      uint32_t samples, uint32_t sample_size_B,
                                      struct g7_render3d_tile_geometry *out);

int g7_render3d_pack_pbe_gen9(uint32_t width, uint32_t height,
                              uint32_t stride_B, uint32_t rt_fmt,
                              uint64_t color_va, uint8_t out[32]);

int g7_render3d_zls_depth_layout(uint32_t width, uint32_t height,
                                 uint64_t *bytes_out, uint32_t *stride_out);
int g7_render3d_zls_stencil_layout(uint32_t width, uint32_t height,
                                   uint64_t *bytes_out, uint32_t *stride_out);
int g7_render3d_pack_zls(uint32_t width, uint32_t height,
                         const struct g7_render3d_zls_config *cfg,
                         struct g7_render3d_zls_packet *out);
int g7_render3d_zls_tiled_z32f_offset_B(uint32_t width, uint32_t height,
                                        uint32_t x, uint32_t y,
                                        uint64_t *offset_out);
int g7_render3d_zls_tiled_s8_offset_B(uint32_t width, uint32_t height,
                                      uint32_t x, uint32_t y,
                                      uint64_t *offset_out);

int g7_render3d_pack_texture_gen9(const struct g7_render3d_tex_desc_params *p,
                                  uint8_t out[32]);
int g7_render3d_pack_sampler_hal200(const G7_3D_SAMPLER_STATE *s,
                                    uint32_t mip_levels,
                                    uint8_t out[8]);

void g7_render3d_patch_ioto_ldimm(uint16_t dest_half, uint32_t imm, uint8_t out[8]);

uint32_t g7_render3d_validate_shader_program(const struct g7_render3d_shader_program *prog);

uint32_t g7_render3d_encode_pass(const struct g7_render3d_pass_desc *pass,
                                 const struct g7_render3d_va_map *va_map,
                                 void *vdm_cpu, void *data_cpu,
                                 uint8_t cmd_out[G7_3D_RENDER_CMD_BYTES],
                                 struct g7_render3d_encode_info *info_out);

/* ============================================================================
 * 5. Shared-VM Submitter, Resource Cache & BAR2 MMIO Engine API
 * ============================================================================ */

/* Guest physical memory transfer callback:
 *   to_gpu != 0: read `bytes` from guest physical `gpa` into `host_buf`
 *   to_gpu == 0: write `bytes` from `host_buf` into guest physical `gpa`
 * Returns 0 on success, nonzero on OOB/fault. */
typedef int (*g7_render3d_guest_copy_fn)(void *ctx,
                                         uint64_t gpa,
                                         void *host_buf,
                                         uint32_t bytes,
                                         uint32_t to_gpu);

struct g7_render3d_guest_ops {
    void                     *context;
    g7_render3d_guest_copy_fn copy_guest;
};

/* Optional caller-supplied pre-mapped shared VM subrange for resource pool.
 * Leave NULL in g7_render3d_open() to use the default 64 MiB G7_3D_RES_POOL_VA. */
struct g7_render3d_vm_arena {
    uint64_t pool_va;   /* 16 KiB aligned VA already mapped RW in vm->user_vm */
    uint64_t pool_pa;   /* 16 KiB aligned PA */
    uint8_t *pool_cpu;  /* Host CPU alias */
    uint64_t pool_size; /* 16 KiB multiple, <= G7_3D_RES_POOL_SIZE */
};

/* Zero-copy shared surface descriptor for 2D <-> 3D handoff inside VM_present. */
struct g7_render3d_shared_surface {
    uint32_t res_kind;   /* G7_3D_RES_KIND_RT or G7_3D_RES_KIND_TEX */
    uint32_t res_id;     /* Non-zero handle shared with 2D/guest */
    uint64_t gpu_va;     /* 16 KiB aligned GPU VA inside VM_present */
    uint64_t pa;         /* Physical address */
    uint8_t *cpu;        /* Host CPU pointer */
    uint32_t width;
    uint32_t height;
    uint32_t pitch;      /* 16-B aligned linear stride in bytes */
    uint32_t fmt;        /* G7_3D_RT_FMT_* or G7_3D_TEX_FMT_* */
    uint32_t cpu_dirty;
    uint32_t gpu_dirty;
};

struct g7_render3d_status {
    uint32_t initialized;
    uint32_t closed;
    uint32_t faulted;
    uint32_t busy;
    uint32_t context;
    uint32_t verified_pages;
    uint32_t caps;
    uint32_t completed_seq;
    uint32_t last_err;
    int32_t  last_upstream_status;
    uint32_t batch_count;
    uint32_t pass_count;
    uint32_t draw_count;
    uint32_t fault_count;
    uint32_t resident_resources;
    uint32_t shared_surfaces;
    uint32_t pool_pages_used;
    uint32_t pool_pages_total;
    uint32_t evictions;
    uint32_t uploads;
    uint32_t readbacks;
    uint32_t pinned_shaders;
    uint32_t last_vdm_bytes;
    uint64_t last_tag;
    uint64_t last_elapsed_us;
    uint64_t total_gpu_us;
};

/* Opaque engine context handle (singleton backed in g7_render3d_submit.c). */
typedef struct g73d_state g7_render3d_ctx_t;

/* Return the singleton active Render3D v2 engine context. */
g7_render3d_ctx_t *g7_render3d_default_ctx(void);

/* Attach the v2 3D Render Engine to an already-open VM_present session. */
uint32_t g7_render3d_open(const struct g7_present_vm_handles *vm,
                          const struct agxw_g17_job_ops *ops,
                          const struct g7_render3d_guest_ops *guest_ops,
                          const struct g7_render3d_vm_arena *shared_arena_opt);

/* Convenience wrapper calling g7_present_get_vm_handles() then g7_render3d_open(). */
uint32_t g7_render3d_open_from_present(const struct agxw_g17_job_ops *ops,
                                       const struct g7_render3d_guest_ops *guest_ops,
                                       const struct g7_render3d_vm_arena *shared_arena_opt);

/* Pin/attest an AGX3B VS+PS+BG+EOT shader program pair into the USC cache. */
uint32_t g7_render3d_register_shader(const struct g7_render3d_shader_program *prog);
uint32_t g7_render3d_register_ffp_shader(const struct g7_render3d_shader_program *prog);
uint32_t g7_render3d_register_partial_clear_shader(const struct g7_render3d_shader_program *prog);
uint32_t g7_render3d_install_bg_load_ioto(const uint8_t *bg_load_ioto,
                                          uint32_t bg_load_ioto_bytes,
                                          uint64_t bg_load_rsrc_spec);
uint32_t g7_render3d_unregister_shader(const uint8_t vs_sha256[32],
                                       const uint8_t ps_sha256[32]);

/* Zero-copy 2D <-> 3D shared surface registration, export & dirty handoff. */
uint32_t g7_render3d_register_shared_surface(const struct g7_render3d_shared_surface *surf);
uint32_t g7_render3d_export_surface(uint32_t res_kind, uint32_t res_id,
                                    struct g7_render3d_shared_surface *out);
uint32_t g7_render3d_mark_shared_dirty(uint32_t res_kind, uint32_t res_id,
                                       uint32_t cpu_dirty, uint32_t gpu_dirty);

/* Validate and synchronously execute one guest command buffer on VM_present's
 * q_ta / q_fs queues (zero VM switches), reporting per-batch draws, GPU time,
 * and terminal hard-fault vs recoverable soft-reject classification.
 * Passing ctx == NULL targets the singleton active context. */
uint32_t g7_render3d_submit_buf(g7_render3d_ctx_t *ctx,
                                const void *cmd_buf, uint32_t cmd_bytes,
                                uint32_t *draws_out, uint64_t *gpu_us_out,
                                int *is_hard_fault_out);

/* Convenience wrapper calling g7_render3d_submit_buf(NULL, ...). */
uint32_t g7_render3d_submit_batch(const void *cmd_buf, uint32_t cmd_bytes);

/* Soft reset: returns -1 if terminally hard-faulted (or closed/busy),
 * otherwise drops cached dynamic resources, clears soft errors, and keeps
 * ctx open + attested shaders intact (returns 0). */
int      g7_render3d_reset_soft(g7_render3d_ctx_t *ctx);

/* Returns 1 iff a terminal GPU hard fault is latched, 0 otherwise. */
int      g7_render3d_is_hard_faulted(const g7_render3d_ctx_t *ctx);

/* BAR2 MMIO register interface (+0x640..+0x67C). */
uint32_t g7_render3d_mmio_read(uint32_t reg_off);
void     g7_render3d_mmio_write(uint32_t reg_off, uint32_t value);

/* Soft reset (when idle & not terminally faulted) and idempotent close. */
uint32_t g7_render3d_reset(void);
void     g7_render3d_close(void);
void     g7_render3d_get_status(struct g7_render3d_status *out);

#ifdef G7R3D_HOST_TEST_RESET
/* Host-only offline test harness helper; never compiled into UEFI builds. */
void g7_render3d_test_reset(void);
#endif

#if defined(__cplusplus)
}
#endif

#endif /* G7_RENDER3D_H */
