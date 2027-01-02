/* SPDX-License-Identifier: MIT */
/*
 * Freestanding ARM64 G15C (J516c / T6031 / M3 Max / 26B123 & 26C60) native
 * multi-op 2D/Quad/Blur8 compute submitter attached to VM_present's q_cp.
 *
 * Pre-implementation failure model documented in ../ACCEL2D_FAILURE_MODES.md.
 * Zero float/double, zero _fltused, zero __chkstk, zero stur qN.
 */

#include "g7_2d_submit.h"
#include "g7_2d_shaders.h"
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

#if defined(_M_ARM64)
extern void g7_agx_log(const char *name, uint64_t a, uint64_t b, uint64_t c);
#define G72_ERR_LOG(name, a, b, c) \
    g7_agx_log((name), (uint64_t)(a), (uint64_t)(b), (uint64_t)(c))
#else
#define G72_ERR_LOG(name, a, b, c) \
    do {                           \
        (void)(name);              \
        (void)(a);                 \
        (void)(b);                 \
        (void)(c);                 \
    } while (0)
#endif

#define G72_PAGE_SIZE        UINT64_C(0x4000)
#define G72_PHYS_LIMIT       (UINT64_C(1) << 42)
#define G72_KMD_HOLE1_END    UINT64_C(0x1080000000)
#define G72_KMD_HOLE2_START  UINT64_C(0x7000000000)
#define G72_KMD_HOLE2_END    UINT64_C(0x7100000000)
#define G72_ZERO_PAGE_VA     UINT64_C(0x100000000)
#define G72_USC_WINDOW_END   (G7_2D_SHADER_USC_HELPER_VA + (UINT64_C(1) << 32))
#define G72_USER_VA_END      ((UINT64_C(1) << 42) - UINT64_C(0x8000))

#define G72_DESC_PAGES       ((uint32_t)(G7_2D_DESC_SIZE / G72_PAGE_SIZE))
#define G72_CDM_PAGES        ((uint32_t)(G7_2D_CDM_SIZE / G72_PAGE_SIZE))
#define G72_SCRATCH_PAGES    ((uint32_t)(G7_2D_SCRATCH_SIZE / G72_PAGE_SIZE))
#define G72_POOL_PAGES       ((uint32_t)(G7_2D_POOL_SIZE / G72_PAGE_SIZE))
#define G72_USC_CODE_PAGES   ((uint32_t)(G7_2D_USC_CODE_SIZE / G72_PAGE_SIZE))
#define G72_IOTO_PAGES       ((uint32_t)(G7_2D_IOTO_SIZE / G72_PAGE_SIZE))
#define G72_TOTAL_PAGES \
    (G72_DESC_PAGES + G72_CDM_PAGES + G72_SCRATCH_PAGES + G72_POOL_PAGES + \
     G72_USC_CODE_PAGES + G72_IOTO_PAGES)

#define G72_UAT_CHUNK_PAGES  2048u /* 32 MiB per mapping record (9 records total: 1+1+1+4+1+1) */
#define G72_SPAN_COUNT       6u
#define G72_GUARD_COUNT      13u
#define G72_MAX_GENERATION   UINT32_C(0xfffffeff)
#define G72_TAG_PREFIX       UINT64_C(0x4737324400000000) /* "G72D" << 32 */
#define G72_COMPUTE_CMD_BYTES AGXW_G17_UAPI_COMPUTE_SIZE
#define G72_MAX_SURF_BYTES   ((G7_2D_MAX_SURF_BYTES > G7_2D_SCRATCH_SIZE) \
                                  ? (uint64_t)G7_2D_MAX_SURF_BYTES        \
                                  : G7_2D_SCRATCH_SIZE)

#define G72_CDM_LAUNCH_BYTES  40u
#define G72_CDM_BARRIER_BYTES 4u
#define G72_CDM_TERM_BYTES    4u

_Static_assert(G72_PAGE_SIZE == NTASI_AGX_UAT_PAGE_SIZE, "16 KiB UAT granule");
_Static_assert(G72_DESC_PAGES == 16u && G72_CDM_PAGES == 4u &&
               G72_SCRATCH_PAGES == 2048u && G72_POOL_PAGES == 8192u &&
               G72_USC_CODE_PAGES == 4u && G72_IOTO_PAGES == 8u,
               "2D arena page counts must match fixed 16 KiB geometry");
_Static_assert(G7_2D_DESC_VA == G7_2D_SHADER_DESC_VA &&
               G7_2D_USC_CODE_VA == G7_2D_SHADER_USC_CODE_VA &&
               G7_2D_IOTO_VA == G7_2D_SHADER_IOTO_VA,
               "2D submitter VAs must match compiled shader bundle VAs");
_Static_assert(G7_2D_DESC_VA - G72_PAGE_SIZE >= G72_KMD_HOLE1_END &&
               G7_2D_DESC_VA + G7_2D_DESC_SIZE + G72_PAGE_SIZE <= G7_2D_CDM_VA &&
               G7_2D_CDM_VA + G7_2D_CDM_SIZE + G72_PAGE_SIZE <= G7_2D_SCRATCH_VA &&
               G7_2D_SCRATCH_VA + G7_2D_SCRATCH_SIZE + G72_PAGE_SIZE <= G7_2D_POOL_VA &&
               G7_2D_POOL_VA + G7_2D_POOL_SIZE + G72_PAGE_SIZE <= UINT64_C(0x4400000000) &&
               G7_2D_POOL_VA + G7_2D_POOL_SIZE + G72_PAGE_SIZE <= UINT64_C(0x5000000000) &&
               G7_2D_POOL_VA + G7_2D_POOL_SIZE + G72_PAGE_SIZE <= G72_KMD_HOLE2_START,
               "2D data arenas must be guarded and disjoint from Render3D, g7_present & KMD holes");
_Static_assert(G7_2D_USC_CODE_VA - G72_PAGE_SIZE >= UINT64_C(0x10000104000) &&
               G7_2D_USC_CODE_VA + G7_2D_USC_CODE_SIZE + G72_PAGE_SIZE <= G7_2D_IOTO_VA &&
               G7_2D_IOTO_VA + G7_2D_IOTO_SIZE + G72_PAGE_SIZE <= G72_USC_WINDOW_END &&
               G7_2D_IOTO_VA + G7_2D_IOTO_SIZE + G72_PAGE_SIZE <= G72_USER_VA_END,
               "2D USC/IOTO arenas must be guarded inside 4 GiB USC window");
_Static_assert((uint64_t)G7_2D_MAX_DISPATCHES * G7_2D_GPU_DESC_STRIDE == G7_2D_DESC_SIZE,
               "desc arena must hold 512 GPU descriptors");
_Static_assert((uint64_t)G7_2D_MAX_DISPATCHES * G7_2D_SHADER_IOTO_SLOT_BYTES == G7_2D_IOTO_SIZE,
               "IOTO arena must hold 512 per-dispatch IOTO slots");
_Static_assert((uint64_t)G7_2D_MAX_DISPATCHES * (G72_CDM_LAUNCH_BYTES + G72_CDM_BARRIER_BYTES) +
               G72_CDM_TERM_BYTES <= G7_2D_CDM_SIZE,
               "CDM arena must hold 512 worst-case dispatches + barriers + terminate");

struct g72_span_spec {
    uint64_t va;
    uint64_t pa;
    uint8_t *cpu;
    uint64_t size;
    uint32_t pages;
    uint8_t  writable;
    uint8_t  pad[3];
};

struct g72_surface_slot {
    uint8_t  in_use;
    uint8_t  resident;
    uint8_t  cpu_dirty;
    uint8_t  gpu_dirty;
    uint8_t  pinned;
    uint8_t  sync_after;
    uint8_t  pad[2];
    uint32_t surf_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t format;
    uint32_t seg;
    uint32_t byte_offset; /* VRAM byte offset (seg==VRAM) or first-page byte offset (Aperture) */
    uint32_t pfn_count;
    uint32_t pool_page_start;
    uint32_t pool_page_count;
    uint32_t zc_pin_count; /* External scanout pin count (never cleared by unpin_all_surfaces) */
    uint32_t zc_dirty_min_y;
    uint32_t zc_dirty_max_y;
    uint64_t last_use_seq;
};

struct g72_surf_meta_check {
    uint32_t surf_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t format;
};

struct g72_submit_state {
    struct g7_present_vm_handles vm;
    struct g7_2d_guest_ops guest_ops;
    struct g7_2d_zc_hooks zc_hooks;

    struct agxw_g17_job_memory desc_mem;
    struct agxw_g17_job_memory cdm_mem;
    struct agxw_g17_job_memory scratch_mem;
    struct agxw_g17_job_memory pool_mem;
    struct agxw_g17_job_memory usc_code_mem;
    struct agxw_g17_job_memory ioto_mem;

    uint64_t scratch_pages[G72_UAT_CHUNK_PAGES];
    struct ntasi_agx_uat_path_snapshot scratch_journal[G72_UAT_CHUNK_PAGES];

    struct g72_surface_slot surfaces[G7_2D_MAX_SURFACES];
    uint8_t pool_page_used[G72_POOL_PAGES];
    uint32_t pool_pages_used;
    uint64_t lru_clock;

    uint8_t cdm_staging[G7_2D_CDM_SIZE];
    uint8_t cmd_scratch[G72_COMPUTE_CMD_BYTES];
    struct g72_surf_meta_check dry_surfs[G7_2D_MAX_SURFACES * 2u];
    uint32_t batch_dirty_min_y[G7_2D_MAX_SURFACES];
    uint32_t batch_dirty_max_y[G7_2D_MAX_SURFACES];

    uint64_t cached_counter_hz;
    uint64_t cached_normal_ticks;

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
    uint32_t last_err;
    int32_t  last_upstream_status;
    uint32_t last_seq;
    uint32_t last_cdm_bytes;
    uint64_t last_tag;
    uint64_t last_elapsed_us;
    uint64_t total_elapsed_us;
    uint64_t retired_fence_seq;
    uint64_t last_vram_dst_fence;
    uint32_t last_vram_dst_ids[4];
    uint32_t last_vram_dst_count;
    uint8_t  attempted;
    uint8_t  initialized;
    uint8_t  closed;
    uint8_t  faulted;
    uint8_t  steady_vm_verified;
};

static struct g72_submit_state g_2d;
static uint32_t g_2d_pfn_store[G7_2D_MAX_SURFACES][G7_2D_MAX_SURF_PFNS];

static const struct ntasi_agx_uat_params g72_uat_geom42 = {42u, 42u};

#ifdef G7P_HOST_TEST_RESET
void g7_2d_submit_test_reset(void)
{
    memset(&g_2d, 0, sizeof(g_2d));
    memset(g_2d_pfn_store, 0, sizeof(g_2d_pfn_store));
}
#endif

static uint32_t g72_fail(uint32_t err, int32_t upstream)
{
    g_2d.last_err = err;
    g_2d.last_upstream_status = upstream;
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
    if (((pa | size) & (G72_PAGE_SIZE - 1u)) != 0u)
        return 0;
    if (pa >= G72_PHYS_LIMIT || size > G72_PHYS_LIMIT - pa)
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

/* Strict-aligned 64-byte GPR bursts feed Normal-NC write-combining buffers
 * without FP/SIMD registers or unaligned stur qN. */
static void copy_bytes_to_dma(void *dst_v, const void *src_v, uint64_t bytes)
{
    uint8_t *dst = (uint8_t *)dst_v;
    const uint8_t *src = (const uint8_t *)src_v;

#if defined(_M_ARM64) || defined(__aarch64__)
    while (bytes > 0u && (((uintptr_t)dst & 15u) != 0u)) {
        *(volatile uint8_t *)dst = *src;
        dst++;
        src++;
        bytes--;
    }
    if (bytes >= 64u && (((uintptr_t)src & 7u) == 0u)) {
        uint64_t rem = bytes >> 6;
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
            "subs %[rem], %[rem], #1\n\t"
            "b.ne 1b\n\t"
            : [s] "+&r"(src), [d] "+&r"(dst), [rem] "+&r"(rem)
            :
            : "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "cc", "memory"
        );
        bytes &= 63u;
    }
    while (bytes >= 8u && ((((uintptr_t)dst | (uintptr_t)src) & 7u) == 0u)) {
        *(volatile uint64_t *)(void *)dst = *(const uint64_t *)(const void *)src;
        dst += 8u;
        src += 8u;
        bytes -= 8u;
    }
    while (bytes > 0u) {
        *(volatile uint8_t *)dst = *src;
        dst++;
        src++;
        bytes--;
    }
#else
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
#endif
}

/* ---- Non-snooping ARM64 cache coherency for cached 64 MiB surface pool --- */

static void g72_clean_cached(struct agxw_g17_boot *boot, const void *p, uint64_t bytes)
{
    if (bytes == 0u)
        return;
#if (defined(_M_ARM64) || defined(__aarch64__)) && !defined(__APPLE__)
    (void)boot;
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t step = (uintptr_t)4 << ((ctr >> 16) & 15u);
    uintptr_t start = (uintptr_t)p & ~(step - 1u);
    uintptr_t end = (uintptr_t)p + (uintptr_t)bytes;
    for (uintptr_t v = start; v < end; v += step)
        __asm__ volatile("dc cvac, %0" :: "r"(v) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#else
    agxw_boot_clean_poc(boot, p, (size_t)bytes);
    agxw_boot_barrier(boot);
#endif
}

static void g72_invalidate_cached(const void *p, uint64_t bytes)
{
    if (bytes == 0u)
        return;
#if (defined(_M_ARM64) || defined(__aarch64__)) && !defined(__APPLE__)
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t step = (uintptr_t)4 << ((ctr >> 16) & 15u);
    uintptr_t start = (uintptr_t)p & ~(step - 1u);
    uintptr_t end = (uintptr_t)p + (uintptr_t)bytes;
    for (uintptr_t v = start; v < end; v += step)
        __asm__ volatile("dc ivac, %0" :: "r"(v) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)p;
#endif
}

static void g72_clean_invalidate_cached(struct agxw_g17_boot *boot, const void *p, uint64_t bytes)
{
    if (bytes == 0u)
        return;
#if (defined(_M_ARM64) || defined(__aarch64__)) && !defined(__APPLE__)
    (void)boot;
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t step = (uintptr_t)4 << ((ctr >> 16) & 15u);
    uintptr_t start = (uintptr_t)p & ~(step - 1u);
    uintptr_t end = (uintptr_t)p + (uintptr_t)bytes;
    for (uintptr_t v = start; v < end; v += step)
        __asm__ volatile("dc civac, %0" :: "r"(v) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#else
    agxw_boot_clean_poc(boot, p, (size_t)bytes);
    agxw_boot_barrier(boot);
#endif
}

/* ---- Pure-integer IEEE-754 binary32 ordering & bounds helpers ----------- */

static int32_t f32_bits_sort_key(uint32_t bits)
{
    if ((bits & UINT32_C(0x80000000)) != 0u)
        return -(int32_t)(bits & UINT32_C(0x7fffffff));
    return (int32_t)bits;
}

static int32_t f32_bits_floor_clamped(uint32_t bits)
{
    uint32_t sign = bits >> 31;
    uint32_t abs_bits = bits & UINT32_C(0x7fffffff);
    int32_t exp;
    uint32_t mant, shift, ipart, frac;

    if (abs_bits == 0u)
        return 0;
    exp = (int32_t)((abs_bits >> 23) & 0xffu) - 127;
    if (exp < 0)
        return sign ? -1 : 0;
    if (exp >= 14)
        return sign ? -16384 : 16384;
    mant = (abs_bits & UINT32_C(0x007fffff)) | UINT32_C(0x00800000);
    shift = (uint32_t)(23 - exp);
    ipart = mant >> shift;
    frac = (shift == 0u) ? 0u : (mant & ((UINT32_C(1) << shift) - 1u));
    if (sign != 0u)
        return -(int32_t)(ipart + (frac != 0u ? 1u : 0u));
    return (int32_t)ipart;
}

static int32_t f32_bits_ceil_clamped(uint32_t bits)
{
    uint32_t sign = bits >> 31;
    uint32_t abs_bits = bits & UINT32_C(0x7fffffff);
    int32_t exp;
    uint32_t mant, shift, ipart, frac;

    if (abs_bits == 0u)
        return 0;
    exp = (int32_t)((abs_bits >> 23) & 0xffu) - 127;
    if (exp < 0)
        return sign ? 0 : 1;
    if (exp >= 14)
        return sign ? -16384 : 16384;
    mant = (abs_bits & UINT32_C(0x007fffff)) | UINT32_C(0x00800000);
    shift = (uint32_t)(23 - exp);
    ipart = mant >> shift;
    frac = (shift == 0u) ? 0u : (mant & ((UINT32_C(1) << shift) - 1u));
    if (sign != 0u)
        return -(int32_t)ipart;
    return (int32_t)(ipart + (frac != 0u ? 1u : 0u));
}

/* ---- Exact Mesa agx_ioto_load_pack_ldimm_long for patchable IOTO -------- */

static void pack_ioto_ldimm_long(uint16_t dest_half, uint32_t imm, uint8_t out[8])
{
    uint64_t dest = (uint64_t)(UINT16_C(0x800c) | (((dest_half >> 1) & 0xfu) << 4)) |
                    ((uint64_t)(UINT16_C(0x0002) | ((dest_half & 1u) << 2) |
                                (((dest_half >> 5) & 3u) << 6) |
                                (((dest_half >> 7) & 1u) << 3)) << 16);
    uint64_t val  = (uint64_t)((imm & 0x7fu) << 8) |
                    ((uint64_t)(((imm >> 25) & 0x7fu) << 9) << 16) |
                    ((uint64_t)((((imm >> 7) & 0xfu) << 1) |
                                (((imm >> 11) & 3u) << 10)) << 32) |
                    ((uint64_t)(((imm >> 13) & 0xfu) |
                                (((imm >> 17) & 0xffu) << 4)) << 48);
    uint64_t word = dest | val;
    unsigned i;
    for (i = 0u; i < 8u; ++i)
        out[i] = (uint8_t)(word >> (8u * i));
}

static void build_patched_ioto(uint32_t kernel_id, uint64_t desc_va,
                               uint8_t out[G7_2D_SHADER_IOTO_SLOT_BYTES])
{
    const struct g7_2d_kernel_meta *km = &g7_2d_compiled_shaders.kernels[kernel_id];

    memset(out, 0, G7_2D_SHADER_IOTO_SLOT_BYTES);
    memcpy(out, km->ioto_template, km->ioto_bytes);
    pack_ioto_ldimm_long((uint16_t)km->ioto_reloc_dest_half,
                         (uint32_t)(desc_va & UINT64_C(0xffffffff)),
                         out + km->ioto_reloc_offset);
    pack_ioto_ldimm_long((uint16_t)(km->ioto_reloc_dest_half + 2u),
                         (uint32_t)(desc_va >> 32),
                         out + km->ioto_reloc_offset + 8u);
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
    if (g_2d.vm.shared != NULL) {
        g7_agx_shared_job_fault(g_2d.vm.shared, upstream, job_stop_status,
                                detail, capture_snapshot);
    } else {
        if (capture_snapshot && g_2d.vm.boot != NULL && g_2d.vm.boot->g15 != NULL &&
            !g_2d.vm.boot->powered_off) {
            agxw_g15_boot_clear_fault_capture(g_2d.vm.boot);
            agxw_g15_boot_capture_fault_snapshot(g_2d.vm.boot);
        }
        if (g_2d.vm.job != NULL && g_2d.vm.job->published && !g_2d.vm.job->faulted)
            agxw_g15_job_fail_stop(g_2d.vm.job, job_stop_status, detail);
        g7_present_mark_faulted();
    }
    G72_ERR_LOG(tag_name, ((uint64_t)(uint32_t)upstream << 32) | (uint64_t)err,
                detail, elapsed_us);
    g_2d.faulted = 1u;
    g_2d.faults++;
    return g72_fail(err, upstream);
}

/* ---- Bundle & UAT open helpers ------------------------------------------ */

static int validate_shader_bundle(void)
{
    const struct g7_2d_shader_bundle *b = &g7_2d_compiled_shaders;
    uint32_t k;

    if (b->magic != G7_2D_SHADERS_MAGIC || b->version != G7_2D_SHADERS_VERSION ||
        b->usc_code_va != G7_2D_USC_CODE_VA || b->ioto_va != G7_2D_IOTO_VA ||
        b->kernel_count != G7_2D_KERNEL_COUNT ||
        b->usc_code_image == NULL ||
        b->usc_used_bytes == 0u || b->usc_used_bytes > G7_2D_USC_CODE_SIZE)
        return 0;

    for (k = 0u; k < G7_2D_KERNEL_COUNT; ++k) {
        const struct g7_2d_kernel_meta *km = &b->kernels[k];
        if (km->ioto_template == NULL || km->ioto_bytes == 0u ||
            km->ioto_bytes > G7_2D_SHADER_IOTO_SLOT_BYTES ||
            km->ioto_reloc_offset + 16u > km->ioto_bytes ||
            (km->ioto_reloc_dest_half & 1u) != 0u ||
            km->container_bytes == 0u ||
            km->container_offset > b->usc_used_bytes ||
            km->container_bytes > b->usc_used_bytes - km->container_offset ||
            km->entry_offset >= km->container_bytes ||
            km->shader_va != b->usc_code_va + km->container_offset + km->entry_offset ||
            (km->shader_va & 63u) != 0u ||
            km->nr_gprs == 0u || km->agx3b_instrs == 0u ||
            km->launch_template_word0 >= (UINT32_C(1) << 27) ||
            km->launch_template_word1 >= (UINT32_C(1) << 22))
            return 0;
    }
    return 1;
}

static uint32_t alloc_arena(const struct agxw_g17_job_ops *ops,
                            uint32_t purpose, uint64_t bytes,
                            struct agxw_g17_job_memory *out)
{
    struct agxw_g17_job_memory mem;
    int st;

    if (bytes == 0u || (bytes & (G72_PAGE_SIZE - 1u)) != 0u)
        return g72_fail(G7_2D_ERR_STATE, 0);
    memset(&mem, 0, sizeof(mem));
    st = ops->allocate(ops->context, purpose, bytes, &mem);
    if (st != 0 || mem.bytes != bytes ||
        !cpu_span_valid(mem.cpu, bytes) ||
        !phys_span_valid(mem.physical, bytes)) {
        G72_ERR_LOG("g72_alloc", (uint64_t)(uint32_t)st, bytes, mem.physical);
        return g72_fail(G7_2D_ERR_STATE, st);
    }
    *out = mem;
    return G7_2D_OK;
}

static uint32_t validate_spans(const struct agxw_g17_boot *boot,
                               const struct g72_span_spec *spans)
{
    const struct agxw_hardware_profile *prof = agxw_profile_lookup(AGXW_PROFILE_J516C);
    uint32_t i, j;

    if (prof == NULL)
        return G7_2D_ERR_STATE;

    for (i = 0u; i < G72_SPAN_COUNT; ++i) {
        if (!cpu_span_valid(spans[i].cpu, spans[i].size) ||
            !phys_span_valid(spans[i].pa, spans[i].size) ||
            spans[i].pages == 0u ||
            (uint64_t)spans[i].pages * G72_PAGE_SIZE != spans[i].size)
            return G7_2D_ERR_STATE;
        if ((spans[i].va & (G72_PAGE_SIZE - 1u)) != 0u ||
            !agxw_profile_user_range(prof, spans[i].va, spans[i].size))
            return G7_2D_ERR_STATE;
        for (j = i + 1u; j < G72_SPAN_COUNT; ++j) {
            if (ranges_overlap(spans[i].va, spans[i].size, spans[j].va, spans[j].size) ||
                ranges_overlap(spans[i].pa, spans[i].size, spans[j].pa, spans[j].size) ||
                ranges_overlap((uint64_t)(uintptr_t)spans[i].cpu, spans[i].size,
                               (uint64_t)(uintptr_t)spans[j].cpu, spans[j].size))
                return G7_2D_ERR_STATE;
        }
        for (j = 0u; j < AGXW_G17_REGIONS; ++j) {
            if (ranges_overlap(spans[i].pa, spans[i].size,
                               boot->config.regions[j].physical,
                               boot->config.regions[j].size))
                return G7_2D_ERR_STATE;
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
                            G72_PAGE_SIZE)))
            return G7_2D_ERR_STATE;
    }
    return G7_2D_OK;
}

static uint32_t map_span_chunked(const struct g72_span_spec *sp,
                                 const struct ntasi_agx_uat_prot *prot)
{
    uint32_t done = 0u;

    while (done < sp->pages) {
        uint32_t chunk = sp->pages - done;
        uint32_t i;
        int32_t ust;

        if (chunk > G72_UAT_CHUNK_PAGES)
            chunk = G72_UAT_CHUNK_PAGES;
        for (i = 0u; i < chunk; ++i)
            g_2d.scratch_pages[i] = sp->pa + (uint64_t)(done + i) * G72_PAGE_SIZE;

        ust = agxw_kernel_uat_map_pages(g_2d.vm.user_vm,
                                        sp->va + (uint64_t)done * G72_PAGE_SIZE,
                                        g_2d.scratch_pages, chunk,
                                        prot, g_2d.scratch_journal, chunk);
        if (ust != AGXW_KERNEL_UAT_OK) {
            G72_ERR_LOG("g72_uat_map", sp->va + (uint64_t)done * G72_PAGE_SIZE,
                        sp->pa + (uint64_t)done * G72_PAGE_SIZE,
                        (uint64_t)(uint32_t)ust);
            return g72_fail(G7_2D_ERR_GPU_FAULT, ust);
        }
        done += chunk;
    }
    return G7_2D_OK;
}

static uint32_t verify_span_pages(const struct g72_span_spec *sp,
                                  const struct ntasi_agx_uat_prot *prot,
                                  uint32_t *verified_io)
{
    uint32_t i;

    for (i = 0u; i < sp->pages; ++i) {
        uint64_t va = sp->va + (uint64_t)i * G72_PAGE_SIZE;
        uint64_t want_pa = sp->pa + (uint64_t)i * G72_PAGE_SIZE;
        uint64_t want_pte = 0u, got_pa = 0u, got_pte = 0u;
        int32_t ust;

        ust = ntasi_agx_uat_pte_encode(&g72_uat_geom42, want_pa, prot, &want_pte);
        if (ust != NTASI_AGX_UAT_OK)
            return g72_fail(G7_2D_ERR_GPU_FAULT, ust);
        ust = agxw_kernel_uat_translate(g_2d.vm.user_vm, va, &got_pa, &got_pte);
        if (ust != AGXW_KERNEL_UAT_OK || got_pa != want_pa || got_pte != want_pte) {
            G72_ERR_LOG("g72_uat_verify", va, got_pa, got_pte);
            return g72_fail(G7_2D_ERR_GPU_FAULT, ust != 0 ? ust : -1);
        }
        if (verified_io != NULL)
            (*verified_io)++;
    }
    return G7_2D_OK;
}

static uint32_t verify_all_guards(void)
{
    static const uint64_t guards[G72_GUARD_COUNT] = {
        G72_ZERO_PAGE_VA,
        G7_2D_DESC_VA - G72_PAGE_SIZE,
        G7_2D_DESC_VA + G7_2D_DESC_SIZE,
        G7_2D_CDM_VA - G72_PAGE_SIZE,
        G7_2D_CDM_VA + G7_2D_CDM_SIZE,
        G7_2D_SCRATCH_VA - G72_PAGE_SIZE,
        G7_2D_SCRATCH_VA + G7_2D_SCRATCH_SIZE,
        G7_2D_POOL_VA - G72_PAGE_SIZE,
        G7_2D_POOL_VA + G7_2D_POOL_SIZE,
        G7_2D_USC_CODE_VA - G72_PAGE_SIZE,
        G7_2D_USC_CODE_VA + G7_2D_USC_CODE_SIZE,
        G7_2D_IOTO_VA - G72_PAGE_SIZE,
        G7_2D_IOTO_VA + G7_2D_IOTO_SIZE,
    };
    uint32_t i;

    for (i = 0u; i < G72_GUARD_COUNT; ++i) {
        uint64_t got_pa = 0u, got_pte = 0u;
        int32_t ust = agxw_kernel_uat_translate(g_2d.vm.user_vm, guards[i], &got_pa, &got_pte);
        if (ust != NTASI_AGX_UAT_ERR_UNMAPPED) {
            G72_ERR_LOG("g72_guard", guards[i], got_pa, (uint64_t)(uint32_t)ust);
            return g72_fail(G7_2D_ERR_GPU_FAULT, ust == 0 ? -1 : ust);
        }
    }
    return G7_2D_OK;
}

uint32_t g7_2d_open(const struct g7_present_vm_handles *vm,
                    const struct agxw_g17_job_ops *ops,
                    const struct g7_2d_guest_ops *guest_ops)
{
    struct g72_span_spec spans[G72_SPAN_COUNT];
    struct ntasi_agx_uat_prot prot_rw, prot_ro;
    uint32_t verified = 0u;
    uint32_t i;
    uint32_t err;

    if (g_2d.initialized || g_2d.attempted || g_2d.closed || g_2d.faulted)
        return g72_fail(G7_2D_ERR_STATE, 0);
    if (vm == NULL || ops == NULL || guest_ops == NULL ||
        ops->allocate == NULL || ops->read_physical == NULL ||
        guest_ops->copy_surface == NULL ||
        vm->boot == NULL || vm->job == NULL || vm->user_vm == NULL)
        return g72_fail(G7_2D_ERR_ARGUMENT, 0);
    if (!boot_live(vm->boot) || !vm->job->published || vm->job->faulted ||
        !vm->job->compute_owner || !vm->job->compute_installed)
        return g72_fail(G7_2D_ERR_STATE, 0);
    if (vm->shared != NULL && (vm->shared->faulted || vm->shared->closed || vm->shared->busy))
        return g72_fail(G7_2D_ERR_STATE, 0);
    if (counter_hz(vm->boot) == 0u || !validate_shader_bundle())
        return g72_fail(G7_2D_ERR_STATE, 0);

    if (ntasi_agx_uat_user_protection(true, true, &prot_rw) != NTASI_AGX_UAT_OK ||
        ntasi_agx_uat_user_protection(true, false, &prot_ro) != NTASI_AGX_UAT_OK)
        return g72_fail(G7_2D_ERR_GPU_FAULT, 0);

    memset(&g_2d, 0, sizeof(g_2d));
    memset(g_2d_pfn_store, 0, sizeof(g_2d_pfn_store));
    g_2d.attempted = 1u;
    g_2d.vm = *vm;
    g_2d.guest_ops = *guest_ops;
    g_2d.cached_counter_hz = counter_hz(vm->boot);
    g_2d.cached_normal_ticks = us_to_ticks(vm->boot, G7P_SUBMIT_NORMAL_TIMEOUT_US);

    /* Allocate 6 private 16 KiB-aligned GPU arenas. */
    if ((err = alloc_arena(ops, AGXW_G17_JOB_MEM_BUNDLE, G7_2D_DESC_SIZE, &g_2d.desc_mem)) != G7_2D_OK ||
        (err = alloc_arena(ops, AGXW_G17_JOB_MEM_BUNDLE, G7_2D_CDM_SIZE, &g_2d.cdm_mem)) != G7_2D_OK ||
        (err = alloc_arena(ops, G7_2D_MEM_SCRATCH, G7_2D_SCRATCH_SIZE, &g_2d.scratch_mem)) != G7_2D_OK ||
        (err = alloc_arena(ops, G7_2D_MEM_POOL, G7_2D_POOL_SIZE, &g_2d.pool_mem)) != G7_2D_OK ||
        (err = alloc_arena(ops, AGXW_G17_JOB_MEM_BUNDLE, G7_2D_USC_CODE_SIZE, &g_2d.usc_code_mem)) != G7_2D_OK ||
        (err = alloc_arena(ops, AGXW_G17_JOB_MEM_BUNDLE, G7_2D_IOTO_SIZE, &g_2d.ioto_mem)) != G7_2D_OK) {
        g_2d.faulted = 1u;
        return err;
    }

    spans[0] = (struct g72_span_spec){
        G7_2D_DESC_VA, g_2d.desc_mem.physical, g_2d.desc_mem.cpu,
        G7_2D_DESC_SIZE, G72_DESC_PAGES, 0u, {0u, 0u, 0u}};
    spans[1] = (struct g72_span_spec){
        G7_2D_CDM_VA, g_2d.cdm_mem.physical, g_2d.cdm_mem.cpu,
        G7_2D_CDM_SIZE, G72_CDM_PAGES, 0u, {0u, 0u, 0u}};
    spans[2] = (struct g72_span_spec){
        G7_2D_SCRATCH_VA, g_2d.scratch_mem.physical, g_2d.scratch_mem.cpu,
        G7_2D_SCRATCH_SIZE, G72_SCRATCH_PAGES, 1u, {0u, 0u, 0u}};
    spans[3] = (struct g72_span_spec){
        G7_2D_POOL_VA, g_2d.pool_mem.physical, g_2d.pool_mem.cpu,
        G7_2D_POOL_SIZE, G72_POOL_PAGES, 1u, {0u, 0u, 0u}};
    spans[4] = (struct g72_span_spec){
        G7_2D_USC_CODE_VA, g_2d.usc_code_mem.physical, g_2d.usc_code_mem.cpu,
        G7_2D_USC_CODE_SIZE, G72_USC_CODE_PAGES, 0u, {0u, 0u, 0u}};
    spans[5] = (struct g72_span_spec){
        G7_2D_IOTO_VA, g_2d.ioto_mem.physical, g_2d.ioto_mem.cpu,
        G7_2D_IOTO_SIZE, G72_IOTO_PAGES, 0u, {0u, 0u, 0u}};

    err = validate_spans(vm->boot, spans);
    if (err != G7_2D_OK) {
        g_2d.faulted = 1u;
        return g72_fail(err, 0);
    }

    if (vm->shared != NULL) {
        struct g7_agx_shared_span shared_spans[G72_SPAN_COUNT];
        for (i = 0u; i < G72_SPAN_COUNT; ++i) {
            shared_spans[i].pa = spans[i].pa;
            shared_spans[i].cpu = (uintptr_t)spans[i].cpu;
            shared_spans[i].size = spans[i].size;
            shared_spans[i].role = G7_AGX_SHARED_ROLE_PRESENT;
            shared_spans[i].pad = 0u;
        }
        if (g7_agx_shared_job_check_disjoint(vm->shared, shared_spans,
                                             G72_SPAN_COUNT) != G7_AGX_SHARED_OK) {
            g_2d.faulted = 1u;
            return g72_fail(G7_2D_ERR_STATE, 0);
        }
    }

    /* Populate static USC shader container image and zero working arenas. */
    zero_u64_aligned(g_2d.desc_mem.cpu, G7_2D_DESC_SIZE);
    zero_u64_aligned(g_2d.cdm_mem.cpu, G7_2D_CDM_SIZE);
    zero_u64_aligned(g_2d.usc_code_mem.cpu, G7_2D_USC_CODE_SIZE);
    zero_u64_aligned(g_2d.ioto_mem.cpu, G7_2D_IOTO_SIZE);
    copy_bytes_to_dma(g_2d.usc_code_mem.cpu, g7_2d_compiled_shaders.usc_code_image,
                      g7_2d_compiled_shaders.usc_used_bytes);
    if ((ops->flags & AGXW_G17_JOB_ZEROED) == 0u) {
        zero_u64_aligned(g_2d.scratch_mem.cpu, G7_2D_SCRATCH_SIZE);
        zero_u64_aligned(g_2d.pool_mem.cpu, G7_2D_POOL_SIZE);
    }

    /* Clean static RO arenas and clean+invalidate cached RW pool/scratch so no
     * dirty CPU cache lines ever write back over future GPU output. */
    agxw_boot_clean_poc(vm->boot, g_2d.desc_mem.cpu, (size_t)G7_2D_DESC_SIZE);
    agxw_boot_clean_poc(vm->boot, g_2d.cdm_mem.cpu, (size_t)G7_2D_CDM_SIZE);
    agxw_boot_clean_poc(vm->boot, g_2d.usc_code_mem.cpu, (size_t)G7_2D_USC_CODE_SIZE);
    agxw_boot_clean_poc(vm->boot, g_2d.ioto_mem.cpu, (size_t)G7_2D_IOTO_SIZE);
    g72_clean_invalidate_cached(vm->boot, g_2d.scratch_mem.cpu, G7_2D_SCRATCH_SIZE);
    g72_clean_invalidate_cached(vm->boot, g_2d.pool_mem.cpu, G7_2D_POOL_SIZE);
    agxw_boot_barrier(vm->boot);

    /* Map all 6 spans into VM_present's 42/42 user UAT (9 records, 4 L3 tables). */
    agxw_kernel_uat_batch_begin(vm->user_vm);
    for (i = 0u; i < G72_SPAN_COUNT; ++i) {
        const struct ntasi_agx_uat_prot *prot = spans[i].writable ? &prot_rw : &prot_ro;
        err = map_span_chunked(&spans[i], prot);
        if (err != G7_2D_OK) {
            agxw_kernel_uat_batch_end(vm->user_vm);
            g_2d.faulted = 1u;
            return err;
        }
    }
    agxw_kernel_uat_batch_end(vm->user_vm);
    if (vm->boot->ops.tlbi_asid != NULL)
        vm->boot->ops.tlbi_asid(vm->boot->ops.context, vm->context);
    else
        vm->boot->ops.tlbi_all(vm->boot->ops.context);

    for (i = 0u; i < G72_SPAN_COUNT; ++i) {
        const struct ntasi_agx_uat_prot *prot = spans[i].writable ? &prot_rw : &prot_ro;
        err = verify_span_pages(&spans[i], prot, &verified);
        if (err != G7_2D_OK) {
            g_2d.faulted = 1u;
            return err;
        }
    }
    if (verified != G72_TOTAL_PAGES) {
        g_2d.faulted = 1u;
        return g72_fail(G7_2D_ERR_GPU_FAULT, -1);
    }
    err = verify_all_guards();
    if (err != G7_2D_OK) {
        g_2d.faulted = 1u;
        return err;
    }

    /* Verify USC shader code head is physically visible in DRAM. */
    {
        uint8_t rb[48];
        uint32_t cmp_len = g7_2d_compiled_shaders.usc_used_bytes < 48u
                               ? g7_2d_compiled_shaders.usc_used_bytes
                               : 48u;
        memset(rb, 0, sizeof(rb));
        if (ops->read_physical(ops->context, g_2d.usc_code_mem.physical, rb, cmp_len) != 0 ||
            memcmp(rb, g7_2d_compiled_shaders.usc_code_image, cmp_len) != 0) {
            g_2d.faulted = 1u;
            return g72_fail(G7_2D_ERR_GPU_FAULT, -1);
        }
    }

    g_2d.verified_pages = verified;
    g_2d.initialized = 1u;
    g_2d.last_err = G7_2D_OK;
    g_2d.last_upstream_status = 0;
    return G7_2D_OK;
}

uint32_t g7_2d_open_from_present(const struct agxw_g17_job_ops *ops,
                                 const struct g7_2d_guest_ops *guest_ops)
{
    struct g7_present_vm_handles vm;
    int st = g7_present_get_vm_handles(&vm);
    if (st != G7P_SUBMIT_OK)
        return g72_fail(st == G7P_SUBMIT_ERR_FAULT ? G7_2D_ERR_GPU_FAULT : G7_2D_ERR_STATE, st);
    return g7_2d_open(&vm, ops, guest_ops);
}

/* ---- Surface table & 64 MiB 16 KiB-aligned LRU surface pool ------------- */

static int find_surface_slot(uint32_t surf_id)
{
    uint32_t i;
    if (surf_id == 0u)
        return -1;
    for (i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
        if (g_2d.surfaces[i].in_use && g_2d.surfaces[i].surf_id == surf_id)
            return (int)i;
    }
    return -1;
}

static uint64_t surf_byte_size(uint32_t height, uint32_t pitch)
{
    return (uint64_t)height * (uint64_t)pitch;
}

static uint32_t surf_gpu_pages(uint32_t height, uint32_t pitch)
{
    uint64_t bytes = surf_byte_size(height, pitch);
    return (uint32_t)((bytes + G72_PAGE_SIZE - 1u) / G72_PAGE_SIZE);
}

static uint64_t surf_gpu_va(const struct g72_surface_slot *s)
{
    return G7_2D_POOL_VA + (uint64_t)s->pool_page_start * G72_PAGE_SIZE;
}

static uint8_t *surf_cpu_ptr(const struct g72_surface_slot *s)
{
    return g_2d.pool_mem.cpu + (size_t)s->pool_page_start * (size_t)G72_PAGE_SIZE;
}

static void pool_mark_pages(uint32_t start, uint32_t count, uint8_t val)
{
    uint32_t i;
    for (i = 0u; i < count; ++i)
        g_2d.pool_page_used[start + i] = val;
    if (val != 0u)
        g_2d.pool_pages_used += count;
    else
        g_2d.pool_pages_used -= count;
}

static int pool_find_run(uint32_t need_pages, uint32_t *start_out)
{
    uint32_t run = 0u;
    uint32_t start = 0u;
    uint32_t i;

    for (i = 0u; i < G72_POOL_PAGES; ++i) {
        if (g_2d.pool_page_used[i] == 0u) {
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

static uint32_t readback_surface(uint32_t slot_idx)
{
    struct g72_surface_slot *s = &g_2d.surfaces[slot_idx];
    uint64_t bytes;
    uint8_t *cpu;
    int rc;

    if (!s->in_use || !s->resident || !s->gpu_dirty)
        return G7_2D_OK;

    bytes = surf_byte_size(s->height, s->pitch);
    cpu = surf_cpu_ptr(s);
    g72_invalidate_cached(cpu, bytes);
    rc = g_2d.guest_ops.copy_surface(g_2d.guest_ops.context,
                                     s->seg, s->byte_offset,
                                     g_2d_pfn_store[slot_idx], s->pfn_count,
                                     s->width, s->height, s->pitch,
                                     cpu, 0u);
    if (rc != 0)
        return g72_fail(G7_2D_ERR_GUEST_MEM, rc);
    s->gpu_dirty = 0u;
    g_2d.readbacks++;
    return G7_2D_OK;
}

static uint32_t upload_surface(uint32_t slot_idx)
{
    struct g72_surface_slot *s = &g_2d.surfaces[slot_idx];
    uint64_t bytes;
    uint8_t *cpu;
    int rc;

    if (!s->in_use || !s->resident)
        return g72_fail(G7_2D_ERR_STATE, 0);

    bytes = surf_byte_size(s->height, s->pitch);
    cpu = surf_cpu_ptr(s);
    rc = g_2d.guest_ops.copy_surface(g_2d.guest_ops.context,
                                     s->seg, s->byte_offset,
                                     g_2d_pfn_store[slot_idx], s->pfn_count,
                                     s->width, s->height, s->pitch,
                                     cpu, 1u);
    if (rc != 0)
        return g72_fail(G7_2D_ERR_GUEST_MEM, rc);
    g72_clean_cached(g_2d.vm.boot, cpu, bytes);
    s->cpu_dirty = 0u;
    s->gpu_dirty = 0u;
    s->zc_dirty_min_y = 0u;
    s->zc_dirty_max_y = s->height;
    g_2d.uploads++;
    return G7_2D_OK;
}

static int slot_is_protected(const struct g72_surface_slot *s)
{
    if (s->pinned || s->zc_pin_count != 0u)
        return 1;
    if (g_2d.zc_hooks.can_evict_slot != NULL &&
        g_2d.zc_hooks.can_evict_slot(g_2d.zc_hooks.context, s->surf_id) == 0)
        return 1;
    return 0;
}

static void notify_vram_resident(uint32_t slot_idx)
{
    const struct g72_surface_slot *s = &g_2d.surfaces[slot_idx];
    if (g_2d.zc_hooks.on_vram_resident == NULL ||
        !s->in_use || !s->resident || s->seg != G7_2D_SEG_VRAM)
        return;
    g_2d.zc_hooks.on_vram_resident(
        g_2d.zc_hooks.context,
        s->surf_id,
        slot_idx,
        s->byte_offset,
        s->width,
        s->height,
        s->pitch,
        s->format,
        surf_gpu_va(s),
        g_2d.pool_mem.physical + (uint64_t)s->pool_page_start * G72_PAGE_SIZE,
        surf_cpu_ptr(s),
        s->pool_page_start,
        s->pool_page_count);
}

static void notify_vram_evicted(uint32_t slot_idx)
{
    const struct g72_surface_slot *s = &g_2d.surfaces[slot_idx];
    if (g_2d.zc_hooks.on_vram_evicted == NULL ||
        !s->in_use || s->seg != G7_2D_SEG_VRAM)
        return;
    g_2d.zc_hooks.on_vram_evicted(g_2d.zc_hooks.context, s->surf_id);
}

static uint32_t evict_one_lru(void)
{
    int best = -1;
    uint64_t best_seq = UINT64_MAX;
    uint32_t i;

    for (i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
        const struct g72_surface_slot *s = &g_2d.surfaces[i];
        if (!s->in_use || !s->resident || slot_is_protected(s))
            continue;
        if (s->last_use_seq < best_seq) {
            best_seq = s->last_use_seq;
            best = (int)i;
        }
    }
    if (best < 0)
        return g72_fail(G7_2D_ERR_POOL_FULL, 0);

    if (g_2d.surfaces[best].gpu_dirty) {
        uint32_t err = readback_surface((uint32_t)best);
        if (err != G7_2D_OK)
            return err;
    }
    notify_vram_evicted((uint32_t)best);
    pool_mark_pages(g_2d.surfaces[best].pool_page_start,
                    g_2d.surfaces[best].pool_page_count, 0u);
    g_2d.surfaces[best].resident = 0u;
    g_2d.surfaces[best].pool_page_start = 0u;
    g_2d.surfaces[best].pool_page_count = 0u;
    g_2d.surfaces[best].cpu_dirty = 1u;
    g_2d.evictions++;
    return G7_2D_OK;
}

static int pool_find_run_before(uint32_t need_pages, uint32_t limit_start,
                                uint32_t *start_out)
{
    uint32_t run = 0u;
    uint32_t start = 0u;
    uint32_t i;
    uint32_t scan_end = limit_start + need_pages;

    if (scan_end > G72_POOL_PAGES)
        scan_end = G72_POOL_PAGES;

    for (i = 0u; i < scan_end; ++i) {
        if (g_2d.pool_page_used[i] == 0u) {
            if (run == 0u)
                start = i;
            run++;
            if (run == need_pages) {
                if (start < limit_start) {
                    *start_out = start;
                    return 1;
                }
                return 0;
            }
        } else {
            run = 0u;
            if (i + 1u >= limit_start)
                return 0;
        }
    }
    return 0;
}

/* Idle-GPU ascending-offset in-place pool compaction.
 * Eliminates external fragmentation (critical at 1728x1117 where each full
 * surface requires 472 contiguous 16 KiB pages) without evicting pinned or
 * hot resident surfaces, while anchoring any externally pinned zero-copy
 * primary slots in place so in-flight GPU VAs never move. Only called during
 * ensure_resident() before CDM encoding, while the GPU is completely idle. */
static void compact_pool(void)
{
    uint8_t order[G7_2D_MAX_SURFACES];
    uint8_t anchored[G7_2D_MAX_SURFACES];
    uint32_t cnt = 0u;
    uint32_t i, j, k;
    uint32_t total_used = 0u;

    memset(anchored, 0, sizeof(anchored));
    for (i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
        if (g_2d.surfaces[i].in_use && g_2d.surfaces[i].resident) {
            uint32_t start = g_2d.surfaces[i].pool_page_start;
            /* Externally pinned zero-copy slots must stay at their exact VA. */
            if (g_2d.surfaces[i].zc_pin_count != 0u ||
                (g_2d.zc_hooks.can_evict_slot != NULL &&
                 g_2d.zc_hooks.can_evict_slot(g_2d.zc_hooks.context,
                                              g_2d.surfaces[i].surf_id) == 0)) {
                anchored[i] = 1u;
            }
            j = cnt;
            while (j > 0u &&
                   g_2d.surfaces[order[j - 1u]].pool_page_start > start) {
                order[j] = order[j - 1u];
                j--;
            }
            order[j] = (uint8_t)i;
            cnt++;
        }
    }

    memset(g_2d.pool_page_used, 0, sizeof(g_2d.pool_page_used));
    for (i = 0u; i < cnt; ++i) {
        uint32_t idx = order[i];
        if (anchored[idx]) {
            const struct g72_surface_slot *s = &g_2d.surfaces[idx];
            for (k = 0u; k < s->pool_page_count; ++k)
                g_2d.pool_page_used[s->pool_page_start + k] = 1u;
            total_used += s->pool_page_count;
        }
    }

    for (i = 0u; i < cnt; ++i) {
        uint32_t idx = order[i];
        struct g72_surface_slot *s = &g_2d.surfaces[idx];
        uint32_t new_start = s->pool_page_start;

        if (anchored[idx])
            continue;

        if (pool_find_run_before(s->pool_page_count, s->pool_page_start, &new_start)) {
            uint64_t bytes = surf_byte_size(s->height, s->pitch);
            uint8_t *old_ptr = g_2d.pool_mem.cpu +
                               (size_t)s->pool_page_start * (size_t)G72_PAGE_SIZE;
            uint8_t *new_ptr = g_2d.pool_mem.cpu +
                               (size_t)new_start * (size_t)G72_PAGE_SIZE;
            if (!s->cpu_dirty && bytes > 0u) {
                /* Ascending-offset forward copy is strictly overlap-safe because
                 * new_ptr < old_ptr; invalidate before read so GPU DRAM output is
                 * visible, then clean+invalidate dst so zero dirty lines remain. */
                g72_invalidate_cached(old_ptr, bytes);
                copy_bytes_to_dma(new_ptr, old_ptr, bytes);
                g72_clean_invalidate_cached(g_2d.vm.boot, new_ptr, bytes);
            }
            s->pool_page_start = new_start;
            for (k = 0u; k < s->pool_page_count; ++k)
                g_2d.pool_page_used[new_start + k] = 1u;
            if (s->seg == G7_2D_SEG_VRAM) {
                /* If zero-copy rebind resets gpu_clean=0 after moving this VRAM
                 * primary, flush dirty GPU pixels to BAR0 so any CPU fallback
                 * before the next draw sees up-to-date pixels. */
                if (s->gpu_dirty)
                    (void)readback_surface(idx);
                notify_vram_resident(idx);
            }
        } else {
            for (k = 0u; k < s->pool_page_count; ++k)
                g_2d.pool_page_used[s->pool_page_start + k] = 1u;
        }
        total_used += s->pool_page_count;
    }

    g_2d.pool_pages_used = total_used;
}

static uint32_t ensure_resident(uint32_t slot_idx, int need_upload_if_dirty)
{
    struct g72_surface_slot *s = &g_2d.surfaces[slot_idx];
    uint32_t need_pages = surf_gpu_pages(s->height, s->pitch);

    if (!s->resident) {
        uint32_t start = 0u;
        int compacted = 0;
        while (!pool_find_run(need_pages, &start)) {
            uint32_t free_pages = G72_POOL_PAGES - g_2d.pool_pages_used;
            /* Only compact eagerly when free pages have genuine fragmentation
             * headroom (>= 1.5x need + 2 MiB slack); otherwise evict cold LRU
             * surfaces first so J516c G15C doesn't thrash synchronous copies. */
            if (!compacted && free_pages >= need_pages + (need_pages >> 1) + 128u) {
                compact_pool();
                compacted = 1;
                continue;
            }
            {
                uint32_t err = evict_one_lru();
                if (err != G7_2D_OK) {
                    if (!compacted && free_pages >= need_pages) {
                        compact_pool();
                        compacted = 1;
                        continue;
                    }
                    return err;
                }
                compacted = 0;
            }
        }
        pool_mark_pages(start, need_pages, 1u);
        s->pool_page_start = start;
        s->pool_page_count = need_pages;
        s->resident = 1u;
        s->cpu_dirty = 1u;
        s->gpu_dirty = 0u;
        s->zc_dirty_min_y = 0u;
        s->zc_dirty_max_y = s->height;
        notify_vram_resident(slot_idx);
    }

    s->last_use_seq = ++g_2d.lru_clock;
    if (need_upload_if_dirty && s->cpu_dirty)
        return upload_surface(slot_idx);
    return G7_2D_OK;
}

/* ---- Atomic Batch & Op Validation (Zero side effects on error) ---------- */

static uint32_t validate_surf_desc(const G7_2D_SURF_DESC *sd,
                                   uint32_t total_bytes)
{
    uint64_t bytes;

    if (sd->surf_id == 0u || sd->surf_id == UINT32_C(0xffffffff))
        return G7_2D_ERR_SURFACE;
    if (sd->width == 0u || sd->width > G7_2D_MAX_DIM ||
        sd->height == 0u || sd->height > G7_2D_MAX_DIM)
        return G7_2D_ERR_SURFACE;
    if (sd->pitch < sd->width * 4u || (sd->pitch & 3u) != 0u ||
        sd->pitch > G7_2D_MAX_PITCH)
        return G7_2D_ERR_SURFACE;
    bytes = surf_byte_size(sd->height, sd->pitch);
    if (bytes == 0u || bytes > G72_MAX_SURF_BYTES)
        return G7_2D_ERR_SURFACE;
    if (sd->format != G7_2D_FMT_X8R8G8B8 && sd->format != G7_2D_FMT_A8R8G8B8)
        return G7_2D_ERR_SURFACE;
    if ((sd->flags & ~G7_2D_SURF_FLAGS_VALID) != 0u ||
        sd->reserved[0] != 0u || sd->reserved[1] != 0u)
        return G7_2D_ERR_SURFACE;
    if (sd->seg == G7_2D_SEG_VRAM) {
        if ((sd->pfn_offset & 3u) != 0u || sd->byte_offset != 0u)
            return G7_2D_ERR_SURFACE;
    } else if (sd->seg == G7_2D_SEG_APERTURE) {
        uint64_t span_bytes;
        uint32_t need_pfns;
        if (sd->byte_offset >= G7_2D_GUEST_PAGE_SIZE || (sd->byte_offset & 3u) != 0u)
            return G7_2D_ERR_SURFACE;
        span_bytes = (uint64_t)sd->byte_offset + bytes;
        need_pfns = (uint32_t)((span_bytes + G7_2D_GUEST_PAGE_SIZE - 1u) /
                               G7_2D_GUEST_PAGE_SIZE);
        if (sd->pfn_count < need_pfns || sd->pfn_count > G7_2D_MAX_SURF_PFNS)
            return G7_2D_ERR_SURFACE;
        if ((sd->pfn_offset & 3u) != 0u || sd->pfn_offset > total_bytes ||
            (uint64_t)sd->pfn_count * 4u > (uint64_t)(total_bytes - sd->pfn_offset))
            return G7_2D_ERR_SURFACE;
    } else {
        return G7_2D_ERR_SURFACE;
    }
    return G7_2D_OK;
}

static const struct g72_surf_meta_check *find_dry_surf(uint32_t count, uint32_t surf_id)
{
    uint32_t i;
    if (surf_id == 0u)
        return NULL;
    for (i = count; i > 0u; --i) {
        if (g_2d.dry_surfs[i - 1u].surf_id == surf_id)
            return &g_2d.dry_surfs[i - 1u];
    }
    return NULL;
}

static int rect_valid_nonempty(const G7_2D_RECT *r)
{
    return r->left < r->right && r->top < r->bottom;
}

static int rect_inside_dims(const G7_2D_RECT *r, uint32_t w, uint32_t h)
{
    return r->left >= 0 && r->top >= 0 &&
           r->right > r->left && r->bottom > r->top &&
           (uint32_t)r->right <= w && (uint32_t)r->bottom <= h;
}

static uint32_t validate_batch_atomic(const uint8_t *page, uint32_t desc_bytes,
                                      const G7_2D_BATCH **hdr_out)
{
    G7_2D_BATCH hdr;
    uint32_t dry_cnt = 0u;
    uint32_t i;

    if (page == NULL || desc_bytes < sizeof(G7_2D_BATCH) ||
        desc_bytes > G7_2D_DESC_PAGE_BYTES)
        return G7_2D_ERR_ARGUMENT;

    memcpy(&hdr, page, sizeof(hdr));
    if (hdr.magic != G7_2D_ID || hdr.abi_version != G7_2D_ABI_VERSION ||
        (hdr.flags & ~G7_2D_BATCH_FLAGS_VALID) != 0u ||
        hdr.reserved[0] != 0u || hdr.reserved[1] != 0u ||
        hdr.reserved[2] != 0u || hdr.reserved[3] != 0u)
        return G7_2D_ERR_BATCH;
    if (hdr.total_bytes < sizeof(G7_2D_BATCH) ||
        hdr.total_bytes > desc_bytes ||
        hdr.total_bytes > G7_2D_DESC_PAGE_BYTES)
        return G7_2D_ERR_BATCH;
    if (hdr.surf_count > G7_2D_MAX_SURFACES || hdr.op_count > G7_2D_MAX_BATCH_OPS)
        return G7_2D_ERR_BATCH;

    if (hdr.surf_count > 0u) {
        uint64_t surf_bytes = (uint64_t)hdr.surf_count * sizeof(G7_2D_SURF_DESC);
        if ((hdr.surf_offset & 7u) != 0u || hdr.surf_offset < sizeof(G7_2D_BATCH) ||
            hdr.surf_offset > hdr.total_bytes ||
            surf_bytes > (uint64_t)(hdr.total_bytes - hdr.surf_offset))
            return G7_2D_ERR_BATCH;
    }
    if (hdr.op_count > 0u) {
        if ((hdr.op_offset & 15u) != 0u || (hdr.op_bytes & 15u) != 0u ||
            hdr.op_offset < sizeof(G7_2D_BATCH) || hdr.op_offset > hdr.total_bytes ||
            hdr.op_bytes == 0u || hdr.op_bytes > hdr.total_bytes - hdr.op_offset)
            return G7_2D_ERR_BATCH;
    } else if (hdr.op_bytes != 0u) {
        return G7_2D_ERR_BATCH;
    }
    if (hdr.pfn_table_count > 0u) {
        uint64_t pfn_bytes = (uint64_t)hdr.pfn_table_count * 4u;
        if ((hdr.pfn_table_offset & 3u) != 0u ||
            hdr.pfn_table_offset < sizeof(G7_2D_BATCH) ||
            hdr.pfn_table_offset > hdr.total_bytes ||
            pfn_bytes > (uint64_t)(hdr.total_bytes - hdr.pfn_table_offset))
            return G7_2D_ERR_BATCH;
    }

    /* Seed dry-run surface table with existing registered surfaces, then
     * overlay the batch's surface descriptors (checking unique slot count). */
    for (i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
        if (g_2d.surfaces[i].in_use) {
            g_2d.dry_surfs[dry_cnt++] = (struct g72_surf_meta_check){
                g_2d.surfaces[i].surf_id, g_2d.surfaces[i].width,
                g_2d.surfaces[i].height, g_2d.surfaces[i].pitch,
                g_2d.surfaces[i].format};
        }
    }
    {
        uint32_t new_ids = 0u;
        uint32_t existing_used = dry_cnt;
        for (i = 0u; i < hdr.surf_count; ++i) {
            G7_2D_SURF_DESC sd;
            uint32_t err;
            memcpy(&sd, page + hdr.surf_offset + i * sizeof(G7_2D_SURF_DESC), sizeof(sd));
            err = validate_surf_desc(&sd, hdr.total_bytes);
            if (err != G7_2D_OK)
                return err;
            if (find_dry_surf(dry_cnt, sd.surf_id) == NULL)
                new_ids++;
            g_2d.dry_surfs[dry_cnt++] = (struct g72_surf_meta_check){
                sd.surf_id, sd.width, sd.height, sd.pitch, sd.format};
        }
        if (existing_used + new_ids > G7_2D_MAX_SURFACES)
            return G7_2D_ERR_SURFACE;
    }

    /* Validate every packed command in the op stream before touching GPU. */
    {
        uint32_t off = 0u;
        for (i = 0u; i < hdr.op_count; ++i) {
            G7_2D_OP_HDR oh;
            const struct g72_surf_meta_check *dst_s;
            const struct g72_surf_meta_check *src_s;

            if (hdr.op_bytes - off < sizeof(G7_2D_OP_HDR))
                return G7_2D_ERR_OP;
            memcpy(&oh, page + hdr.op_offset + off, sizeof(oh));
            if (oh.size_bytes < sizeof(G7_2D_OP_HDR) ||
                (oh.size_bytes & 15u) != 0u ||
                oh.size_bytes > hdr.op_bytes - off)
                return G7_2D_ERR_OP;

            dst_s = find_dry_surf(dry_cnt, oh.dst_surf_id);
            if (dst_s == NULL)
                return G7_2D_ERR_UNKNOWN_SURF;

            if (oh.opcode == G7_2D_OP_BLT) {
                G7_2D_CMD_BLT cmd;
                uint64_t sw, sh;
                if (oh.size_bytes != sizeof(cmd) ||
                    (oh.flags & ~G7_2D_BLT_FLAGS_VALID) != 0u)
                    return G7_2D_ERR_OP;
                memcpy(&cmd, page + hdr.op_offset + off, sizeof(cmd));
                src_s = find_dry_surf(dry_cnt, oh.src_surf_id);
                if (src_s == NULL)
                    return G7_2D_ERR_UNKNOWN_SURF;
                if (!rect_inside_dims(&cmd.src_rect, src_s->width, src_s->height) ||
                    !rect_inside_dims(&cmd.dst_rect, dst_s->width, dst_s->height) ||
                    !rect_valid_nonempty(&cmd.clip_rect))
                    return G7_2D_ERR_BOUNDS;
                sw = (uint64_t)(uint32_t)(cmd.src_rect.right - cmd.src_rect.left);
                sh = (uint64_t)(uint32_t)(cmd.src_rect.bottom - cmd.src_rect.top);
                if (oh.src_surf_id == oh.dst_surf_id &&
                    sw * sh * 4u > G7_2D_SCRATCH_SIZE)
                    return G7_2D_ERR_SCRATCH_FULL;
            } else if (oh.opcode == G7_2D_OP_QUAD2D) {
                G7_2D_CMD_QUAD2D cmd;
                uint32_t k;
                if (oh.size_bytes != sizeof(cmd) ||
                    (oh.flags & ~G7_2D_QUAD_FLAGS_VALID) != 0u)
                    return G7_2D_ERR_OP;
                memcpy(&cmd, page + hdr.op_offset + off, sizeof(cmd));
                if (cmd.mode > G7_2D_QUAD_MODE_TEX_MUL ||
                    cmd.filter > G7_2D_FILTER_LINEAR ||
                    cmd.addr_u > G7_2D_ADDR_WRAP ||
                    cmd.addr_v > G7_2D_ADDR_WRAP ||
                    cmd.blend > G7_2D_BLEND_STRAIGHT ||
                    cmd.force_a < -1 || cmd.force_a > 255 ||
                    cmd.pad[0] != 0u || cmd.pad[1] != 0u || cmd.pad[2] != 0u ||
                    cmd.reserved != 0u)
                    return G7_2D_ERR_OP;
                for (k = 0u; k < 4u; ++k) {
                    if (cmd.mul_rgba[k] > 256u)
                        return G7_2D_ERR_OP;
                    if (!g7_2d_f32_bits_finite(cmd.v0_bits[k]) ||
                        !g7_2d_f32_bits_finite(cmd.v1_bits[k]) ||
                        !g7_2d_f32_bits_finite(cmd.v2_bits[k]))
                        return G7_2D_ERR_FLOAT;
                }
                if (!rect_valid_nonempty(&cmd.clip_rect))
                    return G7_2D_ERR_BOUNDS;
                if (cmd.mode != G7_2D_QUAD_MODE_SOLID) {
                    src_s = find_dry_surf(dry_cnt, oh.src_surf_id);
                    if (src_s == NULL)
                        return G7_2D_ERR_UNKNOWN_SURF;
                    if (oh.src_surf_id == oh.dst_surf_id &&
                        surf_byte_size(src_s->height, src_s->pitch) > G7_2D_SCRATCH_SIZE)
                        return G7_2D_ERR_SCRATCH_FULL;
                }
            } else if (oh.opcode == G7_2D_OP_BLUR8) {
                G7_2D_CMD_BLUR8 cmd;
                uint32_t t, c;
                if (oh.size_bytes != sizeof(cmd) ||
                    (oh.flags & ~G7_2D_BLUR_FLAGS_VALID) != 0u)
                    return G7_2D_ERR_OP;
                memcpy(&cmd, page + hdr.op_offset + off, sizeof(cmd));
                src_s = find_dry_surf(dry_cnt, oh.src_surf_id);
                if (src_s == NULL)
                    return G7_2D_ERR_UNKNOWN_SURF;
                if (cmd.blend > G7_2D_BLEND_STRAIGHT ||
                    cmd.force_a < -1 || cmd.force_a > 255 ||
                    cmd.pad[0] != 0u || cmd.pad[1] != 0u || cmd.pad[2] != 0u ||
                    cmd.reserved[0] != 0u || cmd.reserved[1] != 0u || cmd.reserved[2] != 0u)
                    return G7_2D_ERR_OP;
                if (!rect_valid_nonempty(&cmd.dst_rect) ||
                    !rect_valid_nonempty(&cmd.clip_rect))
                    return G7_2D_ERR_BOUNDS;
                if (!g7_2d_f32_bits_finite(cmd.uv_base_bits[0]) ||
                    !g7_2d_f32_bits_finite(cmd.uv_base_bits[1]) ||
                    !g7_2d_f32_bits_finite(cmd.du_dx_bits) ||
                    !g7_2d_f32_bits_finite(cmd.dv_dy_bits) ||
                    !g7_2d_f32_bits_finite(cmd.du_dy_bits) ||
                    !g7_2d_f32_bits_finite(cmd.dv_dx_bits))
                    return G7_2D_ERR_FLOAT;
                for (t = 0u; t < 8u; ++t) {
                    if (!g7_2d_f32_bits_finite(cmd.tap_du_bits[t]) ||
                        !g7_2d_f32_bits_finite(cmd.tap_dv_bits[t]))
                        return G7_2D_ERR_FLOAT;
                    for (c = 0u; c < 4u; ++c) {
                        if (!g7_2d_f32_bits_finite(cmd.tap_weight_bits[t][c]))
                            return G7_2D_ERR_FLOAT;
                    }
                }
                for (c = 0u; c < 4u; ++c) {
                    if (!g7_2d_f32_bits_finite(cmd.const_add_bits[c]))
                        return G7_2D_ERR_FLOAT;
                }
                if (oh.src_surf_id == oh.dst_surf_id &&
                    surf_byte_size(src_s->height, src_s->pitch) > G7_2D_SCRATCH_SIZE)
                    return G7_2D_ERR_SCRATCH_FULL;
            } else {
                return G7_2D_ERR_OP;
            }

            off += oh.size_bytes;
        }
        if (off != hdr.op_bytes)
            return G7_2D_ERR_OP;
    }

    if (hdr_out != NULL)
        *hdr_out = (const G7_2D_BATCH *)(const void *)page;
    return G7_2D_OK;
}

static uint32_t register_surfaces_from_batch(const uint8_t *page, const G7_2D_BATCH *hdr)
{
    uint32_t i;

    for (i = 0u; i < hdr->surf_count; ++i) {
        G7_2D_SURF_DESC sd;
        int slot;
        struct g72_surface_slot *s;
        uint32_t new_byte_off;
        int same_geom = 0;

        memcpy(&sd, page + hdr->surf_offset + i * sizeof(G7_2D_SURF_DESC), sizeof(sd));
        new_byte_off = (sd.seg == G7_2D_SEG_VRAM) ? sd.pfn_offset : sd.byte_offset;
        slot = find_surface_slot(sd.surf_id);

        if (slot < 0) {
            uint32_t k;
            for (k = 0u; k < G7_2D_MAX_SURFACES; ++k) {
                if (!g_2d.surfaces[k].in_use) {
                    slot = (int)k;
                    break;
                }
            }
            if (slot < 0)
                return g72_fail(G7_2D_ERR_SURFACE, 0);
            memset(&g_2d.surfaces[slot], 0, sizeof(g_2d.surfaces[slot]));
            g_2d.surfaces[slot].in_use = 1u;
            g_2d.surfaces[slot].surf_id = sd.surf_id;
            g_2d.surfaces[slot].cpu_dirty = 1u;
        } else {
            s = &g_2d.surfaces[slot];
            if (s->width == sd.width && s->height == sd.height &&
                s->pitch == sd.pitch && s->seg == sd.seg &&
                s->byte_offset == new_byte_off &&
                s->pfn_count == (sd.seg == G7_2D_SEG_APERTURE ? sd.pfn_count : 0u)) {
                same_geom = 1;
                if (sd.seg == G7_2D_SEG_APERTURE && sd.pfn_count > 0u) {
                    if (memcmp(g_2d_pfn_store[slot],
                               page + sd.pfn_offset,
                               (size_t)sd.pfn_count * 4u) != 0)
                        same_geom = 0;
                }
            }
            if (!same_geom && s->resident) {
                if (slot_is_protected(s))
                    return g72_fail(G7_2D_ERR_BUSY, 0);
                notify_vram_evicted((uint32_t)slot);
                pool_mark_pages(s->pool_page_start, s->pool_page_count, 0u);
                s->resident = 0u;
                s->pool_page_start = 0u;
                s->pool_page_count = 0u;
                s->gpu_dirty = 0u;
                s->cpu_dirty = 1u;
            }
        }

        s = &g_2d.surfaces[slot];
        s->width = sd.width;
        s->height = sd.height;
        s->pitch = sd.pitch;
        s->format = sd.format;
        s->seg = sd.seg;
        s->byte_offset = new_byte_off;
        if (sd.seg == G7_2D_SEG_APERTURE) {
            s->pfn_count = sd.pfn_count;
            if (sd.pfn_count > 0u) {
                memcpy(g_2d_pfn_store[slot], page + sd.pfn_offset,
                       (size_t)sd.pfn_count * 4u);
            }
        } else {
            s->pfn_count = 0u;
        }
        if ((sd.flags & G7_2D_SURF_FLAG_CPU_DIRTY) != 0u) {
            s->cpu_dirty = 1u;
            s->gpu_dirty = 0u;
        }
        if ((sd.flags & G7_2D_SURF_FLAG_SYNC_AFTER) != 0u)
            s->sync_after = 1u;
    }
    return G7_2D_OK;
}

/* ---- Multi-op HAL200 CDM Stream Builder --------------------------------- */

struct g72_cdm_builder {
    uint32_t dispatch_count;
    uint32_t cdm_len;
    uint32_t barrier_count;
    uint32_t staging_count;
    uint32_t blt_count;
    uint32_t quad_count;
    uint32_t blur_count;
    uint64_t read_mask;
    uint64_t write_mask;
    uint8_t  scratch_read;
    uint8_t  scratch_written;
    uint8_t  since_barrier;
    uint8_t  pad;
};

static uint32_t cdm_emit_barrier(struct g72_cdm_builder *b)
{
    if (b->cdm_len + G72_CDM_BARRIER_BYTES + G72_CDM_TERM_BYTES > G7_2D_CDM_SIZE)
        return G7_2D_ERR_CDM_OVERFLOW;
    st_le32(g_2d.cdm_staging + b->cdm_len, G7_2D_SHADER_CDM_BARRIER);
    b->cdm_len += G72_CDM_BARRIER_BYTES;
    b->barrier_count++;
    b->read_mask = 0u;
    b->write_mask = 0u;
    b->scratch_read = 0u;
    b->scratch_written = 0u;
    b->since_barrier = 0u;
    return G7_2D_OK;
}

static uint32_t cdm_emit_dispatch(struct g72_cdm_builder *b,
                                  uint32_t kernel_id,
                                  const void *gpu_desc, uint32_t desc_bytes,
                                  uint32_t disp_w, uint32_t disp_h,
                                  int has_src, int src_slot, int src_is_scratch,
                                  int dst_slot, int dst_is_scratch)
{
    uint64_t src_bit = (has_src && !src_is_scratch && src_slot >= 0)
                           ? (UINT64_C(1) << (uint32_t)src_slot) : 0u;
    uint64_t dst_bit = (!dst_is_scratch && dst_slot >= 0)
                           ? (UINT64_C(1) << (uint32_t)dst_slot) : 0u;
    int hazard = 0;

    if (b->dispatch_count >= G7_2D_MAX_DISPATCHES)
        return G7_2D_ERR_CDM_OVERFLOW;

    if (b->since_barrier) {
        if ((src_bit != 0u && (b->write_mask & src_bit) != 0u) ||
            (src_is_scratch && b->scratch_written))
            hazard = 1; /* RAW */
        if ((dst_bit != 0u && (b->write_mask & dst_bit) != 0u) ||
            (dst_is_scratch && b->scratch_written))
            hazard = 1; /* WAW */
        if ((dst_bit != 0u && (b->read_mask & dst_bit) != 0u) ||
            (dst_is_scratch && b->scratch_read))
            hazard = 1; /* WAR */
    }
    if (hazard) {
        uint32_t err = cdm_emit_barrier(b);
        if (err != G7_2D_OK)
            return err;
    }

    if (b->cdm_len + G72_CDM_LAUNCH_BYTES + G72_CDM_BARRIER_BYTES +
        G72_CDM_TERM_BYTES > G7_2D_CDM_SIZE)
        return G7_2D_ERR_CDM_OVERFLOW;

    {
        uint32_t slot = b->dispatch_count;
        uint64_t desc_va = G7_2D_DESC_VA + (uint64_t)slot * G7_2D_GPU_DESC_STRIDE;
        uint64_t ioto_va = G7_2D_IOTO_VA + (uint64_t)slot * G7_2D_SHADER_IOTO_SLOT_BYTES;
        uint8_t desc_local[G7_2D_GPU_DESC_STRIDE];
        uint8_t ioto_local[G7_2D_SHADER_IOTO_SLOT_BYTES];
        const struct g7_2d_kernel_meta *km = &g7_2d_compiled_shaders.kernels[kernel_id];
        uint32_t gx = ((disp_w + (G7_2D_LOCAL_SIZE_X - 1u)) / G7_2D_LOCAL_SIZE_X) * G7_2D_LOCAL_SIZE_X;
        uint32_t gy = ((disp_h + (G7_2D_LOCAL_SIZE_Y - 1u)) / G7_2D_LOCAL_SIZE_Y) * G7_2D_LOCAL_SIZE_Y;
        uint32_t w0, w1, w2, w3;
        uint8_t *out = g_2d.cdm_staging + b->cdm_len;

        /* Stage GPU descriptor with self_va = desc_va at +0x00. */
        memset(desc_local, 0, sizeof(desc_local));
        memcpy(desc_local, gpu_desc, desc_bytes);
        st_le64(desc_local, desc_va);
        copy_bytes_to_dma(g_2d.desc_mem.cpu + (size_t)slot * G7_2D_GPU_DESC_STRIDE,
                          desc_local, G7_2D_GPU_DESC_STRIDE);

        /* Stage patched IOTO program pointing to desc_va. */
        build_patched_ioto(kernel_id, desc_va, ioto_local);
        copy_bytes_to_dma(g_2d.ioto_mem.cpu + (size_t)slot * G7_2D_SHADER_IOTO_SLOT_BYTES,
                          ioto_local, G7_2D_SHADER_IOTO_SLOT_BYTES);

        /* Encode 40-byte HAL200 CDM direct launch record. */
        w0 = km->launch_template_word0;
        if (gy < 2u)
            w0 &= UINT32_C(0xfff1ffff);
        w1 = (uint32_t)(((ioto_va >> 38) & UINT64_C(0x3ff)) << 22) | km->launch_template_word1;
        w2 = (uint32_t)(ioto_va >> 6);
        w3 = UINT32_C(0x40000000) | (uint32_t)((ioto_va >> 40) & UINT64_C(0xff));

        st_le32(out + 0x00u, w0);
        st_le32(out + 0x04u, w1);
        st_le32(out + 0x08u, w2);
        st_le32(out + 0x0cu, w3);
        st_le32(out + 0x10u, gx);
        st_le32(out + 0x14u, gy);
        st_le32(out + 0x18u, 1u);
        st_le32(out + 0x1cu, G7_2D_LOCAL_SIZE_X);
        st_le32(out + 0x20u, G7_2D_LOCAL_SIZE_Y);
        st_le32(out + 0x24u, G7_2D_LOCAL_SIZE_Z);

        b->cdm_len += G72_CDM_LAUNCH_BYTES;
        b->dispatch_count++;
        b->read_mask |= src_bit;
        b->write_mask |= dst_bit;
        if (src_is_scratch) b->scratch_read = 1u;
        if (dst_is_scratch) b->scratch_written = 1u;
        b->since_barrier = 1u;
    }
    return G7_2D_OK;
}

static uint32_t emit_staging_copy_rect(struct g72_cdm_builder *b,
                                       int src_slot,
                                       int32_t sx0, int32_t sy0,
                                       uint32_t sw, uint32_t sh)
{
    const struct g72_surface_slot *s = &g_2d.surfaces[src_slot];
    G7_2D_GPU_BLT_DESC gd;

    memset(&gd, 0, sizeof(gd));
    gd.src_va = surf_gpu_va(s);
    gd.dst_va = G7_2D_SCRATCH_VA;
    gd.src_w = s->width;
    gd.src_h = s->height;
    gd.src_pitch_px = s->pitch >> 2;
    gd.dst_w = sw;
    gd.dst_h = sh;
    gd.dst_pitch_px = sw;
    gd.clip_x0 = 0;
    gd.clip_y0 = 0;
    gd.disp_w = sw;
    gd.disp_h = sh;
    gd.src_x0 = sx0;
    gd.src_y0 = sy0;
    gd.dst_x0 = 0;
    gd.dst_y0 = 0;
    gd.sw = sw;
    gd.sh = sh;
    gd.dw = sw;
    gd.dh = sh;
    gd.flags = 0u;

    b->staging_count++;
    return cdm_emit_dispatch(b, G7_2D_KERNEL_BLT, &gd, (uint32_t)sizeof(gd),
                             sw, sh, 1, src_slot, 0, -1, 1);
}

static int32_t i32_max(int32_t a, int32_t b) { return a > b ? a : b; }
static int32_t i32_min(int32_t a, int32_t b) { return a < b ? a : b; }

static void batch_record_dirty_rows(int dst_slot, int32_t cy0, int32_t cy1)
{
    uint32_t y0, y1;

    if (dst_slot < 0 || (uint32_t)dst_slot >= G7_2D_MAX_SURFACES || cy0 >= cy1)
        return;
    y0 = (cy0 > 0) ? (uint32_t)cy0 : 0u;
    y1 = (uint32_t)cy1;
    if (y1 > g_2d.surfaces[dst_slot].height)
        y1 = g_2d.surfaces[dst_slot].height;
    if (y0 >= y1)
        return;
    if (y0 < g_2d.batch_dirty_min_y[dst_slot])
        g_2d.batch_dirty_min_y[dst_slot] = y0;
    if (y1 > g_2d.batch_dirty_max_y[dst_slot])
        g_2d.batch_dirty_max_y[dst_slot] = y1;
}

static uint32_t encode_batch_ops(const uint8_t *page, const G7_2D_BATCH *hdr,
                                 struct g72_cdm_builder *b)
{
    uint32_t off = 0u;
    uint32_t i;

    for (i = 0u; i < hdr->op_count; ++i) {
        G7_2D_OP_HDR oh;
        int dst_slot;
        int src_slot = -1;
        uint32_t err;

        memcpy(&oh, page + hdr->op_offset + off, sizeof(oh));
        dst_slot = find_surface_slot(oh.dst_surf_id);
        if (dst_slot < 0)
            return G7_2D_ERR_UNKNOWN_SURF;

        if (oh.opcode == G7_2D_OP_BLT) {
            b->blt_count++;
            G7_2D_CMD_BLT cmd;
            const struct g72_surface_slot *src_s;
            const struct g72_surface_slot *dst_s;
            int32_t cx0, cy0, cx1, cy1;
            uint32_t sw, sh, dw, dh;
            G7_2D_GPU_BLT_DESC gd;
            int use_scratch = 0;

            memcpy(&cmd, page + hdr->op_offset + off, sizeof(cmd));
            src_slot = find_surface_slot(oh.src_surf_id);
            if (src_slot < 0)
                return G7_2D_ERR_UNKNOWN_SURF;
            src_s = &g_2d.surfaces[src_slot];
            dst_s = &g_2d.surfaces[dst_slot];

            cx0 = i32_max(cmd.dst_rect.left, i32_max(cmd.clip_rect.left, 0));
            cy0 = i32_max(cmd.dst_rect.top, i32_max(cmd.clip_rect.top, 0));
            cx1 = i32_min(cmd.dst_rect.right, i32_min(cmd.clip_rect.right, (int32_t)dst_s->width));
            cy1 = i32_min(cmd.dst_rect.bottom, i32_min(cmd.clip_rect.bottom, (int32_t)dst_s->height));
            if (cx0 < cx1 && cy0 < cy1) {
                sw = (uint32_t)(cmd.src_rect.right - cmd.src_rect.left);
                sh = (uint32_t)(cmd.src_rect.bottom - cmd.src_rect.top);
                dw = (uint32_t)(cmd.dst_rect.right - cmd.dst_rect.left);
                dh = (uint32_t)(cmd.dst_rect.bottom - cmd.dst_rect.top);

                memset(&gd, 0, sizeof(gd));
                if (src_slot == dst_slot) {
                    err = emit_staging_copy_rect(b, src_slot,
                                                 cmd.src_rect.left, cmd.src_rect.top,
                                                 sw, sh);
                    if (err != G7_2D_OK)
                        return err;
                    use_scratch = 1;
                    gd.src_va = G7_2D_SCRATCH_VA;
                    gd.src_w = sw;
                    gd.src_h = sh;
                    gd.src_pitch_px = sw;
                    gd.src_x0 = 0;
                    gd.src_y0 = 0;
                } else {
                    gd.src_va = surf_gpu_va(src_s);
                    gd.src_w = src_s->width;
                    gd.src_h = src_s->height;
                    gd.src_pitch_px = src_s->pitch >> 2;
                    gd.src_x0 = cmd.src_rect.left;
                    gd.src_y0 = cmd.src_rect.top;
                }
                gd.dst_va = surf_gpu_va(dst_s);
                gd.dst_w = dst_s->width;
                gd.dst_h = dst_s->height;
                gd.dst_pitch_px = dst_s->pitch >> 2;
                gd.clip_x0 = cx0;
                gd.clip_y0 = cy0;
                gd.disp_w = (uint32_t)(cx1 - cx0);
                gd.disp_h = (uint32_t)(cy1 - cy0);
                gd.dst_x0 = cmd.dst_rect.left;
                gd.dst_y0 = cmd.dst_rect.top;
                gd.sw = sw;
                gd.sh = sh;
                gd.dw = dw;
                gd.dh = dh;
                gd.flags = cmd.hdr.flags;

                err = cdm_emit_dispatch(b, G7_2D_KERNEL_BLT, &gd, (uint32_t)sizeof(gd),
                                        gd.disp_w, gd.disp_h,
                                        1, use_scratch ? -1 : src_slot, use_scratch,
                                        dst_slot, 0);
                if (err != G7_2D_OK)
                    return err;
                batch_record_dirty_rows(dst_slot, cy0, cy1);
                g_2d.surfaces[dst_slot].gpu_dirty = 1u;
            }
        } else if (oh.opcode == G7_2D_OP_QUAD2D) {
            b->quad_count++;
            G7_2D_CMD_QUAD2D cmd;
            const struct g72_surface_slot *dst_s = &g_2d.surfaces[dst_slot];
            const struct g72_surface_slot *src_s = NULL;
            int32_t bx0, by0, bx1, by1, cx0, cy0, cx1, cy1;
            int has_src = 0;
            int use_scratch = 0;
            uint32_t k;

            memcpy(&cmd, page + hdr->op_offset + off, sizeof(cmd));
            if (cmd.mode != G7_2D_QUAD_MODE_SOLID) {
                src_slot = find_surface_slot(oh.src_surf_id);
                if (src_slot < 0)
                    return G7_2D_ERR_UNKNOWN_SURF;
                src_s = &g_2d.surfaces[src_slot];
                has_src = 1;
            }

            /* Pure-integer conservative bounding box of the quad/triangle. */
            if ((cmd.hdr.flags & G7_2D_QUAD_IS_RECT) != 0u) {
                if (f32_bits_sort_key(cmd.v1_bits[0]) <= f32_bits_sort_key(cmd.v0_bits[0]) ||
                    f32_bits_sort_key(cmd.v2_bits[1]) <= f32_bits_sort_key(cmd.v0_bits[1])) {
                    off += oh.size_bytes;
                    continue;
                }
                bx0 = f32_bits_floor_clamped(cmd.v0_bits[0]);
                by0 = f32_bits_floor_clamped(cmd.v0_bits[1]);
                bx1 = f32_bits_ceil_clamped(cmd.v1_bits[0]) + 1;
                by1 = f32_bits_ceil_clamped(cmd.v2_bits[1]) + 1;
            } else {
                int32_t fx0 = f32_bits_floor_clamped(cmd.v0_bits[0]);
                int32_t fx1 = f32_bits_floor_clamped(cmd.v1_bits[0]);
                int32_t fx2 = f32_bits_floor_clamped(cmd.v2_bits[0]);
                int32_t fy0 = f32_bits_floor_clamped(cmd.v0_bits[1]);
                int32_t fy1 = f32_bits_floor_clamped(cmd.v1_bits[1]);
                int32_t fy2 = f32_bits_floor_clamped(cmd.v2_bits[1]);
                int32_t cx_0 = f32_bits_ceil_clamped(cmd.v0_bits[0]);
                int32_t cx_1 = f32_bits_ceil_clamped(cmd.v1_bits[0]);
                int32_t cx_2 = f32_bits_ceil_clamped(cmd.v2_bits[0]);
                int32_t cy_0 = f32_bits_ceil_clamped(cmd.v0_bits[1]);
                int32_t cy_1 = f32_bits_ceil_clamped(cmd.v1_bits[1]);
                int32_t cy_2 = f32_bits_ceil_clamped(cmd.v2_bits[1]);
                bx0 = i32_min(fx0, i32_min(fx1, fx2));
                by0 = i32_min(fy0, i32_min(fy1, fy2));
                bx1 = i32_max(cx_0, i32_max(cx_1, cx_2)) + 1;
                by1 = i32_max(cy_0, i32_max(cy_1, cy_2)) + 1;
            }

            cx0 = i32_max(bx0, i32_max(cmd.clip_rect.left, 0));
            cy0 = i32_max(by0, i32_max(cmd.clip_rect.top, 0));
            cx1 = i32_min(bx1, i32_min(cmd.clip_rect.right, (int32_t)dst_s->width));
            cy1 = i32_min(by1, i32_min(cmd.clip_rect.bottom, (int32_t)dst_s->height));

            if (cx0 < cx1 && cy0 < cy1) {
                G7_2D_GPU_QUAD_DESC gd;
                memset(&gd, 0, sizeof(gd));

                if (has_src && src_slot == dst_slot) {
                    err = emit_staging_copy_rect(b, src_slot, 0, 0, src_s->width, src_s->height);
                    if (err != G7_2D_OK)
                        return err;
                    use_scratch = 1;
                    gd.src_va = G7_2D_SCRATCH_VA;
                    gd.src_w = src_s->width;
                    gd.src_h = src_s->height;
                    gd.src_pitch_px = src_s->width;
                } else if (has_src) {
                    gd.src_va = surf_gpu_va(src_s);
                    gd.src_w = src_s->width;
                    gd.src_h = src_s->height;
                    gd.src_pitch_px = src_s->pitch >> 2;
                } else {
                    /* Keep src_va pointing to a valid mapped GPU VA even in SOLID mode. */
                    gd.src_va = surf_gpu_va(dst_s);
                    gd.src_w = dst_s->width;
                    gd.src_h = dst_s->height;
                    gd.src_pitch_px = dst_s->pitch >> 2;
                }
                gd.dst_va = surf_gpu_va(dst_s);
                gd.dst_w = dst_s->width;
                gd.dst_h = dst_s->height;
                gd.dst_pitch_px = dst_s->pitch >> 2;
                gd.clip_x0 = cx0;
                gd.clip_y0 = cy0;
                gd.disp_w = (uint32_t)(cx1 - cx0);
                gd.disp_h = (uint32_t)(cy1 - cy0);
                for (k = 0u; k < 4u; ++k) {
                    gd.v0_bits[k] = cmd.v0_bits[k];
                    gd.v1_bits[k] = cmd.v1_bits[k];
                    gd.v2_bits[k] = cmd.v2_bits[k];
                }
                gd.const_argb = cmd.const_argb;
                gd.border_argb = cmd.border_argb;
                gd.flags = cmd.hdr.flags;
                gd.mode_pack = g7_2d_quad_pack_mode(cmd.mode, cmd.filter, cmd.addr_u, cmd.addr_v);
                gd.mr = cmd.mul_rgba[0];
                gd.mg = cmd.mul_rgba[1];
                gd.mb = cmd.mul_rgba[2];
                gd.ma = cmd.mul_rgba[3];
                gd.force_a = cmd.force_a;
                gd.blend = cmd.blend;

                err = cdm_emit_dispatch(b, G7_2D_KERNEL_QUAD, &gd, (uint32_t)sizeof(gd),
                                        gd.disp_w, gd.disp_h,
                                        has_src, use_scratch ? -1 : src_slot, use_scratch,
                                        dst_slot, 0);
                if (err != G7_2D_OK)
                    return err;
                batch_record_dirty_rows(dst_slot, cy0, cy1);
                g_2d.surfaces[dst_slot].gpu_dirty = 1u;
            }
        } else if (oh.opcode == G7_2D_OP_BLUR8) {
            b->blur_count++;
            G7_2D_CMD_BLUR8 cmd;
            const struct g72_surface_slot *src_s;
            const struct g72_surface_slot *dst_s = &g_2d.surfaces[dst_slot];
            int32_t cx0, cy0, cx1, cy1;
            int use_scratch = 0;

            memcpy(&cmd, page + hdr->op_offset + off, sizeof(cmd));
            src_slot = find_surface_slot(oh.src_surf_id);
            if (src_slot < 0)
                return G7_2D_ERR_UNKNOWN_SURF;
            src_s = &g_2d.surfaces[src_slot];

            cx0 = i32_max(cmd.dst_rect.left, i32_max(cmd.clip_rect.left, 0));
            cy0 = i32_max(cmd.dst_rect.top, i32_max(cmd.clip_rect.top, 0));
            cx1 = i32_min(cmd.dst_rect.right, i32_min(cmd.clip_rect.right, (int32_t)dst_s->width));
            cy1 = i32_min(cmd.dst_rect.bottom, i32_min(cmd.clip_rect.bottom, (int32_t)dst_s->height));
            if (cx0 < cx1 && cy0 < cy1) {
                G7_2D_GPU_BLUR8_DESC gd;
                memset(&gd, 0, sizeof(gd));

                if (src_slot == dst_slot) {
                    err = emit_staging_copy_rect(b, src_slot, 0, 0, src_s->width, src_s->height);
                    if (err != G7_2D_OK)
                        return err;
                    use_scratch = 1;
                    gd.src_va = G7_2D_SCRATCH_VA;
                    gd.src_w = src_s->width;
                    gd.src_h = src_s->height;
                    gd.src_pitch_px = src_s->width;
                } else {
                    gd.src_va = surf_gpu_va(src_s);
                    gd.src_w = src_s->width;
                    gd.src_h = src_s->height;
                    gd.src_pitch_px = src_s->pitch >> 2;
                }
                gd.dst_va = surf_gpu_va(dst_s);
                gd.dst_w = dst_s->width;
                gd.dst_h = dst_s->height;
                gd.dst_pitch_px = dst_s->pitch >> 2;
                gd.clip_x0 = cx0;
                gd.clip_y0 = cy0;
                gd.disp_w = (uint32_t)(cx1 - cx0);
                gd.disp_h = (uint32_t)(cy1 - cy0);
                gd.dst_x0 = cmd.dst_rect.left;
                gd.dst_y0 = cmd.dst_rect.top;
                gd.flags = cmd.hdr.flags;
                gd.border_argb = cmd.border_argb;
                gd.force_a = cmd.force_a;
                gd.blend = cmd.blend;
                gd.uv_base_bits[0] = cmd.uv_base_bits[0];
                gd.uv_base_bits[1] = cmd.uv_base_bits[1];
                gd.du_dx_bits = cmd.du_dx_bits;
                gd.dv_dy_bits = cmd.dv_dy_bits;
                gd.du_dy_bits = cmd.du_dy_bits;
                gd.dv_dx_bits = cmd.dv_dx_bits;
                memcpy(gd.tap_du_bits, cmd.tap_du_bits, sizeof(gd.tap_du_bits));
                memcpy(gd.tap_dv_bits, cmd.tap_dv_bits, sizeof(gd.tap_dv_bits));
                memcpy(gd.tap_weight_bits, cmd.tap_weight_bits, sizeof(gd.tap_weight_bits));
                memcpy(gd.const_add_bits, cmd.const_add_bits, sizeof(gd.const_add_bits));

                err = cdm_emit_dispatch(b, G7_2D_KERNEL_BLUR8, &gd, (uint32_t)sizeof(gd),
                                        gd.disp_w, gd.disp_h,
                                        1, use_scratch ? -1 : src_slot, use_scratch,
                                        dst_slot, 0);
                if (err != G7_2D_OK)
                    return err;
                batch_record_dirty_rows(dst_slot, cy0, cy1);
                g_2d.surfaces[dst_slot].gpu_dirty = 1u;
            }
        }

        off += oh.size_bytes;
    }

    if (b->dispatch_count > 0u) {
        uint32_t err = cdm_emit_barrier(b);
        if (err != G7_2D_OK)
            return err;
        st_le32(g_2d.cdm_staging + b->cdm_len, G7_2D_SHADER_CDM_TERMINATE);
        b->cdm_len += G72_CDM_TERM_BYTES;
    }
    return G7_2D_OK;
}

static void unpin_all_surfaces(void)
{
    uint32_t i;
    for (i = 0u; i < G7_2D_MAX_SURFACES; ++i)
        g_2d.surfaces[i].pinned = 0u;
}

uint32_t g7_2d_submit_batch(const void *desc_page, uint32_t desc_bytes)
{
    const uint8_t *page = (const uint8_t *)desc_page;
    const G7_2D_BATCH *hdr = NULL;
    struct agxw_g17_boot *boot;
    struct agxw_g17_job *job;
    struct g72_cdm_builder builder;
    uint64_t touched_dst_mask = 0u;
    uint32_t err;
    uint32_t i;

    if (g_2d.faulted || (g_2d.vm.shared != NULL && g_2d.vm.shared->faulted)) {
        g_2d.faulted = 1u;
        return g72_fail(G7_2D_ERR_GPU_FAULT, 0);
    }
    if (!g_2d.initialized || g_2d.closed ||
        (g_2d.vm.shared != NULL && g_2d.vm.shared->closed))
        return g72_fail(G7_2D_ERR_STATE, 0);

    boot = g_2d.vm.boot;
    job = g_2d.vm.job;
    if (!boot_live(boot) || !job->published || job->faulted) {
        return terminal_fault("g72_submit_state", G7_2D_ERR_GPU_FAULT,
                              AGXW_G17_JOB_ERR_STATE, AGXW_G17_JOB_ERR_STATE,
                              0u, 0, 0u);
    }

    g_2d.last_vram_dst_count = 0u;
    g_2d.last_vram_dst_fence = 0u;

    /* 1. Atomic pre-validation of entire batch before any side effect. */
    err = validate_batch_atomic(page, desc_bytes, &hdr);
    if (err != G7_2D_OK)
        return g72_fail(err, 0);

    /* 2. Apply surface registrations and pin all surfaces referenced by ops. */
    err = register_surfaces_from_batch(page, hdr);
    if (err != G7_2D_OK)
        return err;

    if (hdr->op_count == 0u) {
        g_2d.last_seq = hdr->seq;
        g_2d.last_err = G7_2D_OK;
        return G7_2D_OK;
    }

    /* Mark all surfaces touched by this batch as pinned before allocating/evicting. */
    {
        uint32_t off = 0u;
        for (i = 0u; i < hdr->op_count; ++i) {
            G7_2D_OP_HDR oh;
            int ds, ss;
            memcpy(&oh, page + hdr->op_offset + off, sizeof(oh));
            ds = find_surface_slot(oh.dst_surf_id);
            if (ds >= 0) {
                g_2d.surfaces[ds].pinned = 1u;
                touched_dst_mask |= (UINT64_C(1) << (uint32_t)ds);
            }
            if (oh.src_surf_id != 0u) {
                int needs_src = 1;
                if (oh.opcode == G7_2D_OP_QUAD2D) {
                    G7_2D_CMD_QUAD2D qtmp;
                    memcpy(&qtmp, page + hdr->op_offset + off, sizeof(qtmp));
                    if (qtmp.mode == G7_2D_QUAD_MODE_SOLID)
                        needs_src = 0;
                }
                if (needs_src) {
                    ss = find_surface_slot(oh.src_surf_id);
                    if (ss >= 0)
                        g_2d.surfaces[ss].pinned = 1u;
                }
            }
            off += oh.size_bytes;
        }
    }

    /* Ensure all pinned surfaces are resident in the 64 MiB pool and upload
     * any cpu_dirty backing (evicting unpinned LRU surfaces if needed). */
    for (i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
        if (g_2d.surfaces[i].in_use && g_2d.surfaces[i].pinned) {
            err = ensure_resident(i, 1);
            if (err != G7_2D_OK) {
                unpin_all_surfaces();
                return err;
            }
        }
    }

    /* 3. Build multi-op GPU descriptors, patched IOTO programs, and HAL200 CDM. */
    memset(&builder, 0, sizeof(builder));
    for (i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
        g_2d.batch_dirty_min_y[i] = UINT32_MAX;
        g_2d.batch_dirty_max_y[i] = 0u;
    }
    err = encode_batch_ops(page, hdr, &builder);
    if (err != G7_2D_OK) {
        unpin_all_surfaces();
        return g72_fail(err, 0);
    }

    if (builder.dispatch_count == 0u) {
        /* All ops clipped to empty rects; still honor any pending SYNC_AFTER. */
        int sync_all_dst = (hdr->flags & G7_2D_BATCH_FLAG_SYNC_DST_AFTER) != 0u;
        for (i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
            struct g72_surface_slot *s = &g_2d.surfaces[i];
            if (!s->in_use)
                continue;
            if (s->gpu_dirty &&
                (s->sync_after || (sync_all_dst && ((touched_dst_mask >> i) & 1u) != 0u))) {
                err = readback_surface(i);
                s->sync_after = 0u;
                if (err != G7_2D_OK) {
                    unpin_all_surfaces();
                    return err;
                }
            }
            s->sync_after = 0u;
        }
        unpin_all_surfaces();
        g_2d.batches++;
        g_2d.blt_ops += builder.blt_count;
        g_2d.quad_ops += builder.quad_count;
        g_2d.blur_ops += builder.blur_count;
        g_2d.ops += builder.blt_count + builder.quad_count + builder.blur_count;
        g_2d.last_seq = hdr->seq;
        g_2d.last_cdm_bytes = 0u;
        g_2d.last_err = G7_2D_OK;
        return G7_2D_OK;
    }

    /* 4. Acquire VM_present exclusively on q_cp (handoff from VM_render if needed). */
    if (g_2d.vm.shared != NULL) {
        int role_switched = (g_2d.vm.shared->active_role != G7_AGX_SHARED_ROLE_PRESENT);
        int ast = g7_agx_shared_job_acquire(g_2d.vm.shared, G7_AGX_SHARED_ROLE_PRESENT);
        if (ast == G7_AGX_SHARED_ERR_BUSY) {
            unpin_all_surfaces();
            return g72_fail(G7_2D_ERR_BUSY, ast);
        }
        if (ast != G7_AGX_SHARED_OK) {
            unpin_all_surfaces();
            if (g_2d.vm.shared->faulted) {
                g_2d.faulted = 1u;
                return g72_fail(G7_2D_ERR_GPU_FAULT, g_2d.vm.shared->last_upstream_status);
            }
            return g72_fail(G7_2D_ERR_STATE, g_2d.vm.shared->last_upstream_status);
        }
        if (role_switched)
            g_2d.steady_vm_verified = 0u;
    } else {
        uint64_t ttbat_cur[2] = {0u, 0u};
        if (job->inflight_generation != 0u || job->inflight_count != 0u ||
            !agxw_g15_job_retirement_proven(job)) {
            unpin_all_surfaces();
            return terminal_fault("g72_not_retired", G7_2D_ERR_BUSY,
                                  AGXW_G17_JOB_ERR_BUSY, AGXW_G17_JOB_ERR_BUSY,
                                  job->inflight_generation, 0, 0u);
        }
        if (agxw_g17_boot_read_context(boot, g_2d.vm.context, ttbat_cur) != 0 ||
            ttbat_cur[0] != g_2d.vm.ttb0 || ttbat_cur[1] != g_2d.vm.ttb1) {
            unpin_all_surfaces();
            return terminal_fault("g72_ttbat_drift", G7_2D_ERR_GPU_FAULT,
                                  AGXW_G17_JOB_ERR_STATE, AGXW_G17_JOB_ERR_STATE,
                                  ttbat_cur[0], 0, 0u);
        }
    }

    if (job->compute_generation >= G72_MAX_GENERATION ||
        job->compute_retired >= G72_MAX_GENERATION) {
        unpin_all_surfaces();
        return terminal_fault("g72_gen_cap", G7_2D_ERR_STATE,
                              AGXW_G17_JOB_ERR_BUSY, AGXW_G17_JOB_ERR_STATE,
                              job->compute_generation, 0, 0u);
    }

    /* 5. Publish CDM stream to GPU DMA, clean PoC, validate against VM, kick q_cp. */
    copy_bytes_to_dma(g_2d.cdm_mem.cpu, g_2d.cdm_staging, builder.cdm_len);

    memset(g_2d.cmd_scratch, 0, sizeof(g_2d.cmd_scratch));
    st_le64(g_2d.cmd_scratch + 0x08u, G7_2D_CDM_VA);
    st_le64(g_2d.cmd_scratch + 0x10u, G7_2D_CDM_VA + builder.cdm_len);

    agxw_boot_clean_poc(boot, g_2d.desc_mem.cpu,
                        (size_t)builder.dispatch_count * G7_2D_GPU_DESC_STRIDE);
    agxw_boot_clean_poc(boot, g_2d.ioto_mem.cpu,
                        (size_t)builder.dispatch_count * G7_2D_SHADER_IOTO_SLOT_BYTES);
    agxw_boot_clean_poc(boot, g_2d.cdm_mem.cpu, builder.cdm_len);
    agxw_boot_barrier(boot);

    /* Verify compute VM + CDM physical readback on first batch after open or
     * shared-job VM switch; skip redundant per-batch re-walks on steady-state UAT. */
    if (!g_2d.steady_vm_verified) {
        {
            int st = agxw_g15_job_check_compute_vm(job, g_2d.vm.user_vm,
                                                   g_2d.cmd_scratch, G72_COMPUTE_CMD_BYTES);
            if (st != 0) {
                unpin_all_surfaces();
                return terminal_fault("g72_check_vm", G7_2D_ERR_GPU_SUBMIT, st,
                                      AGXW_G17_JOB_ERR_TRANSLATE,
                                      job->refusal.detail.range_address, 0, 0u);
            }
        }

        /* Verify CDM stream head (first launch) and tail (barrier+terminate) in physical RAM. */
        {
            uint8_t rb[48];
            uint32_t head_n = builder.cdm_len < 44u ? builder.cdm_len : 44u;
            uint64_t tail_va = G7_2D_CDM_VA + (uint64_t)(builder.cdm_len - 8u);
            uint64_t tail_pa = 0u, tail_pte = 0u;
            int32_t ust;
            int st;

            memset(rb, 0, sizeof(rb));
            st = job->ops.read_physical(job->ops.context, g_2d.cdm_mem.physical, rb, head_n);
            if (st != 0 || memcmp(rb, g_2d.cdm_staging, head_n) != 0) {
                unpin_all_surfaces();
                return terminal_fault("g72_cdm_head_phys", G7_2D_ERR_GPU_FAULT,
                                      st != 0 ? st : -1, AGXW_G17_JOB_ERR_MAPPING,
                                      G7_2D_CDM_VA, 0, 0u);
            }
            ust = agxw_kernel_uat_translate(g_2d.vm.user_vm, tail_va & ~(G72_PAGE_SIZE - 1u),
                                            &tail_pa, &tail_pte);
            if (ust != AGXW_KERNEL_UAT_OK) {
                unpin_all_surfaces();
                return terminal_fault("g72_cdm_tail_uat", G7_2D_ERR_GPU_FAULT, ust,
                                      AGXW_G17_JOB_ERR_MAPPING, tail_va, 0, 0u);
            }
            memset(rb, 0, 8u);
            st = job->ops.read_physical(job->ops.context,
                                        tail_pa + (tail_va & (G72_PAGE_SIZE - 1u)),
                                        rb, 8u);
            if (st != 0 || memcmp(rb, g_2d.cdm_staging + (builder.cdm_len - 8u), 8u) != 0) {
                unpin_all_surfaces();
                return terminal_fault("g72_cdm_tail_phys", G7_2D_ERR_GPU_FAULT,
                                      st != 0 ? st : -1, AGXW_G17_JOB_ERR_MAPPING,
                                      tail_va, 0, 0u);
            }
        }
        g_2d.steady_vm_verified = 1u;
    }

    {
        uint32_t expected_gen = job->compute_generation + 1u;
        uint32_t expected_retired = job->compute_retired + 1u;
        uint64_t tag = G72_TAG_PREFIX | (uint64_t)(g_2d.batches + 1u);
        uint64_t start_ticks;
        uint64_t budget_ticks = g_2d.cached_normal_ticks != 0u
                                    ? g_2d.cached_normal_ticks
                                    : us_to_ticks(boot, G7P_SUBMIT_NORMAL_TIMEOUT_US);
        uint32_t polls = 0u;
        int st;

        job->defer_doorbell = 0u;
        st = agxw_g15_job_submit_compute(job, g_2d.cmd_scratch,
                                         G72_COMPUTE_CMD_BYTES, tag);
        if (st != 0) {
            uint32_t out_err = (job->faulted || boot->faulted)
                                   ? G7_2D_ERR_GPU_FAULT
                                   : G7_2D_ERR_GPU_SUBMIT;
            unpin_all_surfaces();
            return terminal_fault("g72_submit_kick", out_err, st,
                                  st < 0 ? st : AGXW_G17_JOB_ERR_FIRMWARE,
                                  tag, 0, 0u);
        }

        g_2d.last_tag = tag;
        start_ticks = agxw_boot_ticks(boot);

        for (;;) {
            uint64_t retired_tag = ~tag;
            uint64_t now_ticks, delta_ticks;
            int sv = agxw_g15_job_service(job, &retired_tag);
            polls++;
            now_ticks = agxw_boot_ticks(boot);
            delta_ticks = (now_ticks >= start_ticks) ? (now_ticks - start_ticks) : 0u;

            if (sv == AGXW_G17_JOB_SERVICE_RETIRED) {
                uint64_t elapsed_us = ticks_to_us(boot, delta_ticks);
                if (retired_tag != tag ||
                    job->compute_generation != expected_gen ||
                    job->compute_retired != expected_retired ||
                    job->inflight_generation != 0u ||
                    job->inflight_count != 0u ||
                    !agxw_g15_job_compute_generation_retired_proven(job, expected_gen) ||
                    !agxw_g15_job_retirement_proven(job)) {
                    unpin_all_surfaces();
                    return terminal_fault("g72_retire_proof", G7_2D_ERR_GPU_FAULT, sv,
                                          AGXW_G17_JOB_ERR_FIRMWARE, retired_tag,
                                          1, elapsed_us);
                }

                agxw_boot_barrier(boot);
                g_2d.batches++;
                g_2d.retired_fence_seq++;
                g_2d.last_vram_dst_count = 0u;
                g_2d.last_vram_dst_fence = g_2d.retired_fence_seq;
                for (i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
                    if (g_2d.surfaces[i].in_use &&
                        g_2d.batch_dirty_min_y[i] < g_2d.batch_dirty_max_y[i]) {
                        if (g_2d.surfaces[i].zc_dirty_min_y >= g_2d.surfaces[i].zc_dirty_max_y) {
                            g_2d.surfaces[i].zc_dirty_min_y = g_2d.batch_dirty_min_y[i];
                            g_2d.surfaces[i].zc_dirty_max_y = g_2d.batch_dirty_max_y[i];
                        } else {
                            if (g_2d.batch_dirty_min_y[i] < g_2d.surfaces[i].zc_dirty_min_y)
                                g_2d.surfaces[i].zc_dirty_min_y = g_2d.batch_dirty_min_y[i];
                            if (g_2d.batch_dirty_max_y[i] > g_2d.surfaces[i].zc_dirty_max_y)
                                g_2d.surfaces[i].zc_dirty_max_y = g_2d.batch_dirty_max_y[i];
                        }
                    }
                    if (((touched_dst_mask >> i) & UINT64_C(1)) != 0u &&
                        g_2d.surfaces[i].in_use &&
                        g_2d.surfaces[i].resident &&
                        g_2d.surfaces[i].seg == G7_2D_SEG_VRAM &&
                        g_2d.last_vram_dst_count < 4u) {
                        g_2d.last_vram_dst_ids[g_2d.last_vram_dst_count++] =
                            g_2d.surfaces[i].surf_id;
                    }
                }
                g_2d.blt_ops += builder.blt_count;
                g_2d.quad_ops += builder.quad_count;
                g_2d.blur_ops += builder.blur_count;
                g_2d.ops += builder.blt_count + builder.quad_count + builder.blur_count;
                g_2d.dispatches += builder.dispatch_count;
                g_2d.barriers += builder.barrier_count;
                g_2d.staging_copies += builder.staging_count;
                g_2d.last_seq = hdr->seq;
                g_2d.last_cdm_bytes = builder.cdm_len;
                g_2d.last_elapsed_us = elapsed_us;
                g_2d.total_elapsed_us += elapsed_us;
                g_2d.last_err = G7_2D_OK;
                g_2d.last_upstream_status = 0;
                g7_agx_shared_job_release(g_2d.vm.shared);
                break;
            }

            if (sv == AGXW_G17_JOB_SERVICE_PENDING) {
                if ((budget_ticks != 0u && delta_ticks >= budget_ticks) ||
                    polls >= G7P_SUBMIT_NORMAL_MAX_POLLS) {
                    uint64_t elapsed_us = ticks_to_us(boot, delta_ticks);
                    unpin_all_surfaces();
                    return terminal_fault("g72_timeout", G7_2D_ERR_GPU_TIMEOUT,
                                          AGXW_G17_JOB_ERR_TIMEOUT,
                                          AGXW_G17_JOB_ERR_TIMEOUT,
                                          tag, 1, elapsed_us);
                }
                agxw_g17_boot_sleep(boot,
                                    polls <= G7P_SUBMIT_FAST_POLL_COUNT
                                        ? G7P_SUBMIT_FAST_POLL_STEP_US
                                        : G7P_SUBMIT_POLL_STEP_US);
                continue;
            }

            {
                uint64_t elapsed_us = ticks_to_us(boot, delta_ticks);
                unpin_all_surfaces();
                return terminal_fault("g72_fw_fault",
                                      sv == AGXW_G17_JOB_ERR_TIMEOUT
                                          ? G7_2D_ERR_GPU_TIMEOUT
                                          : G7_2D_ERR_GPU_FAULT,
                                      sv,
                                      sv < 0 ? sv : AGXW_G17_JOB_ERR_FIRMWARE,
                                      tag, 1, elapsed_us);
            }
        }
    }

    /* 6. Optional eager readback for surfaces marked SYNC_AFTER or batch SYNC_DST_AFTER. */
    {
        int sync_all_dst = (hdr->flags & G7_2D_BATCH_FLAG_SYNC_DST_AFTER) != 0u;
        for (i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
            struct g72_surface_slot *s = &g_2d.surfaces[i];
            if (!s->in_use)
                continue;
            if (s->gpu_dirty &&
                (s->sync_after || (sync_all_dst && ((touched_dst_mask >> i) & 1u) != 0u))) {
                err = readback_surface(i);
                s->sync_after = 0u;
                if (err != G7_2D_OK) {
                    unpin_all_surfaces();
                    return err;
                }
            }
            s->sync_after = 0u;
        }
    }

    unpin_all_surfaces();
    return G7_2D_OK;
}

uint32_t g7_2d_sync(uint32_t sync_op, uint32_t sync_arg,
                    const void *desc_page, uint32_t desc_bytes)
{
    uint32_t i;

    if (g_2d.faulted || (g_2d.vm.shared != NULL && g_2d.vm.shared->faulted)) {
        g_2d.faulted = 1u;
        return g72_fail(G7_2D_ERR_GPU_FAULT, 0);
    }
    if (!g_2d.initialized || g_2d.closed)
        return g72_fail(G7_2D_ERR_STATE, 0);

    switch (sync_op) {
    case G7_2D_SYNC_NOP:
        return G7_2D_OK;
    case G7_2D_SYNC_TO_CPU: {
        int slot = find_surface_slot(sync_arg);
        uint32_t err;
        if (slot < 0)
            return g72_fail(G7_2D_ERR_UNKNOWN_SURF, 0);
        err = readback_surface((uint32_t)slot);
        if (err == G7_2D_OK)
            g_2d.sync_ops++;
        return err;
    }
    case G7_2D_SYNC_FROM_CPU: {
        int slot = find_surface_slot(sync_arg);
        if (slot < 0)
            return g72_fail(G7_2D_ERR_UNKNOWN_SURF, 0);
        g_2d.surfaces[slot].cpu_dirty = 1u;
        g_2d.surfaces[slot].gpu_dirty = 0u;
        g_2d.surfaces[slot].zc_dirty_min_y = 0u;
        g_2d.surfaces[slot].zc_dirty_max_y = g_2d.surfaces[slot].height;
        g_2d.sync_ops++;
        return G7_2D_OK;
    }
    case G7_2D_SYNC_UNREGISTER: {
        int slot = find_surface_slot(sync_arg);
        if (slot >= 0) {
            if (slot_is_protected(&g_2d.surfaces[slot]))
                return g72_fail(G7_2D_ERR_BUSY, 0);
            notify_vram_evicted((uint32_t)slot);
            if (g_2d.surfaces[slot].resident) {
                pool_mark_pages(g_2d.surfaces[slot].pool_page_start,
                                g_2d.surfaces[slot].pool_page_count, 0u);
            }
            memset(&g_2d.surfaces[slot], 0, sizeof(g_2d.surfaces[slot]));
        }
        g_2d.sync_ops++;
        return G7_2D_OK;
    }
    case G7_2D_SYNC_FLUSH_ALL:
        for (i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
            if (g_2d.surfaces[i].in_use && g_2d.surfaces[i].resident &&
                g_2d.surfaces[i].gpu_dirty) {
                uint32_t err = readback_surface(i);
                if (err != G7_2D_OK)
                    return err;
            }
        }
        g_2d.sync_ops++;
        return G7_2D_OK;
    case G7_2D_SYNC_REGISTER: {
        const G7_2D_BATCH *hdr = NULL;
        uint32_t err = validate_batch_atomic((const uint8_t *)desc_page, desc_bytes, &hdr);
        if (err != G7_2D_OK)
            return g72_fail(err, 0);
        if (hdr->op_count != 0u)
            return g72_fail(G7_2D_ERR_BATCH, 0);
        err = register_surfaces_from_batch((const uint8_t *)desc_page, hdr);
        if (err == G7_2D_OK)
            g_2d.sync_ops++;
        return err;
    }
    default:
        return g72_fail(G7_2D_ERR_ARGUMENT, 0);
    }
}

void g7_2d_close(void)
{
    if (!g_2d.initialized && g_2d.closed)
        return;
    memset(&g_2d.zc_hooks, 0, sizeof(g_2d.zc_hooks));
    g_2d.initialized = 0u;
    g_2d.closed = 1u;
}

void g7_2d_set_zc_hooks(const struct g7_2d_zc_hooks *hooks)
{
    if (hooks == NULL) {
        memset(&g_2d.zc_hooks, 0, sizeof(g_2d.zc_hooks));
        return;
    }
    g_2d.zc_hooks = *hooks;
}

int g7_2d_is_healthy(void)
{
    if (!g_2d.initialized || g_2d.closed || g_2d.faulted)
        return 0;
    if (g_2d.vm.shared != NULL &&
        (g_2d.vm.shared->faulted || g_2d.vm.shared->closed))
        return 0;
    if (!boot_live(g_2d.vm.boot) || g_2d.vm.job == NULL ||
        !g_2d.vm.job->published || g_2d.vm.job->faulted)
        return 0;
    return 1;
}

int g7_2d_pin_slot(uint32_t surf_id, uint32_t pin)
{
    int slot;
    struct g72_surface_slot *s;

    if (!g7_2d_is_healthy() || surf_id == 0u)
        return -1;
    slot = find_surface_slot(surf_id);
    if (slot < 0)
        return -1;
    s = &g_2d.surfaces[slot];
    if (!s->resident)
        return -1;
    if (pin != 0u) {
        if (s->zc_pin_count == UINT32_MAX)
            return -1;
        s->zc_pin_count++;
        return 0;
    }
    if (s->zc_pin_count == 0u)
        return -1;
    s->zc_pin_count--;
    return 0;
}

int g7_2d_wait_fence(uint64_t required_fence_seq, uint64_t *observed_out)
{
    struct agxw_g17_job *job;

    if (observed_out != NULL)
        *observed_out = 0u;
    if (!g7_2d_is_healthy())
        return -1;
    job = g_2d.vm.job;
    if (job->inflight_generation != 0u || job->inflight_count != 0u ||
        !agxw_g15_job_retirement_proven(job))
        return -1;
    agxw_boot_barrier(g_2d.vm.boot);
    if (observed_out != NULL)
        *observed_out = g_2d.retired_fence_seq;
    return (g_2d.retired_fence_seq >= required_fence_seq) ? 0 : -1;
}

uint64_t g7_2d_last_fence_seq(void)
{
    return g_2d.retired_fence_seq;
}

uint32_t g7_2d_get_last_vram_dsts(uint32_t *surf_ids_out,
                                  uint32_t max_out,
                                  uint64_t *fence_seq_out)
{
    uint32_t n = g_2d.last_vram_dst_count;
    uint32_t i;

    if (fence_seq_out != NULL)
        *fence_seq_out = g_2d.last_vram_dst_fence;
    if (surf_ids_out == NULL || max_out == 0u)
        return 0u;
    if (n > max_out)
        n = max_out;
    for (i = 0u; i < n; ++i)
        surf_ids_out[i] = g_2d.last_vram_dst_ids[i];
    return n;
}

int g7_2d_get_dirty_rows(uint32_t surf_id,
                         uint32_t *min_y_out,
                         uint32_t *max_y_out,
                         uint32_t consume)
{
    int slot;
    struct g72_surface_slot *s;
    uint32_t min_y, max_y;

    if (!g7_2d_is_healthy() || surf_id == 0u)
        return -1;
    slot = find_surface_slot(surf_id);
    if (slot < 0)
        return -1;
    s = &g_2d.surfaces[slot];
    if (!s->resident)
        return -1;

    min_y = s->zc_dirty_min_y;
    max_y = s->zc_dirty_max_y;
    if (consume != 0u) {
        s->zc_dirty_min_y = UINT32_MAX;
        s->zc_dirty_max_y = 0u;
    }
    if (min_y >= max_y || max_y > s->height)
        return -1;
    if (min_y_out != NULL)
        *min_y_out = min_y;
    if (max_y_out != NULL)
        *max_y_out = max_y;
    return 0;
}

int g7_2d_get_pool_phys(uint64_t *pa_out, uint64_t *bytes_out)
{
    if (pa_out != NULL)
        *pa_out = 0u;
    if (bytes_out != NULL)
        *bytes_out = 0u;
    if (!g_2d.initialized || g_2d.closed || g_2d.faulted ||
        g_2d.pool_mem.physical == 0u || g_2d.pool_mem.bytes == 0u)
        return -1;
    if (pa_out != NULL)
        *pa_out = g_2d.pool_mem.physical;
    if (bytes_out != NULL)
        *bytes_out = g_2d.pool_mem.bytes;
    return 0;
}

void g7_2d_submit_get_status(struct g7_2d_submit_status *out)
{
    uint32_t res_cnt = 0u;
    uint32_t i;

    if (out == NULL)
        return;
    for (i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
        if (g_2d.surfaces[i].in_use && g_2d.surfaces[i].resident)
            res_cnt++;
    }
    out->initialized = g_2d.initialized;
    out->closed = g_2d.closed;
    out->faulted = (g_2d.faulted || (g_2d.vm.shared != NULL && g_2d.vm.shared->faulted)) ? 1u : 0u;
    out->context = g_2d.vm.context;
    out->verified_pages = g_2d.verified_pages;
    out->batches = g_2d.batches;
    out->ops = g_2d.ops;
    out->blt_ops = g_2d.blt_ops;
    out->quad_ops = g_2d.quad_ops;
    out->blur_ops = g_2d.blur_ops;
    out->sync_ops = g_2d.sync_ops;
    out->faults = g_2d.faults;
    out->dispatches = g_2d.dispatches;
    out->barriers = g_2d.barriers;
    out->staging_copies = g_2d.staging_copies;
    out->uploads = g_2d.uploads;
    out->readbacks = g_2d.readbacks;
    out->evictions = g_2d.evictions;
    out->resident_surfaces = res_cnt;
    out->pool_pages_used = g_2d.pool_pages_used;
    out->last_err = g_2d.last_err;
    out->last_upstream_status = g_2d.last_upstream_status;
    out->last_seq = g_2d.last_seq;
    out->last_cdm_bytes = g_2d.last_cdm_bytes;
    out->last_tag = g_2d.last_tag;
    out->last_elapsed_us = g_2d.last_elapsed_us;
    out->total_elapsed_us = g_2d.total_elapsed_us;
}
