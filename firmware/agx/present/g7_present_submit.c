/* SPDX-License-Identifier: MIT */
/*
 * Freestanding ARM64 G15C (J516c / T6031 / 26B123 & 26C60) native compute
 * job dispatch backend for Glass7 desktop presentation.
 *
 * Pre-implementation failure model (per AGENTS.md):
 *   1. Non-live boot, wrong chip/profile, missing ops/UAT/clean_poc hooks, or
 *      occupied job context -> refused before any allocation or state mutation.
 *   2. Double open / open after close / open after fault -> refused closed.
 *   3. Corrupted shader bundle or mismatched fixed VAs / HAL200 headers ->
 *      refused before allocation.
 *   4. Private DMA allocation failure, misalignment (< 16 KiB), 42-bit PA
 *      overflow, or overlap with sibling buffers, UAT roots, or firmware
 *      carveouts -> refused cleanly; zero GOP addresses ever mapped.
 *   5. UAT mapping error, wrong PTE class (params/cdm/src/USC must be GPU-RO,
 *      dst GPU-RW), mapped guard page, or post-job-open UAT clobber ->
 *      fail-stop + terminal fault.
 *   6. Invalid params/bounds/overflow or source aliasing private GPU buffers ->
 *      refused before modifying DMA or kicking hardware, *result = NULL.
 *   7. In-flight reuse hazard, TTBAT drift, VM check refusal, physical stream
 *      or params readback mismatch, submit error, timeout (2.0 s startup /
 *      500 ms steady-state + poll backstop), firmware fault, unexpected IDLE,
 *      wrong retired tag, or incomplete retirement proof -> terminal fault +
 *      agxw_g15_job_fail_stop(), leaving GPU power-off strictly to parent.
 *
 * All persistent job/UAT state lives in static .bss so UEFI stack frames stay
 * minimal with zero dynamic allocations and zero FP/SIMD spills.
 */

#include "g7_present_submit.h"
#include "g7_present_bundle.h"
#include "g7_agx_shared_job.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "agx_uat.h"
#include "agxw_agx3_compute.h"
#include "agxw_agx3_uapi.h"
#include "agxw_boot_common.h"
#include "agxw_g15_boot.h"
#include "agxw_g15_job.h"
#include "agxw_kernel_uat.h"
#include "agxw_profile.h"
#include "kmd_uapi.h"

#if defined(_M_ARM64)
extern void g7_agx_log(const char *name, uint64_t a, uint64_t b, uint64_t c);
#define G7P_ERR_LOG(name, a, b, c) \
    g7_agx_log((name), (uint64_t)(a), (uint64_t)(b), (uint64_t)(c))
#else
#define G7P_ERR_LOG(name, a, b, c) \
    do {                           \
        (void)(name);              \
        (void)(a);                 \
        (void)(b);                 \
        (void)(c);                 \
    } while (0)
#endif

#define G7P_PAGE_SIZE       G7P_SUBMIT_PAGE_SIZE
#define G7P_PHYS_LIMIT      (UINT64_C(1) << 42)
#define G7P_USER_VA_START   UINT64_C(0x4000)
#define G7P_USER_VA_END     ((UINT64_C(1) << 42) - UINT64_C(0x8000))
#define G7P_KMD_HOLE1_START UINT64_C(0x1002000000)
#define G7P_KMD_HOLE1_END   UINT64_C(0x1080000000)
#define G7P_KMD_HOLE2_START UINT64_C(0x7000000000)
#define G7P_KMD_HOLE2_END   UINT64_C(0x7100000000)
#define G7P_ZERO_PAGE_VA    UINT64_C(0x100000000)
#define G7P_USC_WINDOW_END  (G7P_USC_HELPER_VA + (UINT64_C(1) << 32))

/* Private GPU VM layout (documented shader VAs + dedicated guarded CDM page). */
#define G7P_CDM_VA          UINT64_C(0x4000100000)
#define G7P_PARAMS_SIZE     UINT64_C(0x4000)     /*  16 KiB (    1 page) */
#define G7P_CDM_SIZE        UINT64_C(0x4000)     /*  16 KiB (    1 page) */
#define G7P_SRC_SIZE        UINT64_C(0x02400000) /*  36 MiB ( 2304 pages: 4096*2304*4) */
#define G7P_DST_SIZE        G7P_READBACK_BYTES

#define G7P_PARAMS_PAGES     ((uint32_t)(G7P_PARAMS_SIZE / G7P_PAGE_SIZE))
#define G7P_CDM_PAGES        ((uint32_t)(G7P_CDM_SIZE / G7P_PAGE_SIZE))
#define G7P_SRC_PAGES        ((uint32_t)(G7P_SRC_SIZE / G7P_PAGE_SIZE))
#define G7P_DST_PAGES        ((uint32_t)(G7P_DST_SIZE / G7P_PAGE_SIZE))
#define G7P_USC_HELPER_PAGES ((uint32_t)(G7P_USC_HELPER_SIZE / G7P_PAGE_SIZE))
#define G7P_USC_CODE_PAGES   ((uint32_t)(G7P_USC_CODE_SIZE / G7P_PAGE_SIZE))
#define G7P_TOTAL_USER_PAGES \
    (G7P_PARAMS_PAGES + G7P_CDM_PAGES + G7P_SRC_PAGES + G7P_DST_PAGES + \
     G7P_USC_HELPER_PAGES + G7P_USC_CODE_PAGES)

#define G7P_UAT_CHUNK_PAGES   1024u /* 16 MiB per UAT mapping chunk */
#define G7P_SPAN_COUNT        6u
#define G7P_GUARD_COUNT       13u
#define G7P_UAT_MAP_SLOTS     (1u + 1u + 3u + 3u + 1u + 1u) /* 10 mapping records */
#define G7P_GOP_DST_UAT_SLOTS 3u                            /* <= 36 MiB GOP span */

#define G7P_CTX_MIN          5u
#define G7P_CTX_MAX          62u
#define G7P_L1_ENTRIES       ((uint32_t)(G7P_PAGE_SIZE / sizeof(uint64_t)))
#define G7P_MAX_GENERATION   UINT32_C(0xfffffeff)
#define G7P_TAG_PREFIX       UINT64_C(0x4737500000000000) /* "G7P\0" << 32 */
#define G7P_COMPUTE_CMD_BYTES AGXW_G17_UAPI_COMPUTE_SIZE
#define G7P_PARAMS_BYTES      64u

_Static_assert(G7P_PAGE_SIZE == NTASI_AGX_UAT_PAGE_SIZE, "16 KiB UAT granule");
_Static_assert(sizeof(struct g7_present) == 40u, "struct g7_present must be 40 bytes");
_Static_assert(G7P_CDM_LAUNCH_BYTES == 40u && G7P_CDM_DISPATCH_BYTES == 48u,
               "HAL200 CDM direct dispatch + barrier + terminate is 48 bytes");
_Static_assert(G7P_LOCAL_SIZE_X == 8u && G7P_LOCAL_SIZE_Y == 8u && G7P_LOCAL_SIZE_Z == 1u,
               "present compute workgroup must be 8x8x1");
_Static_assert(G7P_COMPUTE_CMD_BYTES == 200u, "G15C UAPI compute command is 200 bytes");
_Static_assert(G7P_SRC_SIZE == (uint64_t)G7P_SUBMIT_MAX_SRC_PITCH *
                               (uint64_t)G7P_SUBMIT_MAX_SRC_HEIGHT * 4u,
               "source DMA size matches max 4096x2304 XRGB8888");
_Static_assert(G7P_DST_SIZE == (uint64_t)G7P_SUBMIT_MAX_DST_PITCH *
                               (uint64_t)G7P_SUBMIT_MAX_DST_HEIGHT * 4u,
               "destination DMA size matches max 4096x2304 30-bit output");
_Static_assert((G7P_PARAMS_SIZE & (G7P_PAGE_SIZE - 1u)) == 0u &&
               (G7P_CDM_SIZE & (G7P_PAGE_SIZE - 1u)) == 0u &&
               (G7P_SRC_SIZE & (G7P_PAGE_SIZE - 1u)) == 0u &&
               (G7P_DST_SIZE & (G7P_PAGE_SIZE - 1u)) == 0u &&
               (G7P_USC_HELPER_SIZE & (G7P_PAGE_SIZE - 1u)) == 0u &&
               (G7P_USC_CODE_SIZE & (G7P_PAGE_SIZE - 1u)) == 0u,
               "all private DMA allocations must be strict 16 KiB multiples");
_Static_assert(((G7P_SRC_PAGES + G7P_UAT_CHUNK_PAGES - 1u) / G7P_UAT_CHUNK_PAGES) == 3u &&
               ((G7P_DST_PAGES + G7P_UAT_CHUNK_PAGES - 1u) / G7P_UAT_CHUNK_PAGES) == 3u &&
               G7P_TOTAL_USER_PAGES == 4612u &&
               G7P_UAT_MAP_SLOTS + G7P_GOP_DST_UAT_SLOTS + 464u + 9u + 8u <=
                   AGXW_KERNEL_UAT_MAX_MAPPINGS,
               "present VM + GOP_DST + 2D + 3D + G15C job must stay <= 512 UAT mappings");
_Static_assert(G7P_PARAMS_VA == UINT64_C(0x4000000000) &&
               G7P_GOP_DST_VA == UINT64_C(0x4600000000) &&
               G7P_SRC_VA == UINT64_C(0x5000000000) &&
               G7P_DST_VA == UINT64_C(0x6000000000) &&
               G7P_USC_HELPER_VA == UINT64_C(0x10000000000),
               "present shader fixed VA contract");
_Static_assert(G7P_PARAMS_VA - G7P_PAGE_SIZE >= G7P_KMD_HOLE1_END &&
               G7P_PARAMS_VA + G7P_PARAMS_SIZE + G7P_PAGE_SIZE <= G7P_CDM_VA &&
               G7P_CDM_VA + G7P_CDM_SIZE + G7P_PAGE_SIZE <= G7P_GOP_DST_VA &&
               G7P_GOP_DST_VA - G7P_PAGE_SIZE >= UINT64_C(0x4408000000) &&
               G7P_GOP_DST_VA + G7P_DST_SIZE + G7P_PAGE_SIZE <= G7P_SRC_VA &&
               G7P_SRC_VA + G7P_SRC_SIZE + G7P_PAGE_SIZE <= G7P_DST_VA &&
               G7P_DST_VA + G7P_DST_SIZE + G7P_PAGE_SIZE <= G7P_KMD_HOLE2_START,
               "data spans must lie between KMD holes with unmapped guard pages");
_Static_assert(G7P_USC_HELPER_VA - G7P_PAGE_SIZE >= G7P_KMD_HOLE2_END &&
               G7P_USC_HELPER_VA + G7P_USC_HELPER_SIZE + G7P_PAGE_SIZE <= G7P_USC_CODE_VA &&
               G7P_USC_CODE_VA + G7P_USC_CODE_SIZE + G7P_PAGE_SIZE <= G7P_USC_WINDOW_END &&
               G7P_USC_CODE_VA + G7P_USC_CODE_SIZE + G7P_PAGE_SIZE <= G7P_USER_VA_END,
               "USC spans must lie inside 4 GiB USC window with unmapped guard pages");

struct g7p_span_spec {
    uint64_t va;
    uint64_t pa;
    uint8_t *cpu;
    uint64_t size;
    uint32_t pages;
    uint8_t  writable;
    uint8_t  pad[3];
};

struct g7p_submit_state {
    struct agxw_g17_job job;
    struct g7_agx_shared_job *shared;
    struct agxw_kernel_uat_mapper user_vm;
    uint64_t scratch_pages[G7P_UAT_CHUNK_PAGES];
    struct ntasi_agx_uat_path_snapshot scratch_journal[G7P_UAT_CHUNK_PAGES];

    struct agxw_g17_boot *boot;
    struct agxw_kernel_uat_page ttb0_root;
    struct agxw_kernel_uat_page ttb1_root;

    struct agxw_g17_job_memory params_mem;
    struct agxw_g17_job_memory cdm_mem;
    struct agxw_g17_job_memory src_mem;
    struct agxw_g17_job_memory dst_mem;
    struct agxw_g17_job_memory usc_helper_mem;
    struct agxw_g17_job_memory usc_code_mem;

    struct g7_present_shader_meta meta;
    uint8_t cmd_scratch[G7P_COMPUTE_CMD_BYTES];
    uint8_t cdm_scratch[G7P_CDM_DISPATCH_BYTES];
    uint8_t params_scratch[G7P_PARAMS_BYTES];

    uint64_t cached_counter_hz;
    uint64_t cached_startup_ticks;
    uint64_t cached_normal_ticks;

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
    uint64_t gop_dst_pa;
    uint64_t gop_dst_bytes;
    uint64_t last_gpu_start;
    uint64_t last_gpu_end;
    uint64_t last_elapsed_us;
    uint8_t  attempted;
    uint8_t  initialized;
    uint8_t  closed;
    uint8_t  faulted;
    uint8_t  gop_dst_mapped;
    uint8_t  steady_vm_verified;
    uint8_t  pad_tail[2];
};

static struct g7p_submit_state g_psub;

static const struct ntasi_agx_uat_params g7p_uat_geom42 = {42u, 42u};

#ifdef G7P_HOST_TEST_RESET
void g7_present_submit_test_reset(void)
{
    memset(&g_psub, 0, sizeof(g_psub));
}
#endif

static struct agxw_g17_job *psub_job(void)
{
    return g_psub.shared != NULL ? &g_psub.shared->job : &g_psub.job;
}

static int psub_fail(int err, int32_t upstream)
{
    g_psub.last_error = err;
    g_psub.last_upstream_status = upstream;
    return err;
}

static void st_le32(uint8_t *p, uint32_t v)
{
    agxw_vol_st32(p, 0u, v);
}

static void st_le64(uint8_t *p, uint64_t v)
{
    agxw_vol_st32(p, 0u, (uint32_t)(v & UINT64_C(0xffffffff)));
    agxw_vol_st32(p, 4u, (uint32_t)(v >> 32));
}

static uint32_t ld_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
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
    if (((pa | size) & (G7P_PAGE_SIZE - 1u)) != 0u)
        return 0;
    if (pa >= G7P_PHYS_LIMIT || size > G7P_PHYS_LIMIT - pa)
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

static void zero_u64_aligned(void *dst, uint64_t bytes)
{
    volatile uint64_t *p = (volatile uint64_t *)dst;
    uint64_t count = bytes >> 3;
    uint64_t i;

    for (i = 0u; i < count; ++i)
        p[i] = 0u;
}

static void copy_u64_aligned(void *dst, const void *src, uint64_t bytes)
{
    volatile uint64_t *d = (volatile uint64_t *)dst;
    const uint64_t *s = (const uint64_t *)src;
    uint64_t count = bytes >> 3;
    uint64_t i;

    for (i = 0u; i < count; ++i)
        d[i] = s[i];
}

/* Strict-aligned 64-byte GPR bursts feed Normal-NC write-combining buffers
 * without FP/SIMD registers or unaligned stur qN (which clang -O2 -mstrict-align
 * audit rejects), while keeping volatile stores for unaligned head/tail words. */
static void copy_u32_to_dma(uint32_t *dst, const uint32_t *src, uint32_t count)
{
#if defined(_M_ARM64) || defined(__aarch64__)
    while (count > 0u && (((uintptr_t)dst & 15u) != 0u)) {
        *(volatile uint32_t *)dst = *src;
        dst++;
        src++;
        count--;
    }
    if (count >= 16u && (((uintptr_t)src & 7u) == 0u)) {
        uint32_t rem = count >> 4;
        __asm__ volatile (
            "1:\n\t"
            "ldp x9, x10, [%[s]]\n\t"
            "ldp x11, x12, [%[s], #16]\n\t"
            "ldp x13, x14, [%[s], #32]\n\t"
            "ldp x15, x16, [%[s], #48]\n\t"
            "add %[s], %[s], #64\n\t"
            "stp x9, x10, [%[d]]\n\t"
            "stp x11, x12, [%[d], #16]\n\t"
            "stp x13, x14, [%[d], #32]\n\t"
            "stp x15, x16, [%[d], #48]\n\t"
            "add %[d], %[d], #64\n\t"
            "subs %w[rem], %w[rem], #1\n\t"
            "b.ne 1b\n\t"
            : [s] "+&r"(src), [d] "+&r"(dst), [rem] "+&r"(rem)
            :
            : "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "cc", "memory"
        );
        count &= 15u;
    }
    while (count >= 2u && ((((uintptr_t)dst | (uintptr_t)src) & 7u) == 0u)) {
        *(volatile uint64_t *)(void *)dst = *(const uint64_t *)(const void *)src;
        dst += 2u;
        src += 2u;
        count -= 2u;
    }
    while (count > 0u) {
        *(volatile uint32_t *)dst = *src;
        dst++;
        src++;
        count--;
    }
#else
    uint32_t i = 0u;

    if ((((uintptr_t)dst | (uintptr_t)src) & 7u) == 0u) {
        volatile uint64_t *d64 = (volatile uint64_t *)(void *)dst;
        const uint64_t *s64 = (const uint64_t *)(const void *)src;
        uint32_t pairs = count >> 1;
        for (i = 0u; i < pairs; ++i)
            d64[i] = s64[i];
        i <<= 1;
    }
    if (i < count) {
        volatile uint32_t *d32 = (volatile uint32_t *)dst;
        for (; i < count; ++i)
            d32[i] = src[i];
    }
#endif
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
        G7P_ERR_LOG("g7p_boot_state",
                    boot != NULL ? (uint64_t)boot->running : 0u,
                    boot != NULL ? (uint64_t)boot->faulted : 0u,
                    boot != NULL ? (uint64_t)boot->config.is_g15c : 0u);
        return G7P_SUBMIT_ERR_STATE;
    }
    if (ops == NULL || ops->allocate == NULL || ops->read_physical == NULL) {
        G7P_ERR_LOG("g7p_job_ops",
                    ops != NULL ? 1u : 0u,
                    (ops != NULL && ops->allocate != NULL) ? 1u : 0u,
                    (ops != NULL && ops->read_physical != NULL) ? 1u : 0u);
        return G7P_SUBMIT_ERR_ARGUMENT;
    }
    if (boot->ops.barrier == NULL || boot->ops.tlbi_all == NULL ||
        boot->ops.clean_poc == NULL || boot->ops.sleep_us == NULL ||
        boot->ops.counter == NULL) {
        G7P_ERR_LOG("g7p_boot_ops",
                    boot->ops.clean_poc != NULL ? 1u : 0u,
                    boot->ops.barrier != NULL ? 1u : 0u,
                    boot->ops.counter != NULL ? 1u : 0u);
        return G7P_SUBMIT_ERR_STATE;
    }
    if (counter_hz(boot) == 0u)
        return G7P_SUBMIT_ERR_STATE;
    if (boot->config.regions[AGXW_G17_REGION_TTBS].cpu == NULL ||
        boot->config.regions[AGXW_G17_REGION_TTBS].size < AGXW_G15C_TTBS_MIN ||
        boot->config.regions[AGXW_G17_REGION_HANDOFF].cpu == NULL ||
        boot->config.regions[AGXW_G17_REGION_HANDOFF].size < AGXW_G15C_HANDOFF_MIN)
        return G7P_SUBMIT_ERR_STATE;
    uops = &boot->config.uat_ops;
    if (uops->context == NULL || uops->allocate_page == NULL ||
        uops->free_page == NULL || uops->read64 == NULL ||
        uops->write64 == NULL || uops->sync_tlbi == NULL ||
        uops->resolve_page == NULL)
        return G7P_SUBMIT_ERR_STATE;
    if (shared != NULL) {
        if (boot->ops.tlbi_asid == NULL)
            return G7P_SUBMIT_ERR_STATE;
        if (shared->faulted)
            return G7P_SUBMIT_ERR_FAULT;
        if (shared->closed || shared->vms[0].bound)
            return G7P_SUBMIT_ERR_STATE;
        if (shared->busy)
            return G7P_SUBMIT_ERR_BUSY;
        if (!shared->opened) {
            if (boot->job_contexts != 0u)
                return G7P_SUBMIT_ERR_BUSY;
        } else {
            if (shared->boot != boot ||
                shared->context < G7P_CTX_MIN || shared->context > G7P_CTX_MAX ||
                boot->job_contexts != (UINT64_C(1) << shared->context))
                return G7P_SUBMIT_ERR_STATE;
            if (!agxw_g15_job_handoff_ready(&shared->job))
                return G7P_SUBMIT_ERR_BUSY;
        }
        return G7P_SUBMIT_OK;
    }
    if (boot->job_contexts != 0u)
        return G7P_SUBMIT_ERR_BUSY;
    return G7P_SUBMIT_OK;
}

static int validate_bundle(const struct g7_present_shader_bundle *bundle)
{
    const struct g7_present_shader_meta *m;
    uint32_t want_w1, want_w2, want_w3;

    if (bundle == NULL || bundle->usc_helper_page == NULL ||
        bundle->usc_code_image == NULL || bundle->ioto_program == NULL ||
        bundle->code_container == NULL || bundle->main_binary == NULL)
        return G7P_SUBMIT_ERR_BUNDLE;

    m = &bundle->meta;
    if (m->magic != G7P_BUNDLE_MAGIC || m->version != G7P_BUNDLE_VERSION)
        return G7P_SUBMIT_ERR_BUNDLE;
    if (m->params_va != G7P_PARAMS_VA || m->src_va != G7P_SRC_VA ||
        m->dst_va != G7P_DST_VA || m->usc_helper_va != G7P_USC_HELPER_VA ||
        m->usc_code_va != G7P_USC_CODE_VA)
        return G7P_SUBMIT_ERR_BUNDLE;
    if (m->ioto_va != m->usc_code_va + G7P_USC_IOTO_OFF ||
        m->container_va != m->usc_code_va + G7P_USC_CODE_OFF ||
        m->shader_va != m->container_va + m->entry_offset)
        return G7P_SUBMIT_ERR_BUNDLE;
    if ((m->ioto_va & 63u) != 0u || (m->shader_va & 63u) != 0u)
        return G7P_SUBMIT_ERR_BUNDLE;
    if (m->ioto_bytes == 0u || m->ioto_bytes > G7P_USC_CODE_OFF ||
        m->container_bytes == 0u ||
        m->container_bytes > (uint32_t)(G7P_USC_CODE_SIZE - G7P_USC_CODE_OFF) ||
        m->entry_offset >= m->container_bytes ||
        m->main_bytes == 0u || m->main_bytes > m->container_bytes - m->entry_offset)
        return G7P_SUBMIT_ERR_BUNDLE;
    if (m->nr_gprs == 0u || m->scratch_size != 0u ||
        m->threadgroup_memory_bytes != 0u || m->agx3b_instrs == 0u)
        return G7P_SUBMIT_ERR_BUNDLE;
    if (m->local_size[0] != G7P_LOCAL_SIZE_X ||
        m->local_size[1] != G7P_LOCAL_SIZE_Y ||
        m->local_size[2] != G7P_LOCAL_SIZE_Z)
        return G7P_SUBMIT_ERR_BUNDLE;
    if (m->launch_template_word0 >= (UINT32_C(1) << 27) ||
        m->launch_template_word1 >= (UINT32_C(1) << 22))
        return G7P_SUBMIT_ERR_BUNDLE;

    want_w1 = (uint32_t)(((m->ioto_va >> 38) & UINT64_C(0x3ff)) << 22) |
              m->launch_template_word1;
    want_w2 = (uint32_t)(m->ioto_va >> 6);
    want_w3 = UINT32_C(0x40000000) | (uint32_t)((m->ioto_va >> 40) & UINT64_C(0xff));
    if (m->cdm_header_hal200[0] != m->launch_template_word0 ||
        m->cdm_header_hal200[1] != want_w1 ||
        m->cdm_header_hal200[2] != want_w2 ||
        m->cdm_header_hal200[3] != want_w3)
        return G7P_SUBMIT_ERR_BUNDLE;
    if (m->cdm_barrier_strong_wide != UINT32_C(0x600215fe) ||
        m->cdm_terminate != UINT32_C(0x40000000))
        return G7P_SUBMIT_ERR_BUNDLE;

    if (memcmp(bundle->usc_code_image + G7P_USC_IOTO_OFF,
               bundle->ioto_program, m->ioto_bytes) != 0 ||
        memcmp(bundle->usc_code_image + G7P_USC_CODE_OFF,
               bundle->code_container, m->container_bytes) != 0 ||
        memcmp(bundle->code_container + m->entry_offset,
               bundle->main_binary, m->main_bytes) != 0)
        return G7P_SUBMIT_ERR_BUNDLE;

    return G7P_SUBMIT_OK;
}

static int select_context(const struct agxw_g17_boot *boot, uint32_t *ctx_out)
{
    uint32_t ctx;

    for (ctx = G7P_CTX_MIN; ctx <= G7P_CTX_MAX; ++ctx) {
        uint64_t pair[2] = {0u, 0u};
        if ((boot->job_contexts & (UINT64_C(1) << ctx)) != 0u)
            continue;
        if (agxw_g17_boot_read_context(boot, ctx, pair) != 0)
            return G7P_SUBMIT_ERR_STATE;
        if (pair[0] == 0u && pair[1] == 0u) {
            *ctx_out = ctx;
            return G7P_SUBMIT_OK;
        }
    }
    G7P_ERR_LOG("g7p_no_ctx", boot->job_contexts, 0u, 0u);
    return G7P_SUBMIT_ERR_BUSY;
}

static int alloc_private_dma(const struct agxw_g17_job_ops *ops,
                             uint64_t bytes,
                             struct agxw_g17_job_memory *out)
{
    struct agxw_g17_job_memory mem;
    int st;

    if (bytes == 0u || (bytes & (G7P_PAGE_SIZE - 1u)) != 0u)
        return psub_fail(G7P_SUBMIT_ERR_ALLOC, 0);

    memset(&mem, 0, sizeof(mem));
    uint32_t purpose = out == &g_psub.dst_mem ? G7P_MEM_READBACK : AGXW_G17_JOB_MEM_BUNDLE;
    st = ops->allocate(ops->context, purpose, bytes, &mem);
    if (st != 0 || mem.bytes != bytes ||
        !cpu_span_valid(mem.cpu, bytes) ||
        !phys_span_valid(mem.physical, bytes)) {
        G7P_ERR_LOG("g7p_dma_alloc", (uint64_t)(uint32_t)st, bytes, mem.physical);
        return psub_fail(G7P_SUBMIT_ERR_ALLOC, st);
    }
    *out = mem;
    return G7P_SUBMIT_OK;
}

static int alloc_user_root(struct agxw_g17_boot *boot,
                           const struct agxw_g17_job_ops *ops,
                           struct agxw_kernel_uat_page *out_page)
{
    const struct agxw_kernel_uat_ops *uops = &boot->config.uat_ops;
    struct agxw_kernel_uat_page page;
    struct agxw_g17_job_memory mem;
    int32_t st;
    uint32_t idx;

    memset(&page, 0, sizeof(page));
    st = uops->allocate_page(uops->context, 1u, &page);
    if (st == 0 && phys_span_valid(page.physical_address, G7P_PAGE_SIZE) &&
        page.cpu_cookie != 0u) {
        for (idx = 0u; idx < G7P_L1_ENTRIES; ++idx) {
            int32_t wst = uops->write64(uops->context, &page,
                                        idx * (uint32_t)sizeof(uint64_t), 0u);
            if (wst != 0) {
                G7P_ERR_LOG("g7p_root_zero", page.physical_address, idx,
                            (uint64_t)(uint32_t)wst);
                return psub_fail(G7P_SUBMIT_ERR_UAT, wst);
            }
        }
        {
            uint64_t check = UINT64_MAX;
            int32_t rst = uops->read64(uops->context, &page, 0u, &check);
            if (rst != 0 || check != 0u) {
                G7P_ERR_LOG("g7p_root_verify", page.physical_address,
                            (uint64_t)(uint32_t)rst, check);
                return psub_fail(G7P_SUBMIT_ERR_UAT, rst);
            }
        }
        *out_page = page;
        return G7P_SUBMIT_OK;
    }

    memset(&mem, 0, sizeof(mem));
    st = ops->allocate(ops->context, AGXW_G17_JOB_MEM_ROOT, G7P_PAGE_SIZE, &mem);
    if (st != 0 || !cpu_span_valid(mem.cpu, G7P_PAGE_SIZE) ||
        !phys_span_valid(mem.physical, G7P_PAGE_SIZE) ||
        mem.bytes != G7P_PAGE_SIZE) {
        G7P_ERR_LOG("g7p_root_alloc", (uint64_t)(uint32_t)st, mem.physical, mem.bytes);
        return psub_fail(G7P_SUBMIT_ERR_ALLOC, st);
    }
    zero_u64_aligned(mem.cpu, G7P_PAGE_SIZE);
    agxw_boot_clean_poc(boot, mem.cpu, (size_t)G7P_PAGE_SIZE);
    agxw_boot_barrier(boot);
    out_page->physical_address = mem.physical;
    out_page->cpu_cookie = (uint64_t)(uintptr_t)mem.cpu;
    out_page->platform_cookie = 0u;
    return G7P_SUBMIT_OK;
}

static int validate_spans(const struct agxw_g17_boot *boot,
                          const struct g7p_span_spec *spans,
                          uint32_t span_count)
{
    const struct agxw_hardware_profile *prof = agxw_profile_lookup(AGXW_PROFILE_J516C);
    uint32_t i, j;

    if (prof == NULL)
        return G7P_SUBMIT_ERR_STATE;
    if (spans == NULL || span_count != G7P_SPAN_COUNT)
        return G7P_SUBMIT_ERR_ARGUMENT;

    for (i = 0u; i < span_count; ++i) {
        if (!cpu_span_valid(spans[i].cpu, spans[i].size) ||
            !phys_span_valid(spans[i].pa, spans[i].size))
            return G7P_SUBMIT_ERR_ALLOC;
        if (spans[i].pages == 0u ||
            (uint64_t)spans[i].pages * G7P_PAGE_SIZE != spans[i].size)
            return G7P_SUBMIT_ERR_ALLOC;
        if ((spans[i].va & (G7P_PAGE_SIZE - 1u)) != 0u ||
            !agxw_profile_user_range(prof, spans[i].va, spans[i].size))
            return G7P_SUBMIT_ERR_UAT;
        for (j = i + 1u; j < span_count; ++j) {
            if (ranges_overlap(spans[i].va, spans[i].size,
                               spans[j].va, spans[j].size) ||
                ranges_overlap(spans[i].pa, spans[i].size,
                               spans[j].pa, spans[j].size) ||
                ranges_overlap((uint64_t)(uintptr_t)spans[i].cpu, spans[i].size,
                               (uint64_t)(uintptr_t)spans[j].cpu, spans[j].size))
                return G7P_SUBMIT_ERR_ALLOC;
        }
        for (j = 0u; j < AGXW_G17_REGIONS; ++j) {
            if (ranges_overlap(spans[i].pa, spans[i].size,
                               boot->config.regions[j].physical,
                               boot->config.regions[j].size))
                return G7P_SUBMIT_ERR_ALLOC;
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
                            G7P_PAGE_SIZE)))
            return G7P_SUBMIT_ERR_ALLOC;
    }
    return G7P_SUBMIT_OK;
}

static int probe_span_phys(const struct agxw_g17_job_ops *ops,
                           const struct g7p_span_spec *sp)
{
    uint32_t word = 0u;
    uint64_t tail_pa = sp->pa + sp->size - sizeof(word);
    int st;

    st = ops->read_physical(ops->context, sp->pa, &word, (uint32_t)sizeof(word));
    if (st != 0) {
        G7P_ERR_LOG("g7p_rphys_head", sp->pa, sp->va, (uint64_t)(uint32_t)st);
        return psub_fail(G7P_SUBMIT_ERR_READ_PHYS, st);
    }
    if (tail_pa != sp->pa) {
        st = ops->read_physical(ops->context, tail_pa, &word, (uint32_t)sizeof(word));
        if (st != 0) {
            G7P_ERR_LOG("g7p_rphys_tail", tail_pa, sp->va, (uint64_t)(uint32_t)st);
            return psub_fail(G7P_SUBMIT_ERR_READ_PHYS, st);
        }
    }
    return G7P_SUBMIT_OK;
}

static int map_span_chunked(const struct g7p_span_spec *sp,
                            const struct ntasi_agx_uat_prot *prot)
{
    uint32_t done = 0u;

    if (sp->pages == 0u || (uint64_t)sp->pages * G7P_PAGE_SIZE != sp->size)
        return psub_fail(G7P_SUBMIT_ERR_UAT, 0);

    while (done < sp->pages) {
        uint32_t chunk = sp->pages - done;
        uint32_t i;
        int32_t ust;

        if (chunk > G7P_UAT_CHUNK_PAGES)
            chunk = G7P_UAT_CHUNK_PAGES;
        for (i = 0u; i < chunk; ++i) {
            g_psub.scratch_pages[i] =
                sp->pa + (uint64_t)(done + i) * G7P_PAGE_SIZE;
        }
        ust = agxw_kernel_uat_map_pages(&g_psub.user_vm,
                                        sp->va + (uint64_t)done * G7P_PAGE_SIZE,
                                        g_psub.scratch_pages, chunk,
                                        prot, g_psub.scratch_journal, chunk);
        if (ust != AGXW_KERNEL_UAT_OK) {
            G7P_ERR_LOG("g7p_uat_map", sp->va + (uint64_t)done * G7P_PAGE_SIZE,
                        sp->pa + (uint64_t)done * G7P_PAGE_SIZE,
                        (uint64_t)(uint32_t)ust);
            return psub_fail(G7P_SUBMIT_ERR_UAT, ust);
        }
        done += chunk;
    }
    return G7P_SUBMIT_OK;
}

static int verify_unmapped_page(uint64_t va)
{
    uint64_t got_pa = 0u;
    uint64_t got_pte = 0u;
    int32_t ust;

    ust = agxw_kernel_uat_translate(&g_psub.user_vm, va, &got_pa, &got_pte);
    if (ust != NTASI_AGX_UAT_ERR_UNMAPPED) {
        G7P_ERR_LOG("g7p_guard_mapped", va, got_pa, (uint64_t)(uint32_t)ust);
        return psub_fail(G7P_SUBMIT_ERR_UAT, ust == 0 ? -1 : ust);
    }
    return G7P_SUBMIT_OK;
}

static int verify_all_guards(void)
{
    static const uint64_t guards[G7P_GUARD_COUNT] = {
        G7P_ZERO_PAGE_VA,
        G7P_PARAMS_VA - G7P_PAGE_SIZE,
        G7P_PARAMS_VA + G7P_PARAMS_SIZE,
        G7P_CDM_VA - G7P_PAGE_SIZE,
        G7P_CDM_VA + G7P_CDM_SIZE,
        G7P_SRC_VA - G7P_PAGE_SIZE,
        G7P_SRC_VA + G7P_SRC_SIZE,
        G7P_DST_VA - G7P_PAGE_SIZE,
        G7P_DST_VA + G7P_DST_SIZE,
        G7P_USC_HELPER_VA - G7P_PAGE_SIZE,
        G7P_USC_HELPER_VA + G7P_USC_HELPER_SIZE,
        G7P_USC_CODE_VA - G7P_PAGE_SIZE,
        G7P_USC_CODE_VA + G7P_USC_CODE_SIZE,
    };
    uint32_t i;

    for (i = 0u; i < G7P_GUARD_COUNT; ++i) {
        int st = verify_unmapped_page(guards[i]);
        if (st != G7P_SUBMIT_OK)
            return st;
    }
    return G7P_SUBMIT_OK;
}

static int verify_span_pages(const struct g7p_span_spec *sp,
                             const struct ntasi_agx_uat_prot *prot,
                             uint32_t *verified_pages_io)
{
    uint32_t i;

    for (i = 0u; i < sp->pages; ++i) {
        uint64_t va = sp->va + (uint64_t)i * G7P_PAGE_SIZE;
        uint64_t want_pa = sp->pa + (uint64_t)i * G7P_PAGE_SIZE;
        uint64_t want_pte = 0u;
        uint64_t got_pa = 0u;
        uint64_t got_pte = 0u;
        int32_t ust;

        ust = ntasi_agx_uat_pte_encode(&g7p_uat_geom42, want_pa, prot, &want_pte);
        if (ust != NTASI_AGX_UAT_OK) {
            G7P_ERR_LOG("g7p_pte_encode", va, want_pa, (uint64_t)(uint32_t)ust);
            return psub_fail(G7P_SUBMIT_ERR_UAT, ust);
        }
        ust = agxw_kernel_uat_translate(&g_psub.user_vm, va, &got_pa, &got_pte);
        if (ust != AGXW_KERNEL_UAT_OK || got_pa != want_pa || got_pte != want_pte) {
            G7P_ERR_LOG("g7p_uat_verify", va, got_pa, got_pte);
            return psub_fail(G7P_SUBMIT_ERR_UAT, ust != 0 ? ust : -1);
        }
        if (verified_pages_io != NULL)
            (*verified_pages_io)++;
    }
    return G7P_SUBMIT_OK;
}

static void encode_params_block_zc(const struct g7_present *p,
                                   uint64_t src_gpu_va,
                                   uint64_t dst_gpu_va,
                                   uint32_t flags,
                                   uint32_t source_epoch,
                                   uint8_t out[G7P_PARAMS_BYTES])
{
    st_le32(out + 0x00u, p->src_width);
    st_le32(out + 0x04u, p->src_height);
    st_le32(out + 0x08u, p->src_pitch);
    st_le32(out + 0x0cu, p->dst_width);
    st_le32(out + 0x10u, p->dst_height);
    st_le32(out + 0x14u, p->dst_pitch);
    st_le32(out + 0x18u, p->dst_x);
    st_le32(out + 0x1cu, p->dst_y);
    st_le32(out + 0x20u, p->first_row);
    st_le32(out + 0x24u, p->row_count);
    st_le64(out + 0x28u, src_gpu_va);
    st_le64(out + 0x30u, dst_gpu_va);
    st_le32(out + 0x38u, flags);
    st_le32(out + 0x3cu, source_epoch);
}

static int encode_cdm_stream(const struct g7_present_shader_meta *meta,
                             uint32_t dst_width, uint32_t row_count,
                             uint8_t out[G7P_CDM_DISPATCH_BYTES])
{
    uint32_t groups_x, groups_y;
    uint32_t global_x, global_y, global_z;
    uint32_t word0;

    if (meta == NULL || dst_width == 0u || row_count == 0u ||
        dst_width > G7P_SUBMIT_MAX_DST_PITCH ||
        row_count > G7P_SUBMIT_MAX_DST_HEIGHT)
        return G7P_SUBMIT_ERR_BOUNDS;

    groups_x = (dst_width + (G7P_LOCAL_SIZE_X - 1u)) / G7P_LOCAL_SIZE_X;
    groups_y = (row_count + (G7P_LOCAL_SIZE_Y - 1u)) / G7P_LOCAL_SIZE_Y;
    global_x = groups_x * G7P_LOCAL_SIZE_X;
    global_y = groups_y * G7P_LOCAL_SIZE_Y;
    global_z = 1u;

    word0 = meta->cdm_header_hal200[0];
    if (global_y < 2u && global_z < 2u)
        word0 &= UINT32_C(0xfff1ffff);

    st_le32(out + 0x00u, word0);
    st_le32(out + 0x04u, meta->cdm_header_hal200[1]);
    st_le32(out + 0x08u, meta->cdm_header_hal200[2]);
    st_le32(out + 0x0cu, meta->cdm_header_hal200[3]);
    st_le32(out + 0x10u, global_x);
    st_le32(out + 0x14u, global_y);
    st_le32(out + 0x18u, global_z);
    st_le32(out + 0x1cu, G7P_LOCAL_SIZE_X);
    st_le32(out + 0x20u, G7P_LOCAL_SIZE_Y);
    st_le32(out + 0x24u, G7P_LOCAL_SIZE_Z);
    st_le32(out + 0x28u, meta->cdm_barrier_strong_wide);
    st_le32(out + 0x2cu, meta->cdm_terminate);
    return G7P_SUBMIT_OK;
}

static void encode_compute_uapi_cmd(uint8_t out[G7P_COMPUTE_CMD_BYTES])
{
    memset(out, 0, G7P_COMPUTE_CMD_BYTES);
    /* struct drm_asahi_cmd_compute: flags=0, sampler_count=0,
     * cdm_ctrl_stream_base (+0x08), cdm_ctrl_stream_end (+0x10). */
    st_le64(out + 0x08u, G7P_CDM_VA);
    st_le64(out + 0x10u, G7P_CDM_VA + G7P_CDM_DISPATCH_BYTES);
}

static int verify_phys_exact(uint64_t va, const uint8_t *expected,
                             uint32_t bytes, const char *err_tag)
{
    struct agxw_g17_job *job = psub_job();
    uint8_t readback[48];
    uint64_t page_pa = 0u;
    uint64_t pte = 0u;
    uint32_t off = 0u;
    int32_t ust;
    int st;

    if (bytes == 0u || bytes > G7P_PARAMS_BYTES)
        return psub_fail(G7P_SUBMIT_ERR_INVALID_CMD, 0);

    ust = agxw_kernel_uat_translate(&g_psub.user_vm, va, &page_pa, &pte);
    if (ust != AGXW_KERNEL_UAT_OK) {
        G7P_ERR_LOG(err_tag, va, 0u, (uint64_t)(uint32_t)ust);
        return psub_fail(G7P_SUBMIT_ERR_UAT, ust);
    }

    while (off < bytes) {
        uint32_t chunk = bytes - off;
        if (chunk > (uint32_t)sizeof(readback))
            chunk = (uint32_t)sizeof(readback);
        memset(readback, 0, sizeof(readback));
        st = job->ops.read_physical(job->ops.context,
                                    page_pa + off, readback, chunk);
        if (st != 0) {
            G7P_ERR_LOG(err_tag, page_pa + off, (uint64_t)chunk, (uint64_t)(uint32_t)st);
            return psub_fail(G7P_SUBMIT_ERR_READ_PHYS, st);
        }
        if (memcmp(readback, expected + off, chunk) != 0) {
            G7P_ERR_LOG(err_tag, va + off, (uint64_t)ld_le32(readback),
                        (uint64_t)ld_le32(expected + off));
            return psub_fail(G7P_SUBMIT_ERR_INVALID_CMD, -1);
        }
        off += chunk;
    }
    return G7P_SUBMIT_OK;
}

static void log_compute_fault(const char *tag_name, int status, uint64_t tag,
                              uint64_t elapsed_us, uint32_t polls)
{
    const struct agxw_g15_boot_state *bs =
        (g_psub.boot != NULL) ? (const struct agxw_g15_boot_state *)g_psub.boot->g15 : NULL;

    G7P_ERR_LOG(tag_name, ((uint64_t)(uint32_t)status << 32) | (tag & UINT64_C(0xffffffff)),
                elapsed_us, (uint64_t)polls);
    if (bs != NULL) {
        G7P_ERR_LOG("g7p_fault_gmmu", bs->first_fault_status, bs->first_fault_addr,
                    ((uint64_t)bs->halted << 32) | (uint64_t)bs->last_error_words[0]);
        G7P_ERR_LOG("g7p_fault_diag", bs->diag_words[4], bs->diag_words[5],
                    bs->diag_words[6]);
    }
}

static int terminal_fault(const char *tag_name, int err, int32_t upstream,
                          int job_stop_status, uint64_t detail,
                          int capture_snapshot, uint64_t elapsed_us,
                          uint32_t polls)
{
    if (g_psub.shared != NULL) {
        g7_agx_shared_job_fault(g_psub.shared, upstream, job_stop_status,
                                detail, capture_snapshot);
    } else {
        if (capture_snapshot && g_psub.boot != NULL && g_psub.boot->g15 != NULL &&
            !g_psub.boot->powered_off) {
            agxw_g15_boot_clear_fault_capture(g_psub.boot);
            agxw_g15_boot_capture_fault_snapshot(g_psub.boot);
        }
        if (g_psub.job.published && !g_psub.job.faulted)
            agxw_g15_job_fail_stop(&g_psub.job, job_stop_status, detail);
    }
    log_compute_fault(tag_name, upstream != 0 ? upstream : err, detail,
                      elapsed_us, polls);
    g_psub.faulted = 1u;
    return psub_fail(err, upstream);
}

static int validate_present_params_ex(const struct g7_present *p,
                                      uint64_t src_gpu_va,
                                      uint64_t dst_gpu_va,
                                      const uint32_t *source,
                                      uint32_t *src_y_first_out,
                                      uint32_t *src_y_last_out)
{
    uint64_t src_span_pixels;
    uint64_t src_span_bytes;
    uint64_t y_first, y_last;
    const struct agxw_g17_job_memory *priv[G7P_SPAN_COUNT];
    uint32_t i;

    if (p == NULL)
        return G7P_SUBMIT_ERR_ARGUMENT;

    if (dst_gpu_va != 0u && dst_gpu_va != G7P_DST_VA) {
        if (dst_gpu_va != G7P_GOP_DST_VA || !g_psub.gop_dst_mapped)
            return G7P_SUBMIT_ERR_ARGUMENT;
    }

    if (p->src_width == 0u || p->src_width > G7P_SUBMIT_MAX_SRC_WIDTH ||
        p->src_height == 0u || p->src_height > G7P_SUBMIT_MAX_SRC_HEIGHT ||
        p->src_pitch < p->src_width || p->src_pitch > G7P_SUBMIT_MAX_SRC_PITCH)
        return G7P_SUBMIT_ERR_BOUNDS;

    if (p->dst_width == 0u || p->dst_height == 0u ||
        p->dst_pitch == 0u || p->dst_pitch > G7P_SUBMIT_MAX_DST_PITCH)
        return G7P_SUBMIT_ERR_BOUNDS;

    if (p->dst_x > p->dst_pitch || p->dst_width > p->dst_pitch - p->dst_x)
        return G7P_SUBMIT_ERR_BOUNDS;

    if (p->dst_y > G7P_SUBMIT_MAX_DST_HEIGHT ||
        p->dst_height > G7P_SUBMIT_MAX_DST_HEIGHT - p->dst_y)
        return G7P_SUBMIT_ERR_BOUNDS;

    if (dst_gpu_va == G7P_GOP_DST_VA) {
        uint64_t dst_end_bytes =
            (uint64_t)(p->dst_y + p->dst_height) * (uint64_t)p->dst_pitch * UINT64_C(4);
        if (dst_end_bytes == 0u || dst_end_bytes > g_psub.gop_dst_bytes)
            return G7P_SUBMIT_ERR_BOUNDS;
    }

    if (p->row_count == 0u || p->first_row >= p->dst_height ||
        p->row_count > p->dst_height - p->first_row)
        return G7P_SUBMIT_ERR_BOUNDS;

    if ((uint64_t)p->dst_width * (uint64_t)p->src_width > (uint64_t)UINT32_MAX ||
        (uint64_t)p->dst_height * (uint64_t)p->src_height > (uint64_t)UINT32_MAX)
        return G7P_SUBMIT_ERR_BOUNDS;

    y_first = ((uint64_t)p->first_row * (uint64_t)p->src_height) / (uint64_t)p->dst_height;
    y_last = ((uint64_t)(p->first_row + p->row_count - 1u) * (uint64_t)p->src_height) /
             (uint64_t)p->dst_height;
    if (y_first > y_last || y_last >= (uint64_t)p->src_height)
        return G7P_SUBMIT_ERR_BOUNDS;

    src_span_pixels = y_last * (uint64_t)p->src_pitch + (uint64_t)p->src_width;
    src_span_bytes = src_span_pixels * UINT64_C(4);
    if (src_span_bytes == 0u || src_span_bytes > G7P_SRC_SIZE)
        return G7P_SUBMIT_ERR_BOUNDS;

    if (source != NULL) {
        if (src_gpu_va != 0u && src_gpu_va != G7P_SRC_VA)
            return G7P_SUBMIT_ERR_ARGUMENT;
        if (!cpu_span_valid(source, src_span_bytes))
            return G7P_SUBMIT_ERR_BOUNDS;

        /* Reject source pointers aliasing any private GPU DMA surface. */
        priv[0] = &g_psub.params_mem;
        priv[1] = &g_psub.cdm_mem;
        priv[2] = &g_psub.src_mem;
        priv[3] = &g_psub.dst_mem;
        priv[4] = &g_psub.usc_helper_mem;
        priv[5] = &g_psub.usc_code_mem;
        for (i = 0u; i < G7P_SPAN_COUNT; ++i) {
            if (ranges_overlap((uint64_t)(uintptr_t)source, src_span_bytes,
                               (uint64_t)(uintptr_t)priv[i]->cpu, priv[i]->bytes))
                return G7P_SUBMIT_ERR_ARGUMENT;
        }
        if (g_psub.gop_dst_mapped &&
            ranges_overlap((uint64_t)(uintptr_t)source, src_span_bytes,
                           g_psub.gop_dst_pa, g_psub.gop_dst_bytes))
            return G7P_SUBMIT_ERR_ARGUMENT;
        if (g_psub.shared != NULL) {
            for (i = 0u; i < g_psub.shared->span_count; ++i) {
                if (g_psub.shared->spans[i].cpu != 0u &&
                    ranges_overlap((uint64_t)(uintptr_t)source, src_span_bytes,
                                   (uint64_t)g_psub.shared->spans[i].cpu,
                                   g_psub.shared->spans[i].size))
                    return G7P_SUBMIT_ERR_ARGUMENT;
            }
        }
    } else {
        uint64_t full_bytes = (uint64_t)p->src_height * (uint64_t)p->src_pitch * UINT64_C(4);
        uint64_t first_off = y_first * (uint64_t)p->src_pitch * UINT64_C(4);
        uint64_t first_pg;
        uint64_t last_pg;
        uint64_t pg;

        if (src_gpu_va == 0u || src_gpu_va == G7P_SRC_VA ||
            src_gpu_va == G7P_ZERO_PAGE_VA ||
            (src_gpu_va & (G7P_PAGE_SIZE - UINT64_C(1))) != 0u)
            return G7P_SUBMIT_ERR_ARGUMENT;
        if (full_bytes == 0u || full_bytes > G7P_SRC_SIZE ||
            src_gpu_va > G7P_USER_VA_END || full_bytes > G7P_USER_VA_END - src_gpu_va)
            return G7P_SUBMIT_ERR_BOUNDS;
        if (ranges_overlap(src_gpu_va, full_bytes, G7P_ZERO_PAGE_VA, G7P_PAGE_SIZE) ||
            ranges_overlap(src_gpu_va, full_bytes, G7P_PARAMS_VA, G7P_PARAMS_SIZE) ||
            ranges_overlap(src_gpu_va, full_bytes, G7P_CDM_VA, G7P_CDM_SIZE) ||
            ranges_overlap(src_gpu_va, full_bytes, G7P_GOP_DST_VA, G7P_DST_SIZE) ||
            ranges_overlap(src_gpu_va, full_bytes, G7P_SRC_VA, G7P_SRC_SIZE) ||
            ranges_overlap(src_gpu_va, full_bytes, G7P_DST_VA, G7P_DST_SIZE) ||
            ranges_overlap(src_gpu_va, full_bytes, G7P_USC_HELPER_VA, G7P_USC_HELPER_SIZE) ||
            ranges_overlap(src_gpu_va, full_bytes, G7P_USC_CODE_VA, G7P_USC_CODE_SIZE))
            return G7P_SUBMIT_ERR_ARGUMENT;

        /* Prove every touched 16 KiB page of src_gpu_va is mapped in VM_present's UAT. */
        first_pg = (src_gpu_va + first_off) & ~(G7P_PAGE_SIZE - UINT64_C(1));
        last_pg = (src_gpu_va + src_span_bytes - UINT64_C(1)) & ~(G7P_PAGE_SIZE - UINT64_C(1));
        for (pg = first_pg; pg <= last_pg; pg += G7P_PAGE_SIZE) {
            uint64_t pa = 0u, pte = 0u;
            if (agxw_kernel_uat_translate(&g_psub.user_vm, pg, &pa, &pte) != AGXW_KERNEL_UAT_OK)
                return G7P_SUBMIT_ERR_UAT;
        }
    }

    *src_y_first_out = (uint32_t)y_first;
    *src_y_last_out = (uint32_t)y_last;
    return G7P_SUBMIT_OK;
}

static void clean_all_open_buffers(struct agxw_g17_boot *boot)
{
    agxw_boot_clean_poc(boot, g_psub.params_mem.cpu, (size_t)G7P_PARAMS_SIZE);
    agxw_boot_clean_poc(boot, g_psub.cdm_mem.cpu, (size_t)G7P_CDM_SIZE);
    agxw_boot_clean_poc(boot, g_psub.src_mem.cpu, (size_t)G7P_SRC_SIZE);
    agxw_boot_clean_poc(boot, g_psub.dst_mem.cpu, (size_t)G7P_DST_SIZE);
    agxw_boot_clean_poc(boot, g_psub.usc_helper_mem.cpu, (size_t)G7P_USC_HELPER_SIZE);
    agxw_boot_clean_poc(boot, g_psub.usc_code_mem.cpu, (size_t)G7P_USC_CODE_SIZE);
    agxw_boot_barrier(boot);
}

static int present_open_common(struct agxw_g17_boot *boot,
                               const struct agxw_g17_job_ops *ops,
                               struct g7_agx_shared_job *shared)
{
    struct g7p_span_spec spans[G7P_SPAN_COUNT];
    struct g7_agx_shared_span shared_spans[G7P_SPAN_COUNT + 2u];
    struct ntasi_agx_uat_prot prot_rw;
    struct ntasi_agx_uat_prot prot_ro;
    struct agxw_g17_job_vm job_vm;
    struct agxw_g17_job *job;
    uint64_t ttbat_check[2] = {0u, 0u};
    uint32_t ctx = 0u;
    uint32_t pre_verified = 0u;
    uint32_t verified = 0u;
    uint32_t i;
    int attach_existing;
    int st;
    int32_t ust;

    if (g_psub.initialized || g_psub.attempted || g_psub.closed || g_psub.faulted)
        return psub_fail(G7P_SUBMIT_ERR_STATE, 0);

    st = validate_boot_and_ops(boot, ops, shared);
    if (st != G7P_SUBMIT_OK)
        return psub_fail(st, 0);

    st = validate_bundle(&g7_present_compiled_bundle);
    if (st != G7P_SUBMIT_OK)
        return psub_fail(st, 0);

    attach_existing = (shared != NULL && shared->opened) ? 1 : 0;
    if (attach_existing) {
        ctx = shared->context;
    } else {
        st = select_context(boot, &ctx);
        if (st != G7P_SUBMIT_OK)
            return psub_fail(st, 0);
    }

    if (ntasi_agx_uat_user_protection(true, true, &prot_rw) != NTASI_AGX_UAT_OK ||
        ntasi_agx_uat_user_protection(true, false, &prot_ro) != NTASI_AGX_UAT_OK)
        return psub_fail(G7P_SUBMIT_ERR_UAT, 0);

    memset(&g_psub, 0, sizeof(g_psub));
    g_psub.attempted = 1u;
    g_psub.boot = boot;
    g_psub.shared = shared;
    g_psub.context = ctx;
    g_psub.meta = g7_present_compiled_bundle.meta;
    g_psub.cached_counter_hz = counter_hz(boot);
    g_psub.cached_startup_ticks = us_to_ticks(boot, G7P_SUBMIT_STARTUP_TIMEOUT_US);
    g_psub.cached_normal_ticks = us_to_ticks(boot, G7P_SUBMIT_NORMAL_TIMEOUT_US);
    job = psub_job();

    /* Allocate private owned DMA surfaces in strict 16 KiB multiples. */
    if ((st = alloc_private_dma(ops, G7P_PARAMS_SIZE, &g_psub.params_mem)) != G7P_SUBMIT_OK ||
        (st = alloc_private_dma(ops, G7P_CDM_SIZE, &g_psub.cdm_mem)) != G7P_SUBMIT_OK ||
        (st = alloc_private_dma(ops, G7P_SRC_SIZE, &g_psub.src_mem)) != G7P_SUBMIT_OK ||
        (st = alloc_private_dma(ops, G7P_DST_SIZE, &g_psub.dst_mem)) != G7P_SUBMIT_OK ||
        (st = alloc_private_dma(ops, G7P_USC_HELPER_SIZE, &g_psub.usc_helper_mem)) != G7P_SUBMIT_OK ||
        (st = alloc_private_dma(ops, G7P_USC_CODE_SIZE, &g_psub.usc_code_mem)) != G7P_SUBMIT_OK) {
        g_psub.faulted = 1u;
        return st;
    }

    spans[0] = (struct g7p_span_spec){
        G7P_PARAMS_VA, g_psub.params_mem.physical, g_psub.params_mem.cpu,
        G7P_PARAMS_SIZE, G7P_PARAMS_PAGES, 0u, {0u, 0u, 0u}};
    spans[1] = (struct g7p_span_spec){
        G7P_CDM_VA, g_psub.cdm_mem.physical, g_psub.cdm_mem.cpu,
        G7P_CDM_SIZE, G7P_CDM_PAGES, 0u, {0u, 0u, 0u}};
    spans[2] = (struct g7p_span_spec){
        G7P_SRC_VA, g_psub.src_mem.physical, g_psub.src_mem.cpu,
        G7P_SRC_SIZE, G7P_SRC_PAGES, 0u, {0u, 0u, 0u}};
    spans[3] = (struct g7p_span_spec){
        G7P_DST_VA, g_psub.dst_mem.physical, g_psub.dst_mem.cpu,
        G7P_DST_SIZE, G7P_DST_PAGES, 1u, {0u, 0u, 0u}};
    spans[4] = (struct g7p_span_spec){
        G7P_USC_HELPER_VA, g_psub.usc_helper_mem.physical, g_psub.usc_helper_mem.cpu,
        G7P_USC_HELPER_SIZE, G7P_USC_HELPER_PAGES, 0u, {0u, 0u, 0u}};
    spans[5] = (struct g7p_span_spec){
        G7P_USC_CODE_VA, g_psub.usc_code_mem.physical, g_psub.usc_code_mem.cpu,
        G7P_USC_CODE_SIZE, G7P_USC_CODE_PAGES, 0u, {0u, 0u, 0u}};

    st = validate_spans(boot, spans, G7P_SPAN_COUNT);
    if (st != G7P_SUBMIT_OK) {
        g_psub.faulted = 1u;
        return psub_fail(st, 0);
    }

    for (i = 0u; i < G7P_SPAN_COUNT; ++i) {
        st = probe_span_phys(ops, &spans[i]);
        if (st != G7P_SUBMIT_OK) {
            g_psub.faulted = 1u;
            return st;
        }
    }

    /* Populate shader pages and zero working arenas when not pre-zeroed. */
    zero_u64_aligned(g_psub.params_mem.cpu, G7P_PARAMS_SIZE);
    zero_u64_aligned(g_psub.cdm_mem.cpu, G7P_CDM_SIZE);
    if ((ops->flags & AGXW_G17_JOB_ZEROED) == 0u) {
        zero_u64_aligned(g_psub.src_mem.cpu, G7P_SRC_SIZE);
        zero_u64_aligned(g_psub.dst_mem.cpu, G7P_DST_SIZE);
    }
    copy_u64_aligned(g_psub.usc_helper_mem.cpu,
                     g7_present_compiled_bundle.usc_helper_page,
                     G7P_USC_HELPER_SIZE);
    copy_u64_aligned(g_psub.usc_code_mem.cpu,
                     g7_present_compiled_bundle.usc_code_image,
                     G7P_USC_CODE_SIZE);

    /* Seed a valid 8x8 HAL200 CDM dispatch and 200-byte UAPI compute command
     * for agxw_g15_job_open_compute() admission (not executed on open). */
    st = encode_cdm_stream(&g_psub.meta, G7P_LOCAL_SIZE_X, G7P_LOCAL_SIZE_Y,
                           g_psub.cdm_scratch);
    if (st != G7P_SUBMIT_OK) {
        g_psub.faulted = 1u;
        return psub_fail(st, 0);
    }
    copy_u64_aligned(g_psub.cdm_mem.cpu, g_psub.cdm_scratch, G7P_CDM_DISPATCH_BYTES);
    encode_compute_uapi_cmd(g_psub.cmd_scratch);

    /* Allocate distinct 42/42 UAT roots for user_vm. */
    st = alloc_user_root(boot, ops, &g_psub.ttb0_root);
    if (st != G7P_SUBMIT_OK) {
        g_psub.faulted = 1u;
        return st;
    }
    st = alloc_user_root(boot, ops, &g_psub.ttb1_root);
    if (st != G7P_SUBMIT_OK) {
        g_psub.faulted = 1u;
        return st;
    }
    if (g_psub.ttb0_root.physical_address == g_psub.ttb1_root.physical_address) {
        g_psub.faulted = 1u;
        return psub_fail(G7P_SUBMIT_ERR_ALLOC, 0);
    }
    for (i = 0u; i < G7P_SPAN_COUNT; ++i) {
        if (ranges_overlap(spans[i].pa, spans[i].size,
                           g_psub.ttb0_root.physical_address, G7P_PAGE_SIZE) ||
            ranges_overlap(spans[i].pa, spans[i].size,
                           g_psub.ttb1_root.physical_address, G7P_PAGE_SIZE)) {
            g_psub.faulted = 1u;
            return psub_fail(G7P_SUBMIT_ERR_ALLOC, 0);
        }
    }

    if (shared != NULL) {
        for (i = 0u; i < G7P_SPAN_COUNT; ++i) {
            shared_spans[i].pa = spans[i].pa;
            shared_spans[i].cpu = (uintptr_t)spans[i].cpu;
            shared_spans[i].size = spans[i].size;
            shared_spans[i].role = G7_AGX_SHARED_ROLE_PRESENT;
            shared_spans[i].pad = 0u;
        }
        shared_spans[G7P_SPAN_COUNT + 0u] = (struct g7_agx_shared_span){
            g_psub.ttb0_root.physical_address, 0u, G7P_PAGE_SIZE,
            G7_AGX_SHARED_ROLE_PRESENT, 0u};
        shared_spans[G7P_SPAN_COUNT + 1u] = (struct g7_agx_shared_span){
            g_psub.ttb1_root.physical_address, 0u, G7P_PAGE_SIZE,
            G7_AGX_SHARED_ROLE_PRESENT, 0u};
        if (g7_agx_shared_job_check_disjoint(shared, shared_spans,
                                             G7P_SPAN_COUNT + 2u) != G7_AGX_SHARED_OK) {
            g_psub.faulted = 1u;
            return psub_fail(G7P_SUBMIT_ERR_ALLOC, 0);
        }
    }

    agxw_kernel_uat_init(&g_psub.user_vm, &boot->config.uat_ops);
    ust = agxw_kernel_uat_configure_geometry(&g_psub.user_vm,
                                             &g_psub.ttb0_root,
                                             &g_psub.ttb1_root,
                                             G7P_USER_VA_START,
                                             G7P_USER_VA_END,
                                             &g7p_uat_geom42);
    if (ust != AGXW_KERNEL_UAT_OK) {
        G7P_ERR_LOG("g7p_uat_cfg", g_psub.ttb0_root.physical_address,
                    g_psub.ttb1_root.physical_address, (uint64_t)(uint32_t)ust);
        g_psub.faulted = 1u;
        return psub_fail(G7P_SUBMIT_ERR_UAT, ust);
    }

    agxw_kernel_uat_batch_begin(&g_psub.user_vm);
    for (i = 0u; i < G7P_SPAN_COUNT; ++i) {
        const struct ntasi_agx_uat_prot *prot = spans[i].writable ? &prot_rw : &prot_ro;
        st = map_span_chunked(&spans[i], prot);
        if (st != G7P_SUBMIT_OK) {
            agxw_kernel_uat_batch_end(&g_psub.user_vm);
            g_psub.faulted = 1u;
            return st;
        }
    }
    agxw_kernel_uat_batch_end(&g_psub.user_vm);

    for (i = 0u; i < G7P_SPAN_COUNT; ++i) {
        const struct ntasi_agx_uat_prot *prot = spans[i].writable ? &prot_rw : &prot_ro;
        st = verify_span_pages(&spans[i], prot, &pre_verified);
        if (st != G7P_SUBMIT_OK) {
            g_psub.faulted = 1u;
            return st;
        }
    }
    if (pre_verified != G7P_TOTAL_USER_PAGES) {
        G7P_ERR_LOG("g7p_uat_cnt_pre", pre_verified, G7P_TOTAL_USER_PAGES, 0u);
        g_psub.faulted = 1u;
        return psub_fail(G7P_SUBMIT_ERR_UAT, -1);
    }
    st = verify_all_guards();
    if (st != G7P_SUBMIT_OK) {
        g_psub.faulted = 1u;
        return st;
    }

    g_psub.ttb0 = ntasi_agx_uat_ttbr_encode(g_psub.ttb0_root.physical_address,
                                            (uint16_t)ctx);
    g_psub.ttb1 = ntasi_agx_uat_ttbr_encode(g_psub.ttb1_root.physical_address,
                                            (uint16_t)ctx);

    clean_all_open_buffers(boot);

    if (!attach_existing) {
        st = agxw_g15_boot_publish_context(boot, ctx, g_psub.ttb0, g_psub.ttb1);
        if (st != 0) {
            G7P_ERR_LOG("g7p_publish_ctx", ctx, g_psub.ttb0, (uint64_t)(uint32_t)st);
            g_psub.faulted = 1u;
            return psub_fail(G7P_SUBMIT_ERR_PUBLISH, st);
        }

        if (agxw_g17_boot_read_context(boot, ctx, ttbat_check) != 0 ||
            ttbat_check[0] != g_psub.ttb0 || ttbat_check[1] != g_psub.ttb1) {
            G7P_ERR_LOG("g7p_ttbat_read", ctx, ttbat_check[0], ttbat_check[1]);
            g_psub.faulted = 1u;
            return psub_fail(G7P_SUBMIT_ERR_PUBLISH, -1);
        }

        memset(&job_vm, 0, sizeof(job_vm));
        job_vm.context = ctx;
        job_vm.ttb0 = g_psub.ttb0;
        job_vm.ttb1 = g_psub.ttb1;
        job_vm.mapper = &g_psub.user_vm;

        st = agxw_g15_job_open_compute(job, boot, ops, NULL, &job_vm,
                                       g_psub.cmd_scratch, G7P_COMPUTE_CMD_BYTES);
        if (st != 0) {
            G7P_ERR_LOG("g7p_job_open", (uint64_t)(uint32_t)st,
                        (uint64_t)job->trace.stage, job->trace.detail);
            if (shared != NULL) {
                g7_agx_shared_job_fault(shared, st, st, job->trace.detail, 0);
            } else if (job->published && !job->faulted) {
                agxw_g15_job_fail_stop(job, st, job->trace.detail);
            }
            g_psub.faulted = 1u;
            return psub_fail(G7P_SUBMIT_ERR_JOB_OPEN, st);
        }

        if (!job->published || job->faulted || !job->compute_owner ||
            !job->compute_installed ||
            (shared != NULL && (!job->common_ready || !job->graphics_ready)) ||
            !agxw_g15_job_retirement_proven(job)) {
            return terminal_fault("g7p_open_state", G7P_SUBMIT_ERR_JOB_OPEN,
                                  AGXW_G17_JOB_ERR_STATE, AGXW_G17_JOB_ERR_STATE,
                                  ctx, 0, 0u, 0u);
        }

        if (shared != NULL) {
            int rst = g7_agx_shared_job_register_open(shared, boot,
                                                      G7_AGX_SHARED_ROLE_PRESENT,
                                                      ctx, &g_psub.user_vm,
                                                      g_psub.ttb0, g_psub.ttb1,
                                                      shared_spans, G7P_SPAN_COUNT + 2u);
            if (rst != G7_AGX_SHARED_OK) {
                g_psub.faulted = 1u;
                return psub_fail(G7P_SUBMIT_ERR_JOB_OPEN, rst);
            }
        }
    } else {
        int ast = g7_agx_shared_job_attach_vm(shared, boot,
                                              G7_AGX_SHARED_ROLE_PRESENT,
                                              &g_psub.user_vm,
                                              g_psub.ttb0, g_psub.ttb1,
                                              shared_spans, G7P_SPAN_COUNT + 2u);
        if (ast != G7_AGX_SHARED_OK) {
            g_psub.faulted = 1u;
            return psub_fail(ast == G7_AGX_SHARED_ERR_PUBLISH
                                 ? G7P_SUBMIT_ERR_PUBLISH
                                 : G7P_SUBMIT_ERR_JOB_OPEN,
                             shared->last_upstream_status != 0
                                 ? shared->last_upstream_status
                                 : ast);
        }

        st = agxw_g15_job_check_compute_vm(job, &g_psub.user_vm,
                                           g_psub.cmd_scratch, G7P_COMPUTE_CMD_BYTES);
        if (st != 0) {
            return terminal_fault("g7p_attach_chk", G7P_SUBMIT_ERR_INVALID_CMD, st,
                                  AGXW_G17_JOB_ERR_TRANSLATE,
                                  job->refusal.detail.range_address, 0, 0u, 0u);
        }
    }

    /* Post-open / post-rebind UAT verification: confirm G15C job driver objects
     * did not clobber any present leaf PTE or unmapped guard page. */
    for (i = 0u; i < G7P_SPAN_COUNT; ++i) {
        const struct ntasi_agx_uat_prot *prot = spans[i].writable ? &prot_rw : &prot_ro;
        st = verify_span_pages(&spans[i], prot, &verified);
        if (st != G7P_SUBMIT_OK) {
            return terminal_fault("g7p_uat_post", st, g_psub.last_upstream_status,
                                  AGXW_G17_JOB_ERR_MAPPING, spans[i].va, 0, 0u, 0u);
        }
    }
    if (verified != G7P_TOTAL_USER_PAGES) {
        return terminal_fault("g7p_uat_cnt_post", G7P_SUBMIT_ERR_UAT, -1,
                              AGXW_G17_JOB_ERR_MAPPING, verified, 0, 0u, 0u);
    }
    st = verify_all_guards();
    if (st != G7P_SUBMIT_OK) {
        return terminal_fault("g7p_guard_post", st, g_psub.last_upstream_status,
                              AGXW_G17_JOB_ERR_MAPPING, G7P_DST_VA, 0, 0u, 0u);
    }

    /* Verify installed USC shader/helper heads are visible in physical RAM. */
    st = verify_phys_exact(G7P_USC_HELPER_VA,
                           g7_present_compiled_bundle.usc_helper_page,
                           48u, "g7p_usc_helper_phys");
    if (st != G7P_SUBMIT_OK) {
        return terminal_fault("g7p_usc_helper_phys", st, g_psub.last_upstream_status,
                              AGXW_G17_JOB_ERR_MAPPING, G7P_USC_HELPER_VA, 0, 0u, 0u);
    }
    st = verify_phys_exact(G7P_USC_CODE_VA,
                           g7_present_compiled_bundle.usc_code_image,
                           48u, "g7p_usc_code_phys");
    if (st != G7P_SUBMIT_OK) {
        return terminal_fault("g7p_usc_code_phys", st, g_psub.last_upstream_status,
                              AGXW_G17_JOB_ERR_MAPPING, G7P_USC_CODE_VA, 0, 0u, 0u);
    }

    g_psub.verified_pages = verified;
    g_psub.initialized = 1u;
    g_psub.last_error = G7P_SUBMIT_OK;
    g_psub.last_upstream_status = 0;
    return G7P_SUBMIT_OK;
}

int g7_present_open(struct agxw_g17_boot *boot,
                    const struct agxw_g17_job_ops *ops)
{
    return present_open_common(boot, ops, NULL);
}

int g7_present_open_shared(struct agxw_g17_boot *boot,
                           const struct agxw_g17_job_ops *ops,
                           struct g7_agx_shared_job *shared)
{
    if (shared == NULL)
        return psub_fail(G7P_SUBMIT_ERR_ARGUMENT, 0);
    return present_open_common(boot, ops, shared);
}

int g7_present_submit_map_gop(uint64_t phys_base, uint64_t bytes)
{
    const struct agxw_hardware_profile *prof;
    struct agxw_g17_boot *boot;
    struct agxw_g17_job *job;
    struct ntasi_agx_uat_prot prot_rw;
    struct g7p_span_spec sp;
    const struct agxw_g17_job_memory *priv[G7P_SPAN_COUNT];
    uint32_t gop_verified = 0u;
    uint32_t i;
    int st;

    if (g_psub.faulted || (g_psub.shared != NULL && g_psub.shared->faulted))
        return psub_fail(G7P_SUBMIT_ERR_FAULT, 0);
    if (!g_psub.initialized || g_psub.closed ||
        (g_psub.shared != NULL && g_psub.shared->closed))
        return psub_fail(G7P_SUBMIT_ERR_STATE, 0);

    boot = g_psub.boot;
    job = psub_job();
    if (!boot_live(boot) || !job->published || job->faulted)
        return psub_fail(G7P_SUBMIT_ERR_STATE, 0);

    if (g_psub.shared != NULL) {
        if (g_psub.shared->busy)
            return psub_fail(G7P_SUBMIT_ERR_BUSY, 0);
    } else {
        if (job->inflight_generation != 0u || job->inflight_count != 0u ||
            !agxw_g15_job_retirement_proven(job))
            return psub_fail(G7P_SUBMIT_ERR_BUSY, 0);
    }

    if (!phys_span_valid(phys_base, bytes) || bytes > G7P_DST_SIZE)
        return psub_fail(G7P_SUBMIT_ERR_BOUNDS, 0);

    if (g_psub.gop_dst_mapped) {
        if (g_psub.gop_dst_pa == phys_base && g_psub.gop_dst_bytes == bytes)
            return G7P_SUBMIT_OK;
        return psub_fail(G7P_SUBMIT_ERR_STATE, 0);
    }

    prof = agxw_profile_lookup(AGXW_PROFILE_J516C);
    if (prof == NULL || !agxw_profile_user_range(prof, G7P_GOP_DST_VA, bytes))
        return psub_fail(G7P_SUBMIT_ERR_UAT, 0);

    /* Prove external GOP span is strictly disjoint from all private DMA spans,
     * UAT roots, firmware carveouts, and any shared-job spans. */
    priv[0] = &g_psub.params_mem;
    priv[1] = &g_psub.cdm_mem;
    priv[2] = &g_psub.src_mem;
    priv[3] = &g_psub.dst_mem;
    priv[4] = &g_psub.usc_helper_mem;
    priv[5] = &g_psub.usc_code_mem;
    for (i = 0u; i < G7P_SPAN_COUNT; ++i) {
        if (ranges_overlap(phys_base, bytes, priv[i]->physical, priv[i]->bytes))
            return psub_fail(G7P_SUBMIT_ERR_ALLOC, 0);
    }
    if (ranges_overlap(phys_base, bytes, g_psub.ttb0_root.physical_address, G7P_PAGE_SIZE) ||
        ranges_overlap(phys_base, bytes, g_psub.ttb1_root.physical_address, G7P_PAGE_SIZE))
        return psub_fail(G7P_SUBMIT_ERR_ALLOC, 0);
    for (i = 0u; i < AGXW_G17_REGIONS; ++i) {
        if (ranges_overlap(phys_base, bytes,
                           boot->config.regions[i].physical,
                           boot->config.regions[i].size))
            return psub_fail(G7P_SUBMIT_ERR_ALLOC, 0);
    }
    if (ranges_overlap(phys_base, bytes,
                       boot->config.g15c_text.physical,
                       boot->config.g15c_text.size) ||
        ranges_overlap(phys_base, bytes,
                       boot->config.g15c_shared_ro.physical,
                       boot->config.g15c_shared_ro.size) ||
        (boot->config.lower_root.physical_address != 0u &&
         ranges_overlap(phys_base, bytes,
                        boot->config.lower_root.physical_address,
                        G7P_PAGE_SIZE)))
        return psub_fail(G7P_SUBMIT_ERR_ALLOC, 0);
    if (g_psub.shared != NULL) {
        for (i = 0u; i < g_psub.shared->span_count; ++i) {
            if (ranges_overlap(phys_base, bytes,
                               g_psub.shared->spans[i].pa,
                               g_psub.shared->spans[i].size))
                return psub_fail(G7P_SUBMIT_ERR_ALLOC, 0);
        }
    }

    if (verify_unmapped_page(G7P_GOP_DST_VA - G7P_PAGE_SIZE) != G7P_SUBMIT_OK ||
        verify_unmapped_page(G7P_GOP_DST_VA + bytes) != G7P_SUBMIT_OK)
        return g_psub.last_error;

    if (ntasi_agx_uat_user_protection(true, true, &prot_rw) != NTASI_AGX_UAT_OK)
        return psub_fail(G7P_SUBMIT_ERR_UAT, 0);

    sp = (struct g7p_span_spec){
        G7P_GOP_DST_VA, phys_base, NULL, bytes,
        (uint32_t)(bytes / G7P_PAGE_SIZE), 1u, {0u, 0u, 0u}
    };

    agxw_kernel_uat_batch_begin(&g_psub.user_vm);
    st = map_span_chunked(&sp, &prot_rw);
    agxw_kernel_uat_batch_end(&g_psub.user_vm);
    if (st != G7P_SUBMIT_OK)
        return st;

    if (boot->ops.tlbi_asid != NULL)
        boot->ops.tlbi_asid(boot->ops.context, g_psub.context);
    else
        boot->ops.tlbi_all(boot->ops.context);

    st = verify_span_pages(&sp, &prot_rw, &gop_verified);
    if (st != G7P_SUBMIT_OK || gop_verified != sp.pages) {
        return terminal_fault("g7p_gop_uat_verify", G7P_SUBMIT_ERR_UAT,
                              g_psub.last_upstream_status,
                              AGXW_G17_JOB_ERR_MAPPING, G7P_GOP_DST_VA,
                              0, 0u, 0u);
    }
    if (verify_unmapped_page(G7P_GOP_DST_VA - G7P_PAGE_SIZE) != G7P_SUBMIT_OK ||
        verify_unmapped_page(G7P_GOP_DST_VA + bytes) != G7P_SUBMIT_OK) {
        return terminal_fault("g7p_gop_guard", G7P_SUBMIT_ERR_UAT,
                              g_psub.last_upstream_status,
                              AGXW_G17_JOB_ERR_MAPPING, G7P_GOP_DST_VA,
                              0, 0u, 0u);
    }

    g_psub.gop_dst_pa = phys_base;
    g_psub.gop_dst_bytes = bytes;
    g_psub.gop_dst_mapped = 1u;
    g_psub.steady_vm_verified = 0u;
    g_psub.verified_pages += gop_verified;
    g_psub.last_error = G7P_SUBMIT_OK;
    g_psub.last_upstream_status = 0;
    return G7P_SUBMIT_OK;
}

/* This surface has no CPU writers after clean_all_open_buffers. Invalidate the
 * rendered rows plus one adjacent guard row above and below (clamped strictly
 * inside dst_mem) so top/bottom letterbox guards (e.g. 1280x800, 1920x1080) and
 * partial-band boundary guards (e.g. 1728x1117 full-panel) observe live DRAM
 * rather than stale CPU cache lines. Never clean stale CPU lines over GPU data. */
static void acquire_rows(const struct g7_present *p)
{
#if (defined(_M_ARM64) || defined(__aarch64__)) && !defined(__APPLE__)
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t step = (uintptr_t)4 << ((ctr >> 16) & 15u);
    uintptr_t pitch = (uintptr_t)p->dst_pitch * sizeof(uint32_t);
    uintptr_t base = (uintptr_t)g_psub.dst_mem.cpu;
    uintptr_t limit = base + (uintptr_t)G7P_DST_SIZE;
    uint32_t row_start = p->dst_y + p->first_row;
    uint32_t row_end = row_start + p->row_count;
    uintptr_t start = base + (uintptr_t)(row_start > 0u ? (row_start - 1u) : 0u) * pitch;
    uintptr_t end = base + (uintptr_t)row_end * pitch;
    if (pitch <= limit - end)
        end += pitch;
    if (end > limit)
        end = limit;
    for (uintptr_t v = start & ~(step - 1u); v < end; v += step)
        __asm__ volatile("dc ivac, %0" :: "r"(v) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)p;
#endif
}

int g7_present_submit_zc(const struct g7_present *params,
                         uint64_t src_gpu_va,
                         uint64_t dst_gpu_va,
                         uint32_t flags,
                         uint32_t source_epoch,
                         const uint32_t *source,
                         uint32_t **result)
{
    struct agxw_g17_boot *boot;
    struct agxw_g17_job *job;
    uint64_t ttbat_cur[2] = {0u, 0u};
    uint64_t start_ticks;
    uint64_t budget_ticks;
    uint64_t tag;
    uint64_t retired_tag;
    uint32_t src_y_first = 0u;
    uint32_t src_y_last = 0u;
    uint32_t expected_gen;
    uint32_t expected_retired;
    uint32_t max_polls;
    uint32_t polls = 0u;
    uint64_t dirty_off;
    uint64_t dirty_bytes;
    int st;

    if (result != NULL)
        *result = NULL;

    if (g_psub.faulted || (g_psub.shared != NULL && g_psub.shared->faulted)) {
        g_psub.faulted = 1u;
        return psub_fail(G7P_SUBMIT_ERR_FAULT, 0);
    }
    if (!g_psub.initialized || g_psub.closed ||
        (g_psub.shared != NULL && g_psub.shared->closed))
        return psub_fail(G7P_SUBMIT_ERR_STATE, 0);

    boot = g_psub.boot;
    job = psub_job();
    if (!boot_live(boot) || !job->published || job->faulted) {
        return terminal_fault("g7p_submit_state", G7P_SUBMIT_ERR_FAULT,
                              AGXW_G17_JOB_ERR_STATE, AGXW_G17_JOB_ERR_STATE,
                              boot != NULL ? (uint64_t)boot->faulted : 0u,
                              0, 0u, 0u);
    }

    /* Fail closed on invalid caller arguments/bounds before touching DMA or GPU. */
    if (params == NULL || result == NULL || (source == NULL && src_gpu_va == 0u))
        return psub_fail(G7P_SUBMIT_ERR_ARGUMENT, 0);

    st = validate_present_params_ex(params, src_gpu_va, dst_gpu_va, source,
                                    &src_y_first, &src_y_last);
    if (st != G7P_SUBMIT_OK)
        return psub_fail(st, 0);

    if (g_psub.shared != NULL) {
        int role_switched = (g_psub.shared->active_role != G7_AGX_SHARED_ROLE_PRESENT);
        int ast = g7_agx_shared_job_acquire(g_psub.shared, G7_AGX_SHARED_ROLE_PRESENT);
        if (ast == G7_AGX_SHARED_ERR_BUSY)
            return psub_fail(G7P_SUBMIT_ERR_BUSY, 0);
        if (ast != G7_AGX_SHARED_OK) {
            if (g_psub.shared->faulted) {
                g_psub.faulted = 1u;
                return psub_fail(G7P_SUBMIT_ERR_FAULT,
                                 g_psub.shared->last_upstream_status);
            }
            return psub_fail(G7P_SUBMIT_ERR_STATE,
                             g_psub.shared->last_upstream_status);
        }
        if (role_switched)
            g_psub.steady_vm_verified = 0u;
    } else {
        /* Never reuse private GPU buffers unless prior hardware work is proven retired. */
        if (job->inflight_generation != 0u ||
            job->inflight_count != 0u ||
            !agxw_g15_job_retirement_proven(job)) {
            return terminal_fault("g7p_not_retired", G7P_SUBMIT_ERR_BUSY,
                                  AGXW_G17_JOB_ERR_BUSY, AGXW_G17_JOB_ERR_BUSY,
                                  job->inflight_generation, 0, 0u, 0u);
        }

        if (agxw_g17_boot_read_context(boot, g_psub.context, ttbat_cur) != 0 ||
            ttbat_cur[0] != g_psub.ttb0 || ttbat_cur[1] != g_psub.ttb1) {
            return terminal_fault("g7p_ttbat_drift", G7P_SUBMIT_ERR_FAULT,
                                  AGXW_G17_JOB_ERR_STATE, AGXW_G17_JOB_ERR_STATE,
                                  ttbat_cur[0], 0, 0u, 0u);
        }
    }

    if (job->compute_generation >= G7P_MAX_GENERATION ||
        g_psub.submits >= G7P_MAX_GENERATION ||
        job->compute_retired >= G7P_MAX_GENERATION) {
        return terminal_fault("g7p_gen_exhaust", G7P_SUBMIT_ERR_STATE,
                              AGXW_G17_JOB_ERR_BUSY, AGXW_G17_JOB_ERR_STATE,
                              job->compute_generation, 0, 0u, 0u);
    }

    /* Stage 64-byte uniform (40-byte g7_present prefix + optional src/dst VAs),
     * HAL200 CDM control stream, and (when CPU-staged) touched source snapshot. */
    encode_params_block_zc(params, src_gpu_va, dst_gpu_va, flags, source_epoch,
                           g_psub.params_scratch);
    copy_u64_aligned(g_psub.params_mem.cpu, g_psub.params_scratch,
                     sizeof(g_psub.params_scratch));

    st = encode_cdm_stream(&g_psub.meta, params->dst_width, params->row_count,
                           g_psub.cdm_scratch);
    if (st != G7P_SUBMIT_OK) {
        g7_agx_shared_job_release(g_psub.shared);
        return psub_fail(st, 0);
    }
    copy_u64_aligned(g_psub.cdm_mem.cpu, g_psub.cdm_scratch, G7P_CDM_DISPATCH_BYTES);
    encode_compute_uapi_cmd(g_psub.cmd_scratch);

    if (source != NULL) {
        uint32_t *dst_src = (uint32_t *)(void *)g_psub.src_mem.cpu;
        uint32_t pitch = params->src_pitch;
        uint32_t width = params->src_width;

        if (pitch == width) {
            uint32_t row_span = src_y_last - src_y_first + 1u;
            uint32_t off_px = src_y_first * pitch;
            copy_u32_to_dma(dst_src + off_px, source + off_px, row_span * width);
        } else {
            uint32_t sy;
            for (sy = src_y_first; sy <= src_y_last; ++sy) {
                uint32_t off_px = sy * pitch;
                copy_u32_to_dma(dst_src + off_px, source + off_px, width);
            }
        }

        dirty_off = (uint64_t)src_y_first * (uint64_t)params->src_pitch * UINT64_C(4);
        dirty_bytes = ((uint64_t)(src_y_last - src_y_first) * (uint64_t)params->src_pitch +
                       (uint64_t)params->src_width) * UINT64_C(4);
        agxw_boot_clean_poc(boot, g_psub.src_mem.cpu + (size_t)dirty_off, (size_t)dirty_bytes);
    }

    agxw_boot_clean_poc(boot, g_psub.params_mem.cpu, sizeof(g_psub.params_scratch));
    agxw_boot_clean_poc(boot, g_psub.cdm_mem.cpu, G7P_CDM_DISPATCH_BYTES);
    agxw_boot_barrier(boot);

    /* Validate compute UAPI command against UAT and verify physical readback on
     * first frame after open, UAT remap, or shared-job VM switch; skip redundant
     * per-frame re-walks on steady-state UAT. */
    if (!g_psub.steady_vm_verified) {
        st = agxw_g15_job_check_compute_vm(job, &g_psub.user_vm,
                                           g_psub.cmd_scratch, G7P_COMPUTE_CMD_BYTES);
        if (st != 0) {
            return terminal_fault("g7p_check_vm", G7P_SUBMIT_ERR_INVALID_CMD, st,
                                  AGXW_G17_JOB_ERR_TRANSLATE,
                                  job->refusal.detail.range_address, 0, 0u, 0u);
        }

        st = verify_phys_exact(G7P_CDM_VA, g_psub.cdm_scratch,
                               G7P_CDM_DISPATCH_BYTES, "g7p_cdm_phys");
        if (st != G7P_SUBMIT_OK) {
            return terminal_fault("g7p_cdm_phys", st, g_psub.last_upstream_status,
                                  AGXW_G17_JOB_ERR_MAPPING, G7P_CDM_VA, 0, 0u, 0u);
        }

        st = verify_phys_exact(G7P_PARAMS_VA, g_psub.params_scratch,
                               (uint32_t)sizeof(g_psub.params_scratch), "g7p_params_phys");
        if (st != G7P_SUBMIT_OK) {
            return terminal_fault("g7p_params_phys", st, g_psub.last_upstream_status,
                                  AGXW_G17_JOB_ERR_MAPPING, G7P_PARAMS_VA, 0, 0u, 0u);
        }
        g_psub.steady_vm_verified = 1u;
    }

    expected_gen = job->compute_generation + 1u;
    expected_retired = job->compute_retired + 1u;
    tag = G7P_TAG_PREFIX | (uint64_t)(g_psub.submits + 1u);

    job->defer_doorbell = 0u;
    st = agxw_g15_job_submit_compute(job, g_psub.cmd_scratch,
                                     G7P_COMPUTE_CMD_BYTES, tag);
    if (st != 0) {
        int out_err = (job->faulted || boot->faulted)
                          ? G7P_SUBMIT_ERR_FAULT
                          : G7P_SUBMIT_ERR_SUBMIT;
        return terminal_fault("g7p_submit_kick", out_err, st,
                              st < 0 ? st : AGXW_G17_JOB_ERR_FIRMWARE,
                              tag, 0, 0u, 0u);
    }

    g_psub.submits++;
    g_psub.last_tag = tag;

    start_ticks = agxw_boot_ticks(boot);
    if (g_psub.retirements == 0u) {
        budget_ticks = g_psub.cached_startup_ticks != 0u
                           ? g_psub.cached_startup_ticks
                           : us_to_ticks(boot, G7P_SUBMIT_STARTUP_TIMEOUT_US);
        max_polls = G7P_SUBMIT_STARTUP_MAX_POLLS;
    } else {
        budget_ticks = g_psub.cached_normal_ticks != 0u
                           ? g_psub.cached_normal_ticks
                           : us_to_ticks(boot, G7P_SUBMIT_NORMAL_TIMEOUT_US);
        max_polls = G7P_SUBMIT_NORMAL_MAX_POLLS;
    }

    for (;;) {
        uint64_t now_ticks;
        uint64_t delta_ticks;
        int sv;

        retired_tag = ~tag;
        sv = agxw_g15_job_service(job, &retired_tag);
        polls++;

        now_ticks = agxw_boot_ticks(boot);
        delta_ticks = (now_ticks >= start_ticks) ? (now_ticks - start_ticks) : 0u;

        if (sv == AGXW_G17_JOB_SERVICE_RETIRED) {
            uint64_t gpu_s = 0u, gpu_e = 0u;
            uint64_t elapsed_us = ticks_to_us(boot, delta_ticks);

            if (retired_tag != tag ||
                job->compute_generation != expected_gen ||
                job->compute_retired != expected_retired ||
                job->inflight_generation != 0u ||
                job->inflight_count != 0u ||
                !agxw_g15_job_compute_generation_retired_proven(job, expected_gen) ||
                !agxw_g15_job_retirement_proven(job)) {
                g_psub.last_polls = polls;
                g_psub.last_elapsed_us = elapsed_us;
                return terminal_fault("g7p_retire_proof", G7P_SUBMIT_ERR_FAULT, sv,
                                      AGXW_G17_JOB_ERR_FIRMWARE, retired_tag,
                                      1, elapsed_us, polls);
            }

            agxw_boot_barrier(boot);
            if (dst_gpu_va != G7P_GOP_DST_VA)
                acquire_rows(params);
            (void)agxw_g15_job_read_compute_timestamps(job, expected_gen,
                                                       &gpu_s, &gpu_e);
            g_psub.retirements++;
            g_psub.last_generation = expected_gen;
            g_psub.last_polls = polls;
            g_psub.last_gpu_start = gpu_s;
            g_psub.last_gpu_end = gpu_e;
            g_psub.last_elapsed_us = elapsed_us;
            g_psub.last_error = G7P_SUBMIT_OK;
            g_psub.last_upstream_status = 0;
            g7_agx_shared_job_release(g_psub.shared);
            *result = (dst_gpu_va == G7P_GOP_DST_VA)
                          ? (uint32_t *)(void *)(uintptr_t)g_psub.gop_dst_pa
                          : (uint32_t *)(void *)g_psub.dst_mem.cpu;
            return G7P_SUBMIT_OK;
        }

        if (sv == AGXW_G17_JOB_SERVICE_PENDING) {
            if ((budget_ticks != 0u && delta_ticks >= budget_ticks) ||
                polls >= max_polls) {
                uint64_t elapsed_us = ticks_to_us(boot, delta_ticks);
                g_psub.last_polls = polls;
                g_psub.last_elapsed_us = elapsed_us;
                return terminal_fault("g7p_timeout", G7P_SUBMIT_ERR_TIMEOUT,
                                      AGXW_G17_JOB_ERR_TIMEOUT, AGXW_G17_JOB_ERR_TIMEOUT,
                                      tag, 1, elapsed_us, polls);
            }
            agxw_g17_boot_sleep(boot,
                                polls <= G7P_SUBMIT_FAST_POLL_COUNT
                                    ? G7P_SUBMIT_FAST_POLL_STEP_US
                                    : G7P_SUBMIT_POLL_STEP_US);
            continue;
        }

        {
            uint64_t elapsed_us = ticks_to_us(boot, delta_ticks);
            g_psub.last_polls = polls;
            g_psub.last_elapsed_us = elapsed_us;
            if (sv == AGXW_G17_JOB_ERR_TIMEOUT) {
                return terminal_fault("g7p_core_timeout", G7P_SUBMIT_ERR_TIMEOUT, sv,
                                      AGXW_G17_JOB_ERR_TIMEOUT, tag, 0, elapsed_us, polls);
            }
            return terminal_fault("g7p_fw_fault", G7P_SUBMIT_ERR_FAULT, sv,
                                  sv < 0 ? sv : AGXW_G17_JOB_ERR_FIRMWARE,
                                  tag, 1, elapsed_us, polls);
        }
    }
}

int g7_present_submit(const struct g7_present *params,
                      const uint32_t *source,
                      uint32_t **result)
{
    return g7_present_submit_zc(params, 0u, 0u, 0u, 0u, source, result);
}

void g7_present_close(void)
{
    if (!g_psub.initialized && g_psub.closed)
        return;

    if (g_psub.shared != NULL) {
        if (g_psub.initialized && !g_psub.faulted &&
            g_psub.shared->opened && !g_psub.shared->faulted &&
            g_psub.shared->busy &&
            g_psub.shared->active_role == G7_AGX_SHARED_ROLE_PRESENT) {
            g7_agx_shared_job_fault(g_psub.shared, AGXW_G17_JOB_ERR_STATE,
                                    AGXW_G17_JOB_ERR_STATE, g_psub.last_tag, 0);
            g_psub.faulted = 1u;
        }
    } else if (g_psub.initialized && !g_psub.faulted && g_psub.job.published) {
        if (g_psub.job.inflight_generation != 0u ||
            g_psub.job.inflight_count != 0u ||
            !agxw_g15_job_retirement_proven(&g_psub.job)) {
            agxw_g15_job_fail_stop(&g_psub.job, AGXW_G17_JOB_ERR_STATE,
                                   g_psub.last_tag);
            g_psub.faulted = 1u;
        }
    }

    g_psub.initialized = 0u;
    g_psub.closed = 1u;
}

void g7_present_submit_get_status(struct g7_present_submit_status *out)
{
    if (out == NULL)
        return;
    out->initialized = g_psub.initialized;
    out->closed = (g_psub.closed || (g_psub.shared != NULL && g_psub.shared->closed)) ? 1u : 0u;
    out->faulted = (g_psub.faulted || (g_psub.shared != NULL && g_psub.shared->faulted)) ? 1u : 0u;
    out->context = g_psub.context;
    out->verified_pages = g_psub.verified_pages;
    out->submits = g_psub.submits;
    out->retirements = g_psub.retirements;
    out->last_generation = g_psub.last_generation;
    out->last_polls = g_psub.last_polls;
    out->last_error = g_psub.last_error;
    out->last_upstream_status = g_psub.last_upstream_status;
    out->last_tag = g_psub.last_tag;
    out->ttb0 = g_psub.ttb0;
    out->ttb1 = g_psub.ttb1;
    out->last_gpu_start = g_psub.last_gpu_start;
    out->last_gpu_end = g_psub.last_gpu_end;
    out->last_elapsed_us = g_psub.last_elapsed_us;
}

int g7_present_get_vm_handles(struct g7_present_vm_handles *out)
{
    if (out == NULL)
        return G7P_SUBMIT_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    if (g_psub.faulted || (g_psub.shared != NULL && g_psub.shared->faulted))
        return G7P_SUBMIT_ERR_FAULT;
    if (!g_psub.initialized || g_psub.closed ||
        (g_psub.shared != NULL && g_psub.shared->closed))
        return G7P_SUBMIT_ERR_STATE;
    out->boot = g_psub.boot;
    out->job = psub_job();
    out->shared = g_psub.shared;
    out->user_vm = &g_psub.user_vm;
    out->context = g_psub.context;
    out->ttb0 = g_psub.ttb0;
    out->ttb1 = g_psub.ttb1;
    return G7P_SUBMIT_OK;
}

void g7_present_mark_faulted(void)
{
    g_psub.faulted = 1u;
}
