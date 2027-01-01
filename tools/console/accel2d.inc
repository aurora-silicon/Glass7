// SPDX-License-Identifier: MIT
// Host macOS Metal 2D/Quad/Blur8 offload backend — 1:1 twin of the native
// G15C compute submitter (firmware/agx/present/g7_2d_submit.c).
//
// Consumes the exact shared accel2d_abi.h wire descriptors, enforces identical
// atomic pre-validation, manages an identical 64 MiB 16 KiB-aligned GPU surface
// cache + 16 MiB scratch staging buffer (MTLStorageModeShared), performs the
// same lazy upload/readback & LRU eviction, and dispatches g7_2d.metal compute
// kernels with explicit RAW/WAW/WAR buffer barriers.

#ifndef G7_CONSOLE_ACCEL2D_INC
#define G7_CONSOLE_ACCEL2D_INC

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "accel2d_abi.h"

#define G72M_PAGE_SIZE  G7_2D_PAGE_SIZE
#define G72M_POOL_PAGES (G7_2D_POOL_BYTES / G72M_PAGE_SIZE)

typedef int (*g7_2d_metal_guest_copy_fn)(void *ctx,
                                         uint32_t seg,
                                         uint32_t vram_or_byte_off,
                                         const uint32_t *pfns,
                                         uint32_t pfn_count,
                                         uint32_t width,
                                         uint32_t height,
                                         uint32_t pitch,
                                         void *gpu_cpu_buf,
                                         uint32_t to_gpu);

struct g7_2d_metal_guest_ops {
    void                     *context;
    g7_2d_metal_guest_copy_fn copy_surface;
};

struct g7_2d_metal_status {
    uint32_t initialized;
    uint32_t closed;
    uint32_t faulted;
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
    uint32_t last_err;
    uint32_t last_seq;
    uint64_t gpu_ns;
};

struct g72m_surface_slot {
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
    uint32_t byte_offset;
    uint32_t pfn_count;
    uint32_t pool_page_start;
    uint32_t pool_page_count;
    uint64_t last_use_seq;
};

struct g72m_surf_meta_check {
    uint32_t surf_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t format;
};

struct g72m_state {
    struct g7_2d_metal_guest_ops guest_ops;
    struct g72m_surface_slot surfaces[G7_2D_MAX_SURFACES];
    struct g72m_surf_meta_check dry_surfs[G7_2D_MAX_SURFACES * 2u];
    uint8_t  pool_page_used[G72M_POOL_PAGES];
    uint32_t pool_pages_used;
    uint64_t lru_clock;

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
    uint32_t last_seq;
    uint64_t gpu_ns;
    uint8_t  initialized;
    uint8_t  closed;
    uint8_t  faulted;
    uint8_t  pad;
};

/* Keep ARC-managed Metal objects separate from memset-zeroed C POD state. */
static id<MTLDevice>               g_2d_mtl_dev;
static id<MTLCommandQueue>         g_2d_mtl_queue;
static id<MTLComputePipelineState> g_2d_mtl_pso_blt;
static id<MTLComputePipelineState> g_2d_mtl_pso_quad;
static id<MTLComputePipelineState> g_2d_mtl_pso_blur8;
static id<MTLBuffer>               g_2d_mtl_pool;
static id<MTLBuffer>               g_2d_mtl_scratch;

static struct g72m_state g_2d_mtl;
static uint32_t g_2d_mtl_pfn_store[G7_2D_MAX_SURFACES][G7_2D_MAX_SURF_PFNS];

static inline uint32_t g72m_fail(uint32_t err)
{
    g_2d_mtl.last_err = err;
    return err;
}

static inline int32_t g72m_i32_max(int32_t a, int32_t b) { return a > b ? a : b; }
static inline int32_t g72m_i32_min(int32_t a, int32_t b) { return a < b ? a : b; }

static inline int32_t g72m_f32_bits_sort_key(uint32_t bits)
{
    if ((bits & UINT32_C(0x80000000)) != 0u)
        return -(int32_t)(bits & UINT32_C(0x7fffffff));
    return (int32_t)bits;
}

static inline int32_t g72m_f32_bits_floor_clamped(uint32_t bits)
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

static inline int32_t g72m_f32_bits_ceil_clamped(uint32_t bits)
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

static inline uint64_t g72m_surf_byte_size(uint32_t height, uint32_t pitch)
{
    return (uint64_t)height * (uint64_t)pitch;
}

static inline uint32_t g72m_surf_gpu_pages(uint32_t height, uint32_t pitch)
{
    uint64_t bytes = g72m_surf_byte_size(height, pitch);
    return (uint32_t)((bytes + G72M_PAGE_SIZE - 1u) / G72M_PAGE_SIZE);
}

static inline NSUInteger g72m_surf_pool_offset(const struct g72m_surface_slot *s)
{
    return (NSUInteger)s->pool_page_start * (NSUInteger)G72M_PAGE_SIZE;
}

static inline uint8_t *g72m_surf_cpu_ptr(const struct g72m_surface_slot *s)
{
    return ((uint8_t *)g_2d_mtl_pool.contents) + g72m_surf_pool_offset(s);
}

static int g72m_find_surface_slot(uint32_t surf_id)
{
    if (surf_id == 0u)
        return -1;
    for (uint32_t i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
        if (g_2d_mtl.surfaces[i].in_use && g_2d_mtl.surfaces[i].surf_id == surf_id)
            return (int)i;
    }
    return -1;
}

static void g72m_pool_mark_pages(uint32_t start, uint32_t count, uint8_t val)
{
    for (uint32_t i = 0u; i < count; ++i)
        g_2d_mtl.pool_page_used[start + i] = val;
    if (val != 0u)
        g_2d_mtl.pool_pages_used += count;
    else
        g_2d_mtl.pool_pages_used -= count;
}

static int g72m_pool_find_run(uint32_t need_pages, uint32_t *start_out)
{
    uint32_t run = 0u;
    uint32_t start = 0u;
    for (uint32_t i = 0u; i < G72M_POOL_PAGES; ++i) {
        if (g_2d_mtl.pool_page_used[i] == 0u) {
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

static uint32_t g72m_readback_surface(uint32_t slot_idx)
{
    struct g72m_surface_slot *s = &g_2d_mtl.surfaces[slot_idx];
    if (!s->in_use || !s->resident || !s->gpu_dirty)
        return G7_2D_OK;

    int rc = g_2d_mtl.guest_ops.copy_surface(g_2d_mtl.guest_ops.context,
                                             s->seg, s->byte_offset,
                                             g_2d_mtl_pfn_store[slot_idx], s->pfn_count,
                                             s->width, s->height, s->pitch,
                                             g72m_surf_cpu_ptr(s), 0u);
    if (rc != 0)
        return g72m_fail(G7_2D_ERR_GUEST_MEM);
    s->gpu_dirty = 0u;
    g_2d_mtl.readbacks++;
    return G7_2D_OK;
}

static uint32_t g72m_upload_surface(uint32_t slot_idx)
{
    struct g72m_surface_slot *s = &g_2d_mtl.surfaces[slot_idx];
    if (!s->in_use || !s->resident)
        return g72m_fail(G7_2D_ERR_STATE);

    int rc = g_2d_mtl.guest_ops.copy_surface(g_2d_mtl.guest_ops.context,
                                             s->seg, s->byte_offset,
                                             g_2d_mtl_pfn_store[slot_idx], s->pfn_count,
                                             s->width, s->height, s->pitch,
                                             g72m_surf_cpu_ptr(s), 1u);
    if (rc != 0)
        return g72m_fail(G7_2D_ERR_GUEST_MEM);
    s->cpu_dirty = 0u;
    s->gpu_dirty = 0u;
    g_2d_mtl.uploads++;
    return G7_2D_OK;
}

static uint32_t g72m_evict_one_lru(void)
{
    int best = -1;
    uint64_t best_seq = UINT64_MAX;

    for (uint32_t i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
        const struct g72m_surface_slot *s = &g_2d_mtl.surfaces[i];
        if (!s->in_use || !s->resident || s->pinned)
            continue;
        if (s->last_use_seq < best_seq) {
            best_seq = s->last_use_seq;
            best = (int)i;
        }
    }
    if (best < 0)
        return g72m_fail(G7_2D_ERR_POOL_FULL);

    if (g_2d_mtl.surfaces[best].gpu_dirty) {
        uint32_t err = g72m_readback_surface((uint32_t)best);
        if (err != G7_2D_OK)
            return err;
    }
    g72m_pool_mark_pages(g_2d_mtl.surfaces[best].pool_page_start,
                         g_2d_mtl.surfaces[best].pool_page_count, 0u);
    g_2d_mtl.surfaces[best].resident = 0u;
    g_2d_mtl.surfaces[best].pool_page_start = 0u;
    g_2d_mtl.surfaces[best].pool_page_count = 0u;
    g_2d_mtl.surfaces[best].cpu_dirty = 1u;
    g_2d_mtl.evictions++;
    return G7_2D_OK;
}

/* Idle-GPU ascending-offset in-place pool compaction (matches g7_2d_submit.c). */
static void g72m_compact_pool(void)
{
    uint8_t order[G7_2D_MAX_SURFACES];
    uint32_t cnt = 0u;
    uint32_t cursor = 0u;
    uint8_t *pool_base = (uint8_t *)g_2d_mtl_pool.contents;

    for (uint32_t i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
        if (g_2d_mtl.surfaces[i].in_use && g_2d_mtl.surfaces[i].resident) {
            uint32_t start = g_2d_mtl.surfaces[i].pool_page_start;
            uint32_t j = cnt;
            while (j > 0u &&
                   g_2d_mtl.surfaces[order[j - 1u]].pool_page_start > start) {
                order[j] = order[j - 1u];
                j--;
            }
            order[j] = (uint8_t)i;
            cnt++;
        }
    }

    for (uint32_t i = 0u; i < cnt; ++i) {
        struct g72m_surface_slot *s = &g_2d_mtl.surfaces[order[i]];
        if (s->pool_page_start > cursor) {
            uint64_t bytes = g72m_surf_byte_size(s->height, s->pitch);
            if (!s->cpu_dirty && bytes > 0u) {
                memmove(pool_base + (size_t)cursor * (size_t)G72M_PAGE_SIZE,
                        pool_base + (size_t)s->pool_page_start * (size_t)G72M_PAGE_SIZE,
                        (size_t)bytes);
            }
            s->pool_page_start = cursor;
        }
        cursor += s->pool_page_count;
    }

    for (uint32_t i = 0u; i < cursor; ++i)
        g_2d_mtl.pool_page_used[i] = 1u;
    for (uint32_t i = cursor; i < G72M_POOL_PAGES; ++i)
        g_2d_mtl.pool_page_used[i] = 0u;
    g_2d_mtl.pool_pages_used = cursor;
}

static uint32_t g72m_count_resident_surfaces(void)
{
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
        if (g_2d_mtl.surfaces[i].in_use && g_2d_mtl.surfaces[i].resident)
            cnt++;
    }
    return cnt;
}

static uint32_t g72m_ensure_resident(uint32_t slot_idx, int need_upload_if_dirty)
{
    struct g72m_surface_slot *s = &g_2d_mtl.surfaces[slot_idx];
    uint32_t need_pages = g72m_surf_gpu_pages(s->height, s->pitch);

    if (!s->resident) {
        uint32_t start = 0u;
        int compacted = 0;
        while (!g72m_pool_find_run(need_pages, &start)) {
            uint32_t free_pages = G72M_POOL_PAGES - g_2d_mtl.pool_pages_used;
            uint32_t compact_thresh = need_pages + (need_pages >> 1u) + 128u;
            /* Avoid thrashing synchronous full-pool memmoves near saturation:
             * only compact proactively when fragmented free space has clear
             * headroom and at least 2 resident surfaces; otherwise evict LRU. */
            if (!compacted &&
                free_pages >= compact_thresh &&
                g72m_count_resident_surfaces() >= 2u) {
                g72m_compact_pool();
                compacted = 1;
                continue;
            }
            {
                uint32_t prev_err = g_2d_mtl.last_err;
                uint32_t err = g72m_evict_one_lru();
                if (err != G7_2D_OK) {
                    /* Last-resort compaction if all remaining surfaces are pinned
                     * but fragmented free pages can still satisfy need_pages. */
                    if (err == G7_2D_ERR_POOL_FULL && !compacted && free_pages >= need_pages) {
                        g_2d_mtl.last_err = prev_err;
                        g72m_compact_pool();
                        compacted = 1;
                        continue;
                    }
                    return err;
                }
                compacted = 0;
            }
        }
        g72m_pool_mark_pages(start, need_pages, 1u);
        s->pool_page_start = start;
        s->pool_page_count = need_pages;
        s->resident = 1u;
        s->cpu_dirty = 1u;
        s->gpu_dirty = 0u;
    }

    s->last_use_seq = ++g_2d_mtl.lru_clock;
    if (need_upload_if_dirty && s->cpu_dirty)
        return g72m_upload_surface(slot_idx);
    return G7_2D_OK;
}

/* ---- Atomic Batch & Op Validation (1:1 identical to g7_2d_submit.c) ----- */

static uint32_t g72m_validate_surf_desc(const G7_2D_SURF_DESC *sd, uint32_t total_bytes)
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
    bytes = g72m_surf_byte_size(sd->height, sd->pitch);
    if (bytes == 0u || bytes > G7_2D_MAX_SURF_BYTES)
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

static const struct g72m_surf_meta_check *g72m_find_dry_surf(uint32_t count, uint32_t surf_id)
{
    if (surf_id == 0u)
        return NULL;
    for (uint32_t i = count; i > 0u; --i) {
        if (g_2d_mtl.dry_surfs[i - 1u].surf_id == surf_id)
            return &g_2d_mtl.dry_surfs[i - 1u];
    }
    return NULL;
}

static inline int g72m_rect_valid_nonempty(const G7_2D_RECT *r)
{
    return r->left < r->right && r->top < r->bottom;
}

static inline int g72m_rect_inside_dims(const G7_2D_RECT *r, uint32_t w, uint32_t h)
{
    return r->left >= 0 && r->top >= 0 &&
           r->right > r->left && r->bottom > r->top &&
           (uint32_t)r->right <= w && (uint32_t)r->bottom <= h;
}

static uint32_t g72m_validate_batch_atomic(const uint8_t *page, uint32_t desc_bytes,
                                           const G7_2D_BATCH **hdr_out)
{
    G7_2D_BATCH hdr;
    uint32_t dry_cnt = 0u;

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

    for (uint32_t i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
        if (g_2d_mtl.surfaces[i].in_use) {
            g_2d_mtl.dry_surfs[dry_cnt++] = (struct g72m_surf_meta_check){
                g_2d_mtl.surfaces[i].surf_id, g_2d_mtl.surfaces[i].width,
                g_2d_mtl.surfaces[i].height, g_2d_mtl.surfaces[i].pitch,
                g_2d_mtl.surfaces[i].format};
        }
    }
    {
        uint32_t new_ids = 0u;
        uint32_t existing_used = dry_cnt;
        for (uint32_t i = 0u; i < hdr.surf_count; ++i) {
            G7_2D_SURF_DESC sd;
            memcpy(&sd, page + hdr.surf_offset + i * sizeof(G7_2D_SURF_DESC), sizeof(sd));
            uint32_t err = g72m_validate_surf_desc(&sd, hdr.total_bytes);
            if (err != G7_2D_OK)
                return err;
            if (g72m_find_dry_surf(dry_cnt, sd.surf_id) == NULL)
                new_ids++;
            g_2d_mtl.dry_surfs[dry_cnt++] = (struct g72m_surf_meta_check){
                sd.surf_id, sd.width, sd.height, sd.pitch, sd.format};
        }
        if (existing_used + new_ids > G7_2D_MAX_SURFACES)
            return G7_2D_ERR_SURFACE;
    }

    {
        uint32_t off = 0u;
        for (uint32_t i = 0u; i < hdr.op_count; ++i) {
            G7_2D_OP_HDR oh;
            const struct g72m_surf_meta_check *dst_s;
            const struct g72m_surf_meta_check *src_s;

            if (hdr.op_bytes - off < sizeof(G7_2D_OP_HDR))
                return G7_2D_ERR_OP;
            memcpy(&oh, page + hdr.op_offset + off, sizeof(oh));
            if (oh.size_bytes < sizeof(G7_2D_OP_HDR) ||
                (oh.size_bytes & 15u) != 0u ||
                oh.size_bytes > hdr.op_bytes - off)
                return G7_2D_ERR_OP;

            dst_s = g72m_find_dry_surf(dry_cnt, oh.dst_surf_id);
            if (dst_s == NULL)
                return G7_2D_ERR_UNKNOWN_SURF;

            if (oh.opcode == G7_2D_OP_BLT) {
                G7_2D_CMD_BLT cmd;
                if (oh.size_bytes != sizeof(cmd) ||
                    (oh.flags & ~G7_2D_BLT_FLAGS_VALID) != 0u)
                    return G7_2D_ERR_OP;
                memcpy(&cmd, page + hdr.op_offset + off, sizeof(cmd));
                src_s = g72m_find_dry_surf(dry_cnt, oh.src_surf_id);
                if (src_s == NULL)
                    return G7_2D_ERR_UNKNOWN_SURF;
                if (!g72m_rect_inside_dims(&cmd.src_rect, src_s->width, src_s->height) ||
                    !g72m_rect_inside_dims(&cmd.dst_rect, dst_s->width, dst_s->height) ||
                    !g72m_rect_valid_nonempty(&cmd.clip_rect))
                    return G7_2D_ERR_BOUNDS;
                uint64_t sw = (uint64_t)(uint32_t)(cmd.src_rect.right - cmd.src_rect.left);
                uint64_t sh = (uint64_t)(uint32_t)(cmd.src_rect.bottom - cmd.src_rect.top);
                if (oh.src_surf_id == oh.dst_surf_id &&
                    sw * sh * 4u > G7_2D_SCRATCH_BYTES)
                    return G7_2D_ERR_SCRATCH_FULL;
            } else if (oh.opcode == G7_2D_OP_QUAD2D) {
                G7_2D_CMD_QUAD2D cmd;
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
                for (uint32_t k = 0u; k < 4u; ++k) {
                    if (cmd.mul_rgba[k] > 256u)
                        return G7_2D_ERR_OP;
                    if (!g7_2d_f32_bits_finite(cmd.v0_bits[k]) ||
                        !g7_2d_f32_bits_finite(cmd.v1_bits[k]) ||
                        !g7_2d_f32_bits_finite(cmd.v2_bits[k]))
                        return G7_2D_ERR_FLOAT;
                }
                if (!g72m_rect_valid_nonempty(&cmd.clip_rect))
                    return G7_2D_ERR_BOUNDS;
                if (cmd.mode != G7_2D_QUAD_MODE_SOLID) {
                    src_s = g72m_find_dry_surf(dry_cnt, oh.src_surf_id);
                    if (src_s == NULL)
                        return G7_2D_ERR_UNKNOWN_SURF;
                    if (oh.src_surf_id == oh.dst_surf_id &&
                        g72m_surf_byte_size(src_s->height, src_s->pitch) > G7_2D_SCRATCH_BYTES)
                        return G7_2D_ERR_SCRATCH_FULL;
                }
            } else if (oh.opcode == G7_2D_OP_BLUR8) {
                G7_2D_CMD_BLUR8 cmd;
                if (oh.size_bytes != sizeof(cmd) ||
                    (oh.flags & ~G7_2D_BLUR_FLAGS_VALID) != 0u)
                    return G7_2D_ERR_OP;
                memcpy(&cmd, page + hdr.op_offset + off, sizeof(cmd));
                src_s = g72m_find_dry_surf(dry_cnt, oh.src_surf_id);
                if (src_s == NULL)
                    return G7_2D_ERR_UNKNOWN_SURF;
                if (cmd.blend > G7_2D_BLEND_STRAIGHT ||
                    cmd.force_a < -1 || cmd.force_a > 255 ||
                    cmd.pad[0] != 0u || cmd.pad[1] != 0u || cmd.pad[2] != 0u ||
                    cmd.reserved[0] != 0u || cmd.reserved[1] != 0u || cmd.reserved[2] != 0u)
                    return G7_2D_ERR_OP;
                if (!g72m_rect_valid_nonempty(&cmd.dst_rect) ||
                    !g72m_rect_valid_nonempty(&cmd.clip_rect))
                    return G7_2D_ERR_BOUNDS;
                if (!g7_2d_f32_bits_finite(cmd.uv_base_bits[0]) ||
                    !g7_2d_f32_bits_finite(cmd.uv_base_bits[1]) ||
                    !g7_2d_f32_bits_finite(cmd.du_dx_bits) ||
                    !g7_2d_f32_bits_finite(cmd.dv_dy_bits) ||
                    !g7_2d_f32_bits_finite(cmd.du_dy_bits) ||
                    !g7_2d_f32_bits_finite(cmd.dv_dx_bits))
                    return G7_2D_ERR_FLOAT;
                for (uint32_t t = 0u; t < 8u; ++t) {
                    if (!g7_2d_f32_bits_finite(cmd.tap_du_bits[t]) ||
                        !g7_2d_f32_bits_finite(cmd.tap_dv_bits[t]))
                        return G7_2D_ERR_FLOAT;
                    for (uint32_t c = 0u; c < 4u; ++c) {
                        if (!g7_2d_f32_bits_finite(cmd.tap_weight_bits[t][c]))
                            return G7_2D_ERR_FLOAT;
                    }
                }
                for (uint32_t c = 0u; c < 4u; ++c) {
                    if (!g7_2d_f32_bits_finite(cmd.const_add_bits[c]))
                        return G7_2D_ERR_FLOAT;
                }
                if (oh.src_surf_id == oh.dst_surf_id &&
                    g72m_surf_byte_size(src_s->height, src_s->pitch) > G7_2D_SCRATCH_BYTES)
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

static uint32_t g72m_register_surfaces_from_batch(const uint8_t *page, const G7_2D_BATCH *hdr)
{
    for (uint32_t i = 0u; i < hdr->surf_count; ++i) {
        G7_2D_SURF_DESC sd;
        int slot;
        struct g72m_surface_slot *s;
        uint32_t new_byte_off;
        int same_geom = 0;

        memcpy(&sd, page + hdr->surf_offset + i * sizeof(G7_2D_SURF_DESC), sizeof(sd));
        new_byte_off = (sd.seg == G7_2D_SEG_VRAM) ? sd.pfn_offset : sd.byte_offset;
        slot = g72m_find_surface_slot(sd.surf_id);

        if (slot < 0) {
            for (uint32_t k = 0u; k < G7_2D_MAX_SURFACES; ++k) {
                if (!g_2d_mtl.surfaces[k].in_use) {
                    slot = (int)k;
                    break;
                }
            }
            if (slot < 0)
                return g72m_fail(G7_2D_ERR_SURFACE);
            memset(&g_2d_mtl.surfaces[slot], 0, sizeof(g_2d_mtl.surfaces[slot]));
            g_2d_mtl.surfaces[slot].in_use = 1u;
            g_2d_mtl.surfaces[slot].surf_id = sd.surf_id;
            g_2d_mtl.surfaces[slot].cpu_dirty = 1u;
        } else {
            s = &g_2d_mtl.surfaces[slot];
            if (s->width == sd.width && s->height == sd.height &&
                s->pitch == sd.pitch && s->seg == sd.seg &&
                s->byte_offset == new_byte_off &&
                s->pfn_count == (sd.seg == G7_2D_SEG_APERTURE ? sd.pfn_count : 0u)) {
                same_geom = 1;
                if (sd.seg == G7_2D_SEG_APERTURE && sd.pfn_count > 0u) {
                    if (memcmp(g_2d_mtl_pfn_store[slot],
                               page + sd.pfn_offset,
                               (size_t)sd.pfn_count * 4u) != 0)
                        same_geom = 0;
                }
            }
            if (!same_geom && s->resident) {
                g72m_pool_mark_pages(s->pool_page_start, s->pool_page_count, 0u);
                s->resident = 0u;
                s->pool_page_start = 0u;
                s->pool_page_count = 0u;
                s->gpu_dirty = 0u;
                s->cpu_dirty = 1u;
            }
        }

        s = &g_2d_mtl.surfaces[slot];
        s->width = sd.width;
        s->height = sd.height;
        s->pitch = sd.pitch;
        s->format = sd.format;
        s->seg = sd.seg;
        s->byte_offset = new_byte_off;
        if (sd.seg == G7_2D_SEG_APERTURE) {
            s->pfn_count = sd.pfn_count;
            if (sd.pfn_count > 0u) {
                memcpy(g_2d_mtl_pfn_store[slot], page + sd.pfn_offset,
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

static void g72m_unpin_all(void)
{
    for (uint32_t i = 0u; i < G7_2D_MAX_SURFACES; ++i)
        g_2d_mtl.surfaces[i].pinned = 0u;
}

struct g72m_enc_tracker {
    uint32_t dispatch_count;
    uint32_t barrier_count;
    uint32_t staging_count;
    uint64_t read_mask;
    uint64_t write_mask;
    uint8_t  scratch_read;
    uint8_t  scratch_written;
    uint8_t  since_barrier;
};

static uint32_t g72m_emit_dispatch(id<MTLComputeCommandEncoder> enc,
                                   struct g72m_enc_tracker *tr,
                                   id<MTLComputePipelineState> pso,
                                   const void *gpu_desc, NSUInteger desc_bytes,
                                   uint32_t disp_w, uint32_t disp_h,
                                   int has_src, int src_slot, int src_is_scratch,
                                   int dst_slot, int dst_is_scratch)
{
    uint64_t src_bit = (has_src && !src_is_scratch && src_slot >= 0)
                           ? (UINT64_C(1) << (uint32_t)src_slot) : 0u;
    uint64_t dst_bit = (!dst_is_scratch && dst_slot >= 0)
                           ? (UINT64_C(1) << (uint32_t)dst_slot) : 0u;
    int hazard = 0;

    if (tr->dispatch_count >= G7_2D_MAX_DISPATCHES)
        return G7_2D_ERR_CDM_OVERFLOW;

    if (tr->since_barrier) {
        if ((src_bit != 0u && (tr->write_mask & src_bit) != 0u) ||
            (src_is_scratch && tr->scratch_written))
            hazard = 1;
        if ((dst_bit != 0u && (tr->write_mask & dst_bit) != 0u) ||
            (dst_is_scratch && tr->scratch_written))
            hazard = 1;
        if ((dst_bit != 0u && (tr->read_mask & dst_bit) != 0u) ||
            (dst_is_scratch && tr->scratch_read))
            hazard = 1;
    }
    if (hazard) {
        [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
        tr->barrier_count++;
        tr->read_mask = 0u;
        tr->write_mask = 0u;
        tr->scratch_read = 0u;
        tr->scratch_written = 0u;
        tr->since_barrier = 0u;
    }

    id<MTLBuffer> src_buf;
    NSUInteger src_off;
    if (src_is_scratch) {
        src_buf = g_2d_mtl_scratch;
        src_off = 0;
    } else if (has_src && src_slot >= 0) {
        src_buf = g_2d_mtl_pool;
        src_off = g72m_surf_pool_offset(&g_2d_mtl.surfaces[src_slot]);
    } else {
        /* SOLID mode: bind dst buffer at valid offset so buffer(0) is valid. */
        src_buf = g_2d_mtl_pool;
        src_off = g72m_surf_pool_offset(&g_2d_mtl.surfaces[dst_slot]);
    }

    id<MTLBuffer> dst_buf = dst_is_scratch ? g_2d_mtl_scratch : g_2d_mtl_pool;
    NSUInteger dst_off = dst_is_scratch ? 0 : g72m_surf_pool_offset(&g_2d_mtl.surfaces[dst_slot]);

    [enc setComputePipelineState:pso];
    [enc setBuffer:src_buf offset:src_off atIndex:0];
    [enc setBuffer:dst_buf offset:dst_off atIndex:1];
    [enc setBytes:gpu_desc length:desc_bytes atIndex:2];
    [enc dispatchThreadgroups:MTLSizeMake((disp_w + G7_2D_LOCAL_SIZE_X - 1u) / G7_2D_LOCAL_SIZE_X,
                                          (disp_h + G7_2D_LOCAL_SIZE_Y - 1u) / G7_2D_LOCAL_SIZE_Y,
                                          1)
        threadsPerThreadgroup:MTLSizeMake(G7_2D_LOCAL_SIZE_X, G7_2D_LOCAL_SIZE_Y, 1)];

    tr->dispatch_count++;
    tr->read_mask |= src_bit;
    tr->write_mask |= dst_bit;
    if (src_is_scratch) tr->scratch_read = 1u;
    if (dst_is_scratch) tr->scratch_written = 1u;
    tr->since_barrier = 1u;
    return G7_2D_OK;
}

static uint32_t g72m_emit_staging_copy(id<MTLComputeCommandEncoder> enc,
                                       struct g72m_enc_tracker *tr,
                                       int src_slot,
                                       int32_t sx0, int32_t sy0,
                                       uint32_t sw, uint32_t sh)
{
    const struct g72m_surface_slot *s = &g_2d_mtl.surfaces[src_slot];
    G7_2D_GPU_BLT_DESC gd;

    memset(&gd, 0, sizeof(gd));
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

    tr->staging_count++;
    return g72m_emit_dispatch(enc, tr, g_2d_mtl_pso_blt, &gd, sizeof(gd),
                              sw, sh, 1, src_slot, 0, -1, 1);
}

/* ---- Public Host Metal 2D Engine API ------------------------------------ */

static uint32_t g7_2d_metal_open(id<MTLDevice> dev,
                                 id<MTLCommandQueue> q,
                                 NSString *shader_path,
                                 const struct g7_2d_metal_guest_ops *guest_ops)
{
    @autoreleasepool {
        if (g_2d_mtl.initialized || g_2d_mtl.faulted)
            return g72m_fail(G7_2D_ERR_STATE);
        if (guest_ops == NULL || guest_ops->copy_surface == NULL)
            return g72m_fail(G7_2D_ERR_ARGUMENT);

        memset(&g_2d_mtl, 0, sizeof(g_2d_mtl));
        memset(g_2d_mtl_pfn_store, 0, sizeof(g_2d_mtl_pfn_store));
        g_2d_mtl.guest_ops = *guest_ops;

        g_2d_mtl_dev = dev ? dev : MTLCreateSystemDefaultDevice();
        if (!g_2d_mtl_dev)
            return g72m_fail(G7_2D_ERR_GPU_FAULT);
        g_2d_mtl_queue = q ? q : [g_2d_mtl_dev newCommandQueue];
        if (!g_2d_mtl_queue)
            return g72m_fail(G7_2D_ERR_GPU_FAULT);

        NSString *path = shader_path ? shader_path : @"g7_2d.metal";
        NSError *error = nil;
        NSString *src = [NSString stringWithContentsOfFile:path
                                                  encoding:NSUTF8StringEncoding
                                                     error:&error];
        if (!src) {
            fprintf(stderr, "[G72D-METAL] failed to read %s: %s\n",
                    path.UTF8String,
                    error ? error.localizedDescription.UTF8String : "unknown");
            return g72m_fail(G7_2D_ERR_STATE);
        }

        MTLCompileOptions *opts = [MTLCompileOptions new];
#if defined(__MAC_15_0)
        if (@available(macOS 15.0, *)) {
            opts.mathMode = MTLMathModeSafe;
        }
#else
        opts.fastMathEnabled = NO;
#endif
        id<MTLLibrary> lib = [g_2d_mtl_dev newLibraryWithSource:src options:opts error:&error];
        if (!lib) {
            fprintf(stderr, "[G72D-METAL] shader compile failed: %s\n",
                    error ? error.localizedDescription.UTF8String : "unknown");
            return g72m_fail(G7_2D_ERR_GPU_FAULT);
        }

        id<MTLFunction> fn_blt   = [lib newFunctionWithName:@"g7_2d_blt"];
        id<MTLFunction> fn_quad  = [lib newFunctionWithName:@"g7_2d_quad"];
        id<MTLFunction> fn_blur8 = [lib newFunctionWithName:@"g7_2d_blur8"];
        if (!fn_blt || !fn_quad || !fn_blur8)
            return g72m_fail(G7_2D_ERR_GPU_FAULT);

        g_2d_mtl_pso_blt   = [g_2d_mtl_dev newComputePipelineStateWithFunction:fn_blt   error:&error];
        g_2d_mtl_pso_quad  = [g_2d_mtl_dev newComputePipelineStateWithFunction:fn_quad  error:&error];
        g_2d_mtl_pso_blur8 = [g_2d_mtl_dev newComputePipelineStateWithFunction:fn_blur8 error:&error];
        if (!g_2d_mtl_pso_blt || !g_2d_mtl_pso_quad || !g_2d_mtl_pso_blur8 ||
            g_2d_mtl_pso_blt.maxTotalThreadsPerThreadgroup < 64u ||
            g_2d_mtl_pso_quad.maxTotalThreadsPerThreadgroup < 64u ||
            g_2d_mtl_pso_blur8.maxTotalThreadsPerThreadgroup < 64u) {
            return g72m_fail(G7_2D_ERR_GPU_FAULT);
        }

        g_2d_mtl_pool = [g_2d_mtl_dev newBufferWithLength:G7_2D_POOL_BYTES
                                                  options:MTLResourceStorageModeShared];
        g_2d_mtl_scratch = [g_2d_mtl_dev newBufferWithLength:G7_2D_SCRATCH_BYTES
                                                     options:MTLResourceStorageModeShared];
        if (!g_2d_mtl_pool || !g_2d_mtl_scratch)
            return g72m_fail(G7_2D_ERR_GPU_FAULT);

        memset(g_2d_mtl_pool.contents, 0, G7_2D_POOL_BYTES);
        memset(g_2d_mtl_scratch.contents, 0, G7_2D_SCRATCH_BYTES);

        g_2d_mtl.initialized = 1u;
        g_2d_mtl.closed = 0u;
        g_2d_mtl.last_err = G7_2D_OK;
        return G7_2D_OK;
    }
}

static uint32_t g7_2d_metal_submit_batch(const void *desc_page, uint32_t desc_bytes)
{
    @autoreleasepool {
        const uint8_t *page = (const uint8_t *)desc_page;
        const G7_2D_BATCH *hdr = NULL;
        uint64_t touched_dst_mask = 0u;
        uint32_t err;

        if (g_2d_mtl.faulted)
            return g72m_fail(G7_2D_ERR_GPU_FAULT);
        if (!g_2d_mtl.initialized || g_2d_mtl.closed)
            return g72m_fail(G7_2D_ERR_STATE);

        /* 1. Atomic pre-validation before touching any surface or GPU state. */
        err = g72m_validate_batch_atomic(page, desc_bytes, &hdr);
        if (err != G7_2D_OK)
            return g72m_fail(err);

        /* 2. Register surfaces and pin referenced slots. */
        err = g72m_register_surfaces_from_batch(page, hdr);
        if (err != G7_2D_OK)
            return err;

        if (hdr->op_count == 0u) {
            g_2d_mtl.last_seq = hdr->seq;
            g_2d_mtl.last_err = G7_2D_OK;
            return G7_2D_OK;
        }

        {
            uint32_t off = 0u;
            for (uint32_t i = 0u; i < hdr->op_count; ++i) {
                G7_2D_OP_HDR oh;
                memcpy(&oh, page + hdr->op_offset + off, sizeof(oh));
                int ds = g72m_find_surface_slot(oh.dst_surf_id);
                if (ds >= 0) {
                    g_2d_mtl.surfaces[ds].pinned = 1u;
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
                        int ss = g72m_find_surface_slot(oh.src_surf_id);
                        if (ss >= 0)
                            g_2d_mtl.surfaces[ss].pinned = 1u;
                    }
                }
                off += oh.size_bytes;
            }
        }

        for (uint32_t i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
            if (g_2d_mtl.surfaces[i].in_use && g_2d_mtl.surfaces[i].pinned) {
                err = g72m_ensure_resident(i, 1);
                if (err != G7_2D_OK) {
                    g72m_unpin_all();
                    return err;
                }
            }
        }

        /* 3. Encode Metal compute dispatches into a single command buffer. */
        id<MTLCommandBuffer> cmd = [g_2d_mtl_queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        if (!cmd || !enc) {
            g72m_unpin_all();
            g_2d_mtl.faulted = 1u;
            g_2d_mtl.faults++;
            return g72m_fail(G7_2D_ERR_GPU_FAULT);
        }

        struct g72m_enc_tracker tr;
        memset(&tr, 0, sizeof(tr));
        uint32_t batch_blt = 0u, batch_quad = 0u, batch_blur = 0u;

        uint32_t off = 0u;
        for (uint32_t i = 0u; i < hdr->op_count; ++i) {
            G7_2D_OP_HDR oh;
            memcpy(&oh, page + hdr->op_offset + off, sizeof(oh));
            int dst_slot = g72m_find_surface_slot(oh.dst_surf_id);
            if (dst_slot < 0) {
                [enc endEncoding];
                g72m_unpin_all();
                return g72m_fail(G7_2D_ERR_UNKNOWN_SURF);
            }

            if (oh.opcode == G7_2D_OP_BLT) {
                batch_blt++;
                G7_2D_CMD_BLT op;
                memcpy(&op, page + hdr->op_offset + off, sizeof(op));
                int src_slot = g72m_find_surface_slot(oh.src_surf_id);
                if (src_slot < 0) {
                    [enc endEncoding];
                    g72m_unpin_all();
                    return g72m_fail(G7_2D_ERR_UNKNOWN_SURF);
                }
                const struct g72m_surface_slot *src_s = &g_2d_mtl.surfaces[src_slot];
                const struct g72m_surface_slot *dst_s = &g_2d_mtl.surfaces[dst_slot];

                int32_t cx0 = g72m_i32_max(op.dst_rect.left, g72m_i32_max(op.clip_rect.left, 0));
                int32_t cy0 = g72m_i32_max(op.dst_rect.top,  g72m_i32_max(op.clip_rect.top,  0));
                int32_t cx1 = g72m_i32_min(op.dst_rect.right,  g72m_i32_min(op.clip_rect.right,  (int32_t)dst_s->width));
                int32_t cy1 = g72m_i32_min(op.dst_rect.bottom, g72m_i32_min(op.clip_rect.bottom, (int32_t)dst_s->height));

                if (cx0 < cx1 && cy0 < cy1) {
                    uint32_t sw = (uint32_t)(op.src_rect.right - op.src_rect.left);
                    uint32_t sh = (uint32_t)(op.src_rect.bottom - op.src_rect.top);
                    uint32_t dw = (uint32_t)(op.dst_rect.right - op.dst_rect.left);
                    uint32_t dh = (uint32_t)(op.dst_rect.bottom - op.dst_rect.top);
                    G7_2D_GPU_BLT_DESC gd;
                    int use_scratch = 0;

                    memset(&gd, 0, sizeof(gd));
                    if (src_slot == dst_slot) {
                        err = g72m_emit_staging_copy(enc, &tr, src_slot,
                                                     op.src_rect.left, op.src_rect.top,
                                                     sw, sh);
                        if (err != G7_2D_OK) {
                            [enc endEncoding];
                            g72m_unpin_all();
                            return g72m_fail(err);
                        }
                        use_scratch = 1;
                        gd.src_w = sw;
                        gd.src_h = sh;
                        gd.src_pitch_px = sw;
                        gd.src_x0 = 0;
                        gd.src_y0 = 0;
                    } else {
                        gd.src_w = src_s->width;
                        gd.src_h = src_s->height;
                        gd.src_pitch_px = src_s->pitch >> 2;
                        gd.src_x0 = op.src_rect.left;
                        gd.src_y0 = op.src_rect.top;
                    }
                    gd.dst_w = dst_s->width;
                    gd.dst_h = dst_s->height;
                    gd.dst_pitch_px = dst_s->pitch >> 2;
                    gd.clip_x0 = cx0;
                    gd.clip_y0 = cy0;
                    gd.disp_w = (uint32_t)(cx1 - cx0);
                    gd.disp_h = (uint32_t)(cy1 - cy0);
                    gd.dst_x0 = op.dst_rect.left;
                    gd.dst_y0 = op.dst_rect.top;
                    gd.sw = sw;
                    gd.sh = sh;
                    gd.dw = dw;
                    gd.dh = dh;
                    gd.flags = op.hdr.flags;

                    err = g72m_emit_dispatch(enc, &tr, g_2d_mtl_pso_blt, &gd, sizeof(gd),
                                             gd.disp_w, gd.disp_h,
                                             1, use_scratch ? -1 : src_slot, use_scratch,
                                             dst_slot, 0);
                    if (err != G7_2D_OK) {
                        [enc endEncoding];
                        g72m_unpin_all();
                        return g72m_fail(err);
                    }
                    g_2d_mtl.surfaces[dst_slot].gpu_dirty = 1u;
                }
            } else if (oh.opcode == G7_2D_OP_QUAD2D) {
                batch_quad++;
                G7_2D_CMD_QUAD2D op;
                memcpy(&op, page + hdr->op_offset + off, sizeof(op));
                const struct g72m_surface_slot *dst_s = &g_2d_mtl.surfaces[dst_slot];
                const struct g72m_surface_slot *src_s = NULL;
                int src_slot = -1;
                int has_src = 0;

                if (op.mode != G7_2D_QUAD_MODE_SOLID) {
                    src_slot = g72m_find_surface_slot(oh.src_surf_id);
                    if (src_slot < 0) {
                        [enc endEncoding];
                        g72m_unpin_all();
                        return g72m_fail(G7_2D_ERR_UNKNOWN_SURF);
                    }
                    src_s = &g_2d_mtl.surfaces[src_slot];
                    has_src = 1;
                }

                int32_t bx0, by0, bx1, by1;
                if ((op.hdr.flags & G7_2D_QUAD_IS_RECT) != 0u) {
                    if (g72m_f32_bits_sort_key(op.v1_bits[0]) <= g72m_f32_bits_sort_key(op.v0_bits[0]) ||
                        g72m_f32_bits_sort_key(op.v2_bits[1]) <= g72m_f32_bits_sort_key(op.v0_bits[1])) {
                        off += oh.size_bytes;
                        continue;
                    }
                    bx0 = g72m_f32_bits_floor_clamped(op.v0_bits[0]);
                    by0 = g72m_f32_bits_floor_clamped(op.v0_bits[1]);
                    bx1 = g72m_f32_bits_ceil_clamped(op.v1_bits[0]) + 1;
                    by1 = g72m_f32_bits_ceil_clamped(op.v2_bits[1]) + 1;
                } else {
                    int32_t fx0 = g72m_f32_bits_floor_clamped(op.v0_bits[0]);
                    int32_t fx1 = g72m_f32_bits_floor_clamped(op.v1_bits[0]);
                    int32_t fx2 = g72m_f32_bits_floor_clamped(op.v2_bits[0]);
                    int32_t fy0 = g72m_f32_bits_floor_clamped(op.v0_bits[1]);
                    int32_t fy1 = g72m_f32_bits_floor_clamped(op.v1_bits[1]);
                    int32_t fy2 = g72m_f32_bits_floor_clamped(op.v2_bits[1]);
                    int32_t cx_0 = g72m_f32_bits_ceil_clamped(op.v0_bits[0]);
                    int32_t cx_1 = g72m_f32_bits_ceil_clamped(op.v1_bits[0]);
                    int32_t cx_2 = g72m_f32_bits_ceil_clamped(op.v2_bits[0]);
                    int32_t cy_0 = g72m_f32_bits_ceil_clamped(op.v0_bits[1]);
                    int32_t cy_1 = g72m_f32_bits_ceil_clamped(op.v1_bits[1]);
                    int32_t cy_2 = g72m_f32_bits_ceil_clamped(op.v2_bits[1]);
                    bx0 = g72m_i32_min(fx0, g72m_i32_min(fx1, fx2));
                    by0 = g72m_i32_min(fy0, g72m_i32_min(fy1, fy2));
                    bx1 = g72m_i32_max(cx_0, g72m_i32_max(cx_1, cx_2)) + 1;
                    by1 = g72m_i32_max(cy_0, g72m_i32_max(cy_1, cy_2)) + 1;
                }

                int32_t cx0 = g72m_i32_max(bx0, g72m_i32_max(op.clip_rect.left, 0));
                int32_t cy0 = g72m_i32_max(by0, g72m_i32_max(op.clip_rect.top,  0));
                int32_t cx1 = g72m_i32_min(bx1, g72m_i32_min(op.clip_rect.right,  (int32_t)dst_s->width));
                int32_t cy1 = g72m_i32_min(by1, g72m_i32_min(op.clip_rect.bottom, (int32_t)dst_s->height));

                if (cx0 < cx1 && cy0 < cy1) {
                    G7_2D_GPU_QUAD_DESC gd;
                    int use_scratch = 0;
                    memset(&gd, 0, sizeof(gd));

                    if (has_src && src_slot == dst_slot) {
                        err = g72m_emit_staging_copy(enc, &tr, src_slot,
                                                     0, 0, src_s->width, src_s->height);
                        if (err != G7_2D_OK) {
                            [enc endEncoding];
                            g72m_unpin_all();
                            return g72m_fail(err);
                        }
                        use_scratch = 1;
                        gd.src_w = src_s->width;
                        gd.src_h = src_s->height;
                        gd.src_pitch_px = src_s->width;
                    } else if (has_src) {
                        gd.src_w = src_s->width;
                        gd.src_h = src_s->height;
                        gd.src_pitch_px = src_s->pitch >> 2;
                    } else {
                        gd.src_w = dst_s->width;
                        gd.src_h = dst_s->height;
                        gd.src_pitch_px = dst_s->pitch >> 2;
                    }
                    gd.dst_w = dst_s->width;
                    gd.dst_h = dst_s->height;
                    gd.dst_pitch_px = dst_s->pitch >> 2;
                    gd.clip_x0 = cx0;
                    gd.clip_y0 = cy0;
                    gd.disp_w = (uint32_t)(cx1 - cx0);
                    gd.disp_h = (uint32_t)(cy1 - cy0);
                    for (uint32_t k = 0u; k < 4u; ++k) {
                        gd.v0_bits[k] = op.v0_bits[k];
                        gd.v1_bits[k] = op.v1_bits[k];
                        gd.v2_bits[k] = op.v2_bits[k];
                    }
                    gd.const_argb = op.const_argb;
                    gd.border_argb = op.border_argb;
                    gd.flags = op.hdr.flags;
                    gd.mode_pack = g7_2d_quad_pack_mode(op.mode, op.filter, op.addr_u, op.addr_v);
                    gd.mr = op.mul_rgba[0];
                    gd.mg = op.mul_rgba[1];
                    gd.mb = op.mul_rgba[2];
                    gd.ma = op.mul_rgba[3];
                    gd.force_a = op.force_a;
                    gd.blend = op.blend;

                    err = g72m_emit_dispatch(enc, &tr, g_2d_mtl_pso_quad, &gd, sizeof(gd),
                                             gd.disp_w, gd.disp_h,
                                             has_src, use_scratch ? -1 : src_slot, use_scratch,
                                             dst_slot, 0);
                    if (err != G7_2D_OK) {
                        [enc endEncoding];
                        g72m_unpin_all();
                        return g72m_fail(err);
                    }
                    g_2d_mtl.surfaces[dst_slot].gpu_dirty = 1u;
                }
            } else if (oh.opcode == G7_2D_OP_BLUR8) {
                batch_blur++;
                G7_2D_CMD_BLUR8 op;
                memcpy(&op, page + hdr->op_offset + off, sizeof(op));
                int src_slot = g72m_find_surface_slot(oh.src_surf_id);
                if (src_slot < 0) {
                    [enc endEncoding];
                    g72m_unpin_all();
                    return g72m_fail(G7_2D_ERR_UNKNOWN_SURF);
                }
                const struct g72m_surface_slot *src_s = &g_2d_mtl.surfaces[src_slot];
                const struct g72m_surface_slot *dst_s = &g_2d_mtl.surfaces[dst_slot];

                int32_t cx0 = g72m_i32_max(op.dst_rect.left, g72m_i32_max(op.clip_rect.left, 0));
                int32_t cy0 = g72m_i32_max(op.dst_rect.top,  g72m_i32_max(op.clip_rect.top,  0));
                int32_t cx1 = g72m_i32_min(op.dst_rect.right,  g72m_i32_min(op.clip_rect.right,  (int32_t)dst_s->width));
                int32_t cy1 = g72m_i32_min(op.dst_rect.bottom, g72m_i32_min(op.clip_rect.bottom, (int32_t)dst_s->height));

                if (cx0 < cx1 && cy0 < cy1) {
                    G7_2D_GPU_BLUR8_DESC gd;
                    int use_scratch = 0;
                    memset(&gd, 0, sizeof(gd));

                    if (src_slot == dst_slot) {
                        err = g72m_emit_staging_copy(enc, &tr, src_slot,
                                                     0, 0, src_s->width, src_s->height);
                        if (err != G7_2D_OK) {
                            [enc endEncoding];
                            g72m_unpin_all();
                            return g72m_fail(err);
                        }
                        use_scratch = 1;
                        gd.src_w = src_s->width;
                        gd.src_h = src_s->height;
                        gd.src_pitch_px = src_s->width;
                    } else {
                        gd.src_w = src_s->width;
                        gd.src_h = src_s->height;
                        gd.src_pitch_px = src_s->pitch >> 2;
                    }
                    gd.dst_w = dst_s->width;
                    gd.dst_h = dst_s->height;
                    gd.dst_pitch_px = dst_s->pitch >> 2;
                    gd.clip_x0 = cx0;
                    gd.clip_y0 = cy0;
                    gd.disp_w = (uint32_t)(cx1 - cx0);
                    gd.disp_h = (uint32_t)(cy1 - cy0);
                    gd.dst_x0 = op.dst_rect.left;
                    gd.dst_y0 = op.dst_rect.top;
                    gd.flags = op.hdr.flags;
                    gd.border_argb = op.border_argb;
                    gd.force_a = op.force_a;
                    gd.blend = op.blend;
                    gd.uv_base_bits[0] = op.uv_base_bits[0];
                    gd.uv_base_bits[1] = op.uv_base_bits[1];
                    gd.du_dx_bits = op.du_dx_bits;
                    gd.dv_dy_bits = op.dv_dy_bits;
                    gd.du_dy_bits = op.du_dy_bits;
                    gd.dv_dx_bits = op.dv_dx_bits;
                    memcpy(gd.tap_du_bits, op.tap_du_bits, sizeof(gd.tap_du_bits));
                    memcpy(gd.tap_dv_bits, op.tap_dv_bits, sizeof(gd.tap_dv_bits));
                    memcpy(gd.tap_weight_bits, op.tap_weight_bits, sizeof(gd.tap_weight_bits));
                    memcpy(gd.const_add_bits, op.const_add_bits, sizeof(gd.const_add_bits));

                    err = g72m_emit_dispatch(enc, &tr, g_2d_mtl_pso_blur8, &gd, sizeof(gd),
                                             gd.disp_w, gd.disp_h,
                                             1, use_scratch ? -1 : src_slot, use_scratch,
                                             dst_slot, 0);
                    if (err != G7_2D_OK) {
                        [enc endEncoding];
                        g72m_unpin_all();
                        return g72m_fail(err);
                    }
                    g_2d_mtl.surfaces[dst_slot].gpu_dirty = 1u;
                }
            }

            off += oh.size_bytes;
        }

        [enc endEncoding];

        if (tr.dispatch_count > 0u) {
            [cmd commit];
            [cmd waitUntilCompleted];
            if (cmd.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[G72D-METAL] command buffer failed status=%ld err=%s\n",
                        (long)cmd.status,
                        cmd.error ? cmd.error.localizedDescription.UTF8String : "none");
                g72m_unpin_all();
                g_2d_mtl.faulted = 1u;
                g_2d_mtl.faults++;
                return g72m_fail(G7_2D_ERR_GPU_FAULT);
            }
            if (cmd.GPUEndTime > cmd.GPUStartTime)
                g_2d_mtl.gpu_ns += (uint64_t)((cmd.GPUEndTime - cmd.GPUStartTime) * 1e9);
        }

        g_2d_mtl.batches++;
        g_2d_mtl.blt_ops += batch_blt;
        g_2d_mtl.quad_ops += batch_quad;
        g_2d_mtl.blur_ops += batch_blur;
        g_2d_mtl.ops += batch_blt + batch_quad + batch_blur;
        g_2d_mtl.dispatches += tr.dispatch_count;
        g_2d_mtl.barriers += tr.barrier_count;
        g_2d_mtl.staging_copies += tr.staging_count;
        g_2d_mtl.last_seq = hdr->seq;
        g_2d_mtl.last_err = G7_2D_OK;

        /* 4. Optional eager readback for SYNC_AFTER / SYNC_DST_AFTER surfaces. */
        {
            int sync_all_dst = (hdr->flags & G7_2D_BATCH_FLAG_SYNC_DST_AFTER) != 0u;
            for (uint32_t i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
                struct g72m_surface_slot *s = &g_2d_mtl.surfaces[i];
                if (!s->in_use)
                    continue;
                if (s->gpu_dirty &&
                    (s->sync_after || (sync_all_dst && ((touched_dst_mask >> i) & 1u) != 0u))) {
                    err = g72m_readback_surface(i);
                    s->sync_after = 0u;
                    if (err != G7_2D_OK) {
                        g72m_unpin_all();
                        return err;
                    }
                }
                s->sync_after = 0u;
            }
        }

        g72m_unpin_all();
        return G7_2D_OK;
    }
}

static uint32_t g7_2d_metal_sync(uint32_t sync_op, uint32_t sync_arg,
                                 const void *desc_page, uint32_t desc_bytes)
{
    if (g_2d_mtl.faulted)
        return g72m_fail(G7_2D_ERR_GPU_FAULT);
    if (!g_2d_mtl.initialized || g_2d_mtl.closed)
        return g72m_fail(G7_2D_ERR_STATE);

    switch (sync_op) {
    case G7_2D_SYNC_NOP:
        return G7_2D_OK;
    case G7_2D_SYNC_TO_CPU: {
        int slot = g72m_find_surface_slot(sync_arg);
        if (slot < 0)
            return g72m_fail(G7_2D_ERR_UNKNOWN_SURF);
        uint32_t err = g72m_readback_surface((uint32_t)slot);
        if (err == G7_2D_OK)
            g_2d_mtl.sync_ops++;
        return err;
    }
    case G7_2D_SYNC_FROM_CPU: {
        int slot = g72m_find_surface_slot(sync_arg);
        if (slot < 0)
            return g72m_fail(G7_2D_ERR_UNKNOWN_SURF);
        g_2d_mtl.surfaces[slot].cpu_dirty = 1u;
        g_2d_mtl.surfaces[slot].gpu_dirty = 0u;
        g_2d_mtl.sync_ops++;
        return G7_2D_OK;
    }
    case G7_2D_SYNC_UNREGISTER: {
        int slot = g72m_find_surface_slot(sync_arg);
        if (slot >= 0) {
            if (g_2d_mtl.surfaces[slot].resident) {
                g72m_pool_mark_pages(g_2d_mtl.surfaces[slot].pool_page_start,
                                     g_2d_mtl.surfaces[slot].pool_page_count, 0u);
            }
            memset(&g_2d_mtl.surfaces[slot], 0, sizeof(g_2d_mtl.surfaces[slot]));
        }
        g_2d_mtl.sync_ops++;
        return G7_2D_OK;
    }
    case G7_2D_SYNC_FLUSH_ALL:
        for (uint32_t i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
            if (g_2d_mtl.surfaces[i].in_use && g_2d_mtl.surfaces[i].resident &&
                g_2d_mtl.surfaces[i].gpu_dirty) {
                uint32_t err = g72m_readback_surface(i);
                if (err != G7_2D_OK)
                    return err;
            }
        }
        g_2d_mtl.sync_ops++;
        return G7_2D_OK;
    case G7_2D_SYNC_REGISTER: {
        const G7_2D_BATCH *hdr = NULL;
        uint32_t err = g72m_validate_batch_atomic((const uint8_t *)desc_page, desc_bytes, &hdr);
        if (err != G7_2D_OK)
            return g72m_fail(err);
        if (hdr->op_count != 0u)
            return g72m_fail(G7_2D_ERR_BATCH);
        err = g72m_register_surfaces_from_batch((const uint8_t *)desc_page, hdr);
        if (err == G7_2D_OK)
            g_2d_mtl.sync_ops++;
        return err;
    }
    default:
        return g72m_fail(G7_2D_ERR_ARGUMENT);
    }
}

static void g7_2d_metal_close(void)
{
    g_2d_mtl.initialized = 0u;
    g_2d_mtl.closed = 1u;
    g_2d_mtl_pso_blt = nil;
    g_2d_mtl_pso_quad = nil;
    g_2d_mtl_pso_blur8 = nil;
    g_2d_mtl_pool = nil;
    g_2d_mtl_scratch = nil;
    g_2d_mtl_queue = nil;
    g_2d_mtl_dev = nil;
}

static void g7_2d_metal_get_status(struct g7_2d_metal_status *out)
{
    uint32_t res_cnt = 0u;
    if (out == NULL)
        return;
    for (uint32_t i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
        if (g_2d_mtl.surfaces[i].in_use && g_2d_mtl.surfaces[i].resident)
            res_cnt++;
    }
    out->initialized = g_2d_mtl.initialized;
    out->closed = g_2d_mtl.closed;
    out->faulted = g_2d_mtl.faulted;
    out->batches = g_2d_mtl.batches;
    out->ops = g_2d_mtl.ops;
    out->blt_ops = g_2d_mtl.blt_ops;
    out->quad_ops = g_2d_mtl.quad_ops;
    out->blur_ops = g_2d_mtl.blur_ops;
    out->sync_ops = g_2d_mtl.sync_ops;
    out->faults = g_2d_mtl.faults;
    out->dispatches = g_2d_mtl.dispatches;
    out->barriers = g_2d_mtl.barriers;
    out->staging_copies = g_2d_mtl.staging_copies;
    out->uploads = g_2d_mtl.uploads;
    out->readbacks = g_2d_mtl.readbacks;
    out->evictions = g_2d_mtl.evictions;
    out->resident_surfaces = res_cnt;
    out->pool_pages_used = g_2d_mtl.pool_pages_used;
    out->last_err = g_2d_mtl.last_err;
    out->last_seq = g_2d_mtl.last_seq;
    out->gpu_ns = g_2d_mtl.gpu_ns;
}

#ifdef G7_HOST_ACCEL2D
uint32_t g7_metal_2d_init(void *guest_ctx, g7_2d_metal_guest_copy_fn copy_fn)
{
    if (!gpu)
        prepare();
    struct g7_2d_metal_guest_ops gops = { guest_ctx, copy_fn };
    return g7_2d_metal_open(gpu, queue, @"g7_2d.metal", &gops);
}

uint32_t g7_metal_2d_submit_batch(const void *desc_page, uint32_t desc_bytes)
{
    return g7_2d_metal_submit_batch(desc_page, desc_bytes);
}

uint32_t g7_metal_2d_sync(uint32_t sync_op, uint32_t sync_arg,
                          const void *desc_page, uint32_t desc_bytes)
{
    return g7_2d_metal_sync(sync_op, sync_arg, desc_page, desc_bytes);
}

/* Shared-surface coherency handoff for Render3D v2 <-> Accel2D compositing.
 * Returns 0 cleanly if surf_id is not yet resident/registered in Accel2D
 * (guest RAM/VRAM is already authoritative), or -1 on fatal/readback error. */
int g7_metal_2d_sync_shared_surface(uint32_t surf_id, uint32_t to_cpu)
{
    if (surf_id == 0u)
        return 0;
    if (g_2d_mtl.faulted)
        return -1;
    if (!g_2d_mtl.initialized || g_2d_mtl.closed)
        return 0;
    int slot = g72m_find_surface_slot(surf_id);
    if (slot < 0)
        return 0;
    if (to_cpu != 0u) {
        uint32_t err = g72m_readback_surface((uint32_t)slot);
        if (err != G7_2D_OK)
            return -1;
        g_2d_mtl.sync_ops++;
        return 0;
    }
    g_2d_mtl.surfaces[slot].cpu_dirty = 1u;
    g_2d_mtl.surfaces[slot].gpu_dirty = 0u;
    g_2d_mtl.sync_ops++;
    return 0;
}

uint32_t g7_metal_2d_is_faulted(void)
{
    return g_2d_mtl.faulted;
}

void g7_metal_2d_report(void)
{
    struct g7_2d_metal_status st;
    g7_2d_metal_get_status(&st);
    fprintf(stderr,
            "[G72D] batches=%u ops=%u blt=%u quad=%u blur=%u sync=%u faults=%u gpu_ns=%llu\n",
            st.batches, st.ops, st.blt_ops, st.quad_ops, st.blur_ops,
            st.sync_ops, st.faults, (unsigned long long)st.gpu_ns);
    g7_2d_metal_close();
}
#endif

#endif /* G7_CONSOLE_ACCEL2D_INC */
