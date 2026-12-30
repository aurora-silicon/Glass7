/* SPDX-License-Identifier: MIT */
#ifndef G7_DEPTH_H
#define G7_DEPTH_H

/*
 * Native G15C (J516c / T6031 / M3 Max / HAL200) fixed-function Z and ZLS
 * contract for the Glass7 AGX firmware self-test.
 *
 * Scope: single-layer, single-sample, uncompressed GPU-tiled Z32_FLOAT
 * (PIPE_FORMAT_Z32_FLOAT, 64x64 16 KiB tiles, no stencil, no ZLS compression).
 *
 * ZERO floating-point types appear in this header or in g7_depth.c so
 * --target=aarch64-windows-msvc -ffreestanding emits zero _fltused references,
 * zero FP instructions, and zero SIMD spills.
 */

#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

struct agxw_kernel_uat_mapper;

/* Dedicated J516c 42/42 user GPU VA span for GPU-tiled Z32_FLOAT ZLS backing:
 * sits at 0x68_0000_0000 between G7R_COLOR_VA and KMD Hole 2 with guard pages.
 * Size 0x410000 (260 x 16 KiB pages) covers up to 1280x800 Z32_FLOAT. */
#define G7R_DEPTH_PAGE_SIZE        UINT64_C(0x4000)
#define G7R_DEPTH_VA               UINT64_C(0x6800000000)
#define G7R_DEPTH_SIZE             UINT64_C(0x410000)
#define G7R_DEPTH_PAGES            260u
#define G7R_DEPTH_TOTAL_USER_PAGES 526u /* 266 base + 260 depth */

/* Canonical IEEE-754 binary32 depth bit patterns. */
#define G7R_DEPTH_F32_ZERO    UINT32_C(0x00000000) /* 0.0f */
#define G7R_DEPTH_F32_QUARTER UINT32_C(0x3e800000) /* 0.25f */
#define G7R_DEPTH_F32_HALF    UINT32_C(0x3f000000) /* 0.5f */
#define G7R_DEPTH_F32_3QTR    UINT32_C(0x3f400000) /* 0.75f */
#define G7R_DEPTH_F32_ONE     UINT32_C(0x3f800000) /* 1.0f */

/* G15C ZLS_CONTROL bits (uncompressed GPU-tiled Z32_FLOAT).
 * Bit 0 is strictly forbidden on G15C (agxw_g15_job.c). */
#define G7R_DEPTH_ZLS_Z_LOAD       (UINT64_C(1) << 15)
#define G7R_DEPTH_ZLS_Z_STORE      (UINT64_C(1) << 19)
#define G7R_DEPTH_ZLS_ALLOWED_MASK (G7R_DEPTH_ZLS_Z_LOAD | G7R_DEPTH_ZLS_Z_STORE)

/* HAL200 Primary Face depth mask (cmdbuf.xml Fragment face). */
#define G7R_DEPTH_FACE_MASK UINT32_C(0x07200000)

enum g7_depth_compare {
    G7R_DEPTH_CMP_NEVER     = 0u,
    G7R_DEPTH_CMP_LESS      = 1u,
    G7R_DEPTH_CMP_EQUAL     = 2u,
    G7R_DEPTH_CMP_LEQUAL    = 3u,
    G7R_DEPTH_CMP_GREATER   = 4u,
    G7R_DEPTH_CMP_NOT_EQUAL = 5u,
    G7R_DEPTH_CMP_GEQUAL    = 6u,
    G7R_DEPTH_CMP_ALWAYS    = 7u
};

struct g7_depth_draw_state {
    uint32_t test_enable;  /* 0 = disabled (ALWAYS, no write), 1 = test active */
    uint32_t write_enable; /* 0 = no Z write, 1 = write Z (requires test_enable=1) */
    uint32_t compare;      /* enum g7_depth_compare (0..7) */
};

struct g7_depth_frame_state {
    uint32_t enable;       /* 0 = no ZLS backing, 1 = bind G7R_DEPTH_VA Z32_FLOAT */
    uint32_t load_enable;  /* 0 = clear Z to clear_bits, 1 = load Z from G7R_DEPTH_VA */
    uint32_t store_enable; /* 0 = discard tile Z, 1 = store tile Z to G7R_DEPTH_VA */
    uint32_t clear_bits;   /* IEEE-754 f32 clear depth (non-NaN; forced 1.0f when !enable) */
};

struct g7_depth_zls_packet {
    uint32_t isp_zls_pixels;
    uint32_t isp_bgobjdepth;
    uint64_t depth_base;
    uint32_t depth_stride;
    uint64_t zls_ctrl;
};

enum g7_depth_validate_result {
    G7R_DEPTH_OK              =  0,
    G7R_DEPTH_ERR_ARGUMENT    = -1,
    G7R_DEPTH_ERR_UNBOUND     = -2,
    G7R_DEPTH_ERR_ZLS_CTRL    = -3,
    G7R_DEPTH_ERR_ZLS_PIXELS  = -4,
    G7R_DEPTH_ERR_DEPTH_BASE  = -5,
    G7R_DEPTH_ERR_STRIDE      = -6,
    G7R_DEPTH_ERR_CLEAR_NAN   = -7,
    G7R_DEPTH_ERR_UNSUPPORTED = -8,
    G7R_DEPTH_ERR_UAT         = -9
};

int g7r_depth_face_pack(uint32_t test_enable, uint32_t write_enable,
                        uint32_t compare, uint32_t original, uint32_t *out);
int g7r_depth_clear_bits_valid(uint32_t bits);
uint32_t g7r_depth_zls_pixels(uint32_t width, uint32_t height, uint64_t depth_va);
uint64_t g7r_depth_zls_control(uint32_t load_enable, uint32_t store_enable);
int g7r_depth_z32f_layout(uint32_t width, uint32_t height,
                          uint64_t *level0_bytes_out,
                          uint64_t *layer_stride_B_out,
                          uint32_t *zls_stride_out);
int g7r_depth_pack_frame_zls(uint32_t width, uint32_t height,
                             uint64_t depth_va, uint64_t depth_buf_size,
                             const struct g7_depth_frame_state *state,
                             struct g7_depth_zls_packet *out);
int g7r_depth_tiled_z32f_offset_B(uint32_t width, uint32_t height,
                                  uint32_t x, uint32_t y,
                                  uint64_t *offset_out);
int g7r_depth_validate_render_cmd(const void *payload, uint32_t payload_bytes,
                                  struct agxw_kernel_uat_mapper *mapper,
                                  uint32_t depth_session_enabled,
                                  uint64_t expected_depth_va,
                                  uint64_t depth_buf_size);

#if defined(__cplusplus)
}
#endif

#endif /* G7_DEPTH_H */
