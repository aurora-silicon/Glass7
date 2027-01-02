/* SPDX-License-Identifier: MIT */
#ifndef G7_PRESENT_SUBMIT_H
#define G7_PRESENT_SUBMIT_H

/*
 * Freestanding ARM64 G15C (J516c / T6031 / M3 Max / 26B123 & 26C60) native
 * compute dispatch backend for Glass7 desktop presentation.
 *
 * Uses public AuroraSilicon/drivers/AppleAgxWddm/core G15C APIs directly by
 * reference, private retained DMA buffers, and optional guarded RW mapping of
 * the native UEFI GOP scanout buffer at G7P_GOP_DST_VA for direct-to-panel
 * zero-copy presentation. Leaves GPU power lifecycle strictly to the parent.
 */

#include <stddef.h>
#include <stdint.h>

#include "agxw_agx3_boot.h"
#include "agxw_agx3_job.h"
#include "g7_present.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define G7P_SUBMIT_PAGE_SIZE          UINT64_C(0x4000)
#define G7P_SUBMIT_MAX_SRC_WIDTH      UINT32_C(4096)
#define G7P_SUBMIT_MAX_SRC_HEIGHT     UINT32_C(2304)
#define G7P_SUBMIT_MAX_SRC_PITCH      UINT32_C(4096)
#define G7P_SUBMIT_MAX_DST_PITCH      UINT32_C(4096)
#define G7P_SUBMIT_MAX_DST_HEIGHT     UINT32_C(2304)

/* Optional guarded RW GPU VA for direct GPU -> live UEFI GOP scanout. */
#define G7P_GOP_DST_VA                UINT64_C(0x4600000000)

/* Private allocator role, never transmitted to AGX or the guest. */
#define G7P_MEM_READBACK UINT32_C(0x47375242)
#define G7P_READBACK_BYTES (UINT64_C(4) * G7P_SUBMIT_MAX_DST_PITCH * G7P_SUBMIT_MAX_DST_HEIGHT)

/* Bounded wait policy: cold initial startup allows 2.0 s; steady-state submits
 * use a subsecond 500 ms deadline and poll backstop so parent thermal polling
 * stays live and leaves headroom to terminate and power off cleanly. Poll at
 * 10 us for the first 2 ms to avoid 50 us completion quantization on short
 * dispatches, then step at 50 us so counter-stall backstops remain > 500 ms. */
#define G7P_SUBMIT_FAST_POLL_STEP_US  UINT32_C(10)
#define G7P_SUBMIT_FAST_POLL_COUNT    UINT32_C(200)
#define G7P_SUBMIT_POLL_STEP_US       UINT32_C(50)
#define G7P_SUBMIT_STARTUP_TIMEOUT_US UINT64_C(2000000) /* 2.0 s */
#define G7P_SUBMIT_STARTUP_MAX_POLLS  UINT32_C(45000)   /* counter-stall backstop (>2.2 s) */
#define G7P_SUBMIT_NORMAL_TIMEOUT_US  UINT64_C(500000)  /* 500 ms subsecond */
#define G7P_SUBMIT_NORMAL_MAX_POLLS   UINT32_C(12000)   /* counter-stall backstop (~592 ms) */

enum g7_present_submit_result {
    G7P_SUBMIT_OK              =  0,
    G7P_SUBMIT_ERR_ARGUMENT    = -1,
    G7P_SUBMIT_ERR_BOUNDS      = -2,
    G7P_SUBMIT_ERR_STATE       = -3,
    G7P_SUBMIT_ERR_BUSY        = -4,
    G7P_SUBMIT_ERR_BUNDLE      = -5,
    G7P_SUBMIT_ERR_ALLOC       = -6,
    G7P_SUBMIT_ERR_UAT         = -7,
    G7P_SUBMIT_ERR_PUBLISH     = -8,
    G7P_SUBMIT_ERR_JOB_OPEN    = -9,
    G7P_SUBMIT_ERR_INVALID_CMD = -10,
    G7P_SUBMIT_ERR_SUBMIT      = -11,
    G7P_SUBMIT_ERR_TIMEOUT     = -12,
    G7P_SUBMIT_ERR_FAULT       = -13,
    G7P_SUBMIT_ERR_READ_PHYS   = -14
};

struct g7_present_submit_status {
    uint32_t initialized;
    uint32_t closed;
    uint32_t faulted;
    uint32_t context;
    uint32_t verified_pages;
    uint32_t submits;
    uint32_t retirements;
    uint32_t last_generation;
    uint32_t last_polls;
    int32_t  last_error;
    int32_t  last_upstream_status;
    uint64_t last_tag;
    uint64_t ttb0;
    uint64_t ttb1;
    uint64_t last_gpu_start;
    uint64_t last_gpu_end;
    uint64_t last_elapsed_us;
};

struct g7_agx_shared_job;
struct agxw_kernel_uat_mapper;

/* Read-only VM_present handles exported for co-resident compute engines
 * (e.g., g7_2d_submit) sharing VM_present's 42/42 UAT and q_cp compute queue. */
struct g7_present_vm_handles {
    struct agxw_g17_boot          *boot;
    struct agxw_g17_job           *job;
    struct g7_agx_shared_job      *shared;
    struct agxw_kernel_uat_mapper *user_vm;
    uint32_t                       context;
    uint64_t                       ttb0;
    uint64_t                       ttb1;
};

int g7_present_get_vm_handles(struct g7_present_vm_handles *out);
void g7_present_mark_faulted(void);

/* Open the single-shot native G15C compute presentation session on a running
 * J516c boot instance. Allocates all private DMA buffers in strict 16 KiB page
 * multiples through ops->allocate, maps them into a guarded 42/42 user UAT VM,
 * installs g7_present_bundle.h at its fixed VAs, and opens the G15C compute
 * job context. Returns 0 on success or a negative g7_present_submit_result. */
int g7_present_open(struct agxw_g17_boot *boot,
                    const struct agxw_g17_job_ops *ops);

/* Open or attach the native G15C compute presentation session onto a shared
 * single-context G15C job coordinator (combined desktop + triangle profile).
 * Uses its own isolated 42/42 user UAT VM switched safely via TTBAT replace +
 * ASID TLBI so overlapping fixed shader VAs never collide with render. */
int g7_present_open_shared(struct agxw_g17_boot *boot,
                           const struct agxw_g17_job_ops *ops,
                           struct g7_agx_shared_job *shared);

/* Snapshot touched source rows into private GPU DMA, dispatch the G15C compute
 * shader synchronously, wait within bounded deadlines, and verify hardware
 * retirement and request identity before publishing *result. On success returns
 * 0 and sets *result to the private GPU output buffer CPU alias (valid until
 * the next submit). Any runtime/hardware/verification failure is terminal and
 * leaves *result == NULL. */
int g7_present_submit(const struct g7_present *params,
                      const uint32_t *source,
                      uint32_t **result);

/* Map the native UEFI GOP linear framebuffer physical span [phys_base, +bytes)
 * once as GPU-RW at G7P_GOP_DST_VA (0x46_0000_0000) inside VM_present's 42/42
 * user UAT. Rejects misaligned, out-of-range, or overlapping physical spans
 * without faulting the session so callers may fall back to G7P_DST_VA.
 * Idempotent when called again with the exact same (phys_base, bytes). */
int g7_present_submit_map_gop(uint64_t phys_base, uint64_t bytes);

/* Extended 64-byte uniform compute presentation submitter supporting optional
 * zero-copy source GPU VA inside VM_present's 42/42 UAT (e.g., accel2d's
 * 128 MiB surface pool) and optional direct-to-GOP destination G7P_GOP_DST_VA.
 *   - When src_gpu_va == 0 (or src_gpu_va == G7P_SRC_VA with source != NULL):
 *     stages touched rows from source into G7P_SRC_VA (0x50_0000_0000), keeping
 *     100% backward compatibility with the 40-byte struct g7_present prefix.
 *   - When src_gpu_va != 0 and source == NULL: verifies every touched 16 KiB
 *     page of src_gpu_va is mapped inside VM_present's UAT (disjoint from
 *     params/CDM/dst/gop_dst/USC/zero-page) and dispatches directly with zero
 *     CPU copy.
 *   - When dst_gpu_va == G7P_GOP_DST_VA (after g7_present_submit_map_gop):
 *     writes 30-bit pixels directly into the live GOP framebuffer, skips CPU
 *     readback cache invalidation (acquire_rows), and sets *result to the
 *     mapped GOP CPU pointer. */
int g7_present_submit_zc(const struct g7_present *params,
                         uint64_t src_gpu_va,
                         uint64_t dst_gpu_va,
                         uint32_t flags,
                         uint32_t source_epoch,
                         const uint32_t *source,
                         uint32_t **result);

/* Close the presentation session cleanly and idempotently. Retains firmware-
 * visible DMA/UAT mappings and leaves GPU power-off strictly to the parent. */
void g7_present_close(void);

void g7_present_submit_get_status(struct g7_present_submit_status *out);

#ifdef G7P_HOST_TEST_RESET
/* Host-only offline test harness helper; never compiled into UEFI builds. */
void g7_present_submit_test_reset(void);
#endif

#if defined(__cplusplus)
}
#endif

#endif /* G7_PRESENT_SUBMIT_H */
