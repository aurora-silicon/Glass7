/* SPDX-License-Identifier: MIT
 * Single-owner polled G15C hardware self-test engine for the opt-in offline
 * Glass7 J516c firmware overlay.
 *
 * The firmware and UAT walker can retain pointers after errors. Use one
 * non-recycling reserved pool, run at most once per firmware session, and
 * power the GPU off before guest execution in modes 1-3. Only the
 * RAM-only desktop profile retains it until the presenter stops.
 *
 * Build modes (G7_AGX_MODE):
 *   1 = boot-only (RTKit boot + power-off, no GPU submission)
 *   2 = render    (2-pass 128x128 TA+FS triangle submission + 32,768-px readback)
 *   3 = depth     (3-pass 128x128 Z32F ZLS occlusion + 49,152 color + Z readback)
 *   4 = desktop   (private compute surfaces, BSP-owned until teardown)
 *   5 = paired RAM-only Windows draws on the BSP, CPU scanout
 *   6 = combined  (paired RAM-only desktop compute + native triangle on one
 *                  shared single-context G15C job with isolated 42/42 UAT VMs)
 */
#include "g7_agx_platform.h"
#include "g7_agx_socs.h"
#include <string.h>

#ifndef G7_AGX_MODE
#error "G7_AGX_MODE must be defined (1=boot-only, 2=render, 3=depth, 4=desktop, 5=triangle, 6=combined)"
#endif

#if G7_AGX_MODE == 6
#include "g7_agx_shared_job.h"
#endif

#if G7_AGX_MODE == 4 || G7_AGX_MODE == 6
#include "g7_present.h"
#include "g7_present_submit.h"
#ifdef G7_ACCEL2D
#include "g7_2d_submit.h"
#endif
#ifdef G7_ZEROCOPY_SCANOUT
#include "g7_zerocopy_present.h"
#endif
#ifdef G7_RENDER3D
#include "g7_render3d.h"
#if defined(__has_include) && __has_include("g7_render3d_bridge_api.h")
#include "g7_render3d_bridge_api.h"
#else
typedef int (*g7_r3d_guest_xfer_fn)(void *ctx, uint64_t gpa, void *buf, uint32_t len, int is_write);
int      g7_agx_3d_open(void *guest_ctx, g7_r3d_guest_xfer_fn xfer, uint32_t *caps_out);
uint32_t g7_agx_3d_submit_batch(const void *cmd_buf, uint32_t cmd_bytes,
                                uint32_t *draws_out, uint64_t *gpu_us_out,
                                int *is_hard_fault_out);
int      g7_agx_3d_reset_soft(void);
int      g7_agx_3d_is_faulted(void);
void     g7_agx_3d_close(void);
#endif
#endif
#endif

#if G7_AGX_MODE == 2 || G7_AGX_MODE == 3 || G7_AGX_MODE == 5 || G7_AGX_MODE == 6
#include "g7_render_submit.h"
#include "g7_render_bundle.h"
#endif
#if G7_AGX_MODE == 3
#include "g7_depth.h"
#include "g7_depth_probe.h"
#endif

extern void g7_agx_log(const char *, uint64_t, uint64_t, uint64_t);
extern void g7_agx_delay(unsigned);
extern int g7_agx_map(uint64_t, uint64_t, unsigned);
extern int g7_agx_overlap(void *, uint64_t, uint64_t);
extern uint64_t g7_agx_reserve(uint64_t, uint64_t);

#define PAGE_BYTES   UINT64_C(0x4000)
#if G7_AGX_MODE == 4 || G7_AGX_MODE == 6
#define READBACK_BYTES G7P_READBACK_BYTES
static int readback_allocated;
#ifdef G7_ACCEL2D
#define ACCEL2D_POOL_BYTES    G7_2D_POOL_SIZE
#define ACCEL2D_SCRATCH_BYTES G7_2D_SCRATCH_SIZE
#define ACCEL2D_CACHED_BYTES  (ACCEL2D_POOL_BYTES + ACCEL2D_SCRATCH_BYTES)
static int accel2d_pool_allocated;
static int accel2d_scratch_allocated;
#else
#define ACCEL2D_POOL_BYTES    UINT64_C(0)
#define ACCEL2D_SCRATCH_BYTES UINT64_C(0)
#define ACCEL2D_CACHED_BYTES  UINT64_C(0)
#endif
#ifdef G7_RENDER3D
#define RENDER3D_POOL_BYTES   G7_3D_RES_POOL_SIZE
static int render3d_pool_allocated;
#else
#define RENDER3D_POOL_BYTES   UINT64_C(0)
#endif
#else
#define READBACK_BYTES        UINT64_C(0)
#define ACCEL2D_POOL_BYTES    UINT64_C(0)
#define ACCEL2D_SCRATCH_BYTES UINT64_C(0)
#define ACCEL2D_CACHED_BYTES  UINT64_C(0)
#define RENDER3D_POOL_BYTES   UINT64_C(0)
#endif
#define RETAIN_BYTES ((UINT64_C(1600) << 20) - READBACK_BYTES)
#define HOST_BYTES   (UINT64_C(32) << 20)
#define CACHED_BYTES (READBACK_BYTES + ACCEL2D_CACHED_BYTES + RENDER3D_POOL_BYTES + HOST_BYTES)
#if defined(G7_RENDER3D) || defined(G7_ACCEL2D)
_Static_assert(RETAIN_BYTES + CACHED_BYTES <= (UINT64_C(1952) << 20),
               "total AGX reservation must stay <= 1952 MiB (<= 2048 MiB limit)");
#else
_Static_assert(RETAIN_BYTES + CACHED_BYTES <= (UINT64_C(1720) << 20),
               "total AGX reservation must stay <= 1720 MiB (<= 2048 MiB limit)");
#endif

#define PTR(pa) ((uint8_t *)(uintptr_t)(pa))

static struct agxw_g17_boot gpu;
static struct agxw_g17_boot_config config;
static struct agxw_g17_boot_ops bops;
#if G7_AGX_MODE >= 2
static struct agxw_g17_job_ops jops;
#endif
#if G7_AGX_MODE == 6
static struct g7_agx_shared_job g_shared_job;
#endif
static struct g7_agx_j516c_resources res;
static const struct g7_agx_soc_desc *g_soc;
static struct {
    uint64_t base, used, cached_used, tables[1024], graph_pa[2048];
    unsigned ntables, npa;
    int started, active, fault;
} pool;

static void barrier(void *ctx)
{
    (void)ctx;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void tlbi_all(void *ctx)
{
    (void)ctx;
    __asm__ volatile("dsb sy\n\ttlbi vmalle1os\n\tdsb sy\n\tisb" ::: "memory");
}

static void tlbi_asid(void *ctx, uint32_t asid)
{
    (void)ctx;
    uint64_t value = (uint64_t)(asid & 0xffffu) << 48;
    __asm__ volatile("dsb sy\n\ttlbi aside1os, %0\n\tdsb sy\n\tisb" :: "r"(value) : "memory");
}

static uint64_t counter(void *ctx)
{
    uint64_t v;
    (void)ctx;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static void delay(void *ctx, uint32_t us)
{
    (void)ctx;
    g7_agx_delay(us);
}

static void clean(void *ctx, const void *p, size_t n)
{
    /* Coherent UAT SoCs (e.g., G17G/G18G) only need a memory barrier. */
    if (g_soc != NULL && !g_soc->needs_uat_clean) {
        barrier(ctx);
        return;
    }
    /* g7_agx_reserve verifies the entire DMA interval as Normal NC after
     * writing back and invalidating its prior mapping. External buffers and
     * the cached tail still receive full dc cvac maintenance. */
    uintptr_t addr = (uintptr_t)p;
    if (pool.active && pool.base && addr >= pool.base &&
        n <= RETAIN_BYTES && addr - pool.base <= RETAIN_BYTES - n) {
        barrier(ctx);
        return;
    }
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t step = (uintptr_t)4 << ((ctr >> 16) & 15u);
    uintptr_t end = (uintptr_t)p + n;
    for (uintptr_t v = (uintptr_t)p & ~(step - 1u); v < end; v += step)
        __asm__ volatile("dc cvac, %0" :: "r"(v) : "memory");
    barrier(ctx);
}

static uintptr_t reg_pa(uint32_t win, uint32_t offset, uint32_t bytes)
{
    const struct g7_agx_phys_range *range = win == AGXW_G17_WINDOW_SGX ?
        &res.sgx_mmio : &res.asc_mmio;
    if ((win != AGXW_G17_WINDOW_SGX && win != AGXW_G17_WINDOW_GFX) ||
        (offset & (bytes - 1u)) || (uint64_t)offset + bytes > range->size) {
        pool.fault = 1;
        return 0;
    }
    return (uintptr_t)(range->base + offset);
}

#define IO(bits, type) \
static type read##bits(void *ctx, uint32_t win, uint32_t off) { \
    uintptr_t p = reg_pa(win, off, sizeof(type)); \
    barrier(ctx); type result = p ? *(volatile type *)p : 0; barrier(ctx); return result; \
} \
static void write##bits(void *ctx, uint32_t win, uint32_t off, type val) { \
    uintptr_t p = reg_pa(win, off, sizeof(type)); \
    barrier(ctx); if (p) *(volatile type *)p = val; barrier(ctx); \
}
IO(32, uint32_t)
IO(64, uint64_t)

static uint64_t retain(uint64_t n)
{
    if (!pool.base || !n || n > RETAIN_BYTES - pool.used) return 0;
    uint64_t pa = pool.base + pool.used;
    pool.used += (n + PAGE_BYTES - 1u) & ~(PAGE_BYTES - 1u);
    return pa;
}

#if G7_AGX_MODE == 4 || G7_AGX_MODE == 5 || G7_AGX_MODE == 6
int g7_agx_idle(void)
{
    // Only called between synchronous presents/draws on the firmware BSP.
    // Drain firmware messages even when the desktop is completely static.
#if G7_AGX_MODE == 6
    return !pool.active || !gpu.running || pool.fault || gpu.faulted ||
           gpu.powered_off || g7_agx_shared_job_idle(&g_shared_job) != 0 ||
           pool.fault;
#else
    return !pool.active || !gpu.running || pool.fault ||
           agxw_g15_boot_poll(&gpu) || agxw_g15_boot_halted(&gpu) || pool.fault;
#endif
}
#endif

static int dma(void *ctx, uint32_t role, uint8_t ep, uint64_t bytes, uint64_t *pa)
{
    (void)ctx; (void)role; (void)ep;
    if (!pa || bytes > (16u << 20)) return -1;
    *pa = retain(bytes);
    return *pa ? 0 : -1;
}

static int32_t table_alloc(void *ctx, uint32_t level, struct agxw_kernel_uat_page *out)
{
    (void)ctx; (void)level;
    if (!out || pool.ntables >= sizeof(pool.tables) / sizeof(pool.tables[0])) return -1;
    uint64_t p = retain(PAGE_BYTES);
    if (!p) return -1;
    pool.tables[pool.ntables++] = p;
    *out = (struct agxw_kernel_uat_page){p, p, p};
    return 0;
}

static void table_release(void *ctx, const struct agxw_kernel_uat_page *page)
{
    (void)ctx; (void)page; /* Permanently retained until host reboot. */
}

static int32_t resolve(void *ctx, uint64_t pa, struct agxw_kernel_uat_page *out)
{
    (void)ctx;
    if (!out || !pa || (pa & (PAGE_BYTES - 1u))) return -1;
    if ((pa >= res.shared_l2.physical && pa - res.shared_l2.physical < res.shared_l2.size) ||
        (pa >= res.pagetables.physical && pa - res.pagetables.physical < res.pagetables.size)) {
        *out = (struct agxw_kernel_uat_page){pa, pa, pa};
        return 0;
    }
    for (unsigned i = 0; i < pool.ntables; ++i) {
        if (pool.tables[i] == pa) {
            *out = (struct agxw_kernel_uat_page){pa, pa, pa};
            return 0;
        }
    }
    return -1;
}

static int32_t table_read(void *ctx, const struct agxw_kernel_uat_page *page,
                          uint32_t off, uint64_t *out)
{
    if (!page || !page->cpu_cookie || !out || (off & 7u) || off > PAGE_BYTES - 8u) return -1;
    barrier(ctx);
    *out = *(volatile uint64_t *)(PTR(page->cpu_cookie) + off);
    return 0;
}

static int32_t table_write(void *ctx, const struct agxw_kernel_uat_page *page,
                           uint32_t off, uint64_t value)
{
    if (!page || !page->cpu_cookie || (off & 7u) || off > PAGE_BYTES - 8u) return -1;
    uint8_t *p = PTR(page->cpu_cookie) + off;
    *(volatile uint64_t *)p = value;
    clean(ctx, p, 8);
    return 0;
}

static int graph_alloc(void *ctx, uint32_t id, uint32_t pages, struct agxw_g17_buffer *buf)
{
    (void)ctx; (void)id;
    if (!buf || !pages || pages > sizeof(pool.graph_pa) / sizeof(pool.graph_pa[0]) - pool.npa)
        return -1;
    uint64_t pa = retain(pages * PAGE_BYTES);
    if (!pa) return -1;
    uint64_t *list = &pool.graph_pa[pool.npa];
    for (uint32_t i = 0; i < pages; ++i) list[i] = pa + i * PAGE_BYTES;
    pool.npa += pages;
    buf->cpu = PTR(pa);
    buf->pages = list;
    buf->cookie = pa;
    buf->page_count = pages;
    return 0;
}

static int graph_release(void *ctx, struct agxw_g17_buffer *buf)
{
    (void)ctx; (void)buf;
    return -1;
}

static int graph_sync(void *ctx, const struct agxw_g17_buffer *buf)
{
    if (!buf || !buf->cpu) return -1;
    clean(ctx, buf->cpu, buf->page_count * PAGE_BYTES);
    return 0;
}

#if G7_AGX_MODE >= 2
#if defined(G7_ACCEL2D) && (G7_AGX_MODE == 4 || G7_AGX_MODE == 6)
int g7_agx_alloc_accel2d_pool(uint32_t purpose, uint64_t n, struct agxw_g17_job_memory *mem)
{
    uint64_t pa = 0u;
    if (!pool.base || !mem || !n || (n & (PAGE_BYTES - 1u))) return -1;
    if (purpose == G7_2D_MEM_POOL) {
        if (accel2d_pool_allocated || n != ACCEL2D_POOL_BYTES) return -1;
        pa = pool.base + RETAIN_BYTES + READBACK_BYTES;
        accel2d_pool_allocated = 1;
    } else if (purpose == G7_2D_MEM_SCRATCH) {
        if (accel2d_scratch_allocated || n != ACCEL2D_SCRATCH_BYTES) return -1;
        pa = pool.base + RETAIN_BYTES + READBACK_BYTES + ACCEL2D_POOL_BYTES;
        accel2d_scratch_allocated = 1;
    } else {
        return -1;
    }
    mem->physical = pa;
    mem->cpu = PTR(pa);
    mem->bytes = n;
    return 0;
}
#endif

static int job_alloc(void *ctx, uint32_t purpose, uint64_t n, struct agxw_g17_job_memory *mem)
{
    (void)ctx;
    if (!mem || !n || (n & (PAGE_BYTES - 1u))) return -1;
    uint64_t pa;
    if (purpose == AGXW_G17_JOB_MEM_HOST) {
        if (n > HOST_BYTES - pool.cached_used) return -1;
        pa = pool.base + RETAIN_BYTES + READBACK_BYTES + ACCEL2D_CACHED_BYTES +
             RENDER3D_POOL_BYTES + pool.cached_used;
        pool.cached_used += n;
#if G7_AGX_MODE == 4 || G7_AGX_MODE == 6
    } else if (purpose == G7P_MEM_READBACK) {
        if (readback_allocated || n != READBACK_BYTES) return -1;
        pa = pool.base + RETAIN_BYTES;
        readback_allocated = 1;
#ifdef G7_ACCEL2D
    } else if (purpose == G7_2D_MEM_POOL || purpose == G7_2D_MEM_SCRATCH) {
        return g7_agx_alloc_accel2d_pool(purpose, n, mem);
#endif
#ifdef G7_RENDER3D
    } else if (purpose == G7_3D_MEM_RES_POOL) {
        if (render3d_pool_allocated || n != RENDER3D_POOL_BYTES) return -1;
        pa = pool.base + RETAIN_BYTES + READBACK_BYTES + ACCEL2D_CACHED_BYTES;
        render3d_pool_allocated = 1;
#endif
#endif
    } else {
        pa = retain(n);
    }
    if (!pa) return -1;
    mem->physical = pa;
    mem->cpu = PTR(pa);
    mem->bytes = n;
    return 0;
}

static int physical_read(void *ctx, uint64_t pa, void *out, uint32_t n)
{
    if (!out || !n || n > 64u || pa < pool.base ||
        (pa & (PAGE_BYTES - 1u)) + n > PAGE_BYTES)
        return -1;
    int allowed = n <= pool.used && pa - pool.base <= pool.used - n;
#if G7_AGX_MODE == 4 || G7_AGX_MODE == 6
    uint64_t rb = pool.base + RETAIN_BYTES;
    allowed |= readback_allocated && pa >= rb && pa - rb <= READBACK_BYTES - n;
#ifdef G7_ACCEL2D
    uint64_t a2p = rb + READBACK_BYTES;
    uint64_t a2s = a2p + ACCEL2D_POOL_BYTES;
    allowed |= accel2d_pool_allocated && pa >= a2p && pa - a2p <= ACCEL2D_POOL_BYTES - n;
    allowed |= accel2d_scratch_allocated && pa >= a2s && pa - a2s <= ACCEL2D_SCRATCH_BYTES - n;
#endif
#ifdef G7_RENDER3D
    uint64_t r3p = rb + READBACK_BYTES + ACCEL2D_CACHED_BYTES;
    allowed |= render3d_pool_allocated && pa >= r3p && pa - r3p <= RENDER3D_POOL_BYTES - n;
#endif
#endif
    if (!allowed) return -1;
    barrier(ctx);
    memcpy(out, PTR(pa), n);
    return 0;
}

#if defined(G7_ACCEL2D) && (G7_AGX_MODE == 4 || G7_AGX_MODE == 6)
uint32_t g7_agx_2d_open(void *guest_ctx, g7_2d_guest_copy_fn copy_fn)
{
    if (!pool.active || pool.fault || !gpu.running || !copy_fn)
        return G7_2D_ERR_STATE;
    struct g7_2d_guest_ops gops = { guest_ctx, copy_fn };
    return g7_2d_open_from_present(&jops, &gops);
}

uint32_t g7_agx_2d_submit_batch(const void *desc_page, uint32_t desc_bytes)
{
    if (!pool.active || pool.fault || !gpu.running)
        return G7_2D_ERR_STATE;
    return g7_2d_submit_batch(desc_page, desc_bytes);
}

uint32_t g7_agx_2d_sync(uint32_t sync_op, uint32_t sync_arg,
                        const void *desc_page, uint32_t desc_bytes)
{
    if (!pool.active || pool.fault || !gpu.running)
        return G7_2D_ERR_STATE;
    return g7_2d_sync(sync_op, sync_arg, desc_page, desc_bytes);
}

uint32_t g7_agx_2d_is_faulted(void)
{
    struct g7_2d_submit_status st;
    g7_2d_submit_get_status(&st);
    return (st.faulted || pool.fault) ? 1u : 0u;
}

void g7_agx_2d_get_telemetry(uint32_t *batches, uint32_t *ops,
                             uint32_t *blt, uint32_t *quad, uint32_t *blur,
                             uint32_t *sync_ops, uint32_t *faults,
                             uint64_t *gpu_us, uint32_t *verified_pages)
{
    struct g7_2d_submit_status st;
    g7_2d_submit_get_status(&st);
    if (batches) *batches = st.batches;
    if (ops) *ops = st.ops;
    if (blt) *blt = st.blt_ops;
    if (quad) *quad = st.quad_ops;
    if (blur) *blur = st.blur_ops;
    if (sync_ops) *sync_ops = st.sync_ops;
    if (faults) *faults = st.faults;
    if (gpu_us) *gpu_us = st.total_elapsed_us;
    if (verified_pages) *verified_pages = st.verified_pages;
}

void g7_agx_2d_set_zc_hooks(void *ctx,
                            int (*can_evict_slot)(void *ctx, uint32_t surf_id),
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
                                                     uint32_t pool_page_count),
                            void (*on_vram_evicted)(void *ctx, uint32_t surf_id))
{
    struct g7_2d_zc_hooks hooks;
    hooks.context = ctx;
    hooks.can_evict_slot = can_evict_slot;
    hooks.on_vram_resident = on_vram_resident;
    hooks.on_vram_evicted = on_vram_evicted;
    g7_2d_set_zc_hooks(&hooks);
}

int g7_agx_2d_pin_slot(uint32_t surf_id, uint32_t pin)
{
    if (!pool.active || pool.fault || !gpu.running)
        return -1;
    return g7_2d_pin_slot(surf_id, pin);
}

int g7_agx_2d_wait_fence(uint64_t required_fence_seq, uint64_t *observed_out)
{
    if (!pool.active || pool.fault || !gpu.running) {
        if (observed_out != NULL)
            *observed_out = 0u;
        return -1;
    }
    return g7_2d_wait_fence(required_fence_seq, observed_out);
}

int g7_agx_2d_is_healthy(void)
{
    if (!pool.active || pool.fault || !gpu.running)
        return 0;
    return g7_2d_is_healthy();
}

uint32_t g7_agx_2d_get_last_vram_dsts(uint32_t *surf_ids_out,
                                      uint32_t max_out,
                                      uint64_t *fence_seq_out)
{
    if (!pool.active || pool.fault || !gpu.running) {
        if (fence_seq_out != NULL)
            *fence_seq_out = 0u;
        return 0u;
    }
    return g7_2d_get_last_vram_dsts(surf_ids_out, max_out, fence_seq_out);
}

int g7_agx_2d_get_dirty_rows(uint32_t surf_id,
                             uint32_t *min_y_out,
                             uint32_t *max_y_out,
                             uint32_t consume)
{
    if (!pool.active || pool.fault || !gpu.running)
        return -1;
    return g7_2d_get_dirty_rows(surf_id, min_y_out, max_y_out, consume);
}

int g7_agx_2d_get_pool_phys(uint64_t *pa_out, uint64_t *bytes_out)
{
    if (pa_out != NULL)
        *pa_out = 0u;
    if (bytes_out != NULL)
        *bytes_out = 0u;
    if (!pool.active || pool.fault || !gpu.running)
        return -1;
    return g7_2d_get_pool_phys(pa_out, bytes_out);
}
#endif
#if defined(G7_ZEROCOPY_SCANOUT) && (G7_AGX_MODE == 4 || G7_AGX_MODE == 6)
int g7_agx_present_map_gop(uint64_t phys_base, uint64_t bytes)
{
    uint64_t pool_total = RETAIN_BYTES + CACHED_BYTES;
    const struct agxw_g17_memory_region *regs[7] = {
        &res.handoff, &res.ttbs, &res.pagetables,
        &res.shared_l2, &res.gfx_text, &res.gfx_data, &res.gfx_shared_ro
    };

    if (!pool.active || pool.fault || !gpu.running || g_soc == NULL)
        return G7P_SUBMIT_ERR_STATE;
    if (phys_base == 0u || bytes == 0u ||
        ((phys_base | bytes) & (PAGE_BYTES - 1u)) != 0u ||
        bytes > READBACK_BYTES)
        return G7P_SUBMIT_ERR_ARGUMENT;
    if (phys_base < g_soc->dram_base ||
        bytes > g_soc->phys_limit ||
        phys_base > g_soc->phys_limit - bytes)
        return G7P_SUBMIT_ERR_BOUNDS;
    if (pool.base != 0u &&
        phys_base < pool.base + pool_total &&
        pool.base < phys_base + bytes)
        return G7P_SUBMIT_ERR_ALLOC;
    for (unsigned i = 0u; i < 7u; ++i) {
        uint64_t p = regs[i]->physical;
        uint64_t sz = regs[i]->size;
        if (sz != 0u && phys_base < p + sz && p < phys_base + bytes)
            return G7P_SUBMIT_ERR_ALLOC;
    }
    if (g7_agx_overlap(NULL, phys_base, bytes) != 0)
        return G7P_SUBMIT_ERR_ALLOC;
    return g7_present_submit_map_gop(phys_base, bytes);
}

int g7_agx_present_submit_zc(const struct g7_zc_present_uniform *u,
                             const uint32_t *cpu_source,
                             uint32_t **result_out)
{
    if (result_out != NULL)
        *result_out = NULL;
    if (u == NULL || !pool.active || pool.fault || !gpu.running)
        return G7P_SUBMIT_ERR_STATE;
    return g7_present_submit_zc(&u->base, u->src_gpu_va, u->dst_gpu_va,
                                u->flags, u->source_epoch,
                                cpu_source, result_out);
}
#endif
#if defined(G7_RENDER3D) && (G7_AGX_MODE == 4 || G7_AGX_MODE == 6)
static void *g_r3d_guest_ctx;
static g7_r3d_guest_xfer_fn g_r3d_guest_xfer;

static int r3d_guest_copy_adapter(void *ctx, uint64_t gpa, void *host_buf,
                                  uint32_t bytes, uint32_t to_gpu)
{
    (void)ctx;
    if (!g_r3d_guest_xfer)
        return -1;
    /* Bridge API is_write: 0 = read guest into buf (to_gpu != 0),
     * 1 = write buf into guest (to_gpu == 0). */
    return g_r3d_guest_xfer(g_r3d_guest_ctx, gpa, host_buf, bytes,
                            to_gpu ? 0 : 1);
}

int g7_agx_3d_open(void *guest_ctx, g7_r3d_guest_xfer_fn xfer, uint32_t *caps_out)
{
    if (caps_out)
        *caps_out = 0u;
    if (!pool.active || pool.fault || !gpu.running || !xfer)
        return (int)G7_3D_ERR_STATE;

    g_r3d_guest_ctx = guest_ctx;
    g_r3d_guest_xfer = xfer;
    struct g7_render3d_guest_ops gops = { NULL, r3d_guest_copy_adapter };
    uint32_t err = g7_render3d_open_from_present(&jops, &gops, NULL);
    if (err != G7_3D_OK) {
        g_r3d_guest_ctx = NULL;
        g_r3d_guest_xfer = NULL;
        return (int)err;
    }
    if (caps_out) {
        struct g7_render3d_status st;
        g7_render3d_get_status(&st);
        *caps_out = st.caps;
    }
    return 0;
}

uint32_t g7_agx_3d_submit_batch(const void *cmd_buf, uint32_t cmd_bytes,
                                uint32_t *draws_out, uint64_t *gpu_us_out,
                                int *is_hard_fault_out)
{
    if (draws_out)
        *draws_out = 0u;
    if (gpu_us_out)
        *gpu_us_out = 0u;
    if (is_hard_fault_out)
        *is_hard_fault_out = 0;

    if (!pool.active || pool.fault || !gpu.running || gpu.faulted) {
        if (is_hard_fault_out)
            *is_hard_fault_out = 1;
        return G7_3D_ERR_GPU_FAULT;
    }

    struct g7_render3d_status before, after;
    g7_render3d_get_status(&before);
    uint32_t err = g7_render3d_submit_batch(cmd_buf, cmd_bytes);
    g7_render3d_get_status(&after);

    if (draws_out) {
        *draws_out = (after.draw_count >= before.draw_count)
                     ? (after.draw_count - before.draw_count) : 0u;
    }
    if (gpu_us_out) {
        *gpu_us_out = (after.total_gpu_us >= before.total_gpu_us)
                      ? (after.total_gpu_us - before.total_gpu_us) : 0u;
    }
    if (is_hard_fault_out) {
        *is_hard_fault_out = (after.faulted || pool.fault || gpu.faulted ||
                              err == G7_3D_ERR_GPU_FAULT ||
                              err == G7_3D_ERR_GPU_TIMEOUT ||
                              err == G7_3D_ERR_GPU_SUBMIT) ? 1 : 0;
    }
    return err;
}

int g7_agx_3d_reset_soft(void)
{
    if (!pool.active || pool.fault || !gpu.running || gpu.faulted)
        return (int)G7_3D_ERR_GPU_FAULT;
    return (int)g7_render3d_reset();
}

int g7_agx_3d_is_faulted(void)
{
    struct g7_render3d_status st;
    g7_render3d_get_status(&st);
    return (st.faulted || pool.fault || gpu.faulted) ? 1 : 0;
}

void g7_agx_3d_close(void)
{
    g7_render3d_close();
    g_r3d_guest_ctx = NULL;
    g_r3d_guest_xfer = NULL;
}
#endif
#endif

#if G7_AGX_MODE == 5 || G7_AGX_MODE == 6
#include "g7_triangle.inc"
#endif

void g7_agx_stop(void)
{
    if (!pool.active) return;
#if G7_AGX_MODE == 4
#ifdef G7_RENDER3D
    g7_agx_3d_close();
#endif
#ifdef G7_ACCEL2D
    g7_2d_close();
#endif
    g7_present_close();
#elif G7_AGX_MODE == 5
    triangle_out = NULL;
    g7_render_submit_close();
#elif G7_AGX_MODE == 6
    triangle_out = NULL;
#ifdef G7_RENDER3D
    g7_agx_3d_close();
#endif
#ifdef G7_ACCEL2D
    g7_2d_close();
#endif
    g7_present_close();
    g7_render_submit_close();
    g7_agx_shared_job_close(&g_shared_job);
#endif
    struct agxw_g17_gpu_off_result result = {0};
    pool.active = 0;
    int rc = agxw_g15_boot_gpu_off(&gpu, &result);
    g7_agx_log("power-off", (uint32_t)rc, result.step, result.control[0]);
}

static int known_image(const uint8_t *text, uint64_t minor)
{
    if (minor != 41u && minor != 60u) return 0;
    if (agxw_g17_fw_text_is_v27_3(text, AGXW_G15C_TEXT_SIZE) != (minor == 60u)) return 0;
    uint32_t off;
    memcpy(&off, text + 0x20cu, 4u);
    if (off > AGXW_G15C_TEXT_SIZE - 128u || memcmp(text + 0x204u, "uuid", 4u) || text[0x208u] != 5u)
        return 0;
    for (unsigned i = 0; i < 116u && text[off + i]; i++)
        if (!memcmp(text + off + i, minor == 41u ? "-3514.41." : "-3514.60.", 9u)) return 1;
    return 0;
}

int g7_agx_start(const uint64_t *r)
{
    if (pool.started || !r) return -1;
    const struct g7_agx_soc_desc *soc = g7_agx_soc_lookup((uint32_t)r[0], (uint32_t)r[1]);
    if (!soc || soc->qualification != G7_AGX_QUAL_QUALIFIED ||
        soc->backend_kind != G7_AGX_BACKEND_G15) {
        g7_agx_log("soc-refused", r[0], r[1], soc ? soc->qualification : 0u);
        return -1;
    }
    pool.started = 1;
    g_soc = soc;
    res.chip_id = (uint32_t)r[0];
    res.board_id = (uint32_t)r[1];
    res.sgx_mmio = (struct g7_agx_phys_range){r[2], r[3]};
    res.asc_mmio = (struct g7_agx_phys_range){r[4], r[5]};
    struct agxw_g17_memory_region *regions[] = {
        &res.handoff, &res.ttbs, &res.pagetables,
        &res.shared_l2, &res.gfx_text, &res.gfx_data, &res.gfx_shared_ro
    };
    for (unsigned i = 0; i < 7u; i++) {
        uint64_t pa = r[6u + i * 2u];
        *regions[i] = (struct agxw_g17_memory_region){pa, r[7u + i * 2u], i < 5u ? PTR(pa) : NULL};
    }
    int rc = g7_agx_soc_validate_resources(soc, &res, g7_agx_overlap, NULL);
    if (rc) {
        g7_agx_log("resources", (uint32_t)rc, r[3], r[5]);
        return -1;
    }
    if (g7_agx_map(r[2], r[3], 1u) || g7_agx_map(r[4], r[5], 1u) ||
        g7_agx_map(r[14], r[15], 0u)) return -1;
    if (!known_image(res.gfx_text.cpu, r[20])) {
        g7_agx_log("unsupported-rtkit", 0, 0, 0);
        return -1;
    }
    for (unsigned i = 0; i < 4u; i++)
        if (g7_agx_map(regions[i]->physical, regions[i]->size, 2u)) return -1;
    pool.base = g7_agx_reserve(RETAIN_BYTES + CACHED_BYTES, CACHED_BYTES);
    if (!pool.base || pool.base < soc->dram_base ||
        (RETAIN_BYTES + CACHED_BYTES) > soc->phys_limit ||
        pool.base > soc->phys_limit - (RETAIN_BYTES + CACHED_BYTES)) {
        g7_agx_log("reserve-failed", RETAIN_BYTES, pool.base, soc->dram_base);
        return -1;
    }
    for (unsigned i = 0; i < 7u; i++) {
        uint64_t p = regions[i]->physical;
        if (p < pool.base + RETAIN_BYTES + CACHED_BYTES && p + regions[i]->size > pool.base)
            return -1;
    }
    bops = (struct agxw_g17_boot_ops){
        .context = &pool, .read32 = read32, .write32 = write32,
        .read64 = read64, .write64 = write64,
        .sleep_us = delay, .stall_us = delay, .counter = counter, .barrier = barrier,
        .tlbi_all = tlbi_all, .tlbi_asid = tlbi_asid, .alloc_dma = dma, .clean_poc = clean
    };
    struct agxw_kernel_uat_ops uat = {
        &pool, table_alloc, table_release, table_read, table_write, tlbi_all, resolve
    };
    struct agxw_g17_ops graph = {&pool, graph_alloc, graph_release, graph_sync};
    struct agxw_kernel_uat_page root;
    if (table_alloc(NULL, 0, &root)) return -1;
    uint64_t hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    rc = g7_agx_j516c_init_boot_config(&res, NULL, NULL, &bops, &root, &uat, &graph, hz, &config);
    g7_agx_log("boot-config", (uint32_t)rc, hz, config.fw_v27_3);
    if (rc) return -1;
#if G7_AGX_MODE >= 2
    jops = (struct agxw_g17_job_ops){
        .context = &pool, .allocate = job_alloc,
        .flags = AGXW_G17_JOB_ZEROED, .read_physical = physical_read
    };
#endif
    rc = agxw_g15_boot_run(&gpu, &bops, &config);
    if (rc || !gpu.running || pool.fault) {
        g7_agx_log("boot-state", gpu.trace.id_version, gpu.trace.total_cores,
                   (uint32_t)gpu.trace.uat_status);
        g7_agx_log("boot-failed", (uint32_t)rc, gpu.trace.failed_stage, gpu.trace.detail);
        /* Past cold admission the GPU belongs to this session: power down cleanly. */
        if (gpu.trace.failed_stage >= AGXW_G17_STAGE_UAT_PREPARE || gpu.running) {
            pool.active = 1;
            g7_agx_stop();
        }
        return -1;
    }
    pool.active = 1;
    g7_agx_log("rtkit-running", gpu.trace.id_version, gpu.trace.total_cores, pool.used);
    return 0;
}

int g7_agx_run_selftest(void)
{
    if (!pool.active || pool.fault || !gpu.running) return -1;

#if G7_AGX_MODE == 1
    g7_agx_log("boot-only-pass", gpu.trace.id_version, gpu.trace.total_cores, pool.used);
    return 0;
#elif G7_AGX_MODE == 4
    int rc = g7_present_open(&gpu, &jops);
    if (rc || pool.fault) {
        g7_agx_log("compute-open-failed", (uint32_t)rc, pool.used, pool.fault);
        return -1;
    }
    // Nonuniform pixels, padded rows, a non-integral scale and partial
    // workgroups exercise the same code that will produce the desktop.
    static const uint32_t src[] = {
        0xaaff0000, 0x5500ff00, 0x000000ff, 0xbad,
        0xffffffff, 0x7f234567, 0x00000000, 0xbad,
    };
    const struct g7_present p = {3, 2, 4, 19, 11, 24, 2, 1, 0, 11};
    uint32_t *out = NULL;
    rc = g7_present_submit(&p, src, &out);
    if (rc || !out || pool.fault) {
        g7_agx_log("compute-failed", (uint32_t)rc, pool.used, pool.fault);
        return -2;
    }
    for (unsigned y = 0; y < 11; y++) {
        for (unsigned x = 0; x < 19; x++) {
            uint32_t rgb = src[y * 2 / 11 * 4 + x * 3 / 19];
            uint32_t want = 0xc0000000u | (((rgb >> 16) & 255) << 22) |
                            (((rgb >> 8) & 255) << 12) | ((rgb & 255) << 2);
            uint32_t got = out[(1 + y) * 24 + 2 + x];
            if (got != want) {
                g7_agx_log("compute-pixel", y * 19 + x, got, want);
                return -3;
            }
        }
    }
    g7_agx_log("compute-pass", 19 * 11, pool.used, pool.cached_used);
    return 0;
#elif G7_AGX_MODE == 2 || G7_AGX_MODE == 3 || G7_AGX_MODE == 5
    struct g7_render_buffers b;
    struct g7_render_submit_status st;
#define REGION(name, size) do {                                         \
        b.name##_pa = retain(size);                                     \
        if (!b.name##_pa) {                                             \
            g7_agx_log("render-alloc-failed", size, pool.used, 0);      \
            return -2;                                                  \
        }                                                               \
        b.name##_cpu = PTR(b.name##_pa);                                \
        memset(b.name##_cpu, 0, size);                                  \
    } while (0)
    REGION(vdm, G7R_VDM_SIZE);
    REGION(data, G7R_DATA_SIZE);
    REGION(color, G7R_COLOR_SIZE);
    REGION(usc_helper, G7R_USC_HELPER_SIZE);
    REGION(usc_code, G7R_USC_CODE_SIZE);
#undef REGION

#if G7_AGX_MODE == 3
    uint64_t depth_pa = retain(G7R_DEPTH_SIZE);
    if (!depth_pa || pool.fault) {
        g7_agx_log("depth-alloc-failed", G7R_DEPTH_SIZE, pool.used, 0);
        return -2;
    }
    void *depth = PTR(depth_pa);
    memset(depth, 0, G7R_DEPTH_SIZE);
    g7_agx_log("depth-open", pool.used, pool.ntables, 0);
    int rc = g7_render_submit_init_depth(&gpu, &jops, &b, &g7_render_compiled_bundle,
                                         depth_pa, depth);
    g7_render_submit_get_status(&st);
    g7_agx_log("depth-init", (uint32_t)rc, st.verified_pages, (uint32_t)st.last_upstream_status);
    if (rc || pool.fault || st.verified_pages != G7R_DEPTH_TOTAL_USER_PAGES) return -3;

    for (unsigned pass = 0; pass < G7R_DEPTH_PROBE_PASS_COUNT; ++pass) {
        struct g7_depth_probe_pass_data data;
        struct g7_depth_probe_check check = {0};
        if (!g7r_depth_probe_build_pass(pass, &data)) return -4;
        rc = g7_render_submit_frame(&data.frame, pass + 1u);
        g7_render_submit_get_status(&st);
        g7_agx_log("depth-retire", (uint32_t)rc, st.retirements, st.last_elapsed_us);
        if (rc || st.faulted || pool.fault || st.retirements != pass + 1u) {
            g7_agx_log("depth-failed", (uint32_t)st.last_upstream_status, st.last_polls, pool.fault);
            return -5;
        }
        barrier(NULL);
        int ok = g7r_depth_probe_verify_pass(pass, b.color_cpu, depth, 1u, &check);
        g7_agx_log("depth-pixels", check.wrong_color, check.wrong_depth, check.sample_overlap_color);
        g7_agx_log("depth-z", check.sample_overlap_z, check.sample_near_only_z, check.sample_bg_z);
        if (!ok) return -6;
    }
    g7_agx_log("depth-pass", st.retirements,
               G7R_DEPTH_PROBE_PIXELS * G7R_DEPTH_PROBE_PASS_COUNT, st.verified_pages);
    return 0;
#else
    const uint32_t one = UINT32_C(0x3f800000), half = UINT32_C(0x3f000000);
    const uint32_t lo = UINT32_C(0xbf400000), hi = UINT32_C(0x3f400000);
    struct g7_render_vertex v[3] = {
        {{lo, lo, half, one}, {one, 0, 0, one}},
        {{hi, lo, half, one}, {one, 0, 0, one}},
        {{0,  hi, half, one}, {one, 0, 0, one}},
    };
    const struct g7_render_draw d = {
        .primitive = G7R_PRIM_TRIANGLES, .vertex_count = 3u, .instance_count = 1u,
    };
    struct g7_render_frame f = {
        .width = 128u, .height = 128u, .stride_B = 512u,
        .pixel_format = G7R_FMT_BGRA8_UNORM, .clear_rgba_bits = {0, 0, one, one},
        .vertices = v, .vertex_count = 3u, .draws = &d, .draw_count = 1u,
        .no_vertex_clustering = 1u,
    };

    g7_agx_log("render-open", pool.used, pool.ntables, 0);
    int rc = g7_render_submit_init(&gpu, &jops, &b, &g7_render_compiled_bundle);
    g7_render_submit_get_status(&st);
    g7_agx_log("render-init", (uint32_t)rc, st.verified_pages, (uint32_t)st.last_upstream_status);
    if (rc || pool.fault || st.verified_pages != G7R_TOTAL_USER_PAGES) return -3;

    volatile const uint32_t *out = b.color_cpu;
    for (unsigned pass = 0; pass < 2u; pass++) {
        uint32_t fg = pass ? UINT32_C(0xff0000ff) : UINT32_C(0xffff0000);
        uint32_t bg = pass ? UINT32_C(0xffff0000) : UINT32_C(0xff0000ff);
        if (pass) {
            for (unsigned i = 0; i < 3u; i++) {
                v[i].color_bits[0] = 0u;
                v[i].color_bits[2] = one;
            }
            f.clear_rgba_bits[0] = one;
            f.clear_rgba_bits[2] = 0u;
        }
        rc = g7_render_submit_frame(&f, pass + 1u);
        g7_render_submit_get_status(&st);
        g7_agx_log("render-retire", (uint32_t)rc, st.retirements, st.last_elapsed_us);
        if (rc || st.faulted || pool.fault || st.retirements != pass + 1u) {
            g7_agx_log("render-failed", (uint32_t)st.last_upstream_status, st.last_polls, pool.fault);
            return -5;
        }
        barrier(NULL);
        /* Edges meet (16,16), (112,16), (64,112). No sample center lies on an
         * edge. Verify all 128x128 pixels including the background. */
        unsigned wrong = 0u;
        for (int y = 0; y < 128; y++) {
            for (int x = 0; x < 128; x++) {
                int dx = 2 * x + 1 - 128;
                if (dx < 0) dx = -dx;
                int inside = y >= 16 && 2 * dx < 224 - (2 * y + 1);
                wrong += out[y * 128 + x] != (inside ? fg : bg);
            }
        }
        g7_agx_log("render-pixels", wrong, out[64 * 128 + 64], out[0]);
        if (wrong) return -6;
    }
#if G7_AGX_MODE == 5
    triangle_out = out;
#endif
    g7_agx_log("render-pass", st.retirements, 128u * 128u * 2u, st.verified_pages);
    return 0;
#endif
#elif G7_AGX_MODE == 6
    /* Combined RAM-only preflight:
     *   1. Open VM_present on the shared single-context G15C job + Compute Pass 1 (209 px).
     *   2. Attach isolated VM_render via agxw_g15_job_rebind_ex() + Peterson TTBAT
     *      replace + ASID TLBI, then retire Render Pass 1 & 2 (32,768 px).
     *   3. Round-trip back to VM_present via agxw_g15_job_handoff_fast() + TTBAT
     *      replace + ASID TLBI with inverted RGB pixels (209 px) AND re-verify
     *      all 16,384 pixels of render's color buffer to prove zero cross-VM
     *      aliasing across overlapping 0x60_0000_0000 before Windows runs. */
    static const uint32_t src1[] = {
        0xaaff0000u, 0x5500ff00u, 0x000000ffu, 0xbadu,
        0xffffffffu, 0x7f234567u, 0x00000000u, 0xbadu,
    };
    static const uint32_t src2[] = {
        0xaa00ffffu, 0x55ff00ffu, 0x00ffff00u, 0xbadu,
        0xff000000u, 0x7fdcba98u, 0x00ffffffu, 0xbadu,
    };
    const struct g7_present p = {3, 2, 4, 19, 11, 24, 2, 1, 0, 11};
    uint32_t *pout = NULL;
    struct g7_render_buffers b;
    struct g7_render_submit_status st;
    struct g7_agx_shared_job_status sst;

    g7_agx_shared_job_init(&g_shared_job);
    int rc = g7_present_open_shared(&gpu, &jops, &g_shared_job);
    if (rc || pool.fault) {
        g7_agx_log("compute-open-failed", (uint32_t)rc, pool.used, pool.fault);
        return -1;
    }

    rc = g7_present_submit(&p, src1, &pout);
    if (rc || !pout || pool.fault) {
        g7_agx_log("compute-failed", (uint32_t)rc, pool.used, pool.fault);
        return -2;
    }
    for (unsigned y = 0; y < 11u; y++) {
        for (unsigned x = 0; x < 19u; x++) {
            uint32_t rgb = src1[y * 2u / 11u * 4u + x * 3u / 19u];
            uint32_t want = 0xc0000000u | (((rgb >> 16) & 255u) << 22) |
                            (((rgb >> 8) & 255u) << 12) | ((rgb & 255u) << 2);
            uint32_t got = pout[(1u + y) * 24u + 2u + x];
            if (got != want) {
                g7_agx_log("compute-pixel", y * 19u + x, got, want);
                return -3;
            }
        }
    }

#define REGION6(name, size) do {                                        \
        b.name##_pa = retain(size);                                     \
        if (!b.name##_pa) {                                             \
            g7_agx_log("render-alloc-failed", size, pool.used, 0);      \
            return -4;                                                  \
        }                                                               \
        b.name##_cpu = PTR(b.name##_pa);                                \
        memset(b.name##_cpu, 0, size);                                  \
    } while (0)
    REGION6(vdm, G7R_VDM_SIZE);
    REGION6(data, G7R_DATA_SIZE);
    REGION6(color, G7R_COLOR_SIZE);
    REGION6(usc_helper, G7R_USC_HELPER_SIZE);
    REGION6(usc_code, G7R_USC_CODE_SIZE);
#undef REGION6

    const uint32_t one = UINT32_C(0x3f800000), half = UINT32_C(0x3f000000);
    const uint32_t lo = UINT32_C(0xbf400000), hi = UINT32_C(0x3f400000);
    struct g7_render_vertex v[3] = {
        {{lo, lo, half, one}, {one, 0, 0, one}},
        {{hi, lo, half, one}, {one, 0, 0, one}},
        {{0,  hi, half, one}, {one, 0, 0, one}},
    };
    const struct g7_render_draw d = {
        .primitive = G7R_PRIM_TRIANGLES, .vertex_count = 3u, .instance_count = 1u,
    };
    struct g7_render_frame f = {
        .width = 128u, .height = 128u, .stride_B = 512u,
        .pixel_format = G7R_FMT_BGRA8_UNORM, .clear_rgba_bits = {0, 0, one, one},
        .vertices = v, .vertex_count = 3u, .draws = &d, .draw_count = 1u,
        .no_vertex_clustering = 1u,
    };

    g7_agx_log("render-open", pool.used, pool.ntables, 0);
    rc = g7_render_submit_init_shared(&gpu, &jops, &b, &g7_render_compiled_bundle,
                                      G7R_OPEN_LIVE_TRIAL, &g_shared_job);
    g7_render_submit_get_status(&st);
    g7_agx_log("render-init", (uint32_t)rc, st.verified_pages, (uint32_t)st.last_upstream_status);
    if (rc || pool.fault || st.verified_pages != G7R_TOTAL_USER_PAGES) return -5;

#ifdef G7_PINNED_SM2
    triangle_data = b.data_cpu;
    triangle_uniforms(0, 0);
    for (unsigned i = 0; i < 3u; i++) v[i].pos_bits[1] ^= 0x80000000u;
    g7_agx_log("sm2-ready", 0x45a7c745u, 0x82959365u, 0x47845f2eu);
#endif
    volatile const uint32_t *out = b.color_cpu;
    for (unsigned pass = 0; pass < 2u; pass++) {
        uint32_t fg = pass ? UINT32_C(0xff0000ff) : UINT32_C(0xffff0000);
        uint32_t bg = pass ? UINT32_C(0xffff0000) : UINT32_C(0xff0000ff);
        if (pass) {
            for (unsigned i = 0; i < 3u; i++) {
                v[i].color_bits[0] = 0u;
                v[i].color_bits[2] = one;
            }
            f.clear_rgba_bits[0] = one;
            f.clear_rgba_bits[2] = 0u;
        }
        rc = g7_render_submit_frame(&f, pass + 1u);
        g7_render_submit_get_status(&st);
        g7_agx_log("render-retire", (uint32_t)rc, st.retirements, st.last_elapsed_us);
        if (rc || st.faulted || pool.fault || st.retirements != pass + 1u) {
            g7_agx_log("render-failed", (uint32_t)st.last_upstream_status, st.last_polls, pool.fault);
            return -6;
        }
        barrier(NULL);
        unsigned wrong = 0u;
        for (int y = 0; y < 128; y++) {
            for (int x = 0; x < 128; x++) {
                int dx = 2 * x + 1 - 128;
                if (dx < 0) dx = -dx;
                int inside = y >= 16 && 2 * dx < 224 - (2 * y + 1);
                wrong += out[y * 128 + x] != (inside ? fg : bg);
            }
        }
        g7_agx_log("render-pixels", wrong, out[64 * 128 + 64], out[0]);
        if (wrong) return -7;
    }
    g7_agx_log("render-pass", st.retirements, 128u * 128u * 2u, st.verified_pages);

    pout = NULL;
    rc = g7_present_submit(&p, src2, &pout);
    if (rc || !pout || pool.fault) {
        g7_agx_log("combined-compute-failed", (uint32_t)rc, pool.used, pool.fault);
        return -8;
    }
    for (unsigned y = 0; y < 11u; y++) {
        for (unsigned x = 0; x < 19u; x++) {
            uint32_t rgb = src2[y * 2u / 11u * 4u + x * 3u / 19u];
            uint32_t want = 0xc0000000u | (((rgb >> 16) & 255u) << 22) |
                            (((rgb >> 8) & 255u) << 12) | ((rgb & 255u) << 2);
            uint32_t got = pout[(1u + y) * 24u + 2u + x];
            if (got != want) {
                g7_agx_log("combined-compute-pixel", y * 19u + x, got, want);
                return -9;
            }
        }
    }

    barrier(NULL);
    {
        unsigned iso_wrong = 0u;
        for (int y = 0; y < 128; y++) {
            for (int x = 0; x < 128; x++) {
                int dx = 2 * x + 1 - 128;
                if (dx < 0) dx = -dx;
                int inside = y >= 16 && 2 * dx < 224 - (2 * y + 1);
                iso_wrong += out[y * 128 + x] !=
                             (inside ? UINT32_C(0xff0000ff) : UINT32_C(0xffff0000));
            }
        }
        if (iso_wrong) {
            g7_agx_log("combined-isolation", iso_wrong, out[64 * 128 + 64], out[0]);
            return -10;
        }
    }

    g7_agx_shared_job_get_status(&g_shared_job, &sst);
    if (!sst.opened || sst.faulted || sst.closed || !sst.present_bound ||
        !sst.render_bound || sst.rebind_count != 1u ||
        sst.fast_handoff_count < 1u || sst.switches < 2u) {
        g7_agx_log("combined-state-failed", sst.switches, sst.rebind_count,
                   sst.fast_handoff_count);
        return -11;
    }

    triangle_out = out;
    g7_agx_log("compute-pass", 19u * 11u, pool.used, pool.cached_used);
    g7_agx_log("combined-pass", sst.switches, sst.rebind_count, sst.fast_handoff_count);
    return 0;
#else
#error "unsupported G7_AGX_MODE"
#endif
}
