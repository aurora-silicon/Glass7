/* SPDX-License-Identifier: MIT */
/*
 * Offline behavioral E2E harness for concurrent G15C desktop compute
 * presentation (VM_present) + native G15C triangle rendering (VM_render)
 * sharing one single-context agxw_g17_job via g7_agx_shared_job.
 *
 * Links REAL Glass7 freestanding code:
 *   - src/g7_agx_shared_job.c
 *   - present/g7_present_submit.c
 *   - render/g7_render_submit.c, render/g7_render_encode.c, render/g7_depth.c
 * against REAL upstream AuroraSilicon/drivers/AppleAgxWddm/core:
 *   - agxw_g15_job.c (including agxw_g15_job_open_compute, agxw_g15_job_open,
 *     agxw_g15_job_rebind_ex, agxw_g15_job_handoff_fast,
 *     agxw_g15_job_submit_compute, agxw_g15_job_submit, agxw_g15_job_service,
 *     agxw_g15_job_fail_stop)
 *   - agxw_boot_common.c (REAL Peterson-locked agxw_boot_publish_context_common
 *     & agxw_boot_replace_context_common + ASID TLBI!)
 *   - agxw_kernel_uat.c, agx_uat.c, agxw_profile.c, agxw_contract.c,
 *     agxw_agx3_{render,compute,translate,sksm}.c, agxw_job_common.c
 * AND ALL 5 REAL Aurora Mesa AGX3B render validators plus HAL200 CDM compute
 * validation over an ASID-TLB-caching 42/42 UAT firmware responder!
 *
 * Qualification boundary: executed_on_device is always false; verifies
 * combined offline logic, isolated dual-VM ASID TLBI, upstream rebind/handoff,
 * packet conformance, fault propagation, and teardown, not live silicon.
 */

#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agx_uat.h"
#include "agxw_agx3_boot.h"
#include "agxw_agx3_job.h"
#include "agxw_agx3_translate.h"
#include "agxw_boot_common.h"
#include "agxw_g15_boot.h"
#include "agxw_g15_job.h"
#include "agxw_kernel_uat.h"
#include "agxw_profile.h"
#include "g7_agx_shared_job.h"
#include "g7_depth.h"
#include "g7_present.h"
#include "g7_present_bundle.h"
#include "g7_present_submit.h"
#include "g7_render.h"
#include "g7_render_bundle.h"
#include "g7_render_submit.h"

#include "drm-uapi/asahi_drm.h"
#include "asahi_agx3b_stream_validator.h"
#include "asahi_g15s_stream_gate.h"

#define PAGE_SZ          UINT64_C(0x4000)
#define SIM_PHYS_BASE    UINT64_C(0x10100000000)
#define SIM_MAX_ALLOCS   4096u
#define SIM_MAX_FW_MAPS  4096u
#define SIM_MAX_UAT_PGS  4096u
#define SIM_TLB_ENTRIES  512u

#define REQUIRE(cond, msg)                                                  \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
            return 1;                                                       \
        }                                                                   \
    } while (0)

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4u) << 32);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t)v);
    wr32(p + 4u, (uint32_t)(v >> 32));
}

static float bits_to_f32(uint32_t bits)
{
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

static uint8_t f32_to_unorm8(float v)
{
    if (!(v > 0.0f))
        return 0u;
    if (v >= 1.0f)
        return 255u;
    return (uint8_t)(v * 255.0f + 0.5f);
}

static uint32_t pack30_ref(uint32_t xrgb)
{
    return UINT32_C(0xc0000000) |
           (((xrgb >> 16) & 0xffu) << 22) |
           (((xrgb >> 8) & 0xffu) << 12) |
           ((xrgb & 0xffu) << 2);
}

/* ---- In-memory G15C RTKit / UAT / ASID-TLB / Peterson-TTBAT responder --- */

struct sim_alloc {
    uint64_t pa;
    uint64_t size;
    uint8_t *cpu;
    uint32_t purpose;
};

struct sim_fw_map {
    uint64_t va;
    uint64_t pa;
    uint64_t size;
};

struct sim_channel_req {
    uint64_t qinfo_va;
    uint32_t kind;
    uint16_t head;
    uint8_t  event;
};

struct sim_tlb_entry {
    uint32_t ctx;
    uint64_t page_va;
    uint64_t page_pa;
    uint64_t pte;
    uint8_t  valid;
};

struct sim_env {
    struct agxw_g17_boot boot;
    struct agxw_g15_boot_state bs;
    struct agxw_g17_job_ops jops;
    struct g7_agx_shared_job shared;

    uint8_t ttbs_mem[AGXW_G15C_TTBS_MIN];
    uint8_t handoff_mem[AGXW_G15C_HANDOFF_MIN];
    uint8_t pagetables_mem[PAGE_SZ];
    uint8_t shared_l2_mem[PAGE_SZ];

    struct sim_alloc allocs[SIM_MAX_ALLOCS];
    uint32_t alloc_count;
    uint64_t next_pa;

    struct sim_fw_map fw_maps[SIM_MAX_FW_MAPS];
    uint32_t fw_map_count;

    uint8_t *uat_pages[SIM_MAX_UAT_PGS];
    uint64_t uat_pas[SIM_MAX_UAT_PGS];
    uint32_t uat_count;

    /* Software ASID-tagged UAT TLB: stale entries persist until tlbi_asid/all! */
    struct sim_tlb_entry tlb[SIM_TLB_ENTRIES];
    uint32_t tlb_cursor;
    uint32_t tlb_hits;
    uint32_t tlb_misses;
    uint32_t tlbi_asid_calls;
    uint32_t tlbi_all_calls;

    /* Per-channel submit queue (0=TA, 1=FS, 2=CP) */
    struct sim_channel_req ch_ring[3][64];
    uint32_t ch_prod[3];
    uint32_t ch_cons[3];

    uint64_t ticks;
    uint32_t pending_polls;
    uint32_t retire_after_polls;

    /* Fault injection knobs */
    int stall_compute;
    int stall_render;
    int halt_on_poll;
    int fail_replace_context_once;
    int drop_tlbi_asid; /* negative check: verify TLB catches missing flush */

    /* Counters */
    uint32_t clean_poc_calls;
    uint32_t read_phys_calls;
    uint32_t replace_context_calls;
    uint32_t mesa_validated_frames;
    uint32_t mesa_validation_failures;
    uint32_t rendered_frames;
    uint32_t computed_frames;
    uint32_t compute_validation_failures;
    uint32_t readback_allocs;

    /* Pending TA work state */
    int has_pending_ta;
    uint32_t ta_ctx;
    uint64_t ta_vdm_base;
    uint64_t ta_next_uma;
    uint64_t ta_ppp_ctrl;
    uint64_t ta_usc_base;
};

static struct sim_env *g_sim = NULL;

static const struct agxw_g15_chip_spec g_sim_t6031_chip = {
    .chip_id = UINT32_C(0x6031),
    .gpu_generation = 15u,
    .gpu_hal_generation = 200u,
    .num_clusters = 4u,
    .cores_per_cluster = 10u,
    .work_abi = AGXW_G15_WORK_ABI_T6031,
    .is_t6031_legacy = 1u,
};

/* Exact upstream g15_ttbat_policy from agxw_g15_boot.c (Peterson lock + ASID TLBI). */
static const struct agxw_ttbat_policy g_sim_g15_ttbat_policy = {
    .min_ctx = 1u,
    .max_ctx = 63u,
    .use_handoff_lock = 1u,
    .barrier_between_ttbs = 0u,
    .clean_poc_ttbs = 1u,
    .clean_before_barrier = 1u,
    .validate_ttbs_strict = 1u,
    .publish_or_valid = 0u,
    .check_soc_held = 0u,
    .null_is_state = 1u,
    .redirect_needs_stop = 0u,
    .redirect_tlbi_all = 0u,
    .check_job_contexts = 1u,
    .lock = {
        .lock_ap_off = 0x10u,
        .lock_fw_off = 0x11u,
        .turn_off = 0x14u,
        .wait_us = 20000u,
        .max_iters = 2000000u,
        .lock_width = 1u,
        .clean_poc_len = 8u,
        .mode = AGXW_HANDOFF_PETERSON,
        .stall_on_spin = 1u,
        .timeout_status = AGXW_G17_BOOT_ERR_TIMEOUT,
    },
};

const struct agxw_g15_chip_spec *agxw_g15_chip_lookup(uint32_t chip_id)
{
    if (chip_id == UINT32_C(0x6031))
        return &g_sim_t6031_chip;
    return NULL;
}

static uint8_t *sim_phys_to_cpu(struct sim_env *s, uint64_t pa, uint64_t size)
{
    uint32_t i;
    if (s == NULL || size == 0u || pa + size < pa)
        return NULL;
    for (i = 0u; i < s->alloc_count; ++i) {
        struct sim_alloc *a = &s->allocs[i];
        if (pa >= a->pa && (pa - a->pa) <= a->size &&
            size <= a->size - (pa - a->pa))
            return a->cpu + (pa - a->pa);
    }
    for (i = 0u; i < s->uat_count; ++i) {
        if (pa >= s->uat_pas[i] && (pa - s->uat_pas[i]) <= PAGE_SZ &&
            size <= PAGE_SZ - (pa - s->uat_pas[i]))
            return s->uat_pages[i] + (pa - s->uat_pas[i]);
    }
    return NULL;
}

static uint8_t *sim_fw_to_cpu(struct sim_env *s, uint64_t fw_va, uint64_t size)
{
    uint32_t i;
    if (s == NULL || size == 0u || fw_va + size < fw_va)
        return NULL;
    for (i = 0u; i < s->fw_map_count; ++i) {
        struct sim_fw_map *m = &s->fw_maps[i];
        if (fw_va >= m->va && (fw_va - m->va) <= m->size &&
            size <= m->size - (fw_va - m->va)) {
            uint64_t pa = m->pa + (fw_va - m->va);
            return sim_phys_to_cpu(s, pa, size);
        }
    }
    return NULL;
}

static int sim_tlb_lookup(struct sim_env *s, uint32_t ctx, uint64_t page_va,
                          uint64_t *pa_out, uint64_t *pte_out)
{
    for (uint32_t i = 0u; i < SIM_TLB_ENTRIES; ++i) {
        if (s->tlb[i].valid && s->tlb[i].ctx == ctx && s->tlb[i].page_va == page_va) {
            *pa_out = s->tlb[i].page_pa;
            *pte_out = s->tlb[i].pte;
            s->tlb_hits++;
            return 1;
        }
    }
    return 0;
}

static void sim_tlb_insert(struct sim_env *s, uint32_t ctx, uint64_t page_va,
                           uint64_t page_pa, uint64_t pte)
{
    for (uint32_t i = 0u; i < SIM_TLB_ENTRIES; ++i) {
        if (s->tlb[i].valid && s->tlb[i].ctx == ctx && s->tlb[i].page_va == page_va) {
            s->tlb[i].page_pa = page_pa;
            s->tlb[i].pte = pte;
            return;
        }
    }
    uint32_t idx = s->tlb_cursor++ % SIM_TLB_ENTRIES;
    s->tlb[idx] = (struct sim_tlb_entry){ctx, page_va, page_pa, pte, 1u};
}

/* Walk REAL 42/42 UAT rooted at TTBAT[ctx] through the ASID-tagged software TLB! */
static uint8_t *sim_uat_translate_cpu(struct sim_env *s, uint32_t ctx,
                                      uint64_t gpu_va, uint64_t size,
                                      int require_write, uint64_t *pa_out)
{
    uint64_t ttb0, ttb1, root0_pa, root1_pa;
    struct agxw_kernel_uat_page root0, root1;
    struct agxw_kernel_uat_mapper vm;
    const struct ntasi_agx_uat_params geom42 = {42u, 42u};
    uint64_t first_pa = 0u;
    uint64_t page_va, end_va;
    int vm_ready = 0;

    if (s == NULL || size == 0u || gpu_va + size < gpu_va ||
        ctx >= NTASI_AGX_UAT_NUM_CONTEXTS)
        return NULL;

    ttb0 = rd64(s->ttbs_mem + (size_t)ctx * 16u + 0u);
    ttb1 = rd64(s->ttbs_mem + (size_t)ctx * 16u + 8u);
    root0_pa = ttb0 & UINT64_C(0x0000ffffffffc000);
    root1_pa = ttb1 & UINT64_C(0x0000ffffffffc000);
    if (root0_pa == 0u || root1_pa == 0u)
        return NULL;

    page_va = gpu_va & ~(PAGE_SZ - 1u);
    end_va = (gpu_va + size - 1u) & ~(PAGE_SZ - 1u);

    for (uint64_t cur = page_va; cur <= end_va; cur += PAGE_SZ) {
        uint64_t pa = 0u;
        uint64_t pte = 0u;
        if (!sim_tlb_lookup(s, ctx, cur, &pa, &pte)) {
            if (!vm_ready) {
                if (s->boot.config.uat_ops.resolve_page(s->boot.config.uat_ops.context,
                                                        root0_pa, &root0) != 0 ||
                    s->boot.config.uat_ops.resolve_page(s->boot.config.uat_ops.context,
                                                        root1_pa, &root1) != 0)
                    return NULL;
                agxw_kernel_uat_init(&vm, &s->boot.config.uat_ops);
                if (agxw_kernel_uat_configure_geometry(&vm, &root0, &root1,
                                                       UINT64_C(0x4000),
                                                       (UINT64_C(1) << 42) - UINT64_C(0x8000),
                                                       &geom42) != AGXW_KERNEL_UAT_OK)
                    return NULL;
                vm_ready = 1;
            }
            if (agxw_kernel_uat_translate(&vm, cur, &pa, &pte) != AGXW_KERNEL_UAT_OK)
                return NULL;
            s->tlb_misses++;
            sim_tlb_insert(s, ctx, cur, pa, pte);
        }
        /* Apple AGX UAT PROT_GPU_RW uses AP=2 + UXN=1 (bit 54); RO/UX has UXN=0. */
        if (require_write && ((pte >> 54) & 1u) == 0u)
            return NULL;
        if (cur == page_va) {
            first_pa = pa + (gpu_va & (PAGE_SZ - 1u));
        } else {
            uint64_t expected_pa = (first_pa & ~(PAGE_SZ - 1u)) + (cur - page_va);
            if (pa != expected_pa)
                return NULL;
        }
    }
    if (pa_out != NULL)
        *pa_out = first_pa;
    return sim_phys_to_cpu(s, first_pa, size);
}

/* ---- Mesa AGX3B validator callbacks over live UAT + ASID-TLB ------------ */

struct uat_mesa_ctx {
    struct sim_env *sim;
    uint32_t ctx;
};

static bool uat_mesa_read(void *data, uint64_t address, void *dst, size_t size)
{
    struct uat_mesa_ctx *u = (struct uat_mesa_ctx *)data;
    if (u == NULL || size == 0u || address + size < address)
        return false;
    uint8_t *out = (uint8_t *)dst;
    size_t done = 0u;
    while (done < size) {
        uint64_t va = address + done;
        size_t chunk = (size_t)(PAGE_SZ - (va & (PAGE_SZ - 1u)));
        if (chunk > size - done)
            chunk = size - done;
        uint8_t *src = sim_uat_translate_cpu(u->sim, u->ctx, va, chunk, 0, NULL);
        if (src == NULL)
            return false;
        memcpy(out + done, src, chunk);
        done += chunk;
    }
    return true;
}

static bool uat_mesa_owned(void *data, uint64_t address, size_t size)
{
    struct uat_mesa_ctx *u = (struct uat_mesa_ctx *)data;
    if (u == NULL || size == 0u || address + size < address)
        return false;
    size_t done = 0u;
    while (done < size) {
        uint64_t va = address + done;
        size_t chunk = (size_t)(PAGE_SZ - (va & (PAGE_SZ - 1u)));
        if (chunk > size - done)
            chunk = size - done;
        if (sim_uat_translate_cpu(u->sim, u->ctx, va, chunk, 0, NULL) == NULL)
            return false;
        done += chunk;
    }
    return true;
}

static bool uat_mesa_span(void *data, uint64_t address, size_t *available)
{
    struct uat_mesa_ctx *u = (struct uat_mesa_ctx *)data;
    if (u == NULL || available == NULL)
        return false;
    uint64_t va = address;
    size_t total = 0u;
    const size_t cap = 64u * 1024u;
    while (total < cap) {
        size_t chunk = (size_t)(PAGE_SZ - (va & (PAGE_SZ - 1u)));
        if (sim_uat_translate_cpu(u->sim, u->ctx, va, 1u, 0, NULL) == NULL)
            break;
        total += chunk;
        va += chunk;
    }
    if (total == 0u)
        return false;
    *available = total;
    return true;
}

/* ---- Software HAL200 Compute Engine (reads strictly through UAT+TLB) ---- */

static int sim_validate_and_compute(struct sim_env *s, const uint8_t *cp_work)
{
    uint32_t ctx = rd32(cp_work + 0x0cu);
    uint16_t reg_cnt = rd16(cp_work + 0x728u);
    uint64_t cdm_base = 0u;
    uint64_t cdm_end = rd64(cp_work + 0x7a0u) + 4u;

    for (uint16_t r = 0u; r < reg_cnt && r < 90u; ++r) {
        uint32_t sel = rd32(cp_work + 0x20u + (size_t)r * 12u);
        uint64_t val = rd64(cp_work + 0x20u + (size_t)r * 12u + 4u);
        if (sel == 0x1a420u) {
            cdm_base = val;
            break;
        }
    }
    if (cdm_base == 0u || cdm_end != cdm_base + G7P_CDM_DISPATCH_BYTES) {
        s->compute_validation_failures++;
        return -1;
    }

    /* Verify PRESENT USC code is mapped at colliding 0x100_0010_0000 via UAT+TLB! */
    const uint8_t *usc = sim_uat_translate_cpu(s, ctx, G7P_USC_CODE_VA, 64u, 0, NULL);
    if (usc == NULL || memcmp(usc, g7_present_compiled_bundle.usc_code_image, 64u) != 0) {
        s->compute_validation_failures++;
        return -1;
    }

    /* Decode HAL200 CDM direct dispatch stream via UAT+TLB. */
    const uint8_t *cdm = sim_uat_translate_cpu(s, ctx, cdm_base, G7P_CDM_DISPATCH_BYTES, 0, NULL);
    if (cdm == NULL) {
        s->compute_validation_failures++;
        return -1;
    }
    uint32_t w0 = rd32(cdm + 0x00u);
    uint32_t w1 = rd32(cdm + 0x04u);
    uint32_t w2 = rd32(cdm + 0x08u);
    uint32_t w3 = rd32(cdm + 0x0cu);
    uint32_t gx = rd32(cdm + 0x10u);
    uint32_t gy = rd32(cdm + 0x14u);
    uint32_t gz = rd32(cdm + 0x18u);
    uint32_t lx = rd32(cdm + 0x1cu);
    uint32_t ly = rd32(cdm + 0x20u);
    uint32_t lz = rd32(cdm + 0x24u);
    uint32_t bar = rd32(cdm + 0x28u);
    uint32_t term = rd32(cdm + 0x2cu);

    const struct g7_present_shader_meta *m = &g7_present_compiled_bundle.meta;
    uint32_t want_w0 = m->cdm_header_hal200[0];
    if (gy < 2u && gz < 2u)
        want_w0 &= UINT32_C(0xfff1ffff);
    if (w0 != want_w0 || w1 != m->cdm_header_hal200[1] ||
        w2 != m->cdm_header_hal200[2] || w3 != m->cdm_header_hal200[3] ||
        lx != 8u || ly != 8u || lz != 1u || gz != 1u ||
        bar != UINT32_C(0x600215fe) || term != UINT32_C(0x40000000)) {
        s->compute_validation_failures++;
        return -1;
    }

    /* Verify IOTO program referenced by HAL200 header via UAT+TLB. */
    const uint8_t *ioto = sim_uat_translate_cpu(s, ctx, m->ioto_va, m->ioto_bytes, 0, NULL);
    if (ioto == NULL || memcmp(ioto, g7_present_compiled_bundle.ioto_program, m->ioto_bytes) != 0) {
        s->compute_validation_failures++;
        return -1;
    }

    /* Read g7_present params from colliding 0x40_0000_0000 via UAT+TLB! */
    const uint8_t *praw = sim_uat_translate_cpu(s, ctx, G7P_PARAMS_VA, sizeof(struct g7_present), 0, NULL);
    if (praw == NULL) {
        s->compute_validation_failures++;
        return -1;
    }
    struct g7_present p;
    p.src_width  = rd32(praw + 0x00u);
    p.src_height = rd32(praw + 0x04u);
    p.src_pitch  = rd32(praw + 0x08u);
    p.dst_width  = rd32(praw + 0x0cu);
    p.dst_height = rd32(praw + 0x10u);
    p.dst_pitch  = rd32(praw + 0x14u);
    p.dst_x      = rd32(praw + 0x18u);
    p.dst_y      = rd32(praw + 0x1cu);
    p.first_row  = rd32(praw + 0x20u);
    p.row_count  = rd32(praw + 0x24u);

    if (p.dst_width == 0u || p.row_count == 0u || gx < p.dst_width || gy < p.row_count) {
        s->compute_validation_failures++;
        return -1;
    }

    /* Verify render's exclusive VDM VA is UNMAPPED in VM_present! */
    if (sim_uat_translate_cpu(s, ctx, G7R_VDM_VA, 4u, 0, NULL) != NULL) {
        s->compute_validation_failures++;
        return -1;
    }

    /* Execute exact g7_present.comp shader through UAT+TLB:
     *   src @ 0x50_0000_0000 (RO), dst @ colliding 0x60_0000_0000 (RW)! */
    const uint32_t *src = (const uint32_t *)(const void *)sim_uat_translate_cpu(
        s, ctx, G7P_SRC_VA, (uint64_t)p.src_height * p.src_pitch * 4u, 0, NULL);
    uint32_t *dst = (uint32_t *)(void *)sim_uat_translate_cpu(
        s, ctx, G7P_DST_VA,
        (uint64_t)(p.dst_y + p.first_row + p.row_count) * p.dst_pitch * 4u, 1, NULL);
    if (src == NULL || dst == NULL) {
        s->compute_validation_failures++;
        return -1;
    }

    for (uint32_t dy = 0u; dy < p.row_count; ++dy) {
        uint32_t out_y = p.first_row + dy;
        uint32_t sy = (uint32_t)(((uint64_t)out_y * p.src_height) / p.dst_height);
        for (uint32_t dx = 0u; dx < p.dst_width; ++dx) {
            uint32_t sx = (uint32_t)(((uint64_t)dx * p.src_width) / p.dst_width);
            uint32_t xrgb = src[(size_t)sy * p.src_pitch + sx];
            dst[(size_t)(p.dst_y + out_y) * p.dst_pitch + (p.dst_x + dx)] = pack30_ref(xrgb);
        }
    }

    s->computed_frames++;
    return 0;
}

/* ---- Software Render Engine + ALL 5 Mesa AGX3B Validators --------------- */

static int sim_edge_top_left(double dx, double dy)
{
    return (dy < 0.0) || (dy == 0.0 && dx > 0.0);
}

static uint32_t sim_pack_color(const uint8_t swz[4],
                               uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    uint8_t rgba[4] = {r, g, b, a};
    uint32_t out = 0u;
    for (uint32_t c = 0u; c < 4u; ++c)
        out |= (uint32_t)rgba[swz[c] & 3u] << (c * 8u);
    return out;
}

static int sim_validate_and_rasterize(struct sim_env *s, const uint8_t *fs_work)
{
    uint32_t ctx = rd32(fs_work + 0x0cu);
    uint32_t width = rd32(fs_work + 0x9c8u);
    uint32_t height = rd32(fs_work + 0x9ccu);
    uint64_t dbias_base = rd64(fs_work + 0x7a0u);
    uint64_t scissor_base = rd64(fs_work + 0x7b0u);
    uint64_t oq_base = rd64(fs_work + 0x7c0u);
    uint64_t bg_rsrc = rd64(fs_work + 0x8f8u);
    uint64_t bg_addr = rd64(fs_work + 0x900u);
    uint64_t eot_rsrc = rd64(fs_work + 0x9f4u);
    uint64_t eot_addr = rd64(fs_work + 0x9fcu);
    uint64_t depth_base = rd64(fs_work + 0x948u);
    uint32_t depth_stride = (uint32_t)rd64(fs_work + 0x950u);
    uint32_t depth_clear_bits = rd32(fs_work + 0xa28u);
    uint32_t depth_dims = (uint32_t)rd64(fs_work + 0xa50u);

    /* Verify RENDER USC code is mapped at colliding 0x100_0010_0000 via UAT+TLB! */
    const uint8_t *usc = sim_uat_translate_cpu(s, ctx, G7R_USC_CODE_VA, 64u, 0, NULL);
    if (usc == NULL || memcmp(usc, g7_render_compiled_bundle.usc_code_image, 64u) != 0) {
        s->mesa_validation_failures++;
        return -1;
    }

    /* Verify present's exclusive SRC VA is UNMAPPED in VM_render! */
    if (sim_uat_translate_cpu(s, ctx, G7P_SRC_VA, 4u, 0, NULL) != NULL) {
        s->mesa_validation_failures++;
        return -1;
    }

    struct drm_asahi_cmd_render cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.flags = (1u << 1) | (1u << 2);
    if ((bg_rsrc >> 32) != 0u || (eot_rsrc >> 32) != 0u)
        cmd.flags |= (1u << 4);
    cmd.isp_zls_pixels = depth_dims;
    cmd.vdm_ctrl_stream_base = s->ta_vdm_base;
    cmd.isp_scissor_base = scissor_base;
    cmd.isp_dbias_base = dbias_base;
    cmd.isp_oclqry_base = oq_base;
    cmd.depth.base = depth_base;
    cmd.depth.stride = depth_stride;
    cmd.ppp_multisamplectl = G7R_PPP_MULTISAMPLECTL_1X;
    cmd.ppp_ctrl = (uint32_t)s->ta_ppp_ctrl;
    cmd.width_px = (uint16_t)width;
    cmd.height_px = (uint16_t)height;
    cmd.layers = 1u;
    cmd.utile_width_px = 32u;
    cmd.utile_height_px = 32u;
    cmd.samples = 1u;
    cmd.sample_size_B = 8u;
    cmd.isp_merge_upper_x = g7r_isp_merge_upper_bits(width);
    cmd.isp_merge_upper_y = g7r_isp_merge_upper_bits(height);
    cmd.bg.usc = (uint32_t)(bg_addr - s->ta_usc_base) | 4u;
    cmd.bg.rsrc_spec = (uint32_t)bg_rsrc;
    cmd.eot.usc = (uint32_t)(eot_addr - s->ta_usc_base) | 4u;
    cmd.eot.rsrc_spec = (uint32_t)eot_rsrc;
    cmd.partial_bg = cmd.bg;
    cmd.partial_eot = cmd.eot;
    cmd.isp_bgobjdepth = depth_clear_bits;
    cmd.isp_bgobjvals = G7R_ISP_BGOBJVALS_DEFAULT;
    cmd.bg_eot_rsrc_spec_hi = (uint32_t)(eot_rsrc >> 32);
    cmd.bg_rsrc_spec_hi = (uint32_t)(bg_rsrc >> 32);
    cmd.bg_partial_rsrc_spec_hi = (uint32_t)(bg_rsrc >> 32);

    /* Run ALL 5 REAL Aurora Mesa AGX3B validators over live UAT + ASID-TLB! */
    struct uat_mesa_ctx uctx = {s, ctx};
    struct asahi_g17p_stream_memory m_mem = {
        .data = &uctx,
        .read = uat_mesa_read,
        .owned = uat_mesa_owned,
        .span = uat_mesa_span,
        .verbose = false,
        .strict_descriptors = 0u,
    };
    struct asahi_g17p_stream_config m_cfg = {
        .root = cmd.vdm_ctrl_stream_base,
        .scissor_base = cmd.isp_scissor_base,
        .depth_bias_base = cmd.isp_dbias_base,
    };
    struct asahi_g17p_stream_stats m_stats;
    memset(&m_stats, 0, sizeof(m_stats));

    if (!asahi_g17p_stream_validate(&m_mem, &m_cfg, &m_stats) ||
        !asahi_g17p_render_aux_validate(&m_mem, &cmd) ||
        !asahi_g15_render_zls_validate(&cmd, 0u) ||
        !asahi_g15s_render_packet_validate(&cmd, &cmd, sizeof(cmd), 0u)) {
        s->mesa_validation_failures++;
        return -1;
    }
    {
        struct asahi_g15s_gate_memory g_mem = {
            .data = &uctx,
            .read = uat_mesa_read,
            .verbose = false,
        };
        if (!asahi_g15s_vdm_gate(&g_mem, cmd.vdm_ctrl_stream_base)) {
            s->mesa_validation_failures++;
            return -1;
        }
    }
    s->mesa_validated_frames++;

    /* Decode PBE + clear + VB ptr from colliding 0x40_0000_0000 via UAT+TLB! */
    uint8_t pbe[32], clear_raw[16], vs_unif_raw[8];
    if (!uat_mesa_read(&uctx, G7R_DATA_VA + G7R_PBE_OFF, pbe, sizeof(pbe)) ||
        !uat_mesa_read(&uctx, G7R_DATA_VA + G7R_CLEAR_COLOR_OFF, clear_raw, sizeof(clear_raw)) ||
        !uat_mesa_read(&uctx, G7R_DATA_VA + G7R_VS_UNIFORM_OFF, vs_unif_raw, sizeof(vs_unif_raw)))
        return -1;

    uint64_t pbe_w0 = rd64(pbe + 0u);
    uint64_t pbe_w1 = rd64(pbe + 8u);
    uint8_t swz[4] = {
        (uint8_t)((pbe_w0 >> 16) & 3u),
        (uint8_t)((pbe_w0 >> 18) & 3u),
        (uint8_t)((pbe_w0 >> 20) & 3u),
        (uint8_t)((pbe_w0 >> 22) & 3u),
    };
    uint32_t pbe_w = (uint32_t)(((pbe_w0 >> 24) & 0x3fffu) + 1u);
    uint32_t pbe_h = (uint32_t)(((pbe_w0 >> 38) & 0x3fffu) + 1u);
    uint64_t color_va = (pbe_w1 & ((UINT64_C(1) << 40) - 1u)) << 4;
    uint32_t stride_B = (uint32_t)(((pbe_w1 >> 40) & 0x1fffffu) + 16u);
    uint64_t vb_va = rd64(vs_unif_raw);

    if (pbe_w != width || pbe_h != height || (uint64_t)stride_B * height > G7R_COLOR_SIZE)
        return -1;

    /* Translate color surface at colliding 0x60_0000_0000 (RW) via UAT+TLB! */
    uint8_t *color_cpu = sim_uat_translate_cpu(s, ctx, color_va,
                                               (uint64_t)stride_B * height, 1, NULL);
    if (color_cpu == NULL)
        return -1;

    uint32_t clear_px = sim_pack_color(
        swz,
        f32_to_unorm8(bits_to_f32(rd32(clear_raw + 0u))),
        f32_to_unorm8(bits_to_f32(rd32(clear_raw + 4u))),
        f32_to_unorm8(bits_to_f32(rd32(clear_raw + 8u))),
        f32_to_unorm8(bits_to_f32(rd32(clear_raw + 12u))));

    for (uint32_t y = 0u; y < height; ++y) {
        uint32_t *row = (uint32_t *)(void *)(color_cpu + (size_t)y * stride_B);
        for (uint32_t x = 0u; x < width; ++x)
            row[x] = clear_px;
    }

    uint64_t cur = cmd.vdm_ctrl_stream_base;
    for (;;) {
        uint8_t wbuf[4];
        if (!uat_mesa_read(&uctx, cur, wbuf, 4u))
            return -1;
        uint32_t w0 = rd32(wbuf);
        if (w0 == G7R_VDM_STREAM_TERMINATE)
            break;
        if (w0 == G7R_VDM_BARRIER_G15C) {
            cur += 4u;
            continue;
        }
        if (w0 == (3u << 8)) {
            cur += 8u;
            continue;
        }
        if (w0 == G7R_VDM_STATE_UPDATE_HEADER) {
            uint8_t draw_pkt[116];
            if (!uat_mesa_read(&uctx, cur, draw_pkt, sizeof(draw_pkt)))
                return -1;
            cur += sizeof(draw_pkt);
            if (rd32(draw_pkt + 28u) != G7R_VDM_BIND_TAIL_HEADER)
                return -1;
            uint32_t vp_c = rd32(draw_pkt + 28u + 44u);
            uint32_t draw_w0 = rd32(draw_pkt + 100u);
            uint32_t vtx_cnt = rd32(draw_pkt + 104u);
            uint32_t vtx_start = rd32(draw_pkt + 112u);

            uint8_t vp_raw[40];
            if (!uat_mesa_read(&uctx, G7R_COMPACT_BASE + vp_c, vp_raw, sizeof(vp_raw)))
                return -1;
            double vp_tx = (double)bits_to_f32(rd32(vp_raw + 16u));
            double vp_sx = (double)bits_to_f32(rd32(vp_raw + 20u));
            double vp_ty = (double)bits_to_f32(rd32(vp_raw + 24u));
            double vp_sy = (double)bits_to_f32(rd32(vp_raw + 28u));

            uint32_t prim = (draw_w0 >> 8) & 0xffu;
            if (prim == G7R_PRIM_TRIANGLES && vtx_cnt >= 3u) {
                for (uint32_t t = 0u; t + 2u < vtx_cnt; t += 3u) {
                    struct g7_render_vertex v[3];
                    if (!uat_mesa_read(&uctx,
                                       vb_va + (uint64_t)(vtx_start + t) * sizeof(v[0]),
                                       v, sizeof(v)))
                        return -1;
                    double sx[3], sy[3];
                    float cr[3], cg[3], cb[3], ca[3];
                    for (int k = 0; k < 3; ++k) {
                        double w = (double)bits_to_f32(v[k].pos_bits[3]);
                        sx[k] = vp_tx + vp_sx * ((double)bits_to_f32(v[k].pos_bits[0]) / w);
                        sy[k] = vp_ty + vp_sy * ((double)bits_to_f32(v[k].pos_bits[1]) / w);
                        cr[k] = bits_to_f32(v[k].color_bits[0]);
                        cg[k] = bits_to_f32(v[k].color_bits[1]);
                        cb[k] = bits_to_f32(v[k].color_bits[2]);
                        ca[k] = bits_to_f32(v[k].color_bits[3]);
                    }
                    double area = (sx[1] - sx[0]) * (sy[2] - sy[0]) -
                                  (sy[1] - sy[0]) * (sx[2] - sx[0]);
                    if (area == 0.0)
                        continue;
                    int i0 = 0, i1 = 1, i2 = 2;
                    if (area < 0.0) {
                        i1 = 2;
                        i2 = 1;
                        area = -area;
                    }
                    int tl01 = sim_edge_top_left(sx[i1] - sx[i0], sy[i1] - sy[i0]);
                    int tl12 = sim_edge_top_left(sx[i2] - sx[i1], sy[i2] - sy[i1]);
                    int tl20 = sim_edge_top_left(sx[i0] - sx[i2], sy[i0] - sy[i2]);

                    for (uint32_t y = 0u; y < height; ++y) {
                        double py = (double)y + 0.5;
                        uint32_t *row = (uint32_t *)(void *)(color_cpu + (size_t)y * stride_B);
                        for (uint32_t x = 0u; x < width; ++x) {
                            double px = (double)x + 0.5;
                            double e0 = (sx[i1] - sx[i0]) * (py - sy[i0]) -
                                        (sy[i1] - sy[i0]) * (px - sx[i0]);
                            double e1 = (sx[i2] - sx[i1]) * (py - sy[i1]) -
                                        (sy[i2] - sy[i1]) * (px - sx[i1]);
                            double e2 = (sx[i0] - sx[i2]) * (py - sy[i2]) -
                                        (sy[i0] - sy[i2]) * (px - sx[i2]);
                            if (!((e0 > 0.0 || (e0 == 0.0 && tl01)) &&
                                  (e1 > 0.0 || (e1 == 0.0 && tl12)) &&
                                  (e2 > 0.0 || (e2 == 0.0 && tl20))))
                                continue;
                            double w0b = e1 / area;
                            double w1b = e2 / area;
                            double w2b = e0 / area;
                            row[x] = sim_pack_color(
                                swz,
                                f32_to_unorm8((float)(w0b * cr[i0] + w1b * cr[i1] + w2b * cr[i2])),
                                f32_to_unorm8((float)(w0b * cg[i0] + w1b * cg[i1] + w2b * cg[i2])),
                                f32_to_unorm8((float)(w0b * cb[i0] + w1b * cb[i1] + w2b * cb[i2])),
                                f32_to_unorm8((float)(w0b * ca[i0] + w1b * ca[i1] + w2b * ca[i2])));
                        }
                    }
                }
            }
            continue;
        }
        return -1;
    }

    s->rendered_frames++;
    return 0;
}

static void sim_process_channel(struct sim_env *s, uint32_t ch)
{
    while (s->ch_cons[ch] < s->ch_prod[ch]) {
        struct sim_channel_req *req = &s->ch_ring[ch][s->ch_cons[ch] % 64u];
        uint8_t *qi = sim_fw_to_cpu(s, req->qinfo_va, 0x100u);
        if (qi == NULL) {
            s->bs.halted = 1u;
            return;
        }
        uint64_t qstate_va = rd64(qi + 0x00u);
        uint64_t ring_va = rd64(qi + 0x08u);
        uint64_t sched_va = rd64(qi + 0x78u);
        uint8_t *qs = sim_fw_to_cpu(s, qstate_va, 0x60u);
        uint8_t *ring = sim_fw_to_cpu(s, ring_va, 128u * 8u);
        uint8_t *sc = sim_fw_to_cpu(s, sched_va, 0x10u);
        if (qs == NULL || ring == NULL || sc == NULL) {
            s->bs.halted = 1u;
            return;
        }
        uint32_t rd = rd32(qs + 0x30u);
        uint32_t wr = rd32(qs + 0x40u);
        while (rd != wr) {
            uint64_t entry_va = rd64(ring + (size_t)rd * 8u);
            uint8_t *ent = sim_fw_to_cpu(s, entry_va, 0x40u);
            if (ent == NULL) {
                s->bs.halted = 1u;
                return;
            }
            uint32_t wtype = rd32(ent + 0x00u);
            if (ch == AGXW_G15_CHANNEL_TA &&
                (((rd32(sc + 0x00u) >> 16) & 0xffu) != 4u) && wtype != 0u) {
                wr32(sc + 0x00u, UINT32_C(0x00040101));
            } else if (ch == AGXW_G15_CHANNEL_TA && wtype == 0u) {
                uint8_t *w = sim_fw_to_cpu(s, entry_va, 0x940u);
                if (w == NULL) { s->bs.halted = 1u; return; }
                uint64_t user_st_va = rd64(w + 0x878u);
                uint64_t fw_st_va = rd64(w + 0x880u);
                uint32_t target = rd32(w + 0x888u);
                uint64_t ts_s_va = rd64(w + 0x8c8u);
                uint64_t ts_e_va = rd64(w + 0x8d0u);
                uint64_t scene_va = rd64(w + 0x28u);
                uint8_t *scene = sim_fw_to_cpu(s, scene_va, 0x520u);
                uint16_t reg_cnt = rd16(w + 0x748u);
                s->ta_ctx = rd32(w + 0x0cu);
                s->ta_vdm_base = 0u;
                s->ta_ppp_ctrl = G7R_CR_PPP_CTRL_DEFAULT;
                s->ta_usc_base = G7R_USC_HELPER_VA;
                for (uint16_t r = 0u; r < reg_cnt && r < 90u; ++r) {
                    uint32_t sel = rd32(w + 0x40u + (size_t)r * 12u);
                    uint64_t val = rd64(w + 0x40u + (size_t)r * 12u + 4u);
                    if (sel == 0x1c880u)
                        s->ta_vdm_base = G7R_COMPACT_BASE + val;
                    else if (sel == 0x10121u)
                        s->ta_ppp_ctrl = val;
                    else if (sel == 0x10061u)
                        s->ta_usc_base = val;
                }
                s->ta_next_uma = (scene != NULL) ? rd64(scene + 0x500u) : 0u;
                s->has_pending_ta = 1;
                {
                    uint8_t *ts_s = sim_fw_to_cpu(s, ts_s_va, 8u);
                    uint8_t *ts_e = sim_fw_to_cpu(s, ts_e_va, 8u);
                    uint8_t *ust = sim_fw_to_cpu(s, user_st_va, 4u);
                    uint8_t *fst = sim_fw_to_cpu(s, fw_st_va, 4u);
                    if (ts_s) wr64(ts_s, s->ticks + 100u);
                    if (ts_e) wr64(ts_e, s->ticks + 400u);
                    if (fst) wr32(fst, target);
                    if (ust) wr32(ust, target);
                }
            } else if (ch == AGXW_G15_CHANNEL_FS && wtype == 1u) {
                uint8_t *w = sim_fw_to_cpu(s, entry_va, 0xca0u);
                if (w == NULL) { s->bs.halted = 1u; return; }
                uint64_t user_st_va = rd64(w + 0xbc0u);
                uint64_t fw_st_va = rd64(w + 0xbc8u);
                uint32_t target = rd32(w + 0xbd0u);
                uint64_t ts_s_va = rd64(w + 0xc10u);
                uint64_t ts_e_va = rd64(w + 0xc18u);
                uint64_t uma_va = rd64(w + 0xc46u);

                if (sim_validate_and_rasterize(s, w) != 0) {
                    s->bs.halted = 1u;
                    return;
                }
                {
                    uint8_t *ts_s = sim_fw_to_cpu(s, ts_s_va, 8u);
                    uint8_t *ts_e = sim_fw_to_cpu(s, ts_e_va, 8u);
                    uint8_t *ust = sim_fw_to_cpu(s, user_st_va, 4u);
                    uint8_t *fst = sim_fw_to_cpu(s, fw_st_va, 4u);
                    uint8_t *uma = sim_fw_to_cpu(s, uma_va, 0xa0u);
                    if (ts_s) wr64(ts_s, s->ticks + 500u);
                    if (ts_e) wr64(ts_e, s->ticks + 1200u);
                    if (uma && s->has_pending_ta)
                        wr64(uma + 0x54u, s->ta_next_uma);
                    if (fst) wr32(fst, target);
                    if (ust) wr32(ust, target);
                }
                s->has_pending_ta = 0;
            } else if (ch == AGXW_G15_CHANNEL_COMPUTE && wtype == 3u) {
                uint8_t *w = sim_fw_to_cpu(s, entry_va, 0xc00u);
                if (w == NULL) { s->bs.halted = 1u; return; }
                uint64_t user_st_va = rd64(w + 0x800u);
                uint64_t fw_st_va = rd64(w + 0x808u);
                uint32_t target = rd32(w + 0x810u);
                uint64_t ts_s_va = rd64(w + 0x834u);
                uint64_t ts_e_va = rd64(w + 0x83cu);
                uint64_t cp_desc_va = rd64(w + 0x86au);

                if (sim_validate_and_compute(s, w) != 0) {
                    s->bs.halted = 1u;
                    return;
                }
                {
                    uint8_t *ts_s = sim_fw_to_cpu(s, ts_s_va, 8u);
                    uint8_t *ts_e = sim_fw_to_cpu(s, ts_e_va, 8u);
                    uint8_t *ust = sim_fw_to_cpu(s, user_st_va, 4u);
                    uint8_t *fst = sim_fw_to_cpu(s, fw_st_va, 4u);
                    uint8_t *cp_desc = sim_fw_to_cpu(s, cp_desc_va, 0xa0u);
                    if (ts_s) wr64(ts_s, s->ticks + 200u);
                    if (ts_e) wr64(ts_e, s->ticks + 900u);
                    if (cp_desc) wr64(cp_desc + 0x54u, rd64(cp_desc + 0x54u) + 1u);
                    if (fst) wr32(fst, target);
                    if (ust) wr32(ust, target);
                }
            }
            rd = (rd + 1u) % 128u;
            wr32(qs + 0x30u, rd);
        }
        s->ch_cons[ch]++;
    }
}

/* ---- Platform callbacks & REAL Peterson TTBAT hooks --------------------- */

static uint32_t sim_read32(void *c, uint32_t w, uint32_t o) { (void)c; (void)w; (void)o; return 0u; }
static void sim_write32(void *c, uint32_t w, uint32_t o, uint32_t v) { (void)c; (void)w; (void)o; (void)v; }
static uint64_t sim_read64(void *c, uint32_t w, uint32_t o) { (void)c; (void)w; (void)o; return 0u; }
static void sim_write64(void *c, uint32_t w, uint32_t o, uint64_t v) { (void)c; (void)w; (void)o; (void)v; }

static void sim_sleep_us(void *ctx, uint32_t us)
{
    struct sim_env *s = (struct sim_env *)ctx;
    if (s != NULL)
        s->ticks += (uint64_t)us * UINT64_C(24);
}

static uint64_t sim_counter(void *ctx)
{
    struct sim_env *s = (struct sim_env *)ctx;
    if (s == NULL)
        return 0u;
    s->ticks += 12u;
    return s->ticks;
}

static void sim_barrier(void *ctx) { (void)ctx; }

static void sim_tlbi_all(void *ctx)
{
    struct sim_env *s = (struct sim_env *)ctx;
    if (s == NULL)
        return;
    s->tlbi_all_calls++;
    memset(s->tlb, 0, sizeof(s->tlb));
}

static void sim_tlbi_asid(void *ctx, uint32_t asid)
{
    struct sim_env *s = (struct sim_env *)ctx;
    if (s == NULL)
        return;
    s->tlbi_asid_calls++;
    if (s->drop_tlbi_asid)
        return;
    for (uint32_t i = 0u; i < SIM_TLB_ENTRIES; ++i) {
        if (s->tlb[i].valid && s->tlb[i].ctx == asid)
            s->tlb[i].valid = 0u;
    }
}

static int sim_alloc_dma(void *c, uint32_t r, uint8_t e, uint64_t n, uint64_t *p)
{ (void)c; (void)r; (void)e; (void)n; (void)p; return -1; }

static void sim_clean_poc(void *ctx, const void *p, size_t n)
{
    struct sim_env *s = (struct sim_env *)ctx;
    (void)p; (void)n;
    if (s != NULL)
        s->clean_poc_calls++;
}

static int32_t sim_uat_alloc(void *ctx, uint32_t level, struct agxw_kernel_uat_page *out)
{
    struct sim_env *s = (struct sim_env *)ctx;
    (void)level;
    if (s == NULL || out == NULL || s->uat_count >= SIM_MAX_UAT_PGS)
        return -1;
    uint8_t *pg = (uint8_t *)calloc(1u, PAGE_SZ);
    if (pg == NULL)
        return -1;
    uint32_t idx = s->uat_count++;
    uint64_t pa = s->next_pa;
    s->next_pa += PAGE_SZ;
    s->uat_pages[idx] = pg;
    s->uat_pas[idx] = pa;
    out->physical_address = pa;
    out->cpu_cookie = (uint64_t)(uintptr_t)pg;
    out->platform_cookie = (uint64_t)(idx + 1u);
    return 0;
}

static void sim_uat_free(void *ctx, const struct agxw_kernel_uat_page *page)
{ (void)ctx; (void)page; }

static int32_t sim_uat_read64(void *ctx, const struct agxw_kernel_uat_page *page,
                              uint32_t off, uint64_t *out)
{
    (void)ctx;
    if (page == NULL || page->cpu_cookie == 0u || out == NULL ||
        (off & 7u) != 0u || off > PAGE_SZ - 8u)
        return -1;
    *out = rd64((const uint8_t *)(uintptr_t)page->cpu_cookie + off);
    return 0;
}

static int32_t sim_uat_write64(void *ctx, const struct agxw_kernel_uat_page *page,
                               uint32_t off, uint64_t value)
{
    (void)ctx;
    if (page == NULL || page->cpu_cookie == 0u ||
        (off & 7u) != 0u || off > PAGE_SZ - 8u)
        return -1;
    wr64((uint8_t *)(uintptr_t)page->cpu_cookie + off, value);
    return 0;
}

static int32_t sim_uat_resolve(void *ctx, uint64_t pa, struct agxw_kernel_uat_page *out)
{
    struct sim_env *s = (struct sim_env *)ctx;
    if (s == NULL || out == NULL)
        return -1;
    for (uint32_t i = 0u; i < s->uat_count; ++i) {
        if (s->uat_pas[i] == pa) {
            out->physical_address = pa;
            out->cpu_cookie = (uint64_t)(uintptr_t)s->uat_pages[i];
            out->platform_cookie = (uint64_t)(i + 1u);
            return 0;
        }
    }
    return -1;
}

static int sim_job_alloc(void *ctx, uint32_t purpose, uint64_t bytes,
                         struct agxw_g17_job_memory *out)
{
    struct sim_env *s = (struct sim_env *)ctx;
    if (s == NULL || out == NULL || bytes == 0u || (bytes & (PAGE_SZ - 1u)) != 0u)
        return -1;
    if (s->alloc_count >= SIM_MAX_ALLOCS)
        return -1;
    uint8_t *buf = (uint8_t *)calloc(1u, (size_t)bytes);
    if (buf == NULL)
        return -1;
    uint64_t pa = s->next_pa;
    s->next_pa += bytes;
    s->allocs[s->alloc_count++] = (struct sim_alloc){pa, bytes, buf, purpose};
    if (purpose == G7P_MEM_READBACK)
        s->readback_allocs++;
    out->cpu = buf;
    out->physical = pa;
    out->bytes = bytes;
    return 0;
}

/* Enforces the EXACT 48-byte single-page limit of g7_agx_platform.c::physical_read. */
static int sim_read_phys(void *ctx, uint64_t pa, void *out, uint32_t n)
{
    struct sim_env *s = (struct sim_env *)ctx;
    if (s == NULL || out == NULL || n == 0u || n > 48u ||
        (pa & (PAGE_SZ - 1u)) + n > PAGE_SZ)
        return -1;
    uint8_t *src = sim_phys_to_cpu(s, pa, n);
    if (src == NULL)
        return -1;
    s->read_phys_calls++;
    memcpy(out, src, n);
    return 0;
}

int agxw_g15_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx,
                                  uint64_t ttb0, uint64_t ttb1)
{
    return agxw_boot_publish_context_common(b, &g_sim_g15_ttbat_policy, ctx, ttb0, ttb1);
}

int agxw_g15_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx,
                                  uint64_t ttb0, uint64_t ttb1)
{
    if (g_sim != NULL) {
        if (g_sim->fail_replace_context_once) {
            g_sim->fail_replace_context_once = 0;
            return AGXW_G17_BOOT_ERR_TIMEOUT;
        }
        g_sim->replace_context_calls++;
    }
    return agxw_boot_replace_context_common(b, &g_sim_g15_ttbat_policy, ctx, ttb0, ttb1);
}

uint64_t agxw_g15_boot_reserve_fw_va(struct agxw_g15_boot_state *s, uint64_t bytes)
{
    uint64_t aligned = (bytes + PAGE_SZ - 1u) & ~(PAGE_SZ - 1u);
    uint64_t va = s->fw_next;
    s->fw_next += aligned + PAGE_SZ;
    return va;
}

uint64_t agxw_g15_boot_reserve_lower_va(struct agxw_g15_boot_state *s, uint64_t bytes)
{
    uint64_t aligned = (bytes + PAGE_SZ - 1u) & ~(PAGE_SZ - 1u);
    uint64_t va = s->lower_next;
    s->lower_next += aligned + PAGE_SZ;
    return va;
}

int agxw_g15_boot_map_fw(struct agxw_g17_boot *b, uint64_t va, uint64_t physical,
                         uint32_t pages, uint32_t prot_class)
{
    struct sim_env *s = g_sim;
    (void)b; (void)prot_class;
    if (s == NULL || s->fw_map_count >= SIM_MAX_FW_MAPS)
        return -1;
    s->fw_maps[s->fw_map_count++] = (struct sim_fw_map){va, physical, (uint64_t)pages * PAGE_SZ};
    return 0;
}

int agxw_g15_boot_map_lower(struct agxw_g17_boot *b, uint64_t va, uint64_t physical,
                            uint32_t pages)
{
    return agxw_g15_boot_map_fw(b, va, physical, pages, 0u);
}

int agxw_g15_boot_enqueue_channel(struct agxw_g17_boot *b, uint32_t channel,
                                  uint64_t qinfo_va, uint32_t kind, uint16_t head,
                                  uint8_t event)
{
    struct sim_env *s = g_sim;
    (void)b;
    if (s == NULL || channel >= 3u)
        return -1;
    s->ch_ring[channel][s->ch_prod[channel] % 64u] =
        (struct sim_channel_req){qinfo_va, kind, head, event};
    s->ch_prod[channel]++;
    s->pending_polls = 0u;
    return 0;
}

int agxw_g15_boot_ring_doorbell(struct agxw_g17_boot *b, uint32_t channel)
{
    (void)b; (void)channel;
    return 0;
}

int agxw_g15_boot_submit_channel(struct agxw_g17_boot *b, uint32_t channel,
                                 uint64_t qinfo_va, uint32_t kind, uint16_t head,
                                 uint8_t event)
{
    return agxw_g15_boot_enqueue_channel(b, channel, qinfo_va, kind, head, event);
}

int agxw_g15_boot_channel_idle(struct agxw_g17_boot *b, uint32_t channel)
{
    struct sim_env *s = g_sim;
    (void)b;
    if (s == NULL || channel >= 3u)
        return 0;
    return s->ch_cons[channel] == s->ch_prod[channel] ? 1 : 0;
}

uint32_t agxw_g15_boot_channel_producer(const struct agxw_g17_boot *b, uint32_t channel)
{
    struct sim_env *s = g_sim;
    (void)b;
    if (s == NULL || channel >= 3u)
        return 0u;
    return s->ch_prod[channel];
}

int agxw_g15_boot_channel_passed(const struct agxw_g17_boot *b, uint32_t channel,
                                 uint32_t start, uint32_t record)
{
    struct sim_env *s = g_sim;
    (void)b; (void)start;
    if (s == NULL || channel >= 3u)
        return 0;
    return s->ch_cons[channel] >= record ? 1 : 0;
}

int agxw_g15_boot_poll(struct agxw_g17_boot *b)
{
    struct sim_env *s = g_sim;
    (void)b;
    if (s == NULL)
        return -1;
    if (s->halt_on_poll) {
        s->bs.halted = 1u;
        return AGXW_G17_BOOT_ERR_REPORT;
    }
    int has_render = (s->ch_cons[AGXW_G15_CHANNEL_TA] < s->ch_prod[AGXW_G15_CHANNEL_TA] ||
                      s->ch_cons[AGXW_G15_CHANNEL_FS] < s->ch_prod[AGXW_G15_CHANNEL_FS]);
    int has_compute = (s->ch_cons[AGXW_G15_CHANNEL_COMPUTE] < s->ch_prod[AGXW_G15_CHANNEL_COMPUTE]);
    if (has_render && !s->stall_render) {
        s->pending_polls++;
        if (s->pending_polls >= s->retire_after_polls) {
            sim_process_channel(s, AGXW_G15_CHANNEL_TA);
            if (!s->bs.halted)
                sim_process_channel(s, AGXW_G15_CHANNEL_FS);
        }
    }
    if (has_compute && !s->stall_compute && !s->bs.halted) {
        s->pending_polls++;
        if (s->pending_polls >= s->retire_after_polls)
            sim_process_channel(s, AGXW_G15_CHANNEL_COMPUTE);
    }
    return s->bs.halted ? AGXW_G17_BOOT_ERR_REPORT : 0;
}

int agxw_g15_boot_poll_events(struct agxw_g17_boot *b) { return agxw_g15_boot_poll(b); }
int agxw_g15_boot_halted(struct agxw_g17_boot *b)
{ (void)b; return (g_sim != NULL && g_sim->bs.halted != 0u) ? 1 : 0; }
uint32_t agxw_g15_boot_phase(const struct agxw_g17_boot *b) { (void)b; return 0u; }
void agxw_g15_boot_fault(struct agxw_g17_boot *b, int st, uint64_t d)
{ (void)st; (void)d; if (b) b->faulted = 1u; }
void agxw_g15_boot_clear_fault_capture(struct agxw_g17_boot *b) { (void)b; }
void agxw_g15_boot_capture_fault_snapshot(struct agxw_g17_boot *b) { (void)b; }
int agxw_g15_boot_drain_recovery_rings(struct agxw_g17_boot *b) { (void)b; return 0; }
int agxw_g15_boot_recover(struct agxw_g17_boot *b, int hi, void (*cb)(void *), void *c)
{ (void)b; (void)hi; (void)cb; (void)c; return AGXW_G17_JOB_ERR_BUSY; }
struct agxw_g15_recover_diag *agxw_g15_boot_recover_diag(struct agxw_g17_boot *b)
{ return b ? &((struct agxw_g15_boot_state *)b->g15)->recover_diag : NULL; }
struct agxw_g15_fault_log *agxw_g15_boot_fault_log(struct agxw_g17_boot *b)
{ return b ? &((struct agxw_g15_boot_state *)b->g15)->fault_log : NULL; }

static void sim_teardown(struct sim_env *s)
{
    if (s == NULL)
        return;
    for (uint32_t i = 0u; i < s->alloc_count; ++i)
        free(s->allocs[i].cpu);
    for (uint32_t i = 0u; i < s->uat_count; ++i)
        free(s->uat_pages[i]);
    g7_present_submit_test_reset();
    g7_render_submit_test_reset();
    g_sim = NULL;
    free(s);
}

static struct sim_env *sim_create(void)
{
    struct sim_env *s = (struct sim_env *)calloc(1u, sizeof(*s));
    if (s == NULL)
        return NULL;
    g7_present_submit_test_reset();
    g7_render_submit_test_reset();
    g_sim = s;
    s->next_pa = SIM_PHYS_BASE;
    s->retire_after_polls = 2u;

    s->bs.fw_next = UINT64_C(0xfffffc2000000000);
    s->bs.lower_next = UINT64_C(0x70f1000000);
    s->bs.chip = &g_sim_t6031_chip;
    s->bs.init[AGXW_G15_ID_ACTIVITY_TILER].va = UINT64_C(0xfffffc1000010000);
    s->bs.init[AGXW_G15_ID_ACTIVITY_FRAGMENT].va = UINT64_C(0xfffffc1000020000);
    s->bs.init[AGXW_G15_ID_ACTIVITY_COMPUTE].va = UINT64_C(0xfffffc1000030000);

    s->boot.running = 1u;
    s->boot.g15 = &s->bs;
    s->boot.ticks_per_us = 24u;
    s->boot.config.is_g15c = 1u;
    s->boot.config.chip_id = UINT32_C(0x6031);
    s->boot.config.counter_hz = UINT64_C(24000000);
    s->boot.config.regions[AGXW_G17_REGION_TTBS] = (struct agxw_g17_memory_region){
        UINT64_C(0x10010000000), sizeof(s->ttbs_mem), s->ttbs_mem
    };
    s->boot.config.regions[AGXW_G17_REGION_HANDOFF] = (struct agxw_g17_memory_region){
        UINT64_C(0x10020000000), sizeof(s->handoff_mem), s->handoff_mem
    };
    s->boot.config.regions[AGXW_G17_REGION_PAGETABLES] = (struct agxw_g17_memory_region){
        UINT64_C(0x10030000000), sizeof(s->pagetables_mem), s->pagetables_mem
    };
    s->boot.config.regions[AGXW_G17_REGION_SHARED_L2] = (struct agxw_g17_memory_region){
        UINT64_C(0x10040000000), sizeof(s->shared_l2_mem), s->shared_l2_mem
    };
    s->boot.ops = (struct agxw_g17_boot_ops){
        .context = s,
        .read32 = sim_read32, .write32 = sim_write32,
        .read64 = sim_read64, .write64 = sim_write64,
        .sleep_us = sim_sleep_us, .stall_us = sim_sleep_us,
        .counter = sim_counter, .barrier = sim_barrier,
        .tlbi_all = sim_tlbi_all, .tlbi_asid = sim_tlbi_asid,
        .alloc_dma = sim_alloc_dma, .clean_poc = sim_clean_poc,
    };
    s->boot.config.uat_ops = (struct agxw_kernel_uat_ops){
        .context = s,
        .allocate_page = sim_uat_alloc,
        .free_page = sim_uat_free,
        .read64 = sim_uat_read64,
        .write64 = sim_uat_write64,
        .sync_tlbi = sim_tlbi_all,
        .resolve_page = sim_uat_resolve,
    };
    s->jops = (struct agxw_g17_job_ops){
        .context = s,
        .allocate = sim_job_alloc,
        .flags = AGXW_G17_JOB_ZEROED,
        .read_physical = sim_read_phys,
    };
    g7_agx_shared_job_init(&s->shared);
    return s;
}

/* ---- Helpers for triangle + present verification ------------------------ */

static void make_triangle_frame(struct g7_render_vertex v[3],
                                struct g7_render_draw *d,
                                struct g7_render_frame *f,
                                int inverted)
{
    const uint32_t one = UINT32_C(0x3f800000), half = UINT32_C(0x3f000000);
    const uint32_t lo = UINT32_C(0xbf400000), hi = UINT32_C(0x3f400000);
    uint32_t fg_r = inverted ? 0u : one;
    uint32_t fg_b = inverted ? one : 0u;
    uint32_t bg_r = inverted ? one : 0u;
    uint32_t bg_b = inverted ? 0u : one;

    v[0] = (struct g7_render_vertex){{lo, lo, half, one}, {fg_r, 0u, fg_b, one}};
    v[1] = (struct g7_render_vertex){{hi, lo, half, one}, {fg_r, 0u, fg_b, one}};
    v[2] = (struct g7_render_vertex){{0u, hi, half, one}, {fg_r, 0u, fg_b, one}};
    memset(d, 0, sizeof(*d));
    d->primitive = G7R_PRIM_TRIANGLES;
    d->vertex_count = 3u;
    d->instance_count = 1u;
    memset(f, 0, sizeof(*f));
    f->width = 128u;
    f->height = 128u;
    f->stride_B = 512u;
    f->pixel_format = G7R_FMT_BGRA8_UNORM;
    f->clear_rgba_bits[0] = bg_r;
    f->clear_rgba_bits[2] = bg_b;
    f->clear_rgba_bits[3] = one;
    f->vertices = v;
    f->vertex_count = 3u;
    f->draws = d;
    f->draw_count = 1u;
    f->no_vertex_clustering = 1u;
}

static unsigned verify_triangle_128(const uint32_t *color, int inverted)
{
    uint32_t fg = inverted ? UINT32_C(0xff0000ff) : UINT32_C(0xffff0000);
    uint32_t bg = inverted ? UINT32_C(0xffff0000) : UINT32_C(0xff0000ff);
    unsigned wrong = 0u;
    for (int y = 0; y < 128; ++y) {
        for (int x = 0; x < 128; ++x) {
            int dx = 2 * x + 1 - 128;
            if (dx < 0) dx = -dx;
            int inside = y >= 16 && 2 * dx < 224 - (2 * y + 1);
            if (color[y * 128 + x] != (inside ? fg : bg))
                wrong++;
        }
    }
    return wrong;
}

static unsigned verify_present_rect(const struct g7_present *p,
                                    const uint32_t *src,
                                    const uint32_t *dst)
{
    unsigned wrong = 0u;
    for (uint32_t dy = 0u; dy < p->row_count; ++dy) {
        uint32_t oy = p->first_row + dy;
        uint32_t sy = (uint32_t)(((uint64_t)oy * p->src_height) / p->dst_height);
        for (uint32_t dx = 0u; dx < p->dst_width; ++dx) {
            uint32_t sx = (uint32_t)(((uint64_t)dx * p->src_width) / p->dst_width);
            uint32_t want = pack30_ref(src[(size_t)sy * p->src_pitch + sx]);
            uint32_t got = dst[(size_t)(p->dst_y + oy) * p->dst_pitch + (p->dst_x + dx)];
            if (got != want)
                wrong++;
        }
    }
    return wrong;
}

/* ---- Scenario 1: Present-first combined Mode 6 preflight + interleaving - */

struct s1_metrics {
    uint32_t switches;
    uint32_t rebind_count;
    uint32_t fast_handoffs;
    uint32_t tlbi_asid_calls;
    uint32_t tlb_hits;
    uint32_t rendered_frames;
    uint32_t computed_frames;
    uint32_t mesa_validated;
    uint32_t uat_tables_total;
    uint32_t same_engine_zero_switches;
};

static int test_present_first_combined(struct s1_metrics *m_out)
{
    struct sim_env *s = sim_create();
    REQUIRE(s != NULL, "sim_create failed");

    static const uint32_t src1[] = {
        0xaaff0000u, 0x5500ff00u, 0x000000ffu, 0xbadu,
        0xffffffffu, 0x7f234567u, 0x00000000u, 0xbadu,
    };
    static const uint32_t src2[] = {
        0xaa00ffffu, 0x55ff00ffu, 0x00ffff00u, 0xbadu,
        0xff000000u, 0x7fdcba98u, 0x00ffffffu, 0xbadu,
    };
    const struct g7_present p = {3u, 2u, 4u, 19u, 11u, 24u, 2u, 1u, 0u, 11u};
    uint32_t *pout = NULL;
    const void *rout = NULL;
    struct g7_render_vertex v[3];
    struct g7_render_draw d;
    struct g7_render_frame f;
    struct g7_agx_shared_job_status sst;
    struct g7_present_submit_status pst;
    struct g7_render_submit_status rst;

    /* 1. Open present first on shared job + Compute Pass 1 */
    REQUIRE(g7_present_open_shared(&s->boot, &s->jops, &s->shared) == G7P_SUBMIT_OK,
            "present_open_shared failed");
    REQUIRE(s->readback_allocs == 1u, "expected 1 G7P_MEM_READBACK allocation");
    REQUIRE(g7_present_submit(&p, src1, &pout) == G7P_SUBMIT_OK && pout != NULL,
            "compute pass 1 failed");
    REQUIRE(verify_present_rect(&p, src1, pout) == 0u, "compute pass 1 pixels wrong");

    /* 2. Attach render onto same single-context shared job via rebind_ex + replace_context */
    REQUIRE(g7_render_submit_open_shared(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                         G7R_OPEN_LIVE_TRIAL, &s->shared) == G7R_SUBMIT_OK,
            "render_submit_open_shared failed");
    g7_agx_shared_job_get_status(&s->shared, &sst);
    REQUIRE(sst.opened == 1u && sst.present_bound == 1u && sst.render_bound == 1u &&
            sst.rebind_count == 1u && sst.switches == 1u &&
            sst.present_ttb0 != sst.render_ttb0 && sst.present_ttb1 != sst.render_ttb1,
            "post-attach shared status mismatch");

    /* 3. Render Pass 1 (Red-on-Blue) & Pass 2 (Blue-on-Red) — back-to-back zero switch! */
    make_triangle_frame(v, &d, &f, 0);
    REQUIRE(g7_render_submit_frame_readback(&f, 1u, &rout) == G7R_SUBMIT_OK && rout != NULL,
            "render pass 1 failed");
    REQUIRE(verify_triangle_128((const uint32_t *)rout, 0) == 0u, "render pass 1 pixels wrong");
    make_triangle_frame(v, &d, &f, 1);
    REQUIRE(g7_render_submit_frame_readback(&f, 2u, &rout) == G7R_SUBMIT_OK && rout != NULL,
            "render pass 2 failed");
    REQUIRE(verify_triangle_128((const uint32_t *)rout, 1) == 0u, "render pass 2 pixels wrong");

    uint32_t sw_before_same = s->shared.switches;
    REQUIRE(sw_before_same == 1u, "back-to-back render passes should not trigger VM switch");

    /* 4. Round-trip Compute Pass 2 (inverted) + cross-VM isolation proof on 0x60_0000_0000! */
    REQUIRE(g7_present_submit(&p, src2, &pout) == G7P_SUBMIT_OK && pout != NULL,
            "compute pass 2 round-trip failed");
    REQUIRE(verify_present_rect(&p, src2, pout) == 0u, "compute pass 2 pixels wrong");
    REQUIRE(verify_triangle_128((const uint32_t *)rout, 1) == 0u,
            "cross-VM isolation violated: render color buffer modified by present compute");

    /* 5. Back-to-back partial present bands (zero VM switch on band 2) */
    uint32_t sw_before_band = s->shared.switches;
    const struct g7_present p_band1 = {3u, 2u, 4u, 19u, 11u, 24u, 2u, 1u, 0u, 5u};
    const struct g7_present p_band2 = {3u, 2u, 4u, 19u, 11u, 24u, 2u, 1u, 5u, 6u};
    REQUIRE(g7_present_submit(&p_band1, src1, &pout) == G7P_SUBMIT_OK, "present band 1 failed");
    REQUIRE(g7_present_submit(&p_band2, src1, &pout) == G7P_SUBMIT_OK, "present band 2 failed");
    REQUIRE(s->shared.switches == sw_before_band, "consecutive present bands should do 0 switches");
    REQUIRE(verify_present_rect(&p, src1, pout) == 0u, "multi-band present pixels wrong");

    /* 6. Six interleaved Triangle <-> Present cycles with idle polls between */
    for (uint32_t cyc = 0u; cyc < 6u; ++cyc) {
        int inv = (int)(cyc & 1u);
        make_triangle_frame(v, &d, &f, inv);
        REQUIRE(g7_render_submit_frame_readback(&f, 3u + cyc, &rout) == G7R_SUBMIT_OK,
                "interleaved render failed");
        REQUIRE(verify_triangle_128((const uint32_t *)rout, inv) == 0u,
                "interleaved render pixels wrong");
        REQUIRE(g7_agx_shared_job_idle(&s->shared) == G7_AGX_SHARED_OK,
                "idle after render failed");

        const uint32_t *psrc = inv ? src2 : src1;
        REQUIRE(g7_present_submit(&p, psrc, &pout) == G7P_SUBMIT_OK,
                "interleaved present failed");
        REQUIRE(verify_present_rect(&p, psrc, pout) == 0u,
                "interleaved present pixels wrong");
        REQUIRE(verify_triangle_128((const uint32_t *)rout, inv) == 0u,
                "cross-VM isolation violated during interleaving");
        REQUIRE(g7_agx_shared_job_idle(&s->shared) == G7_AGX_SHARED_OK,
                "idle after present failed");
    }

    /* 7. Invalid caller params must be rejected WITHOUT switching VM or leaking busy! */
    uint32_t sw_before_bad = s->shared.switches;
    REQUIRE(g7_present_submit(NULL, src1, &pout) == G7P_SUBMIT_ERR_ARGUMENT,
            "null present params not rejected");
    REQUIRE(g7_render_submit_frame(NULL, 99u) == G7R_SUBMIT_ERR_ARGUMENT,
            "null render frame not rejected");
    REQUIRE(s->shared.switches == sw_before_bad && s->shared.busy == 0u && !s->shared.faulted,
            "invalid params corrupted shared state");

    /* 8. Source aliasing render's color buffer must be rejected! */
    REQUIRE(g7_present_submit(&p, (const uint32_t *)rout, &pout) == G7P_SUBMIT_ERR_ARGUMENT,
            "source aliasing render buffer was not rejected");

    g7_agx_shared_job_get_status(&s->shared, &sst);
    g7_present_submit_get_status(&pst);
    g7_render_submit_get_status(&rst);
    REQUIRE(sst.switches == 14u && sst.rebind_count == 1u && sst.fast_handoff_count == 13u,
            "unexpected switch/handoff counters");
    REQUIRE(pst.retirements == 10u && rst.retirements == 8u,
            "unexpected present/render retirement counts");
    REQUIRE(s->replace_context_calls == 14u && s->tlbi_asid_calls == 16u,
            "every publish (1) + rebind_ex (1) + replace_context (14) must perform tlbi_asid");
    REQUIRE(s->mesa_validated_frames == 8u && s->mesa_validation_failures == 0u &&
            s->compute_validation_failures == 0u,
            "Mesa/CDM validation count mismatch");
    REQUIRE(s->uat_count < 256u, "UAT table budget exceeded reasonable bound");

    /* 9. Clean idempotent close & post-close refusal */
    g7_present_close();
    g7_render_submit_close();
    g7_agx_shared_job_close(&s->shared);
    g7_present_close();
    g7_render_submit_close();
    g7_agx_shared_job_close(&s->shared);
    REQUIRE(s->shared.closed == 1u && s->shared.faulted == 0u, "clean close marked faulted");
    REQUIRE(g7_present_submit(&p, src1, &pout) == G7P_SUBMIT_ERR_STATE,
            "post-close present not refused");
    REQUIRE(g7_render_submit_frame(&f, 99u) == G7R_SUBMIT_ERR_STATE,
            "post-close render not refused");

    *m_out = (struct s1_metrics){
        .switches = sst.switches,
        .rebind_count = sst.rebind_count,
        .fast_handoffs = sst.fast_handoff_count,
        .tlbi_asid_calls = s->tlbi_asid_calls,
        .tlb_hits = s->tlb_hits,
        .rendered_frames = s->rendered_frames,
        .computed_frames = s->computed_frames,
        .mesa_validated = s->mesa_validated_frames,
        .uat_tables_total = s->uat_count,
        .same_engine_zero_switches = 3u,
    };

    sim_teardown(s);
    return 0;
}

/* ---- Scenario 2: Render-first open order + present attach --------------- */

static int test_render_first_combined(void)
{
    struct sim_env *s = sim_create();
    REQUIRE(s != NULL, "sim_create failed");

    struct g7_render_vertex v[3];
    struct g7_render_draw d;
    struct g7_render_frame f;
    const void *rout = NULL;
    uint32_t *pout = NULL;
    static const uint32_t src[] = {0xff112233u, 0xff445566u, 0xff778899u, 0xbadu,
                                   0xffaabbccu, 0xffddeeffu, 0xff00ff00u, 0xbadu};
    const struct g7_present p = {3u, 2u, 4u, 19u, 11u, 24u, 2u, 1u, 0u, 11u};

    REQUIRE(g7_render_submit_open_shared(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                         G7R_OPEN_LIVE_TRIAL, &s->shared) == G7R_SUBMIT_OK,
            "render-first open_shared failed");
    make_triangle_frame(v, &d, &f, 0);
    REQUIRE(g7_render_submit_frame_readback(&f, 1u, &rout) == G7R_SUBMIT_OK,
            "render-first pass 1 failed");
    REQUIRE(verify_triangle_128((const uint32_t *)rout, 0) == 0u, "render-first pixels wrong");

    REQUIRE(g7_present_open_shared(&s->boot, &s->jops, &s->shared) == G7P_SUBMIT_OK,
            "present attach onto render-first shared job failed");
    REQUIRE(g7_present_submit(&p, src, &pout) == G7P_SUBMIT_OK,
            "present pass after render-first attach failed");
    REQUIRE(verify_present_rect(&p, src, pout) == 0u, "present pixels wrong");
    REQUIRE(verify_triangle_128((const uint32_t *)rout, 0) == 0u,
            "render-first cross-VM isolation violated");

    make_triangle_frame(v, &d, &f, 1);
    REQUIRE(g7_render_submit_frame_readback(&f, 2u, &rout) == G7R_SUBMIT_OK,
            "render round-trip failed");
    REQUIRE(verify_triangle_128((const uint32_t *)rout, 1) == 0u, "render round-trip wrong");
    REQUIRE(s->shared.switches == 2u && s->shared.rebind_count == 1u &&
            s->shared.fast_handoff_count == 1u,
            "render-first switch counters mismatch");

    g7_render_submit_close();
    g7_present_close();
    g7_agx_shared_job_close(&s->shared);
    sim_teardown(s);
    return 0;
}

/* ---- Scenario 3: Comprehensive negative / fault-injection tests --------- */

static int test_negative_and_fault_injection(uint32_t *passed_out)
{
    uint32_t passed = 0u;
    static const uint32_t src[] = {0xffff0000u, 0xff00ff00u, 0xff0000ffu, 0xbadu,
                                   0xffffffffu, 0xff123456u, 0xff000000u, 0xbadu};
    const struct g7_present p = {3u, 2u, 4u, 19u, 11u, 24u, 2u, 1u, 0u, 11u};

    /* N1: Missing tlbi_asid refused at open */
    {
        struct sim_env *s = sim_create();
        REQUIRE(s != NULL, "sim_create N1");
        s->boot.ops.tlbi_asid = NULL;
        REQUIRE(g7_present_open_shared(&s->boot, &s->jops, &s->shared) == G7P_SUBMIT_ERR_STATE,
                "N1: missing tlbi_asid must be refused");
        sim_teardown(s);
        passed++;
    }

    /* N2: Overlapping physical/CPU spans rejected before UAT mutation */
    {
        struct sim_env *s = sim_create();
        REQUIRE(s != NULL, "sim_create N2");
        REQUIRE(g7_present_open_shared(&s->boot, &s->jops, &s->shared) == G7P_SUBMIT_OK,
                "N2: present open");
        struct g7_agx_shared_span dup = s->shared.spans[0];
        dup.role = G7_AGX_SHARED_ROLE_RENDER;
        REQUIRE(g7_agx_shared_job_check_disjoint(&s->shared, &dup, 1u) == G7_AGX_SHARED_ERR_OVERLAP,
                "N2: overlapping PA/CPU span must be rejected");
        sim_teardown(s);
        passed++;
    }

    /* N3: Double attach of same role rejected */
    {
        struct sim_env *s = sim_create();
        REQUIRE(s != NULL, "sim_create N3");
        REQUIRE(g7_present_open_shared(&s->boot, &s->jops, &s->shared) == G7P_SUBMIT_OK, "N3 open");
        REQUIRE(g7_render_submit_open_shared(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                             G7R_OPEN_LIVE_TRIAL, &s->shared) == G7R_SUBMIT_OK,
                "N3 attach");
        REQUIRE(g7_agx_shared_job_attach_vm(&s->shared, &s->boot, G7_AGX_SHARED_ROLE_RENDER,
                                            s->shared.vms[1].mapper, s->shared.vms[1].ttb0,
                                            s->shared.vms[1].ttb1, NULL, 0u) == G7_AGX_SHARED_ERR_STATE,
                "N3: double attach must be rejected");
        sim_teardown(s);
        passed++;
    }

    /* N4: Re-entrancy (shared->busy == 1) rejected with BUSY without corrupting state */
    {
        struct sim_env *s = sim_create();
        uint32_t *pout = NULL;
        struct g7_render_vertex v[3];
        struct g7_render_draw d;
        struct g7_render_frame f;
        REQUIRE(s != NULL, "sim_create N4");
        REQUIRE(g7_present_open_shared(&s->boot, &s->jops, &s->shared) == G7P_SUBMIT_OK, "N4 p");
        REQUIRE(g7_render_submit_open_shared(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                             G7R_OPEN_LIVE_TRIAL, &s->shared) == G7R_SUBMIT_OK,
                "N4 r");
        s->shared.busy = 1u;
        make_triangle_frame(v, &d, &f, 0);
        REQUIRE(g7_present_submit(&p, src, &pout) == G7P_SUBMIT_ERR_BUSY, "N4 present busy");
        REQUIRE(g7_render_submit_frame(&f, 1u) == G7R_SUBMIT_ERR_BUSY, "N4 render busy");
        REQUIRE(g7_agx_shared_job_idle(&s->shared) == G7_AGX_SHARED_ERR_BUSY, "N4 idle busy");
        s->shared.busy = 0u;
        REQUIRE(g7_present_submit(&p, src, &pout) == G7P_SUBMIT_OK, "N4 recovered after busy");
        sim_teardown(s);
        passed++;
    }

    /* N5: TTBAT drift detected on acquire -> terminal fault across BOTH engines */
    {
        struct sim_env *s = sim_create();
        uint32_t *pout = NULL;
        struct g7_render_vertex v[3];
        struct g7_render_draw d;
        struct g7_render_frame f;
        REQUIRE(s != NULL, "sim_create N5");
        REQUIRE(g7_present_open_shared(&s->boot, &s->jops, &s->shared) == G7P_SUBMIT_OK, "N5 p");
        REQUIRE(g7_render_submit_open_shared(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                             G7R_OPEN_LIVE_TRIAL, &s->shared) == G7R_SUBMIT_OK,
                "N5 r");
        /* Corrupt TTBAT[ctx].ttb0 externally */
        wr64(s->ttbs_mem + (size_t)s->shared.context * 16u, UINT64_C(0xdeadbeef));
        REQUIRE(g7_present_submit(&p, src, &pout) == G7P_SUBMIT_ERR_FAULT, "N5 present drift fault");
        REQUIRE(s->shared.faulted == 1u && s->shared.job.faulted == 1u, "N5 shared+job faulted");
        make_triangle_frame(v, &d, &f, 0);
        REQUIRE(g7_render_submit_frame(&f, 1u) == G7R_SUBMIT_ERR_FAULT, "N5 render blocked by drift");
        sim_teardown(s);
        passed++;
    }

    /* N6: TTBAT drift detected during idle poll -> terminal fault across BOTH engines */
    {
        struct sim_env *s = sim_create();
        uint32_t *pout = NULL;
        struct g7_render_vertex v[3];
        struct g7_render_draw d;
        struct g7_render_frame f;
        REQUIRE(s != NULL, "sim_create N6");
        REQUIRE(g7_present_open_shared(&s->boot, &s->jops, &s->shared) == G7P_SUBMIT_OK, "N6 p");
        REQUIRE(g7_render_submit_open_shared(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                             G7R_OPEN_LIVE_TRIAL, &s->shared) == G7R_SUBMIT_OK,
                "N6 r");
        wr64(s->ttbs_mem + (size_t)s->shared.context * 16u + 8u, UINT64_C(0xbad00001));
        REQUIRE(g7_agx_shared_job_idle(&s->shared) == G7_AGX_SHARED_ERR_FAULT, "N6 idle drift");
        REQUIRE(g7_present_submit(&p, src, &pout) == G7P_SUBMIT_ERR_FAULT, "N6 present blocked");
        make_triangle_frame(v, &d, &f, 0);
        REQUIRE(g7_render_submit_frame(&f, 1u) == G7R_SUBMIT_ERR_FAULT, "N6 render blocked");
        sim_teardown(s);
        passed++;
    }

    /* N7: replace_context Peterson timeout -> terminal fault across BOTH engines */
    {
        struct sim_env *s = sim_create();
        uint32_t *pout = NULL;
        struct g7_render_vertex v[3];
        struct g7_render_draw d;
        struct g7_render_frame f;
        REQUIRE(s != NULL, "sim_create N7");
        REQUIRE(g7_present_open_shared(&s->boot, &s->jops, &s->shared) == G7P_SUBMIT_OK, "N7 p");
        REQUIRE(g7_render_submit_open_shared(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                             G7R_OPEN_LIVE_TRIAL, &s->shared) == G7R_SUBMIT_OK,
                "N7 r");
        /* Currently active_role == RENDER; switching to PRESENT triggers replace_context */
        s->fail_replace_context_once = 1;
        REQUIRE(g7_present_submit(&p, src, &pout) == G7P_SUBMIT_ERR_FAULT,
                "N7 replace_context fail");
        REQUIRE(s->shared.faulted == 1u && s->shared.job.faulted == 1u, "N7 unified fault");
        make_triangle_frame(v, &d, &f, 0);
        REQUIRE(g7_render_submit_frame(&f, 1u) == G7R_SUBMIT_ERR_FAULT,
                "N7 render blocked after replace failure");
        sim_teardown(s);
        passed++;
    }

    /* N8: Compute timeout propagates terminally to render */
    {
        struct sim_env *s = sim_create();
        uint32_t *pout = NULL;
        struct g7_render_vertex v[3];
        struct g7_render_draw d;
        struct g7_render_frame f;
        struct g7_render_submit_status rst;
        REQUIRE(s != NULL, "sim_create N8");
        REQUIRE(g7_present_open_shared(&s->boot, &s->jops, &s->shared) == G7P_SUBMIT_OK, "N8 p");
        REQUIRE(g7_render_submit_open_shared(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                             G7R_OPEN_LIVE_TRIAL, &s->shared) == G7R_SUBMIT_OK,
                "N8 r");
        s->stall_compute = 1;
        REQUIRE(g7_present_submit(&p, src, &pout) == G7P_SUBMIT_ERR_TIMEOUT, "N8 compute timeout");
        REQUIRE(s->shared.faulted == 1u && s->shared.busy == 0u, "N8 shared faulted+unbusy");
        g7_render_submit_get_status(&rst);
        REQUIRE(rst.faulted == 1u, "N8 render status reflects shared fault");
        make_triangle_frame(v, &d, &f, 0);
        REQUIRE(g7_render_submit_frame(&f, 1u) == G7R_SUBMIT_ERR_FAULT,
                "N8 render blocked after compute timeout");
        sim_teardown(s);
        passed++;
    }

    /* N9: Render timeout propagates terminally to present */
    {
        struct sim_env *s = sim_create();
        uint32_t *pout = NULL;
        struct g7_render_vertex v[3];
        struct g7_render_draw d;
        struct g7_render_frame f;
        struct g7_present_submit_status pst;
        REQUIRE(s != NULL, "sim_create N9");
        REQUIRE(g7_present_open_shared(&s->boot, &s->jops, &s->shared) == G7P_SUBMIT_OK, "N9 p");
        REQUIRE(g7_render_submit_open_shared(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                             G7R_OPEN_LIVE_TRIAL, &s->shared) == G7R_SUBMIT_OK,
                "N9 r");
        s->stall_render = 1;
        make_triangle_frame(v, &d, &f, 0);
        REQUIRE(g7_render_submit_frame(&f, 1u) == G7R_SUBMIT_ERR_TIMEOUT, "N9 render timeout");
        REQUIRE(s->shared.faulted == 1u && s->shared.busy == 0u, "N9 shared faulted+unbusy");
        g7_present_submit_get_status(&pst);
        REQUIRE(pst.faulted == 1u, "N9 present status reflects shared fault");
        REQUIRE(g7_present_submit(&p, src, &pout) == G7P_SUBMIT_ERR_FAULT,
                "N9 present blocked after render timeout");
        sim_teardown(s);
        passed++;
    }

    /* N10: Idle RTKit halt propagates terminally to both engines */
    {
        struct sim_env *s = sim_create();
        uint32_t *pout = NULL;
        struct g7_render_vertex v[3];
        struct g7_render_draw d;
        struct g7_render_frame f;
        REQUIRE(s != NULL, "sim_create N10");
        REQUIRE(g7_present_open_shared(&s->boot, &s->jops, &s->shared) == G7P_SUBMIT_OK, "N10 p");
        REQUIRE(g7_render_submit_open_shared(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                             G7R_OPEN_LIVE_TRIAL, &s->shared) == G7R_SUBMIT_OK,
                "N10 r");
        s->halt_on_poll = 1;
        REQUIRE(g7_agx_shared_job_idle(&s->shared) == G7_AGX_SHARED_ERR_FAULT, "N10 idle halt");
        REQUIRE(g7_present_submit(&p, src, &pout) == G7P_SUBMIT_ERR_FAULT, "N10 present blocked");
        make_triangle_frame(v, &d, &f, 0);
        REQUIRE(g7_render_submit_frame(&f, 1u) == G7R_SUBMIT_ERR_FAULT, "N10 render blocked");
        sim_teardown(s);
        passed++;
    }

    /* N11: Wedged close triggers fail-stop and latches faulted */
    {
        struct sim_env *s = sim_create();
        REQUIRE(s != NULL, "sim_create N11");
        REQUIRE(g7_present_open_shared(&s->boot, &s->jops, &s->shared) == G7P_SUBMIT_OK, "N11 p");
        s->shared.busy = 1u;
        g7_agx_shared_job_close(&s->shared);
        REQUIRE(s->shared.closed == 1u && s->shared.faulted == 1u &&
                s->shared.job.faulted == 1u,
                "N11 wedged close must fail-stop and latch faulted");
        sim_teardown(s);
        passed++;
    }

    /* N12: ASID-TLB sensitivity proof — dropping tlbi_asid on steady-state
     * fast handoff (where no UAT batch tlbi_all runs) MUST fail closed! */
    {
        struct sim_env *s = sim_create();
        uint32_t *pout = NULL;
        struct g7_render_vertex v[3];
        struct g7_render_draw d;
        struct g7_render_frame f;
        REQUIRE(s != NULL, "sim_create N12");
        REQUIRE(g7_present_open_shared(&s->boot, &s->jops, &s->shared) == G7P_SUBMIT_OK, "N12 p");
        REQUIRE(g7_render_submit_open_shared(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                             G7R_OPEN_LIVE_TRIAL, &s->shared) == G7R_SUBMIT_OK,
                "N12 attach");
        /* Prime software TLB with VM_present entries at colliding VAs */
        REQUIRE(g7_present_submit(&p, src, &pout) == G7P_SUBMIT_OK, "N12 prime TLB");
        /* Sabotage tlbi_asid before steady-state fast handoff VM_present -> VM_render */
        s->drop_tlbi_asid = 1;
        make_triangle_frame(v, &d, &f, 0);
        /* Render MUST fail because stale VM_present TLB entries remain cached! */
        REQUIRE(g7_render_submit_frame(&f, 1u) == G7R_SUBMIT_ERR_FAULT,
                "N12: stale ASID TLB must be caught when tlbi_asid is dropped");
        REQUIRE(s->mesa_validation_failures > 0u, "N12: expected validation catch on stale TLB");
        sim_teardown(s);
        passed++;
    }

    *passed_out = passed;
    return 0;
}

int main(void)
{
    struct s1_metrics m;
    uint32_t neg_passed = 0u;

    memset(&m, 0, sizeof(m));
    if (test_present_first_combined(&m) != 0)
        return 1;
    if (test_render_first_combined() != 0)
        return 1;
    if (test_negative_and_fault_injection(&neg_passed) != 0)
        return 1;

    printf("{\n"
           "  \"schema\": \"glass7.agx.combined-host-e2e.v1\",\n"
           "  \"status\": \"ok\",\n"
           "  \"executed_on_device\": false,\n"
           "  \"present_first_combined\": {\n"
           "    \"vm_switches\": %u,\n"
           "    \"rebind_ex_calls\": %u,\n"
           "    \"fast_handoff_calls\": %u,\n"
           "    \"tlbi_asid_calls\": %u,\n"
           "    \"software_tlb_hits\": %u,\n"
           "    \"rendered_frames\": %u,\n"
           "    \"computed_frames\": %u,\n"
           "    \"mesa_agx3b_validated_frames\": %u,\n"
           "    \"uat_tables_allocated\": %u,\n"
           "    \"same_engine_zero_switch_submits\": %u,\n"
           "    \"cross_vm_isolation_verified\": true\n"
           "  },\n"
           "  \"render_first_combined\": \"ok\",\n"
           "  \"negative_fault_tests_passed\": %u\n"
           "}\n",
           m.switches, m.rebind_count, m.fast_handoffs, m.tlbi_asid_calls,
           m.tlb_hits, m.rendered_frames, m.computed_frames, m.mesa_validated,
           m.uat_tables_total, m.same_engine_zero_switches, neg_passed);
    return 0;
}
