/* SPDX-License-Identifier: MIT */
#ifndef G7_2D_SUBMIT_H
#define G7_2D_SUBMIT_H

/*
 * Freestanding ARM64 G15C (J516c / T6031 / M3 Max / 26B123 & 26C60) native
 * multi-op 2D/Quad/Blur8 compute submitter attached to VM_present's q_cp.
 *
 * Zero float/double, zero _fltused, zero __chkstk, zero stur qN.
 * Manages a 64 MiB 16 KiB-aligned GPU surface cache + 16 MiB scratch staging
 * buffer with explicit non-snooping ARM64 dc cvac / dc ivac coherency,
 * per-dispatch patchable IOTO programs, and 64 KiB HAL200 CDM streams with
 * 0x600215fe strong-wide hazard barriers and 0x40000000 termination.
 */

#include <stddef.h>
#include <stdint.h>

#include "agxw_agx3_boot.h"
#include "agxw_agx3_job.h"
#include "g7_present_submit.h"

#ifndef G7_2D_NO_FLOAT
#define G7_2D_NO_FLOAT 1
#endif
#include "accel2d_abi.h"

#if defined(__cplusplus)
extern "C" {
#endif

#ifndef G7_2D_CAP_RAM_STATUS
#define G7_2D_CAP_RAM_STATUS  (1u << 6)
#endif
#ifndef G7_2D_RAM_STATUS_OFF
#define G7_2D_RAM_STATUS_OFF  0xFF00u
#endif

/* Private allocator roles for ops->allocate (never exposed to guest or AGX). */
#define G7_2D_MEM_POOL      UINT32_C(0x47373250) /* "G72P": 128 MiB cached GPU surface pool */
#define G7_2D_MEM_SCRATCH   UINT32_C(0x47373253) /* "G72S":  32 MiB GPU scratch slot */

/* Fixed GPU VA spans inside VM_present's 42/42 user UAT (strictly disjoint from
 * g7_present's 0x40..0x60 / 0x100_0000_0000 / 0x100_0010_0000, Render3D at
 * 0x44_0000_0000, G7P_GOP_DST_VA at 0x46_0000_0000, and KMD holes). */
#define G7_2D_DESC_VA       UINT64_C(0x4200000000) /* 256 KiB (512 * 512B), GPU-RO */
#define G7_2D_DESC_SIZE     UINT64_C(0x00040000)
#define G7_2D_CDM_VA        UINT64_C(0x4200100000) /*  64 KiB multi-op HAL200 CDM, GPU-RO */
#define G7_2D_CDM_SIZE      UINT64_C(0x00010000)
#define G7_2D_SCRATCH_VA    UINT64_C(0x4201000000) /*  32 MiB staging slot, GPU-RW */
#define G7_2D_SCRATCH_SIZE  UINT64_C(0x02000000)
#define G7_2D_POOL_VA       UINT64_C(0x4204000000) /* 128 MiB surface pool, GPU-RW */
#define G7_2D_POOL_SIZE     UINT64_C(0x08000000)
#define G7_2D_USC_CODE_VA   UINT64_C(0x10000200000) /*  64 KiB AGX3B shader containers, GPU-RO */
#define G7_2D_USC_CODE_SIZE UINT64_C(0x00010000)
#define G7_2D_IOTO_VA       UINT64_C(0x10000300000) /* 128 KiB (512 * 256B IOTO), GPU-RO */
#define G7_2D_IOTO_SIZE     UINT64_C(0x00020000)

/* Guest memory backing transfer callback (supplied by host/firmware caller):
 *   to_gpu != 0: copy height*pitch bytes from guest backing -> gpu_cpu_buf
 *   to_gpu == 0: copy height*pitch bytes from gpu_cpu_buf   -> guest backing
 * Returns 0 on success, nonzero on guest translation/bounds error. */
typedef int (*g7_2d_guest_copy_fn)(void *ctx,
                                   uint32_t seg,
                                   uint32_t vram_or_byte_off,
                                   const uint32_t *pfns,
                                   uint32_t pfn_count,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t pitch,
                                   void *gpu_cpu_buf,
                                   uint32_t to_gpu);

struct g7_2d_guest_ops {
    void               *context;
    g7_2d_guest_copy_fn copy_surface;
};

/* Optional zero-copy primary scanout callbacks registered by the presenter
 * host (NULL callbacks disable zero-copy notifications with zero overhead). */
struct g7_2d_zc_hooks {
    void *context;

    /* Return nonzero if surf_id may be evicted or moved during idle pool
     * compaction, or 0 while VM_present has surf_id pinned for scanout. */
    int (*can_evict_slot)(void *ctx, uint32_t surf_id);

    /* Invoked when a G7_2D_SEG_VRAM surface becomes resident (or relocates
     * during idle pool compaction) in the 64 MiB GPU surface pool. */
    void (*on_vram_resident)(void *ctx,
                             uint32_t surf_id,
                             uint32_t slot_index,
                             uint32_t vram_byte_offset,
                             uint32_t width,
                             uint32_t height,
                             uint32_t pitch_bytes,
                             uint32_t format,
                             uint64_t gpu_va,
                             uint64_t pool_pa,
                             void *pool_cpu_ptr,
                             uint32_t pool_page_start,
                             uint32_t pool_page_count);

    /* Invoked when a resident G7_2D_SEG_VRAM surface is evicted, unregistered,
     * or invalidated due to a backing geometry change. */
    void (*on_vram_evicted)(void *ctx, uint32_t surf_id);
};

struct g7_2d_submit_status {
    uint32_t initialized;
    uint32_t closed;
    uint32_t faulted;
    uint32_t context;
    uint32_t verified_pages;
    uint32_t batches;
    uint32_t ops;
    uint32_t blt_ops;
    uint32_t quad_ops;
    uint32_t blur_ops;
    uint32_t sync_ops;
    uint32_t faults;
    uint32_t dispatches;
    uint32_t barriers;
    uint32_t staging_copies;
    uint32_t uploads;
    uint32_t readbacks;
    uint32_t evictions;
    uint32_t resident_surfaces;
    uint32_t pool_pages_used;
    uint32_t last_err;       /* G7_2D_ERR_* */
    int32_t  last_upstream_status;
    uint32_t last_seq;
    uint32_t last_cdm_bytes;
    uint64_t last_tag;
    uint64_t last_elapsed_us;
    uint64_t total_elapsed_us;
};

/* Attach the 2D compute engine to an already-open VM_present session.
 * Allocates all 6 private DMA arenas, checks pairwise disjointness against
 * firmware carveouts and shared_job spans, maps them into VM_present's 42/42
 * user UAT (9 mapping records, 4 new L3 tables), installs g7_2d_shaders.h,
 * verifies every mapped page and unmapped guard page, and cleans+invalidates
 * the cached surface pool. Returns 0 (G7_2D_OK) or positive G7_2D_ERR_*. */
uint32_t g7_2d_open(const struct g7_present_vm_handles *vm,
                    const struct agxw_g17_job_ops *ops,
                    const struct g7_2d_guest_ops *guest_ops);

/* Convenience wrapper calling g7_present_get_vm_handles() then g7_2d_open(). */
uint32_t g7_2d_open_from_present(const struct agxw_g17_job_ops *ops,
                                 const struct g7_2d_guest_ops *guest_ops);

/* Validate and synchronously execute one 64 KiB guest descriptor page batch on
 * VM_present's q_cp. Performs atomic pre-validation of header, surface table,
 * and every op BEFORE mutating GPU pool state or kicking hardware.
 * Returns G7_2D_OK (0) on success or G7_2D_ERR_* on refusal/fault. */
uint32_t g7_2d_submit_batch(const void *desc_page, uint32_t desc_bytes);

/* Execute a G7_2D_SYNC_* lifecycle/coherency operation:
 *   G7_2D_SYNC_TO_CPU     (sync_arg = surf_id)
 *   G7_2D_SYNC_FROM_CPU   (sync_arg = surf_id)
 *   G7_2D_SYNC_UNREGISTER (sync_arg = surf_id)
 *   G7_2D_SYNC_FLUSH_ALL  (sync_arg ignored)
 *   G7_2D_SYNC_REGISTER   (desc_page/desc_bytes registers surfaces with 0 ops) */
uint32_t g7_2d_sync(uint32_t sync_op, uint32_t sync_arg,
                    const void *desc_page, uint32_t desc_bytes);

/* Idempotent teardown before parent g7_agx_stop(). Retains DMA/UAT mappings. */
void g7_2d_close(void);

void g7_2d_submit_get_status(struct g7_2d_submit_status *out);

/* Register or clear optional zero-copy primary scanout callbacks. */
void g7_2d_set_zc_hooks(const struct g7_2d_zc_hooks *hooks);

/* Pin (pin != 0) or unpin (pin == 0) a resident surface slot against LRU
 * eviction and pool compaction while VM_present reads its GPU VA.
 * Returns 0 on success, negative on error or non-resident slot. */
int g7_2d_pin_slot(uint32_t surf_id, uint32_t pin);

/* Confirm accel2d's retired compute fence on VM_present's q_cp has reached
 * required_fence_seq with zero in-flight work. Returns 0 on success. */
int g7_2d_wait_fence(uint64_t required_fence_seq, uint64_t *observed_out);

/* Return 1 if accel2d is open, active, and not faulted; 0 otherwise. */
int g7_2d_is_healthy(void);

/* Return the monotonic retired GPU batch fence sequence (0 before first batch). */
uint64_t g7_2d_last_fence_seq(void);

/* Copy up to max_out resident G7_2D_SEG_VRAM destination surf_ids written by
 * the most recently retired GPU batch and return the count copied. */
uint32_t g7_2d_get_last_vram_dsts(uint32_t *surf_ids_out,
                                  uint32_t max_out,
                                  uint64_t *fence_seq_out);

/* Query (and optionally clear when consume != 0) the accumulated vertical
 * dirty source row span [min_y, max_y) written by retired GPU batches to
 * resident surface surf_id. Returns 0 when a valid non-empty dirty span is
 * available, or -1 if the surface is unknown/non-resident/empty. */
int g7_2d_get_dirty_rows(uint32_t surf_id,
                         uint32_t *min_y_out,
                         uint32_t *max_y_out,
                         uint32_t consume);

/* Return physical base and size of the 128 MiB 16 KiB-aligned GPU surface
 * pool (Arena 1 for Direct Zero-Copy DCP scanout). Returns 0 on success. */
int g7_2d_get_pool_phys(uint64_t *pa_out, uint64_t *bytes_out);

#ifdef G7P_HOST_TEST_RESET
/* Host-only offline test harness helper; never compiled into UEFI builds. */
void g7_2d_submit_test_reset(void);
#endif

#if defined(__cplusplus)
}
#endif

#endif /* G7_2D_SUBMIT_H */
