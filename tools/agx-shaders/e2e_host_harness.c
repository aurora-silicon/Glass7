/* SPDX-License-Identifier: MIT */
/*
 * Offline host E2E harness for tools/agx-shaders/.
 *
 * Links:
 *   - tools/agx-shaders/g7_agx_shader_abi.c (freestanding SHA-256, D3D9 token
 *     validator, .g7sb verifier, G7R_DATA_VA constant stager)
 *   - REAL firmware/agx/render/{g7_render_encode.c, g7_depth.c, g7_render_submit.c}
 *   - REAL upstream AppleAgxWddm/core (agxw_g15_job.c, agx_uat.c, ...)
 *   - ALL 5 REAL Aurora Mesa AGX3B stream validators:
 *       asahi_g17p_stream_validate
 *       asahi_g17p_render_aux_validate
 *       asahi_g15_render_zls_validate
 *       asahi_g15s_render_packet_validate
 *       asahi_g15s_vdm_gate
 *
 * Verifies every dynamically compiled .g7sb bundle (including the real
 * tools/d3dprobe SM 2.0 VS+PS pair with c0 staged at G7R_DATA_VA + 0x0600)
 * through live 42/42 UAT page-table walks and all 5 Mesa AGX3B validators,
 * plus fail-closed tamper, unpinned-load, and invalid-token rejection tests.
 *
 * Qualification boundary: executed_on_device is always false.
 */

#include <inttypes.h>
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
#include "g7_render.h"
#include "g7_render_submit.h"
#include "g7_agx_shader_abi.h"

#include "drm-uapi/asahi_drm.h"
#include "asahi_agx3b_stream_validator.h"
#include "asahi_g15s_stream_gate.h"

#define PAGE_SZ         UINT64_C(0x4000)
#define SIM_PHYS_BASE   UINT64_C(0x10100000000)
#define SIM_MAX_ALLOCS  1024u
#define SIM_MAX_FW_MAPS 1024u
#define SIM_MAX_UAT_PGS 1024u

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

static uint32_t f32_to_bits(float f)
{
    uint32_t b;
    memcpy(&b, &f, sizeof(b));
    return b;
}

static bool hex_to_bytes32(const char *hex, uint8_t out[32])
{
    if (!hex || strlen(hex) != 64u)
        return false;
    for (size_t i = 0; i < 32u; ++i) {
        unsigned hi, lo;
        char c0 = hex[2u * i];
        char c1 = hex[2u * i + 1u];
        if (c0 >= '0' && c0 <= '9') hi = (unsigned)(c0 - '0');
        else if (c0 >= 'a' && c0 <= 'f') hi = (unsigned)(c0 - 'a' + 10);
        else if (c0 >= 'A' && c0 <= 'F') hi = (unsigned)(c0 - 'A' + 10);
        else return false;
        if (c1 >= '0' && c1 <= '9') lo = (unsigned)(c1 - '0');
        else if (c1 >= 'a' && c1 <= 'f') lo = (unsigned)(c1 - 'a' + 10);
        else if (c1 >= 'A' && c1 <= 'F') lo = (unsigned)(c1 - 'A' + 10);
        else return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static uint8_t *read_whole_file(const char *path, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1u, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *len_out = (size_t)sz;
    return buf;
}

/* ---- Minimal In-Memory G15C RTKit / 42/42 UAT Firmware Responder ---- */

struct sim_alloc {
    uint64_t pa;
    uint64_t size;
    uint8_t *cpu;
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

    struct sim_channel_req ch_ring[3][64];
    uint32_t ch_prod[3];
    uint32_t ch_cons[3];

    uint64_t ticks;
    uint32_t pending_polls;
    uint32_t retire_after_polls;
    int has_pending_ta;
    uint32_t ta_ctx;
    uint64_t ta_vdm_base;
    uint64_t ta_next_uma;
    uint64_t ta_ppp_ctrl;
    uint64_t ta_usc_base;

    /* Expected constant checks verified through live UAT walk! */
    uint32_t expect_ps_c0_mask;
    uint32_t expect_ps_c0_bits[4];
    uint32_t expected_vertices[6][16];
    uint32_t expected_stride;
    uint32_t vertices_checked;
    uint32_t sampled_banks;
    uint32_t expect_vs_c0_mask;
    uint32_t expect_vs_c0_bits[4];

    uint32_t mesa_validated_frames;
    uint32_t mesa_validation_failures;
    uint32_t uat_const_checks_passed;
    uint32_t last_draws_seen;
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
    return (chip_id == UINT32_C(0x6031)) ? &g_sim_t6031_chip : NULL;
}

static uint8_t *sim_phys_to_cpu(struct sim_env *s, uint64_t pa, uint64_t size)
{
    if (!s || size == 0u || pa + size < pa)
        return NULL;
    for (uint32_t i = 0u; i < s->alloc_count; ++i) {
        struct sim_alloc *a = &s->allocs[i];
        if (pa >= a->pa && (pa - a->pa) <= a->size && size <= a->size - (pa - a->pa))
            return a->cpu + (pa - a->pa);
    }
    for (uint32_t i = 0u; i < s->uat_count; ++i) {
        if (pa >= s->uat_pas[i] && (pa - s->uat_pas[i]) <= PAGE_SZ &&
            size <= PAGE_SZ - (pa - s->uat_pas[i]))
            return s->uat_pages[i] + (pa - s->uat_pas[i]);
    }
    return NULL;
}

static uint8_t *sim_fw_to_cpu(struct sim_env *s, uint64_t fw_va, uint64_t size)
{
    if (!s || size == 0u || fw_va + size < fw_va)
        return NULL;
    for (uint32_t i = 0u; i < s->fw_map_count; ++i) {
        struct sim_fw_map *m = &s->fw_maps[i];
        if (fw_va >= m->va && (fw_va - m->va) <= m->size &&
            size <= m->size - (fw_va - m->va)) {
            return sim_phys_to_cpu(s, m->pa + (fw_va - m->va), size);
        }
    }
    return NULL;
}

struct uat_mesa_ctx {
    struct sim_env *s;
    uint32_t ctx;
};

static bool uat_translate_one_page(struct sim_env *s, uint32_t ctx,
                                   uint64_t page_va, uint64_t *pa_out)
{
    if (!s || ctx >= NTASI_AGX_UAT_NUM_CONTEXTS)
        return false;
    uint64_t ttb0 = rd64(s->ttbs_mem + (size_t)ctx * 16u + 0u);
    uint64_t ttb1 = rd64(s->ttbs_mem + (size_t)ctx * 16u + 8u);
    uint64_t root0_pa = ttb0 & UINT64_C(0x0000ffffffffc000);
    uint64_t root1_pa = ttb1 & UINT64_C(0x0000ffffffffc000);
    if (!root0_pa || !root1_pa)
        return false;

    struct agxw_kernel_uat_page root0, root1;
    if (s->boot.config.uat_ops.resolve_page(s->boot.config.uat_ops.context, root0_pa, &root0) != 0 ||
        s->boot.config.uat_ops.resolve_page(s->boot.config.uat_ops.context, root1_pa, &root1) != 0)
        return false;

    struct agxw_kernel_uat_mapper vm;
    const struct ntasi_agx_uat_params geom42 = {42u, 42u};
    agxw_kernel_uat_init(&vm, &s->boot.config.uat_ops);
    if (agxw_kernel_uat_configure_geometry(&vm, &root0, &root1,
                                           UINT64_C(0x4000),
                                           (UINT64_C(1) << 42) - UINT64_C(0x8000),
                                           &geom42) != AGXW_KERNEL_UAT_OK)
        return false;

    uint64_t pa = 0u, pte = 0u;
    if (agxw_kernel_uat_translate(&vm, page_va, &pa, &pte) != 0)
        return false;
    *pa_out = pa;
    return true;
}

static bool uat_mesa_owned(void *data, uint64_t addr, size_t size)
{
    struct uat_mesa_ctx *u = (struct uat_mesa_ctx *)data;
    if (!u || size == 0u || addr + size < addr)
        return false;
    uint64_t p0 = addr & ~(PAGE_SZ - 1u);
    uint64_t p1 = (addr + size - 1u) & ~(PAGE_SZ - 1u);
    for (uint64_t p = p0; p <= p1; p += PAGE_SZ) {
        uint64_t pa = 0u;
        if (!uat_translate_one_page(u->s, u->ctx, p, &pa))
            return false;
        if (!sim_phys_to_cpu(u->s, pa, PAGE_SZ))
            return false;
    }
    return true;
}

static bool uat_mesa_read(void *data, uint64_t addr, void *dst, size_t size)
{
    struct uat_mesa_ctx *u = (struct uat_mesa_ctx *)data;
    uint8_t *out = (uint8_t *)dst;
    size_t done = 0u;
    if (!u || !dst || size == 0u || addr + size < addr)
        return false;
    while (done < size) {
        uint64_t cur = addr + done;
        uint64_t page = cur & ~(PAGE_SZ - 1u);
        size_t off = (size_t)(cur - page);
        size_t chunk = (size - done < PAGE_SZ - off) ? (size - done) : (PAGE_SZ - off);
        uint64_t pa = 0u;
        if (!uat_translate_one_page(u->s, u->ctx, page, &pa))
            return false;
        uint8_t *cpu = sim_phys_to_cpu(u->s, pa + off, chunk);
        if (!cpu)
            return false;
        memcpy(out + done, cpu, chunk);
        done += chunk;
    }
    return true;
}

static bool uat_mesa_span(void *data, uint64_t addr, size_t *avail_out)
{
    struct uat_mesa_ctx *u = (struct uat_mesa_ctx *)data;
    if (!u || !avail_out)
        return false;
    size_t total = 0u;
    uint64_t cur = addr;
    for (unsigned pg = 0u; pg < 256u; ++pg) {
        uint64_t page = cur & ~(PAGE_SZ - 1u);
        uint64_t pa = 0u;
        if (!uat_translate_one_page(u->s, u->ctx, page, &pa) ||
            !sim_phys_to_cpu(u->s, pa, PAGE_SZ))
            break;
        size_t off = (size_t)(cur - page);
        total += (size_t)(PAGE_SZ - off);
        cur = page + PAGE_SZ;
    }
    *avail_out = total;
    return total > 0u;
}

static int sim_validate_render(struct sim_env *s, const uint8_t *fs_work)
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
    struct asahi_g15s_gate_memory g_mem = {
        .data = &uctx,
        .read = uat_mesa_read,
        .verbose = false,
    };
    if (!asahi_g15s_vdm_gate(&g_mem, cmd.vdm_ctrl_stream_base)) {
        s->mesa_validation_failures++;
        return -1;
    }
    s->mesa_validated_frames++;
    s->last_draws_seen = m_stats.draws;

    /* Read the same interleaved addresses that gl_VertexIndex selects.
     * Distinct UVs catch missing inputs and accidental 32-byte stepping. */
    for (unsigned i = 0; i < 6; ++i) {
        uint8_t raw[64];
        uint64_t va = G7R_DATA_VA + G7R_VERTEX_BUF_OFF + i * s->expected_stride;
        if (!uat_mesa_read(&uctx, va, raw, s->expected_stride) ||
            memcmp(raw, s->expected_vertices[i], s->expected_stride) != 0)
            return -1;
        ++s->vertices_checked;
    }

    if (s->sampled_banks) {
        for (unsigned bank = 0; bank < 2; ++bank) {
            uint8_t raw[1024];
            if (!uat_mesa_read(&uctx, G7R_DATA_VA + 0x800 + bank * 1024, raw, sizeof(raw)))
                return -1;
            for (unsigned i = 0; i < 256; ++i) {
                uint32_t expected = bank ? ((i & 8) ? 0xff202040 : 0xff404010)
                                         : ((i & 8) ? 0xff104010 : 0xff102040);
                if (rd32(raw + i * 4) != expected)
                    return -1;
            }
        }
    }
    /* Verify staged D3D9 constants are visible at exact GPU VAs through live UAT! */
    if (s->expect_ps_c0_mask & 1u) {
        uint8_t raw[16];
        if (!uat_mesa_read(&uctx, G7S_PS_CONST_GPU_VA, raw, sizeof(raw)))
            return -1;
        for (unsigned c = 0u; c < 4u; ++c) {
            if (rd32(raw + c * 4u) != s->expect_ps_c0_bits[c])
                return -1;
        }
        s->uat_const_checks_passed++;
    }
    if (s->expect_vs_c0_mask & 1u) {
        uint8_t raw[16];
        if (!uat_mesa_read(&uctx, G7S_VS_CONST_GPU_VA, raw, sizeof(raw)))
            return -1;
        for (unsigned c = 0u; c < 4u; ++c) {
            if (rd32(raw + c * 4u) != s->expect_vs_c0_bits[c])
                return -1;
        }
        s->uat_const_checks_passed++;
    }
    return 0;
}

static void sim_process_channel(struct sim_env *s, uint32_t ch)
{
    while (s->ch_cons[ch] < s->ch_prod[ch]) {
        struct sim_channel_req *req = &s->ch_ring[ch][s->ch_cons[ch] % 64u];
        uint8_t *qi = sim_fw_to_cpu(s, req->qinfo_va, 0x100u);
        if (!qi) { s->bs.halted = 1u; return; }
        uint64_t qstate_va = rd64(qi + 0x00u);
        uint64_t ring_va = rd64(qi + 0x08u);
        uint64_t sched_va = rd64(qi + 0x78u);
        uint8_t *qs = sim_fw_to_cpu(s, qstate_va, 0x60u);
        uint8_t *ring = sim_fw_to_cpu(s, ring_va, 128u * 8u);
        uint8_t *sc = sim_fw_to_cpu(s, sched_va, 0x10u);
        if (!qs || !ring || !sc) { s->bs.halted = 1u; return; }
        uint32_t rd = rd32(qs + 0x30u);
        uint32_t wr = rd32(qs + 0x40u);
        while (rd != wr) {
            uint64_t entry_va = rd64(ring + (size_t)rd * 8u);
            uint8_t *ent = sim_fw_to_cpu(s, entry_va, 0x40u);
            if (!ent) { s->bs.halted = 1u; return; }
            uint32_t wtype = rd32(ent + 0x00u);
            if (ch == AGXW_G15_CHANNEL_TA && (((rd32(sc + 0x00u) >> 16) & 0xffu) != 4u) && wtype != 0u) {
                wr32(sc + 0x00u, UINT32_C(0x00040101));
            } else if (ch == AGXW_G15_CHANNEL_TA && wtype == 0u) {
                uint8_t *w = sim_fw_to_cpu(s, entry_va, 0x940u);
                if (!w) { s->bs.halted = 1u; return; }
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
                    if (sel == 0x1c880u) s->ta_vdm_base = G7R_COMPACT_BASE + val;
                    else if (sel == 0x10121u) s->ta_ppp_ctrl = val;
                    else if (sel == 0x10061u) s->ta_usc_base = val;
                }
                s->ta_next_uma = scene ? rd64(scene + 0x500u) : 0u;
                s->has_pending_ta = 1;
                uint8_t *ts_s = sim_fw_to_cpu(s, ts_s_va, 8u);
                uint8_t *ts_e = sim_fw_to_cpu(s, ts_e_va, 8u);
                uint8_t *ust = sim_fw_to_cpu(s, user_st_va, 4u);
                uint8_t *fst = sim_fw_to_cpu(s, fw_st_va, 4u);
                if (ts_s) wr64(ts_s, s->ticks + 100u);
                if (ts_e) wr64(ts_e, s->ticks + 500u);
                if (fst) wr32(fst, target);
                if (ust) wr32(ust, target);
            } else if (ch == AGXW_G15_CHANNEL_FS && wtype == 1u) {
                uint8_t *w = sim_fw_to_cpu(s, entry_va, 0xca0u);
                if (!w) { s->bs.halted = 1u; return; }
                uint64_t user_st_va = rd64(w + 0xbc0u);
                uint64_t fw_st_va = rd64(w + 0xbc8u);
                uint32_t target = rd32(w + 0xbd0u);
                uint64_t ts_s_va = rd64(w + 0xc10u);
                uint64_t ts_e_va = rd64(w + 0xc18u);
                uint64_t uma_va = rd64(w + 0xc46u);
                if (sim_validate_render(s, w) != 0) {
                    s->bs.halted = 1u;
                    return;
                }
                uint8_t *ts_s = sim_fw_to_cpu(s, ts_s_va, 8u);
                uint8_t *ts_e = sim_fw_to_cpu(s, ts_e_va, 8u);
                uint8_t *ust = sim_fw_to_cpu(s, user_st_va, 4u);
                uint8_t *fst = sim_fw_to_cpu(s, fw_st_va, 4u);
                uint8_t *uma = sim_fw_to_cpu(s, uma_va, 0xa0u);
                if (ts_s) wr64(ts_s, s->ticks + 600u);
                if (ts_e) wr64(ts_e, s->ticks + 1400u);
                if (uma && s->has_pending_ta) wr64(uma + 0x54u, s->ta_next_uma);
                if (fst) wr32(fst, target);
                if (ust) wr32(ust, target);
                s->has_pending_ta = 0;
            }
            rd = (rd + 1u) % 128u;
            wr32(qs + 0x30u, rd);
        }
        s->ch_cons[ch]++;
    }
}

/* Platform callbacks & G15C boot stubs */
static uint32_t sim_read32(void *c, uint32_t w, uint32_t o) { (void)c; (void)w; (void)o; return 0u; }
static void sim_write32(void *c, uint32_t w, uint32_t o, uint32_t v) { (void)c; (void)w; (void)o; (void)v; }
static uint64_t sim_read64(void *c, uint32_t w, uint32_t o) { (void)c; (void)w; (void)o; return 0u; }
static void sim_write64(void *c, uint32_t w, uint32_t o, uint64_t v) { (void)c; (void)w; (void)o; (void)v; }
static void sim_sleep_us(void *ctx, uint32_t us) { struct sim_env *s = (struct sim_env *)ctx; if (s) s->ticks += (uint64_t)us * 24u; }
static uint64_t sim_counter(void *ctx) { struct sim_env *s = (struct sim_env *)ctx; if (!s) return 0u; s->ticks += 12u; return s->ticks; }
static void sim_barrier(void *ctx) { (void)ctx; }
static void sim_tlbi_all(void *ctx) { (void)ctx; }
static void sim_tlbi_asid(void *ctx, uint32_t a) { (void)ctx; (void)a; }
static int sim_alloc_dma(void *c, uint32_t r, uint8_t e, uint64_t n, uint64_t *p) { (void)c; (void)r; (void)e; (void)n; (void)p; return -1; }
static void sim_clean_poc(void *ctx, const void *p, size_t n) { (void)ctx; (void)p; (void)n; }

static int32_t sim_uat_alloc(void *ctx, uint32_t level, struct agxw_kernel_uat_page *out)
{
    struct sim_env *s = (struct sim_env *)ctx;
    (void)level;
    if (!s || !out || s->uat_count >= SIM_MAX_UAT_PGS)
        return -1;
    uint8_t *pg = (uint8_t *)calloc(1u, PAGE_SZ);
    if (!pg)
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

static void sim_uat_free(void *ctx, const struct agxw_kernel_uat_page *page) { (void)ctx; (void)page; }

static int32_t sim_uat_read64(void *ctx, const struct agxw_kernel_uat_page *page,
                              uint32_t off, uint64_t *out)
{
    (void)ctx;
    if (!page || !page->cpu_cookie || !out || (off & 7u) != 0u || off > PAGE_SZ - 8u)
        return -1;
    *out = rd64((const uint8_t *)(uintptr_t)page->cpu_cookie + off);
    return 0;
}

static int32_t sim_uat_write64(void *ctx, const struct agxw_kernel_uat_page *page,
                               uint32_t off, uint64_t value)
{
    (void)ctx;
    if (!page || !page->cpu_cookie || (off & 7u) != 0u || off > PAGE_SZ - 8u)
        return -1;
    wr64((uint8_t *)(uintptr_t)page->cpu_cookie + off, value);
    return 0;
}

static int32_t sim_uat_resolve(void *ctx, uint64_t pa, struct agxw_kernel_uat_page *out)
{
    struct sim_env *s = (struct sim_env *)ctx;
    if (!s || !out)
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
    (void)purpose;
    if (!s || !out || bytes == 0u || (bytes & (PAGE_SZ - 1u)) != 0u ||
        s->alloc_count >= SIM_MAX_ALLOCS)
        return -1;
    uint8_t *cpu = (uint8_t *)calloc(1u, (size_t)bytes);
    if (!cpu)
        return -1;
    uint64_t pa = s->next_pa;
    s->next_pa += bytes;
    struct sim_alloc *a = &s->allocs[s->alloc_count++];
    a->pa = pa;
    a->size = bytes;
    a->cpu = cpu;
    out->cpu = cpu;
    out->physical = pa;
    out->bytes = bytes;
    return 0;
}

static int sim_read_phys(void *ctx, uint64_t pa, void *dst, uint32_t size)
{
    struct sim_env *s = (struct sim_env *)ctx;
    if (!s || !dst || size == 0u || size > 48u ||
        (pa & (PAGE_SZ - 1u)) + size > PAGE_SZ)
        return -1;
    uint8_t *cpu = sim_phys_to_cpu(s, pa, size);
    if (!cpu)
        return -1;
    memcpy(dst, cpu, size);
    return 0;
}

int agxw_g15_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx,
                                  uint64_t ttb0, uint64_t ttb1)
{
    if (!b || ctx >= NTASI_AGX_UAT_NUM_CONTEXTS)
        return -1;
    uint8_t *ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    if (!ttbs)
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
    if (!s || s->fw_map_count >= SIM_MAX_FW_MAPS)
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
    if (!s || channel >= 3u)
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
    return (s && channel < 3u && s->ch_cons[channel] == s->ch_prod[channel]) ? 1 : 0;
}

uint32_t agxw_g15_boot_channel_producer(const struct agxw_g17_boot *b, uint32_t channel)
{
    struct sim_env *s = g_sim;
    (void)b;
    return (s && channel < 3u) ? s->ch_prod[channel] : 0u;
}

int agxw_g15_boot_channel_passed(const struct agxw_g17_boot *b, uint32_t channel,
                                 uint32_t start, uint32_t record)
{
    struct sim_env *s = g_sim;
    (void)b; (void)start;
    return (s && channel < 3u && s->ch_cons[channel] >= record) ? 1 : 0;
}

int agxw_g15_boot_poll(struct agxw_g17_boot *b)
{
    struct sim_env *s = g_sim;
    (void)b;
    if (!s)
        return -1;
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

int agxw_g15_boot_poll_events(struct agxw_g17_boot *b) { return agxw_g15_boot_poll(b); }
int agxw_g15_boot_halted(struct agxw_g17_boot *b) { (void)b; return (g_sim && g_sim->bs.halted) ? 1 : 0; }
uint32_t agxw_g15_boot_phase(const struct agxw_g17_boot *b) { (void)b; return 0u; }
void agxw_g15_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail)
{ (void)status; (void)detail; if (b) b->faulted = 1u; }
void agxw_g15_boot_clear_fault_capture(struct agxw_g17_boot *b) { (void)b; }
void agxw_g15_boot_capture_fault_snapshot(struct agxw_g17_boot *b) { (void)b; }
int agxw_g15_boot_drain_recovery_rings(struct agxw_g17_boot *b) { (void)b; return 0; }
int agxw_g15_boot_recover(struct agxw_g17_boot *b, int hi, void (*cb)(void *), void *ctx)
{ (void)b; (void)hi; (void)cb; (void)ctx; return AGXW_G17_JOB_ERR_BUSY; }
struct agxw_g15_recover_diag *agxw_g15_boot_recover_diag(struct agxw_g17_boot *b)
{ return b ? &((struct agxw_g15_boot_state *)b->g15)->recover_diag : NULL; }
struct agxw_g15_fault_log *agxw_g15_boot_fault_log(struct agxw_g17_boot *b)
{ return b ? &((struct agxw_g15_boot_state *)b->g15)->fault_log : NULL; }

static void sim_init(struct sim_env *s)
{
    memset(s, 0, sizeof(*s));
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
}

static void sim_destroy(struct sim_env *s)
{
    for (uint32_t i = 0u; i < s->alloc_count; ++i)
        free(s->allocs[i].cpu);
    for (uint32_t i = 0u; i < s->uat_count; ++i)
        free(s->uat_pages[i]);
    g7_render_submit_test_reset();
    g_sim = NULL;
    memset(s, 0, sizeof(*s));
}

/* ---- Exercise one dynamically compiled .g7sb bundle end-to-end ---- */

static int test_bundle_e2e(const char *label, const char *g7sb_path,
                           const char *expected_sha_hex,
                           uint32_t *mesa_frames_out,
                           uint32_t *uat_consts_out,
                           uint32_t *draws_seen_out, uint32_t *stride_out)
{
    size_t blob_len = 0u;
    uint8_t *blob = read_whole_file(g7sb_path, &blob_len);
    REQUIRE(blob != NULL, "failed to read .g7sb file");

    uint8_t pinned[32];
    REQUIRE(hex_to_bytes32(expected_sha_hex, pinned), "invalid expected sha256 hex");

    /* 1. Unpinned load MUST fail closed with G7S_ERR_UNPINNED! */
    struct g7s_bundle_view view;
    REQUIRE(g7s_validate_binary_bundle(blob, blob_len, NULL,
                                       G7S_VERIFY_REQUIRE_PINNED_SHA256, &view) == G7S_ERR_UNPINNED,
            "unpinned .g7sb load was not rejected");

    /* 2. Pinned load MUST succeed and pass g7_render_validate_bundle()! */
    int vrc = g7s_validate_binary_bundle(blob, blob_len, pinned,
                                         G7S_VERIFY_REQUIRE_PINNED_SHA256, &view);
    if (vrc != G7S_OK) {
        fprintf(stderr, "FAIL: g7s_validate_binary_bundle(%s) returned %d\n", label, vrc);
        free(blob);
        return 1;
    }
    REQUIRE(g7_render_validate_bundle(&view.render_bundle) == G7R_ENCODE_OK,
            "g7_render_validate_bundle rejected .g7sb render_bundle view");

    /* 3. Boot in-memory 42/42 UAT + agxw_g15_job + g7_render_submit_init! */
    struct sim_env *sim = (struct sim_env *)calloc(1u, sizeof(*sim));
    REQUIRE(sim != NULL, "calloc sim_env");
    sim_init(sim);
    g7_render_submit_test_reset();

    struct agxw_g17_job_memory vdm_a, data_a, color_a, helper_a, code_a;
    REQUIRE(sim_job_alloc(sim, 0, G7R_VDM_SIZE, &vdm_a) == 0 &&
            sim_job_alloc(sim, 0, G7R_DATA_SIZE, &data_a) == 0 &&
            sim_job_alloc(sim, 0, G7R_COLOR_SIZE, &color_a) == 0 &&
            sim_job_alloc(sim, 0, G7R_USC_HELPER_SIZE, &helper_a) == 0 &&
            sim_job_alloc(sim, 0, G7R_USC_CODE_SIZE, &code_a) == 0,
            "sim buffer allocation failed");

    struct g7_render_buffers bufs = {
        .vdm_pa = vdm_a.physical, .vdm_cpu = vdm_a.cpu,
        .data_pa = data_a.physical, .data_cpu = data_a.cpu,
        .color_pa = color_a.physical, .color_cpu = color_a.cpu,
        .usc_helper_pa = helper_a.physical, .usc_helper_cpu = helper_a.cpu,
        .usc_code_pa = code_a.physical, .usc_code_cpu = code_a.cpu,
    };

    int irc = g7_render_submit_init(&sim->boot, &sim->jops, &bufs, &view.render_bundle);
    if (irc != G7R_SUBMIT_OK) {
        fprintf(stderr, "FAIL: g7_render_submit_init(%s) returned %d\n", label, irc);
        sim_destroy(sim);
        free(sim);
        free(blob);
        return 1;
    }

    /* 4. Stage active D3D9 constants into G7R_DATA_VA + G7S_{VS,PS}_CONST_OFF! */
    uint32_t vs_consts[G7S_MAX_CONSTS][4];
    uint32_t ps_consts[G7S_MAX_CONSTS][4];
    memset(vs_consts, 0, sizeof(vs_consts));
    memset(ps_consts, 0, sizeof(ps_consts));
    /* Identity matrix in VS c0..c3 + scale color in c4 */
    vs_consts[0][0] = f32_to_bits(1.0f);
    vs_consts[1][1] = f32_to_bits(1.0f);
    vs_consts[2][2] = f32_to_bits(1.0f);
    vs_consts[3][3] = f32_to_bits(1.0f);
    vs_consts[4][0] = f32_to_bits(1.0f);
    vs_consts[4][1] = f32_to_bits(1.0f);
    vs_consts[4][2] = f32_to_bits(1.0f);
    vs_consts[4][3] = f32_to_bits(1.0f);
    if (strcmp(label, "d3dprobe_sm20") == 0) {
        vs_consts[0][0] = vs_consts[0][1] = f32_to_bits(0.5f);
        vs_consts[0][2] = vs_consts[0][3] = f32_to_bits(1.0f);
    }
    /* Exact tools/d3dprobe g_sh_ps_c0 = {0.75, 0.25, 0.0, 0.0} */
    ps_consts[0][0] = f32_to_bits(0.75f);
    ps_consts[0][1] = f32_to_bits(0.25f);
    ps_consts[0][2] = f32_to_bits(0.0f);
    ps_consts[0][3] = f32_to_bits(0.0f);
    ps_consts[1][0] = f32_to_bits(0.5f);
    ps_consts[1][1] = f32_to_bits(0.5f);
    ps_consts[1][2] = f32_to_bits(0.5f);
    ps_consts[1][3] = f32_to_bits(1.0f);

    REQUIRE(g7s_stage_consts_from_abi(&view.abi, bufs.data_cpu, vs_consts, ps_consts) == G7S_OK,
            "g7s_stage_consts_from_abi failed");

    sim->expect_vs_c0_mask = view.abi.vs_const_mask;
    sim->expect_ps_c0_mask = view.abi.ps_const_mask;
    memcpy(sim->expect_vs_c0_bits, vs_consts[0], sizeof(vs_consts[0]));
    memcpy(sim->expect_ps_c0_bits, ps_consts[0], sizeof(ps_consts[0]));

    /* 5. Submit exact tools/d3dprobe 128x128 clip-space quad draw! */
    struct g7_render_vertex verts[6];
    const float qpos[6][4] = {
        {-1.0f,  1.0f, 0.0f, 1.0f},
        { 1.0f,  1.0f, 0.0f, 1.0f},
        { 1.0f, -1.0f, 0.0f, 1.0f},
        {-1.0f,  1.0f, 0.0f, 1.0f},
        { 1.0f, -1.0f, 0.0f, 1.0f},
        {-1.0f, -1.0f, 0.0f, 1.0f},
    };
    for (unsigned i = 0u; i < 6u; ++i) {
        verts[i].pos_bits[0] = f32_to_bits(qpos[i][0]);
        verts[i].pos_bits[1] = f32_to_bits(qpos[i][1]);
        verts[i].pos_bits[2] = f32_to_bits(qpos[i][2]);
        verts[i].pos_bits[3] = f32_to_bits(qpos[i][3]);
        verts[i].color_bits[0] = f32_to_bits(0.125f);
        verts[i].color_bits[1] = f32_to_bits(0.25f);
        verts[i].color_bits[2] = f32_to_bits(0.50f);
        verts[i].color_bits[3] = f32_to_bits(1.0f);
    }

    struct g7_render_draw draw;
    memset(&draw, 0, sizeof(draw));
    draw.primitive = G7R_PRIM_TRIANGLES;
    draw.vertex_start = 0u;
    draw.vertex_count = 6u;
    draw.instance_count = 1u;
    draw.cull_mode = G7R_CULL_NONE;

    struct g7_render_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.width = 128u;
    frame.height = 128u;
    frame.stride_B = 128u * 4u;
    frame.pixel_format = G7R_FMT_BGRA8_UNORM;
    g7r_argb8888_to_rgba_f32_bits(0xFF102030u, frame.clear_rgba_bits);
    frame.vertices = verts;
    frame.vertex_count = 6u;
    uint32_t uv[2][6][4];
    sim->expected_stride = view.abi.vertex_stride_bytes;
    for (unsigned i = 0; i < 6; ++i) {
        memcpy(sim->expected_vertices[i], &verts[i], sizeof(verts[i]));
        for (unsigned t = 0; t < 2; ++t) {
            for (unsigned c = 0; c < 4; ++c) {
                uint32_t bits = f32_to_bits((float)(i * 8 + t * 4 + c) / 64.0f);
                uv[t][i][c] = bits;
                sim->expected_vertices[i][8 + 4 * t + c] = bits;
            }
        }
    }
    if (sim->expected_stride >= 48u) frame.texcoord_bits[0] = uv[0];
    if (sim->expected_stride == 64u) frame.texcoord_bits[1] = uv[1];
    frame.draws = &draw;
    frame.draw_count = 1u;

    if (!strcmp(label, "windows_multi_ps")) {
        const uint32_t colors[] = {0xff102040, 0xff104010, 0xff404010, 0xff202040};
        sim->sampled_banks = (view.abi.flags >> G7S_POINT_SHIFT) & 3u;
        REQUIRE(sim->sampled_banks == 3, "missing sampler profile");
        for (unsigned bank = 0; bank < 2; ++bank)
            REQUIRE(g7s_stage_point_image(&view.abi, bufs.data_cpu, bank, 2, 1, colors + 2 * bank, 2)
                    == G7S_OK, "texture staging failed");
        REQUIRE(g7s_stage_point_image(&view.abi, bufs.data_cpu, 0, 2, 1, colors + 2, 1) != G7S_OK &&
                g7s_stage_point_image(&view.abi, bufs.data_cpu, 1, 3, 1, colors, 3) != G7S_OK &&
                g7s_stage_point_image(&view.abi, bufs.data_cpu, 2, 2, 1, colors, 2) != G7S_OK,
                "invalid image accepted");
    }
    int src = g7_render_submit_frame(&frame, 1u);
    if (src != G7R_SUBMIT_OK || sim->mesa_validated_frames != 1u ||
        sim->mesa_validation_failures != 0u || sim->last_draws_seen != 1u || sim->vertices_checked != 6u) {
        fprintf(stderr,
                "FAIL: submit/validate(%s) rc=%d validated=%u failures=%u draws=%u\n",
                label, src, sim->mesa_validated_frames,
                sim->mesa_validation_failures, sim->last_draws_seen);
        sim_destroy(sim);
        free(sim);
        free(blob);
        return 1;
    }

    if (sim->sampled_banks) {
        REQUIRE(g7_render_submit_frame(&frame, 2u) == G7R_SUBMIT_OK &&
                sim->vertices_checked == 12u && sim->mesa_validated_frames == 2u &&
                !sim->mesa_validation_failures, "resident image did not survive second draw");
    }
    *mesa_frames_out = sim->mesa_validated_frames;
    *uat_consts_out = sim->uat_const_checks_passed;
    *draws_seen_out = sim->last_draws_seen;
    *stride_out = sim->expected_stride;

    g7_render_submit_close();
    sim_destroy(sim);
    free(sim);
    free(blob);
    return 0;
}

#include "windows_multi.h"

/* ---- Negative C-layer tamper, unsafe-load, and token rejection checks ---- */

static int test_negative_c_checks(const char *d3dprobe_g7sb_path,
                                  const char *d3dprobe_sha_hex,
                                  const char *d3dprobe_vs_bin,
                                  const char *d3dprobe_ps_bin,
                                  uint32_t *neg_count_out)
{
    uint32_t passed = 0u;

    /* 1. Verify freestanding C token validator accepts real tools/d3dprobe VS+PS. */
    size_t vs_len = 0u, ps_len = 0u;
    uint8_t *vs_raw = read_whole_file(d3dprobe_vs_bin, &vs_len);
    uint8_t *ps_raw = read_whole_file(d3dprobe_ps_bin, &ps_len);
    REQUIRE(vs_raw && ps_raw && (vs_len & 3u) == 0u && (ps_len & 3u) == 0u,
            "failed reading d3dprobe bytecode bins");
    struct g7s_d3d9_token_summary vs_sum, ps_sum;
    REQUIRE(g7s_d3d9_validate_tokens((const uint32_t *)vs_raw, vs_len / 4u, &vs_sum) == G7S_OK,
            "C validator rejected real d3dprobe VS");
    REQUIRE(g7s_d3d9_validate_tokens((const uint32_t *)ps_raw, ps_len / 4u, &ps_sum) == G7S_OK,
            "C validator rejected real d3dprobe PS");
    REQUIRE(g7s_d3d9_validate_linkage(&vs_sum, &ps_sum) == G7S_OK,
            "C linkage validator rejected real d3dprobe VS+PS");
    REQUIRE(vs_sum.runtime_const_mask == 1u && ps_sum.runtime_const_mask == 1u,
            "unexpected d3dprobe runtime const masks in C validator");
    free(vs_raw);
    free(ps_raw);

    REQUIRE(g7s_d3d9_validate_tokens(windows_multi, sizeof(windows_multi)/4, &ps_sum) == G7S_OK &&
            ps_sum.sampler_mask == 3, "C validator rejected Win7 dual texture program");
    /* 2. Negative C token validator checks. */
    {
        struct g7s_d3d9_token_summary tmp;
        const uint32_t ps30[2] = {0xFFFF0300u, 0x0000FFFFu};
        REQUIRE(g7s_d3d9_validate_tokens(ps30, 2u, &tmp) == G7S_ERR_VERSION, "ps_3_0 not rejected");
        passed++;

        const uint32_t texld_ps[9] = {
            0xFFFF0200u, 0x0200001Fu, 0x90000000u, 0xA00F0800u, /* dcl_2d s0 */
            0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u,
            0x0000FFFFu
        };
        REQUIRE(g7s_d3d9_validate_tokens(texld_ps, 9u, &tmp) == G7S_ERR_UNSUPPORTED_OP,
                "sampler/texld not rejected in C");
        passed++;

        const uint32_t texkill_ps[6] = {
            0xFFFF0200u, 0x01000041u, 0x800F0000u,
            0x02000001u, 0x800F0800u, 0x80E40000u
        };
        REQUIRE(g7s_d3d9_validate_tokens(texkill_ps, 6u, &tmp) == G7S_ERR_UNSUPPORTED_OP,
                "texkill not rejected in C");
        passed++;

        const uint32_t unlinked_ps[8] = {
            0xFFFF0200u,
            0x0200001Fu, 0x80000000u, 0xB00F0000u, /* dcl t0 */
            0x02000001u, 0x800F0800u, 0xB0E40000u, /* mov oC0, t0 */
            0x0000FFFFu
        };
        REQUIRE(g7s_d3d9_validate_tokens(unlinked_ps, 8u, &tmp) == G7S_OK, "t0 ps should parse");
        REQUIRE(g7s_d3d9_validate_linkage(&vs_sum, &tmp) == G7S_ERR_LINKAGE,
                "unlinked t0 VS->PS not rejected in C");
        passed++;
    }

    /* 3. Negative .g7sb tamper / bad-header / non-finite constant staging checks. */
    size_t blob_len = 0u;
    uint8_t *blob = read_whole_file(d3dprobe_g7sb_path, &blob_len);
    uint8_t pinned[32];
    REQUIRE(blob != NULL && hex_to_bytes32(d3dprobe_sha_hex, pinned), "load d3dprobe g7sb");
    struct g7s_bundle_view view;

    /* 3a. 1-bit tamper in USC code image rejected by SHA-256! */
    uint8_t *tampered = (uint8_t *)malloc(blob_len);
    REQUIRE(tampered != NULL, "malloc tampered");
    memcpy(tampered, blob, blob_len);
    tampered[blob_len - 128u] ^= 0x01u;
    REQUIRE(g7s_validate_binary_bundle(tampered, blob_len, pinned, 0u, &view) == G7S_ERR_DIGEST,
            "tampered .g7sb not rejected with pinned sha256");
    passed++;
    REQUIRE(g7s_validate_binary_bundle(tampered, blob_len, NULL,
                                       G7S_VERIFY_ALLOW_SELF_DIGEST, &view) == G7S_ERR_DIGEST,
            "tampered .g7sb not rejected by internal payload sha256");
    passed++;

    /* 3b. Wrong chip ID (G14G = 0x6020) rejected! */
    memcpy(tampered, blob, blob_len);
    wr32(tampered + 8u, 0x6020u);
    REQUIRE(g7s_validate_binary_bundle(tampered, blob_len, NULL,
                                       G7S_VERIFY_ALLOW_SELF_DIGEST, &view) == G7S_ERR_TARGET,
            "wrong chip_id not rejected");
    passed++;

    /* 3c. Wrong ISA encoding (AGX3C = 0x3343) rejected! */
    memcpy(tampered, blob, blob_len);
    wr32(tampered + 12u, 0x3343u);
    REQUIRE(g7s_validate_binary_bundle(tampered, blob_len, NULL,
                                       G7S_VERIFY_ALLOW_SELF_DIGEST, &view) == G7S_ERR_TARGET,
            "wrong isa_encoding not rejected");
    passed++;

    /* 3d. Wrong magic rejected! */
    memcpy(tampered, blob, blob_len);
    wr32(tampered + 0u, 0xDEADBEEFu);
    REQUIRE(g7s_validate_binary_bundle(tampered, blob_len, NULL,
                                       G7S_VERIFY_ALLOW_SELF_DIGEST, &view) == G7S_ERR_MAGIC,
            "wrong magic not rejected");
    passed++;

    /* 3e. Non-finite constant (NaN / Inf) and OOB index rejected! */
    uint8_t dummy_data[G7R_DATA_SIZE];
    memset(dummy_data, 0, sizeof(dummy_data));
    const uint32_t nan_vec[4] = {0x7FC00000u, 0u, 0u, 0u};
    const uint32_t inf_vec[4] = {0u, 0x7F800000u, 0u, 0u};
    const uint32_t ok_vec[4] = {0x3F800000u, 0u, 0u, 0u};
    REQUIRE(g7s_stage_ps_const_bits(dummy_data, 0u, nan_vec) == G7S_ERR_NONFINITE,
            "NaN constant not rejected");
    passed++;
    REQUIRE(g7s_stage_vs_const_bits(dummy_data, 0u, inf_vec) == G7S_ERR_NONFINITE,
            "Inf constant not rejected");
    passed++;
    REQUIRE(g7s_stage_ps_const_bits(dummy_data, G7S_MAX_CONSTS, ok_vec) == G7S_ERR_CONST_RANGE,
            "OOB constant register 32 not rejected");
    passed++;

    free(tampered);
    free(blob);
    *neg_count_out = passed;
    return 0;
}

int main(int argc, char **argv)
{
    /* Usage:
     *   e2e_host_harness <d3dprobe_vs.bin> <d3dprobe_ps.bin>
     *                    <label1> <bundle1.g7sb> <sha1> [<label2> <bundle2.g7sb> <sha2> ...]
     */
    if (argc < 6 || ((argc - 3) % 3) != 0) {
        fprintf(stderr, "usage: %s <vs.bin> <ps.bin> (<label> <g7sb> <sha256>)+\n", argv[0]);
        return 2;
    }

    const char *d3dprobe_vs_bin = argv[1];
    const char *d3dprobe_ps_bin = argv[2];
    int bundle_count = (argc - 3) / 3;

    uint32_t neg_checks = 0u;
    if (test_negative_c_checks(argv[4], argv[5], d3dprobe_vs_bin, d3dprobe_ps_bin,
                               &neg_checks) != 0)
        return 1;

    printf("{\n"
           "  \"schema\": \"glass7.agx.shader-host-e2e.v1\",\n"
           "  \"status\": \"ok\",\n"
           "  \"executed_on_device\": false,\n"
           "  \"c_negative_checks_passed\": %u,\n"
           "  \"bundles\": [\n",
           neg_checks);

    for (int i = 0; i < bundle_count; ++i) {
        const char *label = argv[3 + i * 3 + 0];
        const char *g7sb = argv[3 + i * 3 + 1];
        const char *sha = argv[3 + i * 3 + 2];
        uint32_t mesa_frames = 0u, uat_consts = 0u, draws_seen = 0u, stride = 0u;
        if (test_bundle_e2e(label, g7sb, sha, &mesa_frames, &uat_consts, &draws_seen, &stride) != 0)
            return 1;
        printf("    {\"label\": \"%s\", \"mesa_validated_frames\": %u, "
               "\"uat_const_checks_passed\": %u, \"draws_validated\": %u, \"vertex_stride\": %u, \"vertices_checked\": %u}%s\n",
               label, mesa_frames, uat_consts, draws_seen, stride, 6 * mesa_frames,
               (i + 1 < bundle_count) ? "," : "");
    }

    printf("  ]\n}\n");
    return 0;
}
