/* SPDX-License-Identifier: MIT */
#ifndef G7_RENDER_H
#define G7_RENDER_H

/*
 * Native G15C (J516c / T6031 / M3 Max / AGX3B / HAL200) hardware vertex +
 * fragment rasterization pipeline contract for the Glass7 AGX self-test.
 *
 * ZERO floating-point types appear in this header or in the freestanding
 * ARM64 translation units so --target=aarch64-windows-msvc -ffreestanding
 * emits zero _fltused references, zero FP instructions, and zero SIMD spills.
 */

#include <stddef.h>
#include <stdint.h>

#include "g7_depth.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define G7R_PAGE_SIZE     UINT64_C(0x4000)
#define G7R_HAS_DEPTH_API 1u

/* Fixed J516c 42/42 user GPU virtual address map (disjoint from KMD Hole 1
 * [0x10_0200_0000, 0x10_8000_0000) and KMD Hole 2 [0x70_0000_0000, 0x71_0000_0000)):
 *   1. G7R_VDM_VA        : 0x10_0080_0000 ( 16 KiB, RW) compact VDM/PPP/state
 *   2. G7R_DATA_VA       : 0x40_0000_0000 ( 64 KiB, RW) uniforms/PBE/VIT/verts
 *   3. G7R_COLOR_VA      : 0x60_0000_0000 (  4 MiB, RW) linear 2D color RT0
 *   4. G7R_USC_HELPER_VA : 0x100_0000_0000 ( 16 KiB, UX) G15C 10-core base page
 *   5. G7R_USC_CODE_VA   : 0x100_0010_0000 ( 64 KiB, UX) Ioto + AGX3B containers
 */
#define G7R_COMPACT_BASE  UINT64_C(0x1000000000)
#define G7R_VDM_VA        UINT64_C(0x1000800000)
#define G7R_VDM_SIZE      UINT64_C(0x4000)

#define G7R_DATA_VA       UINT64_C(0x4000000000)
#define G7R_DATA_SIZE     UINT64_C(0x10000)

#define G7R_COLOR_VA      UINT64_C(0x6000000000)
#define G7R_COLOR_SIZE    UINT64_C(0x400000)

#define G7R_USC_HELPER_VA   UINT64_C(0x10000000000)
#define G7R_USC_HELPER_SIZE UINT64_C(0x4000)

#define G7R_USC_CODE_VA     UINT64_C(0x10000100000)
#define G7R_USC_CODE_SIZE   UINT64_C(0x10000)
#define G7R_USC_CODE_OFFSET UINT32_C(0x00100000)

#define G7R_TOTAL_USER_PAGES 266u

/* Compact VDM arena offsets inside G7R_VDM_VA (16 KiB). */
#define G7R_MAX_DRAWS             16u
#define G7R_VDM_INIT_PPP_OFF      0x0000u
#define G7R_VDM_BIND_BASE_OFF     0x0040u
#define G7R_VDM_BIND_STRIDE       0x0100u
#define G7R_VDM_SELECTOR_BASE_OFF 0x1100u
#define G7R_VDM_SCISSOR_BASE_OFF  0x1200u
#define G7R_VDM_DBIAS_BASE_OFF    0x1300u
#define G7R_VDM_OCLQRY_OFF        0x1400u
#define G7R_VDM_STREAM_OFF        0x1800u
#define G7R_VDM_STREAM_CAP        0x2800u

/* Shader data / vertex / descriptor offsets inside G7R_DATA_VA (64 KiB). */
#define G7R_VS_UNIFORM_OFF   0x0000u
#define G7R_CLEAR_COLOR_OFF  0x0040u
#define G7R_PBE_OFF          0x0080u
#define G7R_VIT_OFF          0x0100u
#define G7R_VIT_MAX_BYTES    256u
#define G7R_RODATA_OFF       0x0200u
#define G7R_RODATA_MAX_BYTES 512u
#define G7R_VERTEX_BUF_OFF   0x1000u
#define G7R_VERTEX_BUF_SIZE  0xF000u
#define G7R_MAX_VERTICES     (G7R_VERTEX_BUF_SIZE / 32u)

/* USC executable + Ioto offsets inside G7R_USC_CODE_VA (64 KiB). */
#define G7R_USC_VS_IOTO_OFF   0x0000u
#define G7R_USC_FS_IOTO_OFF   0x0400u
#define G7R_USC_BG_IOTO_OFF   0x0800u
#define G7R_USC_EOT_IOTO_OFF  0x0C00u
#define G7R_USC_IOTO_SLOT_CAP 0x0400u

#define G7R_USC_VS_CODE_OFF   0x1000u
#define G7R_USC_VS_CODE_CAP   0x2000u
#define G7R_USC_FS_CODE_OFF   0x3000u
#define G7R_USC_FS_CODE_CAP   0x2000u
#define G7R_USC_BG_CODE_OFF   0x5000u
#define G7R_USC_BG_CODE_CAP   0x1000u
#define G7R_USC_EOT_CODE_OFF  0x6000u
#define G7R_USC_EOT_CODE_CAP  0x1000u

#define G7R_MIN_WIDTH  4u
#define G7R_MAX_WIDTH  1280u
#define G7R_MIN_HEIGHT 1u
#define G7R_MAX_HEIGHT 800u

/* Canonical AGX3 G15C/HAL200 constants. */
#define G7R_VDM_BARRIER_G15C          UINT32_C(0x21000960)
#define G7R_VDM_STREAM_TERMINATE      UINT32_C(0xc0000000)
#define G7R_VDM_STATE_UPDATE_HEADER   UINT32_C(0x4000002e)
#define G7R_VDM_BIND_TAIL_HEADER      UINT32_C(0x00000500)
#define G7R_VDM_DIRECT_DRAW_OPCODE    UINT32_C(0x61c4)
#define G7R_DRAW_STATE_SELECTOR_WORD0 UINT32_C(0x00000100)
#define G7R_VARYING_RECORD_WORD0      UINT32_C(0x10040000)

#define G7R_PPP_W_CLAMP_CULL2_GEN6    UINT32_C(0x00410000)
#define G7R_PPP_W_CLAMP_DEFAULT       UINT32_C(0x00000000)
#define G7R_PPP_CULL2_DEFAULT         UINT32_C(0x00000080)
#define G7R_PPP_FS_HEADER             UINT32_C(0x00800000)
#define G7R_PPP_OUTPUT_HEADER         UINT32_C(0x0c0a0000)
#define G7R_PPP_PRIMARY_FACE_HEADER   UINT32_C(0x010000b4)
#define G7R_PPP_SECONDARY_FACE_HEADER UINT32_C(0x02000048)
#define G7R_PPP_CULL_HEADER           UINT32_C(0x00200000)
#define G7R_PPP_VIEWPORT_GEN6_1VP     UINT32_C(0x00000c00)

#define G7R_CR_PPP_CTRL_DEFAULT       UINT32_C(0x00000202)
#define G7R_PPP_MULTISAMPLECTL_1X     UINT64_C(0x00000088)
#define G7R_ISP_BGOBJDEPTH_DEFAULT    UINT32_C(0x3f800000)
#define G7R_ISP_BGOBJVALS_DEFAULT     UINT32_C(0x00000300)

#define G7R_RENDER_CMD_BYTES 320u

enum g7_render_primitive {
    G7R_PRIM_POINTS         = 0u,
    G7R_PRIM_LINES          = 1u,
    G7R_PRIM_LINE_STRIP     = 3u,
    G7R_PRIM_TRIANGLES      = 6u,
    G7R_PRIM_TRIANGLE_STRIP = 9u,
    G7R_PRIM_TRIANGLE_FAN   = 11u
};

enum g7_render_pixel_format {
    G7R_FMT_BGRA8_UNORM = 0u,
    G7R_FMT_RGBA8_UNORM = 1u
};

enum g7_render_cull_mode {
    G7R_CULL_NONE  = 0u,
    G7R_CULL_FRONT = 1u,
    G7R_CULL_BACK  = 2u
};

struct g7_render_vertex {
    uint32_t pos_bits[4];
    uint32_t color_bits[4];
};

_Static_assert(sizeof(struct g7_render_vertex) == 32u, "vertex must be 32 bytes");

struct g7_render_program_meta {
    uint32_t magic;
    uint32_t version;
    uint32_t uvs_size;
    uint32_t uvs_user_size;
    uint32_t vs_osel;
    uint32_t counts_32;
    uint32_t counts_16;
    uint32_t fs_cf_bindings;
    uint32_t fs_reads_z;
    uint32_t fs_fragment_control;
    uint32_t fs_early_tests;
    uint32_t fs_depth_layout;
    uint32_t fs_disable_tri_merging;
    uint32_t vit_bytes;
    uint32_t rodata_bytes;
    uint32_t vs_ioto_bytes;
    uint32_t fs_ioto_bytes;
    uint32_t bg_ioto_bytes;
    uint32_t eot_ioto_bytes;
    uint32_t tile_sample_size_B;
    uint32_t tile_width_px;
    uint32_t tile_height_px;
    uint32_t samples;
    uint64_t bg_rsrc_spec;
    uint64_t eot_rsrc_spec;
    uint32_t vdm_state_words[7];
};

#define G7R_BUNDLE_MAGIC   UINT32_C(0x47375231) /* "G7R1" */
#define G7R_BUNDLE_VERSION UINT32_C(1)

struct g7_render_program_bundle {
    struct g7_render_program_meta meta;
    const uint8_t *usc_helper_page;
    const uint8_t *usc_code_image;
    const uint8_t *vit;
    const uint8_t *rodata;
};

struct g7_render_draw {
    uint32_t primitive;
    uint32_t vertex_start;
    uint32_t vertex_count;
    uint32_t instance_count;
    uint32_t cull_mode;
    uint32_t front_face_ccw;
    uint32_t scissor_enable;
    uint16_t scissor_min_x;
    uint16_t scissor_min_y;
    uint16_t scissor_max_x;
    uint16_t scissor_max_y;
    uint16_t viewport_x;
    uint16_t viewport_y;
    uint16_t viewport_w;
    uint16_t viewport_h;
    struct g7_depth_draw_state depth;
};

struct g7_render_frame {
    uint16_t width;
    uint16_t height;
    uint32_t stride_B;
    uint32_t pixel_format;
    uint32_t clear_rgba_bits[4];
    const struct g7_render_vertex *vertices;
    uint32_t vertex_count;
    const struct g7_render_draw *draws;
    uint32_t draw_count;
    uint32_t no_vertex_clustering;
    struct g7_depth_frame_state depth;
    /* Optional vertex input planes. The program determines whether each
     * vertex is pos/color only, or appends one or two float4 varyings. */
    const uint32_t (*texcoord_bits[2])[4];
};

enum g7_render_encode_result {
    G7R_ENCODE_OK             = 0,
    G7R_ENCODE_ERR_ARGUMENT   = -1,
    G7R_ENCODE_ERR_BUNDLE     = -2,
    G7R_ENCODE_ERR_DIMENSIONS = -3,
    G7R_ENCODE_ERR_STRIDE     = -4,
    G7R_ENCODE_ERR_DRAW       = -5,
    G7R_ENCODE_ERR_SCISSOR    = -6,
    G7R_ENCODE_ERR_VIEWPORT   = -7,
    G7R_ENCODE_ERR_OVERFLOW   = -8,
    G7R_ENCODE_ERR_DEPTH      = -9
};

uint32_t g7r_u32_half_to_f32_bits(uint32_t twice_val);
uint32_t g7r_isp_merge_upper_bits(uint32_t dim);
int g7r_f32_bits_is_finite(uint32_t bits);
uint32_t g7r_u8_unorm_to_f32_bits(uint8_t value);
uint32_t g7r_px_to_ndc_f32_bits(int32_t coord_px, uint32_t dim_px);
uint32_t g7r_fixed16_to_ndc_f32_bits(int32_t coord_16, uint32_t dim_px);
void g7r_argb8888_to_rgba_f32_bits(uint32_t argb, uint32_t out_rgba_bits[4]);

int g7_render_validate_bundle(const struct g7_render_program_bundle *bundle);
int g7_render_install_program(const struct g7_render_program_bundle *bundle,
                              void *vdm_cpu, void *data_cpu,
                              void *usc_helper_cpu, void *usc_code_cpu);
int g7_render_encode_frame(const struct g7_render_program_meta *meta,
                           const struct g7_render_frame *frame,
                           void *vdm_cpu, void *data_cpu,
                           uint8_t cmd_out[G7R_RENDER_CMD_BYTES],
                           uint32_t *vdm_bytes_out);

#if defined(__cplusplus)
}
#endif

#endif /* G7_RENDER_H */
