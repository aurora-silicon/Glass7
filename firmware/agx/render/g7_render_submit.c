/* SPDX-License-Identifier: MIT */
/*
 * Freestanding ARM64 G15C (J516c / T6031 / 26B123 & 26C60) native TA+FS render
 * UAT mapping, command validation, bounded submission, and hardware retirement
 * for Glass7 offline self-tests and disposable live hardware trials.
 *
 * All persistent job/UAT state lives in static .bss so UEFI stack usage stays
 * minimal with zero dynamic allocations and zero FP/SIMD spills.
 */

#include "g7_render_submit.h"
#include "g7_depth.h"
#include "g7_agx_shared_job.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "agx_uat.h"
#include "agxw_agx3_uapi.h"
#include "agxw_boot_common.h"
#include "agxw_g15_boot.h"
#include "agxw_g15_job.h"
#include "agxw_kernel_uat.h"
#include "agxw_profile.h"
#include "kmd_uapi.h"

#if defined(_M_ARM64)
extern void g7_agx_log(const char *name, uint64_t a, uint64_t b, uint64_t c);
#define G7R_ERR_LOG(name, a, b, c) \
    g7_agx_log((name), (uint64_t)(a), (uint64_t)(b), (uint64_t)(c))
#else
#define G7R_ERR_LOG(name, a, b, c) \
    do {                           \
        (void)(name);              \
        (void)(a);                 \
        (void)(b);                 \
        (void)(c);                 \
    } while (0)
#endif

#define G7R_PHYS_LIMIT      (UINT64_C(1) << 42)
#define G7R_USER_VA_START   UINT64_C(0x4000)
#define G7R_USER_VA_END     ((UINT64_C(1) << 42) - UINT64_C(0x8000))
#define G7R_KMD_HOLE1_START UINT64_C(0x1002000000)
#define G7R_KMD_HOLE1_END   UINT64_C(0x1080000000)
#define G7R_KMD_HOLE2_START UINT64_C(0x7000000000)
#define G7R_KMD_HOLE2_END   UINT64_C(0x7100000000)
#define G7R_ZERO_PAGE_VA    UINT64_C(0x100000000)
#define G7R_USC_WINDOW_END  (G7R_USC_HELPER_VA + (UINT64_C(1) << 32))

#define G7R_VDM_PAGES        ((uint32_t)(G7R_VDM_SIZE / G7R_PAGE_SIZE))
#define G7R_DATA_PAGES       ((uint32_t)(G7R_DATA_SIZE / G7R_PAGE_SIZE))
#define G7R_COLOR_PAGES      ((uint32_t)(G7R_COLOR_SIZE / G7R_PAGE_SIZE))
#define G7R_USC_HELPER_PAGES ((uint32_t)(G7R_USC_HELPER_SIZE / G7R_PAGE_SIZE))
#define G7R_USC_CODE_PAGES   ((uint32_t)(G7R_USC_CODE_SIZE / G7R_PAGE_SIZE))
#define G7R_MAX_BATCH_PAGES  G7R_DEPTH_PAGES
#define G7R_BASE_SPANS       5u
#define G7R_DEPTH_SPANS      6u
#define G7R_BASE_GUARDS      11u
#define G7R_DEPTH_GUARDS     2u

#define G7R_CTX_MIN          5u
#define G7R_CTX_MAX          62u
#define G7R_L1_ENTRIES       ((uint32_t)(G7R_PAGE_SIZE / sizeof(uint64_t)))
#define G7R_MAX_GENERATION   UINT32_C(0xfffffeff)
#define G7R_OPEN_FLAGS_MASK  (G7R_OPEN_DEPTH | G7R_OPEN_LIVE_TRIAL | G7R_OPEN_CACHED_COLOR)

_Static_assert(G7R_PAGE_SIZE == NTASI_AGX_UAT_PAGE_SIZE, "16 KiB UAT granule");
_Static_assert(G7R_VDM_PAGES + G7R_DATA_PAGES + G7R_COLOR_PAGES +
               G7R_USC_HELPER_PAGES + G7R_USC_CODE_PAGES == G7R_TOTAL_USER_PAGES,
               "total user pages match G7R_TOTAL_USER_PAGES");
_Static_assert(G7R_DEPTH_PAGES == (uint32_t)(G7R_DEPTH_SIZE / G7R_PAGE_SIZE) &&
               G7R_DEPTH_PAGES <= G7R_MAX_BATCH_PAGES &&
               G7R_COLOR_PAGES <= G7R_MAX_BATCH_PAGES &&
               G7R_TOTAL_USER_PAGES + G7R_DEPTH_PAGES == G7R_DEPTH_TOTAL_USER_PAGES &&
               G7R_DEPTH_TOTAL_USER_PAGES == 526u &&
               G7R_DEPTH_SPANS + 464u <= AGXW_KERNEL_UAT_MAX_MAPPINGS,
               "depth ZLS backing fits batch scratch, UAT map slots, and 526-page contract");
_Static_assert(G7R_ZERO_PAGE_VA >= G7R_USER_VA_START &&
               G7R_ZERO_PAGE_VA + G7R_PAGE_SIZE <= G7R_VDM_VA - G7R_PAGE_SIZE &&
               G7R_VDM_VA - G7R_PAGE_SIZE >= G7R_USER_VA_START &&
               G7R_VDM_VA + G7R_VDM_SIZE + G7R_PAGE_SIZE <= G7R_KMD_HOLE1_START,
               "zero page and guarded VDM VA must lie below KMD Hole 1");
_Static_assert(G7R_DATA_VA - G7R_PAGE_SIZE >= G7R_KMD_HOLE1_END &&
               G7R_DATA_VA + G7R_DATA_SIZE + G7R_PAGE_SIZE <= G7R_COLOR_VA - G7R_PAGE_SIZE &&
               G7R_COLOR_VA + G7R_COLOR_SIZE + G7R_PAGE_SIZE <= G7R_DEPTH_VA - G7R_PAGE_SIZE &&
               G7R_DEPTH_VA + G7R_DEPTH_SIZE + G7R_PAGE_SIZE <= G7R_KMD_HOLE2_START,
               "DATA, COLOR, and DEPTH VAs must leave distinct unmapped guard pages");
_Static_assert(G7R_USC_HELPER_VA - G7R_PAGE_SIZE >= G7R_KMD_HOLE2_END &&
               G7R_USC_HELPER_VA + G7R_USC_HELPER_SIZE + G7R_PAGE_SIZE <=
               G7R_USC_CODE_VA - G7R_PAGE_SIZE,
               "USC helper page must leave unmapped guard pages around USC code");
_Static_assert(G7R_USC_CODE_VA + G7R_USC_CODE_SIZE + G7R_PAGE_SIZE <= G7R_USC_WINDOW_END &&
               G7R_USC_CODE_VA + G7R_USC_CODE_SIZE + G7R_PAGE_SIZE <= G7R_USER_VA_END,
               "USC code and upper guard must lie inside 4 GiB USC window and 42-bit user VA");

struct g7r_span_spec {
    uint64_t va;
    uint64_t pa;
    void *cpu;
    uint64_t size;
    uint32_t pages;
    uint8_t writable;
    uint8_t pad[3];
};

struct g7r_submit_state {
    struct agxw_g17_job job;
    struct g7_agx_shared_job *shared;
    struct agxw_kernel_uat_mapper user_vm;
    uint64_t scratch_pages[G7R_MAX_BATCH_PAGES];
    struct ntasi_agx_uat_path_snapshot scratch_journal[G7R_MAX_BATCH_PAGES];

    struct agxw_g17_boot *boot;
    struct agxw_kernel_uat_page ttb0_root;
    struct agxw_kernel_uat_page ttb1_root;
    struct g7_render_buffers bufs;
    uint64_t depth_pa;
    void    *depth_cpu;
    uint64_t cached_counter_hz;
    uint64_t cached_preflight_ticks;
    uint64_t cached_startup_ticks;
    uint64_t cached_normal_ticks;
    struct g7_render_program_meta meta;
    uint8_t cmd_scratch[G7R_RENDER_CMD_BYTES];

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
    uint8_t  attempted;
    uint8_t  initialized;
    uint8_t  closed;
    uint8_t  faulted;
    uint8_t  roots_from_uat_ops;
    uint8_t  depth_enabled;
    uint8_t  live_trial;
    uint8_t  cached_color;
};

static struct g7r_submit_state g_rsub;

static const struct ntasi_agx_uat_params g7r_uat_geom42 = {42u, 42u};

#ifdef G7R_HOST_TEST_RESET
void g7_render_submit_test_reset(void)
{
    memset(&g_rsub, 0, sizeof(g_rsub));
}
#endif

static struct agxw_g17_job *rsub_job(void)
{
    return g_rsub.shared != NULL ? &g_rsub.shared->job : &g_rsub.job;
}

static int rsub_fail(int err, int32_t upstream)
{
    g_rsub.last_error = err;
    g_rsub.last_upstream_status = upstream;
    return err;
}

static uint32_t ld_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t ld_le64(const uint8_t *p)
{
    return (uint64_t)ld_le32(p) | ((uint64_t)ld_le32(p + 4u) << 32);
}

static void st_le64(uint8_t *p, uint64_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
    p[4] = (uint8_t)((v >> 32) & 0xffu);
    p[5] = (uint8_t)((v >> 40) & 0xffu);
    p[6] = (uint8_t)((v >> 48) & 0xffu);
    p[7] = (uint8_t)((v >> 56) & 0xffu);
}

static void zero_u64_aligned(void *dst, uint64_t bytes)
{
    volatile uint64_t *p = (volatile uint64_t *)dst;
    uint64_t count = bytes >> 3;
    uint64_t i;

    for (i = 0u; i < count; ++i)
        p[i] = 0u;
}

static int ranges_overlap(uint64_t a_base, uint64_t a_size,
                          uint64_t b_base, uint64_t b_size)
{
    if (a_size == 0u || b_size == 0u)
        return 0;
    if (a_base > UINT64_MAX - a_size || b_base > UINT64_MAX - b_size)
        return 1;
    return (a_base < b_base + b_size) && (b_base < a_base + a_size);
}

static int phys_span_valid(uint64_t pa, uint64_t size)
{
    if (pa == 0u || size == 0u)
        return 0;
    if (((pa | size) & (G7R_PAGE_SIZE - 1u)) != 0u)
        return 0;
    if (pa >= G7R_PHYS_LIMIT || size > G7R_PHYS_LIMIT - pa)
        return 0;
    return 1;
}

static int cpu_span_valid(const void *cpu, uint64_t size)
{
    uintptr_t base;

    if (cpu == NULL || size == 0u || size > (uint64_t)SIZE_MAX)
        return 0;
    base = (uintptr_t)cpu;
    if (base > UINTPTR_MAX - (uintptr_t)size)
        return 0;
    return 1;
}

static uint64_t counter_hz(const struct agxw_g17_boot *boot)
{
    if (boot == NULL)
        return 0u;
    if (boot->config.counter_hz != 0u)
        return boot->config.counter_hz;
    if (boot->ticks_per_us != 0u)
        return (uint64_t)boot->ticks_per_us * UINT64_C(1000000);
    return 0u;
}

static uint64_t us_to_ticks(const struct agxw_g17_boot *boot, uint64_t us)
{
    uint64_t hz = counter_hz(boot);
    if (hz == 0u)
        return 0u;
    return (us / UINT64_C(1000000)) * hz +
           ((us % UINT64_C(1000000)) * hz) / UINT64_C(1000000);
}

static void select_wait_budget(const struct agxw_g17_boot *boot,
                               uint64_t *budget_ticks_out,
                               uint32_t *max_polls_out)
{
    uint64_t hz = counter_hz(boot);
    int use_cache = (hz != 0u && hz == g_rsub.cached_counter_hz);

    if (g_rsub.live_trial) {
        if (g_rsub.retirements == 0u) {
            *budget_ticks_out = (use_cache && g_rsub.cached_startup_ticks != 0u)
                                    ? g_rsub.cached_startup_ticks
                                    : us_to_ticks(boot, G7R_SUBMIT_LIVE_STARTUP_TIMEOUT_US);
            *max_polls_out = G7R_SUBMIT_LIVE_STARTUP_MAX_POLLS;
        } else {
            *budget_ticks_out = (use_cache && g_rsub.cached_normal_ticks != 0u)
                                    ? g_rsub.cached_normal_ticks
                                    : us_to_ticks(boot, G7R_SUBMIT_LIVE_NORMAL_TIMEOUT_US);
            *max_polls_out = G7R_SUBMIT_LIVE_NORMAL_MAX_POLLS;
        }
        return;
    }

    /* Legacy g7_render_submit_init() callers (Mode 2/3 preflight and Mode 5
     * triangle trials): keep the 10 s preflight budget for the first 2 draws
     * and depth mode, and automatically enforce the thermal-safe 500 ms steady-
     * state budget once a live render session enters post-preflight draws
     * (retirements >= 2) so Aura's ~1.05 s cooling loop and Windows's 1.0 s
     * escape timeout are never breached. */
    if (!g_rsub.depth_enabled && g_rsub.retirements >= 2u) {
        *budget_ticks_out = (use_cache && g_rsub.cached_normal_ticks != 0u)
                                ? g_rsub.cached_normal_ticks
                                : us_to_ticks(boot, G7R_SUBMIT_LIVE_NORMAL_TIMEOUT_US);
        *max_polls_out = G7R_SUBMIT_LIVE_NORMAL_MAX_POLLS;
        return;
    }

    *budget_ticks_out = (use_cache && g_rsub.cached_preflight_ticks != 0u)
                            ? g_rsub.cached_preflight_ticks
                            : us_to_ticks(boot, G7R_SUBMIT_TIMEOUT_US);
    *max_polls_out = G7R_SUBMIT_MAX_POLLS;
}

static uint64_t ticks_to_us(const struct agxw_g17_boot *boot, uint64_t ticks)
{
    uint64_t hz = counter_hz(boot);
    if (hz == 0u)
        return 0u;
    if (hz == UINT64_C(24000000))
        return ticks / UINT64_C(24);
    if ((hz % UINT64_C(1000000)) == 0u)
        return ticks / (hz / UINT64_C(1000000));
    return (ticks / hz) * UINT64_C(1000000) +
           ((ticks % hz) * UINT64_C(1000000)) / hz;
}

static int boot_live(const struct agxw_g17_boot *boot)
{
    if (boot == NULL)
        return 0;
    if (!boot->running || boot->faulted || boot->powered_off || boot->g15 == NULL)
        return 0;
    if (boot->config.is_g15c != 1u)
        return 0;
    if (boot->config.chip_id != 0u && boot->config.chip_id != UINT32_C(0x6031))
        return 0;
    return 1;
}

static int validate_boot_and_ops(const struct agxw_g17_boot *boot,
                                 const struct agxw_g17_job_ops *ops,
                                 struct g7_agx_shared_job *shared)
{
    const struct agxw_kernel_uat_ops *uops;

    if (!boot_live(boot)) {
        G7R_ERR_LOG("g7r_boot_state",
                    boot != NULL ? (uint64_t)boot->running : 0u,
                    boot != NULL ? (uint64_t)boot->faulted : 0u,
                    boot != NULL ? (uint64_t)boot->config.is_g15c : 0u);
        return G7R_SUBMIT_ERR_STATE;
    }
    if (ops == NULL || ops->allocate == NULL || ops->read_physical == NULL) {
        G7R_ERR_LOG("g7r_job_ops",
                    ops != NULL ? 1u : 0u,
                    (ops != NULL && ops->allocate != NULL) ? 1u : 0u,
                    (ops != NULL && ops->read_physical != NULL) ? 1u : 0u);
        return G7R_SUBMIT_ERR_ARGUMENT;
    }
    if (boot->ops.barrier == NULL || boot->ops.tlbi_all == NULL ||
        boot->ops.clean_poc == NULL || boot->ops.sleep_us == NULL ||
        boot->ops.counter == NULL) {
        G7R_ERR_LOG("g7r_boot_ops",
                    boot->ops.clean_poc != NULL ? 1u : 0u,
                    boot->ops.barrier != NULL ? 1u : 0u,
                    boot->ops.counter != NULL ? 1u : 0u);
        return G7R_SUBMIT_ERR_STATE;
    }
    if (counter_hz(boot) == 0u)
        return G7R_SUBMIT_ERR_STATE;
    if (boot->config.regions[AGXW_G17_REGION_TTBS].cpu == NULL ||
        boot->config.regions[AGXW_G17_REGION_TTBS].size < AGXW_G15C_TTBS_MIN ||
        boot->config.regions[AGXW_G17_REGION_HANDOFF].cpu == NULL ||
        boot->config.regions[AGXW_G17_REGION_HANDOFF].size < AGXW_G15C_HANDOFF_MIN)
        return G7R_SUBMIT_ERR_STATE;
    uops = &boot->config.uat_ops;
    if (uops->context == NULL || uops->allocate_page == NULL ||
        uops->free_page == NULL || uops->read64 == NULL ||
        uops->write64 == NULL || uops->sync_tlbi == NULL ||
        uops->resolve_page == NULL)
        return G7R_SUBMIT_ERR_STATE;
    if (shared != NULL) {
        if (boot->ops.tlbi_asid == NULL)
            return G7R_SUBMIT_ERR_STATE;
        if (shared->faulted)
            return G7R_SUBMIT_ERR_FAULT;
        if (shared->closed || shared->vms[1].bound)
            return G7R_SUBMIT_ERR_STATE;
        if (shared->busy)
            return G7R_SUBMIT_ERR_BUSY;
        if (!shared->opened) {
            if (boot->job_contexts != 0u)
                return G7R_SUBMIT_ERR_BUSY;
        } else {
            if (shared->boot != boot ||
                shared->context < G7R_CTX_MIN || shared->context > G7R_CTX_MAX ||
                boot->job_contexts != (UINT64_C(1) << shared->context))
                return G7R_SUBMIT_ERR_STATE;
            if (!agxw_g15_job_handoff_ready(&shared->job))
                return G7R_SUBMIT_ERR_BUSY;
        }
        return G7R_SUBMIT_OK;
    }
    if (boot->job_contexts != 0u)
        return G7R_SUBMIT_ERR_BUSY;
    return G7R_SUBMIT_OK;
}

static int validate_buffers(const struct agxw_g17_boot *boot,
                            const struct g7r_span_spec *spans,
                            uint32_t span_count)
{
    const struct agxw_hardware_profile *prof = agxw_profile_lookup(AGXW_PROFILE_J516C);
    uint32_t i, j;

    if (prof == NULL)
        return G7R_SUBMIT_ERR_STATE;
    if (spans == NULL || span_count == 0u || span_count > G7R_DEPTH_SPANS)
        return G7R_SUBMIT_ERR_ARGUMENT;

    for (i = 0u; i < span_count; ++i) {
        if (!cpu_span_valid(spans[i].cpu, spans[i].size) ||
            !phys_span_valid(spans[i].pa, spans[i].size))
            return G7R_SUBMIT_ERR_ARGUMENT;
        if (spans[i].pages == 0u || spans[i].pages > G7R_MAX_BATCH_PAGES ||
            (uint64_t)spans[i].pages * G7R_PAGE_SIZE != spans[i].size)
            return G7R_SUBMIT_ERR_ARGUMENT;
        if ((spans[i].va & (G7R_PAGE_SIZE - 1u)) != 0u ||
            !agxw_profile_user_range(prof, spans[i].va, spans[i].size))
            return G7R_SUBMIT_ERR_ARGUMENT;
        for (j = i + 1u; j < span_count; ++j) {
            if (ranges_overlap(spans[i].va, spans[i].size,
                               spans[j].va, spans[j].size) ||
                ranges_overlap(spans[i].pa, spans[i].size,
                               spans[j].pa, spans[j].size) ||
                ranges_overlap((uint64_t)(uintptr_t)spans[i].cpu, spans[i].size,
                               (uint64_t)(uintptr_t)spans[j].cpu, spans[j].size))
                return G7R_SUBMIT_ERR_ARGUMENT;
        }
        for (j = 0u; j < AGXW_G17_REGIONS; ++j) {
            if (ranges_overlap(spans[i].pa, spans[i].size,
                               boot->config.regions[j].physical,
                               boot->config.regions[j].size))
                return G7R_SUBMIT_ERR_ARGUMENT;
        }
        if (ranges_overlap(spans[i].pa, spans[i].size,
                           boot->config.g15c_text.physical,
                           boot->config.g15c_text.size) ||
            ranges_overlap(spans[i].pa, spans[i].size,
                           boot->config.g15c_shared_ro.physical,
                           boot->config.g15c_shared_ro.size) ||
            (boot->config.lower_root.physical_address != 0u &&
             ranges_overlap(spans[i].pa, spans[i].size,
                            boot->config.lower_root.physical_address,
                            G7R_PAGE_SIZE)))
            return G7R_SUBMIT_ERR_ARGUMENT;
    }
    return G7R_SUBMIT_OK;
}

static int probe_span_phys(const struct agxw_g17_job_ops *ops,
                           const struct g7r_span_spec *sp)
{
    uint32_t word = 0u;
    uint64_t tail_pa = sp->pa + sp->size - sizeof(word);
    int st;

    st = ops->read_physical(ops->context, sp->pa, &word, (uint32_t)sizeof(word));
    if (st != 0) {
        G7R_ERR_LOG("g7r_rphys_head", sp->pa, sp->va, (uint64_t)(uint32_t)st);
        return rsub_fail(G7R_SUBMIT_ERR_READ_PHYS, st);
    }
    if (tail_pa != sp->pa) {
        st = ops->read_physical(ops->context, tail_pa, &word, (uint32_t)sizeof(word));
        if (st != 0) {
            G7R_ERR_LOG("g7r_rphys_tail", tail_pa, sp->va, (uint64_t)(uint32_t)st);
            return rsub_fail(G7R_SUBMIT_ERR_READ_PHYS, st);
        }
    }
    return G7R_SUBMIT_OK;
}

static int select_context(const struct agxw_g17_boot *boot, uint32_t *ctx_out)
{
    uint32_t ctx;
    for (ctx = G7R_CTX_MIN; ctx <= G7R_CTX_MAX; ++ctx) {
        uint64_t pair[2] = {0u, 0u};
        if ((boot->job_contexts & (UINT64_C(1) << ctx)) != 0u)
            continue;
        if (agxw_g17_boot_read_context(boot, ctx, pair) != 0)
            return G7R_SUBMIT_ERR_STATE;
        if (pair[0] == 0u && pair[1] == 0u) {
            *ctx_out = ctx;
            return G7R_SUBMIT_OK;
        }
    }
    G7R_ERR_LOG("g7r_no_ctx", boot->job_contexts, 0u, 0u);
    return G7R_SUBMIT_ERR_BUSY;
}

static int alloc_private_span(const struct agxw_g17_job_ops *ops,
                              uint32_t purpose,
                              uint64_t bytes,
                              uint64_t *pa_out,
                              void **cpu_out)
{
    struct agxw_g17_job_memory mem;
    int st;

    if (bytes == 0u || (bytes & (G7R_PAGE_SIZE - 1u)) != 0u)
        return rsub_fail(G7R_SUBMIT_ERR_ALLOC, 0);

    memset(&mem, 0, sizeof(mem));
    st = ops->allocate(ops->context, purpose, bytes, &mem);
    if (st != 0 || mem.bytes != bytes ||
        !cpu_span_valid(mem.cpu, bytes) ||
        !phys_span_valid(mem.physical, bytes)) {
        G7R_ERR_LOG("g7r_dma_alloc", (uint64_t)(uint32_t)st, bytes, mem.physical);
        return rsub_fail(G7R_SUBMIT_ERR_ALLOC, st);
    }
    *pa_out = mem.physical;
    *cpu_out = mem.cpu;
    return G7R_SUBMIT_OK;
}

static int alloc_user_root(struct agxw_g17_boot *boot,
                           const struct agxw_g17_job_ops *ops,
                           struct agxw_kernel_uat_page *out_page,
                           uint8_t *used_uat_ops)
{
    const struct agxw_kernel_uat_ops *uops = &boot->config.uat_ops;
    struct agxw_kernel_uat_page page;
    struct agxw_g17_job_memory mem;
    int32_t st;
    uint32_t idx;

    memset(&page, 0, sizeof(page));
    st = uops->allocate_page(uops->context, 1u, &page);
    if (st == 0 && phys_span_valid(page.physical_address, G7R_PAGE_SIZE) &&
        page.cpu_cookie != 0u) {
        for (idx = 0u; idx < G7R_L1_ENTRIES; ++idx) {
            int32_t wst = uops->write64(uops->context, &page,
                                        idx * (uint32_t)sizeof(uint64_t), 0u);
            if (wst != 0) {
                G7R_ERR_LOG("g7r_root_zero", page.physical_address, idx,
                            (uint64_t)(uint32_t)wst);
                return rsub_fail(G7R_SUBMIT_ERR_UAT, wst);
            }
        }
        {
            uint64_t check = UINT64_MAX;
            int32_t rst = uops->read64(uops->context, &page, 0u, &check);
            if (rst != 0 || check != 0u) {
                G7R_ERR_LOG("g7r_root_verify", page.physical_address,
                            (uint64_t)(uint32_t)rst, check);
                return rsub_fail(G7R_SUBMIT_ERR_UAT, rst);
            }
        }
        *out_page = page;
        *used_uat_ops = 1u;
        return G7R_SUBMIT_OK;
    }

    memset(&mem, 0, sizeof(mem));
    st = ops->allocate(ops->context, AGXW_G17_JOB_MEM_ROOT, G7R_PAGE_SIZE, &mem);
    if (st != 0 || mem.cpu == NULL ||
        !phys_span_valid(mem.physical, G7R_PAGE_SIZE) ||
        mem.bytes < G7R_PAGE_SIZE) {
        G7R_ERR_LOG("g7r_root_alloc", (uint64_t)(uint32_t)st, mem.physical, mem.bytes);
        return rsub_fail(G7R_SUBMIT_ERR_ALLOC, st);
    }
    zero_u64_aligned(mem.cpu, G7R_PAGE_SIZE);
    agxw_boot_clean_poc(boot, mem.cpu, (size_t)G7R_PAGE_SIZE);
    agxw_boot_barrier(boot);
    out_page->physical_address = mem.physical;
    out_page->cpu_cookie = (uint64_t)(uintptr_t)mem.cpu;
    out_page->platform_cookie = 0u;
    *used_uat_ops = 0u;
    return G7R_SUBMIT_OK;
}

static int map_span(const struct g7r_span_spec *sp,
                    const struct ntasi_agx_uat_prot *prot)
{
    uint32_t i;
    int32_t ust;

    if (sp->pages == 0u || sp->pages > G7R_MAX_BATCH_PAGES ||
        (uint64_t)sp->pages * G7R_PAGE_SIZE != sp->size)
        return rsub_fail(G7R_SUBMIT_ERR_UAT, 0);

    for (i = 0u; i < sp->pages; ++i)
        g_rsub.scratch_pages[i] = sp->pa + (uint64_t)i * G7R_PAGE_SIZE;

    ust = agxw_kernel_uat_map_pages(&g_rsub.user_vm, sp->va,
                                    g_rsub.scratch_pages, sp->pages,
                                    prot, g_rsub.scratch_journal, sp->pages);
    if (ust != AGXW_KERNEL_UAT_OK) {
        G7R_ERR_LOG("g7r_uat_map", sp->va, sp->pa, (uint64_t)(uint32_t)ust);
        return rsub_fail(G7R_SUBMIT_ERR_UAT, ust);
    }
    return G7R_SUBMIT_OK;
}

static int verify_unmapped_page(uint64_t va)
{
    uint64_t got_pa = 0u;
    uint64_t got_pte = 0u;
    int32_t ust;

    ust = agxw_kernel_uat_translate(&g_rsub.user_vm, va, &got_pa, &got_pte);
    if (ust != NTASI_AGX_UAT_ERR_UNMAPPED) {
        G7R_ERR_LOG("g7r_guard_mapped", va, got_pa, (uint64_t)(uint32_t)ust);
        return rsub_fail(G7R_SUBMIT_ERR_UAT, ust == 0 ? -1 : ust);
    }
    return G7R_SUBMIT_OK;
}

static int verify_all_guards(uint32_t depth_mode)
{
    static const uint64_t base_guards[G7R_BASE_GUARDS] = {
        G7R_ZERO_PAGE_VA,
        G7R_VDM_VA - G7R_PAGE_SIZE,
        G7R_VDM_VA + G7R_VDM_SIZE,
        G7R_DATA_VA - G7R_PAGE_SIZE,
        G7R_DATA_VA + G7R_DATA_SIZE,
        G7R_COLOR_VA - G7R_PAGE_SIZE,
        G7R_COLOR_VA + G7R_COLOR_SIZE,
        G7R_USC_HELPER_VA - G7R_PAGE_SIZE,
        G7R_USC_HELPER_VA + G7R_USC_HELPER_SIZE,
        G7R_USC_CODE_VA - G7R_PAGE_SIZE,
        G7R_USC_CODE_VA + G7R_USC_CODE_SIZE,
    };
    static const uint64_t depth_guards[G7R_DEPTH_GUARDS] = {
        G7R_DEPTH_VA - G7R_PAGE_SIZE,
        G7R_DEPTH_VA + G7R_DEPTH_SIZE,
    };
    uint32_t i;

    for (i = 0u; i < G7R_BASE_GUARDS; ++i) {
        int st = verify_unmapped_page(base_guards[i]);
        if (st != G7R_SUBMIT_OK)
            return st;
    }
    if (depth_mode) {
        for (i = 0u; i < G7R_DEPTH_GUARDS; ++i) {
            int st = verify_unmapped_page(depth_guards[i]);
            if (st != G7R_SUBMIT_OK)
                return st;
        }
    }
    return G7R_SUBMIT_OK;
}

static int verify_span_pages(const struct g7r_span_spec *sp,
                             const struct ntasi_agx_uat_prot *prot,
                             uint32_t *verified_pages_io)
{
    uint32_t i;
    for (i = 0u; i < sp->pages; ++i) {
        uint64_t va = sp->va + (uint64_t)i * G7R_PAGE_SIZE;
        uint64_t want_pa = sp->pa + (uint64_t)i * G7R_PAGE_SIZE;
        uint64_t want_pte = 0u;
        uint64_t got_pa = 0u;
        uint64_t got_pte = 0u;
        int32_t ust;

        ust = ntasi_agx_uat_pte_encode(&g7r_uat_geom42, want_pa, prot, &want_pte);
        if (ust != NTASI_AGX_UAT_OK) {
            G7R_ERR_LOG("g7r_pte_encode", va, want_pa, (uint64_t)(uint32_t)ust);
            return rsub_fail(G7R_SUBMIT_ERR_UAT, ust);
        }
        ust = agxw_kernel_uat_translate(&g_rsub.user_vm, va, &got_pa, &got_pte);
        if (ust != AGXW_KERNEL_UAT_OK || got_pa != want_pa || got_pte != want_pte) {
            G7R_ERR_LOG("g7r_uat_verify", va, got_pa, got_pte);
            return rsub_fail(G7R_SUBMIT_ERR_UAT, ust != 0 ? ust : -1);
        }
        if (verified_pages_io != NULL)
            (*verified_pages_io)++;
    }
    return G7R_SUBMIT_OK;
}

static int verify_phys_exact(uint64_t va, const uint8_t *expected,
                             uint32_t bytes, const char *err_tag)
{
    struct agxw_g17_job *job = rsub_job();
    uint8_t readback[48];
    uint64_t page_va;
    uint64_t page_off;
    uint64_t page_pa = 0u;
    uint64_t pte = 0u;
    int32_t ust;
    int st;

    if (expected == NULL || bytes == 0u || bytes > (uint32_t)sizeof(readback))
        return rsub_fail(G7R_SUBMIT_ERR_INVALID_CMD, 0);

    page_va = va & ~(G7R_PAGE_SIZE - 1u);
    page_off = va & (G7R_PAGE_SIZE - 1u);
    if (page_off + bytes > G7R_PAGE_SIZE)
        return rsub_fail(G7R_SUBMIT_ERR_INVALID_CMD, 0);

    ust = agxw_kernel_uat_translate(&g_rsub.user_vm, page_va, &page_pa, &pte);
    if (ust != AGXW_KERNEL_UAT_OK) {
        G7R_ERR_LOG(err_tag, va, 0u, (uint64_t)(uint32_t)ust);
        return rsub_fail(G7R_SUBMIT_ERR_UAT, ust);
    }

    memset(readback, 0, sizeof(readback));
    st = job->ops.read_physical(job->ops.context,
                                page_pa + page_off, readback, bytes);
    if (st != 0) {
        G7R_ERR_LOG(err_tag, page_pa + page_off, (uint64_t)bytes, (uint64_t)(uint32_t)st);
        return rsub_fail(G7R_SUBMIT_ERR_READ_PHYS, st);
    }
    if (memcmp(readback, expected, bytes) != 0) {
        uint32_t got0 = bytes >= 4u ? ld_le32(readback) : (uint32_t)readback[0];
        uint32_t want0 = bytes >= 4u ? ld_le32(expected) : (uint32_t)expected[0];
        G7R_ERR_LOG(err_tag, va, (uint64_t)got0, (uint64_t)want0);
        return rsub_fail(G7R_SUBMIT_ERR_INVALID_CMD, -1);
    }
    return G7R_SUBMIT_OK;
}

static int verify_vdm_stream_phys(const void *payload, uint32_t payload_bytes,
                                  uint32_t known_vdm_bytes)
{
    struct agxw_g17_job *job = rsub_job();
    uint64_t vdm_va;
    uint64_t page_va;
    uint64_t page_off;
    uint64_t page_pa = 0u;
    uint64_t pte = 0u;
    uint8_t head[4];
    int32_t ust;

    if (payload_bytes < 16u)
        return rsub_fail(G7R_SUBMIT_ERR_INVALID_CMD, 0);

    vdm_va = ld_le64((const uint8_t *)payload + 8u);
    if ((vdm_va & 3u) != 0u)
        return rsub_fail(G7R_SUBMIT_ERR_INVALID_CMD, 0);

    page_va = vdm_va & ~(G7R_PAGE_SIZE - 1u);
    page_off = vdm_va & (G7R_PAGE_SIZE - 1u);
    if (page_off + 4u > G7R_PAGE_SIZE)
        return rsub_fail(G7R_SUBMIT_ERR_INVALID_CMD, 0);

    ust = agxw_kernel_uat_translate(&g_rsub.user_vm, page_va, &page_pa, &pte);
    if (ust != AGXW_KERNEL_UAT_OK)
        return rsub_fail(G7R_SUBMIT_ERR_INVALID_CMD, ust);

    if (job->ops.read_physical(job->ops.context,
                               page_pa + page_off, head, 4u) != 0)
        return rsub_fail(G7R_SUBMIT_ERR_READ_PHYS, 0);

    if (ld_le32(head) != G7R_VDM_BARRIER_G15C) {
        G7R_ERR_LOG("g7r_vdm_root", vdm_va, (uint64_t)ld_le32(head),
                    (uint64_t)G7R_VDM_BARRIER_G15C);
        return rsub_fail(G7R_SUBMIT_ERR_INVALID_CMD, 0);
    }

    if (known_vdm_bytes != 0u) {
        uint8_t term_want[4];
        const uint8_t *pbe_cpu = (const uint8_t *)g_rsub.bufs.data_cpu + G7R_PBE_OFF;
        uint64_t pbe_w1;
        int st;

        if (vdm_va != G7R_VDM_VA + G7R_VDM_STREAM_OFF ||
            known_vdm_bytes < 16u || known_vdm_bytes > G7R_VDM_STREAM_CAP ||
            (known_vdm_bytes & 3u) != 0u)
            return rsub_fail(G7R_SUBMIT_ERR_INVALID_CMD, 0);

        term_want[0] = (uint8_t)(G7R_VDM_STREAM_TERMINATE & 0xffu);
        term_want[1] = (uint8_t)((G7R_VDM_STREAM_TERMINATE >> 8) & 0xffu);
        term_want[2] = (uint8_t)((G7R_VDM_STREAM_TERMINATE >> 16) & 0xffu);
        term_want[3] = (uint8_t)((G7R_VDM_STREAM_TERMINATE >> 24) & 0xffu);
        st = verify_phys_exact(vdm_va + (uint64_t)known_vdm_bytes - 4u,
                               term_want, 4u, "g7r_vdm_term");
        if (st != G7R_SUBMIT_OK)
            return st;

        pbe_w1 = ld_le64(pbe_cpu + 8u);
        if ((pbe_w1 & ((UINT64_C(1) << 40) - 1u)) != (G7R_COLOR_VA >> 4)) {
            G7R_ERR_LOG("g7r_pbe_va", pbe_w1, G7R_COLOR_VA >> 4, 0u);
            return rsub_fail(G7R_SUBMIT_ERR_INVALID_CMD, -1);
        }
        st = verify_phys_exact(G7R_DATA_VA + G7R_PBE_OFF, pbe_cpu, 32u,
                               "g7r_pbe_phys");
        if (st != G7R_SUBMIT_OK)
            return st;
    }

    return G7R_SUBMIT_OK;
}

static void log_render_fault(const char *tag_name, int status, uint32_t tag,
                             uint64_t elapsed_us, uint32_t polls)
{
    const struct agxw_g15_boot_state *bs =
        (g_rsub.boot != NULL) ? (const struct agxw_g15_boot_state *)g_rsub.boot->g15 : NULL;

    G7R_ERR_LOG(tag_name, ((uint64_t)(uint32_t)status << 32) | (uint64_t)tag,
                elapsed_us, (uint64_t)polls);
    if (bs != NULL) {
        G7R_ERR_LOG("g7r_fault_gmmu", bs->first_fault_status, bs->first_fault_addr,
                    ((uint64_t)bs->halted << 32) | (uint64_t)bs->last_error_words[0]);
        G7R_ERR_LOG("g7r_fault_diag", bs->diag_words[6], bs->diag_words[7],
                    bs->diag_words[4]);
    }
}

static int terminal_fault(const char *tag_name, int err, int32_t upstream,
                          int job_stop_status, uint64_t detail,
                          int capture_snapshot, uint64_t elapsed_us,
                          uint32_t polls)
{
    if (g_rsub.shared != NULL) {
        g7_agx_shared_job_fault(g_rsub.shared, upstream, job_stop_status,
                                detail, capture_snapshot);
    } else {
        if (capture_snapshot && g_rsub.boot != NULL && g_rsub.boot->g15 != NULL &&
            !g_rsub.boot->powered_off) {
            agxw_g15_boot_clear_fault_capture(g_rsub.boot);
            agxw_g15_boot_capture_fault_snapshot(g_rsub.boot);
        }
        if (g_rsub.job.published && !g_rsub.job.faulted)
            agxw_g15_job_fail_stop(&g_rsub.job, job_stop_status, detail);
    }
    log_render_fault(tag_name, upstream != 0 ? upstream : err,
                     (uint32_t)(detail & UINT64_C(0xffffffff)),
                     elapsed_us, polls);
    g_rsub.faulted = 1u;
    return rsub_fail(err, upstream);
}

static void clean_all_open_buffers(struct agxw_g17_boot *boot)
{
    agxw_boot_clean_poc(boot, g_rsub.bufs.vdm_cpu, (size_t)G7R_VDM_SIZE);
    agxw_boot_clean_poc(boot, g_rsub.bufs.data_cpu, (size_t)G7R_DATA_SIZE);
    agxw_boot_clean_poc(boot, g_rsub.bufs.color_cpu, (size_t)G7R_COLOR_SIZE);
    if (g_rsub.depth_enabled)
        agxw_boot_clean_poc(boot, g_rsub.depth_cpu, (size_t)G7R_DEPTH_SIZE);
    agxw_boot_clean_poc(boot, g_rsub.bufs.usc_helper_cpu,
                        (size_t)G7R_USC_HELPER_SIZE);
    agxw_boot_clean_poc(boot, g_rsub.bufs.usc_code_cpu,
                        (size_t)G7R_USC_CODE_SIZE);
    agxw_boot_barrier(boot);
}

static void clean_submit_inputs(struct agxw_g17_boot *boot)
{
    agxw_boot_clean_poc(boot, g_rsub.bufs.vdm_cpu, (size_t)G7R_VDM_SIZE);
    agxw_boot_clean_poc(boot, g_rsub.bufs.data_cpu, (size_t)G7R_DATA_SIZE);
    agxw_boot_barrier(boot);
}

/* When G7R_OPEN_CACHED_COLOR is active, the color buffer has no CPU writers
 * after clean_all_open_buffers(). Invalidate rendered rows strictly after
 * proven hardware retirement so CPU readback sees live DRAM rather than stale
 * cache lines. Never clean stale CPU lines over GPU output. */
static void acquire_color_bytes(uint64_t bytes)
{
    if (!g_rsub.cached_color || g_rsub.bufs.color_cpu == NULL)
        return;
    if (bytes == 0u || bytes > G7R_COLOR_SIZE)
        bytes = G7R_COLOR_SIZE;
#if (defined(_M_ARM64) || defined(__aarch64__)) && !defined(__APPLE__)
    {
        uint64_t ctr;
        uintptr_t step;
        uintptr_t start = (uintptr_t)g_rsub.bufs.color_cpu;
        uintptr_t end = start + (uintptr_t)bytes;
        uintptr_t v;

        __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
        step = (uintptr_t)4 << ((ctr >> 16) & 15u);
        for (v = start & ~(step - 1u); v < end; v += step)
            __asm__ volatile("dc ivac, %0" :: "r"(v) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
#else
    (void)bytes;
#endif
}

static void fill_span(struct g7r_span_spec *sp, uint64_t va, uint64_t pa,
                      void *cpu, uint64_t size, uint32_t pages, uint8_t writable)
{
    sp->va = va;
    sp->pa = pa;
    sp->cpu = cpu;
    sp->size = size;
    sp->pages = pages;
    sp->writable = writable;
    sp->pad[0] = 0u;
    sp->pad[1] = 0u;
    sp->pad[2] = 0u;
}

static int render_submit_init_common(struct agxw_g17_boot *boot,
                                     const struct agxw_g17_job_ops *ops,
                                     const struct g7_render_buffers *buffers,
                                     const struct g7_render_program_bundle *bundle,
                                     uint32_t flags,
                                     uint64_t depth_pa, void *depth_cpu,
                                     struct g7_agx_shared_job *shared)
{
    struct g7r_span_spec spans[G7R_DEPTH_SPANS];
    struct g7_agx_shared_span shared_spans[G7R_DEPTH_SPANS + 2u];
    struct ntasi_agx_uat_prot prot_rw;
    struct ntasi_agx_uat_prot prot_ux;
    struct agxw_g17_job_vm job_vm;
    struct agxw_g17_job *job;
    struct g7_render_frame init_frame;
    uint64_t ttbat_check[2] = {0u, 0u};
    uint8_t vs_unif_want[8];
    uint32_t ctx = 0u;
    uint32_t depth_mode = (flags & G7R_OPEN_DEPTH) ? 1u : 0u;
    uint32_t live_trial = (flags & G7R_OPEN_LIVE_TRIAL) ? 1u : 0u;
    uint32_t cached_color = (flags & G7R_OPEN_CACHED_COLOR) ? 1u : 0u;
    uint32_t span_count = depth_mode ? G7R_DEPTH_SPANS : G7R_BASE_SPANS;
    uint32_t expected_pages =
        depth_mode ? G7R_DEPTH_TOTAL_USER_PAGES : G7R_TOTAL_USER_PAGES;
    uint32_t pre_verified = 0u;
    uint32_t verified = 0u;
    uint8_t root0_from_uat = 0u;
    uint8_t root1_from_uat = 0u;
    uint32_t i;
    int attach_existing;
    int st;
    int32_t ust;

    if (g_rsub.initialized || g_rsub.attempted || g_rsub.closed || g_rsub.faulted)
        return rsub_fail(G7R_SUBMIT_ERR_STATE, 0);
    if ((flags & ~G7R_OPEN_FLAGS_MASK) != 0u)
        return rsub_fail(G7R_SUBMIT_ERR_ARGUMENT, 0);
    if (buffers == NULL || bundle == NULL)
        return rsub_fail(G7R_SUBMIT_ERR_ARGUMENT, 0);
    if (depth_mode && (depth_pa == 0u || depth_cpu == NULL))
        return rsub_fail(G7R_SUBMIT_ERR_ARGUMENT, 0);

    st = validate_boot_and_ops(boot, ops, shared);
    if (st != G7R_SUBMIT_OK)
        return rsub_fail(st, 0);

    if (g7_render_validate_bundle(bundle) != G7R_ENCODE_OK)
        return rsub_fail(G7R_SUBMIT_ERR_ENCODE, 0);

    fill_span(&spans[0], G7R_VDM_VA, buffers->vdm_pa, buffers->vdm_cpu,
              G7R_VDM_SIZE, G7R_VDM_PAGES, 1u);
    fill_span(&spans[1], G7R_DATA_VA, buffers->data_pa, buffers->data_cpu,
              G7R_DATA_SIZE, G7R_DATA_PAGES, 1u);
    fill_span(&spans[2], G7R_COLOR_VA, buffers->color_pa, buffers->color_cpu,
              G7R_COLOR_SIZE, G7R_COLOR_PAGES, 1u);
    fill_span(&spans[3], G7R_USC_HELPER_VA, buffers->usc_helper_pa,
              buffers->usc_helper_cpu, G7R_USC_HELPER_SIZE, G7R_USC_HELPER_PAGES, 0u);
    fill_span(&spans[4], G7R_USC_CODE_VA, buffers->usc_code_pa,
              buffers->usc_code_cpu, G7R_USC_CODE_SIZE, G7R_USC_CODE_PAGES, 0u);
    if (depth_mode) {
        fill_span(&spans[5], G7R_DEPTH_VA, depth_pa, depth_cpu,
                  G7R_DEPTH_SIZE, G7R_DEPTH_PAGES, 1u);
    }

    st = validate_buffers(boot, spans, span_count);
    if (st != G7R_SUBMIT_OK)
        return rsub_fail(st, 0);

    if (shared != NULL) {
        for (i = 0u; i < span_count; ++i) {
            shared_spans[i].pa = spans[i].pa;
            shared_spans[i].cpu = (uintptr_t)spans[i].cpu;
            shared_spans[i].size = spans[i].size;
            shared_spans[i].role = G7_AGX_SHARED_ROLE_RENDER;
            shared_spans[i].pad = 0u;
        }
        if (g7_agx_shared_job_check_disjoint(shared, shared_spans, span_count) != G7_AGX_SHARED_OK)
            return rsub_fail(G7R_SUBMIT_ERR_ARGUMENT, 0);
    }

    attach_existing = (shared != NULL && shared->opened) ? 1 : 0;
    if (attach_existing) {
        ctx = shared->context;
    } else {
        st = select_context(boot, &ctx);
        if (st != G7R_SUBMIT_OK)
            return rsub_fail(st, 0);
    }

    if (ntasi_agx_uat_user_protection(true, true, &prot_rw) != NTASI_AGX_UAT_OK ||
        ntasi_agx_uat_user_protection(true, false, &prot_ux) != NTASI_AGX_UAT_OK)
        return rsub_fail(G7R_SUBMIT_ERR_UAT, 0);

    for (i = 0u; i < span_count; ++i) {
        st = probe_span_phys(ops, &spans[i]);
        if (st != G7R_SUBMIT_OK)
            return st;
    }

    memset(&g_rsub, 0, sizeof(g_rsub));
    g_rsub.attempted = 1u;
    g_rsub.boot = boot;
    g_rsub.shared = shared;
    g_rsub.context = ctx;
    g_rsub.bufs = *buffers;
    g_rsub.live_trial = (uint8_t)live_trial;
    g_rsub.cached_color = (uint8_t)cached_color;
    if (depth_mode) {
        g_rsub.depth_enabled = 1u;
        g_rsub.depth_pa = depth_pa;
        g_rsub.depth_cpu = depth_cpu;
    }
    g_rsub.cached_counter_hz = counter_hz(boot);
    g_rsub.cached_preflight_ticks = us_to_ticks(boot, G7R_SUBMIT_TIMEOUT_US);
    g_rsub.cached_startup_ticks = us_to_ticks(boot, G7R_SUBMIT_LIVE_STARTUP_TIMEOUT_US);
    g_rsub.cached_normal_ticks = us_to_ticks(boot, G7R_SUBMIT_LIVE_NORMAL_TIMEOUT_US);
    g_rsub.meta = bundle->meta;
    job = rsub_job();

    st = g7_render_install_program(bundle, buffers->vdm_cpu, buffers->data_cpu,
                                   buffers->usc_helper_cpu, buffers->usc_code_cpu);
    if (st != G7R_ENCODE_OK) {
        g_rsub.faulted = 1u;
        return rsub_fail(G7R_SUBMIT_ERR_ENCODE, st);
    }

    memset(&init_frame, 0, sizeof(init_frame));
    init_frame.width = 64u;
    init_frame.height = 64u;
    init_frame.pixel_format = G7R_FMT_BGRA8_UNORM;
    init_frame.clear_rgba_bits[3] = UINT32_C(0x3f800000);
    st = g7_render_encode_frame(&g_rsub.meta, &init_frame,
                                buffers->vdm_cpu, buffers->data_cpu,
                                g_rsub.cmd_scratch, &g_rsub.last_vdm_bytes);
    if (st != G7R_ENCODE_OK) {
        g_rsub.faulted = 1u;
        return rsub_fail(G7R_SUBMIT_ERR_ENCODE, st);
    }

    st = alloc_user_root(boot, ops, &g_rsub.ttb0_root, &root0_from_uat);
    if (st != G7R_SUBMIT_OK) {
        g_rsub.faulted = 1u;
        return st;
    }
    st = alloc_user_root(boot, ops, &g_rsub.ttb1_root, &root1_from_uat);
    if (st != G7R_SUBMIT_OK) {
        g_rsub.faulted = 1u;
        return st;
    }
    if (g_rsub.ttb0_root.physical_address == g_rsub.ttb1_root.physical_address) {
        g_rsub.faulted = 1u;
        return rsub_fail(G7R_SUBMIT_ERR_ALLOC, 0);
    }
    for (i = 0u; i < span_count; ++i) {
        if (ranges_overlap(spans[i].pa, spans[i].size,
                           g_rsub.ttb0_root.physical_address, G7R_PAGE_SIZE) ||
            ranges_overlap(spans[i].pa, spans[i].size,
                           g_rsub.ttb1_root.physical_address, G7R_PAGE_SIZE)) {
            g_rsub.faulted = 1u;
            return rsub_fail(G7R_SUBMIT_ERR_ALLOC, 0);
        }
    }
    g_rsub.roots_from_uat_ops = (root0_from_uat && root1_from_uat) ? 1u : 0u;

    if (shared != NULL) {
        shared_spans[span_count + 0u] = (struct g7_agx_shared_span){
            g_rsub.ttb0_root.physical_address, 0u, G7R_PAGE_SIZE,
            G7_AGX_SHARED_ROLE_RENDER, 0u};
        shared_spans[span_count + 1u] = (struct g7_agx_shared_span){
            g_rsub.ttb1_root.physical_address, 0u, G7R_PAGE_SIZE,
            G7_AGX_SHARED_ROLE_RENDER, 0u};
        if (g7_agx_shared_job_check_disjoint(shared, shared_spans,
                                             span_count + 2u) != G7_AGX_SHARED_OK) {
            g_rsub.faulted = 1u;
            return rsub_fail(G7R_SUBMIT_ERR_ALLOC, 0);
        }
    }

    agxw_kernel_uat_init(&g_rsub.user_vm, &boot->config.uat_ops);
    ust = agxw_kernel_uat_configure_geometry(&g_rsub.user_vm,
                                             &g_rsub.ttb0_root,
                                             &g_rsub.ttb1_root,
                                             G7R_USER_VA_START,
                                             G7R_USER_VA_END,
                                             &g7r_uat_geom42);
    if (ust != AGXW_KERNEL_UAT_OK) {
        G7R_ERR_LOG("g7r_uat_cfg", g_rsub.ttb0_root.physical_address,
                    g_rsub.ttb1_root.physical_address, (uint64_t)(uint32_t)ust);
        g_rsub.faulted = 1u;
        return rsub_fail(G7R_SUBMIT_ERR_UAT, ust);
    }

    agxw_kernel_uat_batch_begin(&g_rsub.user_vm);
    for (i = 0u; i < span_count; ++i) {
        const struct ntasi_agx_uat_prot *prot = spans[i].writable ? &prot_rw : &prot_ux;
        st = map_span(&spans[i], prot);
        if (st != G7R_SUBMIT_OK) {
            agxw_kernel_uat_batch_end(&g_rsub.user_vm);
            g_rsub.faulted = 1u;
            return st;
        }
    }
    agxw_kernel_uat_batch_end(&g_rsub.user_vm);

    for (i = 0u; i < span_count; ++i) {
        const struct ntasi_agx_uat_prot *prot = spans[i].writable ? &prot_rw : &prot_ux;
        st = verify_span_pages(&spans[i], prot, &pre_verified);
        if (st != G7R_SUBMIT_OK) {
            g_rsub.faulted = 1u;
            return st;
        }
    }
    if (pre_verified != expected_pages) {
        G7R_ERR_LOG("g7r_uat_count_pre", pre_verified, expected_pages, depth_mode);
        g_rsub.faulted = 1u;
        return rsub_fail(G7R_SUBMIT_ERR_UAT, -1);
    }
    st = verify_all_guards(depth_mode);
    if (st != G7R_SUBMIT_OK) {
        g_rsub.faulted = 1u;
        return st;
    }

    g_rsub.ttb0 = ntasi_agx_uat_ttbr_encode(g_rsub.ttb0_root.physical_address,
                                            (uint16_t)ctx);
    g_rsub.ttb1 = ntasi_agx_uat_ttbr_encode(g_rsub.ttb1_root.physical_address,
                                            (uint16_t)ctx);

    clean_all_open_buffers(boot);

    if (!attach_existing) {
        st = agxw_g15_boot_publish_context(boot, ctx, g_rsub.ttb0, g_rsub.ttb1);
        if (st != 0) {
            G7R_ERR_LOG("g7r_publish_ctx", ctx, g_rsub.ttb0, (uint64_t)(uint32_t)st);
            g_rsub.faulted = 1u;
            return rsub_fail(G7R_SUBMIT_ERR_PUBLISH, st);
        }

        if (agxw_g17_boot_read_context(boot, ctx, ttbat_check) != 0 ||
            ttbat_check[0] != g_rsub.ttb0 || ttbat_check[1] != g_rsub.ttb1) {
            G7R_ERR_LOG("g7r_ttbat_readback", ctx, ttbat_check[0], ttbat_check[1]);
            g_rsub.faulted = 1u;
            return rsub_fail(G7R_SUBMIT_ERR_PUBLISH, -1);
        }

        memset(&job_vm, 0, sizeof(job_vm));
        job_vm.context = ctx;
        job_vm.ttb0 = g_rsub.ttb0;
        job_vm.ttb1 = g_rsub.ttb1;
        job_vm.mapper = &g_rsub.user_vm;

        st = agxw_g15_job_open(job, boot, ops, NULL, &job_vm,
                               g_rsub.cmd_scratch, G7R_RENDER_CMD_BYTES);
        if (st != 0) {
            G7R_ERR_LOG("g7r_job_open", (uint64_t)(uint32_t)st,
                        (uint64_t)job->trace.stage, job->trace.detail);
            if (shared != NULL) {
                g7_agx_shared_job_fault(shared, st, st, job->trace.detail, 0);
            } else if (job->published && !job->faulted) {
                agxw_g15_job_fail_stop(job, st, job->trace.detail);
            }
            g_rsub.faulted = 1u;
            return rsub_fail(G7R_SUBMIT_ERR_JOB_OPEN, st);
        }

        if (!job->published || job->faulted || !job->graphics_ready ||
            (shared != NULL && (!job->common_ready || !job->compute_owner ||
                                !job->compute_installed)) ||
            !agxw_g15_job_retirement_proven(job)) {
            return terminal_fault("g7r_open_state", G7R_SUBMIT_ERR_JOB_OPEN,
                                  AGXW_G17_JOB_ERR_STATE, AGXW_G17_JOB_ERR_STATE,
                                  ctx, 0, 0u, 0u);
        }

        if (shared != NULL) {
            int rst = g7_agx_shared_job_register_open(shared, boot,
                                                      G7_AGX_SHARED_ROLE_RENDER,
                                                      ctx, &g_rsub.user_vm,
                                                      g_rsub.ttb0, g_rsub.ttb1,
                                                      shared_spans, span_count + 2u);
            if (rst != G7_AGX_SHARED_OK) {
                g_rsub.faulted = 1u;
                return rsub_fail(G7R_SUBMIT_ERR_JOB_OPEN, rst);
            }
        }
    } else {
        int ast = g7_agx_shared_job_attach_vm(shared, boot,
                                              G7_AGX_SHARED_ROLE_RENDER,
                                              &g_rsub.user_vm,
                                              g_rsub.ttb0, g_rsub.ttb1,
                                              shared_spans, span_count + 2u);
        if (ast != G7_AGX_SHARED_OK) {
            g_rsub.faulted = 1u;
            return rsub_fail(ast == G7_AGX_SHARED_ERR_PUBLISH
                                 ? G7R_SUBMIT_ERR_PUBLISH
                                 : G7R_SUBMIT_ERR_JOB_OPEN,
                             shared->last_upstream_status != 0
                                 ? shared->last_upstream_status
                                 : ast);
        }

        st = agxw_g15_job_check_render_vm(job, &g_rsub.user_vm,
                                          g_rsub.cmd_scratch, G7R_RENDER_CMD_BYTES);
        if (st != 0) {
            return terminal_fault("g7r_attach_chk", G7R_SUBMIT_ERR_INVALID_CMD, st,
                                  AGXW_G17_JOB_ERR_TRANSLATE,
                                  job->refusal.detail.range_address, 0, 0u, 0u);
        }
    }

    for (i = 0u; i < span_count; ++i) {
        const struct ntasi_agx_uat_prot *prot = spans[i].writable ? &prot_rw : &prot_ux;
        st = verify_span_pages(&spans[i], prot, &verified);
        if (st != G7R_SUBMIT_OK) {
            return terminal_fault("g7r_uat_post", st, g_rsub.last_upstream_status,
                                  AGXW_G17_JOB_ERR_MAPPING, spans[i].va,
                                  0, 0u, 0u);
        }
    }
    if (verified != expected_pages) {
        return terminal_fault("g7r_uat_count_post", G7R_SUBMIT_ERR_UAT, -1,
                              AGXW_G17_JOB_ERR_MAPPING, verified, 0, 0u, 0u);
    }
    st = verify_all_guards(depth_mode);
    if (st != G7R_SUBMIT_OK) {
        return terminal_fault("g7r_guard_post", st, g_rsub.last_upstream_status,
                              AGXW_G17_JOB_ERR_MAPPING,
                              depth_mode ? G7R_DEPTH_VA : G7R_COLOR_VA,
                              0, 0u, 0u);
    }

    st = verify_phys_exact(G7R_USC_HELPER_VA, bundle->usc_helper_page, 48u,
                           "g7r_usc_helper_phys");
    if (st != G7R_SUBMIT_OK) {
        return terminal_fault("g7r_usc_helper_phys", st, g_rsub.last_upstream_status,
                              AGXW_G17_JOB_ERR_MAPPING, G7R_USC_HELPER_VA,
                              0, 0u, 0u);
    }
    st = verify_phys_exact(G7R_USC_CODE_VA, bundle->usc_code_image, 48u,
                           "g7r_usc_code_phys");
    if (st != G7R_SUBMIT_OK) {
        return terminal_fault("g7r_usc_code_phys", st, g_rsub.last_upstream_status,
                              AGXW_G17_JOB_ERR_MAPPING, G7R_USC_CODE_VA,
                              0, 0u, 0u);
    }
    st_le64(vs_unif_want, G7R_DATA_VA + G7R_VERTEX_BUF_OFF);
    st = verify_phys_exact(G7R_DATA_VA + G7R_VS_UNIFORM_OFF, vs_unif_want, 8u,
                           "g7r_vs_unif_phys");
    if (st != G7R_SUBMIT_OK) {
        return terminal_fault("g7r_vs_unif_phys", st, g_rsub.last_upstream_status,
                              AGXW_G17_JOB_ERR_MAPPING,
                              G7R_DATA_VA + G7R_VS_UNIFORM_OFF, 0, 0u, 0u);
    }

    g_rsub.verified_pages = verified;
    g_rsub.initialized = 1u;
    g_rsub.last_error = G7R_SUBMIT_OK;
    g_rsub.last_upstream_status = 0;
    return G7R_SUBMIT_OK;
}

int g7_render_submit_init(struct agxw_g17_boot *boot,
                          const struct agxw_g17_job_ops *ops,
                          const struct g7_render_buffers *buffers,
                          const struct g7_render_program_bundle *bundle)
{
    return render_submit_init_common(boot, ops, buffers, bundle, 0u, 0u, NULL, NULL);
}

int g7_render_submit_init_depth(struct agxw_g17_boot *boot,
                                const struct agxw_g17_job_ops *ops,
                                const struct g7_render_buffers *buffers,
                                const struct g7_render_program_bundle *bundle,
                                uint64_t depth_pa, void *depth_cpu)
{
    return render_submit_init_common(boot, ops, buffers, bundle,
                                     G7R_OPEN_DEPTH, depth_pa, depth_cpu, NULL);
}

int g7_render_submit_init_shared(struct agxw_g17_boot *boot,
                                 const struct agxw_g17_job_ops *ops,
                                 const struct g7_render_buffers *buffers,
                                 const struct g7_render_program_bundle *bundle,
                                 uint32_t flags,
                                 struct g7_agx_shared_job *shared)
{
    if (shared == NULL || (flags & G7R_OPEN_DEPTH) != 0u)
        return rsub_fail(G7R_SUBMIT_ERR_ARGUMENT, 0);
    return render_submit_init_common(boot, ops, buffers, bundle, flags, 0u, NULL, shared);
}

static int render_submit_open_common(struct agxw_g17_boot *boot,
                                     const struct agxw_g17_job_ops *ops,
                                     const struct g7_render_program_bundle *bundle,
                                     uint32_t flags,
                                     struct g7_agx_shared_job *shared)
{
    struct g7_render_buffers bufs;
    uint64_t depth_pa = 0u;
    void *depth_cpu = NULL;
    uint32_t color_purpose;
    int st;

    if (g_rsub.initialized || g_rsub.attempted || g_rsub.closed || g_rsub.faulted)
        return rsub_fail(G7R_SUBMIT_ERR_STATE, 0);
    if ((flags & ~G7R_OPEN_FLAGS_MASK) != 0u)
        return rsub_fail(G7R_SUBMIT_ERR_ARGUMENT, 0);
    if (bundle == NULL)
        return rsub_fail(G7R_SUBMIT_ERR_ARGUMENT, 0);

    st = validate_boot_and_ops(boot, ops, shared);
    if (st != G7R_SUBMIT_OK)
        return rsub_fail(st, 0);
    if (g7_render_validate_bundle(bundle) != G7R_ENCODE_OK)
        return rsub_fail(G7R_SUBMIT_ERR_ENCODE, 0);

    memset(&bufs, 0, sizeof(bufs));
    color_purpose = (flags & G7R_OPEN_CACHED_COLOR)
                        ? G7R_MEM_COLOR_READBACK
                        : AGXW_G17_JOB_MEM_BUNDLE;

    if ((st = alloc_private_span(ops, AGXW_G17_JOB_MEM_BUNDLE, G7R_VDM_SIZE,
                                 &bufs.vdm_pa, &bufs.vdm_cpu)) != G7R_SUBMIT_OK ||
        (st = alloc_private_span(ops, AGXW_G17_JOB_MEM_BUNDLE, G7R_DATA_SIZE,
                                 &bufs.data_pa, &bufs.data_cpu)) != G7R_SUBMIT_OK ||
        (st = alloc_private_span(ops, color_purpose, G7R_COLOR_SIZE,
                                 &bufs.color_pa, &bufs.color_cpu)) != G7R_SUBMIT_OK ||
        (st = alloc_private_span(ops, AGXW_G17_JOB_MEM_BUNDLE, G7R_USC_HELPER_SIZE,
                                 &bufs.usc_helper_pa, &bufs.usc_helper_cpu)) != G7R_SUBMIT_OK ||
        (st = alloc_private_span(ops, AGXW_G17_JOB_MEM_BUNDLE, G7R_USC_CODE_SIZE,
                                 &bufs.usc_code_pa, &bufs.usc_code_cpu)) != G7R_SUBMIT_OK) {
        g_rsub.attempted = 1u;
        g_rsub.faulted = 1u;
        return st;
    }

    if ((flags & G7R_OPEN_DEPTH) != 0u) {
        st = alloc_private_span(ops, AGXW_G17_JOB_MEM_BUNDLE, G7R_DEPTH_SIZE,
                                &depth_pa, &depth_cpu);
        if (st != G7R_SUBMIT_OK) {
            g_rsub.attempted = 1u;
            g_rsub.faulted = 1u;
            return st;
        }
    }

    if ((ops->flags & AGXW_G17_JOB_ZEROED) == 0u) {
        zero_u64_aligned(bufs.color_cpu, G7R_COLOR_SIZE);
        if ((flags & G7R_OPEN_DEPTH) != 0u)
            zero_u64_aligned(depth_cpu, G7R_DEPTH_SIZE);
    }

    st = render_submit_init_common(boot, ops, &bufs, bundle,
                                   flags, depth_pa, depth_cpu, shared);
    if (st != G7R_SUBMIT_OK) {
        g_rsub.attempted = 1u;
        g_rsub.faulted = 1u;
    }
    return st;
}

int g7_render_submit_open(struct agxw_g17_boot *boot,
                          const struct agxw_g17_job_ops *ops,
                          const struct g7_render_program_bundle *bundle,
                          uint32_t flags)
{
    return render_submit_open_common(boot, ops, bundle, flags, NULL);
}

int g7_render_submit_open_shared(struct agxw_g17_boot *boot,
                                 const struct agxw_g17_job_ops *ops,
                                 const struct g7_render_program_bundle *bundle,
                                 uint32_t flags,
                                 struct g7_agx_shared_job *shared)
{
    if (shared == NULL)
        return rsub_fail(G7R_SUBMIT_ERR_ARGUMENT, 0);
    return render_submit_open_common(boot, ops, bundle, flags, shared);
}

void g7_render_submit_close(void)
{
    if (!g_rsub.initialized && g_rsub.closed)
        return;

    if (g_rsub.shared != NULL) {
        if (g_rsub.initialized && !g_rsub.faulted &&
            g_rsub.shared->opened && !g_rsub.shared->faulted &&
            g_rsub.shared->busy &&
            g_rsub.shared->active_role == G7_AGX_SHARED_ROLE_RENDER) {
            g7_agx_shared_job_fault(g_rsub.shared, AGXW_G17_JOB_ERR_STATE,
                                    AGXW_G17_JOB_ERR_STATE, (uint64_t)g_rsub.last_tag, 0);
            g_rsub.faulted = 1u;
        }
    } else if (g_rsub.initialized && !g_rsub.faulted && g_rsub.job.published) {
        if (g_rsub.job.inflight_generation != 0u ||
            g_rsub.job.inflight_count != 0u ||
            !agxw_g15_job_retirement_proven(&g_rsub.job)) {
            agxw_g15_job_fail_stop(&g_rsub.job, AGXW_G17_JOB_ERR_STATE,
                                   (uint64_t)g_rsub.last_tag);
            g_rsub.faulted = 1u;
        }
    }

    g_rsub.initialized = 0u;
    g_rsub.closed = 1u;
}

int g7_render_submit_idle(void)
{
    struct agxw_g17_boot *boot = g_rsub.boot;
    struct agxw_g17_job *job = rsub_job();

    if (g_rsub.shared != NULL) {
        int st;
        if (!g_rsub.initialized || g_rsub.closed || g_rsub.faulted)
            return G7R_SUBMIT_ERR_STATE;
        st = g7_agx_shared_job_idle(g_rsub.shared);
        if (st == G7_AGX_SHARED_OK)
            return G7R_SUBMIT_OK;
        if (g_rsub.shared->faulted) {
            g_rsub.faulted = 1u;
            return rsub_fail(G7R_SUBMIT_ERR_FAULT, g_rsub.shared->last_upstream_status);
        }
        return st == G7_AGX_SHARED_ERR_BUSY ? G7R_SUBMIT_ERR_BUSY : G7R_SUBMIT_ERR_STATE;
    }

    if (!g_rsub.initialized || g_rsub.closed || g_rsub.faulted ||
        !boot_live(boot) || !job->published || job->faulted)
        return G7R_SUBMIT_ERR_STATE;

    if (job->inflight_generation != 0u ||
        job->inflight_count != 0u ||
        !agxw_g15_job_retirement_proven(job))
        return G7R_SUBMIT_ERR_BUSY;

    if (agxw_g15_boot_poll(boot) != 0 || agxw_g15_boot_halted(boot) != 0 ||
        boot->faulted || job->faulted) {
        return terminal_fault("g7r_idle_fault", G7R_SUBMIT_ERR_FAULT,
                              AGXW_G17_JOB_ERR_FIRMWARE,
                              AGXW_G17_JOB_ERR_FIRMWARE,
                              (uint64_t)g_rsub.last_tag, 1, 0u, 0u);
    }

    return G7R_SUBMIT_OK;
}

int g7_render_submit_set_cluster_mode(uint32_t mode)
{
    struct agxw_g17_job *job = rsub_job();

    if (!g_rsub.initialized || g_rsub.closed || g_rsub.faulted ||
        (g_rsub.shared != NULL && (g_rsub.shared->faulted || g_rsub.shared->closed)) ||
        !boot_live(g_rsub.boot))
        return rsub_fail(G7R_SUBMIT_ERR_STATE, 0);
    if (mode > 1u)
        return rsub_fail(G7R_SUBMIT_ERR_ARGUMENT, 0);
    if ((g_rsub.shared != NULL && g_rsub.shared->busy) ||
        job->inflight_generation != 0u ||
        job->inflight_count != 0u ||
        !agxw_g15_job_retirement_proven(job))
        return rsub_fail(G7R_SUBMIT_ERR_BUSY, 0);

    agxw_g15_job_set_cluster_ta_mode(job, mode);
    g_rsub.cluster_ta_mode = mode;
    return G7R_SUBMIT_OK;
}

static int render_submit_command_internal(const void *payload,
                                          uint32_t payload_bytes,
                                          uint32_t tag,
                                          uint32_t known_vdm_bytes,
                                          uint64_t color_invalidate_bytes)
{
    struct agxw_g17_boot *boot = g_rsub.boot;
    struct agxw_g17_job *job = rsub_job();
    uint64_t ttbat_cur[2] = {0u, 0u};
    uint64_t start_ticks;
    uint64_t budget_ticks = 0u;
    uint64_t retired_tag;
    uint32_t expected_gen;
    uint32_t max_polls = G7R_SUBMIT_MAX_POLLS;
    uint32_t polls = 0u;
    int st;

    if (g_rsub.faulted || (g_rsub.shared != NULL && g_rsub.shared->faulted)) {
        g_rsub.faulted = 1u;
        return rsub_fail(G7R_SUBMIT_ERR_FAULT, 0);
    }
    if (!g_rsub.initialized || g_rsub.closed ||
        (g_rsub.shared != NULL && g_rsub.shared->closed) ||
        !boot_live(boot) || !job->published || job->faulted) {
        G7R_ERR_LOG("g7r_submit_state", g_rsub.initialized, g_rsub.faulted,
                    boot != NULL ? (uint64_t)boot->faulted : 0u);
        return rsub_fail(G7R_SUBMIT_ERR_STATE, 0);
    }
    if (payload == NULL || payload_bytes < 240u)
        return rsub_fail(G7R_SUBMIT_ERR_INVALID_CMD, 0);

    if (g_rsub.shared != NULL) {
        int ast = g7_agx_shared_job_acquire(g_rsub.shared, G7_AGX_SHARED_ROLE_RENDER);
        if (ast == G7_AGX_SHARED_ERR_BUSY)
            return rsub_fail(G7R_SUBMIT_ERR_BUSY, 0);
        if (ast != G7_AGX_SHARED_OK) {
            if (g_rsub.shared->faulted) {
                g_rsub.faulted = 1u;
                return rsub_fail(G7R_SUBMIT_ERR_FAULT,
                                 g_rsub.shared->last_upstream_status);
            }
            return rsub_fail(G7R_SUBMIT_ERR_STATE,
                             g_rsub.shared->last_upstream_status);
        }
    } else {
        if (job->inflight_generation != 0u ||
            job->inflight_count != 0u ||
            !agxw_g15_job_retirement_proven(job))
            return rsub_fail(G7R_SUBMIT_ERR_BUSY, 0);

        if (agxw_g17_boot_read_context(boot, g_rsub.context, ttbat_cur) != 0 ||
            ttbat_cur[0] != g_rsub.ttb0 || ttbat_cur[1] != g_rsub.ttb1) {
            return terminal_fault("g7r_ttbat_drift", G7R_SUBMIT_ERR_FAULT,
                                  AGXW_G17_JOB_ERR_STATE, AGXW_G17_JOB_ERR_STATE,
                                  ttbat_cur[0], 0, 0u, 0u);
        }
    }

    if (job->generation >= G7R_MAX_GENERATION ||
        g_rsub.submits >= G7R_MAX_GENERATION) {
        return terminal_fault("g7r_gen_exhaust", G7R_SUBMIT_ERR_STATE,
                              AGXW_G17_JOB_ERR_BUSY, AGXW_G17_JOB_ERR_STATE,
                              job->generation, 0, 0u, 0u);
    }

    clean_submit_inputs(boot);

    st = agxw_g15_job_check_render_vm(job, &g_rsub.user_vm,
                                      payload, (size_t)payload_bytes);
    if (st != 0) {
        G7R_ERR_LOG("g7r_check_render", (uint64_t)(uint32_t)st,
                    ((uint64_t)job->refusal.detail.step << 32) |
                    (uint64_t)(uint32_t)job->refusal.translate_status,
                    job->refusal.detail.range_address);
        g7_agx_shared_job_release(g_rsub.shared);
        return rsub_fail(G7R_SUBMIT_ERR_INVALID_CMD, st);
    }

    st = verify_vdm_stream_phys(payload, payload_bytes, known_vdm_bytes);
    if (st != G7R_SUBMIT_OK) {
        g7_agx_shared_job_release(g_rsub.shared);
        return st;
    }

    st = g7r_depth_validate_render_cmd(payload, payload_bytes, &g_rsub.user_vm,
                                       g_rsub.depth_enabled,
                                       G7R_DEPTH_VA, G7R_DEPTH_SIZE);
    if (st != G7R_DEPTH_OK) {
        G7R_ERR_LOG("g7r_check_depth", (uint64_t)(uint32_t)st,
                    g_rsub.depth_enabled, G7R_DEPTH_VA);
        g7_agx_shared_job_release(g_rsub.shared);
        return rsub_fail(G7R_SUBMIT_ERR_INVALID_CMD, st);
    }

    job->defer_doorbell = 0u;
    expected_gen = job->generation + 1u;
    st = agxw_g15_job_submit(job, payload, (size_t)payload_bytes,
                             (uint64_t)tag, NULL);
    if (st != 0) {
        if (job->faulted || boot->faulted) {
            return terminal_fault("g7r_submit_kick", G7R_SUBMIT_ERR_FAULT, st,
                                  st < 0 ? st : AGXW_G17_JOB_ERR_FIRMWARE,
                                  (uint64_t)tag, 0, 0u, 0u);
        }
        g7_agx_shared_job_release(g_rsub.shared);
        if (st == AGXW_G17_JOB_ERR_TRANSLATE)
            return rsub_fail(G7R_SUBMIT_ERR_INVALID_CMD, st);
        if (st == AGXW_G17_JOB_ERR_BUSY)
            return rsub_fail(G7R_SUBMIT_ERR_BUSY, st);
        if (st == AGXW_G17_JOB_ERR_STATE)
            return rsub_fail(G7R_SUBMIT_ERR_STATE, st);
        G7R_ERR_LOG("g7r_submit_kick", (uint64_t)(uint32_t)st, (uint64_t)tag,
                    job->trace.detail);
        return rsub_fail(G7R_SUBMIT_ERR_SUBMIT, st);
    }

    g_rsub.submits++;
    g_rsub.last_tag = tag;

    start_ticks = agxw_boot_ticks(boot);
    select_wait_budget(boot, &budget_ticks, &max_polls);

    for (;;) {
        uint64_t now_ticks;
        uint64_t delta_ticks;
        int sv;

        retired_tag = ~(uint64_t)tag;
        sv = agxw_g15_job_service(job, &retired_tag);
        polls++;

        now_ticks = agxw_boot_ticks(boot);
        delta_ticks = (now_ticks >= start_ticks) ? (now_ticks - start_ticks) : 0u;

        if (sv == AGXW_G17_JOB_SERVICE_RETIRED) {
            uint64_t ta_s = 0u, ta_e = 0u, fs_s = 0u, fs_e = 0u;
            uint64_t elapsed_us = ticks_to_us(boot, delta_ticks);

            if (retired_tag != (uint64_t)tag ||
                job->generation != expected_gen ||
                job->inflight_generation != 0u ||
                job->inflight_count != 0u ||
                !agxw_g15_job_generation_retired_proven(job, expected_gen) ||
                !agxw_g15_job_retirement_proven(job)) {
                g_rsub.last_polls = polls;
                g_rsub.last_elapsed_us = elapsed_us;
                return terminal_fault("g7r_retire_proof", G7R_SUBMIT_ERR_FAULT,
                                      sv, AGXW_G17_JOB_ERR_FIRMWARE,
                                      retired_tag, 1, elapsed_us, polls);
            }

            agxw_boot_barrier(boot);
            acquire_color_bytes(color_invalidate_bytes);
            (void)agxw_g15_job_read_timestamps(job, expected_gen,
                                               &ta_s, &ta_e, &fs_s, &fs_e);
            g_rsub.retirements++;
            g_rsub.last_generation = expected_gen;
            g_rsub.last_polls = polls;
            g_rsub.last_ta_start = ta_s;
            g_rsub.last_ta_end = ta_e;
            g_rsub.last_frag_start = fs_s;
            g_rsub.last_frag_end = fs_e;
            g_rsub.last_elapsed_us = elapsed_us;
            g_rsub.last_error = G7R_SUBMIT_OK;
            g_rsub.last_upstream_status = 0;
            g7_agx_shared_job_release(g_rsub.shared);
            return G7R_SUBMIT_OK;
        }

        if (sv == AGXW_G17_JOB_SERVICE_PENDING) {
            if ((budget_ticks != 0u && delta_ticks >= budget_ticks) ||
                polls >= max_polls) {
                uint64_t elapsed_us = ticks_to_us(boot, delta_ticks);
                g_rsub.last_polls = polls;
                g_rsub.last_elapsed_us = elapsed_us;
                return terminal_fault("g7r_timeout", G7R_SUBMIT_ERR_TIMEOUT,
                                      AGXW_G17_JOB_ERR_TIMEOUT,
                                      AGXW_G17_JOB_ERR_TIMEOUT,
                                      (uint64_t)tag, 1, elapsed_us, polls);
            }
            agxw_g17_boot_sleep(boot,
                                polls <= G7R_SUBMIT_FAST_POLL_COUNT
                                    ? G7R_SUBMIT_FAST_POLL_STEP_US
                                    : G7R_SUBMIT_POLL_STEP_US);
            continue;
        }

        {
            uint64_t elapsed_us = ticks_to_us(boot, delta_ticks);
            g_rsub.last_polls = polls;
            g_rsub.last_elapsed_us = elapsed_us;
            if (sv == AGXW_G17_JOB_SERVICE_IDLE) {
                return terminal_fault("g7r_unexpected_idle", G7R_SUBMIT_ERR_FAULT,
                                      AGXW_G17_JOB_ERR_STATE,
                                      AGXW_G17_JOB_ERR_STATE,
                                      (uint64_t)tag, 1, elapsed_us, polls);
            }
            if (sv == AGXW_G17_JOB_ERR_TIMEOUT) {
                return terminal_fault("g7r_core_timeout", G7R_SUBMIT_ERR_TIMEOUT,
                                      sv, AGXW_G17_JOB_ERR_TIMEOUT,
                                      (uint64_t)tag, 0, elapsed_us, polls);
            }
            return terminal_fault("g7r_fw_fault", G7R_SUBMIT_ERR_FAULT,
                                  sv, sv < 0 ? sv : AGXW_G17_JOB_ERR_FIRMWARE,
                                  (uint64_t)tag, 1, elapsed_us, polls);
        }
    }
}

int g7_render_submit_command(const void *payload, uint32_t payload_bytes,
                             uint32_t tag)
{
    return render_submit_command_internal(payload, payload_bytes, tag,
                                          0u, G7R_COLOR_SIZE);
}

int g7_render_submit_frame_readback(const struct g7_render_frame *frame,
                                    uint32_t tag,
                                    const void **color_out)
{
    struct agxw_g17_job *job = rsub_job();
    uint32_t vdm_bytes = 0u;
    uint32_t stride_B;
    uint64_t color_bytes;
    int st;

    if (color_out != NULL)
        *color_out = NULL;

    if (g_rsub.faulted || (g_rsub.shared != NULL && g_rsub.shared->faulted)) {
        g_rsub.faulted = 1u;
        return rsub_fail(G7R_SUBMIT_ERR_FAULT, 0);
    }
    if (!g_rsub.initialized || g_rsub.closed ||
        (g_rsub.shared != NULL && g_rsub.shared->closed) ||
        !boot_live(g_rsub.boot) || !job->published || job->faulted)
        return rsub_fail(G7R_SUBMIT_ERR_STATE, 0);
    if (frame == NULL)
        return rsub_fail(G7R_SUBMIT_ERR_ARGUMENT, 0);
    if ((g_rsub.shared != NULL && g_rsub.shared->busy) ||
        job->inflight_generation != 0u ||
        job->inflight_count != 0u ||
        !agxw_g15_job_retirement_proven(job))
        return rsub_fail(G7R_SUBMIT_ERR_BUSY, 0);

    st = g7_render_encode_frame(&g_rsub.meta, frame,
                                g_rsub.bufs.vdm_cpu, g_rsub.bufs.data_cpu,
                                g_rsub.cmd_scratch, &vdm_bytes);
    if (st != G7R_ENCODE_OK)
        return rsub_fail(G7R_SUBMIT_ERR_ENCODE, st);

    stride_B = frame->stride_B ? frame->stride_B : ((uint32_t)frame->width * 4u);
    color_bytes = (uint64_t)stride_B * (uint64_t)frame->height;
    g_rsub.last_vdm_bytes = vdm_bytes;

    st = render_submit_command_internal(g_rsub.cmd_scratch, G7R_RENDER_CMD_BYTES,
                                        tag, vdm_bytes, color_bytes);
    if (st == G7R_SUBMIT_OK && color_out != NULL)
        *color_out = g_rsub.bufs.color_cpu;
    return st;
}

int g7_render_submit_frame(const struct g7_render_frame *frame, uint32_t tag)
{
    return g7_render_submit_frame_readback(frame, tag, NULL);
}

const void *g7_render_submit_color_cpu(void)
{
    if (!g_rsub.initialized || g_rsub.closed || g_rsub.faulted ||
        (g_rsub.shared != NULL && (g_rsub.shared->closed || g_rsub.shared->faulted)))
        return NULL;
    return g_rsub.bufs.color_cpu;
}

const void *g7_render_submit_depth_cpu(void)
{
    if (!g_rsub.initialized || g_rsub.closed || g_rsub.faulted || !g_rsub.depth_enabled ||
        (g_rsub.shared != NULL && (g_rsub.shared->closed || g_rsub.shared->faulted)))
        return NULL;
    return g_rsub.depth_cpu;
}

void g7_render_submit_get_status(struct g7_render_submit_status *out)
{
    if (out == NULL)
        return;
    out->initialized = g_rsub.initialized;
    out->faulted = (g_rsub.faulted || (g_rsub.shared != NULL && g_rsub.shared->faulted)) ? 1u : 0u;
    out->context = g_rsub.context;
    out->cluster_ta_mode = g_rsub.cluster_ta_mode;
    out->verified_pages = g_rsub.verified_pages;
    out->submits = g_rsub.submits;
    out->retirements = g_rsub.retirements;
    out->last_tag = g_rsub.last_tag;
    out->last_generation = g_rsub.last_generation;
    out->last_polls = g_rsub.last_polls;
    out->last_vdm_bytes = g_rsub.last_vdm_bytes;
    out->last_error = g_rsub.last_error;
    out->last_upstream_status = g_rsub.last_upstream_status;
    out->ttb0 = g_rsub.ttb0;
    out->ttb1 = g_rsub.ttb1;
    out->last_ta_start = g_rsub.last_ta_start;
    out->last_ta_end = g_rsub.last_ta_end;
    out->last_frag_start = g_rsub.last_frag_start;
    out->last_frag_end = g_rsub.last_frag_end;
    out->last_elapsed_us = g_rsub.last_elapsed_us;
    out->depth_enabled = g_rsub.depth_enabled;
    out->closed = (g_rsub.closed || (g_rsub.shared != NULL && g_rsub.shared->closed)) ? 1u : 0u;
    out->live_trial = g_rsub.live_trial;
    out->cached_color = g_rsub.cached_color;
}
