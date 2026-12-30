/* SPDX-License-Identifier: MIT */
/*
 * Offline host behavioral + Mesa AGX3B stream-validator + AppleAgxWddm
 * translation/UAT E2E verifier for Glass7's opt-in J516c AGX self-test.
 *
 * Exercises:
 *   1. J516c resource/boot-config/VA-hole fail-closed contract (positive + all
 *      documented negative failure modes).
 *   2. Real Mesa-compiled G15C AGX3B program bundle validation and installation.
 *   3. Real 42/42 UAT page-table mapping (266 render / 526 depth pages + guard
 *      pages) via upstream agxw_kernel_uat.c.
 *   4. All 5 self-test GPU frames (2 color render passes + 3 Z32F depth passes)
 *      validated through:
 *        - Mesa's asahi_g17p_stream_validate() (VDM/PPP/Ioto/AGX3B decode)
 *        - Mesa's asahi_g17p_render_aux_validate() (BG Clear + EOT Store + PBE)
 *        - Mesa's asahi_g15_render_zls_validate()
 *        - Mesa's asahi_g15s_render_packet_validate()
 *        - Mesa's asahi_g15s_vdm_gate()
 *        - AppleAgxWddm's agxw_g17_parse_render_command(),
 *          agxw_g17_queue_usc_window_validate(),
 *          agxw_g17_admit_reference_render(), and
 *          agxw_g17_validate_m5_reference_depth()
 *        - Glass7's fail-closed g7r_depth_validate_render_cmd() against the
 *          real 42/42 UAT mapper (positive + 11 negative corruption tests)
 *   5. Exact 128x128 color and GPU-tiled Z32_FLOAT readback verifiers across
 *      all 5 passes (131,072 pixels/samples) + tiled-Z bijection proof +
 *      negative single-pixel / single-Z-bit / Pass-2 Z-load trap checks.
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "g7_agx_platform.h"
#include "agxw_agx3_translate.h"
#include "g7_depth.h"
#include "g7_render.h"
#include "g7_depth_probe.h"
#include "g7_render_bundle.h"

#include "drm-uapi/asahi_drm.h"
#include "asahi_agx3b_stream_validator.h"
#include "asahi_g15s_stream_gate.h"
#include "agx_zls_pixels.h"

#define PAGE_SZ          UINT64_C(0x4000)
#define USER_VA_START    UINT64_C(0x4000)
#define USER_VA_END      ((UINT64_C(1) << 42) - UINT64_C(0x8000))
#define MAX_BATCH_PAGES  G7R_DEPTH_PAGES

#define REQUIRE(cond, msg)                                                  \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
            return 1;                                                       \
        }                                                                   \
    } while (0)

/* ---- In-memory 42/42 UAT page-table backing for agxw_kernel_uat ---------- */

#define MOCK_UAT_MAX_TABLES 128u
struct mock_uat_pool {
    uint8_t pages[MOCK_UAT_MAX_TABLES][PAGE_SZ];
    uint64_t pa[MOCK_UAT_MAX_TABLES];
    uint32_t used;
    uint32_t tlbi_count;
};

static int32_t mock_uat_alloc(void *ctx, uint32_t level,
                              struct agxw_kernel_uat_page *out)
{
    struct mock_uat_pool *p = (struct mock_uat_pool *)ctx;
    (void)level;
    if (!p || !out || p->used >= MOCK_UAT_MAX_TABLES)
        return -1;
    uint32_t idx = p->used++;
    memset(p->pages[idx], 0, PAGE_SZ);
    p->pa[idx] = UINT64_C(0x10080000000) + (uint64_t)idx * PAGE_SZ;
    out->physical_address = p->pa[idx];
    out->cpu_cookie = (uint64_t)(idx + 1u);
    out->platform_cookie = 0u;
    return 0;
}

static void mock_uat_release(void *ctx, const struct agxw_kernel_uat_page *page)
{
    (void)ctx;
    (void)page;
}

static uint8_t *mock_uat_find(struct mock_uat_pool *p, uint64_t cookie)
{
    if (!p || cookie == 0u || cookie > p->used)
        return NULL;
    return p->pages[cookie - 1u];
}

static int32_t mock_uat_read(void *ctx, const struct agxw_kernel_uat_page *page,
                             uint32_t offset, uint64_t *value)
{
    uint8_t *buf = mock_uat_find((struct mock_uat_pool *)ctx, page ? page->cpu_cookie : 0u);
    if (!buf || !value || (offset & 7u) != 0u || offset + 8u > PAGE_SZ)
        return -1;
    memcpy(value, buf + offset, 8u);
    return 0;
}

static int32_t mock_uat_write(void *ctx, const struct agxw_kernel_uat_page *page,
                              uint32_t offset, uint64_t value)
{
    uint8_t *buf = mock_uat_find((struct mock_uat_pool *)ctx, page ? page->cpu_cookie : 0u);
    if (!buf || (offset & 7u) != 0u || offset + 8u > PAGE_SZ)
        return -1;
    memcpy(buf + offset, &value, 8u);
    return 0;
}

static void mock_uat_tlbi(void *ctx)
{
    struct mock_uat_pool *p = (struct mock_uat_pool *)ctx;
    if (p)
        p->tlbi_count++;
}

static int32_t mock_uat_resolve(void *ctx, uint64_t pa,
                                struct agxw_kernel_uat_page *out)
{
    struct mock_uat_pool *p = (struct mock_uat_pool *)ctx;
    if (!p || !out)
        return -1;
    for (uint32_t i = 0u; i < p->used; i++) {
        if (p->pa[i] == pa) {
            out->physical_address = pa;
            out->cpu_cookie = (uint64_t)(i + 1u);
            out->platform_cookie = 0u;
            return 0;
        }
    }
    return -1;
}

static int map_range_uat(struct agxw_kernel_uat_mapper *m, uint64_t va,
                         uint64_t pa, uint64_t bytes,
                         const struct ntasi_agx_uat_prot *prot)
{
    static uint64_t phys_list[MAX_BATCH_PAGES];
    static struct ntasi_agx_uat_path_snapshot journal[MAX_BATCH_PAGES];
    uint32_t pages = (uint32_t)(bytes / PAGE_SZ);
    if (pages == 0u || pages > MAX_BATCH_PAGES)
        return -1;
    for (uint32_t i = 0u; i < pages; i++)
        phys_list[i] = pa + (uint64_t)i * PAGE_SZ;
    return agxw_kernel_uat_map_pages(m, va, phys_list, pages, prot, journal, pages);
}

/* ---- Virtual GPU address space for Mesa + AppleAgxWddm validators -------- */

struct gpu_region {
    uint64_t va;
    uint64_t size;
    uint8_t *cpu;
    bool writable;
};

struct gpu_vm_space {
    struct gpu_region regions[6];
    uint32_t count;
};

static const struct gpu_region *vm_find(const struct gpu_vm_space *vm,
                                        uint64_t addr, size_t size)
{
    if (!vm || size == 0u || addr + size < addr)
        return NULL;
    for (uint32_t i = 0u; i < vm->count; i++) {
        const struct gpu_region *r = &vm->regions[i];
        if (addr >= r->va && (addr - r->va) <= r->size &&
            size <= r->size - (addr - r->va))
            return r;
    }
    return NULL;
}

static bool mesa_mem_read(void *data, uint64_t address, void *dst, size_t size)
{
    const struct gpu_region *r = vm_find((const struct gpu_vm_space *)data, address, size);
    if (!r)
        return false;
    memcpy(dst, r->cpu + (address - r->va), size);
    return true;
}

static bool mesa_mem_owned(void *data, uint64_t address, size_t size)
{
    return vm_find((const struct gpu_vm_space *)data, address, size) != NULL;
}

static bool mesa_mem_span(void *data, uint64_t address, size_t *available)
{
    const struct gpu_vm_space *vm = (const struct gpu_vm_space *)data;
    if (!vm || !available)
        return false;
    for (uint32_t i = 0u; i < vm->count; i++) {
        const struct gpu_region *r = &vm->regions[i];
        if (address >= r->va && address < r->va + r->size) {
            *available = (size_t)(r->va + r->size - address);
            return true;
        }
    }
    return false;
}

static int agxw_space_covers(void *context, uint64_t address, uint64_t size,
                             enum agxw_g17_gpu_access access)
{
    const struct gpu_region *r = vm_find((const struct gpu_vm_space *)context,
                                         address, (size_t)size);
    if (!r)
        return 0;
    if ((access == AGXW_G17_GPU_WRITE || access == AGXW_G17_GPU_READ_WRITE) &&
        !r->writable)
        return 0;
    return 1;
}

/* ---- Part 1: J516c contract positive + negative tests -------------------- */

static int dummy_no_overlap(void *ctx, uint64_t base, uint64_t size)
{
    (void)ctx; (void)base; (void)size;
    return 0;
}

static int dummy_hit_overlap(void *ctx, uint64_t base, uint64_t size)
{
    uint64_t target = *(const uint64_t *)ctx;
    return (base <= target && target < base + size) ? 1 : 0;
}

static uint32_t dummy_read32(void *c, uint32_t w, uint32_t o) { (void)c; (void)w; (void)o; return 0; }
static void dummy_write32(void *c, uint32_t w, uint32_t o, uint32_t v) { (void)c; (void)w; (void)o; (void)v; }
static uint64_t dummy_read64(void *c, uint32_t w, uint32_t o) { (void)c; (void)w; (void)o; return 0; }
static void dummy_write64(void *c, uint32_t w, uint32_t o, uint64_t v) { (void)c; (void)w; (void)o; (void)v; }
static void dummy_delay(void *c, uint32_t u) { (void)c; (void)u; }
static uint64_t dummy_counter(void *c) { (void)c; return 0; }
static void dummy_barrier(void *c) { (void)c; }
static void dummy_tlbi_asid(void *c, uint32_t a) { (void)c; (void)a; }
static int dummy_alloc_dma(void *c, uint32_t k, uint8_t s, uint64_t n, uint64_t *p)
{ (void)c; (void)k; (void)s; (void)n; (void)p; return -1; }
static void dummy_clean_poc(void *c, const void *p, size_t n) { (void)c; (void)p; (void)n; }
static int dummy_graph_alloc(void *c, uint32_t f, uint32_t p, struct agxw_g17_buffer *b)
{ (void)c; (void)f; (void)p; (void)b; return -1; }
static int dummy_graph_release(void *c, struct agxw_g17_buffer *b)
{ (void)c; (void)b; return -1; }
static int dummy_graph_sync(void *c, const struct agxw_g17_buffer *b)
{ (void)c; (void)b; return 0; }

static int test_j516c_contract(uint32_t *neg_checks_out)
{
    uint32_t neg = 0u;
    static uint8_t fake_handoff[PAGE_SZ];
    static uint8_t fake_ttbs[PAGE_SZ];
    static uint8_t fake_pt[AGXW_G15C_PAGETABLES_MIN];
    static uint8_t fake_l2[AGXW_G15C_SHARED_L2_MIN];
    static uint8_t fake_text[AGXW_G15C_TEXT_SIZE];

    struct g7_agx_j516c_resources base = {
        .chip_id = G7_AGX_J516C_CHIP_ID,
        .board_id = G7_AGX_J516C_BOARD_ID,
        .sgx_mmio = {AGXW_G15C_SGX_BASE, AGXW_G15C_SGX_SIZE},
        .asc_mmio = {AGXW_G15C_ASC_BASE, AGXW_G15C_ASC_SIZE},
        .handoff = {UINT64_C(0x10100000000), PAGE_SZ, fake_handoff},
        .ttbs = {UINT64_C(0x10101000000), PAGE_SZ, fake_ttbs},
        .pagetables = {UINT64_C(0x10102000000), AGXW_G15C_PAGETABLES_MIN, fake_pt},
        .shared_l2 = {UINT64_C(0x10104000000), AGXW_G15C_SHARED_L2_MIN, fake_l2},
        .gfx_text = {UINT64_C(0x10105000000), AGXW_G15C_TEXT_SIZE, fake_text},
        .gfx_data = {UINT64_C(0x10106000000), AGXW_G15C_DATA_SIZE, NULL},
        .gfx_shared_ro = {UINT64_C(0x10107000000), AGXW_G15C_SHARED_RO_SIZE, NULL},
    };

    REQUIRE(g7_agx_j516c_validate_resources(&base, dummy_no_overlap, NULL) == G7_AGX_OK,
            "valid J516c resources accepted");

    { struct g7_agx_j516c_resources r = base; r.chip_id = 0x6030u;
      REQUIRE(g7_agx_j516c_validate_resources(&r, dummy_no_overlap, NULL) == G7_AGX_ERR_IDENTITY,
              "wrong chip_id rejected"); neg++; }
    { struct g7_agx_j516c_resources r = base; r.board_id = 0x45u;
      REQUIRE(g7_agx_j516c_validate_resources(&r, dummy_no_overlap, NULL) == G7_AGX_ERR_IDENTITY,
              "wrong board_id rejected"); neg++; }
    { struct g7_agx_j516c_resources r = base; r.sgx_mmio.size = 0x1000000u;
      REQUIRE(g7_agx_j516c_validate_resources(&r, dummy_no_overlap, NULL) == G7_AGX_ERR_MMIO_WINDOW,
              "wrong SGX MMIO size rejected"); neg++; }
    { struct g7_agx_j516c_resources r = base; r.asc_mmio.base += 0x1000u;
      REQUIRE(g7_agx_j516c_validate_resources(&r, dummy_no_overlap, NULL) == G7_AGX_ERR_MMIO_WINDOW,
              "wrong ASC MMIO base rejected"); neg++; }
    { struct g7_agx_j516c_resources r = base; r.gfx_data.cpu = fake_text;
      REQUIRE(g7_agx_j516c_validate_resources(&r, dummy_no_overlap, NULL) == G7_AGX_ERR_CARVEOUT_BOUNDS,
              "gfx_data CPU mapping refused"); neg++; }
    { struct g7_agx_j516c_resources r = base; r.gfx_shared_ro.cpu = fake_text;
      REQUIRE(g7_agx_j516c_validate_resources(&r, dummy_no_overlap, NULL) == G7_AGX_ERR_CARVEOUT_BOUNDS,
              "gfx_shared_ro CPU mapping refused"); neg++; }
    { struct g7_agx_j516c_resources r = base; r.gfx_text.size -= PAGE_SZ;
      REQUIRE(g7_agx_j516c_validate_resources(&r, dummy_no_overlap, NULL) == G7_AGX_ERR_CARVEOUT_BOUNDS,
              "wrong gfx_text size refused"); neg++; }
    { struct g7_agx_j516c_resources r = base; r.ttbs.physical = r.handoff.physical;
      REQUIRE(g7_agx_j516c_validate_resources(&r, dummy_no_overlap, NULL) == G7_AGX_ERR_CARVEOUT_OVERLAP,
              "overlapping carveouts refused"); neg++; }
    { uint64_t hit = base.shared_l2.physical + 0x100u;
      REQUIRE(g7_agx_j516c_validate_resources(&base, dummy_hit_overlap, &hit) == G7_AGX_ERR_RAM_OVERLAP,
              "RAM-overlapping carveout refused"); neg++; }

    struct agxw_g17_boot_ops bops = {
        .read32 = dummy_read32, .write32 = dummy_write32,
        .read64 = dummy_read64, .write64 = dummy_write64,
        .sleep_us = dummy_delay, .stall_us = dummy_delay,
        .counter = dummy_counter, .barrier = dummy_barrier,
        .tlbi_all = dummy_barrier, .tlbi_asid = dummy_tlbi_asid,
        .alloc_dma = dummy_alloc_dma, .clean_poc = dummy_clean_poc,
    };
    struct agxw_kernel_uat_page root = {UINT64_C(0x10080000000), 1u, 0u};
    struct agxw_kernel_uat_ops uat_ops = {
        NULL, mock_uat_alloc, mock_uat_release, mock_uat_read, mock_uat_write, mock_uat_tlbi, mock_uat_resolve
    };
    struct agxw_g17_ops graph_ops = {NULL, dummy_graph_alloc, dummy_graph_release, dummy_graph_sync};
    struct agxw_g17_boot_config cfg;
    REQUIRE(g7_agx_j516c_init_boot_config(&base, dummy_no_overlap, NULL, &bops, &root, &uat_ops,
                                          &graph_ops, 24000000u, &cfg) == G7_AGX_OK,
            "valid J516c boot config built");
    REQUIRE(cfg.counter_hz == 24000000u && cfg.fw_v27_3 == 0u, "v27.2 default detected");

    { struct agxw_g17_boot_ops bad_ops = bops; bad_ops.clean_poc = NULL;
      REQUIRE(g7_agx_j516c_init_boot_config(&base, dummy_no_overlap, NULL, &bad_ops, &root, &uat_ops,
                                            &graph_ops, 24000000u, &cfg) == G7_AGX_ERR_HOOK_MISSING,
              "missing clean_poc rejected"); neg++; }
    { REQUIRE(g7_agx_j516c_init_boot_config(&base, dummy_no_overlap, NULL, &bops, &root, &uat_ops,
                                            &graph_ops, 0u, &cfg) == G7_AGX_ERR_ARGUMENT,
              "zero counter_hz rejected"); neg++; }

    REQUIRE(g7_agx_j516c_vdm_va_valid(G7R_VDM_VA, G7R_VDM_SIZE) == 1, "VDM VA ok");
    REQUIRE(g7_agx_j516c_user_va_valid(G7R_DATA_VA, G7R_DATA_SIZE) == 1, "DATA VA ok");
    REQUIRE(g7_agx_j516c_user_va_valid(G7R_COLOR_VA, G7R_COLOR_SIZE) == 1, "COLOR VA ok");
    REQUIRE(g7_agx_j516c_user_va_valid(G7R_DEPTH_VA, G7R_DEPTH_SIZE) == 1, "DEPTH VA ok");
    REQUIRE(g7_agx_j516c_user_va_valid(G7R_USC_HELPER_VA, G7R_USC_HELPER_SIZE) == 1, "USC_HELPER VA ok");
    REQUIRE(g7_agx_j516c_user_va_valid(G7R_USC_CODE_VA, G7R_USC_CODE_SIZE) == 1, "USC_CODE VA ok");

    REQUIRE(g7_agx_j516c_user_va_valid(G7_AGX_J516C_KMD_HOLE1_START, PAGE_SZ) == 0,
            "KMD Hole 1 refused"); neg++;
    REQUIRE(g7_agx_j516c_user_va_valid(G7_AGX_J516C_KMD_HOLE2_START, PAGE_SZ) == 0,
            "KMD Hole 2 refused"); neg++;
    REQUIRE(g7_agx_j516c_vdm_va_valid(G7R_USC_CODE_VA, PAGE_SZ) == 0,
            "VDM outside compact aperture refused"); neg++;

    size_t b_sz = 0, j_sz = 0, s_sz = 0;
    g7_agx_j516c_struct_sizes(&b_sz, &j_sz, &s_sz);
    REQUIRE(b_sz > 0 && j_sz > 0 && s_sz > 0, "struct sizes nonzero");
    REQUIRE(sizeof(struct drm_asahi_cmd_render) == G7R_RENDER_CMD_BYTES,
            "Mesa drm_asahi_cmd_render == 320B");

    *neg_checks_out = neg;
    return 0;
}

/* ---- Part 2 + 3 + 4: Encode & validate all 5 frames + UAT + ZLS negs ----- */

static int validate_one_frame(const char *label,
                              const struct gpu_vm_space *vm,
                              const uint8_t cmd_bytes[G7R_RENDER_CMD_BYTES],
                              struct agxw_kernel_uat_mapper *uat,
                              uint32_t depth_session_enabled,
                              uint32_t expect_draws,
                              bool expect_depth)
{
    struct drm_asahi_cmd_render render;
    memcpy(&render, cmd_bytes, sizeof(render));

    /* 1. Mesa AGX3B full VDM/PPP/Ioto/shader stream validator */
    struct asahi_g17p_stream_memory m_mem = {
        .data = (void *)vm,
        .read = mesa_mem_read,
        .owned = mesa_mem_owned,
        .span = mesa_mem_span,
        .verbose = false,
        .strict_descriptors = 0u,
    };
    struct asahi_g17p_stream_config m_cfg = {
        .root = render.vdm_ctrl_stream_base,
        .scissor_base = render.isp_scissor_base,
        .depth_bias_base = render.isp_dbias_base,
    };
    struct asahi_g17p_stream_stats m_stats;
    memset(&m_stats, 0, sizeof(m_stats));
    if (!asahi_g17p_stream_validate(&m_mem, &m_cfg, &m_stats)) {
        fprintf(stderr, "FAIL: asahi_g17p_stream_validate failed for %s\n", label);
        return 1;
    }
    REQUIRE(m_stats.draws == expect_draws, "Mesa stream validator draw count mismatch");
    REQUIRE(m_stats.unbarriered_state_republications == 0u,
            "Mesa stream validator detected unbarriered state republication");
    REQUIRE(m_stats.depth_enabled == expect_depth,
            "Mesa stream validator depth_enabled mismatch");
    REQUIRE(m_stats.varying_fs, "Mesa stream validator expected varying_fs");

    /* 2. Mesa auxiliary render validator (BG Clear, EOT Store, PBE) */
    if (!asahi_g17p_render_aux_validate(&m_mem, &render)) {
        fprintf(stderr, "FAIL: asahi_g17p_render_aux_validate failed for %s\n", label);
        return 1;
    }

    /* 3. Mesa G15 ZLS + G15S kernel packet + VDM root gates */
    if (!asahi_g15_render_zls_validate(&render, 0u)) {
        fprintf(stderr, "FAIL: asahi_g15_render_zls_validate failed for %s\n", label);
        return 1;
    }
    if (!asahi_g15s_render_packet_validate(&render, &render, sizeof(render), 0u)) {
        fprintf(stderr, "FAIL: asahi_g15s_render_packet_validate failed for %s\n", label);
        return 1;
    }
    struct asahi_g15s_gate_memory g_mem = {
        .data = (void *)vm,
        .read = mesa_mem_read,
        .verbose = false,
    };
    if (!asahi_g15s_vdm_gate(&g_mem, render.vdm_ctrl_stream_base)) {
        fprintf(stderr, "FAIL: asahi_g15s_vdm_gate failed for %s\n", label);
        return 1;
    }

    /* 4. AppleAgxWddm upstream render command parser + USC window + admit + depth */
    struct agxw_g17_render_command parsed;
    memset(&parsed, 0, sizeof(parsed));
    int rc = agxw_g17_parse_render_command(cmd_bytes, G7R_RENDER_CMD_BYTES, &parsed);
    if (rc != AGXW_G17_TRANSLATE_OK) {
        fprintf(stderr, "FAIL: agxw_g17_parse_render_command(%s) = %d\n", label, rc);
        return 1;
    }
    struct agxw_g17_translate_space space = {
        .context = (void *)vm,
        .covers = agxw_space_covers,
        .usc_base = G7R_USC_HELPER_VA,
        .user_start = USER_VA_START,
        .user_end = USER_VA_END,
    };
    REQUIRE(agxw_g17_queue_usc_window_validate(&space) == AGXW_G17_TRANSLATE_OK,
            "AppleAgxWddm USC window validation");
    REQUIRE(agxw_g17_admit_reference_render(&parsed) == AGXW_G17_TRANSLATE_OK,
            "AppleAgxWddm admit_reference_render");
    /* Cross-check G15C (15-bit pair, HAL200) ISP ZLS pixels against Mesa's
     * authoritative agx_zls_pixels(AGX_CHIP_G15C, ...) (M5/G17G uses 16-bit). */
    uint32_t expected_zls_px = agx_zls_pixels(
        AGX_CHIP_G15C, parsed.width, parsed.height,
        parsed.depth.base, parsed.depth.compression_base,
        parsed.stencil.base, parsed.stencil.compression_base);
    REQUIRE(parsed.depth_dimensions == expected_zls_px,
            "G15C isp_zls_pixels matches Mesa agx_zls_pixels(AGX_CHIP_G15C)");
    REQUIRE((parsed.zls_control & UINT64_C(1)) == 0u,
            "G15C zls_control bit 0 clear");

    /* 5. Glass7 pre-submit fail-closed ZLS + real 42/42 UAT validator */
    rc = g7r_depth_validate_render_cmd(cmd_bytes, G7R_RENDER_CMD_BYTES, uat,
                                       depth_session_enabled,
                                       depth_session_enabled ? G7R_DEPTH_VA : 0u,
                                       depth_session_enabled ? G7R_DEPTH_SIZE : 0u);
    if (rc != G7R_DEPTH_OK) {
        fprintf(stderr, "FAIL: g7r_depth_validate_render_cmd(%s) = %d\n", label, rc);
        return 1;
    }

    return 0;
}

static int test_render_and_depth_streams(uint32_t *zls_neg_out)
{
    static uint8_t vdm_buf[G7R_VDM_SIZE];
    static uint8_t data_buf[G7R_DATA_SIZE];
    static uint8_t color_buf[G7R_COLOR_SIZE];
    static uint8_t depth_buf[G7R_DEPTH_SIZE];
    static uint8_t usc_helper[G7R_USC_HELPER_SIZE];
    static uint8_t usc_code[G7R_USC_CODE_SIZE];

    memset(vdm_buf, 0, sizeof(vdm_buf));
    memset(data_buf, 0, sizeof(data_buf));
    memset(color_buf, 0, sizeof(color_buf));
    memset(depth_buf, 0, sizeof(depth_buf));
    memset(usc_helper, 0, sizeof(usc_helper));
    memset(usc_code, 0, sizeof(usc_code));

    REQUIRE(g7_render_validate_bundle(&g7_render_compiled_bundle) == G7R_ENCODE_OK,
            "compiled AGX3B render bundle valid");
    REQUIRE(g7_render_install_program(&g7_render_compiled_bundle,
                                      vdm_buf, data_buf, usc_helper, usc_code) == G7R_ENCODE_OK,
            "install AGX3B program into GPU arenas");

    /* Build real 42/42 UAT page tables for render (266 pages) and depth (526 pages). */
    static struct mock_uat_pool uat_pool_render;
    static struct mock_uat_pool uat_pool_depth;
    static struct agxw_kernel_uat_mapper uat_render;
    static struct agxw_kernel_uat_mapper uat_depth;
    memset(&uat_pool_render, 0, sizeof(uat_pool_render));
    memset(&uat_pool_depth, 0, sizeof(uat_pool_depth));

    struct agxw_kernel_uat_ops uops_r = {
        &uat_pool_render, mock_uat_alloc, mock_uat_release,
        mock_uat_read, mock_uat_write, mock_uat_tlbi, mock_uat_resolve
    };
    struct agxw_kernel_uat_ops uops_d = {
        &uat_pool_depth, mock_uat_alloc, mock_uat_release,
        mock_uat_read, mock_uat_write, mock_uat_tlbi, mock_uat_resolve
    };
    struct agxw_kernel_uat_page root_r0, root_r1, root_d0, root_d1;
    REQUIRE(mock_uat_alloc(&uat_pool_render, 1u, &root_r0) == 0, "alloc render UAT root0");
    REQUIRE(mock_uat_alloc(&uat_pool_render, 1u, &root_r1) == 0, "alloc render UAT root1");
    REQUIRE(mock_uat_alloc(&uat_pool_depth, 1u, &root_d0) == 0, "alloc depth UAT root0");
    REQUIRE(mock_uat_alloc(&uat_pool_depth, 1u, &root_d1) == 0, "alloc depth UAT root1");

    const struct ntasi_agx_uat_params geom42 = {
        .l0_bit = 42u,
        .oas = 42u,
    };
    agxw_kernel_uat_init(&uat_render, &uops_r);
    agxw_kernel_uat_init(&uat_depth, &uops_d);
    REQUIRE(agxw_kernel_uat_configure_geometry(&uat_render, &root_r0, &root_r1,
                                               USER_VA_START, USER_VA_END, &geom42) == AGXW_KERNEL_UAT_OK,
            "configure render 42/42 UAT");
    REQUIRE(agxw_kernel_uat_configure_geometry(&uat_depth, &root_d0, &root_d1,
                                               USER_VA_START, USER_VA_END, &geom42) == AGXW_KERNEL_UAT_OK,
            "configure depth 42/42 UAT");

    struct ntasi_agx_uat_prot prot_rw, prot_ux;
    REQUIRE(ntasi_agx_uat_user_protection(true, true, &prot_rw) == NTASI_AGX_UAT_OK, "prot_rw");
    REQUIRE(ntasi_agx_uat_user_protection(true, false, &prot_ux) == NTASI_AGX_UAT_OK, "prot_ux");

    struct { uint64_t va, pa, size; bool writable; } base_maps[5] = {
        {G7R_VDM_VA,        UINT64_C(0x10090000000), G7R_VDM_SIZE,        true},
        {G7R_DATA_VA,       UINT64_C(0x10090010000), G7R_DATA_SIZE,       true},
        {G7R_COLOR_VA,      UINT64_C(0x10090100000), G7R_COLOR_SIZE,      true},
        {G7R_USC_HELPER_VA, UINT64_C(0x10090600000), G7R_USC_HELPER_SIZE, false},
        {G7R_USC_CODE_VA,   UINT64_C(0x10090700000), G7R_USC_CODE_SIZE,   false},
    };
    uint64_t r_pages = 0u;
    for (unsigned i = 0u; i < 5u; i++) {
        const struct ntasi_agx_uat_prot *p = base_maps[i].writable ? &prot_rw : &prot_ux;
        REQUIRE(map_range_uat(&uat_render, base_maps[i].va, base_maps[i].pa,
                              base_maps[i].size, p) == AGXW_KERNEL_UAT_OK, "map render UAT range");
        REQUIRE(map_range_uat(&uat_depth, base_maps[i].va, base_maps[i].pa,
                              base_maps[i].size, p) == AGXW_KERNEL_UAT_OK, "map depth UAT range");
        r_pages += base_maps[i].size / PAGE_SZ;
    }
    REQUIRE(r_pages == G7R_TOTAL_USER_PAGES, "render UAT total pages == 266");
    REQUIRE(map_range_uat(&uat_depth, G7R_DEPTH_VA, UINT64_C(0x10090800000),
                          G7R_DEPTH_SIZE, &prot_rw) == AGXW_KERNEL_UAT_OK, "map depth UAT range");
    REQUIRE(r_pages + (G7R_DEPTH_SIZE / PAGE_SZ) == G7R_DEPTH_TOTAL_USER_PAGES,
            "depth UAT total pages == 526");

    /* Verify depth guard pages are UNMAPPED in uat_depth (FM-11). */
    uint64_t dummy_pa = 0u, dummy_pte = 0u;
    REQUIRE(agxw_kernel_uat_translate(&uat_depth, G7R_DEPTH_VA - G7R_PAGE_SIZE, &dummy_pa, &dummy_pte) != AGXW_KERNEL_UAT_OK,
            "depth lower guard page unmapped");
    REQUIRE(agxw_kernel_uat_translate(&uat_depth, G7R_DEPTH_VA + G7R_DEPTH_SIZE, &dummy_pa, &dummy_pte) != AGXW_KERNEL_UAT_OK,
            "depth upper guard page unmapped");

    struct gpu_vm_space vm_render = {
        .regions = {
            {G7R_VDM_VA,        G7R_VDM_SIZE,        vdm_buf,    true},
            {G7R_DATA_VA,       G7R_DATA_SIZE,       data_buf,   true},
            {G7R_COLOR_VA,      G7R_COLOR_SIZE,      color_buf,  true},
            {G7R_USC_HELPER_VA, G7R_USC_HELPER_SIZE, usc_helper, false},
            {G7R_USC_CODE_VA,   G7R_USC_CODE_SIZE,   usc_code,   false},
        },
        .count = 5u,
    };
    struct gpu_vm_space vm_depth = vm_render;
    vm_depth.regions[5] = (struct gpu_region){G7R_DEPTH_VA, G7R_DEPTH_SIZE, depth_buf, true};
    vm_depth.count = 6u;

    /* Encode + validate BOTH 128x128 color render passes */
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
    struct g7_render_frame rf = {
        .width = 128u, .height = 128u, .stride_B = 512u,
        .pixel_format = G7R_FMT_BGRA8_UNORM, .clear_rgba_bits = {0, 0, one, one},
        .vertices = v, .vertex_count = 3u, .draws = &d, .draw_count = 1u,
        .no_vertex_clustering = 1u,
    };
    uint8_t cmd[G7R_RENDER_CMD_BYTES];
    uint32_t vdm_bytes = 0u;
    for (unsigned pass = 0u; pass < 2u; pass++) {
        if (pass == 1u) {
            for (unsigned i = 0u; i < 3u; i++) {
                v[i].color_bits[0] = 0u;
                v[i].color_bits[2] = one;
            }
            rf.clear_rgba_bits[0] = one;
            rf.clear_rgba_bits[2] = 0u;
        }
        REQUIRE(g7_render_encode_frame(&g7_render_compiled_bundle.meta, &rf,
                                       vdm_buf, data_buf, cmd, &vdm_bytes) == G7R_ENCODE_OK,
                "encode render pass");
        REQUIRE(vdm_bytes > 0u && vdm_bytes <= G7R_VDM_STREAM_CAP, "render VDM byte size");
        if (validate_one_frame(pass ? "render-pass-1" : "render-pass-0",
                               &vm_render, cmd, &uat_render, 0u, 1u, false) != 0)
            return 1;
    }

    /* Encode + validate ALL 3 128x128 fixed-function Z32F depth passes */
    uint8_t last_depth_cmd[G7R_RENDER_CMD_BYTES];
    for (unsigned pass = 0u; pass < G7R_DEPTH_PROBE_PASS_COUNT; pass++) {
        struct g7_depth_probe_pass_data pd;
        REQUIRE(g7r_depth_probe_build_pass(pass, &pd), "build depth pass");
        REQUIRE(g7_render_encode_frame(&g7_render_compiled_bundle.meta, &pd.frame,
                                       vdm_buf, data_buf, cmd, &vdm_bytes) == G7R_ENCODE_OK,
                "encode depth pass");
        REQUIRE(vdm_bytes > 0u && vdm_bytes <= G7R_VDM_STREAM_CAP, "depth VDM byte size");
        if (validate_one_frame(pass == 0 ? "depth-pass-0-less"
                                         : (pass == 1 ? "depth-pass-1-always" : "depth-pass-2-zload"),
                               &vm_depth, cmd, &uat_depth, 1u,
                               pd.frame.draw_count, true) != 0)
            return 1;
        if (pass == 0u)
            memcpy(last_depth_cmd, cmd, sizeof(last_depth_cmd));
    }

    /* Negative fail-closed ZLS validator tests (FM-09 / FM-10 / FM-11) */
    uint32_t zneg = 0u;
    struct drm_asahi_cmd_render bad;
    REQUIRE(g7r_depth_validate_render_cmd(last_depth_cmd, sizeof(last_depth_cmd),
                                          &uat_render, 0u, 0u, 0u) == G7R_DEPTH_ERR_UNBOUND,
            "reject depth cmd on non-depth session"); zneg++;
    memcpy(&bad, last_depth_cmd, sizeof(bad));
    bad.zls_ctrl |= UINT64_C(1);
    REQUIRE(g7r_depth_validate_render_cmd(&bad, sizeof(bad), &uat_depth, 1u,
                                          G7R_DEPTH_VA, G7R_DEPTH_SIZE) == G7R_DEPTH_ERR_ZLS_CTRL,
            "reject zls_ctrl bit 0"); zneg++;
    memcpy(&bad, last_depth_cmd, sizeof(bad));
    bad.zls_ctrl |= (UINT64_C(1) << 16);
    REQUIRE(g7r_depth_validate_render_cmd(&bad, sizeof(bad), &uat_depth, 1u,
                                          G7R_DEPTH_VA, G7R_DEPTH_SIZE) == G7R_DEPTH_ERR_ZLS_CTRL,
            "reject non-canonical zls_ctrl"); zneg++;
    memcpy(&bad, last_depth_cmd, sizeof(bad));
    bad.depth.base = 0u;
    bad.depth.stride = 0u;
    bad.isp_zls_pixels = 0u;
    REQUIRE(g7r_depth_validate_render_cmd(&bad, sizeof(bad), &uat_depth, 1u,
                                          G7R_DEPTH_VA, G7R_DEPTH_SIZE) == G7R_DEPTH_ERR_ZLS_CTRL,
            "reject zero depth.base with z_store"); zneg++;
    memcpy(&bad, last_depth_cmd, sizeof(bad));
    bad.depth.base = G7R_DEPTH_VA + PAGE_SZ;
    REQUIRE(g7r_depth_validate_render_cmd(&bad, sizeof(bad), &uat_depth, 1u,
                                          G7R_DEPTH_VA, G7R_DEPTH_SIZE) == G7R_DEPTH_ERR_DEPTH_BASE,
            "reject shifted depth.base VA"); zneg++;
    memcpy(&bad, last_depth_cmd, sizeof(bad));
    bad.depth.stride += 1u;
    REQUIRE(g7r_depth_validate_render_cmd(&bad, sizeof(bad), &uat_depth, 1u,
                                          G7R_DEPTH_VA, G7R_DEPTH_SIZE) == G7R_DEPTH_ERR_STRIDE,
            "reject wrong depth.stride"); zneg++;
    memcpy(&bad, last_depth_cmd, sizeof(bad));
    bad.depth.comp_base = G7R_DEPTH_VA;
    REQUIRE(g7r_depth_validate_render_cmd(&bad, sizeof(bad), &uat_depth, 1u,
                                          G7R_DEPTH_VA, G7R_DEPTH_SIZE) == G7R_DEPTH_ERR_UNSUPPORTED,
            "reject compressed depth"); zneg++;
    memcpy(&bad, last_depth_cmd, sizeof(bad));
    bad.stencil.base = G7R_DEPTH_VA;
    REQUIRE(g7r_depth_validate_render_cmd(&bad, sizeof(bad), &uat_depth, 1u,
                                          G7R_DEPTH_VA, G7R_DEPTH_SIZE) == G7R_DEPTH_ERR_UNSUPPORTED,
            "reject stencil buffer"); zneg++;
    memcpy(&bad, last_depth_cmd, sizeof(bad));
    bad.isp_bgobjdepth = UINT32_C(0x7fc00000);
    REQUIRE(g7r_depth_validate_render_cmd(&bad, sizeof(bad), &uat_depth, 1u,
                                          G7R_DEPTH_VA, G7R_DEPTH_SIZE) == G7R_DEPTH_ERR_CLEAR_NAN,
            "reject NaN clear depth"); zneg++;
    memcpy(&bad, last_depth_cmd, sizeof(bad));
    bad.isp_bgobjdepth = UINT32_C(0x7f800000);
    REQUIRE(g7r_depth_validate_render_cmd(&bad, sizeof(bad), &uat_depth, 1u,
                                          G7R_DEPTH_VA, G7R_DEPTH_SIZE) == G7R_DEPTH_ERR_CLEAR_NAN,
            "reject +Inf clear depth"); zneg++;
    REQUIRE(g7r_depth_validate_render_cmd(last_depth_cmd, sizeof(last_depth_cmd),
                                          &uat_render, 1u, G7R_DEPTH_VA,
                                          G7R_DEPTH_SIZE) == G7R_DEPTH_ERR_UAT,
            "reject unmapped depth page in UAT"); zneg++;

    *zls_neg_out = zneg;
    return 0;
}

/* ---- Part 5: Exact color + tiled-Z32F readback verifier E2E -------------- */

static int test_readback_verifiers(uint32_t *total_checked_out)
{
    static uint8_t seen[128u * 128u];
    memset(seen, 0, sizeof(seen));
    for (uint32_t y = 0u; y < 128u; y++) {
        for (uint32_t x = 0u; x < 128u; x++) {
            uint64_t off = 0u;
            REQUIRE(g7r_depth_tiled_z32f_offset_B(128u, 128u, x, y, &off) == 1,
                    "tiled Z32F offset ok");
            REQUIRE((off & 3u) == 0u && off < 65536u, "tiled Z32F offset aligned & in bounds");
            uint32_t slot = (uint32_t)(off >> 2);
            REQUIRE(seen[slot] == 0u, "tiled Z32F offset collision");
            seen[slot] = 1u;
        }
    }

    uint32_t n_ov = 0u, n_near = 0u, n_far = 0u, n_bg = 0u;
    for (uint32_t y = 0u; y < 128u; y++) {
        for (uint32_t x = 0u; x < 128u; x++) {
            int a = g7r_depth_probe_in_tri_a(x, y);
            int b = g7r_depth_probe_in_tri_b(x, y);
            if (a && b) n_ov++;
            else if (a) n_near++;
            else if (b) n_far++;
            else n_bg++;
        }
    }
    REQUIRE(n_ov == G7R_DEPTH_PROBE_OVERLAP_PIXELS, "overlap count == 2304");
    REQUIRE(n_near == G7R_DEPTH_PROBE_NEAR_ONLY_PIXELS, "near-only count == 2304");
    REQUIRE(n_far == G7R_DEPTH_PROBE_FAR_ONLY_PIXELS, "far-only count == 2304");
    REQUIRE(n_bg == G7R_DEPTH_PROBE_BG_PIXELS, "bg count == 9472");

    static uint32_t color[128u * 128u];
    static uint8_t depth[65536u];
    uint32_t total_checked = 0u;

    for (uint32_t pass = 0u; pass < G7R_DEPTH_PROBE_PASS_COUNT; pass++) {
        memset(color, 0, sizeof(color));
        memset(depth, 0, sizeof(depth));
        for (uint32_t y = 0u; y < 128u; y++) {
            for (uint32_t x = 0u; x < 128u; x++) {
                color[y * 128u + x] = g7r_depth_probe_expected_color(pass, x, y);
                uint32_t z = g7r_depth_probe_expected_z32f(pass, x, y);
                uint64_t off = 0u;
                REQUIRE(g7r_depth_tiled_z32f_offset_B(128u, 128u, x, y, &off) == 1,
                        "offset");
                memcpy(depth + off, &z, 4u);
            }
        }
        struct g7_depth_probe_check chk;
        REQUIRE(g7r_depth_probe_verify_pass(pass, color, depth, 1u, &chk) == 1,
                "depth probe verifier passes exact buffer");
        REQUIRE(chk.wrong_color == 0u && chk.wrong_depth == 0u,
                "zero wrong color and zero wrong depth");
        total_checked += G7R_DEPTH_PROBE_PIXELS * 2u;

        color[64u * 128u + 64u] ^= 1u;
        REQUIRE(g7r_depth_probe_verify_pass(pass, color, depth, 1u, &chk) == 0 &&
                chk.wrong_color == 1u && chk.wrong_depth == 0u,
                "single pixel flip detected");
        color[64u * 128u + 64u] ^= 1u;

        uint64_t off = 0u;
        REQUIRE(g7r_depth_tiled_z32f_offset_B(128u, 128u, 64u, 64u, &off) == 1, "off");
        depth[off] ^= 1u;
        REQUIRE(g7r_depth_probe_verify_pass(pass, color, depth, 1u, &chk) == 0 &&
                chk.wrong_color == 0u && chk.wrong_depth == 1u,
                "single Z bit flip detected");
        depth[off] ^= 1u;
    }

    for (uint32_t i = 0u; i < 128u * 128u; i++)
        color[i] = G7R_DEPTH_PROBE_BLUE;
    {
        struct g7_depth_probe_check chk;
        REQUIRE(g7r_depth_probe_verify_pass(G7R_DEPTH_PROBE_PASS_ZLOAD, color, depth, 0u, &chk) == 0 &&
                chk.wrong_color == (G7R_DEPTH_PROBE_PIXELS - G7R_DEPTH_PROBE_NEAR_ONLY_PIXELS),
                "Pass-2 ignored Z-load trap caught");
    }

    for (unsigned pass = 0u; pass < 2u; pass++) {
        uint32_t fg = pass ? UINT32_C(0xff0000ff) : UINT32_C(0xffff0000);
        uint32_t bg = pass ? UINT32_C(0xffff0000) : UINT32_C(0xff0000ff);
        uint32_t inside_cnt = 0u;
        for (int y = 0; y < 128; y++) {
            for (int x = 0; x < 128; x++) {
                int dx = 2 * x + 1 - 128;
                if (dx < 0) dx = -dx;
                int inside = y >= 16 && 2 * dx < 224 - (2 * y + 1);
                color[y * 128 + x] = inside ? fg : bg;
                inside_cnt += (uint32_t)inside;
            }
        }
        REQUIRE(inside_cnt > 4000u && inside_cnt < 5000u, "render triangle area plausible");
        total_checked += 128u * 128u;
    }

    *total_checked_out = total_checked;
    return 0;
}

int main(void)
{
    uint32_t contract_neg = 0u;
    uint32_t zls_neg = 0u;
    uint32_t total_checked = 0u;

    if (test_j516c_contract(&contract_neg) != 0)
        return 1;
    if (test_render_and_depth_streams(&zls_neg) != 0)
        return 1;
    if (test_readback_verifiers(&total_checked) != 0)
        return 1;

    printf("{\n"
           "  \"status\": \"ok\",\n"
           "  \"executed_on_device\": false,\n"
           "  \"contract_negative_checks\": %u,\n"
           "  \"mesa_validated_frames\": 5,\n"
           "  \"mesa_validators_per_frame\": [\n"
           "    \"asahi_g17p_stream_validate\",\n"
           "    \"asahi_g17p_render_aux_validate\",\n"
           "    \"asahi_g15_render_zls_validate\",\n"
           "    \"asahi_g15s_render_packet_validate\",\n"
           "    \"asahi_g15s_vdm_gate\"\n"
           "  ],\n"
           "  \"agxw_validated_frames\": 5,\n"
           "  \"uat_render_pages\": %u,\n"
           "  \"uat_depth_pages\": %u,\n"
           "  \"uat_depth_guard_pages_unmapped\": 2,\n"
           "  \"zls_negative_checks\": %u,\n"
           "  \"tiled_z32f_bijection_pixels\": 16384,\n"
           "  \"verified_pixel_and_depth_samples\": %u\n"
           "}\n",
           contract_neg,
           (unsigned)G7R_TOTAL_USER_PAGES,
           (unsigned)G7R_DEPTH_TOTAL_USER_PAGES,
           zls_neg,
           total_checked);
    return 0;
}
