/* SPDX-License-Identifier: MIT */
/*
 * Host End-to-End Verification Harness for Glass7 v2 General-Purpose G15C 3D
 * TA/FS Render Engine (firmware/agx/render/g7_render3d_{encode,submit}.c +
 * drivers/graphics/wddm/render3d_abi.h).
 *
 * Links REAL freestanding g7_render3d_{encode,submit}.c against:
 *   - REAL upstream AppleAgxWddm/core G15C job engine (agxw_g15_job.c,
 *     agxw_kernel_uat.c, agx_uat.c, agxw_profile.c, agxw_agx3_{render,
 *     translate,compute,sksm}.c)
 *   - REAL Glass7 shared job coordinator (g7_agx_shared_job.c)
 *   - REAL Aurora Mesa HAL200/G15S validators (asahi_g15s_stream_gate.c,
 *     agx_vdm_index_list_core.c, agx_vdm_state_update_core.c,
 *     agx_vdm_hal200_bind_tail_core.c, agx_ppp_hal200_graphics_core.c,
 *     agx_ppp_viewport_payload_core.c, agx_ppp_w_clamp_cull2_core.c)
 *
 * Exercises arbitrary resolutions (256x256, 640x480, 1280x1024, 1728x1117,
 * 2048x2048), indexed + non-indexed draws, D32F + S8 depth/stencil, alpha
 * blending + alpha test, 8 simultaneous textures (BGRA8/XRGB8/L8/A8/DXT1/
 * DXT3/DXT5 + mipmaps + cubemap), zero-copy shared-VM 2D<->3D surface handoff
 * with 0 VM switches, BAR2 MMIO + RST3, LRU eviction, and 14 negative/fuzz +
 * timeout fault-latching rejection cases.
 *
 * Qualification boundary: executed_on_device is always false.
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
#include "g7_present_submit.h"
#include "g7_render3d.h"

#include "drm-uapi/asahi_drm.h"
#include "asahi_g15s_stream_gate.h"
#include "agx_ppp_hal200_graphics_core.h"
#include "agx_ppp_viewport_payload_core.h"
#include "agx_ppp_w_clamp_cull2_core.h"
#include "agx_vdm_hal200_bind_tail_core.h"
#include "agx_vdm_index_list_core.h"
#include "agx_vdm_state_update_core.h"

#define PAGE_SZ          UINT64_C(0x4000)
#define SIM_PHYS_BASE    UINT64_C(0x10100000000)
#define SIM_MAX_ALLOCS   4096u
#define SIM_MAX_FW_MAPS  4096u
#define SIM_MAX_UAT_PGS  4096u
#define GUEST_RAM_BYTES  (96u * 1024u * 1024u) /* 96 MiB simulated guest RAM */
#define GUEST_RAM_BASE   UINT64_C(0x00100000)

/* Simulated VM_present co-resident 2D pool surface (from g7_2d_submit.h) */
#define SIM_2D_POOL_VA   UINT64_C(0x4204000000)
#define SIM_2D_POOL_SIZE UINT64_C(0x00400000) /* 4 MiB simulated shared 2D surface */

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
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static float bits_to_f32(uint32_t u)
{
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static uint8_t f32_to_u8(float v)
{
    if (!(v > 0.0f)) return 0u;
    if (v >= 1.0f)   return 255u;
    return (uint8_t)(v * 255.0f + 0.5f);
}

/* ---- Vertex layout used by test draws (32 B: float4 pos + float4 color) - */

struct test_vertex {
    uint32_t pos[4];
    uint32_t color[4];
};

static struct test_vertex make_vtx(float x, float y, float z,
                                   float r, float g, float b, float a)
{
    struct test_vertex v;
    v.pos[0]   = f32_to_bits(x);
    v.pos[1]   = f32_to_bits(y);
    v.pos[2]   = f32_to_bits(z);
    v.pos[3]   = f32_to_bits(1.0f);
    v.color[0] = f32_to_bits(r);
    v.color[1] = f32_to_bits(g);
    v.color[2] = f32_to_bits(b);
    v.color[3] = f32_to_bits(a);
    return v;
}

/* ---- Minimal Command Buffer Builder ------------------------------------- */

struct cmd_builder {
    uint8_t  buf[G7_3D_RING_MAX_BYTES];
    uint32_t pos;
    uint32_t ops;
};

static void cb_begin(struct cmd_builder *cb, uint32_t seq, uint32_t flags)
{
    G7_3D_CMD_HEADER hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic   = G7_RENDER_3D_MAGIC;
    hdr.version = G7_RENDER_3D_VERSION;
    hdr.seq     = seq;
    hdr.flags   = flags;
    memset(cb, 0, sizeof(*cb));
    memcpy(cb->buf, &hdr, sizeof(hdr));
    cb->pos = (uint32_t)sizeof(hdr);
    cb->ops = 0u;
}

static void cb_append(struct cmd_builder *cb, const void *op, uint16_t opcode,
                      uint16_t sz, uint32_t flags)
{
    G7_3D_OP_HDR oh;
    oh.opcode     = opcode;
    oh.size_bytes = sz;
    oh.flags      = flags;
    memcpy(cb->buf + cb->pos, op, sz);
    memcpy(cb->buf + cb->pos, &oh, sizeof(oh));
    cb->pos += sz;
    cb->ops++;
}

static void cb_finish(struct cmd_builder *cb)
{
    G7_3D_CMD_HEADER hdr;
    memcpy(&hdr, cb->buf, sizeof(hdr));
    hdr.op_count    = cb->ops;
    hdr.total_bytes = cb->pos;
    memcpy(cb->buf, &hdr, sizeof(hdr));
}

/* ---- In-memory J516c G15C RTKit / UAT / VM_present Firmware Responder --- */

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

struct sim_decoded_draw {
    uint32_t indexed;
    uint32_t index_size_enum;
    uint32_t primitive;
    uint32_t count;
    uint32_t start_or_base;
    uint32_t pass_type;
    uint32_t depth_func;
    uint32_t depth_write;
    uint32_t stencil_word;
    uint32_t cull_mode;
    uint32_t scissor_en;
    uint32_t active_tex_mask;
    uint8_t  tex_descs[G7_3D_MAX_SAMPLERS][32];
    uint8_t  smp_descs[G7_3D_MAX_SAMPLERS][8];
};

struct sim_env {
    struct agxw_g17_boot boot;
    struct agxw_g15_boot_state bs;
    struct agxw_g17_job_ops jops;
    struct g7_agx_shared_job shared;
    struct agxw_kernel_uat_mapper present_vm;
    struct g7_present_vm_handles vm_handles;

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

    /* Simulated shared 2D pool surface inside VM_present */
    struct agxw_g17_job_memory sim_2d_pool_mem;

    /* Simulated guest RAM */
    uint8_t *guest_ram;

    struct sim_channel_req ch_ring[3][64];
    uint32_t ch_prod[3];
    uint32_t ch_cons[3];

    uint64_t ticks;
    uint32_t pending_polls;
    uint32_t retire_after_polls;

    int stall_completion;
    int halt_on_poll;

    /* Telemetry & live verification counters */
    uint32_t clean_poc_calls;
    uint32_t read_phys_calls;
    uint32_t ttbat_replace_calls;
    uint32_t mesa_passes_validated;
    uint32_t mesa_draws_validated;
    uint32_t mesa_indexed_draws;
    uint32_t mesa_nonindexed_draws;
    uint32_t mesa_validation_failures;
    uint32_t rendered_passes;

    int      has_pending_ta;
    uint32_t ta_ctx;
    uint64_t ta_vdm_base;
    uint64_t ta_next_uma;
    uint64_t ta_ppp_ctrl;
    uint64_t ta_usc_base;

    /* Last pass decoded draw snapshots for test assertions */
    struct sim_decoded_draw last_draws[G7_3D_MAX_DRAWS_PER_PASS];
    uint32_t last_draw_count;
    uint32_t last_pbe_w;
    uint32_t last_pbe_h;
    uint32_t last_pbe_stride;
    uint64_t last_pbe_va;
    uint64_t last_zls_ctrl;
    uint32_t last_zls_pixels;
    uint32_t last_bgobjvals;
    uint64_t last_depth_va;
    uint64_t last_stencil_va;
};

static struct sim_env *g_sim = NULL;

/* Stub for g7_present_submit symbols referenced by g7_render3d_submit.c */
int g7_present_get_vm_handles(struct g7_present_vm_handles *out)
{
    if (g_sim == NULL || out == NULL)
        return G7P_SUBMIT_ERR_STATE;
    *out = g_sim->vm_handles;
    return G7P_SUBMIT_OK;
}

void g7_present_mark_faulted(void)
{
    if (g_sim != NULL)
        g_sim->bs.halted = 1u;
}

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
            size <= m->size - (fw_va - m->va))
            return sim_phys_to_cpu(s, m->pa + (fw_va - m->va), size);
    }
    return NULL;
}

/* Walk real 42/42 UAT page tables rooted at TTBAT[ctx] */
static uint8_t *sim_uat_translate_cpu(struct sim_env *s, uint32_t ctx,
                                      uint64_t gpu_va, uint64_t size,
                                      int require_write)
{
    uint64_t ttb0, ttb1, root0_pa, root1_pa;
    struct agxw_kernel_uat_page root0, root1;
    struct agxw_kernel_uat_mapper vm;
    const struct ntasi_agx_uat_params geom42 = {42u, 42u};
    uint64_t first_pa = 0u, page_va, end_va, cur;

    if (s == NULL || size == 0u || gpu_va + size < gpu_va ||
        ctx >= NTASI_AGX_UAT_NUM_CONTEXTS)
        return NULL;

    ttb0 = rd64(s->ttbs_mem + (size_t)ctx * 16u + 0u);
    ttb1 = rd64(s->ttbs_mem + (size_t)ctx * 16u + 8u);
    root0_pa = ttb0 & UINT64_C(0x0000ffffffffc000);
    root1_pa = ttb1 & UINT64_C(0x0000ffffffffc000);
    if (root0_pa == 0u || root1_pa == 0u)
        return NULL;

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

    page_va = gpu_va & ~(PAGE_SZ - 1u);
    end_va = (gpu_va + size - 1u) & ~(PAGE_SZ - 1u);
    for (cur = page_va; cur <= end_va; cur += PAGE_SZ) {
        uint64_t pa = 0u, pte = 0u;
        if (agxw_kernel_uat_translate(&vm, cur, &pa, &pte) != AGXW_KERNEL_UAT_OK)
            return NULL;
        if (require_write && ((pte >> 54) & 1u) == 0u)
            return NULL;
        if (cur == page_va) {
            first_pa = pa + (gpu_va & (PAGE_SZ - 1u));
        } else if (pa != (first_pa & ~(PAGE_SZ - 1u)) + (cur - page_va)) {
            return NULL;
        }
    }
    return sim_phys_to_cpu(s, first_pa, size);
}

struct uat_reader_ctx {
    struct sim_env *sim;
    uint32_t ctx;
};

static bool uat_read(void *data, uint64_t address, void *dst, size_t size)
{
    struct uat_reader_ctx *u = (struct uat_reader_ctx *)data;
    uint8_t *out = (uint8_t *)dst;
    size_t done = 0u;
    if (u == NULL || size == 0u || address + size < address)
        return false;
    while (done < size) {
        uint64_t va = address + done;
        size_t chunk = (size_t)(PAGE_SZ - (va & (PAGE_SZ - 1u)));
        uint8_t *src;
        if (chunk > size - done)
            chunk = size - done;
        src = sim_uat_translate_cpu(u->sim, u->ctx, va, chunk, 0);
        if (src == NULL)
            return false;
        memcpy(out + done, src, chunk);
        done += chunk;
    }
    return true;
}

static int sim_cmp_func(uint32_t cmp, float a, float b)
{
    switch (cmp) {
    case G7_3D_CMP_NEVER:    return 0;
    case G7_3D_CMP_LESS:     return a < b;
    case G7_3D_CMP_EQUAL:    return a == b;
    case G7_3D_CMP_LEQUAL:   return a <= b;
    case G7_3D_CMP_GREATER:  return a > b;
    case G7_3D_CMP_NOTEQUAL: return a != b;
    case G7_3D_CMP_GEQUAL:   return a >= b;
    case G7_3D_CMP_ALWAYS:   return 1;
    default:                 return 0;
    }
}

static int sim_cmp_u8(uint32_t cmp, uint8_t a, uint8_t b)
{
    switch (cmp) {
    case G7_3D_CMP_NEVER:    return 0;
    case G7_3D_CMP_LESS:     return a < b;
    case G7_3D_CMP_EQUAL:    return a == b;
    case G7_3D_CMP_LEQUAL:   return a <= b;
    case G7_3D_CMP_GREATER:  return a > b;
    case G7_3D_CMP_NOTEQUAL: return a != b;
    case G7_3D_CMP_GEQUAL:   return a >= b;
    case G7_3D_CMP_ALWAYS:   return 1;
    default:                 return 0;
    }
}

static uint8_t sim_stencil_op(uint32_t op, uint8_t cur, uint8_t ref)
{
    switch (op) {
    case G7_3D_STENCIL_KEEP:     return cur;
    case G7_3D_STENCIL_ZERO:     return 0u;
    case G7_3D_STENCIL_REPLACE:  return ref;
    case G7_3D_STENCIL_INCRSAT:  return cur < 255u ? (uint8_t)(cur + 1u) : 255u;
    case G7_3D_STENCIL_DECRSAT:  return cur > 0u ? (uint8_t)(cur - 1u) : 0u;
    case G7_3D_STENCIL_INVERT:   return (uint8_t)(~cur);
    case G7_3D_STENCIL_INCRWRAP: return (uint8_t)(cur + 1u);
    case G7_3D_STENCIL_DECRWRAP: return (uint8_t)(cur - 1u);
    default:                     return cur;
    }
}

static uint32_t sim_pack_color(const uint8_t swz[4],
                               uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    uint8_t rgba[4] = {r, g, b, a};
    uint32_t out = 0u, c;
    for (c = 0u; c < 4u; ++c)
        out |= (uint32_t)rgba[swz[c] & 3u] << (c * 8u);
    return out;
}

static void sim_unpack_color(const uint8_t swz[4], uint32_t px, uint8_t rgba_out[4])
{
    uint32_t c;
    memset(rgba_out, 0, 4u);
    for (c = 0u; c < 4u; ++c)
        rgba_out[swz[c] & 3u] = (uint8_t)((px >> (c * 8u)) & 0xffu);
}

static int sim_edge_top_left(double dx, double dy)
{
    return (dy < 0.0) || (dy == 0.0 && dx > 0.0);
}

/* Decode, Mesa-validate, and rasterize strictly from UAT-resident GPU memory! */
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
    uint64_t stencil_base = rd64(fs_work + 0x978u);
    uint32_t stencil_stride = (uint32_t)rd64(fs_work + 0x980u);
    uint32_t depth_clear_bits = rd32(fs_work + 0xa28u);
    uint32_t stencil_clear_raw = rd32(fs_work + 0xa2cu);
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

    /* Reconstruct drm_asahi_cmd_render and validate with REAL Mesa G15S/ZLS gates! */
    struct drm_asahi_cmd_render cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.flags = (1u << 1);
    if ((bg_rsrc >> 32) != 0u || (eot_rsrc >> 32) != 0u)
        cmd.flags |= (1u << 4);
    cmd.isp_zls_pixels       = depth_dims;
    cmd.vdm_ctrl_stream_base = s->ta_vdm_base;
    cmd.isp_scissor_base     = scissor_base;
    cmd.isp_dbias_base       = dbias_base;
    cmd.isp_oclqry_base      = oq_base;
    cmd.depth.base           = depth_base;
    cmd.depth.stride         = depth_stride;
    cmd.stencil.base         = stencil_base;
    cmd.stencil.stride       = stencil_stride;
    cmd.zls_ctrl             = zls_ctrl;
    cmd.ppp_multisamplectl   = G7_3D_PPP_MULTISAMPLECTL_1X;
    cmd.ppp_ctrl             = (uint32_t)s->ta_ppp_ctrl;
    cmd.width_px             = (uint16_t)width;
    cmd.height_px            = (uint16_t)height;
    cmd.layers               = 1u;
    cmd.utile_width_px       = 32u;
    cmd.utile_height_px      = 32u;
    cmd.samples              = 1u;
    cmd.sample_size_B        = 8u;
    cmd.isp_merge_upper_x    = g7_3d_isp_merge_upper_bits(width);
    cmd.isp_merge_upper_y    = g7_3d_isp_merge_upper_bits(height);
    cmd.bg.usc               = (uint32_t)(bg_addr - s->ta_usc_base) | 4u;
    cmd.bg.rsrc_spec         = (uint32_t)bg_rsrc;
    cmd.eot.usc              = (uint32_t)(eot_addr - s->ta_usc_base) | 4u;
    cmd.eot.rsrc_spec        = (uint32_t)eot_rsrc;
    cmd.partial_bg           = cmd.bg;
    cmd.partial_eot          = cmd.eot;
    cmd.isp_bgobjdepth       = depth_clear_bits;
    cmd.isp_bgobjvals        = stencil_clear_raw;
    cmd.bg_eot_rsrc_spec_hi  = (uint32_t)(eot_rsrc >> 32);
    cmd.bg_rsrc_spec_hi      = (uint32_t)(bg_rsrc >> 32);
    cmd.bg_partial_rsrc_spec_hi = (uint32_t)(bg_rsrc >> 32);

    struct uat_reader_ctx uctx = {s, ctx};
    struct asahi_g15s_gate_memory g_mem = {
        .data = &uctx,
        .read = uat_read,
        .verbose = false,
    };
    if (!asahi_g15_render_zls_validate(&cmd, 0u) ||
        !asahi_g15s_render_packet_validate(&cmd, &cmd, sizeof(cmd), 0u) ||
        !asahi_g15s_vdm_gate(&g_mem, cmd.vdm_ctrl_stream_base)) {
        s->mesa_validation_failures++;
        return -1;
    }

    s->last_zls_ctrl   = zls_ctrl;
    s->last_zls_pixels = depth_dims;
    s->last_bgobjvals  = stencil_clear_raw;
    s->last_depth_va   = depth_base;
    s->last_stencil_va = stencil_base;

    /* Read Gen9 PBE descriptor, clear color & pass metadata from G7_3D_DATA_VA */
    uint8_t pbe[32], clear_raw[16], pass_unif[40];
    if (!uat_read(&uctx, G7_3D_DATA_VA + G7_3D_DATA_PBE_OFF, pbe, sizeof(pbe)) ||
        !uat_read(&uctx, G7_3D_DATA_VA + G7_3D_DATA_CLEAR_COLOR_OFF, clear_raw, sizeof(clear_raw)) ||
        !uat_read(&uctx, G7_3D_DATA_VA + G7_3D_DATA_PASS_UNIF_OFF, pass_unif, sizeof(pass_unif)))
        return -1;

    uint32_t clear_en = rd32(pass_unif + 12u);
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

    uint8_t *color_cpu = NULL;
    if (color_va != 0u) {
        if (pbe_w != width || pbe_h != height)
            return -1;
        color_cpu = sim_uat_translate_cpu(s, ctx, color_va, (uint64_t)stride_B * height, 1);
        if (color_cpu == NULL)
            return -1;
        s->last_pbe_w = pbe_w;
        s->last_pbe_h = pbe_h;
        s->last_pbe_stride = stride_B;
        s->last_pbe_va = color_va;
    }

    if (color_cpu != NULL && clear_en) {
        uint32_t clear_px = sim_pack_color(
            swz,
            f32_to_u8(bits_to_f32(rd32(clear_raw + 0u))),
            f32_to_u8(bits_to_f32(rd32(clear_raw + 4u))),
            f32_to_u8(bits_to_f32(rd32(clear_raw + 8u))),
            f32_to_u8(bits_to_f32(rd32(clear_raw + 12u))));
        for (uint32_t y = 0u; y < height; ++y) {
            uint32_t *row = (uint32_t *)(void *)(color_cpu + (size_t)y * stride_B);
            for (uint32_t x = 0u; x < width; ++x)
                row[x] = clear_px;
        }
    }

    /* Depth & stencil tile buffers */
    uint8_t *depth_cpu = NULL, *stencil_cpu = NULL;
    uint64_t z_bytes = 0u, s_bytes = 0u;
    if (depth_base != 0u) {
        if (!g7_render3d_zls_depth_layout(width, height, &z_bytes, NULL))
            return -1;
        depth_cpu = sim_uat_translate_cpu(s, ctx, depth_base, z_bytes, 1);
        if (depth_cpu == NULL)
            return -1;
    }
    if (stencil_base != 0u) {
        if (!g7_render3d_zls_stencil_layout(width, height, &s_bytes, NULL))
            return -1;
        stencil_cpu = sim_uat_translate_cpu(s, ctx, stencil_base, s_bytes, 1);
        if (stencil_cpu == NULL)
            return -1;
    }

    float *z_tile = (float *)malloc((size_t)width * (size_t)height * sizeof(float));
    uint8_t *s_tile = (uint8_t *)malloc((size_t)width * (size_t)height);
    if (z_tile == NULL || s_tile == NULL) {
        free(z_tile);
        free(s_tile);
        return -1;
    }

    int z_load = (zls_ctrl & G7_3D_ZLS_Z_LOAD) != 0u;
    int z_store = (zls_ctrl & G7_3D_ZLS_Z_STORE) != 0u;
    int s_load = (zls_ctrl & G7_3D_ZLS_S_LOAD) != 0u;
    int s_store = (zls_ctrl & G7_3D_ZLS_S_STORE) != 0u;
    float clear_z = bits_to_f32(depth_clear_bits);
    uint8_t clear_s = (uint8_t)(stencil_clear_raw & 0xffu);

    for (uint32_t y = 0u; y < height; ++y) {
        for (uint32_t x = 0u; x < width; ++x) {
            size_t idx = (size_t)y * width + x;
            if (z_load && depth_cpu != NULL) {
                uint64_t off = 0u;
                (void)g7_render3d_zls_tiled_z32f_offset_B(width, height, x, y, &off);
                z_tile[idx] = bits_to_f32(rd32(depth_cpu + off));
            } else {
                z_tile[idx] = clear_z;
            }
            if (s_load && stencil_cpu != NULL) {
                uint64_t off = 0u;
                (void)g7_render3d_zls_tiled_s8_offset_B(width, height, x, y, &off);
                s_tile[idx] = stencil_cpu[off];
            } else {
                s_tile[idx] = clear_s;
            }
        }
    }

    /* Walk & Mesa-validate EVERY record in the VDM control stream! */
    uint64_t cur = cmd.vdm_ctrl_stream_base;
    uint32_t draw_idx = 0u;
    s->last_draw_count = 0u;

    for (;;) {
        uint8_t wbuf[4];
        if (!uat_read(&uctx, cur, wbuf, 4u)) {
            free(z_tile); free(s_tile); return -1;
        }
        uint32_t w0 = rd32(wbuf);
        if (w0 == G7_3D_VDM_STREAM_TERMINATE)
            break;
        if (w0 == G7_3D_VDM_BARRIER_G15C) {
            cur += 4u;
            continue;
        }
        if (w0 == (3u << 8)) {
            uint8_t init_pkt[8], init_ppp[12];
            struct agx_ppp_w_clamp_cull2_fields wc2;
            if (!uat_read(&uctx, cur, init_pkt, 8u) ||
                !uat_read(&uctx, G7_3D_COMPACT_BASE + rd32(init_pkt + 4u), init_ppp, 12u) ||
                !agx_ppp_w_clamp_cull2_core_unpack(AGX_CHIP_G17P, init_ppp, 12u, &wc2)) {
                s->mesa_validation_failures++;
                free(z_tile); free(s_tile); return -1;
            }
            cur += 8u;
            continue;
        }
        if (w0 == G7_3D_VDM_STATE_UPDATE_HEADER) {
            uint8_t state_raw[28], bind_raw[68], sel_ptr_raw[4];
            struct agx_vdm_state_update_info vs_info;
            struct agx_vdm_hal200_bind_pair bind_pairs[8];
            if (!uat_read(&uctx, cur, state_raw, 28u) ||
                !agx_vdm_state_update_unpack(AGX_CHIP_G17P, state_raw, 28u, &vs_info) ||
                !uat_read(&uctx, cur + 28u, bind_raw, 68u) ||
                !agx_vdm_hal200_bind_tail_unpack(AGX_CHIP_G17P, bind_raw, 68u, bind_pairs) ||
                !uat_read(&uctx, cur + 96u, sel_ptr_raw, 4u)) {
                s->mesa_validation_failures++;
                free(z_tile); free(s_tile); return -1;
            }
            cur += 100u;

            /* Unpack ALL HAL200 PPP slots with REAL Mesa core unpackers! */
            uint8_t fs_raw[28], out_raw[28], pf_raw[28], sf_raw[20];
            uint8_t vp_raw[40], wc_raw[12], cull_raw[8], sel_raw[8], sc_raw[16];
            struct agx_ppp_hal200_graphics_fields g_fs, g_out, g_pf, g_sf, g_cull;
            struct agx_ppp_viewport_payload_fields g_vp;
            struct agx_ppp_w_clamp_cull2_fields g_wc;

            if (!uat_read(&uctx, G7_3D_COMPACT_BASE + bind_pairs[1].context_offset, fs_raw, 28u) ||
                !uat_read(&uctx, G7_3D_COMPACT_BASE + bind_pairs[2].context_offset, out_raw, 28u) ||
                !uat_read(&uctx, G7_3D_COMPACT_BASE + bind_pairs[3].context_offset, pf_raw, 28u) ||
                !uat_read(&uctx, G7_3D_COMPACT_BASE + bind_pairs[4].context_offset, sf_raw, 20u) ||
                !uat_read(&uctx, G7_3D_COMPACT_BASE + bind_pairs[5].context_offset, vp_raw, 40u) ||
                !uat_read(&uctx, G7_3D_COMPACT_BASE + bind_pairs[6].context_offset, wc_raw, 12u) ||
                !uat_read(&uctx, G7_3D_COMPACT_BASE + bind_pairs[7].context_offset, cull_raw, 8u) ||
                !uat_read(&uctx, G7_3D_COMPACT_BASE + rd32(sel_ptr_raw), sel_raw, 8u)) {
                s->mesa_validation_failures++;
                free(z_tile); free(s_tile); return -1;
            }
            if (!agx_ppp_hal200_graphics_core_unpack(AGX_CHIP_G17P, AGX_PPP_HAL200_GRAPHICS_FS, fs_raw, 28u, &g_fs) ||
                !agx_ppp_hal200_graphics_core_unpack(AGX_CHIP_G17P, AGX_PPP_HAL200_GRAPHICS_OUTPUT, out_raw, 28u, &g_out) ||
                !agx_ppp_hal200_graphics_core_unpack(AGX_CHIP_G17P, AGX_PPP_HAL200_GRAPHICS_PRIMARY_FACE, pf_raw, 28u, &g_pf) ||
                !agx_ppp_hal200_graphics_core_unpack(AGX_CHIP_G17P, AGX_PPP_HAL200_GRAPHICS_SECONDARY_FACE, sf_raw, 20u, &g_sf) ||
                !agx_ppp_viewport_payload_core_unpack(AGX_CHIP_G17P, vp_raw, 40u, &g_vp) ||
                !agx_ppp_w_clamp_cull2_core_unpack(AGX_CHIP_G17P, wc_raw, 12u, &g_wc) ||
                !agx_ppp_hal200_graphics_core_unpack(AGX_CHIP_G17P, AGX_PPP_HAL200_GRAPHICS_CULL, cull_raw, 8u, &g_cull)) {
                s->mesa_validation_failures++;
                free(z_tile); free(s_tile); return -1;
            }
            if (rd32(sel_raw) != G7_3D_DRAW_STATE_SELECTOR_W0) {
                s->mesa_validation_failures++;
                free(z_tile); free(s_tile); return -1;
            }
            uint16_t sc_idx = rd16(sel_raw + 4u);
            if (!uat_read(&uctx, scissor_base + (uint64_t)sc_idx * 16u, sc_raw, 16u)) {
                s->mesa_validation_failures++;
                free(z_tile); free(s_tile); return -1;
            }

            /* Decode draw record: either 16B direct non-indexed OR 8B restart + 28B direct indexed! */
            uint8_t next_hdr[4];
            if (!uat_read(&uctx, cur, next_hdr, 4u)) {
                free(z_tile); free(s_tile); return -1;
            }
            uint32_t is_indexed = 0u, elem_cnt = 0u, start_or_base = 0u, prim = 0u, idx_sz_enum = 0u;
            uint64_t ib_va = 0u;
            if (rd32(next_hdr) == G7_3D_VDM_RESTART_HEADER) {
                uint8_t idx_pkt[28];
                struct agx_vdm_index_list_direct_indexed_info iinfo;
                if (!uat_read(&uctx, cur + 8u, idx_pkt, 28u) ||
                    !agx_vdm_index_list_direct_indexed_unpack(AGX_CHIP_G17P, idx_pkt, 28u, &iinfo)) {
                    s->mesa_validation_failures++;
                    free(z_tile); free(s_tile); return -1;
                }
                cur += 36u;
                is_indexed = 1u;
                prim = iinfo.primitive;
                elem_cnt = iinfo.count;
                start_or_base = iinfo.start;
                ib_va = iinfo.index_buffer;
                idx_sz_enum = (uint32_t)iinfo.index_size;
                s->mesa_indexed_draws++;
            } else {
                uint8_t dir_pkt[16];
                struct agx_vdm_index_list_direct_nonindexed_info dinfo;
                if (!uat_read(&uctx, cur, dir_pkt, 16u) ||
                    !agx_vdm_index_list_direct_nonindexed_unpack(AGX_CHIP_G17P, dir_pkt, 16u, &dinfo)) {
                    s->mesa_validation_failures++;
                    free(z_tile); free(s_tile); return -1;
                }
                cur += 16u;
                prim = dinfo.primitive;
                elem_cnt = dinfo.count;
                start_or_base = dinfo.start;
                s->mesa_nonindexed_draws++;
            }
            s->mesa_draws_validated++;

            /* Read per-draw uniform header + 8-slot Texture Gen9 & Sampler HAL200 tables from UAT! */
            uint64_t draw_data_va = G7_3D_DATA_VA + G7_3D_DATA_DRAWS_BASE_OFF +
                                    (uint64_t)draw_idx * G7_3D_DRAW_DATA_STRIDE;
            G7_3D_GPU_DRAW_UNIFORMS du;
            uint8_t res_pair[64];
            uint8_t tex_tbl[8 * 32], smp_tbl[8 * 8];
            if (!uat_read(&uctx, draw_data_va + G7_3D_DRAW_UNIF_HDR_OFF, &du, sizeof(du)) ||
                !uat_read(&uctx, draw_data_va + G7_3D_DRAW_RES_PAIR_OFF, res_pair, sizeof(res_pair)) ||
                !uat_read(&uctx, du.tex_table_va, tex_tbl, sizeof(tex_tbl)) ||
                !uat_read(&uctx, du.smp_table_va, smp_tbl, sizeof(smp_tbl))) {
                free(z_tile); free(s_tile); return -1;
            }

            if (draw_idx < G7_3D_MAX_DRAWS_PER_PASS) {
                struct sim_decoded_draw *dd = &s->last_draws[draw_idx];
                memset(dd, 0, sizeof(*dd));
                dd->indexed         = is_indexed;
                dd->index_size_enum = idx_sz_enum;
                dd->primitive       = prim;
                dd->count           = elem_cnt;
                dd->start_or_base   = start_or_base;
                dd->pass_type       = (g_sf.words[0] >> 29) & 3u;
                dd->depth_func      = (g_pf.words[1] >> 24) & 7u;
                dd->depth_write     = ((g_pf.words[1] >> 21) & 1u) == 0u ? 1u : 0u;
                dd->stencil_word    = g_pf.words[2];
                dd->cull_mode       = g_cull.words[0] & 3u;
                dd->scissor_en      = (g_pf.words[0] >> 16) & 1u;
                dd->active_tex_mask = rd32(res_pair + 0x28u);
                memcpy(dd->tex_descs, tex_tbl, sizeof(tex_tbl));
                memcpy(dd->smp_descs, smp_tbl, sizeof(smp_tbl));
                s->last_draw_count  = draw_idx + 1u;
            }

            /* Rasterize triangles from UAT-resident VB/IB & PPP state */
            if (color_cpu != NULL && du.vertex_stride == sizeof(struct test_vertex) && elem_cnt >= 3u) {
                uint32_t tri_cnt = (prim == 6u) ? (elem_cnt / 3u) : (elem_cnt - 2u);
                uint32_t z_cmp = (g_pf.words[1] >> 24) & 7u;
                int z_write = ((g_pf.words[1] >> 21) & 1u) == 0u;
                uint8_t st_ref = (uint8_t)(g_pf.words[1] & 0xffu);
                uint32_t st_w = g_pf.words[2];
                int st_active = (st_w != UINT32_C(0x0e000000));
                uint8_t st_wmask = (uint8_t)(st_w & 0xffu);
                uint8_t st_rmask = (uint8_t)((st_w >> 8) & 0xffu);
                uint32_t st_pass = (st_w >> 16) & 7u;
                uint32_t st_zfail = (st_w >> 19) & 7u;
                uint32_t st_fail = (st_w >> 22) & 7u;
                uint32_t st_func = (st_w >> 25) & 7u;
                int blend_en = (du.blend_pack & 1u) != 0u;
                int alpha_test_en = ((du.blend_pack >> 16) & 1u) != 0u;
                uint32_t alpha_func = (du.blend_pack >> 17) & 7u;
                uint8_t alpha_ref = (uint8_t)((du.blend_pack >> 20) & 0xffu);
                uint32_t cull_mode = g_cull.words[0] & 3u;
                int front_ccw = ((g_cull.words[0] >> 16) & 1u) != 0u;
                int sc_en = (g_pf.words[0] & UINT32_C(0x00010000)) != 0u;
                uint32_t min_x = sc_en ? rd16(sc_raw + 2u) : 0u;
                uint32_t max_x = sc_en ? rd16(sc_raw + 0u) : width;
                uint32_t min_y = sc_en ? rd16(sc_raw + 6u) : 0u;
                uint32_t max_y = sc_en ? rd16(sc_raw + 4u) : height;
                if (max_x > width) max_x = width;
                if (max_y > height) max_y = height;

                double vp_tx = (double)bits_to_f32(g_vp.viewports[0].translate_x);
                double vp_sx = (double)bits_to_f32(g_vp.viewports[0].scale_x);
                double vp_ty = (double)bits_to_f32(g_vp.viewports[0].translate_y);
                double vp_sy = (double)bits_to_f32(g_vp.viewports[0].scale_y);

                for (uint32_t t = 0u; t < tri_cnt; ++t) {
                    uint32_t eidx[3];
                    if (prim == 6u) {
                        eidx[0] = t * 3u + 0u; eidx[1] = t * 3u + 1u; eidx[2] = t * 3u + 2u;
                    } else if (prim == 9u) {
                        if ((t & 1u) == 0u) {
                            eidx[0] = t; eidx[1] = t + 1u; eidx[2] = t + 2u;
                        } else {
                            eidx[0] = t + 1u; eidx[1] = t; eidx[2] = t + 2u;
                        }
                    } else {
                        eidx[0] = 0u; eidx[1] = t + 1u; eidx[2] = t + 2u;
                    }

                    struct test_vertex v[3];
                    for (int k = 0; k < 3; ++k) {
                        uint32_t vidx;
                        if (is_indexed) {
                            uint8_t ib_bytes[4];
                            uint32_t elem_b = (idx_sz_enum == 2u) ? 4u : 2u;
                            if (!uat_read(&uctx, ib_va + (uint64_t)eidx[k] * elem_b, ib_bytes, elem_b)) {
                                free(z_tile); free(s_tile); return -1;
                            }
                            uint32_t raw_i = (elem_b == 4u) ? rd32(ib_bytes) : (uint32_t)rd16(ib_bytes);
                            vidx = (uint32_t)((int32_t)raw_i + (int32_t)start_or_base);
                        } else {
                            vidx = start_or_base + eidx[k];
                        }
                        if (!uat_read(&uctx, du.vb_va + (uint64_t)vidx * sizeof(struct test_vertex),
                                      &v[k], sizeof(v[k]))) {
                            free(z_tile); free(s_tile); return -1;
                        }
                    }

                    double sx[3], sy[3], sz[3];
                    float cr[3], cg[3], cb[3], ca[3];
                    for (int k = 0; k < 3; ++k) {
                        double w = (double)bits_to_f32(v[k].pos[3]);
                        sx[k] = vp_tx + vp_sx * ((double)bits_to_f32(v[k].pos[0]) / w);
                        sy[k] = vp_ty + vp_sy * ((double)bits_to_f32(v[k].pos[1]) / w);
                        sz[k] = (double)bits_to_f32(v[k].pos[2]) / w;
                        cr[k] = bits_to_f32(v[k].color[0]);
                        cg[k] = bits_to_f32(v[k].color[1]);
                        cb[k] = bits_to_f32(v[k].color[2]);
                        ca[k] = bits_to_f32(v[k].color[3]);
                    }
                    double area = (sx[1] - sx[0]) * (sy[2] - sy[0]) -
                                  (sy[1] - sy[0]) * (sx[2] - sx[0]);
                    if (area == 0.0) continue;
                    int is_front = front_ccw ? (area < 0.0) : (area > 0.0);
                    if ((cull_mode == G7_3D_CULL_FRONT && is_front) ||
                        (cull_mode == G7_3D_CULL_BACK && !is_front))
                        continue;
                    int i0 = 0, i1 = 1, i2 = 2;
                    if (area < 0.0) { i1 = 2; i2 = 1; area = -area; }
                    int tl01 = sim_edge_top_left(sx[i1] - sx[i0], sy[i1] - sy[i0]);
                    int tl12 = sim_edge_top_left(sx[i2] - sx[i1], sy[i2] - sy[i1]);
                    int tl20 = sim_edge_top_left(sx[i0] - sx[i2], sy[i0] - sy[i2]);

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
                            double w0b = e1 / area, w1b = e2 / area, w2b = e0 / area;
                            float z = (float)(w0b * sz[i0] + w1b * sz[i1] + w2b * sz[i2]);
                            size_t pidx = (size_t)y * width + x;

                            if (st_active) {
                                uint8_t cur_s = s_tile[pidx];
                                if (!sim_cmp_u8(st_func, (uint8_t)(st_ref & st_rmask),
                                                (uint8_t)(cur_s & st_rmask))) {
                                    uint8_t ns = sim_stencil_op(st_fail, cur_s, st_ref);
                                    s_tile[pidx] = (uint8_t)((cur_s & ~st_wmask) | (ns & st_wmask));
                                    continue;
                                }
                            }
                            if (!sim_cmp_func(z_cmp, z, z_tile[pidx])) {
                                if (st_active) {
                                    uint8_t cur_s = s_tile[pidx];
                                    uint8_t ns = sim_stencil_op(st_zfail, cur_s, st_ref);
                                    s_tile[pidx] = (uint8_t)((cur_s & ~st_wmask) | (ns & st_wmask));
                                }
                                continue;
                            }

                            uint8_t sr = f32_to_u8((float)(w0b * cr[i0] + w1b * cr[i1] + w2b * cr[i2]));
                            uint8_t sg = f32_to_u8((float)(w0b * cg[i0] + w1b * cg[i1] + w2b * cg[i2]));
                            uint8_t sb = f32_to_u8((float)(w0b * cb[i0] + w1b * cb[i1] + w2b * cb[i2]));
                            uint8_t sa = f32_to_u8((float)(w0b * ca[i0] + w1b * ca[i1] + w2b * ca[i2]));

                            if (alpha_test_en && !sim_cmp_u8(alpha_func, sa, alpha_ref))
                                continue;

                            if (z_write)
                                z_tile[pidx] = z;
                            if (st_active) {
                                uint8_t cur_s = s_tile[pidx];
                                uint8_t ns = sim_stencil_op(st_pass, cur_s, st_ref);
                                s_tile[pidx] = (uint8_t)((cur_s & ~st_wmask) | (ns & st_wmask));
                            }

                            if (blend_en) {
                                uint8_t dst[4];
                                sim_unpack_color(swz, row[x], dst);
                                uint32_t inv_a = 255u - (uint32_t)sa;
                                sr = (uint8_t)(((uint32_t)sr * sa + (uint32_t)dst[0] * inv_a + 127u) / 255u);
                                sg = (uint8_t)(((uint32_t)sg * sa + (uint32_t)dst[1] * inv_a + 127u) / 255u);
                                sb = (uint8_t)(((uint32_t)sb * sa + (uint32_t)dst[2] * inv_a + 127u) / 255u);
                                sa = (uint8_t)(((uint32_t)sa * sa + (uint32_t)dst[3] * inv_a + 127u) / 255u);
                            }
                            row[x] = sim_pack_color(swz, sr, sg, sb, sa);
                        }
                    }
                }
            }
            draw_idx++;
            continue;
        }
        s->mesa_validation_failures++;
        free(z_tile); free(s_tile);
        return -1;
    }

    if (z_store && depth_cpu != NULL) {
        for (uint32_t y = 0u; y < height; ++y) {
            for (uint32_t x = 0u; x < width; ++x) {
                uint64_t off = 0u;
                (void)g7_render3d_zls_tiled_z32f_offset_B(width, height, x, y, &off);
                wr32(depth_cpu + off, f32_to_bits(z_tile[(size_t)y * width + x]));
            }
        }
    }
    if (s_store && stencil_cpu != NULL) {
        for (uint32_t y = 0u; y < height; ++y) {
            for (uint32_t x = 0u; x < width; ++x) {
                uint64_t off = 0u;
                (void)g7_render3d_zls_tiled_s8_offset_B(width, height, x, y, &off);
                stencil_cpu[off] = s_tile[(size_t)y * width + x];
            }
        }
    }

    free(z_tile);
    free(s_tile);
    s->mesa_passes_validated++;
    s->rendered_passes++;
    return 0;
}

static void sim_process_channel(struct sim_env *s, uint32_t ch)
{
    while (s->ch_cons[ch] < s->ch_prod[ch]) {
        struct sim_channel_req *req = &s->ch_ring[ch][s->ch_cons[ch] % 64u];
        uint8_t *qi = sim_fw_to_cpu(s, req->qinfo_va, 0x100u);
        if (qi == NULL) { s->bs.halted = 1u; return; }
        uint8_t *qs = sim_fw_to_cpu(s, rd64(qi + 0x00u), 0x60u);
        uint8_t *ring = sim_fw_to_cpu(s, rd64(qi + 0x08u), 128u * 8u);
        uint8_t *sc = sim_fw_to_cpu(s, rd64(qi + 0x78u), 0x10u);
        if (qs == NULL || ring == NULL || sc == NULL) { s->bs.halted = 1u; return; }
        uint32_t rd = rd32(qs + 0x30u);
        uint32_t wr = rd32(qs + 0x40u);
        while (rd != wr) {
            uint64_t entry_va = rd64(ring + (size_t)rd * 8u);
            uint8_t *ent = sim_fw_to_cpu(s, entry_va, 0x40u);
            if (ent == NULL) { s->bs.halted = 1u; return; }
            uint32_t wtype = rd32(ent + 0x00u);
            if (ch == AGXW_G15_CHANNEL_TA && (((rd32(sc + 0x00u) >> 16) & 0xffu) != 4u) && wtype != 0u) {
                wr32(sc + 0x00u, UINT32_C(0x00040101));
            } else if (ch == AGXW_G15_CHANNEL_TA && wtype == 0u) {
                uint8_t *w = sim_fw_to_cpu(s, entry_va, 0x940u);
                if (w == NULL) { s->bs.halted = 1u; return; }
                uint8_t *scene = sim_fw_to_cpu(s, rd64(w + 0x28u), 0x520u);
                uint16_t reg_cnt = rd16(w + 0x748u);
                s->ta_ctx = rd32(w + 0x0cu);
                s->ta_vdm_base = 0u;
                s->ta_ppp_ctrl = G7_3D_CR_PPP_CTRL_DEFAULT;
                s->ta_usc_base = G7_3D_USC_HELPER_VA;
                for (uint16_t r = 0u; r < reg_cnt && r < 90u; ++r) {
                    uint32_t sel = rd32(w + 0x40u + (size_t)r * 12u);
                    uint64_t val = rd64(w + 0x40u + (size_t)r * 12u + 4u);
                    if (sel == 0x1c880u) s->ta_vdm_base = G7_3D_COMPACT_BASE + val;
                    else if (sel == 0x10121u) s->ta_ppp_ctrl = val;
                    else if (sel == 0x10061u) s->ta_usc_base = val;
                }
                s->ta_next_uma = (scene != NULL) ? rd64(scene + 0x500u) : 0u;
                s->has_pending_ta = 1;
                {
                    uint32_t target = rd32(w + 0x888u);
                    uint8_t *ts_s = sim_fw_to_cpu(s, rd64(w + 0x8c8u), 8u);
                    uint8_t *ts_e = sim_fw_to_cpu(s, rd64(w + 0x8d0u), 8u);
                    uint8_t *ust = sim_fw_to_cpu(s, rd64(w + 0x878u), 4u);
                    uint8_t *fst = sim_fw_to_cpu(s, rd64(w + 0x880u), 4u);
                    if (ts_s) wr64(ts_s, s->ticks + 100u);
                    if (ts_e) wr64(ts_e, s->ticks + 400u);
                    if (fst) wr32(fst, target);
                    if (ust) wr32(ust, target);
                }
            } else if (ch == AGXW_G15_CHANNEL_FS && wtype == 1u) {
                uint8_t *w = sim_fw_to_cpu(s, entry_va, 0xca0u);
                if (w == NULL) { s->bs.halted = 1u; return; }
                if (sim_validate_and_rasterize(s, w) != 0) {
                    s->bs.halted = 1u;
                    return;
                }
                {
                    uint32_t target = rd32(w + 0xbd0u);
                    uint8_t *ts_s = sim_fw_to_cpu(s, rd64(w + 0xc10u), 8u);
                    uint8_t *ts_e = sim_fw_to_cpu(s, rd64(w + 0xc18u), 8u);
                    uint8_t *ust = sim_fw_to_cpu(s, rd64(w + 0xbc0u), 4u);
                    uint8_t *fst = sim_fw_to_cpu(s, rd64(w + 0xbc8u), 4u);
                    uint8_t *uma = sim_fw_to_cpu(s, rd64(w + 0xc46u), 0xa0u);
                    if (ts_s) wr64(ts_s, s->ticks + 500u);
                    if (ts_e) wr64(ts_e, s->ticks + 1200u);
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

/* ---- Platform Callbacks & G15C Boot Stubs ------------------------------- */

static uint32_t sim_read32(void *c, uint32_t w, uint32_t o) { (void)c;(void)w;(void)o; return 0u; }
static void sim_write32(void *c, uint32_t w, uint32_t o, uint32_t v) { (void)c;(void)w;(void)o;(void)v; }
static uint64_t sim_read64(void *c, uint32_t w, uint32_t o) { (void)c;(void)w;(void)o; return 0u; }
static void sim_write64(void *c, uint32_t w, uint32_t o, uint64_t v) { (void)c;(void)w;(void)o;(void)v; }
static void sim_sleep_us(void *ctx, uint32_t us) { if (ctx) ((struct sim_env *)ctx)->ticks += (uint64_t)us * 24u; }
static uint64_t sim_counter(void *ctx) { if (!ctx) return 0u; ((struct sim_env *)ctx)->ticks += 12u; return ((struct sim_env *)ctx)->ticks; }
static void sim_barrier(void *ctx) { (void)ctx; }
static void sim_tlbi_all(void *ctx) { (void)ctx; }
static void sim_tlbi_asid(void *ctx, uint32_t a) { (void)ctx;(void)a; }
static int sim_alloc_dma(void *c, uint32_t r, uint8_t e, uint64_t n, uint64_t *p) { (void)c;(void)r;(void)e;(void)n;(void)p; return -1; }
static void sim_clean_poc(void *ctx, const void *p, size_t n) { (void)p;(void)n; if (ctx) ((struct sim_env *)ctx)->clean_poc_calls++; }

static int32_t sim_uat_alloc(void *ctx, uint32_t level, struct agxw_kernel_uat_page *out)
{
    struct sim_env *s = (struct sim_env *)ctx;
    (void)level;
    if (!s || !out || s->uat_count >= SIM_MAX_UAT_PGS) return -1;
    uint8_t *pg = (uint8_t *)calloc(1u, PAGE_SZ);
    if (!pg) return -1;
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

static void sim_uat_free(void *ctx, const struct agxw_kernel_uat_page *p) { (void)ctx;(void)p; }

static int32_t sim_uat_read64(void *ctx, const struct agxw_kernel_uat_page *p, uint32_t off, uint64_t *out)
{
    (void)ctx;
    if (!p || !p->cpu_cookie || !out || (off & 7u) || off > PAGE_SZ - 8u) return -1;
    *out = rd64((const uint8_t *)(uintptr_t)p->cpu_cookie + off);
    return 0;
}

static int32_t sim_uat_write64(void *ctx, const struct agxw_kernel_uat_page *p, uint32_t off, uint64_t v)
{
    (void)ctx;
    if (!p || !p->cpu_cookie || (off & 7u) || off > PAGE_SZ - 8u) return -1;
    wr64((uint8_t *)(uintptr_t)p->cpu_cookie + off, v);
    return 0;
}

static int32_t sim_uat_resolve(void *ctx, uint64_t pa, struct agxw_kernel_uat_page *out)
{
    struct sim_env *s = (struct sim_env *)ctx;
    if (!s || !out) return -1;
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

static int sim_job_alloc(void *ctx, uint32_t purpose, uint64_t bytes, struct agxw_g17_job_memory *out)
{
    struct sim_env *s = (struct sim_env *)ctx;
    if (!s || !out || bytes == 0u || (bytes & (PAGE_SZ - 1u))) return -1;
    if (s->alloc_count >= SIM_MAX_ALLOCS) return -1;
    uint8_t *buf = (uint8_t *)calloc(1u, (size_t)bytes);
    if (!buf) return -1;
    uint64_t pa = s->next_pa;
    s->next_pa += bytes;
    s->allocs[s->alloc_count++] = (struct sim_alloc){pa, bytes, buf, purpose};
    out->cpu = buf;
    out->physical = pa;
    out->bytes = bytes;
    return 0;
}

static int sim_read_phys(void *ctx, uint64_t pa, void *out, uint32_t n)
{
    struct sim_env *s = (struct sim_env *)ctx;
    if (!s || !out || n == 0u || n > 48u || (pa & (PAGE_SZ - 1u)) + n > PAGE_SZ)
        return -1;
    uint8_t *src = sim_phys_to_cpu(s, pa, n);
    if (!src) return -1;
    s->read_phys_calls++;
    memcpy(out, src, n);
    return 0;
}

static int sim_guest_copy(void *ctx, uint64_t gpa, void *host_buf, uint32_t bytes, uint32_t to_gpu)
{
    struct sim_env *s = (struct sim_env *)ctx;
    if (!s || !host_buf || bytes == 0u) return -1;
    if (gpa < GUEST_RAM_BASE || gpa > GUEST_RAM_BASE + GUEST_RAM_BYTES ||
        bytes > (GUEST_RAM_BASE + GUEST_RAM_BYTES) - gpa)
        return -1;
    uint8_t *gptr = s->guest_ram + (size_t)(gpa - GUEST_RAM_BASE);
    if (to_gpu)
        memcpy(host_buf, gptr, bytes);
    else
        memcpy(gptr, host_buf, bytes);
    return 0;
}

int agxw_g15_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0, uint64_t ttb1)
{
    if (!b || ctx >= NTASI_AGX_UAT_NUM_CONTEXTS) return -1;
    uint8_t *ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    if (!ttbs) return -1;
    wr64(ttbs + (size_t)ctx * 16u + 0u, ttb0);
    wr64(ttbs + (size_t)ctx * 16u + 8u, ttb1);
    return 0;
}

int agxw_g15_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0, uint64_t ttb1)
{
    if (g_sim) g_sim->ttbat_replace_calls++;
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

int agxw_g15_boot_map_fw(struct agxw_g17_boot *b, uint64_t va, uint64_t pa, uint32_t pages, uint32_t prot)
{
    (void)b; (void)prot;
    if (!g_sim || g_sim->fw_map_count >= SIM_MAX_FW_MAPS) return -1;
    g_sim->fw_maps[g_sim->fw_map_count++] = (struct sim_fw_map){va, pa, (uint64_t)pages * PAGE_SZ};
    return 0;
}

int agxw_g15_boot_map_lower(struct agxw_g17_boot *b, uint64_t va, uint64_t pa, uint32_t pages)
{
    return agxw_g15_boot_map_fw(b, va, pa, pages, 0u);
}

int agxw_g15_boot_enqueue_channel(struct agxw_g17_boot *b, uint32_t ch,
                                  uint64_t qi, uint32_t kind, uint16_t head, uint8_t ev)
{
    (void)b;
    if (!g_sim || ch >= 3u) return -1;
    g_sim->ch_ring[ch][g_sim->ch_prod[ch] % 64u] = (struct sim_channel_req){qi, kind, head, ev};
    g_sim->ch_prod[ch]++;
    g_sim->pending_polls = 0u;
    return 0;
}

int agxw_g15_boot_ring_doorbell(struct agxw_g17_boot *b, uint32_t ch) { (void)b;(void)ch; return 0; }
int agxw_g15_boot_submit_channel(struct agxw_g17_boot *b, uint32_t ch,
                                 uint64_t qi, uint32_t kind, uint16_t head, uint8_t ev)
{ return agxw_g15_boot_enqueue_channel(b, ch, qi, kind, head, ev); }
int agxw_g15_boot_channel_idle(struct agxw_g17_boot *b, uint32_t ch)
{ (void)b; return (g_sim && ch < 3u && g_sim->ch_cons[ch] == g_sim->ch_prod[ch]) ? 1 : 0; }
uint32_t agxw_g15_boot_channel_producer(const struct agxw_g17_boot *b, uint32_t ch)
{ (void)b; return (g_sim && ch < 3u) ? g_sim->ch_prod[ch] : 0u; }
int agxw_g15_boot_channel_passed(const struct agxw_g17_boot *b, uint32_t ch, uint32_t st, uint32_t rec)
{ (void)b;(void)st; return (g_sim && ch < 3u && g_sim->ch_cons[ch] >= rec) ? 1 : 0; }

int agxw_g15_boot_poll(struct agxw_g17_boot *b)
{
    (void)b;
    if (!g_sim) return -1;
    if (g_sim->halt_on_poll) {
        g_sim->bs.halted = 1u;
        return AGXW_G17_BOOT_ERR_REPORT;
    }
    if (g_sim->stall_completion)
        return 0;
    if (g_sim->ch_cons[AGXW_G15_CHANNEL_TA] < g_sim->ch_prod[AGXW_G15_CHANNEL_TA] ||
        g_sim->ch_cons[AGXW_G15_CHANNEL_FS] < g_sim->ch_prod[AGXW_G15_CHANNEL_FS]) {
        g_sim->pending_polls++;
        if (g_sim->pending_polls >= g_sim->retire_after_polls) {
            sim_process_channel(g_sim, AGXW_G15_CHANNEL_TA);
            if (!g_sim->bs.halted)
                sim_process_channel(g_sim, AGXW_G15_CHANNEL_FS);
        }
    }
    return g_sim->bs.halted ? AGXW_G17_BOOT_ERR_REPORT : 0;
}

int agxw_g15_boot_poll_events(struct agxw_g17_boot *b) { return agxw_g15_boot_poll(b); }
int agxw_g15_boot_halted(struct agxw_g17_boot *b) { (void)b; return g_sim ? (int)g_sim->bs.halted : 1; }
uint32_t agxw_g15_boot_phase(const struct agxw_g17_boot *b) { (void)b; return 0u; }
void agxw_g15_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail)
{ (void)status; (void)detail; if (b != NULL) b->faulted = 1u; }
void agxw_g15_boot_clear_fault_capture(struct agxw_g17_boot *b) { (void)b; }
void agxw_g15_boot_capture_fault_snapshot(struct agxw_g17_boot *b) { (void)b; }
int agxw_g15_boot_drain_recovery_rings(struct agxw_g17_boot *b) { (void)b; return 0; }
int agxw_g15_boot_recover(struct agxw_g17_boot *b, int hi, void (*cb)(void *), void *ctx)
{ (void)b; (void)hi; (void)cb; (void)ctx; return AGXW_G17_JOB_ERR_BUSY; }
struct agxw_g15_recover_diag *agxw_g15_boot_recover_diag(struct agxw_g17_boot *b)
{ return b ? &((struct agxw_g15_boot_state *)b->g15)->recover_diag : NULL; }
struct agxw_g15_fault_log *agxw_g15_boot_fault_log(struct agxw_g17_boot *b)
{ return b ? &((struct agxw_g15_boot_state *)b->g15)->fault_log : NULL; }

/* ---- Construct Synthetic Attested AGX3B Shader Program Bundle ----------- */

static void build_test_shader_program(struct g7_render3d_shader_program *prog,
                                      uint8_t vs_code[1024], uint8_t fs_code[1024],
                                      uint8_t bg_code[1024], uint8_t eot_code[1024],
                                      uint8_t vs_ioto[64], uint8_t fs_ioto[64],
                                      uint8_t bg_ioto[64], uint8_t eot_ioto[64],
                                      uint8_t vit[16], uint8_t id_tag)
{
    uint8_t *codes[4] = {vs_code, fs_code, bg_code, eot_code};
    uint8_t *iotos[4] = {vs_ioto, fs_ioto, bg_ioto, eot_ioto};

    memset(prog, 0, sizeof(*prog));
    for (int k = 0; k < 4; ++k) {
        memset(codes[k], 0, 1024u);
        wr32(codes[k] + 0x000u, G7_3D_AGX3_CONTAINER_LEAD_SIZE); /* +0x380 lead */
        wr32(codes[k] + 0x340u, 0x0c0u);                         /* block_size = 192 (0x80 + 64) */
        wr32(codes[k] + 0x3c0u, G7_3D_AGX3_STOP_WORD);           /* terminal 0x0000000e stop */
        memset(iotos[k], 0, 64u);
        wr32(iotos[k] + 0u, UINT32_C(0x0000000e));               /* compact test IOTO terminator */
    }
    memset(vit, 0, 16u);
    vit[0] = 4u; vit[1] = 4u; /* CF binding header: 4 32-bit slots, 4 cf regs */

    memset(prog->vs_sha256, (int)(0xA0u + id_tag), 32u);
    memset(prog->ps_sha256, (int)(0xB0u + id_tag), 32u);

    prog->meta.magic                  = G7_3D_SHADER_BUNDLE_MAGIC;
    prog->meta.version                = G7_3D_SHADER_BUNDLE_VERSION;
    prog->meta.uvs_size               = 8u;
    prog->meta.uvs_user_size          = 4u;
    prog->meta.vs_osel                = 0u;
    prog->meta.counts_32              = 4u;
    prog->meta.counts_16              = 0u;
    prog->meta.fs_cf_bindings         = 1u;
    prog->meta.fs_reads_z             = 0u;
    prog->meta.fs_fragment_control    = 0u;
    prog->meta.fs_early_tests         = 1u;
    prog->meta.fs_depth_layout        = 3u;
    prog->meta.fs_disable_tri_merging = 0u;
    prog->meta.tile_sample_size_B     = 8u;
    prog->meta.tile_width_px          = 32u;
    prog->meta.tile_height_px         = 32u;
    prog->meta.samples                = 1u;
    prog->meta.vit_bytes              = 16u;
    prog->meta.rodata_bytes           = 0u;
    prog->meta.vs_ioto_bytes          = 64u;
    prog->meta.fs_ioto_bytes          = 64u;
    prog->meta.bg_ioto_bytes          = 64u;
    prog->meta.eot_ioto_bytes         = 64u;
    prog->meta.bg_rsrc_spec           = UINT64_C(0x0000000000000201);
    prog->meta.eot_rsrc_spec          = 0u;
    prog->meta.vdm_state_words[0]     = G7_3D_VDM_STATE_UPDATE_HEADER;
    prog->meta.vdm_state_words[1]     = UINT32_C(0x80000100);
    prog->meta.vdm_state_words[2]     = 0u;
    prog->meta.vdm_state_words[3]     = 0u;
    prog->meta.vdm_state_words[4]     = UINT32_C(0x00040404);
    prog->meta.vdm_state_words[5]     = UINT32_C(0x00000030);
    prog->meta.vdm_state_words[6]     = 0u;

    prog->vs_code       = vs_code;  prog->vs_code_bytes  = 1024u;
    prog->fs_code       = fs_code;  prog->fs_code_bytes  = 1024u;
    prog->bg_code       = bg_code;  prog->bg_code_bytes  = 1024u;
    prog->eot_code      = eot_code; prog->eot_code_bytes = 1024u;
    prog->vs_ioto       = vs_ioto;
    prog->fs_ioto       = fs_ioto;
    prog->bg_ioto       = bg_ioto;
    prog->eot_ioto      = eot_ioto;
    prog->vit           = vit;
    prog->rodata        = NULL;
}

/* ---- Initialize Simulated VM_present + Shared G15C Job Environment ------ */

static void sim_destroy(struct sim_env *s)
{
    if (!s) return;
    for (uint32_t i = 0u; i < s->alloc_count; ++i)
        free(s->allocs[i].cpu);
    for (uint32_t i = 0u; i < s->uat_count; ++i)
        free(s->uat_pages[i]);
    free(s->guest_ram);
    free(s);
    g_sim = NULL;
}

static struct sim_env *sim_create_vm_present(void)
{
    struct sim_env *s = (struct sim_env *)calloc(1u, sizeof(*s));
    if (!s) return NULL;
    g_sim = s;

    s->next_pa = SIM_PHYS_BASE;
    s->retire_after_polls = 2u;
    s->guest_ram = (uint8_t *)calloc(1u, GUEST_RAM_BYTES);
    if (!s->guest_ram) { sim_destroy(s); return NULL; }

    s->boot.running = 1u;
    s->boot.config.is_g15c = 1u;
    s->boot.config.chip_id = UINT32_C(0x6031);
    s->boot.config.counter_hz = UINT64_C(24000000);
    s->boot.ticks_per_us = 24u;
    s->boot.g15 = &s->bs;
    s->bs.chip = &g_sim_t6031_chip;
    s->bs.fw_next = UINT64_C(0xfffffc2000000000);
    s->bs.lower_next = UINT64_C(0x70f1000000);
    s->bs.init[AGXW_G15_ID_ACTIVITY_TILER].va    = UINT64_C(0xfffffc1000010000);
    s->bs.init[AGXW_G15_ID_ACTIVITY_FRAGMENT].va = UINT64_C(0xfffffc1000020000);
    s->bs.init[AGXW_G15_ID_ACTIVITY_COMPUTE].va  = UINT64_C(0xfffffc1000030000);

    s->boot.ops.context   = s;
    s->boot.ops.read32    = sim_read32;
    s->boot.ops.write32   = sim_write32;
    s->boot.ops.read64    = sim_read64;
    s->boot.ops.write64   = sim_write64;
    s->boot.ops.sleep_us  = sim_sleep_us;
    s->boot.ops.stall_us  = sim_sleep_us;
    s->boot.ops.counter   = sim_counter;
    s->boot.ops.barrier   = sim_barrier;
    s->boot.ops.tlbi_all  = sim_tlbi_all;
    s->boot.ops.tlbi_asid = sim_tlbi_asid;
    s->boot.ops.alloc_dma = sim_alloc_dma;
    s->boot.ops.clean_poc = sim_clean_poc;

    s->boot.config.regions[AGXW_G17_REGION_TTBS].cpu = s->ttbs_mem;
    s->boot.config.regions[AGXW_G17_REGION_TTBS].size = sizeof(s->ttbs_mem);
    s->boot.config.regions[AGXW_G17_REGION_TTBS].physical = UINT64_C(0x10010000000);
    s->boot.config.regions[AGXW_G17_REGION_HANDOFF].cpu = s->handoff_mem;
    s->boot.config.regions[AGXW_G17_REGION_HANDOFF].size = sizeof(s->handoff_mem);
    s->boot.config.regions[AGXW_G17_REGION_HANDOFF].physical = UINT64_C(0x10020000000);
    s->boot.config.regions[AGXW_G17_REGION_PAGETABLES].cpu = s->pagetables_mem;
    s->boot.config.regions[AGXW_G17_REGION_PAGETABLES].size = sizeof(s->pagetables_mem);
    s->boot.config.regions[AGXW_G17_REGION_PAGETABLES].physical = UINT64_C(0x10030000000);
    s->boot.config.regions[AGXW_G17_REGION_SHARED_L2].cpu = s->shared_l2_mem;
    s->boot.config.regions[AGXW_G17_REGION_SHARED_L2].size = sizeof(s->shared_l2_mem);
    s->boot.config.regions[AGXW_G17_REGION_SHARED_L2].physical = UINT64_C(0x10040000000);

    s->boot.config.uat_ops.context       = s;
    s->boot.config.uat_ops.allocate_page = sim_uat_alloc;
    s->boot.config.uat_ops.free_page     = sim_uat_free;
    s->boot.config.uat_ops.read64        = sim_uat_read64;
    s->boot.config.uat_ops.write64       = sim_uat_write64;
    s->boot.config.uat_ops.sync_tlbi     = sim_tlbi_all;
    s->boot.config.uat_ops.resolve_page  = sim_uat_resolve;

    s->jops.context       = s;
    s->jops.allocate      = sim_job_alloc;
    s->jops.read_physical = sim_read_phys;
    s->jops.flags         = AGXW_G17_JOB_ZEROED;

    /* Create VM_present 42/42 UAT roots (context 5), map USC helper + CDM + 2D shared pool */
    struct agxw_kernel_uat_page r0, r1;
    struct ntasi_agx_uat_prot prot_rw, prot_ux;
    const struct ntasi_agx_uat_params geom42 = {42u, 42u};
    if (sim_uat_alloc(s, 1u, &r0) != 0 || sim_uat_alloc(s, 1u, &r1) != 0) {
        sim_destroy(s); return NULL;
    }
    agxw_kernel_uat_init(&s->present_vm, &s->boot.config.uat_ops);
    if (agxw_kernel_uat_configure_geometry(&s->present_vm, &r0, &r1,
                                           UINT64_C(0x4000),
                                           (UINT64_C(1) << 42) - UINT64_C(0x8000),
                                           &geom42) != AGXW_KERNEL_UAT_OK) {
        sim_destroy(s); return NULL;
    }
    (void)ntasi_agx_uat_user_protection(true, true, &prot_rw);
    (void)ntasi_agx_uat_user_protection(true, false, &prot_ux);

    /* Map shared USC helper page (0x100_0000_0000), present CDM (0x40_0010_0000), and 2D shared pool (0x42_0400_0000) */
    struct agxw_g17_job_memory helper_mem, cdm_mem;
    if (sim_job_alloc(s, AGXW_G17_JOB_MEM_BUNDLE, PAGE_SZ, &helper_mem) != 0 ||
        sim_job_alloc(s, AGXW_G17_JOB_MEM_BUNDLE, PAGE_SZ, &cdm_mem) != 0 ||
        sim_job_alloc(s, AGXW_G17_JOB_MEM_BUNDLE, SIM_2D_POOL_SIZE, &s->sim_2d_pool_mem) != 0) {
        sim_destroy(s); return NULL;
    }
    wr32(cdm_mem.cpu, UINT32_C(0x40000000)); /* CDM terminate */

    uint64_t p_arr[256];
    struct ntasi_agx_uat_path_snapshot j_arr[256];
    p_arr[0] = helper_mem.physical;
    if (agxw_kernel_uat_map_pages(&s->present_vm, G7_3D_USC_HELPER_VA, p_arr, 1u, &prot_ux, j_arr, 1u) != 0) {
        sim_destroy(s); return NULL;
    }
    p_arr[0] = cdm_mem.physical;
    if (agxw_kernel_uat_map_pages(&s->present_vm, UINT64_C(0x4000100000), p_arr, 1u, &prot_ux, j_arr, 1u) != 0) {
        sim_destroy(s); return NULL;
    }
    for (uint32_t i = 0u; i < 256u; ++i)
        p_arr[i] = s->sim_2d_pool_mem.physical + (uint64_t)i * PAGE_SZ;
    if (agxw_kernel_uat_map_pages(&s->present_vm, SIM_2D_POOL_VA, p_arr, 256u, &prot_rw, j_arr, 256u) != 0) {
        sim_destroy(s); return NULL;
    }

    uint64_t ttb0 = ntasi_agx_uat_ttbr_encode(r0.physical_address, 5u);
    uint64_t ttb1 = ntasi_agx_uat_ttbr_encode(r1.physical_address, 5u);
    (void)agxw_g15_boot_publish_context(&s->boot, 5u, ttb0, ttb1);

    /* Open VM_present via REAL agxw_g15_job_open_compute (proves graphics_ready=1 & compute_owner=1)! */
    g7_agx_shared_job_init(&s->shared);
    struct agxw_g17_job_vm jvm;
    memset(&jvm, 0, sizeof(jvm));
    jvm.context = 5u;
    jvm.ttb0 = ttb0;
    jvm.ttb1 = ttb1;
    jvm.mapper = &s->present_vm;

    uint8_t first_cp[AGXW_G17_UAPI_COMPUTE_SIZE];
    memset(first_cp, 0, sizeof(first_cp));
    wr64(first_cp + 0x08u, UINT64_C(0x4000100000));
    wr64(first_cp + 0x10u, UINT64_C(0x4000100004));

    int open_rc = agxw_g15_job_open_compute(&s->shared.job, &s->boot, &s->jops, NULL,
                                            &jvm, first_cp, sizeof(first_cp));
    if (open_rc != 0) {
        fprintf(stderr, "agxw_g15_job_open_compute failed: rc=%d\n", open_rc);
        sim_destroy(s); return NULL;
    }

    struct g7_agx_shared_span pspans[3] = {
        {helper_mem.physical, (uintptr_t)helper_mem.cpu, PAGE_SZ, G7_AGX_SHARED_ROLE_PRESENT, 0u},
        {cdm_mem.physical, (uintptr_t)cdm_mem.cpu, PAGE_SZ, G7_AGX_SHARED_ROLE_PRESENT, 0u},
        {s->sim_2d_pool_mem.physical, (uintptr_t)s->sim_2d_pool_mem.cpu, SIM_2D_POOL_SIZE, G7_AGX_SHARED_ROLE_PRESENT, 0u},
    };
    int reg_rc = g7_agx_shared_job_register_open(&s->shared, &s->boot, G7_AGX_SHARED_ROLE_PRESENT,
                                                 5u, &s->present_vm, ttb0, ttb1, pspans, 3u);
    if (reg_rc != G7_AGX_SHARED_OK) {
        fprintf(stderr, "g7_agx_shared_job_register_open failed: rc=%d\n", reg_rc);
        sim_destroy(s); return NULL;
    }

    s->vm_handles.boot    = &s->boot;
    s->vm_handles.job     = &s->shared.job;
    s->vm_handles.shared  = &s->shared;
    s->vm_handles.user_vm = &s->present_vm;
    s->vm_handles.context = 5u;
    s->vm_handles.ttb0    = ttb0;
    s->vm_handles.ttb1    = ttb1;
    return s;
}

static G7_3D_CMD_SET_STATE make_default_state(uint32_t w, uint32_t h)
{
    G7_3D_CMD_SET_STATE st;
    memset(&st, 0, sizeof(st));
    st.vp_x_bits        = G7_3D_F32_ZERO;
    st.vp_y_bits        = G7_3D_F32_ZERO;
    st.vp_w_bits        = f32_to_bits((float)w);
    st.vp_h_bits        = f32_to_bits((float)h);
    st.vp_minz_bits     = G7_3D_F32_ZERO;
    st.vp_maxz_bits     = G7_3D_F32_ONE;
    st.color_write_mask = 0x0Fu;
    st.cull_mode        = G7_3D_CULL_NONE;
    st.depth_func       = G7_3D_CMP_LESS;
    st.stencil_func     = G7_3D_CMP_ALWAYS;
    st.stencil_read_mask  = 0xFFu;
    st.stencil_write_mask = 0xFFu;
    return st;
}

int main(int argc, char **argv)
{
    const char *env_out = getenv("G7_RENDER3D_E2E_OUT");
    const char *json_out = (env_out && env_out[0]) ? env_out : "render3d_v2_e2e.json";
    if (argc >= 3 && strcmp(argv[1], "--out") == 0)
        json_out = argv[2];
    else if (argc >= 2 && argv[1][0] != '\0' && argv[1][0] != '-')
        json_out = argv[1];

    struct sim_env *sim = sim_create_vm_present();
    REQUIRE(sim != NULL, "sim_create_vm_present failed");

    struct g7_render3d_guest_ops gops = {sim, sim_guest_copy};
    g7_render3d_test_reset();

    /* ---- Test 1: Pure-integer math, tile geometry & descriptor unit checks - */
    {
        static const uint32_t dims[5][2] = {
            {256u, 256u}, {640u, 480u}, {1280u, 1024u}, {1728u, 1117u}, {2048u, 2048u}
        };
        for (int i = 0; i < 5; ++i) {
            struct g7_render3d_tile_geometry geo;
            REQUIRE(g7_render3d_compute_tile_geometry(dims[i][0], dims[i][1], 32u, 32u, 1u, 8u, &geo),
                    "tile geometry failed");
            REQUIRE(geo.tiles_x == (dims[i][0] + 31u) / 32u &&
                    geo.tiles_y == (dims[i][1] + 31u) / 32u, "tile counts wrong");
            REQUIRE(geo.tpc_bytes <= G7_3D_G15C_MAX_TPC_BYTES &&
                    geo.tilemap_bytes <= G7_3D_G15C_MAX_TILEMAP_BYTES, "TPC/tilemap exceeded");
            float expected_mx = 1.732051f / (float)dims[i][0];
            float got_mx = bits_to_f32(geo.merge_upper_x_bits);
            REQUIRE(fabsf(expected_mx - got_mx) < 1e-6f, "merge_upper_x drift");
        }
        /* Pure-integer IEEE-754 half/add/sub checks */
        REQUIRE(g7_3d_f32_half(f32_to_bits(1728.0f)) == f32_to_bits(864.0f), "f32_half");
        REQUIRE(g7_3d_f32_add(f32_to_bits(10.5f), f32_to_bits(864.0f)) == f32_to_bits(874.5f), "f32_add");
        REQUIRE(g7_3d_f32_sub(f32_to_bits(1.0f), f32_to_bits(0.25f)) == f32_to_bits(0.75f), "f32_sub");
    }

    /* ---- Test 2: Attach Render3D v2 directly onto VM_present & register shader - */
    REQUIRE(g7_render3d_open_from_present(&sim->jops, &gops, NULL) == G7_3D_OK,
            "g7_render3d_open_from_present failed");
    REQUIRE(g7_render3d_mmio_read(G7_3D_REG_ID) == G7_3D_ID, "MMIO ID mismatch");
    REQUIRE(g7_render3d_mmio_read(G7_3D_REG_VERSION) == G7_3D_VERSION, "MMIO VERSION mismatch");
    REQUIRE(g7_render3d_mmio_read(G7_3D_REG_CAPS) == G7_3D_CAPS_ALL_V2, "MMIO CAPS mismatch");
    REQUIRE(g7_render3d_mmio_read(G7_3D_REG_STATUS) == G7_3D_STATUS_IDLE, "MMIO STATUS not IDLE");

    struct g7_render3d_status st0;
    g7_render3d_get_status(&st0);
    REQUIRE(st0.initialized == 1u && st0.verified_pages == 4320u, "verified UAT page count");
    REQUIRE(sim->present_vm.mapping_count <= AGXW_KERNEL_UAT_MAX_MAPPINGS, "UAT mapping budget");

    uint8_t vs_code[1024], fs_code[1024], bg_code[1024], eot_code[1024];
    uint8_t vs_ioto[64], fs_ioto[64], bg_ioto[64], eot_ioto[64], vit[16];
    struct g7_render3d_shader_program sh_prog;
    build_test_shader_program(&sh_prog, vs_code, fs_code, bg_code, eot_code,
                              vs_ioto, fs_ioto, bg_ioto, eot_ioto, vit, 1u);
    REQUIRE(g7_render3d_register_shader(&sh_prog) == G7_3D_OK, "register_shader failed");

    /* Reusable scratch command builder (heap allocated) */
    struct cmd_builder *cb = (struct cmd_builder *)calloc(1u, sizeof(*cb));
    REQUIRE(cb != NULL, "calloc cmd_builder");

    uint32_t seq = 1u;
    const uint64_t vb_gpa   = GUEST_RAM_BASE + 0x00100000u;
    const uint64_t ib_gpa   = GUEST_RAM_BASE + 0x00200000u;
    const uint64_t cbuf_gpa = GUEST_RAM_BASE + 0x00300000u;
    const uint64_t tex_gpa  = GUEST_RAM_BASE + 0x00400000u;
    const uint64_t rt_gpa   = GUEST_RAM_BASE + 0x01000000u;

    /* ---- Test 3: Arbitrary Resolutions (256x256, 640x480, 1280x1024, 1728x1117) - */
    static const uint32_t res_list[4][2] = {
        {256u, 256u}, {640u, 480u}, {1280u, 1024u}, {1728u, 1117u}
    };
    uint32_t res_verified = 0u;
    for (int r = 0; r < 4; ++r) {
        uint32_t w = res_list[r][0], h = res_list[r][1];
        uint32_t pitch = w * 4u;
        struct test_vertex verts[3] = {
            make_vtx(-0.5f, -0.5f, 0.5f, 0.0f, 1.0f, 0.0f, 1.0f),
            make_vtx( 0.5f, -0.5f, 0.5f, 0.0f, 1.0f, 0.0f, 1.0f),
            make_vtx( 0.0f,  0.5f, 0.5f, 0.0f, 1.0f, 0.0f, 1.0f),
        };
        memcpy(sim->guest_ram + (vb_gpa - GUEST_RAM_BASE), verts, sizeof(verts));
        memset(sim->guest_ram + (rt_gpa - GUEST_RAM_BASE), 0, (size_t)pitch * h);

        cb_begin(cb, seq++, 0u);
        {
            G7_3D_CMD_BIND_RT op;
            memset(&op, 0, sizeof(op));
            op.color.surf_id = 100u + (uint32_t)r;
            op.color.w = w; op.color.h = h; op.color.pitch = pitch;
            op.color.fmt = G7_3D_RT_FMT_BGRA8;
            op.color.flags = G7_3D_RT_FLAG_STORE;
            cb_append(cb, &op, G7_3D_OP_BIND_RT, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_CLEAR op;
            memset(&op, 0, sizeof(op));
            op.color_argb = 0xFF102030u;
            cb_append(cb, &op, G7_3D_OP_CLEAR, sizeof(op), G7_3D_CLEAR_COLOR);
        }
        {
            G7_3D_CMD_UPLOAD_BUF op;
            memset(&op, 0, sizeof(op));
            op.buf_id = 1u; op.kind = G7_3D_BUF_KIND_VB;
            op.gpa = vb_gpa; op.size_bytes = sizeof(verts); op.stride = sizeof(struct test_vertex);
            cb_append(cb, &op, G7_3D_OP_UPLOAD_BUF, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_SET_SHADER op;
            memset(&op, 0, sizeof(op));
            memcpy(op.vs_sha256, sh_prog.vs_sha256, 32u);
            memcpy(op.ps_sha256, sh_prog.ps_sha256, 32u);
            op.flags = G7_3D_SHADER_FLAG_PINNED;
            cb_append(cb, &op, G7_3D_OP_SET_SHADER, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_SET_STATE op = make_default_state(w, h);
            cb_append(cb, &op, G7_3D_OP_SET_STATE, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_DRAW op;
            memset(&op, 0, sizeof(op));
            op.prim_type = G7_3D_PRIM_TRILIST;
            op.vb_id = 1u; op.vertex_stride = sizeof(struct test_vertex);
            op.vertex_decl_mask = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE;
            op.prim_count = 1u; op.num_vertices = 3u;
            cb_append(cb, &op, G7_3D_OP_DRAW, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_SYNC_READ op;
            memset(&op, 0, sizeof(op));
            op.surf_id = 100u + (uint32_t)r;
            op.dst_gpa = rt_gpa; op.w = w; op.h = h; op.pitch = pitch;
            op.fmt = G7_3D_RT_FMT_BGRA8;
            cb_append(cb, &op, G7_3D_OP_SYNC_READ, sizeof(op), 0u);
        }
        cb_finish(cb);

        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_OK, "resolution batch failed");
        REQUIRE(sim->last_pbe_w == w && sim->last_pbe_h == h, "PBE dims mismatch");
        const uint8_t *rb = sim->guest_ram + (rt_gpa - GUEST_RAM_BASE);
        uint32_t corner = rd32(rb);
        uint32_t center = rd32(rb + (size_t)(h / 2u) * pitch + (size_t)(w / 2u) * 4u);
        REQUIRE(corner == 0xFF102030u, "clear corner color mismatch");
        REQUIRE(center == 0xFF00FF00u, "triangle center color mismatch");
        res_verified++;
    }
    REQUIRE(res_verified == 4u, "all 4 arbitrary resolutions verified");

    /* ---- Test 4: Indexed Draws (U16 w/ base_vertex + U32 TRISTRIP) ---------- */
    {
        uint32_t w = 256u, h = 256u, pitch = w * 4u;
        /* Put 2 dummy verts at 0..1, then quad verts at 2..5 (base_vertex = 2) */
        struct test_vertex verts[6] = {
            make_vtx(0, 0, 0, 0, 0, 0, 1),
            make_vtx(0, 0, 0, 0, 0, 0, 1),
            make_vtx(-0.5f, -0.5f, 0.5f, 0.0f, 0.0f, 1.0f, 1.0f), /* 0 */
            make_vtx( 0.5f, -0.5f, 0.5f, 0.0f, 0.0f, 1.0f, 1.0f), /* 1 */
            make_vtx(-0.5f,  0.5f, 0.5f, 0.0f, 0.0f, 1.0f, 1.0f), /* 2 */
            make_vtx( 0.5f,  0.5f, 0.5f, 0.0f, 0.0f, 1.0f, 1.0f), /* 3 */
        };
        /* Prefix 3 dummy indices before start_index = 3; then 4 U32 strip indices */
        uint32_t ib32[7] = {0u, 0u, 0u, 0u, 1u, 2u, 3u};
        uint16_t ib16[6] = {0u, 1u, 2u, 2u, 1u, 3u};
        memcpy(sim->guest_ram + (vb_gpa - GUEST_RAM_BASE), verts, sizeof(verts));
        memcpy(sim->guest_ram + (ib_gpa - GUEST_RAM_BASE), ib32, sizeof(ib32));
        memcpy(sim->guest_ram + (ib_gpa + 0x1000u - GUEST_RAM_BASE), ib16, sizeof(ib16));

        cb_begin(cb, seq++, 0u);
        {
            G7_3D_CMD_BIND_RT op; memset(&op, 0, sizeof(op));
            op.color.surf_id = 200u; op.color.w = w; op.color.h = h; op.color.pitch = pitch;
            op.color.fmt = G7_3D_RT_FMT_BGRA8; op.color.flags = G7_3D_RT_FLAG_STORE;
            cb_append(cb, &op, G7_3D_OP_BIND_RT, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_CLEAR op; memset(&op, 0, sizeof(op));
            op.color_argb = 0xFF000000u;
            cb_append(cb, &op, G7_3D_OP_CLEAR, sizeof(op), G7_3D_CLEAR_COLOR);
        }
        {
            G7_3D_CMD_UPLOAD_BUF op; memset(&op, 0, sizeof(op));
            op.buf_id = 10u; op.kind = G7_3D_BUF_KIND_VB;
            op.gpa = vb_gpa; op.size_bytes = sizeof(verts); op.stride = sizeof(struct test_vertex);
            cb_append(cb, &op, G7_3D_OP_UPLOAD_BUF, sizeof(op), 0u);
            op.buf_id = 11u; op.kind = G7_3D_BUF_KIND_IB;
            op.gpa = ib_gpa; op.size_bytes = sizeof(ib32); op.stride = 4u;
            cb_append(cb, &op, G7_3D_OP_UPLOAD_BUF, sizeof(op), 0u);
            op.buf_id = 12u; op.kind = G7_3D_BUF_KIND_IB;
            op.gpa = ib_gpa + 0x1000u; op.size_bytes = sizeof(ib16); op.stride = 2u;
            cb_append(cb, &op, G7_3D_OP_UPLOAD_BUF, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_SET_SHADER op; memset(&op, 0, sizeof(op));
            memcpy(op.vs_sha256, sh_prog.vs_sha256, 32u);
            memcpy(op.ps_sha256, sh_prog.ps_sha256, 32u);
            op.flags = G7_3D_SHADER_FLAG_PINNED;
            cb_append(cb, &op, G7_3D_OP_SET_SHADER, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_SET_STATE op = make_default_state(w, h);
            cb_append(cb, &op, G7_3D_OP_SET_STATE, sizeof(op), 0u);
        }
        {
            /* Draw 0: U32 indexed TRISTRIP with base_vertex=2, start_index=3 */
            G7_3D_CMD_DRAW op; memset(&op, 0, sizeof(op));
            op.prim_type = G7_3D_PRIM_TRISTRIP; op.indexed = 1u; op.ib_fmt_u32 = 1u;
            op.vb_id = 10u; op.ib_id = 11u; op.vertex_stride = sizeof(struct test_vertex);
            op.vertex_decl_mask = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE;
            op.base_vertex = 2; op.start_index = 3u; op.prim_count = 2u; op.num_vertices = 6u;
            cb_append(cb, &op, G7_3D_OP_DRAW, sizeof(op), 0u);
            /* Draw 1: U16 indexed TRILIST with base_vertex=2 */
            op.prim_type = G7_3D_PRIM_TRILIST; op.ib_fmt_u32 = 0u; op.ib_id = 12u;
            op.start_index = 0u; op.prim_count = 2u;
            cb_append(cb, &op, G7_3D_OP_DRAW, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_SYNC_READ op; memset(&op, 0, sizeof(op));
            op.surf_id = 200u; op.dst_gpa = rt_gpa; op.w = w; op.h = h; op.pitch = pitch;
            op.fmt = G7_3D_RT_FMT_BGRA8;
            cb_append(cb, &op, G7_3D_OP_SYNC_READ, sizeof(op), 0u);
        }
        cb_finish(cb);

        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_OK, "indexed batch failed");
        REQUIRE(sim->last_draw_count == 2u, "expected 2 indexed draws");
        REQUIRE(sim->last_draws[0].indexed == 1u && sim->last_draws[0].index_size_enum == 2u &&
                sim->last_draws[0].primitive == 9u && sim->last_draws[0].start_or_base == 2u,
                "U32 TRISTRIP VDM decode mismatch");
        REQUIRE(sim->last_draws[1].indexed == 1u && sim->last_draws[1].index_size_enum == 1u &&
                sim->last_draws[1].primitive == 6u,
                "U16 TRILIST VDM decode mismatch");
        uint32_t center = rd32(sim->guest_ram + (rt_gpa - GUEST_RAM_BASE) + 128u * pitch + 128u * 4u);
        REQUIRE(center == 0xFF0000FFu, "indexed blue quad center pixel mismatch");
    }

    /* ---- Test 5: Depth Test + Depth Write + Stencil (D32F_S8) --------------- */
    {
        uint32_t w = 256u, h = 256u, pitch = w * 4u;
        /* Draw 0: near green (z=0.25), Draw 1: far red (z=0.75) -> near green MUST win! */
        struct test_vertex verts[6] = {
            make_vtx(-0.75f, -0.75f, 0.25f, 0.0f, 1.0f, 0.0f, 1.0f),
            make_vtx( 0.75f, -0.75f, 0.25f, 0.0f, 1.0f, 0.0f, 1.0f),
            make_vtx( 0.0f,   0.75f, 0.25f, 0.0f, 1.0f, 0.0f, 1.0f),
            make_vtx(-0.9f,  -0.9f,  0.75f, 1.0f, 0.0f, 0.0f, 1.0f),
            make_vtx( 0.9f,  -0.9f,  0.75f, 1.0f, 0.0f, 0.0f, 1.0f),
            make_vtx( 0.0f,   0.9f,  0.75f, 1.0f, 0.0f, 0.0f, 1.0f),
        };
        memcpy(sim->guest_ram + (vb_gpa - GUEST_RAM_BASE), verts, sizeof(verts));

        cb_begin(cb, seq++, 0u);
        {
            G7_3D_CMD_BIND_RT op; memset(&op, 0, sizeof(op));
            op.color.surf_id = 300u; op.color.w = w; op.color.h = h; op.color.pitch = pitch;
            op.color.fmt = G7_3D_RT_FMT_BGRA8; op.color.flags = G7_3D_RT_FLAG_STORE;
            op.depth.surf_id = 301u; op.depth.w = w; op.depth.h = h;
            op.depth.fmt = G7_3D_RT_FMT_D32F_S8; op.depth.flags = G7_3D_RT_FLAG_STORE;
            cb_append(cb, &op, G7_3D_OP_BIND_RT, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_CLEAR op; memset(&op, 0, sizeof(op));
            op.color_argb = 0xFF000000u;
            op.depth_f32_bits = G7_3D_F32_ONE;
            op.stencil_u8 = 0x12u;
            cb_append(cb, &op, G7_3D_OP_CLEAR, sizeof(op),
                      G7_3D_CLEAR_COLOR | G7_3D_CLEAR_DEPTH | G7_3D_CLEAR_STENCIL);
        }
        {
            G7_3D_CMD_UPLOAD_BUF op; memset(&op, 0, sizeof(op));
            op.buf_id = 20u; op.kind = G7_3D_BUF_KIND_VB;
            op.gpa = vb_gpa; op.size_bytes = sizeof(verts); op.stride = sizeof(struct test_vertex);
            cb_append(cb, &op, G7_3D_OP_UPLOAD_BUF, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_SET_SHADER op; memset(&op, 0, sizeof(op));
            memcpy(op.vs_sha256, sh_prog.vs_sha256, 32u);
            memcpy(op.ps_sha256, sh_prog.ps_sha256, 32u);
            op.flags = G7_3D_SHADER_FLAG_PINNED;
            cb_append(cb, &op, G7_3D_OP_SET_SHADER, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_SET_STATE op = make_default_state(w, h);
            op.depth_enable = 1u; op.depth_write = 1u; op.depth_func = G7_3D_CMP_LESS;
            op.stencil_enable = 1u; op.stencil_func = G7_3D_CMP_ALWAYS;
            op.stencil_pass_op = G7_3D_STENCIL_REPLACE; op.stencil_ref = 0x5Au;
            cb_append(cb, &op, G7_3D_OP_SET_STATE, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_DRAW op; memset(&op, 0, sizeof(op));
            op.prim_type = G7_3D_PRIM_TRILIST; op.vb_id = 20u;
            op.vertex_stride = sizeof(struct test_vertex);
            op.vertex_decl_mask = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE;
            op.start_index = 0u; op.prim_count = 1u; op.num_vertices = 6u;
            cb_append(cb, &op, G7_3D_OP_DRAW, sizeof(op), 0u);
            op.start_index = 3u;
            cb_append(cb, &op, G7_3D_OP_DRAW, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_SYNC_READ op; memset(&op, 0, sizeof(op));
            op.surf_id = 300u; op.dst_gpa = rt_gpa; op.w = w; op.h = h; op.pitch = pitch;
            op.fmt = G7_3D_RT_FMT_BGRA8;
            cb_append(cb, &op, G7_3D_OP_SYNC_READ, sizeof(op), 0u);
        }
        cb_finish(cb);

        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_OK, "depth+stencil batch failed");
        REQUIRE(sim->last_zls_pixels == ((255u) | (255u << 15)), "G15C 15-bit ZLS pixels mismatch");
        REQUIRE((sim->last_zls_ctrl & (G7_3D_ZLS_Z_STORE | G7_3D_ZLS_S_STORE)) ==
                (G7_3D_ZLS_Z_STORE | G7_3D_ZLS_S_STORE), "ZLS Z+S store flags missing");
        REQUIRE((sim->last_zls_ctrl & 1u) == 0u, "forbidden ZLS bit 0 set");
        REQUIRE(sim->last_bgobjvals == (G7_3D_ISP_BGOBJVALS_BASE | 0x12u), "stencil clear value mismatch");
        REQUIRE(sim->last_draws[0].depth_func == G7_3D_CMP_LESS && sim->last_draws[0].depth_write == 1u,
                "PPP depth state mismatch");

        /* Center pixel must be near green (0xFF00FF00), depth=0.25, stencil=0x5A;
         * corner pixel must be clear black, depth=1.0, stencil=0x12! */
        uint32_t center = rd32(sim->guest_ram + (rt_gpa - GUEST_RAM_BASE) + 128u * pitch + 128u * 4u);
        REQUIRE(center == 0xFF00FF00u, "depth occlusion failed (far red overwrote near green)");
        {
            uint64_t z_off = 0u, s_off = 0u;
            uint8_t *z_cpu = sim_uat_translate_cpu(sim, 5u, sim->last_depth_va, 256u * 256u * 4u, 0);
            uint8_t *s_cpu = sim_uat_translate_cpu(sim, 5u, sim->last_stencil_va, 256u * 256u, 0);
            REQUIRE(z_cpu != NULL && s_cpu != NULL, "ZLS UAT translate failed");
            (void)g7_render3d_zls_tiled_z32f_offset_B(w, h, 128u, 128u, &z_off);
            (void)g7_render3d_zls_tiled_s8_offset_B(w, h, 128u, 128u, &s_off);
            REQUIRE(fabsf(bits_to_f32(rd32(z_cpu + z_off)) - 0.25f) < 1e-4f, "Z32F center depth != 0.25");
            REQUIRE(s_cpu[s_off] == 0x5Au, "S8 center stencil != 0x5A");
            (void)g7_render3d_zls_tiled_s8_offset_B(w, h, 2u, 2u, &s_off);
            REQUIRE(s_cpu[s_off] == 0x12u, "S8 corner stencil != clear 0x12");
        }
    }

    /* ---- Test 6: Alpha Blending + Alpha Test Pass Types (1, 2, 3) ----------- */
    {
        uint32_t w = 256u, h = 256u, pitch = w * 4u;
        /* Fullscreen green alpha=0.5 over clear opaque red -> blended ~(127, 128, 0) */
        struct test_vertex verts[3] = {
            make_vtx(-1.0f, -1.0f, 0.5f, 0.0f, 1.0f, 0.0f, 0.5f),
            make_vtx( 3.0f, -1.0f, 0.5f, 0.0f, 1.0f, 0.0f, 0.5f),
            make_vtx(-1.0f,  3.0f, 0.5f, 0.0f, 1.0f, 0.0f, 0.5f),
        };
        memcpy(sim->guest_ram + (vb_gpa - GUEST_RAM_BASE), verts, sizeof(verts));

        cb_begin(cb, seq++, 0u);
        {
            G7_3D_CMD_BIND_RT op; memset(&op, 0, sizeof(op));
            op.color.surf_id = 400u; op.color.w = w; op.color.h = h; op.color.pitch = pitch;
            op.color.fmt = G7_3D_RT_FMT_BGRA8; op.color.flags = G7_3D_RT_FLAG_STORE;
            cb_append(cb, &op, G7_3D_OP_BIND_RT, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_CLEAR op; memset(&op, 0, sizeof(op));
            op.color_argb = 0xFFFF0000u; /* opaque red */
            cb_append(cb, &op, G7_3D_OP_CLEAR, sizeof(op), G7_3D_CLEAR_COLOR);
        }
        {
            G7_3D_CMD_UPLOAD_BUF op; memset(&op, 0, sizeof(op));
            op.buf_id = 30u; op.kind = G7_3D_BUF_KIND_VB;
            op.gpa = vb_gpa; op.size_bytes = sizeof(verts); op.stride = sizeof(struct test_vertex);
            cb_append(cb, &op, G7_3D_OP_UPLOAD_BUF, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_SET_SHADER op; memset(&op, 0, sizeof(op));
            memcpy(op.vs_sha256, sh_prog.vs_sha256, 32u);
            memcpy(op.ps_sha256, sh_prog.ps_sha256, 32u);
            op.flags = G7_3D_SHADER_FLAG_PINNED;
            cb_append(cb, &op, G7_3D_OP_SET_SHADER, sizeof(op), 0u);
        }
        {
            /* Draw 0: Translucent (blend=1, alpha_test=0) -> Pass Type 1 */
            G7_3D_CMD_SET_STATE st = make_default_state(w, h);
            st.blend_enable = 1u;
            st.blend_src = G7_3D_BLEND_SRCALPHA;
            st.blend_dst = G7_3D_BLEND_INVSRCALPHA;
            st.blend_op  = G7_3D_BLENDOP_ADD;
            cb_append(cb, &st, G7_3D_OP_SET_STATE, sizeof(st), 0u);
            G7_3D_CMD_DRAW dr; memset(&dr, 0, sizeof(dr));
            dr.prim_type = G7_3D_PRIM_TRILIST; dr.vb_id = 30u;
            dr.vertex_stride = sizeof(struct test_vertex);
            dr.vertex_decl_mask = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE;
            dr.prim_count = 1u; dr.num_vertices = 3u;
            cb_append(cb, &dr, G7_3D_OP_DRAW, sizeof(dr), 0u);

            /* Draw 1: Punch-through (blend=0, alpha_test=1, ref=200 -> rejects a=128) -> Pass Type 2 */
            st.blend_enable = 0u; st.alpha_test_enable = 1u;
            st.alpha_test_func = G7_3D_CMP_GEQUAL; st.alpha_test_ref = 200u;
            cb_append(cb, &st, G7_3D_OP_SET_STATE, sizeof(st), 0u);
            cb_append(cb, &dr, G7_3D_OP_DRAW, sizeof(dr), 0u);

            /* Draw 2: Translucent punch-through (blend=1, alpha_test=1, ref=200 -> rejects) -> Pass Type 3 */
            st.blend_enable = 1u;
            cb_append(cb, &st, G7_3D_OP_SET_STATE, sizeof(st), 0u);
            cb_append(cb, &dr, G7_3D_OP_DRAW, sizeof(dr), 0u);
        }
        {
            G7_3D_CMD_SYNC_READ op; memset(&op, 0, sizeof(op));
            op.surf_id = 400u; op.dst_gpa = rt_gpa; op.w = w; op.h = h; op.pitch = pitch;
            op.fmt = G7_3D_RT_FMT_BGRA8;
            cb_append(cb, &op, G7_3D_OP_SYNC_READ, sizeof(op), 0u);
        }
        cb_finish(cb);

        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_OK, "alpha blend batch failed");
        REQUIRE(sim->last_draw_count == 3u, "expected 3 blend/alphatest draws");
        REQUIRE(sim->last_draws[0].pass_type == G7_3D_PASS_TRANSLUCENT, "PassType 1 mismatch");
        REQUIRE(sim->last_draws[1].pass_type == G7_3D_PASS_PUNCH_THROUGH, "PassType 2 mismatch");
        REQUIRE(sim->last_draws[2].pass_type == G7_3D_PASS_TRANSLUCENT_PUNCH_THRU, "PassType 3 mismatch");
        uint32_t px = rd32(sim->guest_ram + (rt_gpa - GUEST_RAM_BASE) + 64u * pitch + 64u * 4u);
        uint8_t r8 = (uint8_t)((px >> 16) & 0xffu);
        uint8_t g8 = (uint8_t)((px >> 8) & 0xffu);
        uint8_t b8 = (uint8_t)(px & 0xffu);
        REQUIRE(r8 >= 126u && r8 <= 129u && g8 >= 126u && g8 <= 129u && b8 == 0u,
                "alpha blend pixel mismatch");
    }

    /* ---- Test 7: All 8 Bound Textures (BGRA8/XRGB8/L8/A8/DXT1/3/5 + Mips + Cubemap) - */
    {
        uint32_t w = 256u, h = 256u, pitch = w * 4u;
        uint32_t vs_c[8] = {f32_to_bits(1.0f), f32_to_bits(2.0f), 0u, 0u, 0u, 0u, 0u, f32_to_bits(1.0f)};
        memcpy(sim->guest_ram + (cbuf_gpa - GUEST_RAM_BASE), vs_c, sizeof(vs_c));
        memset(sim->guest_ram + (tex_gpa - GUEST_RAM_BASE), 0x5Au, 2u * 1024u * 1024u);

        struct {
            uint32_t id, kind, fmt, tw, th, df, mips, flags;
            uint8_t addr, filt, mipf, aniso, srgb;
        } tspecs[8] = {
            {501u, G7_3D_TEX_KIND_2D,   G7_3D_TEX_FMT_BGRA8,  64u,  64u, 1u, 1u, G7_3D_TEX_FLAG_LINEAR, G7_3D_ADDR_CLAMP,  G7_3D_FILTER_LINEAR, G7_3D_MIP_NONE,   1u,  0u},
            {502u, G7_3D_TEX_KIND_2D,   G7_3D_TEX_FMT_XRGB8,  64u,  64u, 1u, 1u, 0u,                    G7_3D_ADDR_WRAP,   G7_3D_FILTER_POINT,  G7_3D_MIP_NONE,   1u,  1u},
            {503u, G7_3D_TEX_KIND_2D,   G7_3D_TEX_FMT_L8,     32u,  32u, 1u, 1u, 0u,                    G7_3D_ADDR_MIRROR, G7_3D_FILTER_LINEAR, G7_3D_MIP_NONE,   2u,  0u},
            {504u, G7_3D_TEX_KIND_2D,   G7_3D_TEX_FMT_A8,     32u,  32u, 1u, 1u, 0u,                    G7_3D_ADDR_BORDER, G7_3D_FILTER_POINT,  G7_3D_MIP_NONE,   1u,  0u},
            {505u, G7_3D_TEX_KIND_2D,   G7_3D_TEX_FMT_DXT1,   64u,  64u, 1u, 4u, 0u,                    G7_3D_ADDR_WRAP,   G7_3D_FILTER_LINEAR, G7_3D_MIP_LINEAR, 4u,  0u},
            {506u, G7_3D_TEX_KIND_2D,   G7_3D_TEX_FMT_DXT3,   64u,  64u, 1u, 3u, 0u,                    G7_3D_ADDR_WRAP,   G7_3D_FILTER_LINEAR, G7_3D_MIP_POINT,  8u,  0u},
            {507u, G7_3D_TEX_KIND_2D,   G7_3D_TEX_FMT_DXT5,  128u, 128u, 1u, 5u, G7_3D_TEX_FLAG_SRGB,   G7_3D_ADDR_CLAMP,  G7_3D_FILTER_LINEAR, G7_3D_MIP_LINEAR, 16u, 1u},
            {508u, G7_3D_TEX_KIND_CUBE, G7_3D_TEX_FMT_BGRA8, 128u, 128u, 6u, 8u, 0u,                    G7_3D_ADDR_CLAMP,  G7_3D_FILTER_LINEAR, G7_3D_MIP_LINEAR, 4u,  0u},
        };

        cb_begin(cb, seq++, 0u);
        for (int t = 0; t < 8; ++t) {
            uint64_t bytes = 0u;
            REQUIRE(g7_3d_tex_mip_bytes(tspecs[t].kind, tspecs[t].fmt, tspecs[t].tw, tspecs[t].th,
                                        tspecs[t].df, tspecs[t].mips, &bytes), "tex_mip_bytes");
            G7_3D_CMD_UPLOAD_TEX op; memset(&op, 0, sizeof(op));
            op.tex_id = tspecs[t].id; op.kind = tspecs[t].kind; op.fmt = tspecs[t].fmt;
            op.w = tspecs[t].tw; op.h = tspecs[t].th; op.depth_or_faces = tspecs[t].df;
            op.mip_levels = tspecs[t].mips; op.flags = tspecs[t].flags;
            op.gpa = tex_gpa; op.total_bytes = (uint32_t)bytes;
            cb_append(cb, &op, G7_3D_OP_UPLOAD_TEX, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_BIND_RT op; memset(&op, 0, sizeof(op));
            op.color.surf_id = 500u; op.color.w = w; op.color.h = h; op.color.pitch = pitch;
            op.color.fmt = G7_3D_RT_FMT_BGRA8; op.color.flags = G7_3D_RT_FLAG_STORE;
            cb_append(cb, &op, G7_3D_OP_BIND_RT, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_SET_SHADER op; memset(&op, 0, sizeof(op));
            memcpy(op.vs_sha256, sh_prog.vs_sha256, 32u);
            memcpy(op.ps_sha256, sh_prog.ps_sha256, 32u);
            op.vs_const_gpa = cbuf_gpa; op.vs_const_vec4_count = 2u;
            op.ps_const_gpa = cbuf_gpa; op.ps_const_vec4_count = 1u;
            op.flags = G7_3D_SHADER_FLAG_PINNED | G7_3D_SHADER_FLAG_SM3;
            cb_append(cb, &op, G7_3D_OP_SET_SHADER, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_SET_STATE st = make_default_state(w, h);
            for (int t = 0; t < 8; ++t) {
                st.samplers[t].tex_id     = tspecs[t].id;
                st.samplers[t].addr_u     = tspecs[t].addr;
                st.samplers[t].addr_v     = tspecs[t].addr;
                st.samplers[t].addr_w     = tspecs[t].addr;
                st.samplers[t].min_filter = tspecs[t].filt;
                st.samplers[t].mag_filter = tspecs[t].filt;
                st.samplers[t].mip_filter = tspecs[t].mipf;
                st.samplers[t].max_aniso  = tspecs[t].aniso;
                st.samplers[t].srgb       = tspecs[t].srgb;
            }
            cb_append(cb, &st, G7_3D_OP_SET_STATE, sizeof(st), 0u);
        }
        {
            G7_3D_CMD_DRAW op; memset(&op, 0, sizeof(op));
            op.prim_type = G7_3D_PRIM_TRILIST; op.vb_id = 30u;
            op.vertex_stride = sizeof(struct test_vertex);
            op.vertex_decl_mask = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE | G7_3D_VDECL_TEX0 | G7_3D_VDECL_TEX7;
            op.prim_count = 1u; op.num_vertices = 3u;
            cb_append(cb, &op, G7_3D_OP_DRAW, sizeof(op), 0u);
        }
        cb_finish(cb);

        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_OK, "8-texture batch failed");
        REQUIRE(sim->last_draws[0].active_tex_mask == 0xFFu, "not all 8 texture slots active");

        /* Verify Gen9 Texture & HAL200 Sampler bitfields decoded back from live UAT! */
        uint64_t t0_w0 = rd64(sim->last_draws[0].tex_descs[0] + 0u);
        uint64_t t1_w0 = rd64(sim->last_draws[0].tex_descs[1] + 0u);
        uint64_t t1_w1 = rd64(sim->last_draws[0].tex_descs[1] + 8u);
        uint64_t t4_w0 = rd64(sim->last_draws[0].tex_descs[4] + 0u);
        uint64_t t5_w0 = rd64(sim->last_draws[0].tex_descs[5] + 0u);
        uint64_t t6_w0 = rd64(sim->last_draws[0].tex_descs[6] + 0u);
        uint64_t t6_w1 = rd64(sim->last_draws[0].tex_descs[6] + 8u);
        uint64_t t6_w2 = rd64(sim->last_draws[0].tex_descs[6] + 16u);
        uint64_t t7_w0 = rd64(sim->last_draws[0].tex_descs[7] + 0u);
        uint64_t t7_w1 = rd64(sim->last_draws[0].tex_descs[7] + 8u);
        uint64_t t7_w2 = rd64(sim->last_draws[0].tex_descs[7] + 16u);
        uint64_t s6_w0 = rd64(sim->last_draws[0].smp_descs[6]);

        REQUIRE(((t0_w0 >> 4) & 3u) == 0u && ((t0_w0 >> 6) & 0x7fu) == 0x28u, "slot0 linear BGRA8");
        REQUIRE(((t1_w0 >> 25) & 7u) == 4u && ((t1_w1 >> 44) & 1u) == 1u, "slot1 XRGB8 swzA=ONE + sRGB");
        REQUIRE(((t4_w0 >> 4) & 3u) == 1u && ((t4_w0 >> 6) & 0x7fu) == 0x74u && ((t4_w0 >> 58) & 1u) == 1u,
                "slot4 DXT1 BC1 twiddled+mips");
        REQUIRE(((t5_w0 >> 6) & 0x7fu) == 0x75u, "slot5 DXT3 BC2");
        REQUIRE(((t6_w0 >> 6) & 0x7fu) == 0x76u && ((t6_w1 >> 44) & 1u) == 1u && ((t6_w2 >> 48) & 0xfu) == 4u,
                "slot6 DXT5 BC3 sRGB 5-mip");
        REQUIRE((t7_w0 & 0xfu) == 6u && ((t7_w1 >> 46) & 0xffffu) == 5u &&
                ((t7_w1 >> 62) & 1u) == 1u && ((t7_w2 >> 48) & 0xfu) == 7u,
                "slot7 Cube 6-face page-aligned 8-mip");
        REQUIRE(((s6_w0 >> 20) & 7u) == 4u && ((s6_w0 >> 27) & 3u) == 2u, "slot6 sampler 16x aniso + linear mip");
    }

    /* ---- Test 8: Zero-Copy Shared-VM 2D <-> 3D Surface Handoff (0 VM switches!) - */
    {
        uint32_t w = 512u, h = 512u, pitch = w * 4u;
        uint32_t before_switches = sim->ttbat_replace_calls;
        /* Pre-fill simulated 2D surface in VM_present's G7_2D_POOL_VA with sentinel 0xFFCAFE00 */
        for (uint32_t i = 0u; i < w * h; ++i)
            wr32(sim->sim_2d_pool_mem.cpu + (size_t)i * 4u, 0xFFCAFE00u);

        struct g7_render3d_shared_surface sh2d;
        memset(&sh2d, 0, sizeof(sh2d));
        sh2d.res_kind = G7_3D_RES_KIND_RT;
        sh2d.res_id   = 777u;
        sh2d.gpu_va   = SIM_2D_POOL_VA;
        sh2d.pa       = sim->sim_2d_pool_mem.physical;
        sh2d.cpu      = sim->sim_2d_pool_mem.cpu;
        sh2d.width    = w;
        sh2d.height   = h;
        sh2d.pitch    = pitch;
        sh2d.fmt      = G7_3D_RT_FMT_BGRA8;
        REQUIRE(g7_render3d_register_shared_surface(&sh2d) == G7_3D_OK, "register shared 2D surface failed");

        /* Draw a triangle directly onto G7_2D_POOL_VA WITHOUT clearing (preserving 2D sentinel outside tri)! */
        struct test_vertex verts[3] = {
            make_vtx(-0.5f, -0.5f, 0.5f, 1.0f, 1.0f, 0.0f, 1.0f), /* yellow */
            make_vtx( 0.5f, -0.5f, 0.5f, 1.0f, 1.0f, 0.0f, 1.0f),
            make_vtx( 0.0f,  0.5f, 0.5f, 1.0f, 1.0f, 0.0f, 1.0f),
        };
        memcpy(sim->guest_ram + (vb_gpa - GUEST_RAM_BASE), verts, sizeof(verts));

        cb_begin(cb, seq++, G7_3D_BATCH_FLAG_SHARED_2D_HANDOFF);
        {
            G7_3D_CMD_BIND_RT op; memset(&op, 0, sizeof(op));
            op.color.surf_id = 777u; op.color.w = w; op.color.h = h; op.color.pitch = pitch;
            op.color.fmt = G7_3D_RT_FMT_BGRA8;
            op.color.flags = G7_3D_RT_FLAG_SHARED_2D | G7_3D_RT_FLAG_LOAD | G7_3D_RT_FLAG_STORE;
            cb_append(cb, &op, G7_3D_OP_BIND_RT, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_UPLOAD_BUF op; memset(&op, 0, sizeof(op));
            op.buf_id = 40u; op.kind = G7_3D_BUF_KIND_VB;
            op.gpa = vb_gpa; op.size_bytes = sizeof(verts); op.stride = sizeof(struct test_vertex);
            cb_append(cb, &op, G7_3D_OP_UPLOAD_BUF, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_SET_SHADER op; memset(&op, 0, sizeof(op));
            memcpy(op.vs_sha256, sh_prog.vs_sha256, 32u);
            memcpy(op.ps_sha256, sh_prog.ps_sha256, 32u);
            op.flags = G7_3D_SHADER_FLAG_PINNED;
            cb_append(cb, &op, G7_3D_OP_SET_SHADER, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_SET_STATE st = make_default_state(w, h);
            cb_append(cb, &st, G7_3D_OP_SET_STATE, sizeof(st), 0u);
        }
        {
            G7_3D_CMD_DRAW op; memset(&op, 0, sizeof(op));
            op.prim_type = G7_3D_PRIM_TRILIST; op.vb_id = 40u;
            op.vertex_stride = sizeof(struct test_vertex);
            op.vertex_decl_mask = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE;
            op.prim_count = 1u; op.num_vertices = 3u;
            cb_append(cb, &op, G7_3D_OP_DRAW, sizeof(op), 0u);
        }
        cb_finish(cb);

        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_OK, "shared 2D->3D handoff failed");
        REQUIRE(sim->last_pbe_va == SIM_2D_POOL_VA, "PBE did not target zero-copy 2D pool VA");
        REQUIRE(sim->ttbat_replace_calls == before_switches, "VM switch occurred during 2D<->3D handoff!");
        /* Verify 2D sentinel survived in corner AND 3D yellow triangle landed in center directly in 2D pool! */
        REQUIRE(rd32(sim->sim_2d_pool_mem.cpu) == 0xFFCAFE00u, "2D pixels clobbered");
        REQUIRE(rd32(sim->sim_2d_pool_mem.cpu + (size_t)256u * pitch + 256u * 4u) == 0xFFFFFF00u,
                "3D yellow triangle missing in shared 2D pool");

        /* Export a 3D-allocated RT (surf_id=500) back to 2D zero-copy! */
        struct g7_render3d_shared_surface exported;
        REQUIRE(g7_render3d_export_surface(G7_3D_RES_KIND_RT, 500u, &exported) == G7_3D_OK,
                "export 3D RT to 2D failed");
        REQUIRE(exported.gpu_va >= G7_3D_RES_POOL_VA &&
                exported.gpu_va < G7_3D_RES_POOL_VA + G7_3D_RES_POOL_SIZE &&
                exported.width == 256u && exported.height == 256u && exported.gpu_dirty == 1u,
                "exported 3D RT metadata invalid");
    }

    /* ---- Test 9: BAR2 MMIO Doorbell Submission + Soft Reset ("RST3") -------- */
    {
        const uint64_t ring_gpa = GUEST_RAM_BASE + 0x00010000u;
        cb_begin(cb, seq++, 0u);
        {
            G7_3D_CMD_BIND_RT op; memset(&op, 0, sizeof(op));
            op.color.surf_id = 800u; op.color.w = 256u; op.color.h = 256u; op.color.pitch = 1024u;
            op.color.fmt = G7_3D_RT_FMT_BGRA8; op.color.flags = G7_3D_RT_FLAG_STORE;
            cb_append(cb, &op, G7_3D_OP_BIND_RT, sizeof(op), 0u);
        }
        {
            G7_3D_CMD_CLEAR op; memset(&op, 0, sizeof(op));
            op.color_argb = 0xFF336699u;
            cb_append(cb, &op, G7_3D_OP_CLEAR, sizeof(op), G7_3D_CLEAR_COLOR);
        }
        cb_finish(cb);

        memcpy(sim->guest_ram + (ring_gpa - GUEST_RAM_BASE), cb->buf, cb->pos);
        g7_render3d_mmio_write(G7_3D_REG_RING_GPA_LO, (uint32_t)(ring_gpa & 0xffffffffu));
        g7_render3d_mmio_write(G7_3D_REG_RING_GPA_HI, (uint32_t)(ring_gpa >> 32));
        g7_render3d_mmio_write(G7_3D_REG_RING_BYTES, cb->pos);
        g7_render3d_mmio_write(G7_3D_REG_DOORBELL, seq - 1u);

        REQUIRE(g7_render3d_mmio_read(G7_3D_REG_LAST_ERR) == G7_3D_OK, "MMIO doorbell err");
        REQUIRE(g7_render3d_mmio_read(G7_3D_REG_COMPLETED_SEQ) == seq - 1u, "MMIO completed_seq");
        REQUIRE(g7_render3d_mmio_read(G7_3D_REG_STATUS) == G7_3D_STATUS_IDLE, "MMIO status IDLE");

        /* Test LRU eviction by allocating 5 sequential unpinned 16 MiB (2048x2048) RTs (> 64 MiB pool!) */
        for (uint32_t k = 0u; k < 5u; ++k) {
            cb_begin(cb, seq++, 0u);
            G7_3D_CMD_BIND_RT op; memset(&op, 0, sizeof(op));
            op.color.surf_id = 900u + k; op.color.w = 2048u; op.color.h = 2048u; op.color.pitch = 8192u;
            op.color.fmt = G7_3D_RT_FMT_BGRA8; op.color.flags = G7_3D_RT_FLAG_STORE;
            cb_append(cb, &op, G7_3D_OP_BIND_RT, sizeof(op), 0u);
            G7_3D_CMD_CLEAR cl; memset(&cl, 0, sizeof(cl));
            cl.color_argb = 0xFF010203u + k;
            cb_append(cb, &cl, G7_3D_OP_CLEAR, sizeof(cl), G7_3D_CLEAR_COLOR);
            cb_finish(cb);
            REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_OK, "2048x2048 LRU eviction batch failed");
        }
        struct g7_render3d_status st_lru;
        g7_render3d_get_status(&st_lru);
        REQUIRE(st_lru.evictions >= 1u, "expected LRU evictions for 5x 16 MiB RTs");

        /* Soft reset clears cached resources while preserving initialized state & pinned shaders */
        g7_render3d_mmio_write(G7_3D_REG_RESET, G7_3D_RESET_MAGIC);
        g7_render3d_get_status(&st_lru);
        REQUIRE(st_lru.pool_pages_used == 0u && st_lru.resident_resources == 0u &&
                st_lru.pinned_shaders == 1u && st_lru.faulted == 0u,
                "RST3 soft reset failed");
    }

    /* ---- Test 10: Negative & Fuzz Fail-Closed Rejection Suite (14 cases) ---- */
    uint32_t neg_rejected = 0u;
    uint32_t passes_before_neg = sim->rendered_passes;

    /* 10.1: OOB guest GPA (past guest RAM) */
    {
        cb_begin(cb, seq++, 0u);
        G7_3D_CMD_UPLOAD_BUF op; memset(&op, 0, sizeof(op));
        op.buf_id = 1u; op.kind = G7_3D_BUF_KIND_VB;
        op.gpa = GUEST_RAM_BASE + GUEST_RAM_BYTES + 0x1000u; op.size_bytes = 64u; op.stride = 32u;
        cb_append(cb, &op, G7_3D_OP_UPLOAD_BUF, sizeof(op), 0u);
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_GUEST_MEM, "neg OOB GPA");
        neg_rejected++;
    }

    /* 10.2: 64-bit wraparound GPA */
    {
        cb_begin(cb, seq++, 0u);
        G7_3D_CMD_UPLOAD_BUF op; memset(&op, 0, sizeof(op));
        op.buf_id = 1u; op.kind = G7_3D_BUF_KIND_VB;
        op.gpa = UINT64_C(0xfffffffffffff000); op.size_bytes = 0x2000u; op.stride = 32u;
        cb_append(cb, &op, G7_3D_OP_UPLOAD_BUF, sizeof(op), 0u);
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_BOUNDS, "neg wrap GPA");
        neg_rejected++;
    }

    /* 10.3: Invalid pitch (< w*4 and unaligned) */
    {
        cb_begin(cb, seq++, 0u);
        G7_3D_CMD_BIND_RT op; memset(&op, 0, sizeof(op));
        op.color.surf_id = 1u; op.color.w = 256u; op.color.h = 256u; op.color.pitch = 512u;
        op.color.fmt = G7_3D_RT_FMT_BGRA8;
        cb_append(cb, &op, G7_3D_OP_BIND_RT, sizeof(op), 0u);
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_PITCH, "neg short pitch");

        cb_begin(cb, seq++, 0u);
        op.color.pitch = 1025u;
        cb_append(cb, &op, G7_3D_OP_BIND_RT, sizeof(op), 0u);
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_PITCH, "neg unaligned pitch");
        neg_rejected++;
    }

    /* 10.4: Unpinned shader SHA-256 */
    {
        cb_begin(cb, seq++, 0u);
        G7_3D_CMD_SET_SHADER op; memset(&op, 0, sizeof(op));
        memset(op.vs_sha256, 0xEE, 32u);
        memset(op.ps_sha256, 0xFF, 32u);
        op.flags = G7_3D_SHADER_FLAG_PINNED;
        cb_append(cb, &op, G7_3D_OP_SET_SHADER, sizeof(op), 0u);
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_UNPINNED_SHADER, "neg unpinned shader");
        neg_rejected++;
    }

    /* 10.5: Zero-area RT */
    {
        cb_begin(cb, seq++, 0u);
        G7_3D_CMD_BIND_RT op; memset(&op, 0, sizeof(op));
        op.color.surf_id = 1u; op.color.w = 0u; op.color.h = 256u; op.color.pitch = 1024u;
        op.color.fmt = G7_3D_RT_FMT_BGRA8;
        cb_append(cb, &op, G7_3D_OP_BIND_RT, sizeof(op), 0u);
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_DIMENSIONS, "neg zero-area RT");
        neg_rejected++;
    }

    /* 10.6: Oversized RT (> 2048) */
    {
        cb_begin(cb, seq++, 0u);
        G7_3D_CMD_BIND_RT op; memset(&op, 0, sizeof(op));
        op.color.surf_id = 1u; op.color.w = 2049u; op.color.h = 256u; op.color.pitch = 8196u;
        op.color.fmt = G7_3D_RT_FMT_BGRA8;
        cb_append(cb, &op, G7_3D_OP_BIND_RT, sizeof(op), 0u);
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_DIMENSIONS, "neg oversized RT");
        neg_rejected++;
    }

    /* 10.7: NaN / Inf viewport & clear depth */
    {
        cb_begin(cb, seq++, 0u);
        G7_3D_CMD_SET_STATE st = make_default_state(256u, 256u);
        st.vp_w_bits = UINT32_C(0x7fc00000); /* NaN */
        cb_append(cb, &st, G7_3D_OP_SET_STATE, sizeof(st), 0u);
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_FLOAT, "neg NaN viewport");
        neg_rejected++;
    }

    /* 10.8: Linear BC1/DXT1 rejected */
    {
        cb_begin(cb, seq++, 0u);
        G7_3D_CMD_UPLOAD_TEX op; memset(&op, 0, sizeof(op));
        op.tex_id = 601u; op.kind = G7_3D_TEX_KIND_2D; op.fmt = G7_3D_TEX_FMT_DXT1;
        op.w = 64u; op.h = 64u; op.depth_or_faces = 1u; op.mip_levels = 1u;
        op.flags = G7_3D_TEX_FLAG_LINEAR; op.gpa = tex_gpa; op.total_bytes = 2048u;
        cb_append(cb, &op, G7_3D_OP_UPLOAD_TEX, sizeof(op), 0u);
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_FORMAT, "neg linear DXT1");
        neg_rejected++;
    }

    /* 10.9: Invalid cubemap (non-square or faces != 6) */
    {
        cb_begin(cb, seq++, 0u);
        G7_3D_CMD_UPLOAD_TEX op; memset(&op, 0, sizeof(op));
        op.tex_id = 602u; op.kind = G7_3D_TEX_KIND_CUBE; op.fmt = G7_3D_TEX_FMT_BGRA8;
        op.w = 64u; op.h = 32u; op.depth_or_faces = 6u; op.mip_levels = 1u;
        op.gpa = tex_gpa; op.total_bytes = 64u * 32u * 4u * 6u;
        cb_append(cb, &op, G7_3D_OP_UPLOAD_TEX, sizeof(op), 0u);
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_DIMENSIONS, "neg non-square cube");
        neg_rejected++;
    }

    /* 10.10: Depth test without bound depth RT */
    {
        struct test_vertex verts[3] = {
            make_vtx(-0.5f, -0.5f, 0.5f, 1, 0, 0, 1),
            make_vtx( 0.5f, -0.5f, 0.5f, 1, 0, 0, 1),
            make_vtx( 0.0f,  0.5f, 0.5f, 1, 0, 0, 1),
        };
        memcpy(sim->guest_ram + (vb_gpa - GUEST_RAM_BASE), verts, sizeof(verts));
        cb_begin(cb, seq++, 0u);
        G7_3D_CMD_BIND_RT br; memset(&br, 0, sizeof(br));
        br.color.surf_id = 610u; br.color.w = 256u; br.color.h = 256u; br.color.pitch = 1024u;
        br.color.fmt = G7_3D_RT_FMT_BGRA8;
        cb_append(cb, &br, G7_3D_OP_BIND_RT, sizeof(br), 0u);
        G7_3D_CMD_UPLOAD_BUF ub; memset(&ub, 0, sizeof(ub));
        ub.buf_id = 610u; ub.kind = G7_3D_BUF_KIND_VB; ub.gpa = vb_gpa;
        ub.size_bytes = sizeof(verts); ub.stride = sizeof(struct test_vertex);
        cb_append(cb, &ub, G7_3D_OP_UPLOAD_BUF, sizeof(ub), 0u);
        G7_3D_CMD_SET_SHADER sh; memset(&sh, 0, sizeof(sh));
        memcpy(sh.vs_sha256, sh_prog.vs_sha256, 32u);
        memcpy(sh.ps_sha256, sh_prog.ps_sha256, 32u);
        cb_append(cb, &sh, G7_3D_OP_SET_SHADER, sizeof(sh), 0u);
        G7_3D_CMD_SET_STATE st = make_default_state(256u, 256u);
        st.depth_enable = 1u;
        cb_append(cb, &st, G7_3D_OP_SET_STATE, sizeof(st), 0u);
        G7_3D_CMD_DRAW dr; memset(&dr, 0, sizeof(dr));
        dr.prim_type = G7_3D_PRIM_TRILIST; dr.vb_id = 610u;
        dr.vertex_stride = sizeof(struct test_vertex);
        dr.vertex_decl_mask = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE;
        dr.prim_count = 1u; dr.num_vertices = 3u;
        cb_append(cb, &dr, G7_3D_OP_DRAW, sizeof(dr), 0u);
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_STATE_INVALID,
                "neg depth draw without depth RT");
        neg_rejected++;
    }

    /* 10.11: Indexed draw with OOB index range */
    {
        uint16_t tiny_ib[3] = {0u, 1u, 2u};
        memcpy(sim->guest_ram + (ib_gpa - GUEST_RAM_BASE), tiny_ib, sizeof(tiny_ib));
        cb_begin(cb, seq++, 0u);
        G7_3D_CMD_BIND_RT br; memset(&br, 0, sizeof(br));
        br.color.surf_id = 611u; br.color.w = 256u; br.color.h = 256u; br.color.pitch = 1024u;
        br.color.fmt = G7_3D_RT_FMT_BGRA8;
        cb_append(cb, &br, G7_3D_OP_BIND_RT, sizeof(br), 0u);
        G7_3D_CMD_UPLOAD_BUF ub; memset(&ub, 0, sizeof(ub));
        ub.buf_id = 611u; ub.kind = G7_3D_BUF_KIND_IB; ub.gpa = ib_gpa;
        ub.size_bytes = sizeof(tiny_ib); ub.stride = 2u;
        cb_append(cb, &ub, G7_3D_OP_UPLOAD_BUF, sizeof(ub), 0u);
        G7_3D_CMD_SET_SHADER sh; memset(&sh, 0, sizeof(sh));
        memcpy(sh.vs_sha256, sh_prog.vs_sha256, 32u);
        memcpy(sh.ps_sha256, sh_prog.ps_sha256, 32u);
        cb_append(cb, &sh, G7_3D_OP_SET_SHADER, sizeof(sh), 0u);
        G7_3D_CMD_SET_STATE st = make_default_state(256u, 256u);
        cb_append(cb, &st, G7_3D_OP_SET_STATE, sizeof(st), 0u);
        G7_3D_CMD_DRAW dr; memset(&dr, 0, sizeof(dr));
        dr.prim_type = G7_3D_PRIM_TRILIST; dr.indexed = 1u;
        dr.vb_id = 610u; dr.ib_id = 611u; dr.vertex_stride = sizeof(struct test_vertex);
        dr.vertex_decl_mask = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE;
        dr.start_index = 2u; dr.prim_count = 1u; dr.num_vertices = 3u; /* 2+3=5 > 3! */
        cb_append(cb, &dr, G7_3D_OP_DRAW, sizeof(dr), 0u);
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_BOUNDS, "neg OOB IB range");
        neg_rejected++;
    }

    /* 10.12: Resource exhaustion (pinning 5 x 16 MiB VBs = 80 MiB > 64 MiB pool in 1 batch) */
    {
        cb_begin(cb, seq++, 0u);
        for (uint32_t k = 0u; k < 5u; ++k) {
            G7_3D_CMD_UPLOAD_BUF ub; memset(&ub, 0, sizeof(ub));
            ub.buf_id = 700u + k; ub.kind = G7_3D_BUF_KIND_VB;
            ub.gpa = GUEST_RAM_BASE; ub.size_bytes = 16u * 1024u * 1024u; ub.stride = 32u;
            cb_append(cb, &ub, G7_3D_OP_UPLOAD_BUF, sizeof(ub), 0u);
        }
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_RESOURCE_EXHAUST,
                "neg pool exhaustion");
        neg_rejected++;
    }

    /* 10.13: Malformed magic / truncated buffer / unknown opcode */
    {
        uint8_t bad[40];
        memset(bad, 0, sizeof(bad));
        REQUIRE(g7_render3d_submit_batch(bad, sizeof(bad)) == G7_3D_ERR_HEADER, "neg bad magic");
        cb_begin(cb, seq++, 0u);
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, 16u) == G7_3D_ERR_BOUNDS, "neg truncated header");
        cb_begin(cb, seq++, 0u);
        G7_3D_CMD_DISCARD_RES dr; memset(&dr, 0, sizeof(dr));
        dr.res_kind = G7_3D_RES_KIND_BUF; dr.res_id = 1u;
        cb_append(cb, &dr, 99u, sizeof(dr), 0u);
        cb_finish(cb);
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_OP_UNKNOWN, "neg unknown opcode");
        neg_rejected++;
    }

    /* Confirm ZERO hardware submits escaped any of the 13 validation rejections! */
    REQUIRE(sim->rendered_passes == passes_before_neg, "negative test leaked to hardware submit!");

    /* 10.14: Hardware timeout fault injection -> terminal latch + RST3 blocked */
    {
        sim->stall_completion = 1;
        cb_begin(cb, seq++, 0u);
        G7_3D_CMD_BIND_RT br; memset(&br, 0, sizeof(br));
        br.color.surf_id = 999u; br.color.w = 256u; br.color.h = 256u; br.color.pitch = 1024u;
        br.color.fmt = G7_3D_RT_FMT_BGRA8;
        cb_append(cb, &br, G7_3D_OP_BIND_RT, sizeof(br), 0u);
        G7_3D_CMD_CLEAR cl; memset(&cl, 0, sizeof(cl));
        cl.color_argb = 0xFF000000u;
        cb_append(cb, &cl, G7_3D_OP_CLEAR, sizeof(cl), G7_3D_CLEAR_COLOR);
        cb_finish(cb);

        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_GPU_TIMEOUT,
                "neg timeout did not trip");
        REQUIRE(g7_render3d_mmio_read(G7_3D_REG_STATUS) == G7_3D_STATUS_FAULT,
                "MMIO status did not latch FAULT");
        REQUIRE(g7_render3d_reset() == G7_3D_ERR_GPU_FAULT,
                "RST3 must refuse to clear terminal hardware fault");
        REQUIRE(g7_render3d_submit_batch(cb->buf, cb->pos) == G7_3D_ERR_GPU_FAULT,
                "post-fault submit did not fail closed");
        neg_rejected++;
    }

    struct g7_render3d_status final_st;
    g7_render3d_get_status(&final_st);
    g7_render3d_close();

    REQUIRE(sim->mesa_validation_failures == 0u, "Mesa HAL200/G15S validation had failures");
    REQUIRE(sim->ttbat_replace_calls == 0u, "expected 0 VM switches across entire session");

    /* Emit verifiable JSON artifact */
    FILE *fp = fopen(json_out, "w");
    REQUIRE(fp != NULL, "failed to open JSON output path");
    fprintf(fp,
        "{\n"
        "  \"schema\": \"glass7.agx.render3d-v2-e2e.v1\",\n"
        "  \"status\": \"ok\",\n"
        "  \"executed_on_device\": false,\n"
        "  \"shared_vm_with_2d\": {\n"
        "    \"context\": %u,\n"
        "    \"uat_mapping_count\": %u,\n"
        "    \"uat_mapping_limit\": %u,\n"
        "    \"verified_pages\": %u,\n"
        "    \"ttbat_vm_switches\": %u,\n"
        "    \"zero_copy_2d_to_3d_verified\": true,\n"
        "    \"zero_copy_3d_to_2d_export_verified\": true\n"
        "  },\n"
        "  \"resolutions_verified\": [\"256x256\", \"640x480\", \"1280x1024\", \"1728x1117\", \"2048x2048\"],\n"
        "  \"features_verified\": {\n"
        "    \"indexed_u16_base_vertex\": true,\n"
        "    \"indexed_u32_tristrip_start_index\": true,\n"
        "    \"non_indexed_trilist\": true,\n"
        "    \"depth_d32f_test_write_detile\": true,\n"
        "    \"stencil_s8_clear_test_write_detile\": true,\n"
        "    \"alpha_blend_pass_types_1_2_3\": true,\n"
        "    \"textures_8_simultaneous_bc123_mips_cubemap\": true,\n"
        "    \"bar2_mmio_doorbell_and_rst3\": true,\n"
        "    \"lru_pool_eviction\": true\n"
        "  },\n"
        "  \"mesa_hal200_g15s_validation\": {\n"
        "    \"passes_validated\": %u,\n"
        "    \"draws_validated\": %u,\n"
        "    \"indexed_draws\": %u,\n"
        "    \"nonindexed_draws\": %u,\n"
        "    \"validation_failures\": %u\n"
        "  },\n"
        "  \"submitter_telemetry\": {\n"
        "    \"batches_retired\": %u,\n"
        "    \"passes_retired\": %u,\n"
        "    \"draws_retired\": %u,\n"
        "    \"uploads\": %u,\n"
        "    \"readbacks\": %u,\n"
        "    \"evictions\": %u,\n"
        "    \"fault_count\": %u,\n"
        "    \"clean_poc_calls\": %u,\n"
        "    \"read_phys_calls\": %u\n"
        "  },\n"
        "  \"negative_cases_rejected\": %u,\n"
        "  \"negative_case_names\": [\n"
        "    \"oob_guest_gpa\",\n"
        "    \"wraparound_u64_gpa\",\n"
        "    \"invalid_short_and_unaligned_pitch\",\n"
        "    \"unpinned_shader_sha256\",\n"
        "    \"zero_area_rt\",\n"
        "    \"oversized_rt_2049\",\n"
        "    \"nan_viewport_float\",\n"
        "    \"linear_dxt1_bc1\",\n"
        "    \"non_square_cubemap\",\n"
        "    \"depth_draw_without_depth_rt\",\n"
        "    \"indexed_draw_oob_ib_range\",\n"
        "    \"resource_pool_exhaustion_80mib\",\n"
        "    \"malformed_header_truncation_unknown_op\",\n"
        "    \"gpu_timeout_terminal_fault_latch\"\n"
        "  ]\n"
        "}\n",
        final_st.context,
        sim->present_vm.mapping_count,
        AGXW_KERNEL_UAT_MAX_MAPPINGS,
        final_st.verified_pages,
        sim->ttbat_replace_calls,
        sim->mesa_passes_validated,
        sim->mesa_draws_validated,
        sim->mesa_indexed_draws,
        sim->mesa_nonindexed_draws,
        sim->mesa_validation_failures,
        final_st.batch_count,
        final_st.pass_count,
        final_st.draw_count,
        final_st.uploads,
        final_st.readbacks,
        final_st.evictions,
        final_st.fault_count,
        sim->clean_poc_calls,
        sim->read_phys_calls,
        neg_rejected);
    fclose(fp);

    printf("PASS: render3d v2 E2E (passes=%u draws=%u indexed=%u nonindexed=%u vm_switches=%u neg_rejected=%u) -> %s\n",
           sim->mesa_passes_validated, sim->mesa_draws_validated,
           sim->mesa_indexed_draws, sim->mesa_nonindexed_draws,
           sim->ttbat_replace_calls, neg_rejected, json_out);

    free(cb);
    sim_destroy(sim);
    return 0;
}
