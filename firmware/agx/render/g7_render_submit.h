/* SPDX-License-Identifier: MIT */
#ifndef G7_RENDER_SUBMIT_H
#define G7_RENDER_SUBMIT_H

/*
 * Freestanding ARM64 G15C (J516c / T6031 / M3 Max / 26B123 & 26C60) native
 * TA+FS render-queue UAT mapping, bounded submission, and hardware retirement
 * verification for Glass7 offline self-tests and disposable live hardware
 * triangle trials.
 *
 * Uses public AuroraSilicon/drivers/AppleAgxWddm/core directly by reference.
 */

#include <stddef.h>
#include <stdint.h>

#include "agxw_agx3_boot.h"
#include "agxw_agx3_job.h"
#include "g7_render.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define G7R_SUBMIT_POLL_STEP_US            UINT32_C(50)
#define G7R_SUBMIT_FAST_POLL_STEP_US       UINT32_C(10)
#define G7R_SUBMIT_FAST_POLL_COUNT         UINT32_C(200)
#define G7R_SUBMIT_TIMEOUT_US              UINT64_C(10000000) /* 10 s preflight */
#define G7R_SUBMIT_MAX_POLLS               UINT32_C(200000)   /* preflight backstop */
#define G7R_SUBMIT_LIVE_STARTUP_TIMEOUT_US UINT64_C(2000000)  /* 2.0 s first draw */
#define G7R_SUBMIT_LIVE_STARTUP_MAX_POLLS  UINT32_C(45000)
#define G7R_SUBMIT_LIVE_NORMAL_TIMEOUT_US  UINT64_C(500000)   /* 500 ms steady-state */
#define G7R_SUBMIT_LIVE_NORMAL_MAX_POLLS   UINT32_C(12000)

/* Optional private cached color-readback allocation purpose for ops->allocate
 * when G7R_OPEN_CACHED_COLOR is requested. Platforms that keep color in the
 * Normal-NC pool may treat this identically to AGXW_G17_JOB_MEM_BUNDLE. */
#define G7R_MEM_COLOR_READBACK UINT32_C(0x47375243) /* "G7RC" */

/* Flags for g7_render_submit_open(). */
#define G7R_OPEN_DEPTH        (UINT32_C(1) << 0)
#define G7R_OPEN_LIVE_TRIAL   (UINT32_C(1) << 1)
#define G7R_OPEN_CACHED_COLOR (UINT32_C(1) << 2)

struct g7_render_buffers {
    uint64_t vdm_pa;        void *vdm_cpu;        /* G7R_VDM_SIZE        (16 KiB) */
    uint64_t data_pa;       void *data_cpu;       /* G7R_DATA_SIZE       (64 KiB) */
    uint64_t color_pa;      void *color_cpu;      /* G7R_COLOR_SIZE      ( 4 MiB) */
    uint64_t usc_helper_pa; void *usc_helper_cpu; /* G7R_USC_HELPER_SIZE (16 KiB) */
    uint64_t usc_code_pa;   void *usc_code_cpu;   /* G7R_USC_CODE_SIZE   (64 KiB) */
};

enum g7_render_submit_result {
    G7R_SUBMIT_OK              =  0,
    G7R_SUBMIT_ERR_ARGUMENT    = -1,
    G7R_SUBMIT_ERR_STATE       = -2,
    G7R_SUBMIT_ERR_BUSY        = -3,
    G7R_SUBMIT_ERR_ALLOC       = -4,
    G7R_SUBMIT_ERR_UAT         = -5,
    G7R_SUBMIT_ERR_PUBLISH     = -6,
    G7R_SUBMIT_ERR_JOB_OPEN    = -7,
    G7R_SUBMIT_ERR_ENCODE      = -8,
    G7R_SUBMIT_ERR_INVALID_CMD = -9,
    G7R_SUBMIT_ERR_SUBMIT      = -10,
    G7R_SUBMIT_ERR_TIMEOUT     = -11,
    G7R_SUBMIT_ERR_FAULT       = -12,
    G7R_SUBMIT_ERR_READ_PHYS   = -13
};

struct g7_render_submit_status {
    uint32_t initialized;
    uint32_t faulted;
    uint32_t context;
    uint32_t cluster_ta_mode;
    uint32_t verified_pages;
    uint32_t submits;
    uint32_t retirements;
    uint32_t last_tag;
    uint32_t last_generation;
    uint32_t last_polls;
    uint32_t last_vdm_bytes;
    int32_t  last_error;
    int32_t  last_upstream_status;
    uint64_t ttb0;
    uint64_t ttb1;
    uint64_t last_ta_start;
    uint64_t last_ta_end;
    uint64_t last_frag_start;
    uint64_t last_frag_end;
    uint64_t last_elapsed_us;
    uint32_t depth_enabled;
    uint32_t closed;
    uint32_t live_trial;
    uint32_t cached_color;
};

struct g7_agx_shared_job;

/* Legacy caller-allocated single-shot open helpers (modes 2, 3, 5). */
int g7_render_submit_init(struct agxw_g17_boot *boot,
                          const struct agxw_g17_job_ops *ops,
                          const struct g7_render_buffers *buffers,
                          const struct g7_render_program_bundle *bundle);

int g7_render_submit_init_depth(struct agxw_g17_boot *boot,
                                const struct agxw_g17_job_ops *ops,
                                const struct g7_render_buffers *buffers,
                                const struct g7_render_program_bundle *bundle,
                                uint64_t depth_pa, void *depth_cpu);

/* Caller-allocated single-shot open/attach onto a shared single-context G15C
 * job coordinator (combined desktop + triangle profile). */
int g7_render_submit_init_shared(struct agxw_g17_boot *boot,
                                 const struct agxw_g17_job_ops *ops,
                                 const struct g7_render_buffers *buffers,
                                 const struct g7_render_program_bundle *bundle,
                                 uint32_t flags,
                                 struct g7_agx_shared_job *shared);

/* Self-allocating single-shot open for live disposable hardware trials.
 * Allocates all private DMA spans via ops->allocate() and applies flags
 * (G7R_OPEN_DEPTH, G7R_OPEN_LIVE_TRIAL, G7R_OPEN_CACHED_COLOR). */
int g7_render_submit_open(struct agxw_g17_boot *boot,
                          const struct agxw_g17_job_ops *ops,
                          const struct g7_render_program_bundle *bundle,
                          uint32_t flags);

int g7_render_submit_open_shared(struct agxw_g17_boot *boot,
                                 const struct agxw_g17_job_ops *ops,
                                 const struct g7_render_program_bundle *bundle,
                                 uint32_t flags,
                                 struct g7_agx_shared_job *shared);

/* Idempotent teardown before parent g7_agx_stop(). Fails-stop any in-flight
 * work, retains firmware DMA/UAT mappings, blocks further submits, and leaves
 * GPU power-off strictly to the caller. */
void g7_render_submit_close(void);

/* Drain RTKit between synchronous live draws on the firmware BSP. Returns 0
 * when healthy and idle; nonzero on fault, close, or RTKit halt. */
int g7_render_submit_idle(void);

int g7_render_submit_set_cluster_mode(uint32_t mode);
int g7_render_submit_frame(const struct g7_render_frame *frame, uint32_t tag);
int g7_render_submit_frame_readback(const struct g7_render_frame *frame,
                                    uint32_t tag,
                                    const void **color_out);
int g7_render_submit_command(const void *payload, uint32_t payload_bytes,
                             uint32_t tag);
const void *g7_render_submit_color_cpu(void);
const void *g7_render_submit_depth_cpu(void);
void g7_render_submit_get_status(struct g7_render_submit_status *out);

#ifdef G7R_HOST_TEST_RESET
/* Host-only offline test harness helper; never compiled into UEFI builds. */
void g7_render_submit_test_reset(void);
#endif

#if defined(__cplusplus)
}
#endif

#endif /* G7_RENDER_SUBMIT_H */
