/* SPDX-License-Identifier: MIT
 * Host macOS Metal 1:1 3D Render3D Twin & Shader Runtime C API.
 *
 * Includes P2A's locked wire ABI (drivers/graphics/wddm/render3d_abi.h) directly
 * so BAR2 (+0x640..+0x67C), command packets ('G7D3'), validation rules, and
 * error codes match the native G15C 3D render engine 1:1.
 */
#ifndef G7_RENDER3D_METAL_H
#define G7_RENDER3D_METAL_H

#include <stddef.h>
#include <stdint.h>

#if defined(__has_include) && __has_include("../../drivers/graphics/wddm/render3d_abi.h")
#include "../../drivers/graphics/wddm/render3d_abi.h"
#elif defined(__has_include) && __has_include("render3d_abi.h")
#include "render3d_abi.h"
#else
#error "Glass7 drivers/graphics/wddm/render3d_abi.h is required"
#endif

#if defined(__cplusplus)
extern "C" {
#endif

/* Engine status value when uninitialized/disabled (BAR2 reads 0). */
#ifndef G7_3D_STATUS_DISABLED
#define G7_3D_STATUS_DISABLED       0u
#endif

/* Shared 2D surface coherency handoff directions */
#define G7_3D_SYNC2D_TO_CPU         1u
#define G7_3D_SYNC2D_FROM_CPU       2u

/* Canonical built-in FFP SHA-256 tag (non-zero, passes g7_3d_validate_set_shader).
 * Guests requesting fixed-function set G7_3D_SHADER_FLAG_FFP and any non-zero
 * hash (e.g., this well-known tag). */
#define G7_3D_FFP_TAG_BYTE          0xFFu

/* ---- Host Metal Render3D Engine C API ----------------------------------- */

typedef int (*g7_r3d_guest_read_fn)(void *ctx, uint64_t gpa, void *dst, uint32_t bytes);
typedef int (*g7_r3d_guest_write_fn)(void *ctx, uint64_t gpa, const void *src, uint32_t bytes);
typedef int (*g7_r3d_sync_2d_fn)(void *ctx, uint32_t surf_id, uint32_t dir);

typedef struct g7_r3d_host_ops {
    void                 *ctx;
    g7_r3d_guest_read_fn  guest_read;
    g7_r3d_guest_write_fn guest_write;
    g7_r3d_sync_2d_fn     sync_2d_surface; /* Optional accel2d coherency hook */
} g7_r3d_host_ops;

typedef struct g7_r3d_metal_stats {
    uint32_t initialized;
    uint32_t caps;
    uint32_t status;
    uint32_t last_err;
    uint32_t batch_count;
    uint32_t draw_count;
    uint32_t fault_count;
    uint32_t completed_seq;
    uint64_t gpu_us;

    uint32_t shader_cache_hits;
    uint32_t shader_cache_misses;
    uint32_t shader_cache_entries;
    uint32_t shader_cache_evictions;
    uint32_t pso_cache_hits;
    uint32_t pso_cache_misses;
    uint32_t pso_cache_entries;
    uint32_t dss_cache_entries;
    uint32_t sampler_cache_entries;

    uint32_t supports_bc_compression;
    uint32_t bc_hw_uploads;
    uint32_t bc_sw_uploads;
    uint32_t depth24_stencil8_supported;
    uint32_t active_buffers;
    uint32_t active_textures;
    uint32_t active_rts;
    uint32_t active_ds;

    char     device_name[128];
} g7_r3d_metal_stats;

typedef struct g7_r3d_ctx g7_r3d_ctx;

/* Create/init a Metal 3D context.
 * mtl_device_ptr / mtl_queue_ptr may be NULL to use the default Metal device,
 * or bridged (void *)id<MTLDevice> / id<MTLCommandQueue> to share with metal.m.
 * shader_path may be NULL to search "g7_render3d.metal" / relative paths. */
g7_r3d_ctx *g7_r3d_metal_create(void *mtl_device_ptr,
                                void *mtl_queue_ptr,
                                const char *shader_path,
                                const g7_r3d_host_ops *host_ops,
                                uint32_t *err_out);

/* Destroy and release all Metal objects. */
void g7_r3d_metal_destroy(g7_r3d_ctx *ctx);

/* Reset all guest resources, state, faults, and counters (BAR2 RESET). */
uint32_t g7_r3d_metal_reset(g7_r3d_ctx *ctx);

/* Execute a validated Render3D v2 ('G7D3') command buffer snapshot.
 * Returns G7_3D_OK on success or G7_3D_ERR_* on failure (fail-closed). */
uint32_t g7_r3d_metal_submit_batch(g7_r3d_ctx *ctx,
                                   const void *batch_data,
                                   uint32_t batch_bytes,
                                   uint32_t expected_seq);

/* Query live capabilities bitmask (BAR2 +0x648). */
uint32_t g7_r3d_metal_get_caps(const g7_r3d_ctx *ctx);

/* Query live telemetry & cache statistics. */
void g7_r3d_metal_get_stats(const g7_r3d_ctx *ctx, g7_r3d_metal_stats *out);

/* Host float32 <-> IEEE-754 bit helpers (host-only, outside freestanding ABI). */
static inline uint32_t g7_3d_f32_to_bits(float v)
{
    union { float f; uint32_t u; } x;
    x.f = v;
    return x.u;
}

static inline float g7_3d_bits_to_f32(uint32_t bits)
{
    union { float f; uint32_t u; } x;
    x.u = bits;
    return x.f;
}

#if defined(__cplusplus)
}
#endif

#endif /* G7_RENDER3D_METAL_H */
