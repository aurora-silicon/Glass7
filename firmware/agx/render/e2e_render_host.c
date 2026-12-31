/* SPDX-License-Identifier: MIT */
/*
 * Standalone offline behavioral E2E harness for firmware/agx/render/.
 *
 * Links the REAL freestanding Glass7 render stack:
 *   - g7_render_encode.c (VDM/PPP/PBE/cmd encoder + pure-integer f32 helpers)
 *   - g7_depth.c + g7_depth_probe.c (Z32F ZLS + detiler + 3-pass depth probe)
 *   - g7_render_submit.c (UAT mapping, 11/13 guard checks, physical readback,
 *     live-trial open/submit/idle/close/fault-latching state machine)
 *   - g7_render_trial.c (G7T1 fixed-triangle/clear presets, verifier, executor)
 * against the REAL upstream AppleAgxWddm/core G15C job engine (agxw_g15_job.c,
 * agxw_job_common.c, agxw_kernel_uat.c, agx_uat.c, agxw_profile.c,
 * agxw_agx3_{render,translate,compute,sksm}.c) and ALL 5 REAL Aurora Mesa
 * AGX3B validators (asahi_g17p_stream_validate, asahi_g17p_render_aux_validate,
 * asahi_g15_render_zls_validate, asahi_g15s_render_packet_validate,
 * asahi_g15s_vdm_gate).
 *
 * Uses a deterministic in-memory G15C RTKit/UAT firmware responder to exercise
 * real UAT page-table walks, live Mesa validation of submitted GPU buffers,
 * software model rasterization strictly from decoded VDM/DATA/PBE/ZLS bytes,
 * and fail-closed fault/timeout/drift/corruption injection.
 *
 * Qualification boundary: executed_on_device is always false; this verifies
 * offline logic, UAT/packet conformance, and state machines, not live silicon.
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
#include "g7_depth.h"
#include "g7_depth_probe.h"
#include "g7_render.h"
#include "g7_render_bundle.h"
#include "g7_render_submit.h"
#include "g7_render_trial.h"

#include "drm-uapi/asahi_drm.h"
#include "asahi_agx3b_stream_validator.h"
#include "asahi_g15s_stream_gate.h"
#include "agx_zls_pixels.h"

#define PAGE_SZ          UINT64_C(0x4000)
#define SIM_PHYS_BASE    UINT64_C(0x10100000000)
#define SIM_MAX_ALLOCS   4096u
#define SIM_MAX_FW_MAPS  4096u
#define SIM_MAX_UAT_PGS  4096u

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

static uint32_t f32_to_bits(float f)
{
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

static uint8_t f32_to_unorm8(float v)
{
    if (!(v > 0.0f))
        return 0u;
    if (v >= 1.0f)
        return 255u;
    return (uint8_t)(v * 255.0f + 0.5f);
}

/* ---- In-memory J516c G15C RTKit / UAT / MMIO responder ------------------ */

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

struct sim_env {
    struct agxw_g17_boot boot;
    struct agxw_g15_boot_state bs;
    struct agxw_g17_job_ops jops;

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

    /* Per-channel submit queue (0=TA, 1=FS, 2=CP) */
    struct sim_channel_req ch_ring[3][64];
    uint32_t ch_prod[3];
    uint32_t ch_cons[3];

    /* Simulated clock (24 MHz ticks) */
    uint64_t ticks;
    uint32_t pending_polls;
    uint32_t retire_after_polls;

    /* Fault / behavior injection knobs */
    int stall_completion;
    int halt_on_poll;
    int corrupt_pixel_once;
    int fail_read_phys_once;
    uint32_t fail_alloc_after; /* 0 = disabled */
    int force_wrong_tag;

    /* Statistics and live validation counters */
    uint32_t clean_poc_calls;
    uint32_t read_phys_calls;
    uint32_t color_readback_allocs;
    uint32_t mesa_validated_frames;
    uint32_t mesa_validation_failures;
    uint32_t rendered_frames;
    uint32_t last_depth_draws;

    /* Pending TA work state captured during TA->FS pair execution */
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

/* Walk real 42/42 UAT page tables rooted at TTBAT[ctx].ttb0! */
static uint8_t *sim_uat_translate_cpu(struct sim_env *s, uint32_t ctx,
                                      uint64_t gpu_va, uint64_t size,
                                      int require_write, uint64_t *pa_out)
{
    uint64_t ttb0;
    uint64_t root_pa;
    struct agxw_kernel_uat_page root0;
    struct agxw_kernel_uat_page root1;
    struct agxw_kernel_uat_mapper vm;
    const struct ntasi_agx_uat_params geom42 = {42u, 42u};
    uint64_t first_pa = 0u;
    uint64_t first_pte = 0u;
    uint64_t page_va;
    uint64_t end_va;

    if (s == NULL || size == 0u || gpu_va + size < gpu_va ||
        ctx >= NTASI_AGX_UAT_NUM_CONTEXTS)
        return NULL;

    ttb0 = rd64(s->ttbs_mem + (size_t)ctx * 16u + 0u);
    uint64_t ttb1 = rd64(s->ttbs_mem + (size_t)ctx * 16u + 8u);
    root_pa = ttb0 & UINT64_C(0x0000ffffffffc000);
    uint64_t root1_pa = ttb1 & UINT64_C(0x0000ffffffffc000);
    if (root_pa == 0u || root1_pa == 0u)
        return NULL;

    if (s->boot.config.uat_ops.resolve_page(s->boot.config.uat_ops.context,
                                            root_pa, &root0) != 0 ||
        s->boot.config.uat_ops.resolve_page(s->boot.config.uat_ops.context,
                                            root1_pa, &root1) != 0)
        return NULL;
    agxw_kernel_uat_init(&vm, &s->boot.config.uat_ops);
    if (agxw_kernel_uat_configure_geometry(&vm, &root0, &root1,
                                           UINT64_C(0x4000),
                                           (UINT64_C(1) << 42) - UINT64_C(0x8000),
                                           &geom42) != AGXW_KERNEL_UAT_OK)
        return NULL;

    page_va = gpu_va & ~(PAGE_SZ - 1u);
    end_va = (gpu_va + size - 1u) & ~(PAGE_SZ - 1u);

    for (uint64_t cur = page_va; cur <= end_va; cur += PAGE_SZ) {
        uint64_t pa = 0u;
        uint64_t pte = 0u;
        if (agxw_kernel_uat_translate(&vm, cur, &pa, &pte) != AGXW_KERNEL_UAT_OK)
            return NULL;
        /* Apple AGX UAT PROT_GPU_RW uses AP=2 + UXN=1 (bit 54); RO/UX has UXN=0. */
        if (require_write && ((pte >> 54) & 1u) == 0u)
            return NULL;
        if (cur == page_va) {
            first_pa = pa + (gpu_va & (PAGE_SZ - 1u));
            first_pte = pte;
        } else {
            uint64_t expected_pa = (first_pa & ~(PAGE_SZ - 1u)) + (cur - page_va);
            if (pa != expected_pa)
                return NULL;
        }
    }
    (void)first_pte;
    if (pa_out != NULL)
        *pa_out = first_pa;
    return sim_phys_to_cpu(s, first_pa, size);
}

/* ---- Mesa stream-validator callbacks over REAL 42/42 UAT page tables ---- */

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

/* ---- Software GPU execution model driven strictly from UAT-decoded bytes - */

static int sim_edge_top_left(double dx, double dy)
{
    return (dy < 0.0) || (dy == 0.0 && dx > 0.0);
}

static int sim_depth_compare(uint32_t cmp, float src_z, float dst_z)
{
    switch (cmp) {
    case G7R_DEPTH_CMP_NEVER:    return 0;
    case G7R_DEPTH_CMP_LESS:     return src_z < dst_z;
    case G7R_DEPTH_CMP_EQUAL:    return src_z == dst_z;
    case G7R_DEPTH_CMP_LEQUAL:   return src_z <= dst_z;
    case G7R_DEPTH_CMP_GREATER:  return src_z > dst_z;
    case G7R_DEPTH_CMP_NOT_EQUAL: return src_z != dst_z;
    case G7R_DEPTH_CMP_GEQUAL:   return src_z >= dst_z;
    case G7R_DEPTH_CMP_ALWAYS:   return 1;
    default:                     return 0;
    }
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

    /* Extract non-partial zls_ctrl from FS register array (g15_fs_sel[29] = 0x15319). */
    uint64_t zls_ctrl = 0u;
    {
        uint16_t reg_cnt = rd16(fs_work + 0x788u);
        for (uint16_t r = 0u; r < reg_cnt && r < 90u; ++r) {
            uint32_t sel = rd32(fs_work + 0x80u + (size_t)r * 12u);
            uint64_t val = rd64(fs_work + 0x80u + (size_t)r * 12u + 4u);
            if (sel == 0x15319u) {
                zls_ctrl = val;
                break;
            }
        }
    }

    /* Reconstruct drm_asahi_cmd_render strictly from the TA/FS firmware work! */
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
    cmd.zls_ctrl = zls_ctrl;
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

    /* Run ALL 5 REAL Aurora Mesa AGX3B validators over the LIVE UAT page tables! */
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

    /* Decode Gen9 linear PBE descriptor + clear color + VS uniform ptr from UAT! */
    uint8_t pbe[32];
    uint8_t clear_raw[16];
    uint8_t vs_unif_raw[8];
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

    uint8_t *color_cpu = sim_uat_translate_cpu(s, ctx, color_va,
                                               (uint64_t)stride_B * height, 1, NULL);
    if (color_cpu == NULL)
        return -1;

    /* Prepare clear color + optional depth buffer (ZLS load / clear). */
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

    int z_load = (zls_ctrl & G7R_DEPTH_ZLS_Z_LOAD) != 0u;
    int z_store = (zls_ctrl & G7R_DEPTH_ZLS_Z_STORE) != 0u;
    uint8_t *depth_cpu = NULL;
    float *z_tile = NULL;
    if (depth_base != 0u) {
        depth_cpu = sim_uat_translate_cpu(s, ctx, depth_base, G7R_DEPTH_SIZE,
                                          z_store ? 1 : 0, NULL);
        if (depth_cpu == NULL)
            return -1;
    }
    z_tile = (float *)malloc((size_t)width * (size_t)height * sizeof(float));
    if (z_tile == NULL)
        return -1;
    if (z_load && depth_cpu != NULL) {
        for (uint32_t y = 0u; y < height; ++y) {
            for (uint32_t x = 0u; x < width; ++x) {
                uint64_t off = 0u;
                if (!g7r_depth_tiled_z32f_offset_B(width, height, x, y, &off)) {
                    free(z_tile);
                    return -1;
                }
                z_tile[(size_t)y * width + x] = bits_to_f32(rd32(depth_cpu + off));
            }
        }
    } else {
        float clear_z = bits_to_f32(depth_clear_bits);
        for (size_t idx = 0u; idx < (size_t)width * (size_t)height; ++idx)
            z_tile[idx] = clear_z;
    }

    /* Walk the ACTUAL VDM stream from cmd.vdm_ctrl_stream_base! */
    uint64_t cur = cmd.vdm_ctrl_stream_base;
    uint32_t draw_idx = 0u;
    for (;;) {
        uint8_t wbuf[4];
        if (!uat_mesa_read(&uctx, cur, wbuf, 4u)) {
            free(z_tile);
            return -1;
        }
        uint32_t w0 = rd32(wbuf);
        if (w0 == G7R_VDM_STREAM_TERMINATE)
            break;
        if (w0 == G7R_VDM_BARRIER_G15C) {
            cur += 4u;
            continue;
        }
        if (w0 == (3u << 8)) {
            cur += 8u; /* init PPP */
            continue;
        }
        if (w0 == G7R_VDM_STATE_UPDATE_HEADER) {
            /* 28 B state update + 68 B bind tail + 4 B selector + 16 B direct draw */
            uint8_t draw_pkt[116];
            if (!uat_mesa_read(&uctx, cur, draw_pkt, sizeof(draw_pkt))) {
                free(z_tile);
                return -1;
            }
            cur += sizeof(draw_pkt);

            uint32_t bind_hdr = rd32(draw_pkt + 28u);
            if (bind_hdr != G7R_VDM_BIND_TAIL_HEADER) {
                free(z_tile);
                return -1;
            }
            uint32_t prim_face_c = rd32(draw_pkt + 28u + 28u);
            uint32_t vp_c = rd32(draw_pkt + 28u + 44u);
            uint32_t cull_c = rd32(draw_pkt + 28u + 60u);
            uint32_t sel_c = rd32(draw_pkt + 96u);
            uint32_t draw_w0 = rd32(draw_pkt + 100u);
            uint32_t vtx_cnt = rd32(draw_pkt + 104u);
            uint32_t vtx_start = rd32(draw_pkt + 112u);

            uint8_t pf_raw[28], vp_raw[40], cull_raw[8], sel_raw[8], sc_raw[16];
            if (!uat_mesa_read(&uctx, G7R_COMPACT_BASE + prim_face_c, pf_raw, sizeof(pf_raw)) ||
                !uat_mesa_read(&uctx, G7R_COMPACT_BASE + vp_c, vp_raw, sizeof(vp_raw)) ||
                !uat_mesa_read(&uctx, G7R_COMPACT_BASE + cull_c, cull_raw, sizeof(cull_raw)) ||
                !uat_mesa_read(&uctx, G7R_COMPACT_BASE + sel_c, sel_raw, sizeof(sel_raw))) {
                free(z_tile);
                return -1;
            }
            uint16_t sc_idx = rd16(sel_raw + 4u);
            if (!uat_mesa_read(&uctx, scissor_base + (uint64_t)sc_idx * 16u,
                               sc_raw, sizeof(sc_raw))) {
                free(z_tile);
                return -1;
            }

            uint32_t primary_fc = rd32(pf_raw + 4u);
            uint32_t prim_face = rd32(pf_raw + 8u);
            int scissor_en = (primary_fc & UINT32_C(0x00010000)) != 0u;
            uint16_t sc_max_x = rd16(sc_raw + 0u);
            uint16_t sc_min_x = rd16(sc_raw + 2u);
            uint16_t sc_max_y = rd16(sc_raw + 4u);
            uint16_t sc_min_y = rd16(sc_raw + 6u);

            /* Decode depth state from prim_face (see g7_depth.c::g7r_depth_face_pack). */
            uint32_t z_cmp = (prim_face >> 24) & 7u;
            int z_write = ((prim_face >> 21) & 1u) == 0u; /* bit 21 = disable depth write */
            uint32_t cull_word = rd32(cull_raw + 4u);
            uint32_t cull_mode = cull_word & 3u;
            int front_ccw = ((cull_word >> 16) & 1u) != 0u;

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
                                       v, sizeof(v))) {
                        free(z_tile);
                        return -1;
                    }
                    double sx[3], sy[3], sz[3];
                    float cr[3], cg[3], cb[3], ca[3];
                    for (int k = 0; k < 3; ++k) {
                        double w = (double)bits_to_f32(v[k].pos_bits[3]);
                        double ndc_x = (double)bits_to_f32(v[k].pos_bits[0]) / w;
                        double ndc_y = (double)bits_to_f32(v[k].pos_bits[1]) / w;
                        double ndc_z = (double)bits_to_f32(v[k].pos_bits[2]) / w;
                        sx[k] = vp_tx + vp_sx * ndc_x;
                        sy[k] = vp_ty + vp_sy * ndc_y;
                        sz[k] = ndc_z;
                        cr[k] = bits_to_f32(v[k].color_bits[0]);
                        cg[k] = bits_to_f32(v[k].color_bits[1]);
                        cb[k] = bits_to_f32(v[k].color_bits[2]);
                        ca[k] = bits_to_f32(v[k].color_bits[3]);
                    }
                    double area = (sx[1] - sx[0]) * (sy[2] - sy[0]) -
                                  (sy[1] - sy[0]) * (sx[2] - sx[0]);
                    if (area == 0.0)
                        continue;
                    int is_front = front_ccw ? (area < 0.0) : (area > 0.0);
                    if ((cull_mode == G7R_CULL_FRONT && is_front) ||
                        (cull_mode == G7R_CULL_BACK && !is_front))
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

                    uint32_t min_x = scissor_en ? sc_min_x : 0u;
                    uint32_t max_x = scissor_en ? sc_max_x : width;
                    uint32_t min_y = scissor_en ? sc_min_y : 0u;
                    uint32_t max_y = scissor_en ? sc_max_y : height;
                    if (max_x > width) max_x = width;
                    if (max_y > height) max_y = height;

                    for (uint32_t y = min_y; y < max_y; ++y) {
                        double py = (double)y + 0.5;
                        uint32_t *row = (uint32_t *)(void *)(color_cpu + (size_t)y * stride_B);
                        for (uint32_t x = min_x; x < max_x; ++x) {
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
                            float z = (float)(w0b * sz[i0] + w1b * sz[i1] + w2b * sz[i2]);
                            if (!sim_depth_compare(z_cmp, z, z_tile[(size_t)y * width + x]))
                                continue;
                            if (z_write)
                                z_tile[(size_t)y * width + x] = z;
                            float rf = (float)(w0b * cr[i0] + w1b * cr[i1] + w2b * cr[i2]);
                            float gf = (float)(w0b * cg[i0] + w1b * cg[i1] + w2b * cg[i2]);
                            float bf = (float)(w0b * cb[i0] + w1b * cb[i1] + w2b * cb[i2]);
                            float af = (float)(w0b * ca[i0] + w1b * ca[i1] + w2b * ca[i2]);
                            row[x] = sim_pack_color(swz,
                                                    f32_to_unorm8(rf),
                                                    f32_to_unorm8(gf),
                                                    f32_to_unorm8(bf),
                                                    f32_to_unorm8(af));
                        }
                    }
                }
            }
            draw_idx++;
            continue;
        }
        free(z_tile);
        return -1;
    }

    if (z_store && depth_cpu != NULL) {
        for (uint32_t y = 0u; y < height; ++y) {
            for (uint32_t x = 0u; x < width; ++x) {
                uint64_t off = 0u;
                if (!g7r_depth_tiled_z32f_offset_B(width, height, x, y, &off)) {
                    free(z_tile);
                    return -1;
                }
                wr32(depth_cpu + off, f32_to_bits(z_tile[(size_t)y * width + x]));
            }
        }
        s->last_depth_draws = draw_idx;
    }
    free(z_tile);

    if (s->corrupt_pixel_once) {
        s->corrupt_pixel_once = 0;
        uint32_t cy = height / 2u;
        uint32_t cx = width / 2u;
        uint32_t *row = (uint32_t *)(void *)(color_cpu + (size_t)cy * stride_B);
        row[cx] ^= 1u;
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
            if (ch == AGXW_G15_CHANNEL_TA && (((rd32(sc + 0x00u) >> 16) & 0xffu) != 4u) && wtype != 0u) {
                /* Context registration barrier! */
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
                    if (ts_e) wr64(ts_e, s->ticks + 500u);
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
                    if (ts_s) wr64(ts_s, s->ticks + 600u);
                    if (ts_e) wr64(ts_e, s->ticks + 1400u);
                    if (uma && s->has_pending_ta)
                        wr64(uma + 0x54u, s->ta_next_uma);
                    if (fst) wr32(fst, target);
                    if (ust) wr32(ust, target);
                }
                s->has_pending_ta = 0;
            }
            rd = (rd + 1u) % 128u;
            wr32(qs + 0x30u, rd);
        }
        s->ch_cons[ch]++;
    }
}

/* ---- Platform callbacks & G15C boot stubs for agxw_g15_job.c ------------ */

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
    s->ticks += 12u; /* +0.5 us monotonic counter progress */
    return s->ticks;
}

static void sim_barrier(void *ctx) { (void)ctx; }
static void sim_tlbi_all(void *ctx) { (void)ctx; }
static void sim_tlbi_asid(void *ctx, uint32_t a) { (void)ctx; (void)a; }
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
    if (s->fail_alloc_after != 0u && s->alloc_count >= s->fail_alloc_after)
        return -1;
    if (s->alloc_count >= SIM_MAX_ALLOCS)
        return -1;
    uint8_t *buf = (uint8_t *)calloc(1u, (size_t)bytes);
    if (buf == NULL)
        return -1;
    uint64_t pa = s->next_pa;
    s->next_pa += bytes;
    s->allocs[s->alloc_count++] = (struct sim_alloc){pa, bytes, buf, purpose};
    if (purpose == G7R_MEM_COLOR_READBACK)
        s->color_readback_allocs++;
    out->cpu = buf;
    out->physical = pa;
    out->bytes = bytes;
    return 0;
}

/* Enforces the EXACT 48-byte single-page limit of g7_agx_platform.c::physical_read! */
static int sim_read_phys(void *ctx, uint64_t pa, void *out, uint32_t n)
{
    struct sim_env *s = (struct sim_env *)ctx;
    if (s == NULL || out == NULL || n == 0u || n > 48u ||
        (pa & (PAGE_SZ - 1u)) + n > PAGE_SZ)
        return -1;
    if (s->fail_read_phys_once) {
        s->fail_read_phys_once = 0;
        return -1;
    }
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
    if (b == NULL || ctx >= NTASI_AGX_UAT_NUM_CONTEXTS)
        return -1;
    uint8_t *ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    if (ttbs == NULL)
        return -1;
    wr64(ttbs + (size_t)ctx * 16u + 0u, ttb0);
    wr64(ttbs + (size_t)ctx * 16u + 8u, ttb1);
    return 0;
}

int agxw_g15_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx,
                                  uint64_t ttb0, uint64_t ttb1)
{
    return agxw_g15_boot_publish_context(b, ctx, ttb0, ttb1);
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
    if (s->stall_completion)
        return 0;
    /* Execute TA before FS so FS sees the paired TA VDM & UMA state! */
    if (s->ch_cons[AGXW_G15_CHANNEL_TA] < s->ch_prod[AGXW_G15_CHANNEL_TA] ||
        s->ch_cons[AGXW_G15_CHANNEL_FS] < s->ch_prod[AGXW_G15_CHANNEL_FS]) {
        s->pending_polls++;
        if (s->pending_polls >= s->retire_after_polls) {
            sim_process_channel(s, AGXW_G15_CHANNEL_TA);
            if (!s->bs.halted)
                sim_process_channel(s, AGXW_G15_CHANNEL_FS);
        }
    }
    return s->bs.halted ? AGXW_G17_BOOT_ERR_REPORT : 0;
}

int agxw_g15_boot_poll_events(struct agxw_g17_boot *b)
{
    return agxw_g15_boot_poll(b);
}

int agxw_g15_boot_halted(struct agxw_g17_boot *b)
{
    struct sim_env *s = g_sim;
    (void)b;
    return (s != NULL && s->bs.halted != 0u) ? 1 : 0;
}

uint32_t agxw_g15_boot_phase(const struct agxw_g17_boot *b)
{
    (void)b;
    return 0u;
}

void agxw_g15_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    (void)status; (void)detail;
    if (b != NULL)
        b->faulted = 1u;
}

void agxw_g15_boot_clear_fault_capture(struct agxw_g17_boot *b) { (void)b; }
void agxw_g15_boot_capture_fault_snapshot(struct agxw_g17_boot *b) { (void)b; }
int agxw_g15_boot_drain_recovery_rings(struct agxw_g17_boot *b) { (void)b; return 0; }
int agxw_g15_boot_recover(struct agxw_g17_boot *b, int hi, void (*cb)(void *), void *ctx)
{ (void)b; (void)hi; (void)cb; (void)ctx; return AGXW_G17_JOB_ERR_BUSY; }
struct agxw_g15_recover_diag *agxw_g15_boot_recover_diag(struct agxw_g17_boot *b)
{ return b ? &((struct agxw_g15_boot_state *)b->g15)->recover_diag : NULL; }
struct agxw_g15_fault_log *agxw_g15_boot_fault_log(struct agxw_g17_boot *b)
{ return b ? &((struct agxw_g15_boot_state *)b->g15)->fault_log : NULL; }

static void sim_teardown(struct sim_env *s)
{
    uint32_t i;
    if (s == NULL)
        return;
    for (i = 0u; i < s->alloc_count; ++i)
        free(s->allocs[i].cpu);
    for (i = 0u; i < s->uat_count; ++i)
        free(s->uat_pages[i]);
    g7_render_submit_test_reset();
    g_sim = NULL;
    free(s);
}

static struct sim_env *sim_create(void)
{
    struct sim_env *s = (struct sim_env *)calloc(1u, sizeof(*s));
    if (s == NULL)
        return NULL;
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
    s->boot.config.uat_ops = (struct agxw_kernel_uat_ops){
        .context = s,
        .allocate_page = sim_uat_alloc,
        .free_page = sim_uat_free,
        .read64 = sim_uat_read64,
        .write64 = sim_uat_write64,
        .sync_tlbi = sim_tlbi_all,
        .resolve_page = sim_uat_resolve,
    };
    s->boot.ops = (struct agxw_g17_boot_ops){
        .context = s,
        .read32 = sim_read32,
        .write32 = sim_write32,
        .read64 = sim_read64,
        .write64 = sim_write64,
        .sleep_us = sim_sleep_us,
        .stall_us = sim_sleep_us,
        .counter = sim_counter,
        .barrier = sim_barrier,
        .tlbi_all = sim_tlbi_all,
        .tlbi_asid = sim_tlbi_asid,
        .alloc_dma = sim_alloc_dma,
        .clean_poc = sim_clean_poc,
    };
    s->jops = (struct agxw_g17_job_ops){
        .context = s,
        .allocate = sim_job_alloc,
        .flags = AGXW_G17_JOB_ZEROED,
        .read_physical = sim_read_phys,
    };
    return s;
}

/* ---- Stage 1: Exhaustive pure-integer f32 conversion verification ------- */

static int test_integer_f32_helpers(uint32_t *checks_out)
{
    uint32_t n = 0u;
    for (uint32_t v = 0u; v <= 255u; ++v) {
        uint32_t got = g7r_u8_unorm_to_f32_bits((uint8_t)v);
        float want_f = (float)v / 255.0f;
        uint32_t want = f32_to_bits(want_f);
        REQUIRE(got == want, "exact IEEE-754 RNE match for g7r_u8_unorm_to_f32_bits");
        REQUIRE(f32_to_unorm8(bits_to_f32(got)) == (uint8_t)v,
                "exact UNORM8 roundtrip");
        n++;
    }

    const uint32_t dims[4] = {128u, 256u, 800u, 1280u};
    for (uint32_t di = 0u; di < 4u; ++di) {
        uint32_t dim = dims[di];
        for (int32_t c = 0; c <= (int32_t)dim; c += (dim > 256u ? 16 : 8)) {
            uint32_t got = g7r_px_to_ndc_f32_bits(c, dim);
            float want_f = (float)(2.0 * (double)c / (double)dim - 1.0);
            uint32_t want = (2 * c == (int32_t)dim) ? 0u : f32_to_bits(want_f);
            REQUIRE(got == want, "exact IEEE-754 RNE match for g7r_px_to_ndc_f32_bits");
            n++;
        }
    }

    /* Check D3D9 1/16-pixel coordinates (392 = 24.5 px, 1672 = 104.5 px on 128 px). */
    for (int32_t f16 = 0; f16 <= 2048; f16 += 8) {
        uint32_t got = g7r_fixed16_to_ndc_f32_bits(f16, 128u);
        float want_f = (float)(((double)f16 - 1024.0) / 1024.0);
        uint32_t want = (f16 == 1024) ? 0u : f32_to_bits(want_f);
        REQUIRE(got == want, "exact IEEE-754 RNE match for g7r_fixed16_to_ndc_f32_bits");
        n++;
    }

    REQUIRE(g7r_f32_bits_is_finite(UINT32_C(0x3f800000)) == 1, "1.0f finite");
    REQUIRE(g7r_f32_bits_is_finite(UINT32_C(0x7f800000)) == 0, "+Inf non-finite");
    REQUIRE(g7r_f32_bits_is_finite(UINT32_C(0xff800000)) == 0, "-Inf non-finite");
    REQUIRE(g7r_f32_bits_is_finite(UINT32_C(0x7fc00000)) == 0, "NaN non-finite");
    n += 4u;

    *checks_out = n;
    return 0;
}

/* ---- Stage 2: Full live-trial E2E session (open -> selftest -> D3D9/9Ex/
 *               256x256/clear/RGBA8/800x600 -> idle -> close -> post-close) - */

static int test_live_trial_session(uint32_t *frames_out, uint32_t *mesa_out,
                                   uint32_t *d3d9_mask_out, uint32_t *d3d9ex_mask_out)
{
    struct sim_env *s = sim_create();
    REQUIRE(s != NULL, "sim_create");

    int st = g7_render_submit_open(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                   G7R_OPEN_LIVE_TRIAL | G7R_OPEN_CACHED_COLOR);
    if (st != G7R_SUBMIT_OK) {
        struct g7_render_submit_status dbg;
        g7_render_submit_get_status(&dbg);
        fprintf(stderr, "open failed: st=%d last_err=%d upstream=%d verified=%u allocs=%u fw_maps=%u uat=%u\n",
                st, dbg.last_error, dbg.last_upstream_status, dbg.verified_pages,
                s->alloc_count, s->fw_map_count, s->uat_count);
    }
    REQUIRE(st == G7R_SUBMIT_OK, "g7_render_submit_open live trial succeeded");
    REQUIRE(s->color_readback_allocs == 1u, "G7R_MEM_COLOR_READBACK requested");

    struct g7_render_submit_status sst;
    g7_render_submit_get_status(&sst);
    REQUIRE(sst.initialized == 1u && sst.faulted == 0u && sst.closed == 0u &&
            sst.live_trial == 1u && sst.cached_color == 1u &&
            sst.verified_pages == G7R_TOTAL_USER_PAGES && sst.context == 5u,
            "live open status invariants");
    REQUIRE(g7_render_submit_color_cpu() != NULL, "color cpu accessor valid");
    REQUIRE(g7_render_submit_depth_cpu() == NULL, "depth cpu NULL in non-depth session");

    /* Double-open must fail closed without corrupting live session. */
    REQUIRE(g7_render_submit_open(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                  G7R_OPEN_LIVE_TRIAL) == G7R_SUBMIT_ERR_STATE,
            "double open refused");

    /* 1. 2-pass inverted 128x128 qualification self-test (32,768 pixels). */
    struct g7_render_trial_receipt st_rcpts[2];
    int st_rc = g7_render_trial_run_selftest(st_rcpts);
    if (st_rc != G7R_TRIAL_OK) {
        fprintf(stderr,
                "selftest failed: rc=%d p0(st=%d sub=%d up=%d wrong=%u first=(%u,%u) got=%08x want=%08x tri=%u) "
                "p1(st=%d sub=%d up=%d wrong=%u) mesa_ok=%u mesa_fail=%u rendered=%u halted=%u\n",
                st_rc, st_rcpts[0].status, st_rcpts[0].submit_error, st_rcpts[0].upstream_status,
                st_rcpts[0].wrong_pixels, st_rcpts[0].first_wrong_x, st_rcpts[0].first_wrong_y,
                st_rcpts[0].first_wrong_got, st_rcpts[0].first_wrong_want,
                st_rcpts[0].expected_tri_pixels,
                st_rcpts[1].status, st_rcpts[1].submit_error, st_rcpts[1].upstream_status,
                st_rcpts[1].wrong_pixels, s->mesa_validated_frames, s->mesa_validation_failures,
                s->rendered_frames, (unsigned)s->bs.halted);
    }
    REQUIRE(st_rc == G7R_TRIAL_OK,
            "2-pass 128x128 qualification self-test passed");
    REQUIRE(st_rcpts[0].wrong_pixels == 0u && st_rcpts[1].wrong_pixels == 0u &&
            st_rcpts[0].total_pixels == 16384u && st_rcpts[1].total_pixels == 16384u &&
            st_rcpts[0].surface_fnv64 != st_rcpts[1].surface_fnv64 &&
            st_rcpts[0].generation == 1u && st_rcpts[1].generation == 2u &&
            st_rcpts[0].ta_end > st_rcpts[0].ta_start &&
            st_rcpts[0].frag_end > st_rcpts[0].frag_start,
            "self-test receipts distinct, verified, with valid timestamps");

    /* 2. Exact D3D9 & D3D9Ex fixed16 128x128 triangles (matching receipt.py!),
     *    plus 256x256 asymmetric triangle & 256x256 clear-only (draw_count=0). */
    static uint32_t copy_buf[256u * 256u];
    uint32_t d3d9_mask = 0u, d3d9ex_mask = 0u;
    for (uint32_t p = 0u; p < 4u; ++p) {
        struct g7_render_trial_request req;
        struct g7_render_trial_receipt rcpt;
        REQUIRE(g7_render_trial_preset_d3dcheck(p, 100u + p, &req) == G7R_TRIAL_OK,
                "build d3dcheck preset");
        memset(copy_buf, 0x5a, sizeof(copy_buf));
        REQUIRE(g7_render_trial_execute(&req, copy_buf, (uint32_t)req.width * 4u,
                                        sizeof(copy_buf), &rcpt) == G7R_TRIAL_OK,
                "execute + verify d3dcheck preset");
        REQUIRE(rcpt.wrong_pixels == 0u && rcpt.retirements == 3u + p,
                "zero wrong pixels and monotonic retirements");
        /* Confirm dst_copy itself verifies identically! */
        struct g7_render_trial_receipt copy_rcpt;
        memset(&copy_rcpt, 0, sizeof(copy_rcpt));
        REQUIRE(g7_render_trial_verify_readback(&req, copy_buf, &copy_rcpt) == G7R_TRIAL_OK &&
                copy_rcpt.surface_fnv64 == rcpt.surface_fnv64,
                "dst_copy matches GPU readback bit-for-bit");
        if (p == 0u) {
            REQUIRE(rcpt.expected_tri_pixels == 3240u, "D3D9 top-left diagonal pixel count == 3240");
            d3d9_mask = rcpt.mask_fnv32;
        } else if (p == 1u) {
            REQUIRE(rcpt.expected_tri_pixels == 3160u, "D3D9Ex complementary pixel count == 3160");
            d3d9ex_mask = rcpt.mask_fnv32;
        } else if (p == 3u) {
            REQUIRE(rcpt.expected_tri_pixels == 0u &&
                    rcpt.sample_bg == UINT32_C(0xff224466) &&
                    rcpt.sample_center == UINT32_C(0xff224466),
                    "clear-only draw_count=0 fills exact clear color");
        }
    }

    /* Independent check of D3D9 & D3D9Ex mask FNV-1a against receipt.py formula! */
    for (int ex = 0; ex < 2; ++ex) {
        uint32_t cnt = 0u, h = UINT32_C(2166136261);
        for (uint32_t y = 0u; y < 128u; ++y) {
            for (uint32_t x = 0u; x < 128u; x += 32u) {
                uint32_t w = 0u;
                for (uint32_t b = 0u; b < 32u; ++b) {
                    uint32_t px = x + b;
                    if (px >= 24u && px < 104u && y >= 24u && y < 104u &&
                        ((y > px) == (ex != 0))) {
                        w |= (1u << b);
                        cnt++;
                    }
                }
                h = (h ^ w) * UINT32_C(16777619);
            }
        }
        if (ex == 0)
            REQUIRE(cnt == 3240u && h == d3d9_mask, "D3D9 mask FNV-1a matches receipt.py");
        else
            REQUIRE(cnt == 3160u && h == d3d9ex_mask, "D3D9Ex mask FNV-1a matches receipt.py");
    }

    /* 3. Larger 800x600 RGBA8_UNORM + back-face culling + non-zero clear pass. */
    {
        struct g7_render_trial_request req;
        struct g7_render_trial_receipt rcpt;
        memset(&req, 0, sizeof(req));
        req.magic = G7R_TRIAL_MAGIC;
        req.version = G7R_TRIAL_VERSION;
        req.request_id = 200u;
        req.kind = G7R_TRIAL_KIND_TRIANGLE;
        req.width = 800u;
        req.height = 600u;
        req.stride_B = 800u * 4u;
        req.pixel_format = G7R_FMT_RGBA8_UNORM;
        req.clear_argb = UINT32_C(0xff112233);
        req.tri_argb = UINT32_C(0xffcc6633);
        req.tri_x[0] = 100; req.tri_y[0] = 80;
        req.tri_x[1] = 700; req.tri_y[1] = 80;
        req.tri_x[2] = 400; req.tri_y[2] = 520;
        req.cull_mode = G7R_CULL_BACK;
        req.front_face_ccw = 0u;
        req.no_vertex_clustering = 1u;
        REQUIRE(g7_render_trial_execute(&req, NULL, 0u, 0u, &rcpt) == G7R_TRIAL_OK &&
                rcpt.wrong_pixels == 0u && rcpt.total_pixels == 480000u &&
                rcpt.sample_bg == UINT32_C(0xff332211),
                "800x600 RGBA8 + back-cull pass verified");
    }

    /* 4. Reject dst_copy aliasing private GPU color buffer before submission. */
    {
        struct g7_render_trial_request req;
        struct g7_render_trial_receipt rcpt;
        REQUIRE(g7_render_trial_preset_d3dcheck(0u, 201u, &req) == G7R_TRIAL_OK, "preset");
        void *priv = (void *)(uintptr_t)g7_render_submit_color_cpu();
        REQUIRE(g7_render_trial_execute(&req, priv, 512u, 128u * 512u, &rcpt) == G7R_TRIAL_ERR_ALIAS,
                "aliased dst_copy rejected before submit");
    }

    /* 5. Single-pixel readback corruption caught deterministically. */
    {
        struct g7_render_trial_request req;
        struct g7_render_trial_receipt rcpt;
        REQUIRE(g7_render_trial_preset_d3dcheck(0u, 202u, &req) == G7R_TRIAL_OK, "preset");
        s->corrupt_pixel_once = 1;
        REQUIRE(g7_render_trial_execute(&req, copy_buf, 512u, sizeof(copy_buf), &rcpt) ==
                    G7R_TRIAL_ERR_VERIFY &&
                rcpt.wrong_pixels == 1u && rcpt.first_wrong_x == 64u && rcpt.first_wrong_y == 64u,
                "single-pixel readback corruption detected");
    }

    /* 6. Idle poll + idempotent close + post-close refusal. */
    REQUIRE(g7_render_submit_idle() == G7R_SUBMIT_OK, "g7_render_submit_idle healthy");
    g7_render_submit_close();
    g7_render_submit_close(); /* idempotent */
    g7_render_submit_get_status(&sst);
    REQUIRE(sst.initialized == 0u && sst.closed == 1u && sst.faulted == 0u,
            "clean closed status");
    REQUIRE(g7_render_submit_idle() == G7R_SUBMIT_ERR_STATE, "idle refused after close");
    REQUIRE(g7_render_submit_color_cpu() == NULL, "color_cpu NULL after close");
    {
        struct g7_render_trial_request req;
        struct g7_render_trial_receipt rcpt;
        REQUIRE(g7_render_trial_preset_d3dcheck(0u, 203u, &req) == G7R_TRIAL_OK, "preset");
        REQUIRE(g7_render_trial_execute(&req, NULL, 0u, 0u, &rcpt) == G7R_TRIAL_ERR_SUBMIT &&
                rcpt.submit_error == G7R_SUBMIT_ERR_STATE,
                "submit refused after close");
    }

    REQUIRE(s->mesa_validation_failures == 0u &&
            s->mesa_validated_frames == s->rendered_frames &&
            s->rendered_frames == 8u,
            "every submitted frame validated by all 5 Mesa AGX3B validators");

    *frames_out = s->rendered_frames;
    *mesa_out = s->mesa_validated_frames;
    *d3d9_mask_out = d3d9_mask;
    *d3d9ex_mask_out = d3d9ex_mask;
    sim_teardown(s);
    return 0;
}

/* ---- Stage 3: Full depth session (G7R_OPEN_DEPTH + 3-pass Z32F probe) --- */

static int test_depth_session(uint32_t *depth_passes_out)
{
    struct sim_env *s = sim_create();
    REQUIRE(s != NULL, "sim_create depth");

    REQUIRE(g7_render_submit_open(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                  G7R_OPEN_DEPTH | G7R_OPEN_LIVE_TRIAL) == G7R_SUBMIT_OK,
            "g7_render_submit_open depth succeeded");

    struct g7_render_submit_status sst;
    g7_render_submit_get_status(&sst);
    REQUIRE(sst.depth_enabled == 1u && sst.verified_pages == G7R_DEPTH_TOTAL_USER_PAGES,
            "depth open verified 526 pages and 13 guard pages");
    const void *depth_cpu = g7_render_submit_depth_cpu();
    REQUIRE(depth_cpu != NULL, "depth_cpu non-NULL");

    for (uint32_t pass = 0u; pass < G7R_DEPTH_PROBE_PASS_COUNT; ++pass) {
        struct g7_depth_probe_pass_data pd;
        struct g7_depth_probe_check chk;
        const void *color_cpu = NULL;
        REQUIRE(g7r_depth_probe_build_pass(pass, &pd) == 1, "build depth probe pass");
        REQUIRE(g7_render_submit_frame_readback(&pd.frame, pass + 1u, &color_cpu) == G7R_SUBMIT_OK &&
                color_cpu != NULL,
                "submit + retire depth probe pass");
        memset(&chk, 0, sizeof(chk));
        REQUIRE(g7r_depth_probe_verify_pass(pass, color_cpu, depth_cpu, 1u, &chk) == 1 &&
                chk.wrong_color == 0u && chk.wrong_depth == 0u,
                "depth probe color + tiled Z32F readback verified");
    }

    REQUIRE(s->mesa_validation_failures == 0u &&
            s->mesa_validated_frames == G7R_DEPTH_PROBE_PASS_COUNT,
            "all 3 depth passes passed all 5 Mesa AGX3B validators");

    g7_render_submit_close();
    *depth_passes_out = G7R_DEPTH_PROBE_PASS_COUNT;
    sim_teardown(s);
    return 0;
}

/* ---- Stage 4: Fault injection & negative fail-closed tests -------------- */

static int test_fault_injection(uint32_t *neg_out)
{
    uint32_t neg = 0u;

    /* 1. Single-context busy collision (boot->job_contexts != 0 -> ERR_BUSY). */
    {
        struct sim_env *s = sim_create();
        s->boot.job_contexts = UINT64_C(1) << 5;
        REQUIRE(g7_render_submit_open(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                      G7R_OPEN_LIVE_TRIAL) == G7R_SUBMIT_ERR_BUSY,
                "occupied job_contexts refused with ERR_BUSY");
        sim_teardown(s);
        neg++;
    }

    /* 2. Missing clean_poc hook refused before allocation. */
    {
        struct sim_env *s = sim_create();
        s->boot.ops.clean_poc = NULL;
        REQUIRE(g7_render_submit_open(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                      G7R_OPEN_LIVE_TRIAL) == G7R_SUBMIT_ERR_STATE,
                "missing clean_poc refused");
        REQUIRE(s->alloc_count == 0u, "zero allocations on pre-check refusal");
        sim_teardown(s);
        neg++;
    }

    /* 3. Unknown open flag refused before allocation. */
    {
        struct sim_env *s = sim_create();
        REQUIRE(g7_render_submit_open(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                      UINT32_C(0x80)) == G7R_SUBMIT_ERR_ARGUMENT,
                "unknown open flag refused");
        REQUIRE(s->alloc_count == 0u, "zero allocations on bad flag");
        sim_teardown(s);
        neg++;
    }

    /* 4. Corrupted bundle magic refused before allocation. */
    {
        struct sim_env *s = sim_create();
        struct g7_render_program_bundle bad = g7_render_compiled_bundle;
        bad.meta.magic ^= 1u;
        REQUIRE(g7_render_submit_open(&s->boot, &s->jops, &bad,
                                      G7R_OPEN_LIVE_TRIAL) == G7R_SUBMIT_ERR_ENCODE,
                "corrupted bundle magic refused");
        REQUIRE(s->alloc_count == 0u, "zero allocations on bad bundle");
        sim_teardown(s);
        neg++;
    }

    /* 5. Encoder negative guards: NaN clear, non-zero viewport_x w/ w==0,
     *    out-of-range booleans, depth.store_enable without depth.enable. */
    {
        static uint8_t vdm[G7R_VDM_SIZE], data[G7R_DATA_SIZE];
        uint8_t cmd[G7R_RENDER_CMD_BYTES];
        struct g7_render_frame f;
        struct g7_render_draw d;
        struct g7_render_vertex v[3];
        memset(&f, 0, sizeof(f));
        memset(&d, 0, sizeof(d));
        memset(v, 0, sizeof(v));
        f.width = 64u; f.height = 64u; f.pixel_format = G7R_FMT_BGRA8_UNORM;
        f.clear_rgba_bits[0] = UINT32_C(0x7fc00000); /* NaN */
        REQUIRE(g7_render_encode_frame(&g7_render_compiled_bundle.meta, &f,
                                       vdm, data, cmd, NULL) == G7R_ENCODE_ERR_ARGUMENT,
                "NaN clear_rgba_bits rejected");
        neg++;

        f.clear_rgba_bits[0] = 0u;
        f.depth.store_enable = 1u;
        REQUIRE(g7_render_encode_frame(&g7_render_compiled_bundle.meta, &f,
                                       vdm, data, cmd, NULL) == G7R_ENCODE_ERR_DEPTH,
                "depth.store_enable without depth.enable rejected");
        neg++;

        f.depth.store_enable = 0u;
        d.primitive = G7R_PRIM_TRIANGLES;
        d.vertex_count = 3u;
        d.instance_count = 1u;
        d.viewport_x = 4u; /* w==0, h==0 */
        f.vertices = v; f.vertex_count = 3u; f.draws = &d; f.draw_count = 1u;
        REQUIRE(g7_render_encode_frame(&g7_render_compiled_bundle.meta, &f,
                                       vdm, data, cmd, NULL) == G7R_ENCODE_ERR_VIEWPORT,
                "nonzero viewport_x with zero viewport_w/h rejected");
        neg++;

        d.viewport_x = 0u;
        v[0].pos_bits[0] = UINT32_C(0x7f800000); /* +Inf */
        REQUIRE(g7_render_encode_frame(&g7_render_compiled_bundle.meta, &f,
                                       vdm, data, cmd, NULL) == G7R_ENCODE_ERR_DRAW,
                "Inf vertex pos rejected");
        neg++;
    }

    /* 6. Live-trial 500 ms steady-state timeout -> ERR_TIMEOUT + fault latched +
     *    subsequent submit permanently refused! */
    {
        struct sim_env *s = sim_create();
        struct g7_render_trial_request req;
        struct g7_render_trial_receipt rcpt;
        struct g7_render_submit_status sst;

        REQUIRE(g7_render_submit_open(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                      G7R_OPEN_LIVE_TRIAL) == G7R_SUBMIT_OK,
                "open for timeout test");
        /* Retire 1 frame first so next frame uses 500 ms steady-state budget. */
        REQUIRE(g7_render_trial_preset_selftest(0u, &req) == G7R_TRIAL_OK, "preset0");
        REQUIRE(g7_render_trial_execute(&req, NULL, 0u, 0u, &rcpt) == G7R_TRIAL_OK,
                "frame 1 retired");

        s->stall_completion = 1;
        REQUIRE(g7_render_trial_preset_selftest(1u, &req) == G7R_TRIAL_OK, "preset1");
        REQUIRE(g7_render_trial_execute(&req, NULL, 0u, 0u, &rcpt) == G7R_TRIAL_ERR_SUBMIT &&
                rcpt.submit_error == G7R_SUBMIT_ERR_TIMEOUT,
                "stalled frame 2 timed out cleanly");
        g7_render_submit_get_status(&sst);
        REQUIRE(sst.faulted == 1u &&
                sst.last_elapsed_us >= G7R_SUBMIT_LIVE_NORMAL_TIMEOUT_US &&
                sst.last_elapsed_us < G7R_SUBMIT_LIVE_NORMAL_TIMEOUT_US + UINT64_C(50000),
                "steady-state timeout fired at ~500 ms and latched fault");

        /* Subsequent submit MUST stay permanently faulted even if stall clears. */
        s->stall_completion = 0;
        REQUIRE(g7_render_trial_execute(&req, NULL, 0u, 0u, &rcpt) == G7R_TRIAL_ERR_SUBMIT &&
                rcpt.submit_error == G7R_SUBMIT_ERR_FAULT,
                "post-timeout submit permanently refused");
        sim_teardown(s);
        neg += 2u;
    }

    /* 7. Legacy init() Mode-5 post-preflight 500 ms steady-state timeout protection! */
    {
        struct sim_env *s = sim_create();
        struct g7_render_buffers b;
        struct agxw_g17_job_memory m;
        struct g7_render_trial_request req;
        struct g7_render_trial_receipt rcpt;
        struct g7_render_submit_status sst;

        REQUIRE(sim_job_alloc(s, AGXW_G17_JOB_MEM_BUNDLE, G7R_VDM_SIZE, &m) == 0, "vdm");
        b.vdm_pa = m.physical; b.vdm_cpu = m.cpu;
        REQUIRE(sim_job_alloc(s, AGXW_G17_JOB_MEM_BUNDLE, G7R_DATA_SIZE, &m) == 0, "data");
        b.data_pa = m.physical; b.data_cpu = m.cpu;
        REQUIRE(sim_job_alloc(s, AGXW_G17_JOB_MEM_BUNDLE, G7R_COLOR_SIZE, &m) == 0, "color");
        b.color_pa = m.physical; b.color_cpu = m.cpu;
        REQUIRE(sim_job_alloc(s, AGXW_G17_JOB_MEM_BUNDLE, G7R_USC_HELPER_SIZE, &m) == 0, "uh");
        b.usc_helper_pa = m.physical; b.usc_helper_cpu = m.cpu;
        REQUIRE(sim_job_alloc(s, AGXW_G17_JOB_MEM_BUNDLE, G7R_USC_CODE_SIZE, &m) == 0, "uc");
        b.usc_code_pa = m.physical; b.usc_code_cpu = m.cpu;

        REQUIRE(g7_render_submit_init(&s->boot, &s->jops, &b, &g7_render_compiled_bundle) == G7R_SUBMIT_OK,
                "legacy init succeeded");
        /* Retire 2 preflight passes (retirements == 2). */
        REQUIRE(g7_render_trial_run_selftest(NULL) == G7R_TRIAL_OK, "legacy 2-pass selftest");
        /* Now stall draw 3 (Mode 5 guest triangle): must time out at 500 ms, NOT 10 s! */
        s->stall_completion = 1;
        REQUIRE(g7_render_trial_preset_d3dcheck(0u, 3u, &req) == G7R_TRIAL_OK, "d3d9");
        REQUIRE(g7_render_trial_execute(&req, NULL, 0u, 0u, &rcpt) == G7R_TRIAL_ERR_SUBMIT &&
                rcpt.submit_error == G7R_SUBMIT_ERR_TIMEOUT,
                "legacy Mode-5 post-preflight stall timed out");
        g7_render_submit_get_status(&sst);
        REQUIRE(sst.faulted == 1u &&
                sst.last_elapsed_us >= G7R_SUBMIT_LIVE_NORMAL_TIMEOUT_US &&
                sst.last_elapsed_us < UINT64_C(600000),
                "Mode-5 post-preflight timeout bounded to 500 ms");
        sim_teardown(s);
        neg++;
    }

    /* 8. TTBAT drift mid-session -> terminal fault + permanent refusal. */
    {
        struct sim_env *s = sim_create();
        struct g7_render_trial_request req;
        struct g7_render_trial_receipt rcpt;
        struct g7_render_submit_status sst;

        REQUIRE(g7_render_submit_open(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                      G7R_OPEN_LIVE_TRIAL) == G7R_SUBMIT_OK, "open");
        g7_render_submit_get_status(&sst);
        /* Corrupt TTBAT[context].ttb0! */
        wr64(s->ttbs_mem + (size_t)sst.context * 16u, sst.ttb0 ^ PAGE_SZ);
        REQUIRE(g7_render_trial_preset_selftest(0u, &req) == G7R_TRIAL_OK, "preset");
        REQUIRE(g7_render_trial_execute(&req, NULL, 0u, 0u, &rcpt) == G7R_TRIAL_ERR_SUBMIT &&
                rcpt.submit_error == G7R_SUBMIT_ERR_FAULT,
                "TTBAT drift caught with ERR_FAULT");
        g7_render_submit_get_status(&sst);
        REQUIRE(sst.faulted == 1u, "TTBAT drift latched terminal fault");
        sim_teardown(s);
        neg++;
    }

    /* 9. Firmware halt during poll -> ERR_FAULT + idle detects fault. */
    {
        struct sim_env *s = sim_create();
        struct g7_render_submit_status sst;
        REQUIRE(g7_render_submit_open(&s->boot, &s->jops, &g7_render_compiled_bundle,
                                      G7R_OPEN_LIVE_TRIAL) == G7R_SUBMIT_OK, "open");
        s->halt_on_poll = 1;
        REQUIRE(g7_render_submit_idle() == G7R_SUBMIT_ERR_FAULT,
                "idle catches firmware halt");
        g7_render_submit_get_status(&sst);
        REQUIRE(sst.faulted == 1u, "idle halt latched terminal fault");
        sim_teardown(s);
        neg++;
    }

    /* 10. Invalid trial requests rejected fail-closed before submission. */
    {
        struct g7_render_trial_request req;
        struct g7_render_trial_frame_data fd;
        REQUIRE(g7_render_trial_preset_d3dcheck(0u, 1u, &req) == G7R_TRIAL_OK, "base");

        req.request_id = 0u;
        REQUIRE(g7_render_trial_build_frame(&req, &fd) == G7R_TRIAL_ERR_REQUEST, "zero id rejected");
        neg++;

        req.request_id = 1u;
        req.tri_x[2] = req.tri_x[0];
        req.tri_y[2] = req.tri_y[0]; /* degenerate zero-area triangle */
        REQUIRE(g7_render_trial_build_frame(&req, &fd) == G7R_TRIAL_ERR_REQUEST, "degenerate tri rejected");
        neg++;
    }

    *neg_out = neg;
    return 0;
}

int main(void)
{
    uint32_t f32_checks = 0u;
    uint32_t live_frames = 0u;
    uint32_t live_mesa = 0u;
    uint32_t d3d9_mask = 0u;
    uint32_t d3d9ex_mask = 0u;
    uint32_t depth_passes = 0u;
    uint32_t fault_negs = 0u;

    if (test_integer_f32_helpers(&f32_checks) != 0)
        return 1;
    if (test_live_trial_session(&live_frames, &live_mesa, &d3d9_mask, &d3d9ex_mask) != 0)
        return 1;
    if (test_depth_session(&depth_passes) != 0)
        return 1;
    if (test_fault_injection(&fault_negs) != 0)
        return 1;

    printf("{\n"
           "  \"schema\": \"glass7.agx.render-host-e2e.v1\",\n"
           "  \"status\": \"ok\",\n"
           "  \"executed_on_device\": false,\n"
           "  \"integer_f32_checks\": %u,\n"
           "  \"live_trial_frames_retired\": %u,\n"
           "  \"live_trial_mesa_validated\": %u,\n"
           "  \"d3d9_mask_fnv32\": \"0x%08x\",\n"
           "  \"d3d9ex_mask_fnv32\": \"0x%08x\",\n"
           "  \"depth_probe_passes_retired\": %u,\n"
           "  \"fault_injection_checks\": %u\n"
           "}\n",
           f32_checks, live_frames, live_mesa,
           d3d9_mask, d3d9ex_mask,
           depth_passes, fault_negs);
    return 0;
}
