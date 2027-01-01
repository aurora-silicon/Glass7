/* SPDX-License-Identifier: MIT */
/*
 * Freestanding ARM64 G15C (J516c / T6031 / M3 Max / 26B123 & 26C60) v2
 * General-Purpose 3D TA/FS Render Engine submitter, shared-VM UAT manager,
 * 64 MiB LRU GPU resource cache, attested shader registry, and BAR2 MMIO
 * controller attached directly to VM_present.
 *
 * Pre-implementation failure model documented in RENDER3D_V2_FAILURE_MODES.md.
 * Zero float/double, zero _fltused, zero __chkstk, zero stur qN.
 */

#include "g7_render3d.h"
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

#if defined(_M_ARM64)
extern void g7_agx_log(const char *name, uint64_t a, uint64_t b, uint64_t c);
#define G73D_ERR_LOG(name, a, b, c) \
    g7_agx_log((name), (uint64_t)(a), (uint64_t)(b), (uint64_t)(c))
#else
#define G73D_ERR_LOG(name, a, b, c) \
    do {                            \
        (void)(name);               \
        (void)(a);                  \
        (void)(b);                  \
        (void)(c);                  \
    } while (0)
#endif

#define G73D_PHYS_LIMIT      (UINT64_C(1) << 42)
#define G73D_USER_VA_START   UINT64_C(0x4000)
#define G73D_USER_VA_END     ((UINT64_C(1) << 42) - UINT64_C(0x8000))
#define G73D_KMD_HOLE1_START UINT64_C(0x1002000000)
#define G73D_KMD_HOLE1_END   UINT64_C(0x1080000000)
#define G73D_KMD_HOLE2_START UINT64_C(0x7000000000)
#define G73D_KMD_HOLE2_END   UINT64_C(0x7100000000)
#define G73D_ZERO_PAGE_VA    UINT64_C(0x100000000)
#define G73D_USC_WINDOW_END  (G7_3D_USC_HELPER_VA + (UINT64_C(1) << 32))

#define G73D_VDM_PAGES       ((uint32_t)(G7_3D_VDM_SIZE / G7_3D_PAGE_SIZE))
#define G73D_DATA_PAGES      ((uint32_t)(G7_3D_DATA_SIZE / G7_3D_PAGE_SIZE))
#define G73D_POOL_PAGES      G7_3D_RES_POOL_PAGES
#define G73D_USC_CODE_PAGES  ((uint32_t)(G7_3D_USC_CODE_SIZE / G7_3D_PAGE_SIZE))
#define G73D_IOTO_PAGES      ((uint32_t)(G7_3D_IOTO_SIZE / G7_3D_PAGE_SIZE))

#define G73D_UAT_CHUNK_PAGES 1024u /* 16 MiB per mapping record (4 records for 64 MiB pool) */
#define G73D_MAX_SPANS       5u
#define G73D_MAX_GENERATION  UINT32_C(0xfffffeff)
#define G73D_TAG_PREFIX      UINT64_C(0x4737334400000000) /* "G73D" << 32 */

_Static_assert(G7_3D_PAGE_SIZE == NTASI_AGX_UAT_PAGE_SIZE, "16 KiB UAT granule");
_Static_assert(G73D_VDM_PAGES == 16u && G73D_DATA_PAGES == 64u &&
               G73D_POOL_PAGES == 4096u && G73D_USC_CODE_PAGES == 128u &&
               G73D_IOTO_PAGES == 16u,
               "3D arena page counts must match fixed 16 KiB geometry");
/* Guard & disjointness proofs against KMD holes, g7_present, g7_2d, legacy g7_render */
_Static_assert(G7_3D_VDM_VA - G7_3D_PAGE_SIZE >= UINT64_C(0x1000804000) &&
               G7_3D_VDM_VA + G7_3D_VDM_SIZE + G7_3D_PAGE_SIZE <= G73D_KMD_HOLE1_START,
               "3D VDM arena must be guarded inside compact aperture below KMD Hole 1");
_Static_assert(G7_3D_DATA_VA - G7_3D_PAGE_SIZE >= UINT64_C(0x4208000000) &&
               G7_3D_DATA_VA + G7_3D_DATA_SIZE + G7_3D_PAGE_SIZE <= G7_3D_RES_POOL_VA &&
               G7_3D_RES_POOL_VA + G7_3D_RES_POOL_SIZE + G7_3D_PAGE_SIZE <= UINT64_C(0x5000000000) &&
               G7_3D_RES_POOL_VA + G7_3D_RES_POOL_SIZE + G7_3D_PAGE_SIZE <= G73D_KMD_HOLE2_START,
               "3D data/pool arenas must be guarded & disjoint from g7_2d/g7_present/KMD holes");
_Static_assert(G7_3D_USC_CODE_VA - G7_3D_PAGE_SIZE >= UINT64_C(0x10000320000) &&
               G7_3D_USC_CODE_VA + G7_3D_USC_CODE_SIZE + G7_3D_PAGE_SIZE <= G7_3D_IOTO_VA &&
               G7_3D_IOTO_VA + G7_3D_IOTO_SIZE + G7_3D_PAGE_SIZE <= G73D_USC_WINDOW_END &&
               G7_3D_IOTO_VA + G7_3D_IOTO_SIZE + G7_3D_PAGE_SIZE <= G73D_USER_VA_END,
               "3D USC/IOTO arenas must be guarded inside 4 GiB USC window & disjoint from 2D");
_Static_assert(464u + 16u + 9u + 8u <= AGXW_KERNEL_UAT_MAX_MAPPINGS,
               "job(464)+present(16)+2d(9)+render3d(8) = 497 must fit 512 UAT mapping slots");

struct g73d_span_spec {
    uint64_t va;
    uint64_t pa;
    uint8_t *cpu;
    uint64_t size;
    uint32_t pages;
    uint8_t  writable;
    uint8_t  pad[3];
};

struct g73d_resource {
    uint8_t  in_use;
    uint8_t  resident;
    uint8_t  pinned;
    uint8_t  cpu_dirty;
    uint8_t  gpu_dirty;
    uint8_t  is_shared_external;
    uint8_t  linear;
    uint8_t  has_stencil;

    uint32_t res_kind; /* G7_3D_RES_KIND_RT / DEPTH / BUF / TEX */
    uint32_t res_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;          /* Guest linear pitch (color) */
    uint32_t gpu_pitch;      /* 16-B aligned GPU linear pitch */
    uint32_t fmt;            /* G7_3D_RT_FMT_* or G7_3D_TEX_FMT_* */
    uint32_t kind;           /* G7_3D_BUF_KIND_* or G7_3D_TEX_KIND_* */
    uint32_t depth_or_faces;
    uint32_t mip_levels;
    uint32_t stride;         /* VB stride or IB elem size */
    uint32_t size_bytes;
    uint32_t stencil_bytes;
    uint32_t pad0;

    uint64_t guest_gpa;
    uint32_t pool_page_start;
    uint32_t pool_page_count;
    uint32_t stencil_page_start;
    uint32_t stencil_page_count;

    uint64_t ext_gpu_va;
    uint64_t ext_pa;
    uint8_t *ext_cpu;
    uint64_t last_use_seq;
};

struct g73d_shader_slot {
    uint8_t  in_use;
    uint8_t  pad[3];
    uint8_t  vs_sha256[32];
    uint8_t  ps_sha256[32];
    struct g7_render3d_shader_meta meta;
    uint32_t usc_off;
    uint32_t usc_bytes;
    uint32_t vs_ioto_off;
    uint32_t fs_ioto_off;
    uint32_t bg_ioto_off;
    uint32_t eot_ioto_off;
    uint8_t  vit[G7_3D_DATA_VIT_MAX_BYTES];
    uint8_t  rodata[G7_3D_DATA_RODATA_MAX_BYTES];
    uint8_t  vs_ioto_tpl[G7_3D_IOTO_SLOT_BYTES];
    uint8_t  fs_ioto_tpl[G7_3D_IOTO_SLOT_BYTES];
};

struct g73d_pass_accum {
    int      rt_bound;
    int      has_work;
    int      color_slot;
    int      depth_slot;
    uint32_t width;
    uint32_t height;
    uint32_t color_flags;
    uint32_t depth_flags;
    uint32_t clear_color_en;
    uint32_t clear_color_argb;
    uint32_t clear_depth_en;
    uint32_t clear_depth_bits;
    uint32_t clear_stencil_en;
    uint8_t  clear_stencil_u8;
    uint8_t  pad[3];
    int      shader_slot;
    int      state_valid;
    G7_3D_CMD_SET_STATE cur_state;
    uint32_t cur_vs_const[G7_3D_MAX_CONST_VEC4 * 4u];
    uint32_t cur_vs_const_vec4;
    uint32_t cur_ps_const[G7_3D_MAX_CONST_VEC4 * 4u];
    uint32_t cur_ps_const_vec4;
    uint32_t draw_count;
    int      draw_shader_slots[G7_3D_MAX_DRAWS_PER_PASS];
};

struct g73d_state {
    struct g7_present_vm_handles vm;
    struct agxw_g17_job_ops job_ops;
    struct g7_render3d_guest_ops guest_ops;
    struct g7_render3d_va_map va;

    struct agxw_g17_job_memory vdm_mem;
    struct agxw_g17_job_memory data_mem;
    struct agxw_g17_job_memory pool_mem;
    struct agxw_g17_job_memory usc_code_mem;
    struct agxw_g17_job_memory ioto_mem;
    _Alignas(16) uint64_t pool_va;
    uint64_t pool_size;
    uint32_t pool_total_pages;
    uint8_t  pool_is_external;
    uint8_t  pad_pool[3];

    uint64_t scratch_pages[G73D_UAT_CHUNK_PAGES];
    struct ntasi_agx_uat_path_snapshot scratch_journal[G73D_UAT_CHUNK_PAGES];

    struct g73d_resource resources[G7_3D_MAX_CACHED_RESOURCES];
    uint8_t  pool_page_used[G73D_POOL_PAGES];
    uint32_t pool_pages_used;
    uint64_t lru_clock;

    struct g73d_shader_slot shaders[G7_3D_MAX_PINNED_SHADERS];
    uint32_t usc_bump_off;
    uint32_t ioto_next_slot;
    uint32_t pinned_shader_count;

    struct g73d_pass_accum pass;
    struct g7_render3d_draw_desc pass_draws[G7_3D_MAX_DRAWS_PER_PASS];
    uint32_t draw_vs_consts[G7_3D_MAX_DRAWS_PER_PASS][G7_3D_MAX_CONST_VEC4 * 4u];
    uint32_t draw_ps_consts[G7_3D_MAX_DRAWS_PER_PASS][G7_3D_MAX_CONST_VEC4 * 4u];
    uint8_t  cmd_scratch[G7_3D_RENDER_CMD_BYTES];
    uint8_t  ioto_patch_tmp[G7_3D_IOTO_SLOT_BYTES];
    uint8_t  ring_staging[G7_3D_RING_MAX_BYTES];

    /* MMIO shadow registers (+0x640..+0x67C) */
    uint32_t reg_ring_gpa_lo;
    uint32_t reg_ring_gpa_hi;
    uint32_t reg_ring_bytes;
    uint32_t completed_seq;
    uint32_t last_err;
    int32_t  last_upstream_status;
    uint32_t batch_count;
    uint32_t pass_count;
    uint32_t draw_count;
    uint32_t fault_count;
    uint32_t uploads;
    uint32_t readbacks;
    uint32_t evictions;
    uint32_t verified_pages;
    uint32_t last_vdm_bytes;
    uint64_t last_tag;
    uint64_t last_elapsed_us;
    uint64_t total_gpu_us;
    uint64_t cached_counter_hz;
    uint64_t cached_startup_ticks;
    uint64_t cached_normal_ticks;

    uint8_t  attempted;
    uint8_t  initialized;
    uint8_t  closed;
    uint8_t  faulted;
    uint8_t  busy;
    uint8_t  pad_tail[3];
};

static struct g73d_state g_r3d;
static const struct ntasi_agx_uat_params g73d_uat_geom42 = {42u, 42u};

#ifdef G7R3D_HOST_TEST_RESET
void g7_render3d_test_reset(void)
{
    memset(&g_r3d, 0, sizeof(g_r3d));
}
#endif

static uint32_t r3d_fail(uint32_t err, int32_t upstream)
{
    g_r3d.last_err = err;
    g_r3d.last_upstream_status = upstream;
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
    if (((pa | size) & (G7_3D_PAGE_SIZE - 1u)) != 0u)
        return 0;
    if (pa >= G73D_PHYS_LIMIT || size > G73D_PHYS_LIMIT - pa)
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

static void copy_bytes_to_dma(void *dst_v, const void *src_v, uint64_t bytes)
{
    uint8_t *dst = (uint8_t *)dst_v;
    const uint8_t *src = (const uint8_t *)src_v;

    if (bytes >= 8u && ((((uintptr_t)dst | (uintptr_t)src) & 7u) == 0u)) {
        volatile uint64_t *d64 = (volatile uint64_t *)(void *)dst;
        const uint64_t *s64 = (const uint64_t *)(const void *)src;
        uint64_t n64 = bytes >> 3;
        uint64_t i;
        for (i = 0u; i < n64; ++i)
            d64[i] = s64[i];
        dst += n64 << 3;
        src += n64 << 3;
        bytes &= 7u;
    }
    while (bytes > 0u) {
        *(volatile uint8_t *)dst = *src;
        dst++;
        src++;
        bytes--;
    }
}

/* ---- Non-snooping ARM64 cache coherency --------------------------------- */

static void g73d_clean_cached(struct agxw_g17_boot *boot, const void *p, uint64_t bytes)
{
    if (bytes == 0u)
        return;
#if (defined(_M_ARM64) || defined(__aarch64__)) && !defined(__APPLE__)
    (void)boot;
    {
        uint64_t ctr;
        uintptr_t step, start, end, v;
        __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
        step = (uintptr_t)4 << ((ctr >> 16) & 15u);
        start = (uintptr_t)p & ~(step - 1u);
        end = (uintptr_t)p + (uintptr_t)bytes;
        for (v = start; v < end; v += step)
            __asm__ volatile("dc cvac, %0" :: "r"(v) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
#else
    agxw_boot_clean_poc(boot, p, (size_t)bytes);
    agxw_boot_barrier(boot);
#endif
}

static void g73d_invalidate_cached(const void *p, uint64_t bytes)
{
    if (bytes == 0u)
        return;
#if (defined(_M_ARM64) || defined(__aarch64__)) && !defined(__APPLE__)
    {
        uint64_t ctr;
        uintptr_t step, start, end, v;
        __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
        step = (uintptr_t)4 << ((ctr >> 16) & 15u);
        start = (uintptr_t)p & ~(step - 1u);
        end = (uintptr_t)p + (uintptr_t)bytes;
        for (v = start; v < end; v += step)
            __asm__ volatile("dc ivac, %0" :: "r"(v) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
#else
    (void)p;
#endif
}

static void g73d_clean_invalidate_cached(struct agxw_g17_boot *boot,
                                         const void *p, uint64_t bytes)
{
    if (bytes == 0u)
        return;
#if (defined(_M_ARM64) || defined(__aarch64__)) && !defined(__APPLE__)
    (void)boot;
    {
        uint64_t ctr;
        uintptr_t step, start, end, v;
        __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
        step = (uintptr_t)4 << ((ctr >> 16) & 15u);
        start = (uintptr_t)p & ~(step - 1u);
        end = (uintptr_t)p + (uintptr_t)bytes;
        for (v = start; v < end; v += step)
            __asm__ volatile("dc civac, %0" :: "r"(v) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
#else
    agxw_boot_clean_poc(boot, p, (size_t)bytes);
    agxw_boot_barrier(boot);
#endif
}

/* ---- Timing & boot health helpers --------------------------------------- */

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

static uint32_t terminal_fault(const char *tag_name, uint32_t err, int32_t upstream,
                               int job_stop_status, uint64_t detail,
                               int capture_snapshot, uint64_t elapsed_us)
{
    if (g_r3d.vm.shared != NULL) {
        g7_agx_shared_job_fault(g_r3d.vm.shared, upstream, job_stop_status,
                                detail, capture_snapshot);
    } else {
        if (capture_snapshot && g_r3d.vm.boot != NULL && g_r3d.vm.boot->g15 != NULL &&
            !g_r3d.vm.boot->powered_off) {
            agxw_g15_boot_clear_fault_capture(g_r3d.vm.boot);
            agxw_g15_boot_capture_fault_snapshot(g_r3d.vm.boot);
        }
        if (g_r3d.vm.job != NULL && g_r3d.vm.job->published && !g_r3d.vm.job->faulted)
            agxw_g15_job_fail_stop(g_r3d.vm.job, job_stop_status, detail);
        g7_present_mark_faulted();
    }
    G73D_ERR_LOG(tag_name, ((uint64_t)(uint32_t)upstream << 32) | (uint64_t)err,
                 detail, elapsed_us);
    g_r3d.faulted = 1u;
    g_r3d.busy = 0u;
    g_r3d.fault_count++;
    return r3d_fail(err, upstream);
}

/* ---- UAT Allocation, Mapping & Guard Verification ----------------------- */

static uint32_t alloc_arena(const struct agxw_g17_job_ops *ops,
                            uint32_t purpose, uint64_t bytes,
                            struct agxw_g17_job_memory *out)
{
    struct agxw_g17_job_memory mem;
    int st;

    if (bytes == 0u || (bytes & (G7_3D_PAGE_SIZE - 1u)) != 0u)
        return r3d_fail(G7_3D_ERR_STATE, 0);
    memset(&mem, 0, sizeof(mem));
    st = ops->allocate(ops->context, purpose, bytes, &mem);
    if (st != 0 || mem.bytes != bytes ||
        !cpu_span_valid(mem.cpu, bytes) ||
        !phys_span_valid(mem.physical, bytes)) {
        G73D_ERR_LOG("g73d_alloc", (uint64_t)(uint32_t)st, bytes, mem.physical);
        return r3d_fail(G7_3D_ERR_RESOURCE_EXHAUST, st);
    }
    *out = mem;
    return G7_3D_OK;
}

static uint32_t validate_spans(const struct agxw_g17_boot *boot,
                               const struct g73d_span_spec *spans,
                               uint32_t count)
{
    const struct agxw_hardware_profile *prof = agxw_profile_lookup(AGXW_PROFILE_J516C);
    uint32_t i, j;

    if (prof == NULL || count == 0u || count > G73D_MAX_SPANS)
        return G7_3D_ERR_STATE;

    for (i = 0u; i < count; ++i) {
        if (!cpu_span_valid(spans[i].cpu, spans[i].size) ||
            !phys_span_valid(spans[i].pa, spans[i].size) ||
            spans[i].pages == 0u ||
            (uint64_t)spans[i].pages * G7_3D_PAGE_SIZE != spans[i].size)
            return G7_3D_ERR_ALIGNMENT;
        if ((spans[i].va & (G7_3D_PAGE_SIZE - 1u)) != 0u ||
            !agxw_profile_user_range(prof, spans[i].va, spans[i].size))
            return G7_3D_ERR_UAT;
        for (j = i + 1u; j < count; ++j) {
            if (ranges_overlap(spans[i].va, spans[i].size, spans[j].va, spans[j].size) ||
                ranges_overlap(spans[i].pa, spans[i].size, spans[j].pa, spans[j].size) ||
                ranges_overlap((uint64_t)(uintptr_t)spans[i].cpu, spans[i].size,
                               (uint64_t)(uintptr_t)spans[j].cpu, spans[j].size))
                return G7_3D_ERR_UAT;
        }
        for (j = 0u; j < AGXW_G17_REGIONS; ++j) {
            if (ranges_overlap(spans[i].pa, spans[i].size,
                               boot->config.regions[j].physical,
                               boot->config.regions[j].size))
                return G7_3D_ERR_UAT;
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
                            G7_3D_PAGE_SIZE)))
            return G7_3D_ERR_UAT;
    }
    return G7_3D_OK;
}

static uint32_t map_span_chunked(const struct g73d_span_spec *sp,
                                 const struct ntasi_agx_uat_prot *prot)
{
    uint32_t done = 0u;

    while (done < sp->pages) {
        uint32_t chunk = sp->pages - done;
        uint32_t i;
        int32_t ust;

        if (chunk > G73D_UAT_CHUNK_PAGES)
            chunk = G73D_UAT_CHUNK_PAGES;
        for (i = 0u; i < chunk; ++i)
            g_r3d.scratch_pages[i] = sp->pa + (uint64_t)(done + i) * G7_3D_PAGE_SIZE;

        ust = agxw_kernel_uat_map_pages(g_r3d.vm.user_vm,
                                        sp->va + (uint64_t)done * G7_3D_PAGE_SIZE,
                                        g_r3d.scratch_pages, chunk,
                                        prot, g_r3d.scratch_journal, chunk);
        if (ust != AGXW_KERNEL_UAT_OK) {
            G73D_ERR_LOG("g73d_uat_map", sp->va + (uint64_t)done * G7_3D_PAGE_SIZE,
                         sp->pa + (uint64_t)done * G7_3D_PAGE_SIZE,
                         (uint64_t)(uint32_t)ust);
            return r3d_fail(G7_3D_ERR_UAT, ust);
        }
        done += chunk;
    }
    return G7_3D_OK;
}

static uint32_t verify_span_pages(const struct g73d_span_spec *sp,
                                  const struct ntasi_agx_uat_prot *prot,
                                  uint32_t *verified_io)
{
    uint32_t i;

    for (i = 0u; i < sp->pages; ++i) {
        uint64_t va = sp->va + (uint64_t)i * G7_3D_PAGE_SIZE;
        uint64_t want_pa = sp->pa + (uint64_t)i * G7_3D_PAGE_SIZE;
        uint64_t want_pte = 0u, got_pa = 0u, got_pte = 0u;
        int32_t ust;

        ust = ntasi_agx_uat_pte_encode(&g73d_uat_geom42, want_pa, prot, &want_pte);
        if (ust != NTASI_AGX_UAT_OK)
            return r3d_fail(G7_3D_ERR_UAT, ust);
        ust = agxw_kernel_uat_translate(g_r3d.vm.user_vm, va, &got_pa, &got_pte);
        if (ust != AGXW_KERNEL_UAT_OK || got_pa != want_pa || got_pte != want_pte) {
            G73D_ERR_LOG("g73d_uat_verify", va, got_pa, got_pte);
            return r3d_fail(G7_3D_ERR_UAT, ust != 0 ? ust : -1);
        }
        if (verified_io != NULL)
            (*verified_io)++;
    }
    return G7_3D_OK;
}

static uint32_t verify_uat_range_rw(uint64_t va, uint64_t bytes)
{
    uint64_t cur, end;

    if (va == 0u || bytes == 0u || (va & (G7_3D_PAGE_SIZE - 1u)) != 0u ||
        bytes > UINT64_MAX - va)
        return r3d_fail(G7_3D_ERR_UAT, 0);

    cur = va;
    end = va + ((bytes + G7_3D_PAGE_SIZE - 1u) & ~(G7_3D_PAGE_SIZE - 1u));
    while (cur < end) {
        uint64_t pa = 0u, pte = 0u;
        uint8_t perm;
        if (agxw_kernel_uat_translate(g_r3d.vm.user_vm, cur, &pa, &pte) != AGXW_KERNEL_UAT_OK)
            return r3d_fail(G7_3D_ERR_UAT, -1);
        if (!ntasi_agx_uat_pte_valid_page(pte) || ((pte >> 11) & 1u) == 0u)
            return r3d_fail(G7_3D_ERR_UAT, -2);
        perm = ntasi_agx_uat_perm_gpu(pte);
        if (perm != (NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W))
            return r3d_fail(G7_3D_ERR_UAT, -3);
        cur += G7_3D_PAGE_SIZE;
    }
    return G7_3D_OK;
}

static uint32_t verify_unmapped_guard(uint64_t va)
{
    uint64_t got_pa = 0u, got_pte = 0u;
    int32_t ust = agxw_kernel_uat_translate(g_r3d.vm.user_vm, va, &got_pa, &got_pte);
    if (ust != NTASI_AGX_UAT_ERR_UNMAPPED) {
        G73D_ERR_LOG("g73d_guard", va, got_pa, (uint64_t)(uint32_t)ust);
        return r3d_fail(G7_3D_ERR_UAT, ust == 0 ? -1 : ust);
    }
    return G7_3D_OK;
}

static uint32_t verify_phys_exact(uint64_t va, const uint8_t *expected,
                                  uint32_t bytes, const char *err_tag)
{
    uint8_t readback[48];
    uint64_t page_va, page_off, page_pa = 0u, pte = 0u;
    int32_t ust;
    int st;

    if (expected == NULL || bytes == 0u || bytes > (uint32_t)sizeof(readback))
        return r3d_fail(G7_3D_ERR_ENCODE, 0);

    page_va = va & ~(G7_3D_PAGE_SIZE - 1u);
    page_off = va & (G7_3D_PAGE_SIZE - 1u);
    if (page_off + bytes > G7_3D_PAGE_SIZE)
        return r3d_fail(G7_3D_ERR_ENCODE, 0);

    ust = agxw_kernel_uat_translate(g_r3d.vm.user_vm, page_va, &page_pa, &pte);
    if (ust != AGXW_KERNEL_UAT_OK) {
        G73D_ERR_LOG(err_tag, va, 0u, (uint64_t)(uint32_t)ust);
        return r3d_fail(G7_3D_ERR_UAT, ust);
    }

    memset(readback, 0, sizeof(readback));
    st = g_r3d.job_ops.read_physical(g_r3d.job_ops.context,
                                     page_pa + page_off, readback, bytes);
    if (st != 0) {
        G73D_ERR_LOG(err_tag, page_pa + page_off, bytes, (uint64_t)(uint32_t)st);
        return r3d_fail(G7_3D_ERR_GPU_FAULT, st);
    }
    if (memcmp(readback, expected, bytes) != 0) {
        G73D_ERR_LOG(err_tag, va, ld_le32(readback), ld_le32(expected));
        return r3d_fail(G7_3D_ERR_GPU_FAULT, -1);
    }
    return G7_3D_OK;
}

/* ---- Open / Attach onto Shared VM_present ------------------------------- */

uint32_t g7_render3d_open(const struct g7_present_vm_handles *vm,
                          const struct agxw_g17_job_ops *ops,
                          const struct g7_render3d_guest_ops *guest_ops,
                          const struct g7_render3d_vm_arena *shared_arena_opt)
{
    struct g73d_span_spec spans[G73D_MAX_SPANS];
    uint32_t span_count = 0u;
    struct ntasi_agx_uat_prot prot_rw, prot_ux;
    uint32_t verified = 0u;
    uint32_t expected_pages = 0u;
    uint32_t i;
    uint32_t err;

    if (g_r3d.initialized || g_r3d.attempted || g_r3d.closed || g_r3d.faulted)
        return r3d_fail(G7_3D_ERR_STATE, 0);
    if (vm == NULL || ops == NULL || guest_ops == NULL ||
        ops->allocate == NULL || ops->read_physical == NULL ||
        guest_ops->copy_guest == NULL ||
        vm->boot == NULL || vm->job == NULL || vm->user_vm == NULL)
        return r3d_fail(G7_3D_ERR_ARGUMENT, 0);
    if (!boot_live(vm->boot) || !vm->job->published || vm->job->faulted ||
        !vm->job->graphics_ready)
        return r3d_fail(G7_3D_ERR_STATE, 0);
    if (vm->shared != NULL && (vm->shared->faulted || vm->shared->closed || vm->shared->busy))
        return r3d_fail(G7_3D_ERR_STATE, 0);
    if (counter_hz(vm->boot) == 0u)
        return r3d_fail(G7_3D_ERR_STATE, 0);

    if (shared_arena_opt != NULL) {
        if (!phys_span_valid(shared_arena_opt->pool_pa, shared_arena_opt->pool_size) ||
            !cpu_span_valid(shared_arena_opt->pool_cpu, shared_arena_opt->pool_size) ||
            (shared_arena_opt->pool_va & (G7_3D_PAGE_SIZE - 1u)) != 0u ||
            shared_arena_opt->pool_size == 0u ||
            shared_arena_opt->pool_size > G7_3D_RES_POOL_SIZE)
            return r3d_fail(G7_3D_ERR_ARGUMENT, 0);
    }

    if (ntasi_agx_uat_user_protection(true, true, &prot_rw) != NTASI_AGX_UAT_OK ||
        ntasi_agx_uat_user_protection(true, false, &prot_ux) != NTASI_AGX_UAT_OK)
        return r3d_fail(G7_3D_ERR_UAT, 0);

    /* Confirm VM_present already has the shared 10-core USC helper page mapped! */
    {
        uint64_t hpa = 0u, hpte = 0u;
        if (agxw_kernel_uat_translate(vm->user_vm, G7_3D_USC_HELPER_VA,
                                      &hpa, &hpte) != AGXW_KERNEL_UAT_OK ||
            !ntasi_agx_uat_pte_valid_page(hpte))
            return r3d_fail(G7_3D_ERR_UAT, -10);
    }

    memset(&g_r3d, 0, sizeof(g_r3d));
    g_r3d.attempted = 1u;
    g_r3d.vm = *vm;
    g_r3d.job_ops = *ops;
    g_r3d.guest_ops = *guest_ops;
    g7_render3d_default_va_map(&g_r3d.va);
    g_r3d.cached_counter_hz = counter_hz(vm->boot);
    g_r3d.cached_startup_ticks = us_to_ticks(vm->boot, G7_3D_STARTUP_TIMEOUT_US);
    g_r3d.cached_normal_ticks = us_to_ticks(vm->boot, G7_3D_NORMAL_TIMEOUT_US);
    g_r3d.pass.color_slot = -1;
    g_r3d.pass.depth_slot = -1;
    g_r3d.pass.shader_slot = -1;

    if ((err = alloc_arena(ops, G7_3D_MEM_VDM, G7_3D_VDM_SIZE, &g_r3d.vdm_mem)) != G7_3D_OK ||
        (err = alloc_arena(ops, G7_3D_MEM_DATA, G7_3D_DATA_SIZE, &g_r3d.data_mem)) != G7_3D_OK ||
        (err = alloc_arena(ops, G7_3D_MEM_USC, G7_3D_USC_CODE_SIZE, &g_r3d.usc_code_mem)) != G7_3D_OK ||
        (err = alloc_arena(ops, G7_3D_MEM_IOTO, G7_3D_IOTO_SIZE, &g_r3d.ioto_mem)) != G7_3D_OK) {
        g_r3d.faulted = 1u;
        return err;
    }

    spans[span_count++] = (struct g73d_span_spec){
        G7_3D_VDM_VA, g_r3d.vdm_mem.physical, g_r3d.vdm_mem.cpu,
        G7_3D_VDM_SIZE, G73D_VDM_PAGES, 1u, {0u, 0u, 0u}};
    spans[span_count++] = (struct g73d_span_spec){
        G7_3D_DATA_VA, g_r3d.data_mem.physical, g_r3d.data_mem.cpu,
        G7_3D_DATA_SIZE, G73D_DATA_PAGES, 1u, {0u, 0u, 0u}};
    spans[span_count++] = (struct g73d_span_spec){
        G7_3D_USC_CODE_VA, g_r3d.usc_code_mem.physical, g_r3d.usc_code_mem.cpu,
        G7_3D_USC_CODE_SIZE, G73D_USC_CODE_PAGES, 0u, {0u, 0u, 0u}};
    spans[span_count++] = (struct g73d_span_spec){
        G7_3D_IOTO_VA, g_r3d.ioto_mem.physical, g_r3d.ioto_mem.cpu,
        G7_3D_IOTO_SIZE, G73D_IOTO_PAGES, 0u, {0u, 0u, 0u}};

    if (shared_arena_opt != NULL) {
        g_r3d.pool_is_external = 1u;
        g_r3d.pool_va = shared_arena_opt->pool_va;
        g_r3d.pool_size = shared_arena_opt->pool_size;
        g_r3d.pool_total_pages = (uint32_t)(shared_arena_opt->pool_size / G7_3D_PAGE_SIZE);
        g_r3d.pool_mem.physical = shared_arena_opt->pool_pa;
        g_r3d.pool_mem.cpu = shared_arena_opt->pool_cpu;
        g_r3d.pool_mem.bytes = shared_arena_opt->pool_size;
        /* Verify caller-provided shared subrange is already mapped GPU-RW in VM_present! */
        err = verify_uat_range_rw(g_r3d.pool_va, g_r3d.pool_size);
        if (err != G7_3D_OK) {
            g_r3d.faulted = 1u;
            return err;
        }
    } else {
        err = alloc_arena(ops, G7_3D_MEM_RES_POOL, G7_3D_RES_POOL_SIZE, &g_r3d.pool_mem);
        if (err != G7_3D_OK) {
            g_r3d.faulted = 1u;
            return err;
        }
        *(volatile uint64_t *)&g_r3d.pool_va = G7_3D_RES_POOL_VA;
        *(volatile uint64_t *)&g_r3d.pool_size = G7_3D_RES_POOL_SIZE;
        g_r3d.pool_total_pages = G73D_POOL_PAGES;
        spans[span_count++] = (struct g73d_span_spec){
            G7_3D_RES_POOL_VA, g_r3d.pool_mem.physical, g_r3d.pool_mem.cpu,
            G7_3D_RES_POOL_SIZE, G73D_POOL_PAGES, 1u, {0u, 0u, 0u}};
    }

    err = validate_spans(vm->boot, spans, span_count);
    if (err != G7_3D_OK) {
        g_r3d.faulted = 1u;
        return r3d_fail(err, 0);
    }

    if (vm->shared != NULL) {
        struct g7_agx_shared_span shared_spans[G73D_MAX_SPANS];
        for (i = 0u; i < span_count; ++i) {
            shared_spans[i].pa   = spans[i].pa;
            shared_spans[i].cpu  = (uintptr_t)spans[i].cpu;
            shared_spans[i].size = spans[i].size;
            shared_spans[i].role = G7_AGX_SHARED_ROLE_PRESENT;
            shared_spans[i].pad  = 0u;
        }
        if (g7_agx_shared_job_check_disjoint(vm->shared, shared_spans,
                                             span_count) != G7_AGX_SHARED_OK) {
            g_r3d.faulted = 1u;
            return r3d_fail(G7_3D_ERR_UAT, 0);
        }
    }

    /* Zero arenas and clean+invalidate cached resource pool before GPU use. */
    zero_u64_aligned(g_r3d.vdm_mem.cpu, G7_3D_VDM_SIZE);
    zero_u64_aligned(g_r3d.data_mem.cpu, G7_3D_DATA_SIZE);
    zero_u64_aligned(g_r3d.usc_code_mem.cpu, G7_3D_USC_CODE_SIZE);
    zero_u64_aligned(g_r3d.ioto_mem.cpu, G7_3D_IOTO_SIZE);
    if (!g_r3d.pool_is_external && (ops->flags & AGXW_G17_JOB_ZEROED) == 0u)
        zero_u64_aligned(g_r3d.pool_mem.cpu, g_r3d.pool_size);

    agxw_boot_clean_poc(vm->boot, g_r3d.vdm_mem.cpu, (size_t)G7_3D_VDM_SIZE);
    agxw_boot_clean_poc(vm->boot, g_r3d.data_mem.cpu, (size_t)G7_3D_DATA_SIZE);
    agxw_boot_clean_poc(vm->boot, g_r3d.usc_code_mem.cpu, (size_t)G7_3D_USC_CODE_SIZE);
    agxw_boot_clean_poc(vm->boot, g_r3d.ioto_mem.cpu, (size_t)G7_3D_IOTO_SIZE);
    if (!g_r3d.pool_is_external)
        g73d_clean_invalidate_cached(vm->boot, g_r3d.pool_mem.cpu, g_r3d.pool_size);
    agxw_boot_barrier(vm->boot);

    /* Map all owned spans into VM_present's 42/42 UAT (<= 8 records). */
    agxw_kernel_uat_batch_begin(vm->user_vm);
    for (i = 0u; i < span_count; ++i) {
        const struct ntasi_agx_uat_prot *prot = spans[i].writable ? &prot_rw : &prot_ux;
        err = map_span_chunked(&spans[i], prot);
        if (err != G7_3D_OK) {
            agxw_kernel_uat_batch_end(vm->user_vm);
            g_r3d.faulted = 1u;
            return err;
        }
        expected_pages += spans[i].pages;
    }
    agxw_kernel_uat_batch_end(vm->user_vm);
    if (vm->boot->ops.tlbi_asid != NULL)
        vm->boot->ops.tlbi_asid(vm->boot->ops.context, vm->context);
    else
        vm->boot->ops.tlbi_all(vm->boot->ops.context);

    for (i = 0u; i < span_count; ++i) {
        const struct ntasi_agx_uat_prot *prot = spans[i].writable ? &prot_rw : &prot_ux;
        err = verify_span_pages(&spans[i], prot, &verified);
        if (err != G7_3D_OK) {
            g_r3d.faulted = 1u;
            return err;
        }
    }
    if (verified != expected_pages) {
        g_r3d.faulted = 1u;
        return r3d_fail(G7_3D_ERR_UAT, -1);
    }

    /* Verify unmapped guard pages (zero page + before/after every owned span). */
    if ((err = verify_unmapped_guard(G73D_ZERO_PAGE_VA)) != G7_3D_OK) {
        g_r3d.faulted = 1u;
        return err;
    }
    for (i = 0u; i < span_count; ++i) {
        if ((err = verify_unmapped_guard(spans[i].va - G7_3D_PAGE_SIZE)) != G7_3D_OK ||
            (err = verify_unmapped_guard(spans[i].va + spans[i].size)) != G7_3D_OK) {
            g_r3d.faulted = 1u;
            return err;
        }
    }

    g_r3d.verified_pages = verified;
    g_r3d.initialized = 1u;
    g_r3d.last_err = G7_3D_OK;
    g_r3d.last_upstream_status = 0;
    return G7_3D_OK;
}

uint32_t g7_render3d_open_from_present(const struct agxw_g17_job_ops *ops,
                                       const struct g7_render3d_guest_ops *guest_ops,
                                       const struct g7_render3d_vm_arena *shared_arena_opt)
{
    struct g7_present_vm_handles vm;
    int st = g7_present_get_vm_handles(&vm);
    if (st != G7P_SUBMIT_OK)
        return r3d_fail(st == G7P_SUBMIT_ERR_FAULT ? G7_3D_ERR_GPU_FAULT : G7_3D_ERR_STATE, st);
    return g7_render3d_open(&vm, ops, guest_ops, shared_arena_opt);
}

/* ---- Attested / Pinned Shader Program Registry -------------------------- */

static int find_shader_slot(const uint8_t vs_sha256[32], const uint8_t ps_sha256[32])
{
    uint32_t i;
    for (i = 0u; i < G7_3D_MAX_PINNED_SHADERS; ++i) {
        if (g_r3d.shaders[i].in_use &&
            memcmp(g_r3d.shaders[i].vs_sha256, vs_sha256, 32u) == 0 &&
            memcmp(g_r3d.shaders[i].ps_sha256, ps_sha256, 32u) == 0)
            return (int)i;
    }
    return -1;
}

uint32_t g7_render3d_register_shader(const struct g7_render3d_shader_program *prog)
{
    uint32_t err;
    int existing;
    int free_idx = -1;
    uint32_t i;
    uint32_t total_code_bytes;
    uint32_t usc_off, base_ioto;
    struct g73d_shader_slot *slot;

    if (!g_r3d.initialized || g_r3d.closed || g_r3d.faulted)
        return r3d_fail(G7_3D_ERR_STATE, 0);

    err = g7_render3d_validate_shader_program(prog);
    if (err != G7_3D_OK)
        return r3d_fail(err, 0);

    existing = find_shader_slot(prog->vs_sha256, prog->ps_sha256);
    if (existing >= 0)
        return G7_3D_OK; /* Already pinned & resident */

    for (i = 0u; i < G7_3D_MAX_PINNED_SHADERS; ++i) {
        if (!g_r3d.shaders[i].in_use) {
            free_idx = (int)i;
            break;
        }
    }
    if (free_idx < 0)
        return r3d_fail(G7_3D_ERR_RESOURCE_EXHAUST, 0);

    total_code_bytes = ((prog->vs_code_bytes + 63u) & ~63u) +
                       ((prog->fs_code_bytes + 63u) & ~63u) +
                       ((prog->bg_code_bytes + 63u) & ~63u) +
                       ((prog->eot_code_bytes + 63u) & ~63u);
    if (g_r3d.usc_bump_off > G7_3D_USC_CODE_SIZE ||
        total_code_bytes > G7_3D_USC_CODE_SIZE - g_r3d.usc_bump_off)
        return r3d_fail(G7_3D_ERR_RESOURCE_EXHAUST, 0);

    if (g_r3d.ioto_next_slot + 4u > 128u)
        return r3d_fail(G7_3D_ERR_RESOURCE_EXHAUST, 0);

    usc_off = g_r3d.usc_bump_off;
    base_ioto = g_r3d.ioto_next_slot * G7_3D_IOTO_SLOT_BYTES;

    /* Copy AGX3B shader containers into G7_3D_USC_CODE_VA */
    {
        uint32_t cur = usc_off;
        copy_bytes_to_dma(g_r3d.usc_code_mem.cpu + cur, prog->vs_code, prog->vs_code_bytes);
        cur += (prog->vs_code_bytes + 63u) & ~63u;
        copy_bytes_to_dma(g_r3d.usc_code_mem.cpu + cur, prog->fs_code, prog->fs_code_bytes);
        cur += (prog->fs_code_bytes + 63u) & ~63u;
        copy_bytes_to_dma(g_r3d.usc_code_mem.cpu + cur, prog->bg_code, prog->bg_code_bytes);
        cur += (prog->bg_code_bytes + 63u) & ~63u;
        copy_bytes_to_dma(g_r3d.usc_code_mem.cpu + cur, prog->eot_code, prog->eot_code_bytes);
        agxw_boot_clean_poc(g_r3d.vm.boot, g_r3d.usc_code_mem.cpu + usc_off,
                            (size_t)total_code_bytes);
    }

    /* Copy 4 stage IOTO programs (VS, FS, BG, EOT) into G7_3D_IOTO_VA */
    copy_bytes_to_dma(g_r3d.ioto_mem.cpu + base_ioto + 0u * G7_3D_IOTO_SLOT_BYTES,
                      prog->vs_ioto, prog->meta.vs_ioto_bytes);
    copy_bytes_to_dma(g_r3d.ioto_mem.cpu + base_ioto + 1u * G7_3D_IOTO_SLOT_BYTES,
                      prog->fs_ioto, prog->meta.fs_ioto_bytes);
    copy_bytes_to_dma(g_r3d.ioto_mem.cpu + base_ioto + 2u * G7_3D_IOTO_SLOT_BYTES,
                      prog->bg_ioto, prog->meta.bg_ioto_bytes);
    copy_bytes_to_dma(g_r3d.ioto_mem.cpu + base_ioto + 3u * G7_3D_IOTO_SLOT_BYTES,
                      prog->eot_ioto, prog->meta.eot_ioto_bytes);
    agxw_boot_clean_poc(g_r3d.vm.boot, g_r3d.ioto_mem.cpu + base_ioto,
                        (size_t)(4u * G7_3D_IOTO_SLOT_BYTES));
    agxw_boot_barrier(g_r3d.vm.boot);

    /* Verify VS container lead physically visible in DRAM */
    err = verify_phys_exact(G7_3D_USC_CODE_VA + usc_off, prog->vs_code, 32u, "g73d_usc_phys");
    if (err != G7_3D_OK)
        return err;

    slot = &g_r3d.shaders[free_idx];
    memset(slot, 0, sizeof(*slot));
    slot->in_use = 1u;
    memcpy(slot->vs_sha256, prog->vs_sha256, 32u);
    memcpy(slot->ps_sha256, prog->ps_sha256, 32u);
    slot->meta = prog->meta;
    slot->usc_off = usc_off;
    slot->usc_bytes = total_code_bytes;
    slot->vs_ioto_off  = base_ioto + 0u * G7_3D_IOTO_SLOT_BYTES;
    slot->fs_ioto_off  = base_ioto + 1u * G7_3D_IOTO_SLOT_BYTES;
    slot->bg_ioto_off  = base_ioto + 2u * G7_3D_IOTO_SLOT_BYTES;
    slot->eot_ioto_off = base_ioto + 3u * G7_3D_IOTO_SLOT_BYTES;
    if (prog->meta.vit_bytes != 0u)
        memcpy(slot->vit, prog->vit, prog->meta.vit_bytes);
    if (prog->meta.rodata_bytes != 0u)
        memcpy(slot->rodata, prog->rodata, prog->meta.rodata_bytes);
    memcpy(slot->vs_ioto_tpl, prog->vs_ioto, prog->meta.vs_ioto_bytes);
    memcpy(slot->fs_ioto_tpl, prog->fs_ioto, prog->meta.fs_ioto_bytes);

    g_r3d.usc_bump_off += total_code_bytes;
    g_r3d.ioto_next_slot += 4u;
    g_r3d.pinned_shader_count++;
    return G7_3D_OK;
}

uint32_t g7_render3d_unregister_shader(const uint8_t vs_sha256[32],
                                       const uint8_t ps_sha256[32])
{
    int idx;
    if (!g_r3d.initialized || g_r3d.closed || g_r3d.faulted)
        return r3d_fail(G7_3D_ERR_STATE, 0);
    if (vs_sha256 == NULL || ps_sha256 == NULL)
        return r3d_fail(G7_3D_ERR_ARGUMENT, 0);
    idx = find_shader_slot(vs_sha256, ps_sha256);
    if (idx < 0)
        return r3d_fail(G7_3D_ERR_UNPINNED_SHADER, 0);
    memset(&g_r3d.shaders[idx], 0, sizeof(g_r3d.shaders[idx]));
    if (g_r3d.pinned_shader_count > 0u)
        g_r3d.pinned_shader_count--;
    return G7_3D_OK;
}

/* ---- 64 MiB 16 KiB-Aligned LRU GPU Resource Pool ------------------------ */

static uint32_t bytes_to_pages(uint64_t bytes)
{
    return (uint32_t)((bytes + G7_3D_PAGE_SIZE - 1u) / G7_3D_PAGE_SIZE);
}

static uint64_t res_gpu_va(const struct g73d_resource *r)
{
    if (r->is_shared_external)
        return r->ext_gpu_va;
    return g_r3d.pool_va + (uint64_t)r->pool_page_start * G7_3D_PAGE_SIZE;
}

static uint64_t res_pa(const struct g73d_resource *r)
{
    if (r->is_shared_external)
        return r->ext_pa;
    return g_r3d.pool_mem.physical + (uint64_t)r->pool_page_start * G7_3D_PAGE_SIZE;
}

static uint8_t *res_cpu_ptr(const struct g73d_resource *r)
{
    if (r->is_shared_external)
        return r->ext_cpu;
    return g_r3d.pool_mem.cpu + (size_t)r->pool_page_start * (size_t)G7_3D_PAGE_SIZE;
}

static uint64_t res_stencil_gpu_va(const struct g73d_resource *r)
{
    if (!r->has_stencil || r->stencil_page_count == 0u)
        return 0u;
    return g_r3d.pool_va + (uint64_t)r->stencil_page_start * G7_3D_PAGE_SIZE;
}

static int find_resource(uint32_t res_kind, uint32_t res_id)
{
    uint32_t i;
    if (res_id == 0u)
        return -1;
    for (i = 0u; i < G7_3D_MAX_CACHED_RESOURCES; ++i) {
        if (g_r3d.resources[i].in_use &&
            g_r3d.resources[i].res_kind == res_kind &&
            g_r3d.resources[i].res_id == res_id)
            return (int)i;
    }
    return -1;
}

static void pool_mark_pages(uint32_t start, uint32_t count, uint8_t val)
{
    uint32_t i;
    if (count == 0u)
        return;
    for (i = 0u; i < count; ++i)
        g_r3d.pool_page_used[start + i] = val;
    if (val != 0u)
        g_r3d.pool_pages_used += count;
    else
        g_r3d.pool_pages_used -= count;
}

static int pool_find_run(uint32_t need_pages, uint32_t *start_out)
{
    uint32_t run = 0u, start = 0u, i;

    if (need_pages == 0u || need_pages > g_r3d.pool_total_pages)
        return 0;
    for (i = 0u; i < g_r3d.pool_total_pages; ++i) {
        if (g_r3d.pool_page_used[i] == 0u) {
            if (run == 0u)
                start = i;
            run++;
            if (run == need_pages) {
                *start_out = start;
                return 1;
            }
        } else {
            run = 0u;
        }
    }
    return 0;
}

static uint32_t readback_rt_to_guest(struct g73d_resource *r,
                                     uint64_t dst_gpa, uint32_t dst_pitch,
                                     uint32_t w, uint32_t h)
{
    uint8_t *cpu = res_cpu_ptr(r);
    uint64_t gpu_bytes = (uint64_t)r->gpu_pitch * (uint64_t)r->height;
    uint32_t y;

    g73d_invalidate_cached(cpu, gpu_bytes);
    if (dst_pitch == r->gpu_pitch && w == r->width && h == r->height) {
        if (g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context, dst_gpa, cpu,
                                       (uint32_t)gpu_bytes, 0u) != 0)
            return r3d_fail(G7_3D_ERR_GUEST_MEM, -1);
    } else {
        uint32_t row_bytes = w * 4u;
        for (y = 0u; y < h; ++y) {
            if (g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context,
                                           dst_gpa + (uint64_t)y * dst_pitch,
                                           cpu + (size_t)y * r->gpu_pitch,
                                           row_bytes, 0u) != 0)
                return r3d_fail(G7_3D_ERR_GUEST_MEM, -1);
        }
    }
    r->gpu_dirty = 0u;
    g_r3d.readbacks++;
    return G7_3D_OK;
}

static uint32_t upload_rt_from_guest(struct g73d_resource *r)
{
    uint8_t *cpu = res_cpu_ptr(r);
    uint64_t gpu_bytes = (uint64_t)r->gpu_pitch * (uint64_t)r->height;
    uint32_t y;

    if (r->guest_gpa == 0u)
        return r3d_fail(G7_3D_ERR_GUEST_MEM, 0);

    if (r->pitch == r->gpu_pitch) {
        if (g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context, r->guest_gpa, cpu,
                                       (uint32_t)gpu_bytes, 1u) != 0)
            return r3d_fail(G7_3D_ERR_GUEST_MEM, -1);
    } else {
        uint32_t row_bytes = r->width * 4u;
        for (y = 0u; y < r->height; ++y) {
            if (g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context,
                                           r->guest_gpa + (uint64_t)y * r->pitch,
                                           cpu + (size_t)y * r->gpu_pitch,
                                           row_bytes, 1u) != 0)
                return r3d_fail(G7_3D_ERR_GUEST_MEM, -1);
        }
    }
    g73d_clean_cached(g_r3d.vm.boot, cpu, gpu_bytes);
    r->cpu_dirty = 0u;
    r->gpu_dirty = 0u;
    g_r3d.uploads++;
    return G7_3D_OK;
}

static void release_resource_pages(struct g73d_resource *r)
{
    if (!r->is_shared_external && r->resident) {
        pool_mark_pages(r->pool_page_start, r->pool_page_count, 0u);
        if (r->has_stencil && r->stencil_page_count != 0u)
            pool_mark_pages(r->stencil_page_start, r->stencil_page_count, 0u);
    }
    r->resident = 0u;
    r->pool_page_start = 0u;
    r->pool_page_count = 0u;
    r->stencil_page_start = 0u;
    r->stencil_page_count = 0u;
}

static uint32_t evict_one_lru(void)
{
    int best = -1;
    uint64_t best_seq = UINT64_MAX;
    uint32_t i;

    for (i = 0u; i < G7_3D_MAX_CACHED_RESOURCES; ++i) {
        const struct g73d_resource *r = &g_r3d.resources[i];
        if (!r->in_use || !r->resident || r->pinned || r->is_shared_external)
            continue;
        if (r->last_use_seq < best_seq) {
            best_seq = r->last_use_seq;
            best = (int)i;
        }
    }
    if (best < 0)
        return r3d_fail(G7_3D_ERR_RESOURCE_EXHAUST, 0);

    {
        struct g73d_resource *victim = &g_r3d.resources[best];
        if (victim->res_kind == G7_3D_RES_KIND_RT && victim->gpu_dirty &&
            victim->guest_gpa != 0u) {
            uint32_t err = readback_rt_to_guest(victim, victim->guest_gpa,
                                                victim->pitch,
                                                victim->width, victim->height);
            if (err != G7_3D_OK)
                return err;
        }
        release_resource_pages(victim);
        memset(victim, 0, sizeof(*victim));
        g_r3d.evictions++;
    }
    return G7_3D_OK;
}

static uint32_t pool_alloc_pages(uint32_t need_pages, uint32_t *start_out)
{
    while (!pool_find_run(need_pages, start_out)) {
        uint32_t err = evict_one_lru();
        if (err != G7_3D_OK)
            return err;
    }
    pool_mark_pages(*start_out, need_pages, 1u);
    return G7_3D_OK;
}

static int alloc_resource_slot(void)
{
    uint32_t i;
    for (i = 0u; i < G7_3D_MAX_CACHED_RESOURCES; ++i) {
        if (!g_r3d.resources[i].in_use)
            return (int)i;
    }
    if (evict_one_lru() != G7_3D_OK)
        return -1;
    for (i = 0u; i < G7_3D_MAX_CACHED_RESOURCES; ++i) {
        if (!g_r3d.resources[i].in_use)
            return (int)i;
    }
    return -1;
}

static void unpin_all_resources(void)
{
    uint32_t i;
    for (i = 0u; i < G7_3D_MAX_CACHED_RESOURCES; ++i)
        g_r3d.resources[i].pinned = 0u;
}

/* ---- Zero-Copy 2D <-> 3D Shared Surface API ----------------------------- */

uint32_t g7_render3d_register_shared_surface(const struct g7_render3d_shared_surface *surf)
{
    uint64_t total_bytes;
    int idx;
    uint32_t err;
    struct g73d_resource *r;

    if (!g_r3d.initialized || g_r3d.closed || g_r3d.faulted)
        return r3d_fail(G7_3D_ERR_STATE, 0);
    if (surf == NULL || surf->res_id == 0u ||
        (surf->res_kind != G7_3D_RES_KIND_RT && surf->res_kind != G7_3D_RES_KIND_TEX))
        return r3d_fail(G7_3D_ERR_ARGUMENT, 0);
    if (surf->width == 0u || surf->width > G7_3D_MAX_WIDTH ||
        surf->height == 0u || surf->height > G7_3D_MAX_HEIGHT)
        return r3d_fail(G7_3D_ERR_DIMENSIONS, 0);
    if (surf->pitch < surf->width * 4u || surf->pitch > G7_3D_MAX_PITCH ||
        (surf->pitch & 15u) != 0u)
        return r3d_fail(G7_3D_ERR_PITCH, 0);
    if (surf->gpu_va == 0u || (surf->gpu_va & (G7_3D_PAGE_SIZE - 1u)) != 0u ||
        (surf->gpu_va >> 44) != 0u || surf->cpu == NULL)
        return r3d_fail(G7_3D_ERR_ALIGNMENT, 0);

    total_bytes = (uint64_t)surf->pitch * (uint64_t)surf->height;
    if (total_bytes == 0u || total_bytes > G7_3D_MAX_RT_BYTES)
        return r3d_fail(G7_3D_ERR_OVERFLOW, 0);

    /* Prove every 16 KiB page of the shared surface is mapped GPU-RW in VM_present! */
    err = verify_uat_range_rw(surf->gpu_va, total_bytes);
    if (err != G7_3D_OK)
        return err;

    idx = find_resource(surf->res_kind, surf->res_id);
    if (idx < 0) {
        idx = alloc_resource_slot();
        if (idx < 0)
            return r3d_fail(G7_3D_ERR_RESOURCE_EXHAUST, 0);
    } else {
        release_resource_pages(&g_r3d.resources[idx]);
    }

    r = &g_r3d.resources[idx];
    memset(r, 0, sizeof(*r));
    r->in_use             = 1u;
    r->resident           = 1u;
    r->is_shared_external = 1u;
    r->linear             = 1u;
    r->res_kind           = surf->res_kind;
    r->res_id             = surf->res_id;
    r->width              = surf->width;
    r->height             = surf->height;
    r->pitch              = surf->pitch;
    r->gpu_pitch          = surf->pitch;
    r->fmt                = surf->fmt;
    r->kind               = G7_3D_TEX_KIND_2D;
    r->depth_or_faces     = 1u;
    r->mip_levels         = 1u;
    r->size_bytes         = (uint32_t)total_bytes;
    r->ext_gpu_va         = surf->gpu_va;
    r->ext_pa             = surf->pa;
    r->ext_cpu            = surf->cpu;
    r->cpu_dirty          = surf->cpu_dirty ? 1u : 0u;
    r->gpu_dirty          = surf->gpu_dirty ? 1u : 0u;
    r->last_use_seq       = ++g_r3d.lru_clock;
    return G7_3D_OK;
}

uint32_t g7_render3d_export_surface(uint32_t res_kind, uint32_t res_id,
                                    struct g7_render3d_shared_surface *out)
{
    int idx;
    const struct g73d_resource *r;

    if (!g_r3d.initialized || g_r3d.closed || g_r3d.faulted)
        return r3d_fail(G7_3D_ERR_STATE, 0);
    if (out == NULL || res_id == 0u ||
        (res_kind != G7_3D_RES_KIND_RT && res_kind != G7_3D_RES_KIND_TEX))
        return r3d_fail(G7_3D_ERR_ARGUMENT, 0);

    idx = find_resource(res_kind, res_id);
    if (idx < 0 || !g_r3d.resources[idx].resident)
        return r3d_fail(G7_3D_ERR_RESOURCE_UNKNOWN, 0);

    r = &g_r3d.resources[idx];
    out->res_kind  = r->res_kind;
    out->res_id    = r->res_id;
    out->gpu_va    = res_gpu_va(r);
    out->pa        = res_pa(r);
    out->cpu       = res_cpu_ptr(r);
    out->width     = r->width;
    out->height    = r->height;
    out->pitch     = r->gpu_pitch;
    out->fmt       = r->fmt;
    out->cpu_dirty = r->cpu_dirty;
    out->gpu_dirty = r->gpu_dirty;
    return G7_3D_OK;
}

uint32_t g7_render3d_mark_shared_dirty(uint32_t res_kind, uint32_t res_id,
                                       uint32_t cpu_dirty, uint32_t gpu_dirty)
{
    int idx;
    if (!g_r3d.initialized || g_r3d.closed || g_r3d.faulted)
        return r3d_fail(G7_3D_ERR_STATE, 0);
    idx = find_resource(res_kind, res_id);
    if (idx < 0)
        return r3d_fail(G7_3D_ERR_RESOURCE_UNKNOWN, 0);
    g_r3d.resources[idx].cpu_dirty = cpu_dirty ? 1u : 0u;
    g_r3d.resources[idx].gpu_dirty = gpu_dirty ? 1u : 0u;
    return G7_3D_OK;
}

/* ---- Hardware Pass Flush & Synchronous Retirement ----------------------- */

static void select_wait_budget(uint64_t *budget_ticks_out, uint32_t *max_polls_out)
{
    if (g_r3d.pass_count == 0u) {
        *budget_ticks_out = g_r3d.cached_startup_ticks != 0u
                                ? g_r3d.cached_startup_ticks
                                : us_to_ticks(g_r3d.vm.boot, G7_3D_STARTUP_TIMEOUT_US);
        *max_polls_out = G7_3D_STARTUP_MAX_POLLS;
    } else {
        *budget_ticks_out = g_r3d.cached_normal_ticks != 0u
                                ? g_r3d.cached_normal_ticks
                                : us_to_ticks(g_r3d.vm.boot, G7_3D_NORMAL_TIMEOUT_US);
        *max_polls_out = G7_3D_NORMAL_MAX_POLLS;
    }
}

static uint32_t flush_render_pass(void)
{
    struct g73d_pass_accum *pa = &g_r3d.pass;
    struct g7_render3d_pass_desc pdesc;
    struct g7_render3d_encode_info einfo;
    struct g73d_resource *color_r = NULL;
    struct g73d_resource *depth_r = NULL;
    const struct g73d_shader_slot *pass_sh = NULL;
    struct agxw_g17_boot *boot = g_r3d.vm.boot;
    struct agxw_g17_job *job = g_r3d.vm.job;
    uint64_t ttbat_cur[2] = {0u, 0u};
    uint64_t start_ticks, budget_ticks = 0u, retired_tag;
    uint32_t max_polls = G7_3D_NORMAL_MAX_POLLS;
    uint32_t polls = 0u;
    uint32_t expected_gen;
    uint64_t tag;
    uint32_t err;
    int st;

    if (!pa->rt_bound || !pa->has_work)
        return G7_3D_OK;
    if (pa->draw_count == 0u && !pa->clear_color_en && !pa->clear_depth_en && !pa->clear_stencil_en) {
        pa->has_work = 0;
        return G7_3D_OK;
    }

    if (pa->color_slot >= 0)
        color_r = &g_r3d.resources[pa->color_slot];
    if (pa->depth_slot >= 0)
        depth_r = &g_r3d.resources[pa->depth_slot];

    /* Resolve pass-level BG/EOT shader: prefer bound shader, else first pinned shader. */
    if (pa->shader_slot >= 0 && g_r3d.shaders[pa->shader_slot].in_use) {
        pass_sh = &g_r3d.shaders[pa->shader_slot];
    } else {
        uint32_t s;
        for (s = 0u; s < G7_3D_MAX_PINNED_SHADERS; ++s) {
            if (g_r3d.shaders[s].in_use) {
                pass_sh = &g_r3d.shaders[s];
                break;
            }
        }
    }
    if (pass_sh == NULL)
        return r3d_fail(G7_3D_ERR_UNPINNED_SHADER, 0);

    /* Copy pass default VIT/rodata into G7_3D_DATA_VA */
    if (pass_sh->meta.vit_bytes != 0u)
        memcpy(g_r3d.data_mem.cpu + G7_3D_DATA_VIT_OFF, pass_sh->vit, pass_sh->meta.vit_bytes);
    if (pass_sh->meta.rodata_bytes != 0u)
        memcpy(g_r3d.data_mem.cpu + G7_3D_DATA_RODATA_OFF, pass_sh->rodata, pass_sh->meta.rodata_bytes);

    memset(&pdesc, 0, sizeof(pdesc));
    pdesc.width              = pa->width;
    pdesc.height             = pa->height;
    pdesc.color_fmt          = color_r != NULL ? color_r->fmt : G7_3D_RT_FMT_NONE;
    pdesc.color_stride_B     = color_r != NULL ? color_r->gpu_pitch : 0u;
    pdesc.color_va           = color_r != NULL ? res_gpu_va(color_r) : 0u;
    pdesc.clear_color_enable = pa->clear_color_en;
    pdesc.clear_color_argb   = pa->clear_color_argb;
    pdesc.no_vertex_clustering = 0u;

    if (depth_r != NULL) {
        uint64_t z_bytes = (uint64_t)depth_r->pool_page_count * G7_3D_PAGE_SIZE;
        pdesc.zls.depth_va         = res_gpu_va(depth_r);
        pdesc.zls.depth_buf_bytes  = z_bytes;
        pdesc.zls.depth_load       = (!pa->clear_depth_en &&
                                      (pa->depth_flags & G7_3D_RT_FLAG_LOAD) != 0u) ? 1u : 0u;
        pdesc.zls.depth_store      = (pa->depth_flags & G7_3D_RT_FLAG_STORE) != 0u ? 1u : 0u;
        pdesc.zls.clear_depth_bits = pa->clear_depth_en ? pa->clear_depth_bits : G7_3D_F32_ONE;

        if (depth_r->has_stencil) {
            pdesc.zls.stencil_va        = res_stencil_gpu_va(depth_r);
            pdesc.zls.stencil_buf_bytes = (uint64_t)depth_r->stencil_page_count * G7_3D_PAGE_SIZE;
            pdesc.zls.stencil_load      = (!pa->clear_stencil_en &&
                                           (pa->depth_flags & G7_3D_RT_FLAG_LOAD) != 0u) ? 1u : 0u;
            pdesc.zls.stencil_store     = (pa->depth_flags & G7_3D_RT_FLAG_STORE) != 0u ? 1u : 0u;
            pdesc.zls.clear_stencil     = pa->clear_stencil_en ? pa->clear_stencil_u8 : 0u;
        }
    }

    pdesc.bg_ioto_va         = G7_3D_IOTO_VA + pass_sh->bg_ioto_off;
    pdesc.bg_rsrc_spec       = pass_sh->meta.bg_rsrc_spec;
    pdesc.eot_ioto_va        = G7_3D_IOTO_VA + pass_sh->eot_ioto_off;
    pdesc.eot_rsrc_spec      = pass_sh->meta.eot_rsrc_spec;
    pdesc.tile_width_px      = pass_sh->meta.tile_width_px;
    pdesc.tile_height_px     = pass_sh->meta.tile_height_px;
    pdesc.samples            = pass_sh->meta.samples;
    pdesc.tile_sample_size_B = pass_sh->meta.tile_sample_size_B;
    pdesc.draws              = g_r3d.pass_draws;
    pdesc.draw_count         = pa->draw_count;

    /* Patch per-draw IOTO slots (slots 128..255) for shaders using patchable LDIMM. */
    {
        uint32_t di;
        int patched_any = 0;
        for (di = 0u; di < pa->draw_count; ++di) {
            int sidx = pa->draw_shader_slots[di];
            const struct g73d_shader_slot *dsh;
            uint64_t draw_data_va = g_r3d.va.data_va + G7_3D_DATA_DRAWS_BASE_OFF +
                                    (uint64_t)di * G7_3D_DRAW_DATA_STRIDE;
            if (sidx < 0 || !g_r3d.shaders[sidx].in_use)
                continue;
            dsh = &g_r3d.shaders[sidx];
            if (dsh->meta.vs_ioto_reloc_off != 0u) {
                uint32_t dst_off = (128u + 2u * di) * G7_3D_IOTO_SLOT_BYTES;
                memset(g_r3d.ioto_patch_tmp, 0, sizeof(g_r3d.ioto_patch_tmp));
                memcpy(g_r3d.ioto_patch_tmp, dsh->vs_ioto_tpl, dsh->meta.vs_ioto_bytes);
                g7_render3d_patch_ioto_ldimm(dsh->meta.vs_ioto_reloc_half,
                                             (uint32_t)(draw_data_va & UINT64_C(0xffffffff)),
                                             g_r3d.ioto_patch_tmp + dsh->meta.vs_ioto_reloc_off);
                g7_render3d_patch_ioto_ldimm((uint16_t)(dsh->meta.vs_ioto_reloc_half + 2u),
                                             (uint32_t)(draw_data_va >> 32),
                                             g_r3d.ioto_patch_tmp + dsh->meta.vs_ioto_reloc_off + 8u);
                copy_bytes_to_dma(g_r3d.ioto_mem.cpu + dst_off, g_r3d.ioto_patch_tmp,
                                  dsh->meta.vs_ioto_bytes);
                g_r3d.pass_draws[di].vs_ioto_va = G7_3D_IOTO_VA + dst_off;
                patched_any = 1;
            }
            if (dsh->meta.fs_ioto_reloc_off != 0u) {
                uint32_t dst_off = (128u + 2u * di + 1u) * G7_3D_IOTO_SLOT_BYTES;
                uint64_t fs_unif_va = draw_data_va + G7_3D_DRAW_RES_PAIR_OFF;
                memset(g_r3d.ioto_patch_tmp, 0, sizeof(g_r3d.ioto_patch_tmp));
                memcpy(g_r3d.ioto_patch_tmp, dsh->fs_ioto_tpl, dsh->meta.fs_ioto_bytes);
                g7_render3d_patch_ioto_ldimm(dsh->meta.fs_ioto_reloc_half,
                                             (uint32_t)(fs_unif_va & UINT64_C(0xffffffff)),
                                             g_r3d.ioto_patch_tmp + dsh->meta.fs_ioto_reloc_off);
                g7_render3d_patch_ioto_ldimm((uint16_t)(dsh->meta.fs_ioto_reloc_half + 2u),
                                             (uint32_t)(fs_unif_va >> 32),
                                             g_r3d.ioto_patch_tmp + dsh->meta.fs_ioto_reloc_off + 8u);
                copy_bytes_to_dma(g_r3d.ioto_mem.cpu + dst_off, g_r3d.ioto_patch_tmp,
                                  dsh->meta.fs_ioto_bytes);
                g_r3d.pass_draws[di].fs_ioto_va = G7_3D_IOTO_VA + dst_off;
                patched_any = 1;
            }
        }
        if (patched_any) {
            agxw_boot_clean_poc(boot,
                                g_r3d.ioto_mem.cpu + 128u * G7_3D_IOTO_SLOT_BYTES,
                                (size_t)(pa->draw_count * 2u * G7_3D_IOTO_SLOT_BYTES));
        }
    }

    memset(&einfo, 0, sizeof(einfo));
    err = g7_render3d_encode_pass(&pdesc, &g_r3d.va,
                                  g_r3d.vdm_mem.cpu, g_r3d.data_mem.cpu,
                                  g_r3d.cmd_scratch, &einfo);
    if (err != G7_3D_OK)
        return r3d_fail(err, 0);

    /* Prove ZLS pages are GPU-RW in VM_present before submit (TVB partial store safety). */
    if (einfo.zls.depth_base != 0u) {
        uint64_t req_z = 0u;
        if (!g7_render3d_zls_depth_layout(pdesc.width, pdesc.height, &req_z, NULL))
            return r3d_fail(G7_3D_ERR_ENCODE, 0);
        err = verify_uat_range_rw(einfo.zls.depth_base, req_z);
        if (err != G7_3D_OK)
            return err;
    }
    if (einfo.zls.stencil_base != 0u) {
        uint64_t req_s = 0u;
        if (!g7_render3d_zls_stencil_layout(pdesc.width, pdesc.height, &req_s, NULL))
            return r3d_fail(G7_3D_ERR_ENCODE, 0);
        err = verify_uat_range_rw(einfo.zls.stencil_base, req_s);
        if (err != G7_3D_OK)
            return err;
    }

    /* Clean CPU-written VDM + DATA before validating & kicking hardware. */
    agxw_boot_clean_poc(boot, g_r3d.vdm_mem.cpu, (size_t)G7_3D_VDM_SIZE);
    agxw_boot_clean_poc(boot, g_r3d.data_mem.cpu, (size_t)G7_3D_DATA_SIZE);
    agxw_boot_barrier(boot);

    /* Acquire exclusive synchronous ownership of VM_present (zero VM switch!). */
    if (g_r3d.vm.shared != NULL) {
        int ast = g7_agx_shared_job_acquire(g_r3d.vm.shared, G7_AGX_SHARED_ROLE_PRESENT);
        if (ast == G7_AGX_SHARED_ERR_BUSY)
            return r3d_fail(G7_3D_ERR_BUSY, ast);
        if (ast != G7_AGX_SHARED_OK) {
            if (g_r3d.vm.shared->faulted) {
                g_r3d.faulted = 1u;
                g_r3d.fault_count++;
                return r3d_fail(G7_3D_ERR_GPU_FAULT, g_r3d.vm.shared->last_upstream_status);
            }
            return r3d_fail(G7_3D_ERR_STATE, g_r3d.vm.shared->last_upstream_status);
        }
    } else {
        if (job->inflight_generation != 0u || job->inflight_count != 0u ||
            !agxw_g15_job_retirement_proven(job))
            return r3d_fail(G7_3D_ERR_BUSY, 0);
        if (agxw_g17_boot_read_context(boot, g_r3d.vm.context, ttbat_cur) != 0 ||
            ttbat_cur[0] != g_r3d.vm.ttb0 || ttbat_cur[1] != g_r3d.vm.ttb1) {
            return terminal_fault("g73d_ttbat_drift", G7_3D_ERR_GPU_FAULT,
                                  AGXW_G17_JOB_ERR_STATE, AGXW_G17_JOB_ERR_STATE,
                                  ttbat_cur[0], 0, 0u);
        }
    }

    if (job->generation >= G73D_MAX_GENERATION || g_r3d.pass_count >= G73D_MAX_GENERATION) {
        return terminal_fault("g73d_gen_exhaust", G7_3D_ERR_STATE,
                              AGXW_G17_JOB_ERR_BUSY, AGXW_G17_JOB_ERR_STATE,
                              job->generation, 0, 0u);
    }

    /* Upstream G15C render command validation against live VM_present UAT! */
    st = agxw_g15_job_check_render_vm(job, g_r3d.vm.user_vm,
                                      g_r3d.cmd_scratch, G7_3D_RENDER_CMD_BYTES);
    if (st != 0) {
        G73D_ERR_LOG("g73d_check_render", (uint64_t)(uint32_t)st,
                     job->refusal.detail.step, job->refusal.detail.range_address);
        g7_agx_shared_job_release(g_r3d.vm.shared);
        return r3d_fail(G7_3D_ERR_ENCODE, st);
    }

    /* Verify physical DRAM visibility of VDM head, VDM terminate, and Gen9 PBE! */
    {
        uint8_t head_want[4], term_want[4];
        uint64_t vdm_stream_va = g_r3d.va.vdm_va + G7_3D_VDM_STREAM_OFF;
        head_want[0] = (uint8_t)(G7_3D_VDM_BARRIER_G15C & 0xffu);
        head_want[1] = (uint8_t)((G7_3D_VDM_BARRIER_G15C >> 8) & 0xffu);
        head_want[2] = (uint8_t)((G7_3D_VDM_BARRIER_G15C >> 16) & 0xffu);
        head_want[3] = (uint8_t)((G7_3D_VDM_BARRIER_G15C >> 24) & 0xffu);
        term_want[0] = (uint8_t)(G7_3D_VDM_STREAM_TERMINATE & 0xffu);
        term_want[1] = (uint8_t)((G7_3D_VDM_STREAM_TERMINATE >> 8) & 0xffu);
        term_want[2] = (uint8_t)((G7_3D_VDM_STREAM_TERMINATE >> 16) & 0xffu);
        term_want[3] = (uint8_t)((G7_3D_VDM_STREAM_TERMINATE >> 24) & 0xffu);

        err = verify_phys_exact(vdm_stream_va, head_want, 4u, "g73d_vdm_head");
        if (err == G7_3D_OK)
            err = verify_phys_exact(vdm_stream_va + (uint64_t)einfo.vdm_bytes - 4u,
                                    term_want, 4u, "g73d_vdm_term");
        if (err == G7_3D_OK && color_r != NULL) {
            const uint8_t *pbe_cpu = g_r3d.data_mem.cpu + G7_3D_DATA_PBE_OFF;
            uint64_t pbe_w1 = ld_le64(pbe_cpu + 8u);
            if ((pbe_w1 & ((UINT64_C(1) << 40) - 1u)) != (pdesc.color_va >> 4))
                err = r3d_fail(G7_3D_ERR_ENCODE, -1);
            else
                err = verify_phys_exact(g_r3d.va.data_va + G7_3D_DATA_PBE_OFF,
                                        pbe_cpu, 32u, "g73d_pbe_phys");
        }
        if (err != G7_3D_OK) {
            g7_agx_shared_job_release(g_r3d.vm.shared);
            return err;
        }
    }

    job->defer_doorbell = 0u;
    expected_gen = job->generation + 1u;
    tag = G73D_TAG_PREFIX | (uint64_t)(g_r3d.pass_count + 1u);

    st = agxw_g15_job_submit(job, g_r3d.cmd_scratch, G7_3D_RENDER_CMD_BYTES, tag, NULL);
    if (st != 0) {
        if (job->faulted || boot->faulted) {
            return terminal_fault("g73d_submit_kick", G7_3D_ERR_GPU_FAULT, st,
                                  st < 0 ? st : AGXW_G17_JOB_ERR_FIRMWARE,
                                  tag, 0, 0u);
        }
        g7_agx_shared_job_release(g_r3d.vm.shared);
        if (st == AGXW_G17_JOB_ERR_BUSY)
            return r3d_fail(G7_3D_ERR_BUSY, st);
        return r3d_fail(G7_3D_ERR_GPU_SUBMIT, st);
    }

    g_r3d.last_tag = tag;
    g_r3d.last_vdm_bytes = einfo.vdm_bytes;

    start_ticks = agxw_boot_ticks(boot);
    select_wait_budget(&budget_ticks, &max_polls);

    for (;;) {
        uint64_t now_ticks, delta_ticks;
        int sv;

        retired_tag = ~tag;
        sv = agxw_g15_job_service(job, &retired_tag);
        polls++;

        now_ticks = agxw_boot_ticks(boot);
        delta_ticks = (now_ticks >= start_ticks) ? (now_ticks - start_ticks) : 0u;

        if (sv == AGXW_G17_JOB_SERVICE_RETIRED) {
            uint64_t elapsed_us = ticks_to_us(boot, delta_ticks);
            if (retired_tag != tag ||
                job->inflight_generation != 0u ||
                job->inflight_count != 0u ||
                !agxw_g15_job_retirement_proven(job) ||
                !agxw_g15_job_generation_retired_proven(job, expected_gen)) {
                return terminal_fault("g73d_retire_bad", G7_3D_ERR_GPU_FAULT,
                                      AGXW_G17_JOB_ERR_STATE, AGXW_G17_JOB_ERR_STATE,
                                      retired_tag, 1, elapsed_us);
            }
            if (agxw_g15_boot_halted(boot) != 0 || boot->faulted || job->faulted) {
                return terminal_fault("g73d_post_fault", G7_3D_ERR_GPU_FAULT,
                                      AGXW_G17_JOB_ERR_FIRMWARE, AGXW_G17_JOB_ERR_FIRMWARE,
                                      tag, 1, elapsed_us);
            }
            g_r3d.pass_count++;
            g_r3d.draw_count += pa->draw_count;
            g_r3d.last_elapsed_us = elapsed_us;
            g_r3d.total_gpu_us += elapsed_us;
            if (color_r != NULL) {
                color_r->gpu_dirty = 1u;
                color_r->last_use_seq = ++g_r3d.lru_clock;
            }
            if (depth_r != NULL) {
                depth_r->gpu_dirty = 1u;
                depth_r->last_use_seq = ++g_r3d.lru_clock;
            }
            g7_agx_shared_job_release(g_r3d.vm.shared);
            pa->draw_count = 0u;
            pa->clear_color_en = 0u;
            pa->clear_depth_en = 0u;
            pa->clear_stencil_en = 0u;
            pa->has_work = 0;
            return G7_3D_OK;
        }

        if (sv == AGXW_G17_JOB_SERVICE_IDLE ||
            sv < 0 ||
            agxw_g15_boot_halted(boot) != 0 ||
            boot->faulted || job->faulted) {
            uint64_t elapsed_us = ticks_to_us(boot, delta_ticks);
            return terminal_fault("g73d_wait_fault", G7_3D_ERR_GPU_FAULT,
                                  sv < 0 ? sv : AGXW_G17_JOB_ERR_FIRMWARE,
                                  AGXW_G17_JOB_ERR_FIRMWARE, tag, 1, elapsed_us);
        }

        if ((budget_ticks != 0u && delta_ticks >= budget_ticks) || polls >= max_polls) {
            uint64_t elapsed_us = ticks_to_us(boot, delta_ticks);
            return terminal_fault("g73d_timeout", G7_3D_ERR_GPU_TIMEOUT,
                                  AGXW_G17_JOB_ERR_TIMEOUT, AGXW_G17_JOB_ERR_TIMEOUT,
                                  tag, 1, elapsed_us);
        }

        agxw_boot_sleep_us(boot, (polls <= G7_3D_FAST_POLL_COUNT)
                                     ? G7_3D_FAST_POLL_STEP_US
                                     : G7_3D_POLL_STEP_US);
    }
}

/* ---- Individual Guest Op Handlers --------------------------------------- */

static uint32_t handle_upload_buf(const G7_3D_CMD_UPLOAD_BUF *cmd)
{
    uint32_t need_pages = bytes_to_pages((uint64_t)cmd->size_bytes);
    int idx = find_resource(G7_3D_RES_KIND_BUF, cmd->buf_id);
    struct g73d_resource *r;
    uint32_t start_page = 0u;
    uint32_t err;

    if (idx >= 0 && g_r3d.resources[idx].pinned && g_r3d.pass.has_work) {
        err = flush_render_pass();
        if (err != G7_3D_OK)
            return err;
    }

    if (idx < 0) {
        idx = alloc_resource_slot();
        if (idx < 0)
            return r3d_fail(G7_3D_ERR_RESOURCE_EXHAUST, 0);
        r = &g_r3d.resources[idx];
        memset(r, 0, sizeof(*r));
        r->in_use = 1u;
        r->res_kind = G7_3D_RES_KIND_BUF;
        r->res_id = cmd->buf_id;
    } else {
        r = &g_r3d.resources[idx];
    }

    if (!r->resident || r->pool_page_count < need_pages) {
        if (r->resident)
            release_resource_pages(r);
        err = pool_alloc_pages(need_pages, &start_page);
        if (err != G7_3D_OK) {
            if (!r->resident)
                memset(r, 0, sizeof(*r));
            return err;
        }
        r->pool_page_start = start_page;
        r->pool_page_count = need_pages;
        r->resident = 1u;
    }

    if (g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context, cmd->gpa,
                                   res_cpu_ptr(r), cmd->size_bytes, 1u) != 0)
        return r3d_fail(G7_3D_ERR_GUEST_MEM, -1);

    g73d_clean_cached(g_r3d.vm.boot, res_cpu_ptr(r), (uint64_t)cmd->size_bytes);
    r->kind         = cmd->kind;
    r->size_bytes   = cmd->size_bytes;
    r->stride       = cmd->stride;
    r->guest_gpa    = cmd->gpa;
    r->cpu_dirty    = 0u;
    r->gpu_dirty    = 0u;
    r->pinned       = 1u;
    r->last_use_seq = ++g_r3d.lru_clock;
    g_r3d.uploads++;
    return G7_3D_OK;
}

static uint32_t handle_upload_tex(const G7_3D_CMD_UPLOAD_TEX *cmd)
{
    int idx = find_resource(G7_3D_RES_KIND_TEX, cmd->tex_id);
    struct g73d_resource *r;
    uint32_t need_pages, start_page = 0u, err;
    uint32_t bpp = (cmd->fmt == G7_3D_TEX_FMT_BGRA8 || cmd->fmt == G7_3D_TEX_FMT_XRGB8) ? 4u : 1u;
    uint8_t use_linear = ((cmd->flags & G7_3D_TEX_FLAG_LINEAR) != 0u &&
                          !g7_3d_tex_fmt_is_bc(cmd->fmt) &&
                          cmd->kind == G7_3D_TEX_KIND_2D &&
                          cmd->mip_levels == 1u) ? 1u : 0u;
    uint32_t row_bytes = cmd->w * bpp;
    uint32_t gpu_pitch = use_linear ? ((row_bytes + 15u) & ~15u) : 0u;
    uint64_t alloc_bytes;

    if (use_linear && gpu_pitch < 16u)
        gpu_pitch = 16u;
    alloc_bytes = use_linear ? ((uint64_t)gpu_pitch * (uint64_t)cmd->h)
                             : (uint64_t)cmd->total_bytes;

    /* Zero-copy shared 2D texture import (must be pre-registered in VM_present) */
    if ((cmd->flags & G7_3D_TEX_FLAG_SHARED_2D) != 0u) {
        if (idx < 0)
            idx = find_resource(G7_3D_RES_KIND_RT, cmd->tex_id);
        if (idx < 0 || !g_r3d.resources[idx].resident)
            return r3d_fail(G7_3D_ERR_RESOURCE_UNKNOWN, 0);
        r = &g_r3d.resources[idx];
        if (r->width != cmd->w || r->height != cmd->h)
            return r3d_fail(G7_3D_ERR_DIMENSIONS, 0);
        r->pinned = 1u;
        r->last_use_seq = ++g_r3d.lru_clock;
        return G7_3D_OK;
    }

    if (idx >= 0 && g_r3d.resources[idx].pinned && g_r3d.pass.has_work) {
        err = flush_render_pass();
        if (err != G7_3D_OK)
            return err;
    }

    need_pages = bytes_to_pages(alloc_bytes);
    if (idx < 0) {
        idx = alloc_resource_slot();
        if (idx < 0)
            return r3d_fail(G7_3D_ERR_RESOURCE_EXHAUST, 0);
        r = &g_r3d.resources[idx];
        memset(r, 0, sizeof(*r));
        r->in_use = 1u;
        r->res_kind = G7_3D_RES_KIND_TEX;
        r->res_id = cmd->tex_id;
    } else {
        r = &g_r3d.resources[idx];
        if (r->is_shared_external)
            return r3d_fail(G7_3D_ERR_STATE_INVALID, 0);
    }

    if (!r->resident || r->pool_page_count < need_pages) {
        if (r->resident)
            release_resource_pages(r);
        err = pool_alloc_pages(need_pages, &start_page);
        if (err != G7_3D_OK) {
            if (!r->resident)
                memset(r, 0, sizeof(*r));
            return err;
        }
        r->pool_page_start = start_page;
        r->pool_page_count = need_pages;
        r->resident = 1u;
    }

    if (use_linear && gpu_pitch != row_bytes) {
        uint8_t *dst = res_cpu_ptr(r);
        uint32_t y;
        zero_u64_aligned(dst, (uint64_t)need_pages * G7_3D_PAGE_SIZE);
        for (y = 0u; y < cmd->h; ++y) {
            if (g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context,
                                           cmd->gpa + (uint64_t)y * row_bytes,
                                           dst + (size_t)y * gpu_pitch,
                                           row_bytes, 1u) != 0)
                return r3d_fail(G7_3D_ERR_GUEST_MEM, -1);
        }
    } else {
        if (g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context, cmd->gpa,
                                       res_cpu_ptr(r), cmd->total_bytes, 1u) != 0)
            return r3d_fail(G7_3D_ERR_GUEST_MEM, -1);
    }

    g73d_clean_cached(g_r3d.vm.boot, res_cpu_ptr(r), alloc_bytes);
    r->kind           = cmd->kind;
    r->fmt            = cmd->fmt;
    r->width          = cmd->w;
    r->height         = cmd->h;
    r->depth_or_faces = cmd->depth_or_faces;
    r->mip_levels     = cmd->mip_levels;
    r->size_bytes     = (uint32_t)alloc_bytes;
    r->guest_gpa      = cmd->gpa;
    r->linear         = use_linear;
    r->gpu_pitch      = gpu_pitch;
    r->cpu_dirty      = 0u;
    r->gpu_dirty      = 0u;
    r->pinned         = 1u;
    r->last_use_seq   = ++g_r3d.lru_clock;
    g_r3d.uploads++;
    return G7_3D_OK;
}

static uint32_t handle_bind_rt(const G7_3D_CMD_BIND_RT *cmd)
{
    uint32_t err;
    int color_idx = -1;
    int depth_idx = -1;
    uint32_t pass_w = 0u, pass_h = 0u;

    /* Flush any pending draws/clears on the previous render target before switching! */
    if (g_r3d.pass.has_work) {
        err = flush_render_pass();
        if (err != G7_3D_OK)
            return err;
    }

    if (cmd->color.surf_id != 0u) {
        uint32_t gpu_pitch = (cmd->color.pitch + 15u) & ~15u;
        uint64_t gpu_bytes = (uint64_t)gpu_pitch * (uint64_t)cmd->color.h;
        uint32_t need_pages = bytes_to_pages(gpu_bytes);
        struct g73d_resource *r;

        if (gpu_pitch < 16u) gpu_pitch = 16u;
        color_idx = find_resource(G7_3D_RES_KIND_RT, cmd->color.surf_id);

        if ((cmd->color.flags & G7_3D_RT_FLAG_SHARED_2D) != 0u) {
            if (color_idx < 0 || !g_r3d.resources[color_idx].resident)
                return r3d_fail(G7_3D_ERR_RESOURCE_UNKNOWN, 0);
            r = &g_r3d.resources[color_idx];
            if (r->width != cmd->color.w || r->height != cmd->color.h)
                return r3d_fail(G7_3D_ERR_DIMENSIONS, 0);
            r->pinned = 1u;
            r->last_use_seq = ++g_r3d.lru_clock;
        } else {
            if (color_idx < 0) {
                color_idx = alloc_resource_slot();
                if (color_idx < 0)
                    return r3d_fail(G7_3D_ERR_RESOURCE_EXHAUST, 0);
                r = &g_r3d.resources[color_idx];
                memset(r, 0, sizeof(*r));
                r->in_use = 1u;
                r->res_kind = G7_3D_RES_KIND_RT;
                r->res_id = cmd->color.surf_id;
            } else {
                r = &g_r3d.resources[color_idx];
            }

            if (!r->is_shared_external && (!r->resident || r->pool_page_count < need_pages)) {
                uint32_t start_page = 0u;
                if (r->resident)
                    release_resource_pages(r);
                err = pool_alloc_pages(need_pages, &start_page);
                if (err != G7_3D_OK) {
                    if (!r->resident)
                        memset(r, 0, sizeof(*r));
                    return err;
                }
                r->pool_page_start = start_page;
                r->pool_page_count = need_pages;
                r->resident = 1u;
            }

            r->width     = cmd->color.w;
            r->height    = cmd->color.h;
            r->pitch     = cmd->color.pitch;
            r->gpu_pitch = r->is_shared_external ? r->gpu_pitch : gpu_pitch;
            r->fmt       = cmd->color.fmt;
            r->linear    = 1u;
            r->size_bytes = (uint32_t)gpu_bytes;
            if (cmd->color.gpa != 0u)
                r->guest_gpa = cmd->color.gpa;
            r->pinned = 1u;
            r->last_use_seq = ++g_r3d.lru_clock;

            if ((cmd->color.flags & G7_3D_RT_FLAG_CPU_DIRTY) != 0u &&
                !r->is_shared_external) {
                err = upload_rt_from_guest(r);
                if (err != G7_3D_OK)
                    return err;
            }
        }
        pass_w = cmd->color.w;
        pass_h = cmd->color.h;
    }

    if (cmd->depth.surf_id != 0u) {
        uint64_t z_bytes = 0u, s_bytes = 0u;
        uint32_t z_pages, s_pages = 0u;
        int has_stencil = g7_3d_rt_fmt_has_stencil(cmd->depth.fmt);
        struct g73d_resource *d;

        if (pass_w == 0u) {
            pass_w = cmd->depth.w;
            pass_h = cmd->depth.h;
        }
        if (!g7_render3d_zls_depth_layout(cmd->depth.w, cmd->depth.h, &z_bytes, NULL))
            return r3d_fail(G7_3D_ERR_DIMENSIONS, 0);
        z_pages = bytes_to_pages(z_bytes);
        if (has_stencil) {
            if (!g7_render3d_zls_stencil_layout(cmd->depth.w, cmd->depth.h, &s_bytes, NULL))
                return r3d_fail(G7_3D_ERR_DIMENSIONS, 0);
            s_pages = bytes_to_pages(s_bytes);
        }

        depth_idx = find_resource(G7_3D_RES_KIND_DEPTH, cmd->depth.surf_id);
        if (depth_idx < 0) {
            depth_idx = alloc_resource_slot();
            if (depth_idx < 0)
                return r3d_fail(G7_3D_ERR_RESOURCE_EXHAUST, 0);
            d = &g_r3d.resources[depth_idx];
            memset(d, 0, sizeof(*d));
            d->in_use = 1u;
            d->res_kind = G7_3D_RES_KIND_DEPTH;
            d->res_id = cmd->depth.surf_id;
        } else {
            d = &g_r3d.resources[depth_idx];
        }

        if (!d->resident || d->pool_page_count < z_pages ||
            (has_stencil && d->stencil_page_count < s_pages)) {
            uint32_t z_start = 0u, s_start = 0u;
            if (d->resident)
                release_resource_pages(d);
            err = pool_alloc_pages(z_pages, &z_start);
            if (err != G7_3D_OK) {
                memset(d, 0, sizeof(*d));
                return err;
            }
            if (has_stencil) {
                err = pool_alloc_pages(s_pages, &s_start);
                if (err != G7_3D_OK) {
                    pool_mark_pages(z_start, z_pages, 0u);
                    memset(d, 0, sizeof(*d));
                    return err;
                }
            }
            d->pool_page_start = z_start;
            d->pool_page_count = z_pages;
            d->stencil_page_start = s_start;
            d->stencil_page_count = s_pages;
            d->resident = 1u;
        }

        d->width         = cmd->depth.w;
        d->height        = cmd->depth.h;
        d->fmt           = cmd->depth.fmt;
        d->has_stencil   = has_stencil ? 1u : 0u;
        d->size_bytes    = (uint32_t)z_bytes;
        d->stencil_bytes = (uint32_t)s_bytes;
        d->guest_gpa     = cmd->depth.gpa;
        d->pinned        = 1u;
        d->last_use_seq  = ++g_r3d.lru_clock;
    }

    g_r3d.pass.rt_bound         = 1;
    g_r3d.pass.has_work         = 0;
    g_r3d.pass.color_slot       = color_idx;
    g_r3d.pass.depth_slot       = depth_idx;
    g_r3d.pass.width            = pass_w;
    g_r3d.pass.height           = pass_h;
    g_r3d.pass.color_flags      = cmd->color.flags;
    g_r3d.pass.depth_flags      = cmd->depth.flags;
    g_r3d.pass.clear_color_en   = 0u;
    g_r3d.pass.clear_depth_en   = 0u;
    g_r3d.pass.clear_stencil_en = 0u;
    g_r3d.pass.draw_count       = 0u;
    return G7_3D_OK;
}

static uint32_t handle_clear(const G7_3D_CMD_CLEAR *cmd)
{
    uint32_t err;

    if (!g_r3d.pass.rt_bound)
        return r3d_fail(G7_3D_ERR_STATE_INVALID, 0);
    if (g_r3d.pass.draw_count > 0u) {
        err = flush_render_pass();
        if (err != G7_3D_OK)
            return err;
    }
    if ((cmd->hdr.flags & G7_3D_CLEAR_COLOR) != 0u) {
        if (g_r3d.pass.color_slot < 0)
            return r3d_fail(G7_3D_ERR_STATE_INVALID, 0);
        g_r3d.pass.clear_color_en   = 1u;
        g_r3d.pass.clear_color_argb = cmd->color_argb;
        g_r3d.pass.has_work         = 1;
    }
    if ((cmd->hdr.flags & G7_3D_CLEAR_DEPTH) != 0u) {
        if (g_r3d.pass.depth_slot < 0)
            return r3d_fail(G7_3D_ERR_STATE_INVALID, 0);
        g_r3d.pass.clear_depth_en   = 1u;
        g_r3d.pass.clear_depth_bits = cmd->depth_f32_bits;
        g_r3d.pass.has_work         = 1;
    }
    if ((cmd->hdr.flags & G7_3D_CLEAR_STENCIL) != 0u) {
        if (g_r3d.pass.depth_slot < 0 || !g_r3d.resources[g_r3d.pass.depth_slot].has_stencil)
            return r3d_fail(G7_3D_ERR_STATE_INVALID, 0);
        g_r3d.pass.clear_stencil_en = 1u;
        g_r3d.pass.clear_stencil_u8 = cmd->stencil_u8;
        g_r3d.pass.has_work         = 1;
    }
    return G7_3D_OK;
}

static uint32_t handle_set_shader(const G7_3D_CMD_SET_SHADER *cmd)
{
    int idx = find_shader_slot(cmd->vs_sha256, cmd->ps_sha256);
    if (idx < 0)
        return r3d_fail(G7_3D_ERR_UNPINNED_SHADER, 0);

    g_r3d.pass.shader_slot = idx;
    g_r3d.pass.cur_vs_const_vec4 = cmd->vs_const_vec4_count;
    g_r3d.pass.cur_ps_const_vec4 = cmd->ps_const_vec4_count;

    if (cmd->vs_const_vec4_count > 0u) {
        if (g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context, cmd->vs_const_gpa,
                                       g_r3d.pass.cur_vs_const,
                                       cmd->vs_const_vec4_count * 16u, 1u) != 0)
            return r3d_fail(G7_3D_ERR_GUEST_MEM, -1);
    }
    if (cmd->ps_const_vec4_count > 0u) {
        if (g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context, cmd->ps_const_gpa,
                                       g_r3d.pass.cur_ps_const,
                                       cmd->ps_const_vec4_count * 16u, 1u) != 0)
            return r3d_fail(G7_3D_ERR_GUEST_MEM, -1);
    }
    return G7_3D_OK;
}

static uint32_t handle_set_state(const G7_3D_CMD_SET_STATE *cmd)
{
    g_r3d.pass.cur_state = *cmd;
    g_r3d.pass.state_valid = 1;
    return G7_3D_OK;
}

static uint32_t handle_draw(const G7_3D_CMD_DRAW *cmd)
{
    struct g73d_pass_accum *pa = &g_r3d.pass;
    const struct g73d_shader_slot *sh;
    int vb_idx, ib_idx = -1;
    uint32_t draw_idx;
    struct g7_render3d_draw_desc *dd;
    uint32_t s;

    if (!pa->rt_bound || pa->shader_slot < 0 || !pa->state_valid)
        return r3d_fail(G7_3D_ERR_STATE_INVALID, 0);

    if (pa->draw_count >= G7_3D_MAX_DRAWS_PER_PASS) {
        uint32_t err = flush_render_pass();
        if (err != G7_3D_OK)
            return err;
    }

    vb_idx = find_resource(G7_3D_RES_KIND_BUF, cmd->vb_id);
    if (vb_idx < 0 || !g_r3d.resources[vb_idx].resident ||
        g_r3d.resources[vb_idx].kind != G7_3D_BUF_KIND_VB)
        return r3d_fail(G7_3D_ERR_RESOURCE_UNKNOWN, 0);
    g_r3d.resources[vb_idx].pinned = 1u;
    g_r3d.resources[vb_idx].last_use_seq = ++g_r3d.lru_clock;

    if (cmd->indexed) {
        ib_idx = find_resource(G7_3D_RES_KIND_BUF, cmd->ib_id);
        if (ib_idx < 0 || !g_r3d.resources[ib_idx].resident ||
            g_r3d.resources[ib_idx].kind != G7_3D_BUF_KIND_IB)
            return r3d_fail(G7_3D_ERR_RESOURCE_UNKNOWN, 0);
        g_r3d.resources[ib_idx].pinned = 1u;
        g_r3d.resources[ib_idx].last_use_seq = ++g_r3d.lru_clock;
    }

    sh = &g_r3d.shaders[pa->shader_slot];
    draw_idx = pa->draw_count;
    dd = &g_r3d.pass_draws[draw_idx];
    memset(dd, 0, sizeof(*dd));

    dd->shader        = sh->meta;
    dd->vs_ioto_va    = G7_3D_IOTO_VA + sh->vs_ioto_off;
    dd->fs_ioto_va    = G7_3D_IOTO_VA + sh->fs_ioto_off;
    dd->vit_override  = (sh->meta.vit_bytes != 0u) ? sh->vit : NULL;
    dd->state         = pa->cur_state;
    dd->vb_va         = res_gpu_va(&g_r3d.resources[vb_idx]);
    dd->vb_bytes      = g_r3d.resources[vb_idx].size_bytes;
    dd->ib_va         = (ib_idx >= 0) ? res_gpu_va(&g_r3d.resources[ib_idx]) : 0u;
    dd->ib_bytes      = (ib_idx >= 0) ? g_r3d.resources[ib_idx].size_bytes : 0u;
    dd->prim_type     = cmd->prim_type;
    dd->indexed       = cmd->indexed;
    dd->ib_fmt_u32    = cmd->ib_fmt_u32;
    dd->vertex_stride = cmd->vertex_stride;
    dd->vertex_decl_mask = cmd->vertex_decl_mask;
    dd->base_vertex   = cmd->base_vertex;
    dd->start_index   = cmd->start_index;
    dd->prim_count    = cmd->prim_count;
    dd->num_vertices  = cmd->num_vertices;
    dd->instance_count = 1u;

    /* Resolve all 8 bound textures (supporting both TEX and zero-copy shared RT!) */
    for (s = 0u; s < G7_3D_MAX_SAMPLERS; ++s) {
        uint32_t tid = pa->cur_state.samplers[s].tex_id;
        if (tid != 0u) {
            int tidx = find_resource(G7_3D_RES_KIND_TEX, tid);
            if (tidx < 0)
                tidx = find_resource(G7_3D_RES_KIND_RT, tid);
            if (tidx < 0 || !g_r3d.resources[tidx].resident)
                return r3d_fail(G7_3D_ERR_RESOURCE_UNKNOWN, 0);
            {
                struct g73d_resource *tr = &g_r3d.resources[tidx];
                tr->pinned = 1u;
                tr->last_use_seq = ++g_r3d.lru_clock;
                dd->textures[s].gpu_va          = res_gpu_va(tr);
                dd->textures[s].kind            = tr->res_kind == G7_3D_RES_KIND_RT
                                                      ? G7_3D_TEX_KIND_2D : tr->kind;
                dd->textures[s].fmt             = tr->res_kind == G7_3D_RES_KIND_RT
                                                      ? (tr->fmt == G7_3D_RT_FMT_XRGB8
                                                             ? G7_3D_TEX_FMT_XRGB8
                                                             : G7_3D_TEX_FMT_BGRA8)
                                                      : tr->fmt;
                dd->textures[s].width           = tr->width;
                dd->textures[s].height          = tr->height;
                dd->textures[s].depth_or_faces  = tr->depth_or_faces ? tr->depth_or_faces : 1u;
                dd->textures[s].mip_levels      = tr->mip_levels ? tr->mip_levels : 1u;
                dd->textures[s].linear_stride_B = tr->gpu_pitch;
                dd->textures[s].linear          = tr->linear;
            }
        }
    }

    if (pa->cur_vs_const_vec4 > 0u) {
        memcpy(g_r3d.draw_vs_consts[draw_idx], pa->cur_vs_const,
               (size_t)pa->cur_vs_const_vec4 * 16u);
        dd->vs_const_words = g_r3d.draw_vs_consts[draw_idx];
        dd->vs_const_vec4_count = pa->cur_vs_const_vec4;
    }
    if (pa->cur_ps_const_vec4 > 0u) {
        memcpy(g_r3d.draw_ps_consts[draw_idx], pa->cur_ps_const,
               (size_t)pa->cur_ps_const_vec4 * 16u);
        dd->ps_const_words = g_r3d.draw_ps_consts[draw_idx];
        dd->ps_const_vec4_count = pa->cur_ps_const_vec4;
    }

    pa->draw_shader_slots[draw_idx] = pa->shader_slot;
    pa->draw_count++;
    pa->has_work = 1;
    return G7_3D_OK;
}

static uint32_t handle_sync_read(const G7_3D_CMD_SYNC_READ *cmd)
{
    uint32_t err;
    int idx;
    struct g73d_resource *r;

    if (g_r3d.pass.has_work) {
        err = flush_render_pass();
        if (err != G7_3D_OK)
            return err;
    }

    idx = find_resource(G7_3D_RES_KIND_RT, cmd->surf_id);
    if (idx < 0 || !g_r3d.resources[idx].resident)
        return r3d_fail(G7_3D_ERR_RESOURCE_UNKNOWN, 0);

    r = &g_r3d.resources[idx];
    if (cmd->w > r->width || cmd->h > r->height)
        return r3d_fail(G7_3D_ERR_DIMENSIONS, 0);

    return readback_rt_to_guest(r, cmd->dst_gpa, cmd->pitch, cmd->w, cmd->h);
}

static uint32_t handle_discard_res(const G7_3D_CMD_DISCARD_RES *cmd)
{
    int idx = find_resource(cmd->res_kind, cmd->res_id);
    if (idx < 0)
        return G7_3D_OK; /* Idempotent discard */

    if (g_r3d.pass.has_work &&
        (g_r3d.pass.color_slot == idx || g_r3d.pass.depth_slot == idx ||
         g_r3d.resources[idx].pinned)) {
        uint32_t err = flush_render_pass();
        if (err != G7_3D_OK)
            return err;
    }

    if (g_r3d.pass.color_slot == idx) g_r3d.pass.color_slot = -1;
    if (g_r3d.pass.depth_slot == idx) g_r3d.pass.depth_slot = -1;
    if (g_r3d.pass.color_slot < 0 && g_r3d.pass.depth_slot < 0)
        g_r3d.pass.rt_bound = 0;
    release_resource_pages(&g_r3d.resources[idx]);
    memset(&g_r3d.resources[idx], 0, sizeof(g_r3d.resources[idx]));
    return G7_3D_OK;
}

/* ---- Atomic Batch Pre-Check & Execution --------------------------------- */

static uint32_t precheck_batch_shaders(const uint8_t *raw, const G7_3D_CMD_HEADER *hdr)
{
    uint32_t off = (uint32_t)sizeof(G7_3D_CMD_HEADER);
    uint32_t i;

    for (i = 0u; i < hdr->op_count; ++i) {
        G7_3D_OP_HDR oh;
        g7_3d_abi_copy(&oh, raw + off, sizeof(oh));
        if (oh.opcode == G7_3D_OP_SET_SHADER) {
            G7_3D_CMD_SET_SHADER sc;
            g7_3d_abi_copy(&sc, raw + off, sizeof(sc));
            if (find_shader_slot(sc.vs_sha256, sc.ps_sha256) < 0)
                return r3d_fail(G7_3D_ERR_UNPINNED_SHADER, 0);
        }
        off += oh.size_bytes;
    }
    return G7_3D_OK;
}

uint32_t g7_render3d_submit_batch(const void *cmd_buf, uint32_t cmd_bytes)
{
    const uint8_t *raw = (const uint8_t *)cmd_buf;
    G7_3D_CMD_HEADER hdr;
    uint32_t batch_draws = 0u;
    uint32_t off, op_idx, err;

    if (g_r3d.faulted || (g_r3d.vm.shared != NULL && g_r3d.vm.shared->faulted)) {
        g_r3d.faulted = 1u;
        return r3d_fail(G7_3D_ERR_GPU_FAULT, 0);
    }
    if (!g_r3d.initialized || g_r3d.closed || !boot_live(g_r3d.vm.boot))
        return r3d_fail(G7_3D_ERR_STATE, 0);
    if (g_r3d.busy)
        return r3d_fail(G7_3D_ERR_BUSY, 0);

    /* Phase 1: Complete fail-closed ABI validation before mutating any state! */
    err = g7_3d_validate_batch(raw, cmd_bytes, &batch_draws);
    if (err != G7_3D_OK) {
        g_r3d.fault_count++;
        return r3d_fail(err, 0);
    }
    g7_3d_abi_copy(&hdr, raw, sizeof(hdr));

    /* Phase 2: Attestation gate — reject unpinned shaders before touching pools! */
    err = precheck_batch_shaders(raw, &hdr);
    if (err != G7_3D_OK) {
        g_r3d.fault_count++;
        return err;
    }

    g_r3d.busy = 1u;
    g_r3d.pass.has_work = 0;
    g_r3d.pass.draw_count = 0u;
    g_r3d.pass.clear_color_en = 0u;
    g_r3d.pass.clear_depth_en = 0u;
    g_r3d.pass.clear_stencil_en = 0u;
    unpin_all_resources();

    off = (uint32_t)sizeof(G7_3D_CMD_HEADER);
    for (op_idx = 0u; op_idx < hdr.op_count; ++op_idx) {
        G7_3D_OP_HDR oh;
        g7_3d_abi_copy(&oh, raw + off, sizeof(oh));

        switch (oh.opcode) {
        case G7_3D_OP_CLEAR: {
            G7_3D_CMD_CLEAR c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = handle_clear(&c);
            break;
        }
        case G7_3D_OP_BIND_RT: {
            G7_3D_CMD_BIND_RT c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = handle_bind_rt(&c);
            break;
        }
        case G7_3D_OP_UPLOAD_BUF: {
            G7_3D_CMD_UPLOAD_BUF c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = handle_upload_buf(&c);
            break;
        }
        case G7_3D_OP_UPLOAD_TEX: {
            G7_3D_CMD_UPLOAD_TEX c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = handle_upload_tex(&c);
            break;
        }
        case G7_3D_OP_SET_SHADER: {
            G7_3D_CMD_SET_SHADER c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = handle_set_shader(&c);
            break;
        }
        case G7_3D_OP_SET_STATE: {
            G7_3D_CMD_SET_STATE c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = handle_set_state(&c);
            break;
        }
        case G7_3D_OP_DRAW: {
            G7_3D_CMD_DRAW c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = handle_draw(&c);
            break;
        }
        case G7_3D_OP_SYNC_READ: {
            G7_3D_CMD_SYNC_READ c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = handle_sync_read(&c);
            break;
        }
        case G7_3D_OP_DISCARD_RES: {
            G7_3D_CMD_DISCARD_RES c;
            g7_3d_abi_copy(&c, raw + off, sizeof(c));
            err = handle_discard_res(&c);
            break;
        }
        default:
            err = r3d_fail(G7_3D_ERR_OP_UNKNOWN, 0);
            break;
        }

        if (err != G7_3D_OK) {
            unpin_all_resources();
            g_r3d.pass.has_work = 0;
            g_r3d.pass.draw_count = 0u;
            g_r3d.busy = 0u;
            g_r3d.fault_count++;
            return err;
        }
        off += oh.size_bytes;
    }

    if (g_r3d.pass.has_work) {
        err = flush_render_pass();
        if (err != G7_3D_OK) {
            unpin_all_resources();
            g_r3d.pass.has_work = 0;
            g_r3d.pass.draw_count = 0u;
            g_r3d.busy = 0u;
            return err;
        }
    }

    if ((hdr.flags & G7_3D_BATCH_FLAG_SYNC_RT_AFTER) != 0u &&
        g_r3d.pass.color_slot >= 0) {
        struct g73d_resource *cr = &g_r3d.resources[g_r3d.pass.color_slot];
        if (cr->in_use && cr->resident && !cr->is_shared_external &&
            cr->gpu_dirty && cr->guest_gpa != 0u) {
            err = readback_rt_to_guest(cr, cr->guest_gpa, cr->pitch,
                                       cr->width, cr->height);
            if (err != G7_3D_OK) {
                unpin_all_resources();
                g_r3d.busy = 0u;
                return err;
            }
        }
    }

    unpin_all_resources();
    g_r3d.busy = 0u;
    g_r3d.completed_seq = hdr.seq;
    g_r3d.batch_count++;
    g_r3d.last_err = G7_3D_OK;
    return G7_3D_OK;
}

/* ---- BAR2 MMIO Register Window (+0x640..+0x67C) ------------------------- */

uint32_t g7_render3d_mmio_read(uint32_t reg_off)
{
    switch (reg_off) {
    case G7_3D_REG_ID:
        return g_r3d.initialized ? G7_3D_ID : 0u;
    case G7_3D_REG_VERSION:
        return g_r3d.initialized ? G7_3D_VERSION : 0u;
    case G7_3D_REG_CAPS:
        return g_r3d.initialized ? G7_3D_CAPS_ALL_V2 : 0u;
    case G7_3D_REG_STATUS:
        if (!g_r3d.initialized)
            return g_r3d.faulted ? G7_3D_STATUS_FAULT : 0u;
        if (g_r3d.faulted)
            return G7_3D_STATUS_FAULT;
        return g_r3d.busy ? G7_3D_STATUS_BUSY : G7_3D_STATUS_IDLE;
    case G7_3D_REG_RING_GPA_LO:
        return g_r3d.reg_ring_gpa_lo;
    case G7_3D_REG_RING_GPA_HI:
        return g_r3d.reg_ring_gpa_hi;
    case G7_3D_REG_RING_BYTES:
        return g_r3d.reg_ring_bytes;
    case G7_3D_REG_COMPLETED_SEQ:
        return g_r3d.completed_seq;
    case G7_3D_REG_LAST_ERR:
        return g_r3d.last_err;
    case G7_3D_REG_BATCH_COUNT:
        return g_r3d.batch_count;
    case G7_3D_REG_DRAW_COUNT:
        return g_r3d.draw_count;
    case G7_3D_REG_FAULT_COUNT:
        return g_r3d.fault_count;
    case G7_3D_REG_GPU_US_LO:
        return (uint32_t)(g_r3d.total_gpu_us & UINT64_C(0xffffffff));
    case G7_3D_REG_GPU_US_HI:
        return (uint32_t)(g_r3d.total_gpu_us >> 32);
    default:
        return 0u;
    }
}

void g7_render3d_mmio_write(uint32_t reg_off, uint32_t value)
{
    switch (reg_off) {
    case G7_3D_REG_RING_GPA_LO:
        g_r3d.reg_ring_gpa_lo = value;
        break;
    case G7_3D_REG_RING_GPA_HI:
        g_r3d.reg_ring_gpa_hi = value;
        break;
    case G7_3D_REG_RING_BYTES:
        g_r3d.reg_ring_bytes = value;
        break;
    case G7_3D_REG_DOORBELL: {
        uint64_t gpa = (uint64_t)g_r3d.reg_ring_gpa_lo |
                       ((uint64_t)g_r3d.reg_ring_gpa_hi << 32);
        uint32_t len = g_r3d.reg_ring_bytes;
        (void)value;
        if (!g_r3d.initialized || g_r3d.closed || g_r3d.faulted) {
            (void)r3d_fail(g_r3d.faulted ? G7_3D_ERR_GPU_FAULT : G7_3D_ERR_STATE, 0);
            break;
        }
        if (len < (uint32_t)sizeof(G7_3D_CMD_HEADER) || len > G7_3D_RING_MAX_BYTES ||
            !g7_3d_gpa_range_valid(gpa, (uint64_t)len)) {
            g_r3d.fault_count++;
            (void)r3d_fail(G7_3D_ERR_BOUNDS, 0);
            break;
        }
        if (g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context, gpa,
                                       g_r3d.ring_staging, len, 1u) != 0) {
            g_r3d.fault_count++;
            (void)r3d_fail(G7_3D_ERR_GUEST_MEM, -1);
            break;
        }
        (void)g7_render3d_submit_batch(g_r3d.ring_staging, len);
        break;
    }
    case G7_3D_REG_RESET:
        if (value == G7_3D_RESET_MAGIC)
            (void)g7_render3d_reset();
        break;
    default:
        break;
    }
}

/* ---- Soft Reset, Close & Status Telemetry ------------------------------- */

uint32_t g7_render3d_reset(void)
{
    uint32_t i;

    /* Terminal hardware/GMMU faults remain latched until reboot. */
    if (g_r3d.faulted)
        return r3d_fail(G7_3D_ERR_GPU_FAULT, 0);
    if (!g_r3d.initialized || g_r3d.closed)
        return r3d_fail(G7_3D_ERR_STATE, 0);
    if (g_r3d.busy)
        return r3d_fail(G7_3D_ERR_BUSY, 0);

    for (i = 0u; i < G7_3D_MAX_CACHED_RESOURCES; ++i) {
        if (g_r3d.resources[i].in_use) {
            release_resource_pages(&g_r3d.resources[i]);
            memset(&g_r3d.resources[i], 0, sizeof(g_r3d.resources[i]));
        }
    }
    memset(&g_r3d.pass, 0, sizeof(g_r3d.pass));
    g_r3d.pass.color_slot = -1;
    g_r3d.pass.depth_slot = -1;
    g_r3d.pass.shader_slot = -1;
    g_r3d.last_err = G7_3D_OK;
    return G7_3D_OK;
}

void g7_render3d_close(void)
{
    if (!g_r3d.initialized && g_r3d.closed)
        return;
    if (g_r3d.busy && !g_r3d.faulted) {
        (void)terminal_fault("g73d_close_busy", G7_3D_ERR_STATE,
                             AGXW_G17_JOB_ERR_STATE, AGXW_G17_JOB_ERR_STATE,
                             g_r3d.last_tag, 0, 0u);
    }
    g_r3d.initialized = 0u;
    g_r3d.busy = 0u;
    g_r3d.closed = 1u;
}

void g7_render3d_get_status(struct g7_render3d_status *out)
{
    uint32_t res_cnt = 0u, shared_cnt = 0u, i;

    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    for (i = 0u; i < G7_3D_MAX_CACHED_RESOURCES; ++i) {
        if (g_r3d.resources[i].in_use && g_r3d.resources[i].resident) {
            res_cnt++;
            if (g_r3d.resources[i].is_shared_external)
                shared_cnt++;
        }
    }
    out->initialized          = g_r3d.initialized;
    out->closed               = g_r3d.closed;
    out->faulted              = g_r3d.faulted;
    out->busy                 = g_r3d.busy;
    out->context              = g_r3d.vm.context;
    out->verified_pages       = g_r3d.verified_pages;
    out->caps                 = g_r3d.initialized ? G7_3D_CAPS_ALL_V2 : 0u;
    out->completed_seq        = g_r3d.completed_seq;
    out->last_err             = g_r3d.last_err;
    out->last_upstream_status = g_r3d.last_upstream_status;
    out->batch_count          = g_r3d.batch_count;
    out->pass_count           = g_r3d.pass_count;
    out->draw_count           = g_r3d.draw_count;
    out->fault_count          = g_r3d.fault_count;
    out->resident_resources   = res_cnt;
    out->shared_surfaces      = shared_cnt;
    out->pool_pages_used      = g_r3d.pool_pages_used;
    out->pool_pages_total     = g_r3d.pool_total_pages;
    out->evictions            = g_r3d.evictions;
    out->uploads              = g_r3d.uploads;
    out->readbacks            = g_r3d.readbacks;
    out->pinned_shaders       = g_r3d.pinned_shader_count;
    out->last_vdm_bytes       = g_r3d.last_vdm_bytes;
    out->last_tag             = g_r3d.last_tag;
    out->last_elapsed_us      = g_r3d.last_elapsed_us;
    out->total_gpu_us         = g_r3d.total_gpu_us;
}
