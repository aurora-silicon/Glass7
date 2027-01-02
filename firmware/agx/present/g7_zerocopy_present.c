/* SPDX-License-Identifier: MIT */
/*
 * Freestanding ARM64 G15C zero-copy scanout coordinator between accel2d
 * (64 MiB GPU surface pool inside VM_present) and VM_present's 30-bit panel
 * conversion compute shader (g7_present).
 *
 * Pre-implementation failure model documented in ZEROCOPY_SCANOUT_FAILURE_MODES.md.
 * Strict freestanding C11: zero libc calls, zero FP/SIMD, zero _fltused,
 * zero __chkstk, zero stur qN.
 */

#include "g7_zerocopy_present.h"

static void zc_zero_mem(void *dst, size_t bytes)
{
    volatile uint8_t *p = (volatile uint8_t *)dst;
    size_t i;

    if ((((uintptr_t)dst) & 7u) == 0u && bytes >= 8u) {
        volatile uint64_t *p64 = (volatile uint64_t *)dst;
        size_t n64 = bytes >> 3;
        for (i = 0u; i < n64; ++i)
            p64[i] = UINT64_C(0);
        p += n64 << 3;
        bytes &= 7u;
    }
    for (i = 0u; i < bytes; ++i)
        p[i] = 0u;
}

static void zc_copy_mem(void *dst, const void *src, size_t bytes)
{
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t i;

    if (((((uintptr_t)dst) | ((uintptr_t)src)) & 7u) == 0u && bytes >= 8u) {
        volatile uint64_t *d64 = (volatile uint64_t *)dst;
        const uint64_t *s64 = (const uint64_t *)src;
        size_t n64 = bytes >> 3;
        for (i = 0u; i < n64; ++i)
            d64[i] = s64[i];
        d += n64 << 3;
        s += n64 << 3;
        bytes &= 7u;
    }
    for (i = 0u; i < bytes; ++i)
        d[i] = s[i];
}

static void zc_st_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & UINT32_C(0xff));
    p[1] = (uint8_t)((v >> 8) & UINT32_C(0xff));
    p[2] = (uint8_t)((v >> 16) & UINT32_C(0xff));
    p[3] = (uint8_t)((v >> 24) & UINT32_C(0xff));
}

static void zc_st_le64(uint8_t *p, uint64_t v)
{
    zc_st_le32(p, (uint32_t)(v & UINT64_C(0xffffffff)));
    zc_st_le32(p + 4u, (uint32_t)(v >> 32));
}

static int zc_ranges_overlap(uint64_t a_base, uint64_t a_size,
                             uint64_t b_base, uint64_t b_size)
{
    if (a_size == 0u || b_size == 0u)
        return 0;
    if (a_base > UINT64_MAX - a_size || b_base > UINT64_MAX - b_size)
        return 1;
    return (a_base < b_base + b_size) && (b_base < a_base + a_size);
}

static int zc_format_supported(uint32_t fmt)
{
    return (fmt == G7_ZC_FMT_X8R8G8B8 || fmt == G7_ZC_FMT_A8R8G8B8) ? 1 : 0;
}

static int zc_query_format_supported(uint32_t fmt)
{
    return (fmt == G7_ZC_FMT_X8R8G8B8 ||
            fmt == G7_ZC_FMT_A8R8G8B8 ||
            fmt == G7_ZC_FMT_ANY_32BPP_BGRX) ? 1 : 0;
}

static int zc_format_matches_slot(uint32_t slot_fmt, uint32_t query_fmt)
{
    if (!zc_format_supported(slot_fmt))
        return 0;
    if (query_fmt == G7_ZC_FMT_ANY_32BPP_BGRX)
        return 1;
    return (slot_fmt == query_fmt) ? 1 : 0;
}

static uint64_t zc_next_nonzero_u64(uint64_t *counter)
{
    uint64_t v = *counter + UINT64_C(1);
    if (v == 0u)
        v = UINT64_C(1);
    *counter = v;
    return v;
}

/* Validate that a resident accel2d pool slot GPU VA is 16 KiB aligned,
 * consistent with pool_page_start/pool_page_count, strictly inside the 64 MiB
 * accel2d pool, covers height * pitch_bytes, and never aliases g7_present or
 * the unmapped Vulkan zero page. */
static int zc_validate_slot_va_and_geom(uint32_t width,
                                        uint32_t height,
                                        uint32_t pitch_bytes,
                                        uint32_t format,
                                        uint64_t gpu_va,
                                        uint32_t pool_page_start,
                                        uint32_t pool_page_count,
                                        uint64_t *surf_bytes_out,
                                        uint64_t *backing_bytes_out)
{
    uint64_t surf_bytes;
    uint64_t backing_bytes;
    uint64_t expected_va;
    uint32_t pitch_px;

    if (width == 0u || width > G7_ZC_MAX_SRC_WIDTH ||
        height == 0u || height > G7_ZC_MAX_SRC_HEIGHT)
        return G7_ZC_ERR_BOUNDS;

    if (!zc_format_supported(format))
        return G7_ZC_ERR_ARGUMENT;

    if ((pitch_bytes & 3u) != 0u)
        return G7_ZC_ERR_BOUNDS;

    pitch_px = pitch_bytes >> 2;
    if (pitch_px < width || pitch_px > G7_ZC_MAX_SRC_PITCH_PX)
        return G7_ZC_ERR_BOUNDS;

    surf_bytes = (uint64_t)height * (uint64_t)pitch_bytes;
    if (surf_bytes == 0u || surf_bytes > G7_ZC_MAX_SURF_BYTES)
        return G7_ZC_ERR_BOUNDS;

    if (pool_page_count == 0u ||
        pool_page_start >= G7_ZC_POOL_PAGES ||
        pool_page_count > G7_ZC_POOL_PAGES - pool_page_start)
        return G7_ZC_ERR_INVALID_VA;

    backing_bytes = (uint64_t)pool_page_count * G7_ZC_PAGE_SIZE;
    if (backing_bytes < surf_bytes)
        return G7_ZC_ERR_INVALID_VA;

    if ((gpu_va & (G7_ZC_PAGE_SIZE - UINT64_C(1))) != 0u)
        return G7_ZC_ERR_INVALID_VA;

    expected_va = G7_ZC_POOL_VA_BASE + (uint64_t)pool_page_start * G7_ZC_PAGE_SIZE;
    if (gpu_va != expected_va)
        return G7_ZC_ERR_INVALID_VA;

    if (gpu_va < G7_ZC_POOL_VA_BASE ||
        backing_bytes > G7_ZC_POOL_VA_SIZE ||
        gpu_va - G7_ZC_POOL_VA_BASE > G7_ZC_POOL_VA_SIZE - backing_bytes)
        return G7_ZC_ERR_INVALID_VA;

    if (zc_ranges_overlap(gpu_va, backing_bytes, G7_ZC_ZERO_PAGE_VA, G7_ZC_PAGE_SIZE) ||
        zc_ranges_overlap(gpu_va, backing_bytes, G7_ZC_PRESENT_PARAMS_VA, G7_ZC_PAGE_SIZE) ||
        zc_ranges_overlap(gpu_va, backing_bytes, G7_ZC_PRESENT_CDM_VA, G7_ZC_PAGE_SIZE) ||
        zc_ranges_overlap(gpu_va, backing_bytes,
                          G7_ZC_PRESENT_GOP_DST_VA, G7_ZC_PRESENT_DST_SZ) ||
        zc_ranges_overlap(gpu_va, backing_bytes,
                          G7_ZC_PRESENT_SRC_FALLBACK_VA, G7_ZC_PRESENT_SRC_FALLBACK_SZ) ||
        zc_ranges_overlap(gpu_va, backing_bytes,
                          G7_ZC_PRESENT_DST_VA, G7_ZC_PRESENT_DST_SZ))
        return G7_ZC_ERR_INVALID_VA;

    if (surf_bytes_out != NULL)
        *surf_bytes_out = surf_bytes;
    if (backing_bytes_out != NULL)
        *backing_bytes_out = backing_bytes;
    return G7_ZC_OK;
}

static int zc_find_by_surf_id(const struct g7_zc_state *ctx, uint32_t surf_id)
{
    uint32_t i;

    if (ctx == NULL || surf_id == 0u)
        return -1;
    for (i = 0u; i < G7_ZC_MAX_PRIMARY_SLOTS; ++i) {
        if (ctx->slots[i].in_use && ctx->slots[i].surf_id == surf_id)
            return (int)i;
    }
    return -1;
}

static int zc_compute_effective_offset(const struct g7_zc_scanout_query *q,
                                       uint32_t *offset_out)
{
    uint32_t pitch_px;
    uint32_t vw;
    uint64_t pixel_off;
    uint64_t byte_off;

    if (q == NULL || offset_out == NULL)
        return G7_ZC_SRC_FB_BOUNDS;
    if ((q->pitch_bytes & 3u) != 0u)
        return G7_ZC_SRC_FB_GEOM_MISMATCH;

    pitch_px = q->pitch_bytes >> 2;
    if (pitch_px == 0u || pitch_px < q->width)
        return G7_ZC_SRC_FB_GEOM_MISMATCH;

    vw = (q->virt_width != 0u) ? q->virt_width : pitch_px;
    if (vw < q->width || vw != pitch_px)
        return G7_ZC_SRC_FB_GEOM_MISMATCH;

    if (q->dispi_x_offset != 0u || q->dispi_y_offset != 0u) {
        if (q->explicit_byte_off != 0u)
            return G7_ZC_SRC_FB_OFFSET_MISMATCH;
        pixel_off = (uint64_t)q->dispi_y_offset * (uint64_t)vw;
        if (pixel_off > UINT64_MAX - (uint64_t)q->dispi_x_offset)
            return G7_ZC_SRC_FB_OFFSET_MISMATCH;
        pixel_off += (uint64_t)q->dispi_x_offset;
        if (pixel_off > (UINT64_C(0xffffffff) >> 2))
            return G7_ZC_SRC_FB_OFFSET_MISMATCH;
        byte_off = pixel_off << 2;
        *offset_out = (uint32_t)byte_off;
        return G7_ZC_SRC_GPU_ZEROCOPY;
    }

    if ((q->explicit_byte_off & 3u) != 0u)
        return G7_ZC_SRC_FB_OFFSET_MISMATCH;
    *offset_out = q->explicit_byte_off;
    return G7_ZC_SRC_GPU_ZEROCOPY;
}

int g7_zc_init(struct g7_zc_state *ctx, uint32_t enabled)
{
    if (ctx == NULL)
        return G7_ZC_ERR_ARGUMENT;
    zc_zero_mem(ctx, sizeof(*ctx));
    ctx->initialized = 1u;
    ctx->enabled = enabled != 0u ? 1u : 0u;
    ctx->faulted = 0u;
    ctx->cpu_write_epoch = UINT64_C(1);
    ctx->gpu_gen_counter = UINT64_C(0);
    return G7_ZC_OK;
}

void g7_zc_reset(struct g7_zc_state *ctx)
{
    if (ctx == NULL)
        return;
    zc_zero_mem(ctx, sizeof(*ctx));
}

void g7_zc_set_enabled(struct g7_zc_state *ctx, uint32_t enabled)
{
    if (ctx == NULL || !ctx->initialized)
        return;
    ctx->enabled = enabled != 0u ? 1u : 0u;
}

void g7_zc_mark_faulted(struct g7_zc_state *ctx)
{
    uint32_t i;

    if (ctx == NULL)
        return;
    ctx->faulted = 1u;
    ctx->enabled = 0u;
    ctx->stats.faults++;
    for (i = 0u; i < G7_ZC_MAX_PRIMARY_SLOTS; ++i) {
        if (ctx->slots[i].in_use) {
            ctx->slots[i].gpu_clean = 0u;
            ctx->slots[i].cpu_dirty = 1u;
        }
    }
}

int g7_zc_is_faulted(const struct g7_zc_state *ctx)
{
    if (ctx == NULL)
        return 1;
    return ctx->faulted != 0u ? 1 : 0;
}

int g7_zc_primary_bind(struct g7_zc_state *ctx,
                       const struct g7_zc_primary_bind_desc *desc)
{
    uint64_t surf_bytes = 0u;
    uint64_t backing_bytes = 0u;
    int existing_idx;
    int target_idx = -1;
    uint32_t i;
    int rc;

    if (ctx == NULL || desc == NULL)
        return G7_ZC_ERR_ARGUMENT;
    if (!ctx->initialized)
        return G7_ZC_ERR_STATE;
    if (ctx->faulted)
        return G7_ZC_ERR_FAULTED;
    if (desc->surf_id == 0u || desc->surf_id == UINT32_C(0xffffffff) ||
        desc->primary_gpa == 0u || (desc->byte_offset & 3u) != 0u)
        return G7_ZC_ERR_ARGUMENT;
    if (desc->primary_gpa > UINT64_MAX - (uint64_t)desc->byte_offset)
        return G7_ZC_ERR_BOUNDS;

    rc = zc_validate_slot_va_and_geom(desc->width, desc->height,
                                      desc->pitch_bytes, desc->format,
                                      desc->gpu_va, desc->pool_page_start,
                                      desc->pool_page_count,
                                      &surf_bytes, &backing_bytes);
    if (rc != G7_ZC_OK)
        return rc;
    (void)backing_bytes;

    if (desc->primary_gpa + (uint64_t)desc->byte_offset > UINT64_MAX - surf_bytes)
        return G7_ZC_ERR_BOUNDS;

    /* Check if surf_id is already bound; refuse mutation while pinned. */
    existing_idx = zc_find_by_surf_id(ctx, desc->surf_id);
    if (existing_idx >= 0) {
        struct g7_zc_primary_slot *s = &ctx->slots[existing_idx];
        int same = (s->resident != 0u &&
                    s->primary_gpa == desc->primary_gpa &&
                    s->byte_offset == desc->byte_offset &&
                    s->width == desc->width &&
                    s->height == desc->height &&
                    s->pitch_bytes == desc->pitch_bytes &&
                    s->format == desc->format &&
                    s->gpu_va == desc->gpu_va &&
                    s->pool_page_start == desc->pool_page_start &&
                    s->pool_page_count == desc->pool_page_count);
        if (same) {
            s->slot_index = desc->slot_index;
            s->pool_pa = desc->pool_pa;
            s->pool_cpu_ptr = desc->pool_cpu_ptr;
            return G7_ZC_OK;
        }
        if (s->pin_count != 0u) {
            ctx->stats.evictions_blocked++;
            return G7_ZC_ERR_PINNED;
        }
        target_idx = existing_idx;
    }

    /* Check whether another slot is bound at the exact same (GPA, offset). */
    for (i = 0u; i < G7_ZC_MAX_PRIMARY_SLOTS; ++i) {
        struct g7_zc_primary_slot *s = &ctx->slots[i];
        if (!s->in_use || (int)i == target_idx)
            continue;
        if (s->primary_gpa == desc->primary_gpa &&
            s->byte_offset == desc->byte_offset) {
            if (s->pin_count != 0u) {
                ctx->stats.evictions_blocked++;
                return G7_ZC_ERR_PINNED;
            }
            if (target_idx < 0) {
                target_idx = (int)i;
            } else {
                zc_zero_mem(s, sizeof(*s));
            }
        }
    }

    if (target_idx < 0) {
        for (i = 0u; i < G7_ZC_MAX_PRIMARY_SLOTS; ++i) {
            if (!ctx->slots[i].in_use) {
                target_idx = (int)i;
                break;
            }
        }
    }

    /* Evict oldest unpinned non-resident or clean slot if table is full. */
    if (target_idx < 0) {
        uint64_t best_gen = UINT64_MAX;
        for (i = 0u; i < G7_ZC_MAX_PRIMARY_SLOTS; ++i) {
            if (ctx->slots[i].pin_count != 0u)
                continue;
            if (!ctx->slots[i].resident) {
                target_idx = (int)i;
                break;
            }
            if (ctx->slots[i].gpu_gen_epoch <= best_gen) {
                best_gen = ctx->slots[i].gpu_gen_epoch;
                target_idx = (int)i;
            }
        }
    }

    if (target_idx < 0) {
        ctx->stats.pin_conflicts++;
        return G7_ZC_ERR_PINNED;
    }

    {
        struct g7_zc_primary_slot *s = &ctx->slots[target_idx];
        uint64_t epoch = zc_next_nonzero_u64(&ctx->cpu_write_epoch);

        zc_zero_mem(s, sizeof(*s));
        s->in_use = 1u;
        s->resident = 1u;
        s->cpu_dirty = 1u;
        s->gpu_clean = 0u;
        s->surf_id = desc->surf_id;
        s->slot_index = desc->slot_index;
        s->byte_offset = desc->byte_offset;
        s->width = desc->width;
        s->height = desc->height;
        s->pitch_bytes = desc->pitch_bytes;
        s->format = desc->format;
        s->pool_page_start = desc->pool_page_start;
        s->pool_page_count = desc->pool_page_count;
        s->pin_count = 0u;
        s->primary_gpa = desc->primary_gpa;
        s->surf_bytes = surf_bytes;
        s->gpu_va = desc->gpu_va;
        s->pool_pa = desc->pool_pa;
        s->pool_cpu_ptr = desc->pool_cpu_ptr;
        s->cpu_dirty_epoch = epoch;
        s->gpu_clean_epoch = 0u;
        s->gpu_gen_epoch = 0u;
        s->gpu_fence_seq = 0u;
    }

    return G7_ZC_OK;
}

uint64_t g7_zc_primary_mark_cpu_dirty(struct g7_zc_state *ctx,
                                      uint64_t dirty_gpa,
                                      uint64_t dirty_bytes)
{
    uint64_t new_epoch;
    int wildcard;
    uint32_t i;

    if (ctx == NULL || !ctx->initialized)
        return 0u;

    new_epoch = zc_next_nonzero_u64(&ctx->cpu_write_epoch);
    ctx->stats.cpu_dirty_events++;

    wildcard = (dirty_bytes == 0u || dirty_gpa > UINT64_MAX - dirty_bytes) ? 1 : 0;

    for (i = 0u; i < G7_ZC_MAX_PRIMARY_SLOTS; ++i) {
        struct g7_zc_primary_slot *s = &ctx->slots[i];
        uint64_t slot_gpa;

        if (!s->in_use)
            continue;
        slot_gpa = s->primary_gpa + (uint64_t)s->byte_offset;
        if (wildcard || zc_ranges_overlap(dirty_gpa, dirty_bytes,
                                          slot_gpa, s->surf_bytes)) {
            s->cpu_dirty = 1u;
            s->gpu_clean = 0u;
            s->cpu_dirty_epoch = new_epoch;
        }
    }

    return new_epoch;
}

int g7_zc_primary_mark_surf_cpu_dirty(struct g7_zc_state *ctx, uint32_t surf_id)
{
    int idx;
    uint64_t new_epoch;

    if (ctx == NULL || surf_id == 0u)
        return G7_ZC_ERR_ARGUMENT;
    if (!ctx->initialized)
        return G7_ZC_ERR_STATE;

    idx = zc_find_by_surf_id(ctx, surf_id);
    if (idx < 0)
        return G7_ZC_ERR_NOT_FOUND;

    new_epoch = zc_next_nonzero_u64(&ctx->cpu_write_epoch);
    ctx->stats.cpu_dirty_events++;
    ctx->slots[idx].cpu_dirty = 1u;
    ctx->slots[idx].gpu_clean = 0u;
    ctx->slots[idx].cpu_dirty_epoch = new_epoch;
    return G7_ZC_OK;
}

int g7_zc_primary_get_cpu_epoch(const struct g7_zc_state *ctx,
                                uint32_t surf_id,
                                uint64_t *cpu_epoch_out)
{
    int idx;

    if (ctx == NULL || surf_id == 0u || cpu_epoch_out == NULL)
        return G7_ZC_ERR_ARGUMENT;
    if (!ctx->initialized)
        return G7_ZC_ERR_STATE;

    idx = zc_find_by_surf_id(ctx, surf_id);
    if (idx < 0)
        return G7_ZC_ERR_NOT_FOUND;

    *cpu_epoch_out = ctx->slots[idx].cpu_dirty_epoch;
    return G7_ZC_OK;
}

int g7_zc_primary_mark_gpu_clean(struct g7_zc_state *ctx,
                                 uint32_t surf_id,
                                 uint64_t gpu_fence_seq,
                                 uint64_t expected_cpu_epoch)
{
    struct g7_zc_primary_slot *s;
    int idx;

    if (ctx == NULL || surf_id == 0u || gpu_fence_seq == 0u)
        return G7_ZC_ERR_ARGUMENT;
    if (!ctx->initialized)
        return G7_ZC_ERR_STATE;
    if (ctx->faulted)
        return G7_ZC_ERR_FAULTED;

    idx = zc_find_by_surf_id(ctx, surf_id);
    if (idx < 0)
        return G7_ZC_ERR_NOT_FOUND;

    s = &ctx->slots[idx];
    if (!s->resident)
        return G7_ZC_ERR_STATE;

    /* Reject stale promotion if guest CPU wrote BAR0 after the batch snapshot. */
    if (expected_cpu_epoch != 0u && expected_cpu_epoch != s->cpu_dirty_epoch) {
        s->cpu_dirty = 1u;
        s->gpu_clean = 0u;
        return G7_ZC_ERR_STALE_EPOCH;
    }

    s->cpu_dirty = 0u;
    s->gpu_clean = 1u;
    s->gpu_fence_seq = gpu_fence_seq;
    s->gpu_clean_epoch = s->cpu_dirty_epoch;
    s->gpu_gen_epoch = zc_next_nonzero_u64(&ctx->gpu_gen_counter);
    ctx->stats.gpu_clean_events++;
    return G7_ZC_OK;
}

int g7_zc_primary_is_pinned(const struct g7_zc_state *ctx, uint32_t surf_id)
{
    int idx = zc_find_by_surf_id(ctx, surf_id);
    if (idx < 0)
        return 0;
    return ctx->slots[idx].pin_count != 0u ? 1 : 0;
}

int g7_zc_primary_can_evict(const struct g7_zc_state *ctx, uint32_t surf_id)
{
    return g7_zc_primary_is_pinned(ctx, surf_id) ? 0 : 1;
}

int g7_zc_primary_evict_notify(struct g7_zc_state *ctx, uint32_t surf_id)
{
    int idx;
    struct g7_zc_primary_slot *s;

    if (ctx == NULL || surf_id == 0u)
        return G7_ZC_ERR_ARGUMENT;
    if (!ctx->initialized)
        return G7_ZC_ERR_STATE;

    idx = zc_find_by_surf_id(ctx, surf_id);
    if (idx < 0)
        return G7_ZC_OK;

    s = &ctx->slots[idx];
    if (s->pin_count != 0u) {
        ctx->stats.evictions_blocked++;
        return G7_ZC_ERR_PINNED;
    }

    s->resident = 0u;
    s->gpu_clean = 0u;
    s->cpu_dirty = 1u;
    s->gpu_va = 0u;
    s->pool_pa = 0u;
    s->pool_cpu_ptr = NULL;
    s->pool_page_start = 0u;
    s->pool_page_count = 0u;
    s->cpu_dirty_epoch = zc_next_nonzero_u64(&ctx->cpu_write_epoch);
    return G7_ZC_OK;
}

int g7_zc_resolve_source(const struct g7_zc_state *ctx,
                         const struct g7_zc_scanout_query *query,
                         struct g7_zc_resolved_source *out)
{
    uint32_t eff_off = 0u;
    uint32_t i;
    int off_reason;
    int best_gpa_match = -1;
    int exact_offset_match = -1;
    const struct g7_zc_primary_slot *s;
    uint64_t surf_bytes = 0u;
    uint64_t backing_bytes = 0u;

    if (out == NULL)
        return G7_ZC_ERR_ARGUMENT;
    zc_zero_mem(out, sizeof(*out));
    out->gpu_va = G7_ZC_PRESENT_SRC_FALLBACK_VA;

    if (ctx == NULL || query == NULL) {
        out->reason = G7_ZC_SRC_FB_BOUNDS;
        return G7_ZC_ERR_ARGUMENT;
    }
    if (ctx->faulted) {
        out->reason = G7_ZC_SRC_FB_FAULTED;
        return G7_ZC_OK;
    }
    if (!ctx->initialized || !ctx->enabled) {
        out->reason = G7_ZC_SRC_FB_DISABLED;
        return G7_ZC_OK;
    }
    if (!query->vbe_enabled || query->bpp != 32u || !zc_query_format_supported(query->format)) {
        out->reason = G7_ZC_SRC_FB_FORMAT_UNSUPPORTED;
        return G7_ZC_OK;
    }
    if (query->primary_gpa == 0u ||
        query->width == 0u || query->width > G7_ZC_MAX_SRC_WIDTH ||
        query->height == 0u || query->height > G7_ZC_MAX_SRC_HEIGHT) {
        out->reason = G7_ZC_SRC_FB_BOUNDS;
        return G7_ZC_OK;
    }

    off_reason = zc_compute_effective_offset(query, &eff_off);
    if (off_reason != G7_ZC_SRC_GPU_ZEROCOPY) {
        out->reason = (uint32_t)off_reason;
        return G7_ZC_OK;
    }
    out->effective_byte_off = eff_off;

    for (i = 0u; i < G7_ZC_MAX_PRIMARY_SLOTS; ++i) {
        const struct g7_zc_primary_slot *cand = &ctx->slots[i];
        if (!cand->in_use)
            continue;
        if (cand->primary_gpa == query->primary_gpa) {
            if (best_gpa_match < 0)
                best_gpa_match = (int)i;
            if (cand->byte_offset == eff_off) {
                exact_offset_match = (int)i;
                break;
            }
        }
    }

    if (exact_offset_match < 0) {
        out->reason = (best_gpa_match >= 0)
                          ? (uint32_t)G7_ZC_SRC_FB_OFFSET_MISMATCH
                          : (uint32_t)G7_ZC_SRC_FB_NO_PRIMARY;
        return G7_ZC_OK;
    }

    s = &ctx->slots[exact_offset_match];
    if (!s->resident) {
        out->reason = G7_ZC_SRC_FB_GPU_NOT_CLEAN;
        return G7_ZC_OK;
    }
    if (s->width != query->width || s->height != query->height ||
        s->pitch_bytes != query->pitch_bytes ||
        !zc_format_matches_slot(s->format, query->format)) {
        out->reason = G7_ZC_SRC_FB_GEOM_MISMATCH;
        return G7_ZC_OK;
    }
    if (s->cpu_dirty || s->gpu_clean_epoch != s->cpu_dirty_epoch) {
        out->reason = G7_ZC_SRC_FB_CPU_DIRTY;
        return G7_ZC_OK;
    }
    if (!s->gpu_clean || s->gpu_fence_seq == 0u || s->gpu_gen_epoch == 0u) {
        out->reason = G7_ZC_SRC_FB_GPU_NOT_CLEAN;
        return G7_ZC_OK;
    }
    if (query->expected_gen_epoch != 0u &&
        query->expected_gen_epoch != s->gpu_gen_epoch) {
        out->reason = G7_ZC_SRC_FB_EPOCH_MISMATCH;
        return G7_ZC_OK;
    }

    if (zc_validate_slot_va_and_geom(s->width, s->height, s->pitch_bytes,
                                     s->format, s->gpu_va, s->pool_page_start,
                                     s->pool_page_count,
                                     &surf_bytes, &backing_bytes) != G7_ZC_OK) {
        out->reason = G7_ZC_SRC_FB_VA_INVALID;
        return G7_ZC_OK;
    }
    (void)surf_bytes;

    out->eligible = 1u;
    out->reason = G7_ZC_SRC_GPU_ZEROCOPY;
    out->surf_id = s->surf_id;
    out->slot_index = s->slot_index;
    out->primary_table_idx = (uint32_t)exact_offset_match;
    out->src_pitch_px = s->pitch_bytes >> 2;
    out->pitch_bytes = s->pitch_bytes;
    out->gpu_va = s->gpu_va;
    out->pool_pa = s->pool_pa;
    out->pool_page_start = s->pool_page_start;
    out->gpu_backing_bytes = backing_bytes;
    out->gpu_fence_seq = s->gpu_fence_seq;
    out->gpu_gen_epoch = s->gpu_gen_epoch;
    out->pool_cpu_ptr = s->pool_cpu_ptr;
    return G7_ZC_OK;
}

int g7_zc_clamp_dirty_band(uint32_t src_height,
                           uint32_t first_row,
                           uint32_t end_row,
                           uint32_t *clamped_first_out,
                           uint32_t *clamped_end_out,
                           uint32_t *was_clamped_out)
{
    uint32_t clamped_end = end_row;
    uint32_t clamped = 0u;

    if (clamped_first_out == NULL || clamped_end_out == NULL)
        return G7_ZC_ERR_ARGUMENT;
    if (src_height == 0u || src_height > G7_ZC_MAX_SRC_HEIGHT)
        return G7_ZC_ERR_BOUNDS;
    if (first_row >= src_height || first_row >= end_row)
        return G7_ZC_ERR_BOUNDS;

    if (clamped_end > src_height) {
        clamped_end = src_height;
        clamped = 1u;
    }
    if (first_row >= clamped_end)
        return G7_ZC_ERR_BOUNDS;

    *clamped_first_out = first_row;
    *clamped_end_out = clamped_end;
    if (was_clamped_out != NULL)
        *was_clamped_out = clamped;
    return G7_ZC_OK;
}

void g7_zc_encode_uniform(const struct g7_zc_present_uniform *u, uint8_t out[64])
{
    if (u == NULL || out == NULL)
        return;

    zc_st_le32(out + 0x00u, u->base.src_width);
    zc_st_le32(out + 0x04u, u->base.src_height);
    zc_st_le32(out + 0x08u, u->base.src_pitch);
    zc_st_le32(out + 0x0cu, u->base.dst_width);
    zc_st_le32(out + 0x10u, u->base.dst_height);
    zc_st_le32(out + 0x14u, u->base.dst_pitch);
    zc_st_le32(out + 0x18u, u->base.dst_x);
    zc_st_le32(out + 0x1cu, u->base.dst_y);
    zc_st_le32(out + 0x20u, u->base.first_row);
    zc_st_le32(out + 0x24u, u->base.row_count);
    zc_st_le64(out + 0x28u, u->src_gpu_va);
    zc_st_le64(out + 0x30u, u->dst_gpu_va);
    zc_st_le32(out + 0x38u, u->flags);
    zc_st_le32(out + 0x3cu, u->source_epoch);
}

int g7_zc_present_submit_frame(struct g7_zc_state *ctx,
                               const struct g7_zc_present_ops *ops,
                               const struct g7_zc_present_request *req,
                               struct g7_zc_present_outcome *out)
{
    struct g7_zc_resolved_source res;
    struct g7_present params;
    struct g7_zc_present_uniform uniform;
    uint32_t clamped_first = 0u;
    uint32_t clamped_end = 0u;
    uint32_t was_clamped = 0u;
    uint32_t fallback_reason = G7_ZC_SRC_GPU_ZEROCOPY;
    uint64_t target_dst_va;
    uint32_t *result_ptr = NULL;
    int try_zerocopy = 0;
    int rc;

    if (out != NULL)
        zc_zero_mem(out, sizeof(*out));
    if (ctx == NULL || ops == NULL || ops->submit_present_gpu == NULL ||
        req == NULL || out == NULL)
        return G7_ZC_ERR_ARGUMENT;
    if (!ctx->initialized) {
        out->reason = G7_ZC_SRC_FB_DISABLED;
        return G7_ZC_ERR_STATE;
    }

    target_dst_va = (req->dst_gpu_va != 0u) ? req->dst_gpu_va : G7_ZC_PRESENT_DST_VA;
    if (target_dst_va != G7_ZC_PRESENT_DST_VA &&
        target_dst_va != G7_ZC_PRESENT_GOP_DST_VA) {
        out->reason = G7_ZC_SRC_FB_VA_INVALID;
        ctx->stats.reason_counts[G7_ZC_SRC_FB_VA_INVALID]++;
        return G7_ZC_ERR_INVALID_VA;
    }

    /* 1. Clamp dirty band safely (critical for odd heights such as 1728x1117). */
    rc = g7_zc_clamp_dirty_band(req->query.height,
                                req->dirty_first_row,
                                req->dirty_end_row,
                                &clamped_first,
                                &clamped_end,
                                &was_clamped);
    if (rc != G7_ZC_OK) {
        out->reason = G7_ZC_SRC_FB_BOUNDS;
        ctx->stats.reason_counts[G7_ZC_SRC_FB_BOUNDS]++;
        return G7_ZC_ERR_BOUNDS;
    }
    if (was_clamped != 0u)
        ctx->stats.dirty_band_clamps++;
    out->clamped_first_row = clamped_first;
    out->clamped_end_row = clamped_end;
    out->band_was_clamped = was_clamped;

    /* 2. Resolve GPU-resident primary slot eligibility. */
    zc_zero_mem(&res, sizeof(res));
    rc = g7_zc_resolve_source(ctx, &req->query, &res);
    if (rc != G7_ZC_OK) {
        out->reason = res.reason;
        if (res.reason < G7_ZC_SRC_REASON_COUNT)
            ctx->stats.reason_counts[res.reason]++;
        return rc;
    }

    if (res.eligible != 0u) {
        if (ops->is_accel2d_healthy != NULL &&
            ops->is_accel2d_healthy(ops->context) == 0) {
            fallback_reason = G7_ZC_SRC_FB_FAULTED;
        } else {
            try_zerocopy = 1;
        }
    } else {
        fallback_reason = res.reason;
    }

    /* 3. Zero-copy path: pin slot, enforce accel2d -> VM_present fence,
     *    bind slot->gpu_va directly into the uniform table, submit, unpin. */
    if (try_zerocopy) {
        struct g7_zc_primary_slot *slot = &ctx->slots[res.primary_table_idx];
        uint32_t ext_pinned = 0u;
        uint64_t observed_fence = 0u;

        if (!g7_present_region(&params,
                               req->query.width, req->query.height, res.src_pitch_px,
                               (size_t)res.gpu_backing_bytes,
                               req->panel_w, req->panel_h, req->panel_stride_px,
                               req->dst_bytes,
                               clamped_first, clamped_end)) {
            out->reason = G7_ZC_SRC_FB_BOUNDS;
            ctx->stats.reason_counts[G7_ZC_SRC_FB_BOUNDS]++;
            return G7_ZC_ERR_BOUNDS;
        }

        if (slot->pin_count == UINT32_MAX) {
            ctx->stats.pin_conflicts++;
            fallback_reason = G7_ZC_SRC_FB_PIN_CONFLICT;
            try_zerocopy = 0;
        } else {
            slot->pin_count++;
            if (ops->pin_accel2d_slot != NULL) {
                if (ops->pin_accel2d_slot(ops->context, slot->surf_id, 1u) != 0) {
                    slot->pin_count--;
                    ctx->stats.pin_conflicts++;
                    fallback_reason = G7_ZC_SRC_FB_PIN_CONFLICT;
                    try_zerocopy = 0;
                } else {
                    ext_pinned = 1u;
                }
            }
        }

        if (try_zerocopy && ops->wait_accel2d_fence != NULL) {
            int frc = ops->wait_accel2d_fence(ops->context,
                                              res.gpu_fence_seq,
                                              &observed_fence);
            ctx->stats.barrier_waits++;
            if (frc != 0 || observed_fence < res.gpu_fence_seq) {
                if (ext_pinned)
                    (void)ops->pin_accel2d_slot(ops->context, slot->surf_id, 0u);
                slot->pin_count--;
                fallback_reason = G7_ZC_SRC_FB_BARRIER_FAILED;
                try_zerocopy = 0;
            }
        }

        if (try_zerocopy) {
            uint64_t dirty_rows;
            uint64_t rb_saved;
            uint64_t up_saved;
            uint64_t total_saved;

            zc_zero_mem(&uniform, sizeof(uniform));
            zc_copy_mem(&uniform.base, &params, sizeof(params));
            uniform.src_gpu_va = res.gpu_va;
            uniform.dst_gpu_va = target_dst_va;
            uniform.flags = G7_ZC_UNIFORM_FLAG_ZEROCOPY | G7_ZC_UNIFORM_FLAG_PRE_BARRIER;
            if (target_dst_va == G7_ZC_PRESENT_GOP_DST_VA)
                uniform.flags |= G7_ZC_UNIFORM_FLAG_DIRECT_GOP;
            if (res.src_pitch_px > req->query.width)
                uniform.flags |= G7_ZC_UNIFORM_FLAG_PADDED_PITCH;
            if (was_clamped != 0u)
                uniform.flags |= G7_ZC_UNIFORM_FLAG_CLAMPED_BAND;
            uniform.source_epoch = (uint32_t)(res.gpu_gen_epoch & UINT64_C(0xffffffff));

            rc = ops->submit_present_gpu(ops->context, &uniform, NULL, &result_ptr);

            /* Unpin unconditionally on BOTH success and error to prevent pin leaks. */
            if (ext_pinned)
                (void)ops->pin_accel2d_slot(ops->context, slot->surf_id, 0u);
            slot->pin_count--;

            if (rc != 0 || result_ptr == NULL) {
                ctx->stats.faults++;
                out->reason = G7_ZC_SRC_FB_FAULTED;
                zc_copy_mem(&out->uniform, &uniform, sizeof(uniform));
                return G7_ZC_ERR_SUBMIT;
            }

            dirty_rows = (uint64_t)(clamped_end - clamped_first);
            rb_saved = dirty_rows * (uint64_t)res.pitch_bytes;
            up_saved = dirty_rows * (uint64_t)res.pitch_bytes;
            total_saved = rb_saved + up_saved;

            ctx->stats.zc_frames++;
            if (target_dst_va == G7_ZC_PRESENT_GOP_DST_VA)
                ctx->stats.direct_gop_frames++;
            ctx->stats.readback_bytes_saved += rb_saved;
            ctx->stats.upload_bytes_saved += up_saved;
            ctx->stats.bytes_saved += total_saved;
            ctx->stats.reason_counts[G7_ZC_SRC_GPU_ZEROCOPY]++;

            out->used_zerocopy = 1u;
            out->used_direct_gop = (target_dst_va == G7_ZC_PRESENT_GOP_DST_VA) ? 1u : 0u;
            out->reason = G7_ZC_SRC_GPU_ZEROCOPY;
            out->bound_surf_id = res.surf_id;
            out->bytes_saved_this_frame = total_saved;
            out->fence_seq_waited = res.gpu_fence_seq;
            zc_copy_mem(&out->uniform, &uniform, sizeof(uniform));
            out->result_pixels = result_ptr;
            out->pool_cpu_ptr = res.pool_cpu_ptr;
            return G7_ZC_OK;
        }
    }

    /* 4. Atomic fallback path: stage CPU BAR0 snapshot into G7P_SRC_VA. */
    out->reason = fallback_reason;
    if (fallback_reason < G7_ZC_SRC_REASON_COUNT)
        ctx->stats.reason_counts[fallback_reason]++;

    if (req->cpu_source == NULL) {
        ctx->stats.cpu_fallback_frames++;
        return (fallback_reason == G7_ZC_SRC_FB_BARRIER_FAILED)
                   ? G7_ZC_ERR_BARRIER
                   : G7_ZC_ERR_ARGUMENT;
    }

    {
        uint32_t cpu_pitch_px = req->cpu_pitch_px;
        if (cpu_pitch_px == 0u) {
            if ((req->query.pitch_bytes & 3u) != 0u)
                return G7_ZC_ERR_BOUNDS;
            cpu_pitch_px = req->query.pitch_bytes >> 2;
        }
        if (cpu_pitch_px < req->query.width || cpu_pitch_px > G7_ZC_MAX_SRC_PITCH_PX)
            return G7_ZC_ERR_BOUNDS;

        if (!g7_present_region(&params,
                               req->query.width, req->query.height, cpu_pitch_px,
                               req->cpu_src_bytes,
                               req->panel_w, req->panel_h, req->panel_stride_px,
                               req->dst_bytes,
                               clamped_first, clamped_end))
            return G7_ZC_ERR_BOUNDS;
    }

    zc_zero_mem(&uniform, sizeof(uniform));
    zc_copy_mem(&uniform.base, &params, sizeof(params));
    uniform.src_gpu_va = G7_ZC_PRESENT_SRC_FALLBACK_VA;
    uniform.dst_gpu_va = target_dst_va;
    uniform.flags = was_clamped != 0u ? G7_ZC_UNIFORM_FLAG_CLAMPED_BAND : 0u;
    if (target_dst_va == G7_ZC_PRESENT_GOP_DST_VA)
        uniform.flags |= G7_ZC_UNIFORM_FLAG_DIRECT_GOP;
    uniform.source_epoch = 0u;

    rc = ops->submit_present_gpu(ops->context, &uniform, req->cpu_source, &result_ptr);
    if (rc != 0 || result_ptr == NULL) {
        ctx->stats.faults++;
        zc_copy_mem(&out->uniform, &uniform, sizeof(uniform));
        return G7_ZC_ERR_SUBMIT;
    }

    ctx->stats.cpu_fallback_frames++;
    if (target_dst_va == G7_ZC_PRESENT_GOP_DST_VA)
        ctx->stats.direct_gop_frames++;
    out->used_zerocopy = 0u;
    out->used_direct_gop = (target_dst_va == G7_ZC_PRESENT_GOP_DST_VA) ? 1u : 0u;
    zc_copy_mem(&out->uniform, &uniform, sizeof(uniform));
    out->result_pixels = result_ptr;
    return G7_ZC_OK;
}

static int zc_check_one_pixel(const struct g7_present *p,
                              const uint32_t *src_pixels,
                              const uint32_t *dst_pixels,
                              uint32_t dx,
                              uint32_t dy,
                              void (*invalidate_line)(void *ctx, const void *addr),
                              void *inv_ctx,
                              uint32_t *bad_x_out,
                              uint32_t *bad_y_out,
                              uint32_t *want_out,
                              uint32_t *got_out)
{
    uint32_t sx = (uint32_t)(((uint64_t)dx * (uint64_t)p->src_width) / (uint64_t)p->dst_width);
    uint32_t sy = (uint32_t)(((uint64_t)dy * (uint64_t)p->src_height) / (uint64_t)p->dst_height);
    const uint32_t *src_addr = src_pixels + (size_t)sy * (size_t)p->src_pitch + sx;
    uint32_t xrgb;
    uint32_t want;
    uint32_t got;

    if (invalidate_line != NULL)
        invalidate_line(inv_ctx, src_addr);
    xrgb = *src_addr;
    want = g7_zc_pack30_xrgb(xrgb);
    got = dst_pixels[(size_t)(p->dst_y + dy) * (size_t)p->dst_pitch + (p->dst_x + dx)];
    if (got != want) {
        if (bad_x_out != NULL) *bad_x_out = dx;
        if (bad_y_out != NULL) *bad_y_out = dy;
        if (want_out != NULL)  *want_out = want;
        if (got_out != NULL)   *got_out = got;
        return G7_ZC_ERR_VERIFY;
    }
    return G7_ZC_OK;
}

int g7_zc_verify_spot_pixels(const struct g7_present *params,
                             const uint32_t *src_pixels,
                             const uint32_t *dst_pixels,
                             uint32_t spot_cursor,
                             void (*invalidate_line)(void *ctx, const void *addr),
                             void *inv_ctx,
                             uint32_t *bad_x_out,
                             uint32_t *bad_y_out,
                             uint32_t *want_out,
                             uint32_t *got_out)
{
    uint32_t sx_list[6];
    uint32_t sy_list[6];
    uint32_t y0;
    uint32_t y1;
    uint32_t i;

    if (params == NULL || src_pixels == NULL || dst_pixels == NULL ||
        params->dst_width == 0u || params->dst_height == 0u ||
        params->row_count == 0u || params->first_row >= params->dst_height ||
        params->row_count > params->dst_height - params->first_row)
        return G7_ZC_ERR_ARGUMENT;

    y0 = params->first_row;
    y1 = y0 + params->row_count - 1u;

    /* 4 band corners + band center + rotating interior sample (<= 6 cache lines). */
    sx_list[0] = 0u;
    sy_list[0] = y0;
    sx_list[1] = params->dst_width - 1u;
    sy_list[1] = y0;
    sx_list[2] = 0u;
    sy_list[2] = y1;
    sx_list[3] = params->dst_width - 1u;
    sy_list[3] = y1;
    sx_list[4] = params->dst_width >> 1;
    sy_list[4] = y0 + (params->row_count >> 1);
    sx_list[5] = (uint32_t)(((uint64_t)spot_cursor * UINT64_C(257) + UINT64_C(13)) %
                            (uint64_t)params->dst_width);
    sy_list[5] = y0 + (uint32_t)(((uint64_t)spot_cursor * UINT64_C(131) + UINT64_C(7)) %
                                 (uint64_t)params->row_count);

    for (i = 0u; i < 6u; ++i) {
        int rc = zc_check_one_pixel(params, src_pixels, dst_pixels,
                                    sx_list[i], sy_list[i],
                                    invalidate_line, inv_ctx,
                                    bad_x_out, bad_y_out, want_out, got_out);
        if (rc != G7_ZC_OK)
            return rc;
    }
    return G7_ZC_OK;
}

void g7_zc_get_stats(const struct g7_zc_state *ctx, struct g7_zc_stats *out)
{
    if (ctx == NULL || out == NULL)
        return;
    zc_copy_mem(out, &ctx->stats, sizeof(*out));
}
