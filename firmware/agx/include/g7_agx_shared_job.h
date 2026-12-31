/* SPDX-License-Identifier: MIT */
#ifndef G7_AGX_SHARED_JOB_H
#define G7_AGX_SHARED_JOB_H

/*
 * Freestanding ARM64 shared single-context G15C job coordinator for concurrent
 * availability of G15C desktop compute presentation (VM_present) and native
 * G15C triangle rendering (VM_render) on J516c (T6031 / 26B123 & 26C60).
 *
 * Upstream agxw_g15_job.c permits one open struct agxw_g17_job per boot and
 * installs both TA/FS graphics queues and the compute queue on that job.
 * Present and render keep strictly separate 42/42 user UAT address spaces
 * (resolving colliding fixed shader VAs at 0x40_0000_0000, 0x60_0000_0000,
 * and 0x100_0010_0000 without recompiling pinned shader bundles) plus
 * pairwise-disjoint physical DMA spans.
 *
 * All VM handoffs are strictly synchronous, BSP-only, and gated on proven
 * idle retirement, outgoing TTBAT readback, agxw_g15_job_rebind_ex() (once at
 * attach) / agxw_g15_job_handoff_fast() (steady-state), Peterson-locked
 * agxw_g15_boot_replace_context() + ASID TLBI, and incoming TTBAT readback.
 * Any hardware/TTBAT/handoff fault latches terminally across both engines.
 *
 * STACK WARNING:
 *   struct g7_agx_shared_job embeds struct agxw_g17_job; place it strictly in
 *   static .bss, never on a UEFI stack.
 */

#include <stddef.h>
#include <stdint.h>

#include "agxw_agx3_boot.h"
#include "agxw_agx3_job.h"
#include "agxw_kernel_uat.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define G7_AGX_SHARED_ROLE_NONE    UINT32_C(0)
#define G7_AGX_SHARED_ROLE_PRESENT UINT32_C(1)
#define G7_AGX_SHARED_ROLE_RENDER  UINT32_C(2)

#define G7_AGX_SHARED_MAX_SPANS    24u

enum g7_agx_shared_result {
    G7_AGX_SHARED_OK           =  0,
    G7_AGX_SHARED_ERR_ARGUMENT = -1,
    G7_AGX_SHARED_ERR_STATE    = -2,
    G7_AGX_SHARED_ERR_BUSY     = -3,
    G7_AGX_SHARED_ERR_OVERLAP  = -4,
    G7_AGX_SHARED_ERR_REBIND   = -5,
    G7_AGX_SHARED_ERR_PUBLISH  = -6,
    G7_AGX_SHARED_ERR_FAULT    = -7
};

struct g7_agx_shared_span {
    uint64_t  pa;
    uintptr_t cpu;
    uint64_t  size;
    uint32_t  role;
    uint32_t  pad;
};

struct g7_agx_shared_vm {
    uint32_t                       role;
    uint32_t                       context;
    uint64_t                       ttb0;
    uint64_t                       ttb1;
    struct agxw_kernel_uat_mapper *mapper;
    uint8_t                        bound;
    uint8_t                        pad[7];
};

struct g7_agx_shared_job {
    struct agxw_g17_job       job;
    struct agxw_g17_boot     *boot;
    uint32_t                  context;
    uint32_t                  active_role;
    uint32_t                  switches;
    uint32_t                  rebind_count;
    uint32_t                  fast_handoff_count;
    int32_t                   last_error;
    int32_t                   last_upstream_status;
    uint8_t                   opened;
    uint8_t                   busy;
    uint8_t                   faulted;
    uint8_t                   closed;
    struct g7_agx_shared_vm   vms[2];
    struct g7_agx_shared_span spans[G7_AGX_SHARED_MAX_SPANS];
    uint32_t                  span_count;
    uint32_t                  pad_tail;
};

struct g7_agx_shared_job_status {
    uint32_t opened;
    uint32_t busy;
    uint32_t faulted;
    uint32_t closed;
    uint32_t context;
    uint32_t active_role;
    uint32_t present_bound;
    uint32_t render_bound;
    uint32_t switches;
    uint32_t rebind_count;
    uint32_t fast_handoff_count;
    uint32_t handoffs;
    uint32_t span_count;
    int32_t  last_error;
    int32_t  last_upstream_status;
    uint64_t present_ttb0;
    uint64_t present_ttb1;
    uint64_t render_ttb0;
    uint64_t render_ttb1;
};

/* Zero-initialize a static .bss shared job coordinator before first open. */
void g7_agx_shared_job_init(struct g7_agx_shared_job *shared);

/* Verify spans[0..count-1] are valid, pairwise disjoint in both PA and CPU VA,
 * disjoint from all already-registered spans in shared, and fit capacity. */
int g7_agx_shared_job_check_disjoint(const struct g7_agx_shared_job *shared,
                                     const struct g7_agx_shared_span *spans,
                                     uint32_t count);

/* Register the first engine after it has published TTBAT[context] and opened
 * shared->job via agxw_g15_job_open() or agxw_g15_job_open_compute(). */
int g7_agx_shared_job_register_open(struct g7_agx_shared_job *shared,
                                    struct agxw_g17_boot *boot,
                                    uint32_t role,
                                    uint32_t context,
                                    struct agxw_kernel_uat_mapper *mapper,
                                    uint64_t ttb0,
                                    uint64_t ttb1,
                                    const struct g7_agx_shared_span *spans,
                                    uint32_t span_count);

/* Attach the second engine's isolated 42/42 user VM to an already-open shared
 * job: verifies span disjointness, proven idle retirement, outgoing TTBAT,
 * aliases all 464 G15C driver objects via agxw_g15_job_rebind_ex(..., 0),
 * switches TTBAT[context] via Peterson-locked agxw_g15_boot_replace_context(),
 * and verifies incoming TTBAT readback. */
int g7_agx_shared_job_attach_vm(struct g7_agx_shared_job *shared,
                                struct agxw_g17_boot *boot,
                                uint32_t role,
                                struct agxw_kernel_uat_mapper *mapper,
                                uint64_t ttb0,
                                uint64_t ttb1,
                                const struct g7_agx_shared_span *spans,
                                uint32_t span_count);

/* Acquire exclusive synchronous ownership for `role` on the BSP. Verifies no
 * re-entrancy, proven idle retirement, and outgoing TTBAT; if active_role !=
 * role, executes agxw_g15_job_handoff_fast() + agxw_g15_boot_replace_context()
 * + TTBAT readback verification. Sets shared->busy = 1 on success. */
int g7_agx_shared_job_acquire(struct g7_agx_shared_job *shared, uint32_t role);

/* Release exclusive synchronous ownership after a non-faulted operation. */
void g7_agx_shared_job_release(struct g7_agx_shared_job *shared);

/* Latch a terminal fault across BOTH engines, capturing fault diagnostics (when
 * requested) and calling agxw_g15_job_fail_stop() once. */
void g7_agx_shared_job_fault(struct g7_agx_shared_job *shared,
                             int32_t upstream,
                             int job_stop_status,
                             uint64_t detail,
                             int capture_snapshot);

/* Drain RTKit between synchronous submits on the BSP and verify idle
 * retirement and TTBAT stability. Returns 0 when healthy, negative on fault. */
int g7_agx_shared_job_idle(struct g7_agx_shared_job *shared);

/* Idempotent shutdown before parent agxw_g15_boot_gpu_off(). Fails-stop any
 * wedged work, marks closed = 1, and retains all DMA/UAT pages until reboot. */
void g7_agx_shared_job_close(struct g7_agx_shared_job *shared);

void g7_agx_shared_job_get_status(const struct g7_agx_shared_job *shared,
                                  struct g7_agx_shared_job_status *out);

#if defined(__cplusplus)
}
#endif

#endif /* G7_AGX_SHARED_JOB_H */
