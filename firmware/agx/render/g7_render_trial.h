/* SPDX-License-Identifier: MIT */
#ifndef G7_RENDER_TRIAL_H
#define G7_RENDER_TRIAL_H

/*
 * Freestanding ARM64 bounded fixed-triangle and solid-clear trial contract,
 * exact integer readback verifier, and receipt builder for J516c G15C live
 * disposable hardware trials.
 *
 * Strictly zero floating-point types/instructions, zero _fltused, zero heap
 * allocation, and zero large stack frames.
 */

#include <stddef.h>
#include <stdint.h>

#include "g7_render.h"
#include "g7_render_submit.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define G7R_TRIAL_MAGIC   UINT32_C(0x47375431) /* "G7T1" */
#define G7R_TRIAL_VERSION UINT32_C(1)

enum g7_render_trial_kind {
    G7R_TRIAL_KIND_CLEAR            = 0u, /* draw_count = 0 solid BG clear */
    G7R_TRIAL_KIND_TRIANGLE         = 1u, /* whole-pixel vertices */
    G7R_TRIAL_KIND_TRIANGLE_FIXED16 = 2u  /* 1/16-pixel vertices (D3D9 mailbox) */
};

enum g7_render_trial_result {
    G7R_TRIAL_OK           =  0,
    G7R_TRIAL_ERR_ARGUMENT = -1,
    G7R_TRIAL_ERR_REQUEST  = -2,
    G7R_TRIAL_ERR_ALIAS    = -3,
    G7R_TRIAL_ERR_SUBMIT   = -4,
    G7R_TRIAL_ERR_VERIFY   = -5
};

struct g7_render_trial_request {
    uint32_t magic;
    uint32_t version;
    uint32_t request_id;
    uint32_t kind;
    uint16_t width;
    uint16_t height;
    uint32_t stride_B;
    uint32_t pixel_format;
    uint32_t clear_argb;
    uint32_t tri_argb;
    int32_t  tri_x[3];
    int32_t  tri_y[3];
    uint32_t cull_mode;
    uint32_t front_face_ccw;
    uint32_t no_vertex_clustering;
};

struct g7_render_trial_receipt {
    uint32_t magic;
    uint32_t version;
    uint32_t request_id;
    uint32_t kind;
    uint32_t width;
    uint32_t height;
    uint32_t pixel_format;
    int32_t  status;
    int32_t  submit_error;
    int32_t  upstream_status;
    uint32_t generation;
    uint32_t retirements;
    uint32_t polls;
    uint32_t vdm_bytes;
    uint32_t total_pixels;
    uint32_t expected_tri_pixels;
    uint32_t wrong_pixels;
    uint32_t first_wrong_x;
    uint32_t first_wrong_y;
    uint32_t first_wrong_got;
    uint32_t first_wrong_want;
    uint32_t sample_bg;
    uint32_t sample_center;
    uint32_t mask_fnv32;
    uint64_t surface_fnv64;
    uint64_t ta_start;
    uint64_t ta_end;
    uint64_t frag_start;
    uint64_t frag_end;
    uint64_t elapsed_us;
};

struct g7_render_trial_frame_data {
    struct g7_render_vertex vertices[3];
    struct g7_render_draw draw;
    struct g7_render_frame frame;
};

/* Pack an ARGB8888 color (0xAARRGGBB) into the linear RT0 word layout for
 * G7R_FMT_BGRA8_UNORM or G7R_FMT_RGBA8_UNORM. */
uint32_t g7_render_trial_pack_pixel(uint32_t argb, uint32_t pixel_format);

/* Build the 2-pass inverted 128x128 qualification self-test requests (pass 0..1). */
int g7_render_trial_preset_selftest(uint32_t pass,
                                    struct g7_render_trial_request *out);

/* Build bounded D3D9/D3D9Ex/256x256/clear trial presets:
 *   pass 0: 128x128 FIXED16 D3D9 upper-right triangle (0xFFE03020 on 0x00000000)
 *   pass 1: 128x128 FIXED16 D3D9Ex lower-left triangle (0xFFE0A020 on 0x00000000)
 *   pass 2: 256x256 whole-pixel upper-right triangle (0xFFE03020 on 0xFF102030)
 *   pass 3: 256x256 draw_count=0 solid clear (0xFF224466) */
int g7_render_trial_preset_d3dcheck(uint32_t pass,
                                    uint32_t request_id,
                                    struct g7_render_trial_request *out);

/* Validate request fail-closed and populate vertices, draw, and frame using
 * pure-integer round-to-nearest-even binary32 helpers. */
int g7_render_trial_build_frame(const struct g7_render_trial_request *req,
                                struct g7_render_trial_frame_data *out);

/* Verify every pixel of a rendered linear color surface against exact 64-bit
 * integer top-left rasterization math, compute full-surface 64-bit FNV-1a and
 * 32-bit coverage-mask FNV-1a digests, and record any first mismatch. */
int g7_render_trial_verify_readback(const struct g7_render_trial_request *req,
                                    const void *color_cpu,
                                    struct g7_render_trial_receipt *receipt_io);

/* Execute one trial request through g7_render_submit_frame_readback(), verify
 * all pixels, reject destination buffers aliasing private GPU DMA, and copy
 * verified rows into dst_copy when non-NULL. */
int g7_render_trial_execute(const struct g7_render_trial_request *req,
                            void *dst_copy,
                            uint32_t dst_stride_B,
                            size_t dst_cap_bytes,
                            struct g7_render_trial_receipt *receipt_out);

/* Run both inverted 128x128 qualification passes (32,768 verified pixels). */
int g7_render_trial_run_selftest(struct g7_render_trial_receipt receipts[2]);

#if defined(__cplusplus)
}
#endif

#endif /* G7_RENDER_TRIAL_H */
