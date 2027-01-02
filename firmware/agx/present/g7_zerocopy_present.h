/* SPDX-License-Identifier: MIT */
#ifndef G7_ZEROCOPY_PRESENT_H
#define G7_ZEROCOPY_PRESENT_H

/*
 * Freestanding ARM64 G15C zero-copy scanout coordinator between accel2d
 * (64 MiB GPU surface pool inside VM_present) and VM_present's 30-bit panel
 * conversion compute shader (g7_present).
 *
 * Design contract:
 *   - Strict freestanding C11: zero libc calls, zero FP/SIMD, zero _fltused,
 *     zero __chkstk, zero dynamic allocation.
 *   - When accel2d holds an up-to-date, retired, GPU-resident primary surface
 *     matching the active scanout GPA, DISPI pan/byte offset, dimensions,
 *     stride, and 32-bpp XRGB8/BGRA8 format with zero pending guest CPU BAR0
 *     writes, VM_present binds slot->gpu_va directly into the 64-byte
 *     g7_zc_present_uniform descriptor block (eliminating GPU->CPU readback
 *     and CPU->GPU re-upload).
 *   - Protects the active primary slot from accel2d LRU eviction and
 *     unregistration while a present compute dispatch is in flight.
 *   - Falls back atomically to G7_ZC_PRESENT_SRC_FALLBACK_VA (0x50_0000_0000)
 *     whenever guest CPU touches BAR0, geometry/stride/DISPI offset changes,
 *     format is non-32bpp, primary is evicted, fence ordering fails, or
 *     accel2d is inactive/faulted.
 */

#include <stddef.h>
#include <stdint.h>

#include "g7_present.h"

#if defined(__cplusplus)
extern "C" {
#endif

/* Capability bit advertised in BAR2 +0x614 (G7_2D_REG_CAPS) once zero-copy
 * scanout is active. Disjoint from G7_2D_CAP_{BLT,QUAD2D,BLUR8,SYNC} (0..3),
 * version bits (8..15), and backend bits (16..17). */
#ifndef G7_2D_CAP_ZEROCOPY_SCANOUT
#define G7_2D_CAP_ZEROCOPY_SCANOUT     (1u << 4)
#endif

/* Fixed VM_present 42/42 GPU virtual address layout shared with g7_present
 * and g7_2d_submit. */
#define G7_ZC_PAGE_SIZE                UINT64_C(0x4000)        /* 16 KiB UAT granule */
#define G7_ZC_ZERO_PAGE_VA             UINT64_C(0x100000000)   /* Unmapped guard VA */
#define G7_ZC_PRESENT_PARAMS_VA        UINT64_C(0x4000000000)  /* 16 KiB uniform page */
#define G7_ZC_PRESENT_CDM_VA           UINT64_C(0x4000100000)  /* 16 KiB CDM page */
#define G7_ZC_PRESENT_GOP_DST_VA       UINT64_C(0x4600000000)  /* <= 36 MiB direct GOP VA */
#define G7_ZC_PRESENT_SRC_FALLBACK_VA  UINT64_C(0x5000000000)  /* 36 MiB CPU staging VA */
#define G7_ZC_PRESENT_SRC_FALLBACK_SZ  UINT64_C(0x02400000)
#define G7_ZC_PRESENT_DST_VA           UINT64_C(0x6000000000)  /* 36 MiB 30-bit dst VA */
#define G7_ZC_PRESENT_DST_SZ           (UINT64_C(4) * 4096u * 2304u)
#define G7_ZC_POOL_VA_BASE             UINT64_C(0x4204000000)  /* accel2d 128 MiB pool */
#define G7_ZC_POOL_VA_SIZE             UINT64_C(0x08000000)
#define G7_ZC_POOL_PAGES               UINT32_C(8192)
#define G7_ZC_CDM_BARRIER_STRONG_WIDE  UINT32_C(0x600215fe)

/* Surface / scanout geometry caps matching g7_present_submit & accel2d_abi. */
#define G7_ZC_MAX_PRIMARY_SLOTS        4u
#define G7_ZC_MAX_SRC_WIDTH            UINT32_C(4096)
#define G7_ZC_MAX_SRC_HEIGHT           UINT32_C(2304)
#define G7_ZC_MAX_SRC_PITCH_PX         UINT32_C(4096)
#define G7_ZC_MAX_DST_PITCH_PX         UINT32_C(4096)
#define G7_ZC_MAX_DST_HEIGHT           UINT32_C(2304)
#define G7_ZC_MAX_SURF_BYTES           UINT64_C(0x02000000)

/* Supported 32-bpp primary pixel formats (matching G7_2D_FMT_* in accel2d_abi.h).
 * G7_ZC_FMT_ANY_32BPP_BGRX is query-only (for VBE 32-bpp scanout, which accepts
 * either X8R8G8B8 or A8R8G8B8 since 30-bit conversion ignores bits [31:24]). */
#define G7_ZC_FMT_X8R8G8B8             UINT32_C(1)
#define G7_ZC_FMT_A8R8G8B8             UINT32_C(2)
#define G7_ZC_FMT_ANY_32BPP_BGRX       UINT32_C(3)

/* Uniform descriptor flags at struct g7_zc_present_uniform +0x38. */
#define G7_ZC_UNIFORM_FLAG_ZEROCOPY     (UINT32_C(1) << 0)
#define G7_ZC_UNIFORM_FLAG_PRE_BARRIER  (UINT32_C(1) << 1)
#define G7_ZC_UNIFORM_FLAG_PADDED_PITCH (UINT32_C(1) << 2)
#define G7_ZC_UNIFORM_FLAG_CLAMPED_BAND (UINT32_C(1) << 3)
#define G7_ZC_UNIFORM_FLAG_DIRECT_GOP   (UINT32_C(1) << 4)

enum g7_zc_result {
    G7_ZC_OK              =  0,
    G7_ZC_ERR_ARGUMENT    = -1,
    G7_ZC_ERR_STATE       = -2,
    G7_ZC_ERR_FAULTED     = -3,
    G7_ZC_ERR_BOUNDS      = -4,
    G7_ZC_ERR_INVALID_VA  = -5,
    G7_ZC_ERR_NOT_FOUND   = -6,
    G7_ZC_ERR_PINNED      = -7,
    G7_ZC_ERR_STALE_EPOCH = -8,
    G7_ZC_ERR_SUBMIT      = -9,
    G7_ZC_ERR_VERIFY      = -10,
    G7_ZC_ERR_BARRIER     = -11
};

enum g7_zc_source_reason {
    G7_ZC_SRC_GPU_ZEROCOPY        =  0,
    G7_ZC_SRC_FB_DISABLED         =  1,
    G7_ZC_SRC_FB_FAULTED          =  2,
    G7_ZC_SRC_FB_NO_PRIMARY       =  3,
    G7_ZC_SRC_FB_CPU_DIRTY        =  4,
    G7_ZC_SRC_FB_GPU_NOT_CLEAN    =  5,
    G7_ZC_SRC_FB_GEOM_MISMATCH    =  6,
    G7_ZC_SRC_FB_OFFSET_MISMATCH  =  7,
    G7_ZC_SRC_FB_VA_INVALID       =  8,
    G7_ZC_SRC_FB_FORMAT_UNSUPPORTED = 9,
    G7_ZC_SRC_FB_BOUNDS           = 10,
    G7_ZC_SRC_FB_PIN_CONFLICT     = 11,
    G7_ZC_SRC_FB_BARRIER_FAILED   = 12,
    G7_ZC_SRC_FB_EPOCH_MISMATCH   = 13,
    G7_ZC_SRC_REASON_COUNT        = 14
};

/* 64-byte GPU uniform/descriptor block staged at G7_ZC_PRESENT_PARAMS_VA.
 * Bytes +0x00..+0x27 are ABI-identical to struct g7_present (40 bytes).
 * Bytes +0x28..+0x3F bind src_gpu_va (slot->gpu_va or fallback 0x50_0000_0000)
 * and dst_gpu_va (0x60_0000_0000) directly inside a single 64-byte cache line. */
struct g7_zc_present_uniform {
    struct g7_present base;         /* +0x00..+0x27 (40 B) */
    uint64_t          src_gpu_va;   /* +0x28..+0x2F ( 8 B) */
    uint64_t          dst_gpu_va;   /* +0x30..+0x37 ( 8 B) */
    uint32_t          flags;        /* +0x38..+0x3B ( 4 B) */
    uint32_t          source_epoch; /* +0x3C..+0x3F ( 4 B) */
};
_Static_assert(sizeof(struct g7_zc_present_uniform) == 64u,
               "g7_zc_present_uniform must be exactly 64 bytes");
_Static_assert(offsetof(struct g7_zc_present_uniform, src_gpu_va) == 40u,
               "src_gpu_va must follow 40-byte struct g7_present at +0x28");
_Static_assert(offsetof(struct g7_zc_present_uniform, dst_gpu_va) == 48u,
               "dst_gpu_va must sit at +0x30");
_Static_assert(offsetof(struct g7_zc_present_uniform, flags) == 56u,
               "flags must sit at +0x38");

/* Primary VRAM surface binding descriptor passed by accel2d when a primary
 * surface becomes resident in the 64 MiB GPU pool. */
struct g7_zc_primary_bind_desc {
    uint32_t surf_id;         /* Non-zero accel2d surface handle */
    uint32_t slot_index;      /* accel2d surface table index (0..63) */
    uint64_t primary_gpa;     /* Guest physical base address of BAR0/LFB */
    uint32_t byte_offset;     /* Byte offset inside BAR0 VRAM */
    uint32_t width;           /* Surface width in pixels */
    uint32_t height;          /* Surface height in pixels (incl. odd heights like 1117) */
    uint32_t pitch_bytes;     /* Row stride in bytes (>= width*4, 4-byte aligned) */
    uint32_t format;          /* G7_ZC_FMT_X8R8G8B8 or G7_ZC_FMT_A8R8G8B8 */
    uint64_t gpu_va;          /* Resident GPU VA inside [G7_ZC_POOL_VA_BASE, +64 MiB) */
    uint64_t pool_pa;         /* Backing physical address (optional, 0 if opaque) */
    void    *pool_cpu_ptr;    /* CPU alias of pool slot (optional, for spot verify) */
    uint32_t pool_page_start; /* Starting 16 KiB page inside 64 MiB pool */
    uint32_t pool_page_count; /* Resident 16 KiB pages covering height * pitch_bytes */
};

struct g7_zc_primary_slot {
    uint8_t  in_use;
    uint8_t  resident;
    uint8_t  cpu_dirty;
    uint8_t  gpu_clean;
    uint32_t surf_id;
    uint32_t slot_index;
    uint32_t byte_offset;
    uint32_t width;
    uint32_t height;
    uint32_t pitch_bytes;
    uint32_t format;
    uint32_t pool_page_start;
    uint32_t pool_page_count;
    uint32_t pin_count;
    uint64_t primary_gpa;
    uint64_t surf_bytes;
    uint64_t gpu_va;
    uint64_t pool_pa;
    void    *pool_cpu_ptr;
    uint64_t cpu_dirty_epoch;
    uint64_t gpu_clean_epoch;
    uint64_t gpu_gen_epoch;
    uint64_t gpu_fence_seq;
};

/* Scanout query supplied by VM_present / G7PresentFrame on each Present. */
struct g7_zc_scanout_query {
    uint64_t primary_gpa;        /* Guest BAR0/LFB base GPA */
    uint32_t width;              /* Active scanout width in pixels */
    uint32_t height;             /* Active scanout height in pixels */
    uint32_t pitch_bytes;        /* Active scanout stride in bytes */
    uint32_t format;             /* Active pixel format (G7_ZC_FMT_*) */
    uint32_t bpp;                /* Active VBE bpp (must be 32 for zero-copy) */
    uint32_t vbe_enabled;        /* Nonzero when VBE LFB is enabled */
    uint32_t virt_width;         /* DISPI BgaRegs[6] virtual width in px (0 => pitch/4) */
    uint32_t dispi_x_offset;     /* DISPI BgaRegs[8] X pan offset in pixels */
    uint32_t dispi_y_offset;     /* DISPI BgaRegs[9] Y pan offset in rows */
    uint32_t explicit_byte_off;  /* Direct VRAM byte offset when DISPI X/Y are 0 */
    uint64_t expected_gen_epoch; /* Optional exact gpu_gen_epoch check (0 = any clean) */
};

/* Result of g7_zc_resolve_source(). */
struct g7_zc_resolved_source {
    uint32_t eligible;           /* 1 = use GPU zero-copy, 0 = fall back to CPU */
    uint32_t reason;             /* enum g7_zc_source_reason */
    uint32_t surf_id;
    uint32_t slot_index;
    uint32_t primary_table_idx;
    uint32_t src_pitch_px;       /* Validated pixel pitch (pitch_bytes >> 2) */
    uint32_t pitch_bytes;
    uint32_t effective_byte_off;
    uint64_t gpu_va;             /* Bound slot->gpu_va (or G7_ZC_PRESENT_SRC_FALLBACK_VA) */
    uint64_t pool_pa;            /* Backing physical address in Arena 1 (0 if opaque) */
    uint32_t pool_page_start;    /* Starting 16 KiB page inside 128 MiB pool */
    uint32_t reserved_pad;
    uint64_t gpu_backing_bytes;  /* pool_page_count * G7_ZC_PAGE_SIZE */
    uint64_t gpu_fence_seq;      /* Producer accel2d fence sequence to order against */
    uint64_t gpu_gen_epoch;      /* Monotone GPU clean generation epoch */
    void    *pool_cpu_ptr;       /* Optional CPU alias for targeted spot verification */
};

/* Hardware/backend operations provided by the host or UEFI presenter. */
struct g7_zc_present_ops {
    void *context;

    /* Optional liveness probe for accel2d (return nonzero if healthy). */
    int (*is_accel2d_healthy)(void *ctx);

    /* Optional pin/unpin callback into accel2d's LRU pool allocator.
     * pin != 0 pins surf_id against eviction; pin == 0 releases the pin.
     * Return 0 on success, nonzero if the slot cannot be pinned. */
    int (*pin_accel2d_slot)(void *ctx, uint32_t surf_id, uint32_t pin);

    /* Optional GPU fence / barrier synchronization hook ensuring accel2d
     * writes up through required_fence_seq are globally visible on q_cp
     * before VM_present reads slot->gpu_va. Return 0 on success with
     * *observed_fence_out >= required_fence_seq. */
    int (*wait_accel2d_fence)(void *ctx,
                              uint64_t required_fence_seq,
                              uint64_t *observed_fence_out);

    /* Required compute dispatch hook: writes the 64-byte uniform block to
     * G7_ZC_PRESENT_PARAMS_VA, stages cpu_source into G7_ZC_PRESENT_SRC_FALLBACK_VA
     * ONLY when cpu_source != NULL (fallback path), dispatches g7_present,
     * waits for hardware retirement, and publishes *result_out.
     * Return 0 on success, negative on hardware/submit error. */
    int (*submit_present_gpu)(void *ctx,
                              const struct g7_zc_present_uniform *uniform,
                              const uint32_t *cpu_source,
                              uint32_t **result_out);
};

struct g7_zc_present_request {
    struct g7_zc_scanout_query query;
    uint32_t        panel_w;
    uint32_t        panel_h;
    uint32_t        panel_stride_px;
    size_t          dst_bytes;
    uint32_t        dirty_first_row; /* inclusive source row */
    uint32_t        dirty_end_row;   /* exclusive source row (clamped to height) */
    const uint32_t *cpu_source;      /* Guest/snapshot CPU source for fallback */
    uint32_t        cpu_pitch_px;    /* Pitch in pixels of cpu_source (0 => pitch/4) */
    size_t          cpu_src_bytes;   /* Valid byte length of cpu_source */
    uint64_t        dst_gpu_va;      /* 0 or G7_ZC_PRESENT_DST_VA, or G7_ZC_PRESENT_GOP_DST_VA */
};

struct g7_zc_present_outcome {
    uint32_t used_zerocopy;          /* 1 = zero-copy GPU path, 0 = CPU fallback */
    uint32_t used_direct_gop;        /* 1 = wrote directly to G7_ZC_PRESENT_GOP_DST_VA */
    uint32_t reason;                 /* enum g7_zc_source_reason */
    uint32_t bound_surf_id;
    uint32_t clamped_first_row;
    uint32_t clamped_end_row;
    uint32_t band_was_clamped;
    uint64_t bytes_saved_this_frame;
    uint64_t fence_seq_waited;
    struct g7_zc_present_uniform uniform;
    uint32_t *result_pixels;
    void     *pool_cpu_ptr;
};

struct g7_zc_stats {
    uint64_t zc_frames;
    uint64_t direct_gop_frames;
    uint64_t cpu_fallback_frames;
    uint64_t bytes_saved;
    uint64_t readback_bytes_saved;
    uint64_t upload_bytes_saved;
    uint64_t barrier_waits;
    uint64_t cpu_dirty_events;
    uint64_t gpu_clean_events;
    uint64_t evictions_blocked;
    uint64_t pin_conflicts;
    uint64_t dirty_band_clamps;
    uint64_t faults;
    uint64_t reason_counts[G7_ZC_SRC_REASON_COUNT];
};

/* Coordinator state (place in static .bss; never on a small UEFI stack). */
struct g7_zc_state {
    uint8_t  initialized;
    uint8_t  enabled;
    uint8_t  faulted;
    uint8_t  pad[5];
    uint64_t cpu_write_epoch;
    uint64_t gpu_gen_counter;
    struct g7_zc_primary_slot slots[G7_ZC_MAX_PRIMARY_SLOTS];
    struct g7_zc_stats stats;
};

/* Initialize / reset coordinator state. Pass enabled=1 to permit zero-copy. */
int g7_zc_init(struct g7_zc_state *ctx, uint32_t enabled);
void g7_zc_reset(struct g7_zc_state *ctx);
void g7_zc_set_enabled(struct g7_zc_state *ctx, uint32_t enabled);

/* Terminal fault isolation latch. Once faulted, zero-copy is refused until
 * explicit g7_zc_init() on a fresh session. */
void g7_zc_mark_faulted(struct g7_zc_state *ctx);
int  g7_zc_is_faulted(const struct g7_zc_state *ctx);

/* Register or update a GPU-resident primary VRAM surface slot.
 * Newly bound slots start cpu_dirty=1, gpu_clean=0 until accel2d retires a
 * clean GPU write via g7_zc_primary_mark_gpu_clean(). Refuses invalid GPU VAs,
 * pool bounds violations, or rebinding a currently pinned slot. */
int g7_zc_primary_bind(struct g7_zc_state *ctx,
                       const struct g7_zc_primary_bind_desc *desc);

/* Notify coordinator that guest CPU wrote BAR0 over [dirty_gpa, +dirty_bytes),
 * or pass dirty_bytes == 0 for a wildcard invalidation (mode switch / text
 * screen / G7_2D_SYNC_FROM_CPU). Returns the updated global cpu_write_epoch. */
uint64_t g7_zc_primary_mark_cpu_dirty(struct g7_zc_state *ctx,
                                      uint64_t dirty_gpa,
                                      uint64_t dirty_bytes);

/* Mark a specific bound primary surf_id CPU-dirty (e.g., G7_2D_SYNC_FROM_CPU). */
int g7_zc_primary_mark_surf_cpu_dirty(struct g7_zc_state *ctx, uint32_t surf_id);

/* Snapshot a bound slot's current cpu_dirty_epoch before executing an accel2d
 * batch so concurrent CPU BAR0 writes are detected at promotion time. */
int g7_zc_primary_get_cpu_epoch(const struct g7_zc_state *ctx,
                                uint32_t surf_id,
                                uint64_t *cpu_epoch_out);

/* Promote a resident primary slot to GPU-clean after accel2d retires fence_seq
 * on q_cp. If expected_cpu_epoch != 0 and differs from the slot's current
 * cpu_dirty_epoch (CPU touched BAR0 during batch), returns G7_ZC_ERR_STALE_EPOCH
 * and leaves the slot CPU-dirty. */
int g7_zc_primary_mark_gpu_clean(struct g7_zc_state *ctx,
                                 uint32_t surf_id,
                                 uint64_t gpu_fence_seq,
                                 uint64_t expected_cpu_epoch);

/* Eviction / unregister protection against accel2d LRU reclamation while a
 * VM_present dispatch is reading slot->gpu_va. */
int g7_zc_primary_is_pinned(const struct g7_zc_state *ctx, uint32_t surf_id);
int g7_zc_primary_can_evict(const struct g7_zc_state *ctx, uint32_t surf_id);
int g7_zc_primary_evict_notify(struct g7_zc_state *ctx, uint32_t surf_id);

/* Resolve whether the active scanout query can bind a GPU-resident primary
 * slot directly (out->eligible == 1) or must fall back to the CPU staging
 * buffer (out->eligible == 0 with exact enum g7_zc_source_reason). */
int g7_zc_resolve_source(const struct g7_zc_state *ctx,
                         const struct g7_zc_scanout_query *query,
                         struct g7_zc_resolved_source *out);

/* Clamp a source dirty band [first_row, end_row) safely to [0, src_height]
 * (handles odd heights such as 1728x1117 and tile-rounded dirty rects). */
int g7_zc_clamp_dirty_band(uint32_t src_height,
                           uint32_t first_row,
                           uint32_t end_row,
                           uint32_t *clamped_first_out,
                           uint32_t *clamped_end_out,
                           uint32_t *was_clamped_out);

/* End-to-end zero-copy or atomic CPU-fallback frame submission helper:
 * clamps dirty band, resolves active primary slot, pins against LRU eviction,
 * waits for accel2d -> VM_present fence ordering, populates the 64-byte
 * uniform/descriptor table, submits to VM_present, unpins unconditionally,
 * and updates telemetry counters. */
int g7_zc_present_submit_frame(struct g7_zc_state *ctx,
                               const struct g7_zc_present_ops *ops,
                               const struct g7_zc_present_request *req,
                               struct g7_zc_present_outcome *out);

/* Explicit little-endian serializer for the 64-byte uniform DMA page. */
void g7_zc_encode_uniform(const struct g7_zc_present_uniform *u, uint8_t out[64]);

/* Pure-integer reference XRGB8888/BGRA8 -> 30-bit Apple Display packer. */
static inline uint32_t g7_zc_pack30_xrgb(uint32_t xrgb)
{
    return UINT32_C(0xc0000000) |
           ((xrgb & UINT32_C(0x00ff0000)) << 6) |
           ((xrgb & UINT32_C(0x0000ff00)) << 4) |
           ((xrgb & UINT32_C(0x000000ff)) << 2);
}

/* Targeted spot verification of GPU 30-bit output against source pixels
 * (validates corners, edges, center, and rotating interior samples without
 * full-frame readback). Optional invalidate_line hook invalidates a single
 * 64-byte cache line on non-snooping ARM64 before reading src_pixels. */
int g7_zc_verify_spot_pixels(const struct g7_present *params,
                             const uint32_t *src_pixels,
                             const uint32_t *dst_pixels,
                             uint32_t spot_cursor,
                             void (*invalidate_line)(void *ctx, const void *addr),
                             void *inv_ctx,
                             uint32_t *bad_x_out,
                             uint32_t *bad_y_out,
                             uint32_t *want_out,
                             uint32_t *got_out);

void g7_zc_get_stats(const struct g7_zc_state *ctx, struct g7_zc_stats *out);

#if defined(__cplusplus)
}
#endif

#endif /* G7_ZEROCOPY_PRESENT_H */
