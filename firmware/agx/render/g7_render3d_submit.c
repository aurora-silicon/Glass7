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
#include "g7_render3d_bridge_api.h"
#include "g7_agx_shared_job.h"

#if defined(G7_3D_HAS_SHADER_BUNDLE) && (G7_3D_HAS_SHADER_BUNDLE != 0)
#define G73D_USE_SHADER_BUNDLE 1
#include "g7_render3d_shaders.h"
#else
#define G73D_USE_SHADER_BUNDLE 0
#endif
#if defined(G7_3D_HAS_RUNTIME_SHADER) && (G7_3D_HAS_RUNTIME_SHADER != 0)
#define G73D_USE_RUNTIME_SHADER 1
#include "g7_3d_agx_shader.h"
#else
#define G73D_USE_RUNTIME_SHADER 0
#endif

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

/* Private internal scratch resource kind/IDs (disjoint from guest G7_3D_RES_KIND_*) */
#define G73D_RES_KIND_INTERNAL   0x10u
#define G73D_RES_ID_TRIFAN_IB    UINT32_C(0xFFFFF001)
#define G73D_RES_ID_PCLEAR_VB    UINT32_C(0xFFFFF002)
#define G73D_TRIFAN_IB_CAP_BYTES (256u * 1024u) /* 16 pages (65536 U32 indices) */
#define G73D_PCLEAR_VB_CAP_BYTES G7_3D_PAGE_SIZE
/* USC arena (2 MiB @ G7_3D_USC_CODE_VA):
 *   [0x000000..0x054000): 21 built-in Mesa shaders at exact canonical_usc_off
 *   [0x054000..0x080000): external g7_render3d_register_shader() bump arena
 *   [0x080000..0x100000): 64-entry SHA-256 LRU runtime SM 2.0 cache (64 x 8 KiB) */
#define G73D_USC_BUILTIN_END      UINT32_C(0x00054000)
#define G73D_USC_PINNED_LIMIT     UINT32_C(0x00080000)
#define G73D_RUNTIME_USC_BASE     UINT32_C(0x00080000)
#define G73D_RUNTIME_USC_SLOT_B   UINT32_C(0x00002000) /* 8 KiB per cached container */
#define G73D_RUNTIME_USC_BYTES    (G7_3D_MAX_RUNTIME_SHADERS * G73D_RUNTIME_USC_SLOT_B)
/* IOTO arena (256 KiB @ G7_3D_IOTO_VA = 256 x 1 KiB slots):
 *   slots   0..  3 [0x00000..0x01000): pass BG_CLEAR/EOT/BG_LOAD/PARTIAL_EOT
 *   slots   4.. 21 [0x01000..0x05800): 18 built-in graphics shaders (canonical_ioto_off)
 *   slots  22.. 63 [0x05800..0x10000): external g7_render3d_register_shader()
 *   slots  64..127 [0x10000..0x20000): 64 dedicated runtime SM 2.0 IOTO templates
 *   slots 128..255 [0x20000..0x40000): 64 draws x 2 stages per-draw patched IOTOs */
#define G73D_IOTO_BUILTIN_END_SLT 22u
#define G73D_IOTO_PINNED_LIMIT    64u
#define G73D_IOTO_RUNTIME_BASE_SLT 64u
#define G73D_IOTO_RUNTIME_BASE_OFF (G73D_IOTO_RUNTIME_BASE_SLT * G7_3D_IOTO_SLOT_BYTES)
#define G73D_IOTO_PERDRAW_BASE_SLT 128u

_Static_assert(G73D_USC_BUILTIN_END <= G73D_USC_PINNED_LIMIT &&
               G73D_USC_PINNED_LIMIT <= G73D_RUNTIME_USC_BASE &&
               G73D_RUNTIME_USC_BASE + G73D_RUNTIME_USC_BYTES <= G7_3D_USC_CODE_SIZE,
               "3D USC partitions must be non-overlapping and fit inside G7_3D_USC_CODE_SIZE");
_Static_assert(G73D_IOTO_BUILTIN_END_SLT <= G73D_IOTO_PINNED_LIMIT &&
               G73D_IOTO_PINNED_LIMIT == G73D_IOTO_RUNTIME_BASE_SLT &&
               G73D_IOTO_RUNTIME_BASE_SLT + G7_3D_MAX_RUNTIME_SHADERS <= G73D_IOTO_PERDRAW_BASE_SLT &&
               (uint64_t)(G73D_IOTO_PERDRAW_BASE_SLT + G7_3D_MAX_DRAWS_PER_PASS * 2u) *
                   G7_3D_IOTO_SLOT_BYTES <= G7_3D_IOTO_SIZE,
               "3D IOTO partitions must be non-overlapping and fit inside G7_3D_IOTO_SIZE");
#if G73D_USE_RUNTIME_SHADER
_Static_assert(G7_3D_SHADER_CACHE_ENTRIES == G7_3D_MAX_RUNTIME_SHADERS &&
               G7_3D_SHADER_CACHE_SLOT_BYTES == G73D_RUNTIME_USC_SLOT_B,
               "Runtime shader cache geometry must match 64 x 8 KiB USC slice");
#endif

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
    uint8_t  page_aligned_layers;
    uint8_t  pad_r[3];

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
    uint8_t  clear_use_rect;
    uint8_t  has_partial_clear_draw0;
    uint8_t  pad_pa;
    uint32_t clear_rect_x;
    uint32_t clear_rect_y;
    uint32_t clear_rect_w;
    uint32_t clear_rect_h;
    uint32_t clear_rect_flags;
    int      shader_slot;
    int      state_valid;
    uint8_t  cur_is_ffp;
    uint8_t  pad_ffp[3];
    G7_3D_CMD_SET_STATE cur_state;
    uint32_t cur_vs_const[G7_3D_MAX_CONST_VEC4 * 4u];
    uint32_t cur_vs_const_vec4;
    uint32_t cur_ps_const[G7_3D_MAX_CONST_VEC4 * 4u];
    uint32_t cur_ps_const_vec4;
    uint32_t draw_count;
    int      draw_shader_slots[G7_3D_MAX_DRAWS_PER_PASS];
#if G73D_USE_RUNTIME_SHADER && G73D_USE_SHADER_BUNDLE
    uint8_t  cur_rt_active;
    uint8_t  cur_rt_vs_is_bc;
    uint8_t  cur_rt_ps_is_bc;
    uint8_t  cur_rt_vs_is_ffp;
    uint32_t cur_rt_vs_words;
    uint32_t cur_rt_ps_words;
    uint32_t cur_rt_vdecl_mask;
    uint32_t cur_rt_vertex_stride;
    uint32_t cur_rt_tex_mask;
    uint8_t  cur_rt_vs_sha256[32];
    uint8_t  cur_rt_ps_sha256[32];
    const g7_r3d_shader_blob_t *cur_rt_pinned_vs;
    const g7_r3d_shader_blob_t *cur_rt_pinned_ps;
#endif
};

#if G73D_USE_RUNTIME_SHADER
struct g73d_runtime_shader_slot {
    uint8_t  in_use;
    uint8_t  pinned;
    uint8_t  pad[2];
    uint32_t vdecl_mask;
    uint32_t vertex_stride;
    uint32_t tex_mask;
    uint32_t vs_ioto_off;
    uint32_t fs_ioto_off;
    uint32_t vs_cache_slot;
    uint32_t ps_cache_slot;
    uint8_t  vs_sha256[32];
    uint8_t  ps_sha256[32];
    struct g7_render3d_shader_meta meta;
    uint8_t  vit[G7_3D_DATA_VIT_MAX_BYTES];
    uint64_t last_use_seq;
};
#endif

struct g73d_state {
    struct g7_present_vm_handles vm;
    struct agxw_g17_job_ops job_ops;
    struct g7_render3d_guest_ops guest_ops;
    struct g7_render3d_va_map va;
    const g7_agx_render3d_hal_t *hal;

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
    int      ffp_shader_slot;
    int      ffp_col_shader_slot;
    int      ffp_tex_shader_slot;
    int      partial_clear_shader_slot;
    uint8_t  pass_ioto_installed;
    uint8_t  bg_load_installed;
    uint8_t  ffp_custom_override;
    uint8_t  pad_ioto;
    uint64_t pass_bg_clear_rsrc_spec;
    uint64_t pass_bg_load_rsrc_spec;
    uint64_t pass_eot_rsrc_spec;

#if G73D_USE_RUNTIME_SHADER
    g7_3d_shader_cache_t rt_cache;
    struct g73d_runtime_shader_slot runtime_shaders[G7_3D_MAX_RUNTIME_SHADERS];
    uint64_t runtime_lru_clock;
    uint32_t rt_bc_vs_scratch[G7_3D_MAX_SHADER_BC_BYTES / 4u];
    uint32_t rt_bc_ps_scratch[G7_3D_MAX_SHADER_BC_BYTES / 4u];
    uint8_t  rt_ioto_build_tmp[G7_3D_IOTO_SLOT_BYTES];
#endif

    struct g73d_pass_accum pass;
    struct g7_render3d_draw_desc pass_draws[G7_3D_MAX_DRAWS_PER_PASS];
    uint32_t draw_vs_consts[G7_3D_MAX_DRAWS_PER_PASS][G7_3D_MAX_CONST_VEC4 * 4u];
    uint32_t draw_ps_consts[G7_3D_MAX_DRAWS_PER_PASS][G7_3D_MAX_CONST_VEC4 * 4u];
    uint8_t  cmd_scratch[G7_3D_RENDER_CMD_BYTES];
    uint8_t  ioto_patch_tmp[G7_3D_IOTO_SLOT_BYTES];
    uint8_t  ring_staging[G7_3D_RING_MAX_BYTES];
    g7_3d_ail_layout_t ail_scratch;
    uint32_t trifan_ib_used_bytes;
    uint32_t pclear_vb_used_bytes;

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
    uint8_t  faulted;    /* Alias of hard_fault: terminal GPU fault only */
    uint8_t  hard_fault; /* 1 iff terminal GPU fault (STATUS = FAULT) */
    uint8_t  soft_fault; /* 1 iff last batch soft-rejected (STATUS = IDLE | FAULT) */
    uint8_t  busy;
    uint8_t  pad_tail;
};

static struct g73d_state g_r3d;
static const struct ntasi_agx_uat_params g73d_uat_geom42 = {42u, 42u};

g7_render3d_ctx_t *g7_render3d_default_ctx(void)
{
    return &g_r3d;
}

static int err_is_hard_fault(uint32_t err)
{
    if (g_r3d.hard_fault || g_r3d.faulted)
        return 1;
    return (err == G7_3D_ERR_GPU_SUBMIT ||
            err == G7_3D_ERR_GPU_TIMEOUT ||
            err == G7_3D_ERR_GPU_FAULT) ? 1 : 0;
}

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

#if G73D_USE_RUNTIME_SHADER && G73D_USE_SHADER_BUNDLE
static void st_le16_u(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}
#endif

static void st_le32_u(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static int ioto_reloc_active(uint8_t has_reloc, uint32_t reloc_off)
{
    if (reloc_off == G7_3D_IOTO_RELOC_NONE)
        return 0;
    return (has_reloc != 0u || reloc_off != 0u) ? 1 : 0;
}

#if G73D_USE_SHADER_BUNDLE
static int sha256_is_zero(const uint8_t h[32])
{
    uint32_t i;
    uint8_t acc = 0u;
    for (i = 0u; i < 32u; ++i)
        acc |= h[i];
    return (acc == 0u) ? 1 : 0;
}
#endif

static uint16_t ld_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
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
    if (g_r3d.hal != NULL && !g_r3d.hal->needs_uat_clean) {
        agxw_boot_barrier(boot);
        return;
    }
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
    g_r3d.hard_fault = 1u;
    g_r3d.faulted = 1u;
    g_r3d.soft_fault = 0u;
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

#if G73D_USE_SHADER_BUNDLE
static void populate_shader_slot_from_blobs(struct g73d_shader_slot *slot,
                                            const uint8_t vs_sha256[32],
                                            const uint8_t ps_sha256[32],
                                            const g7_r3d_shader_blob_t *vs_b,
                                            const g7_r3d_shader_blob_t *fs_b,
                                            const uint8_t *vit,
                                            uint32_t vit_bytes,
                                            uint32_t counts_32,
                                            uint32_t counts_16,
                                            uint32_t fs_fragment_control,
                                            const uint32_t vdm_state_words[7])
{
    uint32_t w;

    memset(slot, 0, sizeof(*slot));
    slot->in_use = 1u;
    memcpy(slot->vs_sha256, vs_sha256, 32u);
    memcpy(slot->ps_sha256, ps_sha256, 32u);

    slot->meta.magic                  = G7_3D_SHADER_BUNDLE_MAGIC;
    slot->meta.version                = G7_3D_SHADER_BUNDLE_VERSION;
    slot->meta.uvs_size               = vs_b->output_count >= 4u ? vs_b->output_count : 4u;
    slot->meta.uvs_user_size          = vs_b->uvs_user_size;
    slot->meta.vs_osel                = vs_b->vs_osel;
    slot->meta.counts_32              = counts_32;
    slot->meta.counts_16              = counts_16;
    slot->meta.fs_cf_bindings         = fs_b->fs_cf_bindings;
    slot->meta.fs_reads_z             = fs_b->fs_reads_z;
    slot->meta.fs_fragment_control    = fs_fragment_control;
    slot->meta.fs_early_tests         = (fs_b->fs_flags & G7_R3D_SH_FLAG_EARLY_TESTS) ? 1u : 0u;
    slot->meta.fs_depth_layout        = 3u;
    slot->meta.fs_disable_tri_merging = (fs_b->fs_flags & G7_R3D_SH_FLAG_NO_TRI_MERGE) ? 1u : 0u;
    slot->meta.tile_sample_size_B     = 8u;
    slot->meta.tile_width_px          = 32u;
    slot->meta.tile_height_px         = 32u;
    slot->meta.samples                = 1u;
    slot->meta.vit_bytes              = vit_bytes;
    slot->meta.rodata_bytes           = vs_b->rodata_bytes;
    slot->meta.vs_ioto_bytes          = vs_b->ioto_bytes;
    slot->meta.fs_ioto_bytes          = fs_b->ioto_bytes;
    slot->meta.bg_ioto_bytes          = g7_r3d_sh_bg_clear.ioto_bytes;
    slot->meta.eot_ioto_bytes         = g7_r3d_sh_eot_store.ioto_bytes;
    slot->meta.vs_ioto_has_reloc      = vs_b->ioto_has_patch ? 1u : 0u;
    slot->meta.vs_ioto_reloc_off      = vs_b->ioto_has_patch
                                            ? vs_b->ioto_patch_off
                                            : G7_3D_IOTO_RELOC_NONE;
    slot->meta.vs_ioto_reloc_half     = vs_b->ioto_patch_half;
    slot->meta.fs_ioto_has_reloc      = fs_b->ioto_has_patch ? 1u : 0u;
    slot->meta.fs_ioto_reloc_off      = fs_b->ioto_has_patch
                                            ? fs_b->ioto_patch_off
                                            : G7_3D_IOTO_RELOC_NONE;
    slot->meta.fs_ioto_reloc_half     = fs_b->ioto_patch_half;
    slot->meta.bg_rsrc_spec           = g7_r3d_sh_bg_clear.rsrc_spec;
    slot->meta.eot_rsrc_spec          = g7_r3d_sh_eot_store.rsrc_spec;
    for (w = 0u; w < 7u; ++w)
        slot->meta.vdm_state_words[w] = vdm_state_words[w];

    slot->usc_off      = vs_b->canonical_usc_off;
    slot->usc_bytes    = vs_b->size + fs_b->size;
    slot->vs_ioto_off  = vs_b->canonical_ioto_off;
    slot->fs_ioto_off  = fs_b->canonical_ioto_off;
    slot->bg_ioto_off  = G7_3D_IOTO_BG_CLEAR_OFF;
    slot->eot_ioto_off = G7_3D_IOTO_EOT_STORE_OFF;

    if (vit != NULL && vit_bytes != 0u && vit_bytes <= G7_3D_DATA_VIT_MAX_BYTES)
        memcpy(slot->vit, vit, vit_bytes);
    if (vs_b->rodata != NULL && vs_b->rodata_bytes != 0u &&
        vs_b->rodata_bytes <= G7_3D_DATA_RODATA_MAX_BYTES)
        memcpy(slot->rodata, vs_b->rodata, vs_b->rodata_bytes);
    memcpy(slot->vs_ioto_tpl, vs_b->ioto, vs_b->ioto_bytes);
    memcpy(slot->fs_ioto_tpl, fs_b->ioto, fs_b->ioto_bytes);
}

static const uint8_t *find_pinned_bc_sha256_for_blob(const g7_r3d_shader_blob_t *blob,
                                                     uint32_t stage)
{
    uint32_t i;
    for (i = 0u; i < G7_R3D_PINNED_SHADER_COUNT; ++i) {
        if (g7_r3d_pinned_shaders[i].stage == stage &&
            g7_r3d_pinned_shaders[i].blob == blob)
            return g7_r3d_pinned_shaders[i].bc_sha256;
    }
    return blob->sha256;
}

static uint32_t install_builtin_shader_bundle(void)
{
    static const g7_r3d_shader_blob_t *const k_builtin_blobs[21] = {
        &g7_r3d_sh_bg_clear,
        &g7_r3d_sh_bg_load,
        &g7_r3d_sh_eot_store,
        &g7_r3d_sh_partial_clear_vs,
        &g7_r3d_sh_partial_clear_fs,
        &g7_r3d_sh_ffp_vs,
        &g7_r3d_sh_ffp_ps,
        &g7_r3d_sh_g7d3d_vs20,
        &g7_r3d_sh_g7d3d_ps20,
        &g7_r3d_sh_g_vs20_cube,
        &g7_r3d_sh_g_vs20_col,
        &g7_r3d_sh_g_ps20_tint,
        &g7_r3d_sh_g_vs20_tex,
        &g7_r3d_sh_g_ps20_multitex,
        &g7_r3d_sh_g_ps20_cubemap,
        &g7_r3d_sh_g_vs30_dyn,
        &g7_r3d_sh_g_ps30_dyn,
        &g7_r3d_sh_ffp_col_vs,
        &g7_r3d_sh_ffp_col_ps,
        &g7_r3d_sh_ffp_tex_vs,
        &g7_r3d_sh_ffp_tex_ps,
    };
    uint32_t i;
    uint32_t err;

    /* 1. Upload all 21 built-in Mesa AGX3B containers + IOTO templates to
     *    their canonical offsets inside G7_3D_USC_CODE_VA and G7_3D_IOTO_VA. */
    for (i = 0u; i < 21u; ++i) {
        const g7_r3d_shader_blob_t *b = k_builtin_blobs[i];
        if (b->code == NULL || b->size == 0u ||
            b->canonical_usc_off > G73D_USC_BUILTIN_END ||
            b->size > G73D_USC_BUILTIN_END - b->canonical_usc_off)
            return r3d_fail(G7_3D_ERR_ENCODE, -1);
        if (b->ioto == NULL || b->ioto_bytes == 0u ||
            b->ioto_bytes > G7_3D_IOTO_SLOT_BYTES ||
            b->canonical_ioto_off + G7_3D_IOTO_SLOT_BYTES >
                G73D_IOTO_BUILTIN_END_SLT * G7_3D_IOTO_SLOT_BYTES)
            return r3d_fail(G7_3D_ERR_ENCODE, -2);

        copy_bytes_to_dma(g_r3d.usc_code_mem.cpu + b->canonical_usc_off, b->code, b->size);
        copy_bytes_to_dma(g_r3d.ioto_mem.cpu + b->canonical_ioto_off, b->ioto, b->ioto_bytes);
    }

    /* Slot 3 (PARTIAL_EOT) shares the canonical EOT_STORE IOTO. */
    copy_bytes_to_dma(g_r3d.ioto_mem.cpu + G7_3D_IOTO_PARTIAL_EOT_OFF,
                      g7_r3d_sh_eot_store.ioto, g7_r3d_sh_eot_store.ioto_bytes);

    agxw_boot_clean_poc(g_r3d.vm.boot, g_r3d.usc_code_mem.cpu, (size_t)G73D_USC_BUILTIN_END);
    agxw_boot_clean_poc(g_r3d.vm.boot, g_r3d.ioto_mem.cpu,
                        (size_t)(G73D_IOTO_BUILTIN_END_SLT * G7_3D_IOTO_SLOT_BYTES));
    agxw_boot_barrier(g_r3d.vm.boot);

    /* Confirm DRAM visibility of built-in BG_CLEAR + FFP_VS + FFP_COL_VS containers. */
    err = verify_phys_exact(G7_3D_USC_CODE_VA + g7_r3d_sh_bg_clear.canonical_usc_off,
                            g7_r3d_sh_bg_clear.code, 32u, "g73d_builtin_bg");
    if (err != G7_3D_OK)
        return err;
    err = verify_phys_exact(G7_3D_USC_CODE_VA + g7_r3d_sh_ffp_vs.canonical_usc_off,
                            g7_r3d_sh_ffp_vs.code, 32u, "g73d_builtin_ffp");
    if (err != G7_3D_OK)
        return err;
    err = verify_phys_exact(G7_3D_USC_CODE_VA + g7_r3d_sh_ffp_col_vs.canonical_usc_off,
                            g7_r3d_sh_ffp_col_vs.code, 32u, "g73d_builtin_ffpc");
    if (err != G7_3D_OK)
        return err;

    g_r3d.pass_bg_clear_rsrc_spec = g7_r3d_sh_bg_clear.rsrc_spec;
    g_r3d.pass_bg_load_rsrc_spec  = g7_r3d_sh_bg_load.rsrc_spec;
    g_r3d.pass_eot_rsrc_spec      = g7_r3d_sh_eot_store.rsrc_spec;
    g_r3d.pass_ioto_installed     = 1u;
    g_r3d.bg_load_installed       = 1u;

    /* 2. Populate g_r3d.shaders[0..9] from Mesa-attested linked pairs:
     *    slot 0 = partial_clear, slot 1 = ffp (tex+diffuse), slots 2..7 = 6 pinned pairs,
     *    slot 8 = ffp_col (untextured 1-varying), slot 9 = ffp_tex (textured non-diffuse 1-varying). */
    for (i = 0u; i < G7_R3D_LINKED_PAIR_COUNT && i < G7_3D_MAX_PINNED_SHADERS; ++i) {
        const g7_r3d_linked_pair_t *lp = &g7_r3d_linked_pairs[i];
        const uint8_t *vs_key = find_pinned_bc_sha256_for_blob(lp->vs, 0u);
        const uint8_t *ps_key = find_pinned_bc_sha256_for_blob(lp->fs, 1u);
        populate_shader_slot_from_blobs(&g_r3d.shaders[i], vs_key, ps_key,
                                        lp->vs, lp->fs,
                                        lp->vit, lp->vit_bytes,
                                        lp->counts_32, lp->counts_16,
                                        lp->fs_fragment_control,
                                        lp->vdm_state_words);
    }

    g_r3d.partial_clear_shader_slot = 0;
    g_r3d.ffp_shader_slot           = 1;
    g_r3d.ffp_col_shader_slot       = 8;
    g_r3d.ffp_tex_shader_slot       = 9;
    g_r3d.ffp_custom_override       = 0u;
    g_r3d.usc_bump_off              = G73D_USC_BUILTIN_END;
    g_r3d.ioto_next_slot            = G73D_IOTO_BUILTIN_END_SLT;
    g_r3d.pinned_shader_count       = G7_R3D_LINKED_PAIR_COUNT;
    return G7_3D_OK;
}
#endif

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
    g_r3d.hal = g7_agx_soc_render3d_hal(vm->boot->config.chip_id
                                            ? vm->boot->config.chip_id
                                            : G7_AGX_J516C_CHIP_ID);
    g_r3d.cached_counter_hz = counter_hz(vm->boot);
    g_r3d.cached_startup_ticks = us_to_ticks(vm->boot, G7_3D_STARTUP_TIMEOUT_US);
    g_r3d.cached_normal_ticks = us_to_ticks(vm->boot, G7_3D_NORMAL_TIMEOUT_US);
    g_r3d.ioto_next_slot = 4u; /* Reserve slots 0..3 for BG_CLEAR/EOT/BG_LOAD/PARTIAL_EOT */
    g_r3d.ffp_shader_slot = -1;
    g_r3d.ffp_col_shader_slot = -1;
    g_r3d.ffp_tex_shader_slot = -1;
    g_r3d.partial_clear_shader_slot = -1;
    g_r3d.pass.color_slot = -1;
    g_r3d.pass.depth_slot = -1;
    g_r3d.pass.shader_slot = -1;

    if ((err = alloc_arena(ops, G7_3D_MEM_VDM, G7_3D_VDM_SIZE, &g_r3d.vdm_mem)) != G7_3D_OK ||
        (err = alloc_arena(ops, G7_3D_MEM_DATA, G7_3D_DATA_SIZE, &g_r3d.data_mem)) != G7_3D_OK ||
        (err = alloc_arena(ops, G7_3D_MEM_USC, G7_3D_USC_CODE_SIZE, &g_r3d.usc_code_mem)) != G7_3D_OK ||
        (err = alloc_arena(ops, G7_3D_MEM_IOTO, G7_3D_IOTO_SIZE, &g_r3d.ioto_mem)) != G7_3D_OK) {
        g_r3d.hard_fault = 1u;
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
            g_r3d.hard_fault = 1u;
            g_r3d.faulted = 1u;
            return err;
        }
    } else {
        err = alloc_arena(ops, G7_3D_MEM_RES_POOL, G7_3D_RES_POOL_SIZE, &g_r3d.pool_mem);
        if (err != G7_3D_OK) {
            g_r3d.hard_fault = 1u;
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
        g_r3d.hard_fault = 1u;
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
            g_r3d.hard_fault = 1u;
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
            g_r3d.hard_fault = 1u;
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
            g_r3d.hard_fault = 1u;
            g_r3d.faulted = 1u;
            return err;
        }
    }
    if (verified != expected_pages) {
        g_r3d.hard_fault = 1u;
        g_r3d.faulted = 1u;
        return r3d_fail(G7_3D_ERR_UAT, -1);
    }

    /* Verify unmapped guard pages (zero page + before/after every owned span). */
    if ((err = verify_unmapped_guard(G73D_ZERO_PAGE_VA)) != G7_3D_OK) {
        g_r3d.hard_fault = 1u;
        g_r3d.faulted = 1u;
        return err;
    }
    for (i = 0u; i < span_count; ++i) {
        if ((err = verify_unmapped_guard(spans[i].va - G7_3D_PAGE_SIZE)) != G7_3D_OK ||
            (err = verify_unmapped_guard(spans[i].va + spans[i].size)) != G7_3D_OK) {
            g_r3d.hard_fault = 1u;
            g_r3d.faulted = 1u;
            return err;
        }
    }

    g_r3d.verified_pages = verified;
    g_r3d.initialized = 1u;
    g_r3d.last_err = G7_3D_OK;
    g_r3d.last_upstream_status = 0;

#if G73D_USE_SHADER_BUNDLE
    /* Upload all 17 Mesa-attested built-in shaders (pass + FFP + 10 pinned). */
    err = install_builtin_shader_bundle();
    if (err != G7_3D_OK) {
        g_r3d.initialized = 0u;
        g_r3d.hard_fault = 1u;
        g_r3d.faulted = 1u;
        return err;
    }
#endif

#if G73D_USE_RUNTIME_SHADER
    /* Initialize 64-entry SHA-256 LRU SM 2.0 runtime shader cache on dedicated
     * 512 KiB USC slice G7_3D_USC_CODE_VA + 0x80000 (64 x 8 KiB slots). */
    if (g7_3d_shader_cache_init(&g_r3d.rt_cache,
                                g_r3d.usc_code_mem.cpu + G73D_RUNTIME_USC_BASE,
                                G73D_RUNTIME_USC_BYTES,
                                G73D_RUNTIME_USC_SLOT_B) != 0) {
        g_r3d.initialized = 0u;
        g_r3d.hard_fault = 1u;
        g_r3d.faulted = 1u;
        return r3d_fail(G7_3D_ERR_STATE, -1);
    }
#endif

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

static int find_first_shader_slot(void)
{
    uint32_t i;
    for (i = 0u; i < G7_3D_MAX_PINNED_SHADERS; ++i) {
        if (g_r3d.shaders[i].in_use)
            return (int)i;
    }
    return -1;
}

static int resolve_ffp_shader_slot(void)
{
    if (g_r3d.ffp_shader_slot >= 0 &&
        (uint32_t)g_r3d.ffp_shader_slot < G7_3D_MAX_PINNED_SHADERS &&
        g_r3d.shaders[g_r3d.ffp_shader_slot].in_use)
        return g_r3d.ffp_shader_slot;
    return find_first_shader_slot();
}

static uint32_t register_shader_internal(const struct g7_render3d_shader_program *prog,
                                         int *slot_idx_out)
{
    uint32_t err;
    int existing;
    int free_idx = -1;
    uint32_t i;
    uint32_t total_code_bytes;
    uint32_t usc_off, base_ioto;
    struct g73d_shader_slot *slot;

    if (!g_r3d.initialized || g_r3d.closed || g_r3d.hard_fault)
        return r3d_fail(G7_3D_ERR_STATE, 0);

    err = g7_render3d_validate_shader_program(prog);
    if (err != G7_3D_OK)
        return r3d_fail(err, 0);

    existing = find_shader_slot(prog->vs_sha256, prog->ps_sha256);
    if (existing >= 0) {
        if (slot_idx_out != NULL)
            *slot_idx_out = existing;
        return G7_3D_OK; /* Already pinned & resident */
    }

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
    if (g_r3d.usc_bump_off > G73D_USC_PINNED_LIMIT ||
        total_code_bytes > G73D_USC_PINNED_LIMIT - g_r3d.usc_bump_off)
        return r3d_fail(G7_3D_ERR_RESOURCE_EXHAUST, 0);

    /* Slots 0..3 are reserved for pass-level BG_CLEAR/EOT/BG_LOAD/PARTIAL_EOT;
     * slots 4..17 hold built-in graphics shaders; external registered shaders
     * use 2 IOTO slots each (VS, FS) inside slots 4..63 (slots 64..127 are
     * dedicated to the 64-entry runtime SM 2.0 shader cache). */
    if (g_r3d.ioto_next_slot < 4u)
        g_r3d.ioto_next_slot = 4u;
    if (g_r3d.ioto_next_slot + 2u > G73D_IOTO_PINNED_LIMIT)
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

    /* Copy VS and FS stage IOTO programs into dedicated program slots >= 4. */
    copy_bytes_to_dma(g_r3d.ioto_mem.cpu + base_ioto + 0u * G7_3D_IOTO_SLOT_BYTES,
                      prog->vs_ioto, prog->meta.vs_ioto_bytes);
    copy_bytes_to_dma(g_r3d.ioto_mem.cpu + base_ioto + 1u * G7_3D_IOTO_SLOT_BYTES,
                      prog->fs_ioto, prog->meta.fs_ioto_bytes);
    agxw_boot_clean_poc(g_r3d.vm.boot, g_r3d.ioto_mem.cpu + base_ioto,
                        (size_t)(2u * G7_3D_IOTO_SLOT_BYTES));

    /* Populate reserved pass-level slots 0..3 (BG_CLEAR/EOT/BG_LOAD/PARTIAL_EOT)
     * from the first registered shader if not yet installed. */
    if (!g_r3d.pass_ioto_installed) {
        copy_bytes_to_dma(g_r3d.ioto_mem.cpu + G7_3D_IOTO_BG_CLEAR_OFF,
                          prog->bg_ioto, prog->meta.bg_ioto_bytes);
        copy_bytes_to_dma(g_r3d.ioto_mem.cpu + G7_3D_IOTO_EOT_STORE_OFF,
                          prog->eot_ioto, prog->meta.eot_ioto_bytes);
        if (!g_r3d.bg_load_installed) {
            copy_bytes_to_dma(g_r3d.ioto_mem.cpu + G7_3D_IOTO_BG_LOAD_OFF,
                              prog->bg_ioto, prog->meta.bg_ioto_bytes);
            g_r3d.pass_bg_load_rsrc_spec = prog->meta.bg_rsrc_spec;
        }
        copy_bytes_to_dma(g_r3d.ioto_mem.cpu + G7_3D_IOTO_PARTIAL_EOT_OFF,
                          prog->eot_ioto, prog->meta.eot_ioto_bytes);
        agxw_boot_clean_poc(g_r3d.vm.boot, g_r3d.ioto_mem.cpu,
                            (size_t)(4u * G7_3D_IOTO_SLOT_BYTES));
        g_r3d.pass_bg_clear_rsrc_spec = prog->meta.bg_rsrc_spec;
        g_r3d.pass_eot_rsrc_spec      = prog->meta.eot_rsrc_spec;
        g_r3d.pass_ioto_installed     = 1u;
    }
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
    slot->bg_ioto_off  = G7_3D_IOTO_BG_CLEAR_OFF;
    slot->eot_ioto_off = G7_3D_IOTO_EOT_STORE_OFF;
    if (prog->meta.vit_bytes != 0u)
        memcpy(slot->vit, prog->vit, prog->meta.vit_bytes);
    if (prog->meta.rodata_bytes != 0u)
        memcpy(slot->rodata, prog->rodata, prog->meta.rodata_bytes);
    memcpy(slot->vs_ioto_tpl, prog->vs_ioto, prog->meta.vs_ioto_bytes);
    memcpy(slot->fs_ioto_tpl, prog->fs_ioto, prog->meta.fs_ioto_bytes);

    g_r3d.usc_bump_off += total_code_bytes;
    g_r3d.ioto_next_slot += 2u;
    g_r3d.pinned_shader_count++;
    if (slot_idx_out != NULL)
        *slot_idx_out = free_idx;
    return G7_3D_OK;
}

uint32_t g7_render3d_register_shader(const struct g7_render3d_shader_program *prog)
{
    return register_shader_internal(prog, NULL);
}

uint32_t g7_render3d_register_ffp_shader(const struct g7_render3d_shader_program *prog)
{
    int idx = -1;
    uint32_t err = register_shader_internal(prog, &idx);
    if (err == G7_3D_OK) {
        g_r3d.ffp_shader_slot = idx;
        g_r3d.ffp_custom_override = 1u;
    }
    return err;
}

uint32_t g7_render3d_register_partial_clear_shader(const struct g7_render3d_shader_program *prog)
{
    int idx = -1;
    uint32_t err = register_shader_internal(prog, &idx);
    if (err == G7_3D_OK)
        g_r3d.partial_clear_shader_slot = idx;
    return err;
}

uint32_t g7_render3d_install_bg_load_ioto(const uint8_t *bg_load_ioto,
                                          uint32_t bg_load_ioto_bytes,
                                          uint64_t bg_load_rsrc_spec)
{
    if (!g_r3d.initialized || g_r3d.closed || g_r3d.hard_fault)
        return r3d_fail(G7_3D_ERR_STATE, 0);
    if (bg_load_ioto == NULL || bg_load_ioto_bytes == 0u ||
        bg_load_ioto_bytes > G7_3D_IOTO_SLOT_BYTES || bg_load_rsrc_spec == 0u)
        return r3d_fail(G7_3D_ERR_ARGUMENT, 0);

    zero_u64_aligned(g_r3d.ioto_mem.cpu + G7_3D_IOTO_BG_LOAD_OFF, G7_3D_IOTO_SLOT_BYTES);
    copy_bytes_to_dma(g_r3d.ioto_mem.cpu + G7_3D_IOTO_BG_LOAD_OFF,
                      bg_load_ioto, bg_load_ioto_bytes);
    agxw_boot_clean_poc(g_r3d.vm.boot,
                        g_r3d.ioto_mem.cpu + G7_3D_IOTO_BG_LOAD_OFF,
                        G7_3D_IOTO_SLOT_BYTES);
    agxw_boot_barrier(g_r3d.vm.boot);
    g_r3d.pass_bg_load_rsrc_spec = bg_load_rsrc_spec;
    g_r3d.bg_load_installed = 1u;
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
        /* NEVER evict a gpu_dirty deferred RT with no backing guest GPA yet:
         * doing so would silently destroy rendered pixels. */
        if (r->res_kind == G7_3D_RES_KIND_RT && r->gpu_dirty && r->guest_gpa == 0u)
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

    /* Resolve pass-level BG/EOT shader: prefer bound pinned shader, else first pinned shader. */
    if (pa->shader_slot >= 0 &&
        pa->shader_slot < (int)G7_3D_MAX_PINNED_SHADERS &&
        g_r3d.shaders[pa->shader_slot].in_use) {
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
    {
        int rt_load_en = (color_r != NULL &&
                          (pa->color_flags & G7_3D_RT_FLAG_LOAD) != 0u) ? 1 : 0;
        int use_bg_load = (color_r != NULL &&
                           (pa->clear_use_rect != 0u ||
                            (rt_load_en && !pa->clear_color_en))) ? 1 : 0;

        pdesc.width              = pa->width;
        pdesc.height             = pa->height;
        pdesc.color_fmt          = color_r != NULL ? color_r->fmt : G7_3D_RT_FMT_NONE;
        pdesc.color_stride_B     = color_r != NULL ? color_r->gpu_pitch : 0u;
        pdesc.color_va           = color_r != NULL ? res_gpu_va(color_r) : 0u;
        pdesc.clear_color_enable = (pa->clear_color_en && !pa->clear_use_rect) ? 1u : 0u;
        pdesc.clear_color_argb   = pa->clear_color_argb;
        pdesc.rt_load_enable     = (uint32_t)use_bg_load;
        pdesc.rt_flags           = pa->color_flags;
        pdesc.no_vertex_clustering = 0u;
        pdesc.hal                = g_r3d.hal;

        if (depth_r != NULL) {
            uint64_t z_bytes = (uint64_t)depth_r->pool_page_count * G7_3D_PAGE_SIZE;
            int full_z_clear = (pa->clear_depth_en && !pa->clear_use_rect) ? 1 : 0;
            int full_s_clear = (pa->clear_stencil_en && !pa->clear_use_rect) ? 1 : 0;

            pdesc.zls.depth_va         = res_gpu_va(depth_r);
            pdesc.zls.depth_buf_bytes  = z_bytes;
            pdesc.zls.depth_load       = (!full_z_clear &&
                                          ((pa->depth_flags & G7_3D_RT_FLAG_LOAD) != 0u ||
                                           pa->clear_use_rect != 0u)) ? 1u : 0u;
            pdesc.zls.depth_store      = (pa->depth_flags & G7_3D_RT_FLAG_STORE) != 0u ? 1u : 0u;
            pdesc.zls.clear_depth_bits = full_z_clear ? pa->clear_depth_bits : G7_3D_F32_ONE;

            if (depth_r->has_stencil) {
                pdesc.zls.stencil_va        = res_stencil_gpu_va(depth_r);
                pdesc.zls.stencil_buf_bytes = (uint64_t)depth_r->stencil_page_count * G7_3D_PAGE_SIZE;
                pdesc.zls.stencil_load      = (!full_s_clear &&
                                               ((pa->depth_flags & G7_3D_RT_FLAG_LOAD) != 0u ||
                                                pa->clear_use_rect != 0u)) ? 1u : 0u;
                pdesc.zls.stencil_store     = (pa->depth_flags & G7_3D_RT_FLAG_STORE) != 0u ? 1u : 0u;
                pdesc.zls.clear_stencil     = full_s_clear ? pa->clear_stencil_u8 : 0u;
            }
        }

        if (use_bg_load) {
            pdesc.bg_ioto_va   = G7_3D_IOTO_VA + G7_3D_IOTO_BG_LOAD_OFF;
            pdesc.bg_rsrc_spec = g_r3d.pass_bg_load_rsrc_spec
                                     ? g_r3d.pass_bg_load_rsrc_spec
                                     : pass_sh->meta.bg_rsrc_spec;
        } else {
            pdesc.bg_ioto_va   = G7_3D_IOTO_VA + G7_3D_IOTO_BG_CLEAR_OFF;
            pdesc.bg_rsrc_spec = g_r3d.pass_bg_clear_rsrc_spec
                                     ? g_r3d.pass_bg_clear_rsrc_spec
                                     : pass_sh->meta.bg_rsrc_spec;
        }
        pdesc.eot_ioto_va        = G7_3D_IOTO_VA + G7_3D_IOTO_EOT_STORE_OFF;
        pdesc.eot_rsrc_spec      = g_r3d.pass_eot_rsrc_spec
                                       ? g_r3d.pass_eot_rsrc_spec
                                       : pass_sh->meta.eot_rsrc_spec;
        pdesc.tile_width_px      = pass_sh->meta.tile_width_px;
        pdesc.tile_height_px     = pass_sh->meta.tile_height_px;
        pdesc.samples            = pass_sh->meta.samples;
        pdesc.tile_sample_size_B = pass_sh->meta.tile_sample_size_B;
        pdesc.draws              = g_r3d.pass_draws;
        pdesc.draw_count         = pa->draw_count;

        /* Resolve Draw #0 shader if CLEAR_USE_RECT injected a partial-clear triangle. */
        if (pa->has_partial_clear_draw0 && pa->draw_count > 0u) {
            int pc_slot = (g_r3d.partial_clear_shader_slot >= 0 &&
                           g_r3d.shaders[g_r3d.partial_clear_shader_slot].in_use)
                              ? g_r3d.partial_clear_shader_slot
                              : (int)(pass_sh - &g_r3d.shaders[0]);
            const struct g73d_shader_slot *pc_sh = &g_r3d.shaders[pc_slot];
            g_r3d.pass_draws[0].shader       = pc_sh->meta;
            g_r3d.pass_draws[0].vs_ioto_va   = G7_3D_IOTO_VA + pc_sh->vs_ioto_off;
            g_r3d.pass_draws[0].fs_ioto_va   = G7_3D_IOTO_VA + pc_sh->fs_ioto_off;
            g_r3d.pass_draws[0].vit_override = (pc_sh->meta.vit_bytes != 0u) ? pc_sh->vit : NULL;
            pa->draw_shader_slots[0]         = pc_slot;
        }
    }

    /* Patch per-draw IOTO slots (slots 128..255) for shaders using patchable LDIMM. */
    {
        uint32_t di;
        int patched_any = 0;
        for (di = 0u; di < pa->draw_count; ++di) {
            int sidx = pa->draw_shader_slots[di];
            const struct g7_render3d_shader_meta *dm = NULL;
            const uint8_t *vs_tpl = NULL, *fs_tpl = NULL;
            uint64_t draw_data_va = g_r3d.va.data_va + G7_3D_DATA_DRAWS_BASE_OFF +
                                    (uint64_t)di * G7_3D_DRAW_DATA_STRIDE;
            if (sidx >= 0 && sidx < (int)G7_3D_MAX_PINNED_SHADERS &&
                g_r3d.shaders[sidx].in_use) {
                dm = &g_r3d.shaders[sidx].meta;
                vs_tpl = g_r3d.shaders[sidx].vs_ioto_tpl;
                fs_tpl = g_r3d.shaders[sidx].fs_ioto_tpl;
            }
#if G73D_USE_RUNTIME_SHADER
            else if (sidx >= (int)G7_3D_MAX_PINNED_SHADERS &&
                     sidx < (int)(G7_3D_MAX_PINNED_SHADERS + G7_3D_MAX_RUNTIME_SHADERS)) {
                int ridx = sidx - (int)G7_3D_MAX_PINNED_SHADERS;
                if (g_r3d.runtime_shaders[ridx].in_use) {
                    const struct g73d_runtime_shader_slot *rs = &g_r3d.runtime_shaders[ridx];
                    dm = &rs->meta;
                    vs_tpl = g_r3d.ioto_mem.cpu + rs->vs_ioto_off;
                    fs_tpl = g_r3d.ioto_mem.cpu + rs->fs_ioto_off;
                }
            }
#endif
            if (dm == NULL)
                continue;
            if (ioto_reloc_active(dm->vs_ioto_has_reloc, dm->vs_ioto_reloc_off)) {
                uint32_t dst_off = (G73D_IOTO_PERDRAW_BASE_SLT + 2u * di) * G7_3D_IOTO_SLOT_BYTES;
                memset(g_r3d.ioto_patch_tmp, 0, sizeof(g_r3d.ioto_patch_tmp));
                memcpy(g_r3d.ioto_patch_tmp, vs_tpl, dm->vs_ioto_bytes);
                g7_render3d_patch_ioto_ldimm(dm->vs_ioto_reloc_half,
                                             (uint32_t)(draw_data_va & UINT64_C(0xffffffff)),
                                             g_r3d.ioto_patch_tmp + dm->vs_ioto_reloc_off);
                g7_render3d_patch_ioto_ldimm((uint16_t)(dm->vs_ioto_reloc_half + 2u),
                                             (uint32_t)(draw_data_va >> 32),
                                             g_r3d.ioto_patch_tmp + dm->vs_ioto_reloc_off + 8u);
                copy_bytes_to_dma(g_r3d.ioto_mem.cpu + dst_off, g_r3d.ioto_patch_tmp,
                                  dm->vs_ioto_bytes);
                g_r3d.pass_draws[di].vs_ioto_va = G7_3D_IOTO_VA + dst_off;
                patched_any = 1;
            }
            if (ioto_reloc_active(dm->fs_ioto_has_reloc, dm->fs_ioto_reloc_off)) {
                uint32_t dst_off = (G73D_IOTO_PERDRAW_BASE_SLT + 2u * di + 1u) * G7_3D_IOTO_SLOT_BYTES;
                uint64_t fs_unif_va = draw_data_va + G7_3D_DRAW_RES_PAIR_OFF;
                memset(g_r3d.ioto_patch_tmp, 0, sizeof(g_r3d.ioto_patch_tmp));
                memcpy(g_r3d.ioto_patch_tmp, fs_tpl, dm->fs_ioto_bytes);
                g7_render3d_patch_ioto_ldimm(dm->fs_ioto_reloc_half,
                                             (uint32_t)(fs_unif_va & UINT64_C(0xffffffff)),
                                             g_r3d.ioto_patch_tmp + dm->fs_ioto_reloc_off);
                g7_render3d_patch_ioto_ldimm((uint16_t)(dm->fs_ioto_reloc_half + 2u),
                                             (uint32_t)(fs_unif_va >> 32),
                                             g_r3d.ioto_patch_tmp + dm->fs_ioto_reloc_off + 8u);
                copy_bytes_to_dma(g_r3d.ioto_mem.cpu + dst_off, g_r3d.ioto_patch_tmp,
                                  dm->fs_ioto_bytes);
                g_r3d.pass_draws[di].fs_ioto_va = G7_3D_IOTO_VA + dst_off;
                patched_any = 1;
            }
        }
        if (patched_any) {
            agxw_boot_clean_poc(boot,
                                g_r3d.ioto_mem.cpu + G73D_IOTO_PERDRAW_BASE_SLT * G7_3D_IOTO_SLOT_BYTES,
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
                g_r3d.hard_fault = 1u;
                g_r3d.faulted = 1u;
                g_r3d.soft_fault = 0u;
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
        uint32_t vdm_bar = (g_r3d.hal != NULL) ? g_r3d.hal->vdm_barrier_word
                                               : G7_3D_VDM_BARRIER_G15C;
        uint8_t head_want[4], term_want[4];
        uint64_t vdm_stream_va = g_r3d.va.vdm_va + G7_3D_VDM_STREAM_OFF;
        head_want[0] = (uint8_t)(vdm_bar & 0xffu);
        head_want[1] = (uint8_t)((vdm_bar >> 8) & 0xffu);
        head_want[2] = (uint8_t)((vdm_bar >> 16) & 0xffu);
        head_want[3] = (uint8_t)((vdm_bar >> 24) & 0xffu);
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
        if (st == AGXW_G17_JOB_ERR_BUSY && !job->faulted && !boot->faulted) {
            g7_agx_shared_job_release(g_r3d.vm.shared);
            return r3d_fail(G7_3D_ERR_BUSY, st);
        }
        return terminal_fault("g73d_submit_kick",
                              (job->faulted || boot->faulted) ? G7_3D_ERR_GPU_FAULT
                                                              : G7_3D_ERR_GPU_SUBMIT,
                              st, st < 0 ? st : AGXW_G17_JOB_ERR_FIRMWARE,
                              tag, 0, 0u);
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
            pa->clear_use_rect = 0u;
            pa->has_partial_clear_draw0 = 0u;
            pa->has_work = 0;
            g_r3d.trifan_ib_used_bytes = 0u;
            g_r3d.pclear_vb_used_bytes = 0u;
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

/* ---- Internal Staging Scratch & AIL Guest Stream Helper ----------------- */

static int g73d_ail_guest_read(void *ctx, uint64_t gpa, void *dst, uint32_t bytes)
{
    (void)ctx;
    return g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context, gpa, dst, bytes, 1u);
}

static uint32_t ensure_internal_scratch(uint32_t res_id, uint32_t bytes,
                                        struct g73d_resource **out_r)
{
    uint32_t need_pages = bytes_to_pages((uint64_t)bytes);
    int idx = find_resource(G73D_RES_KIND_INTERNAL, res_id);
    struct g73d_resource *r;
    uint32_t start_page = 0u;
    uint32_t err;

    if (idx < 0) {
        idx = alloc_resource_slot();
        if (idx < 0)
            return r3d_fail(G7_3D_ERR_RESOURCE_EXHAUST, 0);
        r = &g_r3d.resources[idx];
        memset(r, 0, sizeof(*r));
        r->in_use = 1u;
        r->res_kind = G73D_RES_KIND_INTERNAL;
        r->res_id = res_id;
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
        zero_u64_aligned(res_cpu_ptr(r), (uint64_t)need_pages * G7_3D_PAGE_SIZE);
    }

    r->size_bytes   = bytes;
    r->pinned       = 1u;
    r->last_use_seq = ++g_r3d.lru_clock;
    *out_r = r;
    return G7_3D_OK;
}

#if G73D_USE_SHADER_BUNDLE
static void build_linked_vit_and_vdm(uint32_t uvs_size,
                                     uint64_t vs_ioto_va,
                                     uint8_t vit_out[G7_3D_DATA_VIT_MAX_BYTES],
                                     uint32_t *vit_bytes_out,
                                     uint32_t *fs_cf_bindings_out,
                                     uint32_t *counts_32_out,
                                     uint32_t vdm_state_out[7])
{
    uint32_t uvs_user;
    uint32_t n_vec4;
    uint32_t cf_bindings;
    uint32_t k;

    if (uvs_size < 4u)
        uvs_size = 4u;
    if (uvs_size > 128u)
        uvs_size = 128u;
    uvs_user = (uvs_size - 4u) & ~3u;
    n_vec4 = uvs_user / 4u;
    if (n_vec4 > 15u)
        n_vec4 = 15u;
    uvs_user = n_vec4 * 4u;
    uvs_size = 4u + uvs_user;
    cf_bindings = 1u + n_vec4;

    memset(vit_out, 0, G7_3D_DATA_VIT_MAX_BYTES);
    vit_out[0] = (uint8_t)(1u + uvs_user);
    vit_out[1] = (uint8_t)(1u + uvs_user);
    vit_out[2] = 0u;
    vit_out[3] = 0u;
    vit_out[4] = 0x0cu; /* W at cf 0 */
    vit_out[5] = 0u;
    vit_out[6] = 0u;
    vit_out[7] = 0u;
    for (k = 0u; k < n_vec4; ++k) {
        uint32_t base = 8u + 4u * k;
        vit_out[base + 0u] = 0x1fu; /* 4 x f32 smooth varying */
        vit_out[base + 1u] = (uint8_t)(1u + 4u * k);
        vit_out[base + 2u] = (uint8_t)(1u + 4u * k);
        vit_out[base + 3u] = 0u;
    }

    *vit_bytes_out      = 4u + 4u * cf_bindings;
    *fs_cf_bindings_out = cf_bindings;
    *counts_32_out      = uvs_user;

    vdm_state_out[0] = G7_3D_VDM_STATE_UPDATE_HEADER;
    vdm_state_out[1] = 0u;
    vdm_state_out[2] = (uint32_t)((vs_ioto_va >> 38) << 22);
    vdm_state_out[3] = (uint32_t)((vs_ioto_va >> 6) & UINT64_C(0xffffffff));
    vdm_state_out[4] = (uvs_size & 0xffu) | ((uvs_size & 0xffu) << 8);
    vdm_state_out[5] = 0u;
    vdm_state_out[6] = 0u;
}

static uint32_t resolve_pinned_stage_blobs(const G7_3D_CMD_SET_SHADER *cmd,
                                           const g7_r3d_shader_blob_t **vs_out,
                                           const g7_r3d_shader_blob_t **ps_out)
{
    const g7_r3d_pinned_shader_t *pvs = NULL;
    const g7_r3d_pinned_shader_t *pps = NULL;
    const g7_r3d_shader_blob_t *vs_b = NULL;
    const g7_r3d_shader_blob_t *ps_b = NULL;

    if (!sha256_is_zero(cmd->vs_sha256)) {
        pvs = g7_r3d_find_pinned_shader(cmd->vs_sha256, 0u);
        if (pvs != NULL)
            vs_b = pvs->blob;
    }
    if (!sha256_is_zero(cmd->ps_sha256)) {
        pps = g7_r3d_find_pinned_shader(cmd->ps_sha256, 1u);
        if (pps != NULL)
            ps_b = pps->blob;
    }
    if ((cmd->flags & G7_3D_SHADER_FLAG_FFP) != 0u) {
#if G73D_USE_RUNTIME_SHADER
        /* When paired with ANY programmable PS (pinned or runtime SM 2.0),
         * leave vs_b == NULL so compile_and_bind_runtime_pair() synthesizes a
         * branchless FFP VS matching the PS's exact (v_mask, t_mask) and the
         * draw's (vertex_decl_mask, vertex_stride) — e.g. fl91_probe_cubemap's
         * XYZRHW|TEXCOORDSIZE3(0) + pinned g_ps20_cubemap. */
        if (vs_b == NULL && cmd->vs_bc_bytes == 0u &&
            ps_b == NULL && cmd->ps_bc_bytes == 0u)
            vs_b = &g7_r3d_sh_ffp_vs;
#else
        if (vs_b == NULL && cmd->vs_bc_bytes == 0u &&
            (ps_b != NULL || cmd->ps_bc_bytes == 0u))
            vs_b = &g7_r3d_sh_ffp_vs;
#endif
        if (ps_b == NULL && cmd->ps_bc_bytes == 0u)
            ps_b = (vs_b != NULL && vs_b->output_count <= 8u)
                       ? &g7_r3d_sh_ffp_col_ps
                       : &g7_r3d_sh_ffp_ps;
    }
    *vs_out = vs_b;
    *ps_out = ps_b;
    return (vs_b != NULL && ps_b != NULL) ? 1u : 0u;
}

static int cache_pinned_cross_pair(const uint8_t vs_sha256[32],
                                   const uint8_t ps_sha256[32],
                                   const g7_r3d_shader_blob_t *vs_b,
                                   const g7_r3d_shader_blob_t *ps_b)
{
    uint32_t i;
    int free_idx = -1;
    uint8_t vit[G7_3D_DATA_VIT_MAX_BYTES];
    uint32_t vit_bytes = 0u, cf_bindings = 0u, counts_32 = 0u;
    uint32_t vdm_words[7];
    uint32_t fs_fc;

    for (i = 0u; i < G7_3D_MAX_PINNED_SHADERS; ++i) {
        if (!g_r3d.shaders[i].in_use) {
            free_idx = (int)i;
            break;
        }
    }
    if (free_idx < 0)
        return -1;

    build_linked_vit_and_vdm(vs_b->output_count,
                             G7_3D_IOTO_VA + vs_b->canonical_ioto_off,
                             vit, &vit_bytes, &cf_bindings, &counts_32, vdm_words);
    fs_fc = UINT32_C(0x00000200);
    if ((ps_b->fs_flags & (G7_R3D_SH_FLAG_WRITES_MASK | G7_R3D_SH_FLAG_READS_TIB)) ==
        (G7_R3D_SH_FLAG_WRITES_MASK | G7_R3D_SH_FLAG_READS_TIB))
        fs_fc |= UINT32_C(0x60000000);
    else if ((ps_b->fs_flags & G7_R3D_SH_FLAG_WRITES_MASK) != 0u)
        fs_fc |= UINT32_C(0x40000000);
    else if ((ps_b->fs_flags & G7_R3D_SH_FLAG_READS_TIB) != 0u)
        fs_fc |= UINT32_C(0x20000000);

    populate_shader_slot_from_blobs(&g_r3d.shaders[free_idx], vs_sha256, ps_sha256,
                                    vs_b, ps_b, vit, vit_bytes, counts_32, 0u,
                                    fs_fc, vdm_words);
    g_r3d.shaders[free_idx].meta.fs_cf_bindings = cf_bindings;
    g_r3d.pinned_shader_count++;
    return free_idx;
}
#endif

#if G73D_USE_RUNTIME_SHADER && G73D_USE_SHADER_BUNDLE
/* Hardware-exact G15C HAL200 IOTO LDSHDR & SPECTPR packers (bit-verified
 * against Aurora Mesa agx_ioto_g17p_compiler_{ldshdr,spectpr}_pack). */
static void pack_g15c_ldshdr(uint64_t shader_va, uint32_t main_bytes, uint8_t out[10])
{
    static const uint16_t e4[4] = { 2u, 0u, 1u, 3u };
    uint32_t padded = (main_bytes + 63u) & ~63u;
    uint32_t fspan = padded >> 7;
    uint16_t w0, w1, w2, w3, w4;

    if (fspan > 3u)
        fspan = 3u;
    w0 = 0x0177u;
    w1 = (uint16_t)(0x002au | (uint16_t)(((shader_va >> 6) & UINT64_C(0x1ff)) << 7));
    w2 = (uint16_t)((shader_va >> 15) & UINT64_C(0xffff));
    w3 = (uint16_t)((shader_va >> 31) & UINT64_C(0xffff));
    w4 = (uint16_t)(((shader_va >> 47) & UINT64_C(1)) | ((uint64_t)e4[fspan] << 1));

    st_le16_u(out + 0u, w0);
    st_le16_u(out + 2u, w1);
    st_le16_u(out + 4u, w2);
    st_le16_u(out + 6u, w3);
    st_le16_u(out + 8u, w4);
}

static void pack_g15c_spectpr(uint32_t d_value, uint8_t out[10])
{
    uint32_t d_rounded = (((d_value + 3u) >> 2) + 1u) & 0xffeu;
    uint16_t w0 = 0x00f7u;
    uint16_t w1 = (uint16_t)(0x002au | ((d_rounded & 2u) << 14));
    uint16_t w2 = (uint16_t)((d_rounded >> 2) & 0x3ffu);

    st_le16_u(out + 0u, w0);
    st_le16_u(out + 2u, w1);
    st_le16_u(out + 4u, w2);
    st_le16_u(out + 6u, 0u);
    st_le16_u(out + 8u, 0u);
}

static uint32_t install_runtime_stage_ioto(uint32_t cache_slot,
                                           int is_ps,
                                           const g7_3d_compiled_shader_t *cm,
                                           uint32_t *ioto_off_out,
                                           uint32_t *ioto_bytes_out)
{
    const uint8_t *base_tpl = is_ps ? g7_r3d_sh_g7d3d_ps20.ioto : g7_r3d_sh_g7d3d_vs20.ioto;
    uint32_t tpl_bytes = is_ps ? g7_r3d_sh_g7d3d_ps20.ioto_bytes : g7_r3d_sh_g7d3d_vs20.ioto_bytes;
    uint32_t usc_off = G73D_RUNTIME_USC_BASE + cache_slot * G73D_RUNTIME_USC_SLOT_B;
    uint32_t ioto_off = G73D_IOTO_RUNTIME_BASE_OFF + cache_slot * G7_3D_IOTO_SLOT_BYTES;
    uint64_t shader_va;
    uint32_t main_bytes;
    uint32_t d_val;

    if (cache_slot >= G7_3D_MAX_RUNTIME_SHADERS ||
        cm->entry_offset != G7_3D_AGX3_ENTRY_OFFSET ||
        cm->code_bytes <= cm->entry_offset ||
        cm->code_bytes > G73D_RUNTIME_USC_SLOT_B ||
        tpl_bytes < 108u || tpl_bytes > G7_3D_IOTO_SLOT_BYTES)
        return r3d_fail(G7_3D_ERR_ENCODE, -10);

    shader_va  = G7_3D_USC_CODE_VA + (uint64_t)usc_off + (uint64_t)cm->entry_offset;
    main_bytes = cm->code_bytes - cm->entry_offset;
    /* Runtime VS stages stg0 (2 halfs -> d=4); runtime PS stages stg0 (d=4)
     * or stg0..stg7 for 2D/Cube texture sampling (d=12 -> d_rounded=4, matching
     * g_ps20_cubemap_ioto byte-for-byte). */
    d_val = is_ps
                ? ((cm->staging_halfs >= 12u || cm->sampled_mask != 0u) ? 12u : 4u)
                : 4u;

    memset(g_r3d.rt_ioto_build_tmp, 0, sizeof(g_r3d.rt_ioto_build_tmp));
    memcpy(g_r3d.rt_ioto_build_tmp, base_tpl, tpl_bytes);
    pack_g15c_ldshdr(shader_va, main_bytes, g_r3d.rt_ioto_build_tmp + 88u);
    pack_g15c_spectpr(d_val, g_r3d.rt_ioto_build_tmp + 98u);

    copy_bytes_to_dma(g_r3d.ioto_mem.cpu + ioto_off, g_r3d.rt_ioto_build_tmp, tpl_bytes);
    agxw_boot_clean_poc(g_r3d.vm.boot, g_r3d.usc_code_mem.cpu + usc_off,
                        (size_t)cm->code_bytes);
    agxw_boot_clean_poc(g_r3d.vm.boot, g_r3d.ioto_mem.cpu + ioto_off,
                        (size_t)G7_3D_IOTO_SLOT_BYTES);
    agxw_boot_barrier(g_r3d.vm.boot);

    *ioto_off_out   = ioto_off;
    *ioto_bytes_out = tpl_bytes;
    return G7_3D_OK;
}

static int find_runtime_pair_slot(const uint8_t vs_sha256[32],
                                  const uint8_t ps_sha256[32],
                                  uint32_t vdecl_mask,
                                  uint32_t vertex_stride,
                                  uint32_t tex_mask,
                                  uint32_t vs_cache_slot,
                                  uint32_t ps_cache_slot)
{
    uint32_t i;
    for (i = 0u; i < G7_3D_MAX_RUNTIME_SHADERS; ++i) {
        const struct g73d_runtime_shader_slot *rs = &g_r3d.runtime_shaders[i];
        if (rs->in_use &&
            rs->vdecl_mask == vdecl_mask &&
            rs->vertex_stride == vertex_stride &&
            rs->tex_mask == tex_mask &&
            rs->vs_cache_slot == vs_cache_slot &&
            rs->ps_cache_slot == ps_cache_slot &&
            memcmp(rs->vs_sha256, vs_sha256, 32u) == 0 &&
            memcmp(rs->ps_sha256, ps_sha256, 32u) == 0)
            return (int)i;
    }
    return -1;
}

static uint32_t link_runtime_pair_slot(const uint8_t vs_sha256[32],
                                       const uint8_t ps_sha256[32],
                                       uint32_t vdecl_mask,
                                       uint32_t vertex_stride,
                                       uint32_t tex_mask,
                                       uint32_t vs_cslot,
                                       uint32_t ps_cslot,
                                       uint32_t vs_ioto_off,
                                       uint32_t ps_ioto_off,
                                       uint32_t vs_ioto_bytes,
                                       uint32_t ps_ioto_bytes,
                                       uint32_t uvs_size,
                                       uint32_t fs_fc,
                                       uint8_t vs_has_reloc,
                                       uint32_t vs_reloc_off,
                                       uint16_t vs_reloc_half,
                                       uint8_t fs_has_reloc,
                                       uint32_t fs_reloc_off,
                                       uint16_t fs_reloc_half,
                                       int *slot_out)
{
    int ridx = find_runtime_pair_slot(vs_sha256, ps_sha256, vdecl_mask, vertex_stride,
                                      tex_mask, vs_cslot, ps_cslot);
    uint32_t i;
    struct g73d_runtime_shader_slot *rs;

    if (ridx >= 0) {
        g_r3d.runtime_shaders[ridx].last_use_seq = ++g_r3d.runtime_lru_clock;
        *slot_out = (int)G7_3D_MAX_PINNED_SHADERS + ridx;
        return G7_3D_OK;
    }

    for (i = 0u; i < G7_3D_MAX_RUNTIME_SHADERS; ++i) {
        if (!g_r3d.runtime_shaders[i].in_use) {
            ridx = (int)i;
            break;
        }
    }
    if (ridx < 0) {
        uint64_t best_seq = UINT64_MAX;
        for (i = 0u; i < G7_3D_MAX_RUNTIME_SHADERS; ++i) {
            if (!g_r3d.runtime_shaders[i].pinned &&
                g_r3d.runtime_shaders[i].last_use_seq < best_seq) {
                best_seq = g_r3d.runtime_shaders[i].last_use_seq;
                ridx = (int)i;
            }
        }
    }
    if (ridx < 0)
        return r3d_fail(G7_3D_ERR_RESOURCE_EXHAUST, 0);

    rs = &g_r3d.runtime_shaders[ridx];
    memset(rs, 0, sizeof(*rs));
    rs->in_use        = 1u;
    rs->vdecl_mask    = vdecl_mask;
    rs->vertex_stride = vertex_stride;
    rs->tex_mask      = tex_mask;
    rs->vs_ioto_off   = vs_ioto_off;
    rs->fs_ioto_off   = ps_ioto_off;
    rs->vs_cache_slot = vs_cslot;
    rs->ps_cache_slot = ps_cslot;
    memcpy(rs->vs_sha256, vs_sha256, 32u);
    memcpy(rs->ps_sha256, ps_sha256, 32u);

    {
        uint32_t vit_bytes = 0u, cf_bindings = 0u, counts_32 = 0u;
        build_linked_vit_and_vdm(uvs_size, G7_3D_IOTO_VA + vs_ioto_off,
                                 rs->vit, &vit_bytes, &cf_bindings, &counts_32,
                                 rs->meta.vdm_state_words);
        rs->meta.magic                  = G7_3D_SHADER_BUNDLE_MAGIC;
        rs->meta.version                = G7_3D_SHADER_BUNDLE_VERSION;
        rs->meta.uvs_size               = uvs_size;
        rs->meta.uvs_user_size          = counts_32;
        rs->meta.vs_osel                = 0u;
        rs->meta.counts_32              = counts_32;
        rs->meta.counts_16              = 0u;
        rs->meta.fs_cf_bindings         = cf_bindings;
        rs->meta.fs_reads_z             = 0u;
        rs->meta.fs_fragment_control    = fs_fc;
        rs->meta.fs_early_tests         = 0u;
        rs->meta.fs_depth_layout        = 3u;
        rs->meta.fs_disable_tri_merging = 0u;
        rs->meta.tile_sample_size_B     = 8u;
        rs->meta.tile_width_px          = 32u;
        rs->meta.tile_height_px         = 32u;
        rs->meta.samples                = 1u;
        rs->meta.vit_bytes              = vit_bytes;
        rs->meta.rodata_bytes           = 0u;
        rs->meta.vs_ioto_bytes          = vs_ioto_bytes;
        rs->meta.fs_ioto_bytes          = ps_ioto_bytes;
        rs->meta.bg_ioto_bytes          = g7_r3d_sh_bg_clear.ioto_bytes;
        rs->meta.eot_ioto_bytes         = g7_r3d_sh_eot_store.ioto_bytes;
        rs->meta.vs_ioto_has_reloc      = vs_has_reloc;
        rs->meta.vs_ioto_reloc_off      = vs_reloc_off;
        rs->meta.vs_ioto_reloc_half     = vs_reloc_half;
        rs->meta.fs_ioto_has_reloc      = fs_has_reloc;
        rs->meta.fs_ioto_reloc_off      = fs_reloc_off;
        rs->meta.fs_ioto_reloc_half     = fs_reloc_half;
        rs->meta.bg_rsrc_spec           = g7_r3d_sh_bg_clear.rsrc_spec;
        rs->meta.eot_rsrc_spec          = g7_r3d_sh_eot_store.rsrc_spec;
    }

    rs->last_use_seq = ++g_r3d.runtime_lru_clock;
    *slot_out = (int)G7_3D_MAX_PINNED_SHADERS + ridx;
    return G7_3D_OK;
}

static uint32_t bind_ffp_tex_synth_pair(uint32_t vdecl_mask,
                                        uint32_t vertex_stride,
                                        uint32_t tex_mask,
                                        int *slot_out)
{
    static const uint8_t k_ffp_tex_vs_tag[32] = {
        0x47u, 0x37u, 0x46u, 0x54u, 0x56u, 0x53u, 0x01u, 0x00u
    };
    const g7_r3d_shader_blob_t *pb = &g7_r3d_sh_ffp_tex_ps;
    g7_3d_compiled_shader_t vs_cm;
    const uint8_t *code_ptr = NULL;
    uint32_t vs_cslot = UINT32_MAX;
    uint32_t vs_ioto_off = 0u, vs_ioto_bytes = 0u;
    int hit = 0;
    int cst;
    uint32_t err;

    memset(&vs_cm, 0, sizeof(vs_cm));
    cst = g7_3d_shader_cache_get_or_compile_ffp_vs(
        &g_r3d.rt_cache, vdecl_mask, vertex_stride, 0u, 1u,
        &code_ptr, &vs_cslot, &vs_cm, &hit);
    if (cst < 0)
        return r3d_fail(G7_3D_ERR_ENCODE, cst);
    if (hit == 0) {
        err = install_runtime_stage_ioto(vs_cslot, 0, &vs_cm,
                                         &vs_ioto_off, &vs_ioto_bytes);
        if (err != G7_3D_OK)
            return err;
    } else {
        vs_ioto_off   = G73D_IOTO_RUNTIME_BASE_OFF + vs_cslot * G7_3D_IOTO_SLOT_BYTES;
        vs_ioto_bytes = g7_r3d_sh_g7d3d_vs20.ioto_bytes;
    }

    return link_runtime_pair_slot(k_ffp_tex_vs_tag, pb->sha256,
                                  vdecl_mask, vertex_stride, tex_mask,
                                  vs_cslot, UINT32_MAX,
                                  vs_ioto_off, pb->canonical_ioto_off,
                                  vs_ioto_bytes, pb->ioto_bytes,
                                  vs_cm.output_count >= 4u ? vs_cm.output_count : 8u,
                                  UINT32_C(0x60000200),
                                  1u, 0u, 0u,
                                  pb->ioto_has_patch ? 1u : 0u,
                                  pb->ioto_has_patch ? pb->ioto_patch_off : G7_3D_IOTO_RELOC_NONE,
                                  pb->ioto_patch_half,
                                  slot_out);
}

static uint32_t compile_and_bind_runtime_pair(uint32_t vdecl_mask,
                                              uint32_t vertex_stride,
                                              uint32_t tex_mask,
                                              int *slot_out)
{
    struct g73d_pass_accum *pa = &g_r3d.pass;
    g7_3d_compiled_shader_t vs_cm, ps_cm;
    const uint8_t *code_ptr = NULL;
    uint32_t vs_cslot = UINT32_MAX, ps_cslot = UINT32_MAX;
    uint32_t vs_ioto_off = 0u, ps_ioto_off = 0u;
    uint32_t vs_ioto_bytes = 0u, ps_ioto_bytes = 0u;
    uint32_t uvs_size = 4u;
    uint32_t fs_fc = UINT32_C(0x60000200);
    uint8_t vs_has_reloc = 1u, fs_has_reloc = 1u;
    uint32_t vs_reloc_off = 0u, fs_reloc_off = 0u;
    uint16_t vs_reloc_half = 0u, fs_reloc_half = 0u;
    uint8_t ps_v_mask = 1u, ps_t_mask = 1u;
    int hit = 0;
    uint32_t err;

    memset(&vs_cm, 0, sizeof(vs_cm));
    memset(&ps_cm, 0, sizeof(ps_cm));

    /* Compile/lookup PS FIRST so synthesized FFP VS emits the exact PS varying contract. */
    if (pa->cur_rt_ps_is_bc) {
        int cst = g7_3d_shader_cache_get_or_compile(
            &g_r3d.rt_cache, g_r3d.rt_bc_ps_scratch, pa->cur_rt_ps_words,
            1, vdecl_mask, vertex_stride, tex_mask, &code_ptr, &ps_cslot, &ps_cm, &hit);
        if (cst < 0)
            return r3d_fail(G7_3D_ERR_ENCODE, cst);
        if (hit == 0) {
            err = install_runtime_stage_ioto(ps_cslot, 1, &ps_cm,
                                             &ps_ioto_off, &ps_ioto_bytes);
            if (err != G7_3D_OK)
                return err;
        } else {
            ps_ioto_off   = G73D_IOTO_RUNTIME_BASE_OFF + ps_cslot * G7_3D_IOTO_SLOT_BYTES;
            ps_ioto_bytes = g7_r3d_sh_g7d3d_ps20.ioto_bytes;
        }
        ps_v_mask = ps_cm.ps_v_mask;
        ps_t_mask = ps_cm.ps_t_mask;
        fs_fc = UINT32_C(0x00000200);
        if ((ps_cm.flags & (G7_3D_CSH_FLAG_KILLS | G7_3D_CSH_FLAG_USES_BLEND)) ==
            (G7_3D_CSH_FLAG_KILLS | G7_3D_CSH_FLAG_USES_BLEND))
            fs_fc |= UINT32_C(0x60000000);
        else if ((ps_cm.flags & G7_3D_CSH_FLAG_KILLS) != 0u)
            fs_fc |= UINT32_C(0x40000000);
        else if ((ps_cm.flags & G7_3D_CSH_FLAG_USES_BLEND) != 0u)
            fs_fc |= UINT32_C(0x20000000);
    } else if (pa->cur_rt_pinned_ps != NULL) {
        const g7_r3d_shader_blob_t *pb = pa->cur_rt_pinned_ps;
        ps_ioto_off     = pb->canonical_ioto_off;
        ps_ioto_bytes   = pb->ioto_bytes;
        fs_has_reloc    = pb->ioto_has_patch ? 1u : 0u;
        fs_reloc_off    = pb->ioto_has_patch ? pb->ioto_patch_off : G7_3D_IOTO_RELOC_NONE;
        fs_reloc_half   = pb->ioto_patch_half;
        if (pb == &g7_r3d_sh_ffp_tex_ps ||
            pb == &g7_r3d_sh_g_ps20_multitex ||
            pb == &g7_r3d_sh_g_ps20_cubemap) {
            ps_v_mask = 0u;
            ps_t_mask = 1u;
        } else if (pb == &g7_r3d_sh_ffp_col_ps ||
                   pb == &g7_r3d_sh_g7d3d_ps20 ||
                   pb == &g7_r3d_sh_g_ps20_tint ||
                   pb == &g7_r3d_sh_g_ps30_dyn) {
            ps_v_mask = 1u;
            ps_t_mask = 0u;
        } else {
            ps_v_mask = 1u;
            ps_t_mask = 1u;
        }
        fs_fc = UINT32_C(0x00000200);
        if ((pb->fs_flags & (G7_R3D_SH_FLAG_WRITES_MASK | G7_R3D_SH_FLAG_READS_TIB)) ==
            (G7_R3D_SH_FLAG_WRITES_MASK | G7_R3D_SH_FLAG_READS_TIB))
            fs_fc |= UINT32_C(0x60000000);
        else if ((pb->fs_flags & G7_R3D_SH_FLAG_WRITES_MASK) != 0u)
            fs_fc |= UINT32_C(0x40000000);
        else if ((pb->fs_flags & G7_R3D_SH_FLAG_READS_TIB) != 0u)
            fs_fc |= UINT32_C(0x20000000);
    } else {
        return r3d_fail(G7_3D_ERR_ENCODE, -2);
    }

    /* Stage 0: Vertex shader (runtime SM 2.0, synthesized branchless FFP VS, or pinned) */
    if (pa->cur_rt_vs_is_bc) {
        int cst = g7_3d_shader_cache_get_or_compile(
            &g_r3d.rt_cache, g_r3d.rt_bc_vs_scratch, pa->cur_rt_vs_words,
            0, vdecl_mask, vertex_stride, tex_mask, &code_ptr, &vs_cslot, &vs_cm, &hit);
        if (cst < 0)
            return r3d_fail(G7_3D_ERR_ENCODE, cst);
        if (hit == 0) {
            err = install_runtime_stage_ioto(vs_cslot, 0, &vs_cm,
                                             &vs_ioto_off, &vs_ioto_bytes);
            if (err != G7_3D_OK)
                return err;
        } else {
            vs_ioto_off   = G73D_IOTO_RUNTIME_BASE_OFF + vs_cslot * G7_3D_IOTO_SLOT_BYTES;
            vs_ioto_bytes = g7_r3d_sh_g7d3d_vs20.ioto_bytes;
        }
        uvs_size = vs_cm.output_count >= 4u ? vs_cm.output_count : 4u;
    } else if (pa->cur_rt_vs_is_ffp) {
        int cst = g7_3d_shader_cache_get_or_compile_ffp_vs(
            &g_r3d.rt_cache, vdecl_mask, vertex_stride, ps_v_mask, ps_t_mask,
            &code_ptr, &vs_cslot, &vs_cm, &hit);
        if (cst < 0)
            return r3d_fail(G7_3D_ERR_ENCODE, cst);
        if (hit == 0) {
            err = install_runtime_stage_ioto(vs_cslot, 0, &vs_cm,
                                             &vs_ioto_off, &vs_ioto_bytes);
            if (err != G7_3D_OK)
                return err;
        } else {
            vs_ioto_off   = G73D_IOTO_RUNTIME_BASE_OFF + vs_cslot * G7_3D_IOTO_SLOT_BYTES;
            vs_ioto_bytes = g7_r3d_sh_g7d3d_vs20.ioto_bytes;
        }
        uvs_size = vs_cm.output_count >= 4u ? vs_cm.output_count : 4u;
    } else if (pa->cur_rt_pinned_vs != NULL) {
        const g7_r3d_shader_blob_t *vb = pa->cur_rt_pinned_vs;
        vs_ioto_off   = vb->canonical_ioto_off;
        vs_ioto_bytes = vb->ioto_bytes;
        vs_has_reloc  = vb->ioto_has_patch ? 1u : 0u;
        vs_reloc_off  = vb->ioto_has_patch ? vb->ioto_patch_off : G7_3D_IOTO_RELOC_NONE;
        vs_reloc_half = vb->ioto_patch_half;
        uvs_size      = vb->output_count >= 4u ? vb->output_count : 4u;
    } else {
        return r3d_fail(G7_3D_ERR_ENCODE, -1);
    }

    return link_runtime_pair_slot(pa->cur_rt_vs_sha256, pa->cur_rt_ps_sha256,
                                  vdecl_mask, vertex_stride, tex_mask,
                                  vs_cslot, ps_cslot,
                                  vs_ioto_off, ps_ioto_off,
                                  vs_ioto_bytes, ps_ioto_bytes,
                                  uvs_size, fs_fc,
                                  vs_has_reloc, vs_reloc_off, vs_reloc_half,
                                  fs_has_reloc, fs_reloc_off, fs_reloc_half,
                                  slot_out);
}
#endif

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
    uint8_t use_linear;
    uint32_t row_bytes = cmd->w * bpp;
    uint32_t gpu_pitch = 0u;
    uint64_t alloc_bytes = 0u;
    uint8_t page_aligned_layers = 0u;

    /* Zero-copy shared 2D texture import when pre-registered in VM_present;
     * otherwise gracefully fall back to allocating inside G7_3D_RES_POOL_VA. */
    if ((cmd->flags & G7_3D_TEX_FLAG_SHARED_2D) != 0u) {
        int sidx = idx;
        if (sidx < 0)
            sidx = find_resource(G7_3D_RES_KIND_RT, cmd->tex_id);
        if (sidx >= 0 && g_r3d.resources[sidx].resident) {
            r = &g_r3d.resources[sidx];
            if (r->width != cmd->w || r->height != cmd->h)
                return r3d_fail(G7_3D_ERR_DIMENSIONS, 0);
            r->pinned = 1u;
            r->last_use_seq = ++g_r3d.lru_clock;
            return G7_3D_OK;
        }
    }

    use_linear = (((cmd->flags & G7_3D_TEX_FLAG_LINEAR) != 0u ||
                   (cmd->flags & G7_3D_TEX_FLAG_SHARED_2D) != 0u) &&
                  !g7_3d_tex_fmt_is_bc(cmd->fmt) &&
                  cmd->kind == G7_3D_TEX_KIND_2D &&
                  cmd->mip_levels == 1u) ? 1u : 0u;

    if (use_linear) {
        gpu_pitch = (row_bytes + 15u) & ~15u;
        if (gpu_pitch < 16u)
            gpu_pitch = 16u;
        alloc_bytes = (uint64_t)gpu_pitch * (uint64_t)cmd->h;
        page_aligned_layers = 0u;
    } else {
        if (!g7_3d_ail_compute_layout(cmd->kind, cmd->fmt, cmd->w, cmd->h,
                                      cmd->depth_or_faces, cmd->mip_levels,
                                      &g_r3d.ail_scratch))
            return r3d_fail(G7_3D_ERR_ENCODE, 0);
        alloc_bytes = g_r3d.ail_scratch.size_B;
        page_aligned_layers = g_r3d.ail_scratch.page_aligned_layers;
    }

    if (alloc_bytes == 0u || alloc_bytes > g_r3d.pool_size)
        return r3d_fail(G7_3D_ERR_RESOURCE_EXHAUST, 0);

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

    if (use_linear) {
        uint8_t *dst = res_cpu_ptr(r);
        if (cmd->gpa == 0u) {
            zero_u64_aligned(dst, (uint64_t)need_pages * G7_3D_PAGE_SIZE);
        } else if (gpu_pitch != row_bytes) {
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
                                           dst, (uint32_t)alloc_bytes, 1u) != 0)
                return r3d_fail(G7_3D_ERR_GUEST_MEM, -1);
        }
    } else {
        uint8_t *dst = res_cpu_ptr(r);
        uint64_t cap_bytes = (uint64_t)need_pages * G7_3D_PAGE_SIZE;
        zero_u64_aligned(dst, cap_bytes);
        if (!g7_3d_ail_upload_from_guest(&g_r3d.ail_scratch,
                                         dst, cap_bytes,
                                         cmd->gpa, cmd->total_bytes,
                                         g73d_ail_guest_read, NULL))
            return r3d_fail(G7_3D_ERR_GUEST_MEM, -1);
    }

    g73d_clean_cached(g_r3d.vm.boot, res_cpu_ptr(r), alloc_bytes);
    r->kind                = cmd->kind;
    r->fmt                 = cmd->fmt;
    r->width               = cmd->w;
    r->height              = cmd->h;
    r->depth_or_faces      = cmd->depth_or_faces;
    r->mip_levels          = cmd->mip_levels;
    r->size_bytes          = (uint32_t)alloc_bytes;
    r->guest_gpa           = cmd->gpa;
    r->linear              = use_linear;
    r->page_aligned_layers = page_aligned_layers;
    r->gpu_pitch           = gpu_pitch;
    r->cpu_dirty           = 0u;
    r->gpu_dirty           = 0u;
    r->pinned              = 1u;
    r->last_use_seq        = ++g_r3d.lru_clock;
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

        if ((cmd->color.flags & G7_3D_RT_FLAG_SHARED_2D) != 0u &&
            color_idx >= 0 && g_r3d.resources[color_idx].resident &&
            g_r3d.resources[color_idx].is_shared_external) {
            /* Pre-registered zero-copy 2D surface in VM_present. */
            r = &g_r3d.resources[color_idx];
            if (r->width != cmd->color.w || r->height != cmd->color.h)
                return r3d_fail(G7_3D_ERR_DIMENSIONS, 0);
            r->pinned = 1u;
            r->last_use_seq = ++g_r3d.lru_clock;
        } else {
            /* Normal pool RT OR graceful SHARED_2D fallback into G7_3D_RES_POOL_VA. */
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
                !r->is_shared_external && r->guest_gpa != 0u) {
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

    g_r3d.pass.rt_bound                = 1;
    g_r3d.pass.has_work                = 0;
    g_r3d.pass.color_slot              = color_idx;
    g_r3d.pass.depth_slot              = depth_idx;
    g_r3d.pass.width                   = pass_w;
    g_r3d.pass.height                  = pass_h;
    g_r3d.pass.color_flags             = cmd->color.flags;
    g_r3d.pass.depth_flags             = cmd->depth.flags;
    g_r3d.pass.clear_color_en          = 0u;
    g_r3d.pass.clear_depth_en          = 0u;
    g_r3d.pass.clear_stencil_en        = 0u;
    g_r3d.pass.clear_use_rect          = 0u;
    g_r3d.pass.has_partial_clear_draw0 = 0u;
    g_r3d.pass.draw_count              = 0u;
    return G7_3D_OK;
}

static uint32_t handle_clear(const G7_3D_CMD_CLEAR *cmd)
{
    struct g73d_pass_accum *pa = &g_r3d.pass;
    uint32_t err;

    if (!pa->rt_bound)
        return r3d_fail(G7_3D_ERR_STATE_INVALID, 0);

    if ((cmd->hdr.flags & G7_3D_CLEAR_COLOR) != 0u && pa->color_slot < 0)
        return r3d_fail(G7_3D_ERR_STATE_INVALID, 0);
    if ((cmd->hdr.flags & G7_3D_CLEAR_DEPTH) != 0u && pa->depth_slot < 0)
        return r3d_fail(G7_3D_ERR_STATE_INVALID, 0);
    if ((cmd->hdr.flags & G7_3D_CLEAR_STENCIL) != 0u &&
        (pa->depth_slot < 0 || !g_r3d.resources[pa->depth_slot].has_stencil))
        return r3d_fail(G7_3D_ERR_STATE_INVALID, 0);

    if ((cmd->hdr.flags & G7_3D_CLEAR_USE_RECT) != 0u) {
        struct g73d_resource *pc_vb = NULL;
        struct g7_render3d_draw_desc *dd;
        uint32_t clear_rgba[4];
        uint32_t z_bits;
        uint8_t *vcpu;
        /* Full-screen clip-space triangle covering [-1, 1]^2: (-1,-1), (3,-1), (-1,3). */
        static const uint32_t tri_xy[3][2] = {
            { UINT32_C(0xBF800000), UINT32_C(0xBF800000) },
            { UINT32_C(0x40400000), UINT32_C(0xBF800000) },
            { UINT32_C(0xBF800000), UINT32_C(0x40400000) },
        };
        uint32_t k;

        if (cmd->rect_w == 0u || cmd->rect_h == 0u ||
            cmd->rect_x >= pa->width || cmd->rect_y >= pa->height ||
            cmd->rect_w > pa->width - cmd->rect_x ||
            cmd->rect_h > pa->height - cmd->rect_y)
            return r3d_fail(G7_3D_ERR_DIMENSIONS, 0);

        /* Commit any prior full clear or draws before starting a BG_LOAD rect-clear pass. */
        if (pa->has_work) {
            err = flush_render_pass();
            if (err != G7_3D_OK)
                return err;
        }

        err = ensure_internal_scratch(G73D_RES_ID_PCLEAR_VB, G73D_PCLEAR_VB_CAP_BYTES, &pc_vb);
        if (err != G7_3D_OK)
            return err;

        g7_3d_argb8888_to_rgba_f32_bits(cmd->color_argb, clear_rgba);
        z_bits = ((cmd->hdr.flags & G7_3D_CLEAR_DEPTH) != 0u)
                     ? cmd->depth_f32_bits
                     : G7_3D_F32_ZERO;

        vcpu = res_cpu_ptr(pc_vb);
        for (k = 0u; k < 3u; ++k) {
            uint8_t *vp = vcpu + (size_t)k * 32u;
            st_le32_u(vp +  0u, tri_xy[k][0]);
            st_le32_u(vp +  4u, tri_xy[k][1]);
            st_le32_u(vp +  8u, z_bits);
            st_le32_u(vp + 12u, G7_3D_F32_ONE);
            st_le32_u(vp + 16u, clear_rgba[0]);
            st_le32_u(vp + 20u, clear_rgba[1]);
            st_le32_u(vp + 24u, clear_rgba[2]);
            st_le32_u(vp + 28u, clear_rgba[3]);
        }
        g73d_clean_cached(g_r3d.vm.boot, vcpu, 96u);
        g_r3d.pclear_vb_used_bytes = 96u;

        /* Inject Draw #0 as a full-screen 3-vertex triangle scissored to clear_rect. */
        dd = &g_r3d.pass_draws[0];
        memset(dd, 0, sizeof(*dd));
        dd->state.vp_x_bits        = G7_3D_F32_ZERO;
        dd->state.vp_y_bits        = G7_3D_F32_ZERO;
        dd->state.vp_w_bits        = g7_3d_u32_half_to_f32_bits(pa->width * 2u);
        dd->state.vp_h_bits        = g7_3d_u32_half_to_f32_bits(pa->height * 2u);
        dd->state.vp_minz_bits     = G7_3D_F32_ZERO;
        dd->state.vp_maxz_bits     = G7_3D_F32_ONE;
        dd->state.scissor_enable   = 1u;
        dd->state.scissor_x        = cmd->rect_x;
        dd->state.scissor_y        = cmd->rect_y;
        dd->state.scissor_w        = cmd->rect_w;
        dd->state.scissor_h        = cmd->rect_h;
        dd->state.cull_mode        = G7_3D_CULL_NONE;
        dd->state.front_face_ccw   = 0u;
        dd->state.color_write_mask = ((cmd->hdr.flags & G7_3D_CLEAR_COLOR) != 0u) ? 0x0Fu : 0x00u;

        if ((cmd->hdr.flags & G7_3D_CLEAR_DEPTH) != 0u) {
            dd->state.depth_enable = 1u;
            dd->state.depth_write  = 1u;
            dd->state.depth_func   = G7_3D_CMP_ALWAYS;
        } else {
            dd->state.depth_enable = 0u;
            dd->state.depth_write  = 0u;
            dd->state.depth_func   = G7_3D_CMP_ALWAYS;
        }

        if ((cmd->hdr.flags & G7_3D_CLEAR_STENCIL) != 0u) {
            dd->state.stencil_enable     = 1u;
            dd->state.stencil_func       = G7_3D_CMP_ALWAYS;
            dd->state.stencil_fail_op    = G7_3D_STENCIL_REPLACE;
            dd->state.stencil_zfail_op   = G7_3D_STENCIL_REPLACE;
            dd->state.stencil_pass_op    = G7_3D_STENCIL_REPLACE;
            dd->state.stencil_ref        = cmd->stencil_u8;
            dd->state.stencil_read_mask  = 0xFFu;
            dd->state.stencil_write_mask = 0xFFu;
        }

        dd->vb_va            = res_gpu_va(pc_vb);
        dd->vb_bytes         = 96u;
        dd->prim_type        = G7_3D_PRIM_TRILIST;
        dd->indexed          = 0u;
        dd->vertex_stride    = 32u;
        dd->vertex_decl_mask = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE;
        dd->prim_count       = 1u;
        dd->num_vertices     = 3u;
        dd->instance_count   = 1u;

        /* Mesa partial_clear_vs reads clear_rgba from cb.v[0] and clear_z from cb.v[1].x. */
        g_r3d.draw_vs_consts[0][0] = clear_rgba[0];
        g_r3d.draw_vs_consts[0][1] = clear_rgba[1];
        g_r3d.draw_vs_consts[0][2] = clear_rgba[2];
        g_r3d.draw_vs_consts[0][3] = clear_rgba[3];
        g_r3d.draw_vs_consts[0][4] = z_bits;
        g_r3d.draw_vs_consts[0][5] = G7_3D_F32_ZERO;
        g_r3d.draw_vs_consts[0][6] = G7_3D_F32_ZERO;
        g_r3d.draw_vs_consts[0][7] = G7_3D_F32_ONE;
        dd->vs_const_words         = g_r3d.draw_vs_consts[0];
        dd->vs_const_vec4_count    = 2u;

        g_r3d.draw_ps_consts[0][0] = clear_rgba[0];
        g_r3d.draw_ps_consts[0][1] = clear_rgba[1];
        g_r3d.draw_ps_consts[0][2] = clear_rgba[2];
        g_r3d.draw_ps_consts[0][3] = clear_rgba[3];
        dd->ps_const_words         = g_r3d.draw_ps_consts[0];
        dd->ps_const_vec4_count    = 1u;

        pa->clear_use_rect          = 1u;
        pa->has_partial_clear_draw0 = 1u;
        pa->clear_rect_x            = cmd->rect_x;
        pa->clear_rect_y            = cmd->rect_y;
        pa->clear_rect_w            = cmd->rect_w;
        pa->clear_rect_h            = cmd->rect_h;
        pa->clear_rect_flags        = cmd->hdr.flags;
        pa->clear_color_en          = ((cmd->hdr.flags & G7_3D_CLEAR_COLOR) != 0u) ? 1u : 0u;
        pa->clear_color_argb        = cmd->color_argb;
        pa->clear_depth_en          = ((cmd->hdr.flags & G7_3D_CLEAR_DEPTH) != 0u) ? 1u : 0u;
        pa->clear_depth_bits        = cmd->depth_f32_bits;
        pa->clear_stencil_en        = ((cmd->hdr.flags & G7_3D_CLEAR_STENCIL) != 0u) ? 1u : 0u;
        pa->clear_stencil_u8        = cmd->stencil_u8;
        pa->draw_shader_slots[0]    = -1;
        pa->draw_count              = 1u;
        pa->has_work                = 1;
        return G7_3D_OK;
    }

    /* Full-RT hardware clear path (BG_CLEAR / ZLS clear). */
    if (pa->draw_count > 0u) {
        err = flush_render_pass();
        if (err != G7_3D_OK)
            return err;
    }
    pa->clear_use_rect          = 0u;
    pa->has_partial_clear_draw0 = 0u;
    if ((cmd->hdr.flags & G7_3D_CLEAR_COLOR) != 0u) {
        pa->clear_color_en   = 1u;
        pa->clear_color_argb = cmd->color_argb;
        pa->has_work         = 1;
    }
    if ((cmd->hdr.flags & G7_3D_CLEAR_DEPTH) != 0u) {
        pa->clear_depth_en   = 1u;
        pa->clear_depth_bits = cmd->depth_f32_bits;
        pa->has_work         = 1;
    }
    if ((cmd->hdr.flags & G7_3D_CLEAR_STENCIL) != 0u) {
        pa->clear_stencil_en = 1u;
        pa->clear_stencil_u8 = cmd->stencil_u8;
        pa->has_work         = 1;
    }
    return G7_3D_OK;
}

static uint32_t handle_set_shader(const G7_3D_CMD_SET_SHADER *cmd)
{
    int idx = -1;
#if G73D_USE_SHADER_BUNDLE
    const g7_r3d_shader_blob_t *pinned_vs = NULL;
    const g7_r3d_shader_blob_t *pinned_ps = NULL;
#endif

    g_r3d.pass.cur_is_ffp = 0u;
#if G73D_USE_RUNTIME_SHADER && G73D_USE_SHADER_BUNDLE
    g_r3d.pass.cur_rt_active = 0u;
    g_r3d.pass.cur_rt_vs_is_ffp = 0u;
#endif

    /* 1. Pure fixed-function pipeline -> Universal FFP VS/PS slot (specialized
     *    per draw in handle_draw() into ffp_col / ffp_tex / ffp). */
    if ((cmd->flags & G7_3D_SHADER_FLAG_FFP) != 0u &&
        cmd->vs_bc_bytes == 0u && cmd->ps_bc_bytes == 0u) {
        idx = resolve_ffp_shader_slot();
        if (idx >= 0)
            g_r3d.pass.cur_is_ffp = 1u;
    } else {
        /* 2. Exact attested / pinned SHA-256 registry lookup. */
        idx = find_shader_slot(cmd->vs_sha256, cmd->ps_sha256);
    }

#if G73D_USE_SHADER_BUNDLE
    /* 3. Cross-pair or mixed FFP + Mesa-attested pinned shader lookup. */
    if (idx < 0) {
        if (resolve_pinned_stage_blobs(cmd, &pinned_vs, &pinned_ps)) {
            idx = cache_pinned_cross_pair(cmd->vs_sha256, cmd->ps_sha256,
                                          pinned_vs, pinned_ps);
        }
    }
#endif

#if G73D_USE_RUNTIME_SHADER && G73D_USE_SHADER_BUNDLE
    /* 4. Freestanding SM 2.0 runtime compiler with 64-entry SHA-256 LRU cache
     *    (including branchless synthesized FFP VS when paired with runtime SM 2.0 PS).
     *    Unsupported SM 3.0 control-flow or malformed bytecode soft-rejects
     *    cleanly with G7_3D_ERR_ENCODE (never emits bad GPU words). */
    if (idx < 0 && (cmd->vs_bc_bytes != 0u || cmd->ps_bc_bytes != 0u ||
                    (pinned_ps != NULL && (cmd->flags & G7_3D_SHADER_FLAG_FFP) != 0u))) {
        uint8_t vs_is_ffp = (pinned_vs == NULL && cmd->vs_bc_bytes == 0u &&
                             (cmd->flags & G7_3D_SHADER_FLAG_FFP) != 0u) ? 1u : 0u;
        uint8_t vs_is_bc  = (pinned_vs == NULL && !vs_is_ffp) ? 1u : 0u;
        uint8_t ps_is_bc  = (pinned_ps == NULL) ? 1u : 0u;
        uint32_t init_tex_mask = 0u;
        uint32_t cerr;

        if ((vs_is_bc && (cmd->vs_bc_bytes < 8u ||
                          cmd->vs_bc_bytes > G7_3D_MAX_SHADER_BC_BYTES ||
                          (cmd->vs_bc_bytes & 3u) != 0u)) ||
            (ps_is_bc && (cmd->ps_bc_bytes < 8u ||
                          cmd->ps_bc_bytes > G7_3D_MAX_SHADER_BC_BYTES ||
                          (cmd->ps_bc_bytes & 3u) != 0u)))
            return r3d_fail(G7_3D_ERR_ENCODE, 0);

        if (vs_is_bc) {
            if (g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context, cmd->vs_bc_gpa,
                                           g_r3d.rt_bc_vs_scratch, cmd->vs_bc_bytes, 1u) != 0)
                return r3d_fail(G7_3D_ERR_GUEST_MEM, -1);
        }
        if (ps_is_bc) {
            if (g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context, cmd->ps_bc_gpa,
                                           g_r3d.rt_bc_ps_scratch, cmd->ps_bc_bytes, 1u) != 0)
                return r3d_fail(G7_3D_ERR_GUEST_MEM, -1);
        }

        if (g_r3d.pass.state_valid) {
            uint32_t s;
            for (s = 0u; s < G7_3D_MAX_SAMPLERS; ++s) {
                if (g_r3d.pass.cur_state.samplers[s].tex_id != 0u)
                    init_tex_mask |= (UINT32_C(1) << s);
            }
        }

        g_r3d.pass.cur_rt_vs_is_bc      = vs_is_bc;
        g_r3d.pass.cur_rt_ps_is_bc      = ps_is_bc;
        g_r3d.pass.cur_rt_vs_is_ffp     = vs_is_ffp;
        g_r3d.pass.cur_rt_vs_words      = vs_is_bc ? (cmd->vs_bc_bytes / 4u) : 0u;
        g_r3d.pass.cur_rt_ps_words      = ps_is_bc ? (cmd->ps_bc_bytes / 4u) : 0u;
        g_r3d.pass.cur_rt_pinned_vs     = pinned_vs;
        g_r3d.pass.cur_rt_pinned_ps     = pinned_ps;
        g_r3d.pass.cur_rt_vdecl_mask    = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE;
        g_r3d.pass.cur_rt_vertex_stride = 0u;
        g_r3d.pass.cur_rt_tex_mask      = init_tex_mask;
        memcpy(g_r3d.pass.cur_rt_vs_sha256, cmd->vs_sha256, 32u);
        memcpy(g_r3d.pass.cur_rt_ps_sha256, cmd->ps_sha256, 32u);

        cerr = compile_and_bind_runtime_pair(g_r3d.pass.cur_rt_vdecl_mask,
                                             g_r3d.pass.cur_rt_vertex_stride,
                                             g_r3d.pass.cur_rt_tex_mask,
                                             &idx);
        if (cerr != G7_3D_OK)
            return cerr;
        g_r3d.pass.cur_rt_active = 1u;
    }
#endif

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
    int vb_idx, ib_idx = -1;
    uint32_t draw_idx;
    struct g7_render3d_draw_desc *dd;
    uint32_t s;
    uint32_t trifan_out_bytes = 0u;
    uint8_t tiled_layout_val = (g_r3d.hal != NULL) ? g_r3d.hal->tex_tiled_layout_val : 2u;

    if (!pa->rt_bound || pa->shader_slot < 0 || !pa->state_valid)
        return r3d_fail(G7_3D_ERR_STATE_INVALID, 0);

    if (cmd->prim_type == G7_3D_PRIM_TRIFAN) {
        if (cmd->prim_count > G7_3D_MAX_INDICES_PER_DRAW / 3u)
            return r3d_fail(G7_3D_ERR_OVERFLOW, 0);
        trifan_out_bytes = cmd->prim_count * 3u * 4u;
        if (trifan_out_bytes > G73D_TRIFAN_IB_CAP_BYTES)
            return r3d_fail(G7_3D_ERR_OVERFLOW, 0);
    }

    if (pa->draw_count >= G7_3D_MAX_DRAWS_PER_PASS ||
        (trifan_out_bytes != 0u &&
         g_r3d.trifan_ib_used_bytes + trifan_out_bytes > G73D_TRIFAN_IB_CAP_BYTES)) {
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

    draw_idx = pa->draw_count;
    dd = &g_r3d.pass_draws[draw_idx];
    memset(dd, 0, sizeof(*dd));

#if G73D_USE_SHADER_BUNDLE
    /* Specialize pure FFP draws onto exact 1-varying untextured (ffp_col) or
     * 1-varying textured non-diffuse (branchless synthesized FFP VS + ffp_tex_ps),
     * falling back to unconditional tex*diffuse (ffp). */
    if (pa->cur_is_ffp && !g_r3d.ffp_custom_override) {
        uint32_t ffp_tex_mask = 0u;
        for (s = 0u; s < G7_3D_MAX_SAMPLERS; ++s) {
            if (pa->cur_state.samplers[s].tex_id != 0u)
                ffp_tex_mask |= (UINT32_C(1) << s);
        }
        if (ffp_tex_mask == 0u && g_r3d.ffp_col_shader_slot >= 0 &&
            g_r3d.shaders[g_r3d.ffp_col_shader_slot].in_use) {
            pa->shader_slot = g_r3d.ffp_col_shader_slot;
        } else if (ffp_tex_mask != 0u &&
                   (cmd->vertex_decl_mask & G7_3D_VDECL_DIFFUSE) == 0u &&
                   g_r3d.ffp_tex_shader_slot >= 0 &&
                   g_r3d.shaders[g_r3d.ffp_tex_shader_slot].in_use) {
#if G73D_USE_RUNTIME_SHADER
            int synth_slot = -1;
            if (bind_ffp_tex_synth_pair(cmd->vertex_decl_mask, cmd->vertex_stride,
                                        ffp_tex_mask, &synth_slot) == G7_3D_OK &&
                synth_slot >= 0) {
                pa->shader_slot = synth_slot;
            } else {
                pa->shader_slot = g_r3d.ffp_tex_shader_slot;
            }
#else
            pa->shader_slot = g_r3d.ffp_tex_shader_slot;
#endif
        } else {
            pa->shader_slot = resolve_ffp_shader_slot();
        }
    }
#endif

#if G73D_USE_RUNTIME_SHADER && G73D_USE_SHADER_BUNDLE
    /* Specialize runtime SM 2.0 / synthesized FFP-VS pair for this draw's exact
     * (vertex_decl_mask, vertex_stride, tex_mask) (O(1) LRU cache hit). */
    if (pa->cur_rt_active) {
        uint32_t draw_tex_mask = 0u;
        for (s = 0u; s < G7_3D_MAX_SAMPLERS; ++s) {
            if (pa->cur_state.samplers[s].tex_id != 0u)
                draw_tex_mask |= (UINT32_C(1) << s);
        }
        if (cmd->vertex_decl_mask != pa->cur_rt_vdecl_mask ||
            cmd->vertex_stride != pa->cur_rt_vertex_stride ||
            draw_tex_mask != pa->cur_rt_tex_mask) {
            int spec_slot = -1;
            uint32_t cerr = compile_and_bind_runtime_pair(cmd->vertex_decl_mask,
                                                          cmd->vertex_stride,
                                                          draw_tex_mask,
                                                          &spec_slot);
            if (cerr != G7_3D_OK)
                return cerr;
            pa->shader_slot          = spec_slot;
            pa->cur_rt_vdecl_mask    = cmd->vertex_decl_mask;
            pa->cur_rt_vertex_stride = cmd->vertex_stride;
            pa->cur_rt_tex_mask      = draw_tex_mask;
        }
    }
#endif

    if (pa->shader_slot < (int)G7_3D_MAX_PINNED_SHADERS) {
        const struct g73d_shader_slot *sh = &g_r3d.shaders[pa->shader_slot];
        dd->shader       = sh->meta;
        dd->vs_ioto_va   = G7_3D_IOTO_VA + sh->vs_ioto_off;
        dd->fs_ioto_va   = G7_3D_IOTO_VA + sh->fs_ioto_off;
        dd->vit_override = (sh->meta.vit_bytes != 0u) ? sh->vit : NULL;
    }
#if G73D_USE_RUNTIME_SHADER
    else {
        int ridx = pa->shader_slot - (int)G7_3D_MAX_PINNED_SHADERS;
        const struct g73d_runtime_shader_slot *rs = &g_r3d.runtime_shaders[ridx];
        dd->shader       = rs->meta;
        dd->vs_ioto_va   = G7_3D_IOTO_VA + rs->vs_ioto_off;
        dd->fs_ioto_va   = G7_3D_IOTO_VA + rs->fs_ioto_off;
        dd->vit_override = (rs->meta.vit_bytes != 0u) ? rs->vit : NULL;
    }
#endif

    dd->state            = pa->cur_state;
    dd->vb_va            = res_gpu_va(&g_r3d.resources[vb_idx]);
    dd->vb_bytes         = g_r3d.resources[vb_idx].size_bytes;
    dd->ib_va            = (ib_idx >= 0) ? res_gpu_va(&g_r3d.resources[ib_idx]) : 0u;
    dd->ib_bytes         = (ib_idx >= 0) ? g_r3d.resources[ib_idx].size_bytes : 0u;
    dd->prim_type        = cmd->prim_type;
    dd->indexed          = cmd->indexed;
    dd->ib_fmt_u32       = cmd->ib_fmt_u32;
    dd->vertex_stride    = cmd->vertex_stride;
    dd->vertex_decl_mask = cmd->vertex_decl_mask;
    dd->base_vertex      = cmd->base_vertex;
    dd->start_index      = cmd->start_index;
    dd->prim_count       = cmd->prim_count;
    dd->num_vertices     = cmd->num_vertices;
    dd->instance_count   = 1u;

    /* Expand D3D9 TRIFAN (v0, v[k+1], v[k+2]) into a staging U32 TRILIST IB
     * in G7_3D_RES_POOL_VA for deterministic G15C VDM compatibility. */
    if (cmd->prim_type == G7_3D_PRIM_TRIFAN) {
        struct g73d_resource *trifan_r = NULL;
        uint32_t err, ib_off, k;
        uint8_t *dst_ib;

        err = ensure_internal_scratch(G73D_RES_ID_TRIFAN_IB,
                                      G73D_TRIFAN_IB_CAP_BYTES, &trifan_r);
        if (err != G7_3D_OK)
            return err;

        ib_off = g_r3d.trifan_ib_used_bytes;
        dst_ib = res_cpu_ptr(trifan_r) + ib_off;

        if (!cmd->indexed) {
            if ((uint64_t)cmd->start_index + (uint64_t)cmd->prim_count + 2u >
                    (uint64_t)cmd->num_vertices ||
                (uint64_t)cmd->num_vertices * (uint64_t)cmd->vertex_stride >
                    (uint64_t)g_r3d.resources[vb_idx].size_bytes)
                return r3d_fail(G7_3D_ERR_BOUNDS, 0);
            for (k = 0u; k < cmd->prim_count; ++k) {
                st_le32_u(dst_ib + (size_t)k * 12u + 0u, cmd->start_index);
                st_le32_u(dst_ib + (size_t)k * 12u + 4u, cmd->start_index + k + 1u);
                st_le32_u(dst_ib + (size_t)k * 12u + 8u, cmd->start_index + k + 2u);
            }
            dd->base_vertex = 0;
        } else {
            const struct g73d_resource *ib_r = &g_r3d.resources[ib_idx];
            uint32_t ib_elem_B = cmd->ib_fmt_u32 ? 4u : 2u;
            uint32_t src_cnt = cmd->prim_count + 2u;
            const uint8_t *src_base;
            uint32_t i0;

            if ((uint64_t)cmd->start_index + (uint64_t)src_cnt >
                (uint64_t)(ib_r->size_bytes / ib_elem_B))
                return r3d_fail(G7_3D_ERR_BOUNDS, 0);

            src_base = res_cpu_ptr(ib_r) + (size_t)cmd->start_index * ib_elem_B;
            i0 = cmd->ib_fmt_u32 ? ld_le32(src_base) : (uint32_t)ld_le16(src_base);
            for (k = 0u; k < cmd->prim_count; ++k) {
                uint32_t i1 = cmd->ib_fmt_u32
                                  ? ld_le32(src_base + (size_t)(k + 1u) * 4u)
                                  : (uint32_t)ld_le16(src_base + (size_t)(k + 1u) * 2u);
                uint32_t i2 = cmd->ib_fmt_u32
                                  ? ld_le32(src_base + (size_t)(k + 2u) * 4u)
                                  : (uint32_t)ld_le16(src_base + (size_t)(k + 2u) * 2u);
                st_le32_u(dst_ib + (size_t)k * 12u + 0u, i0);
                st_le32_u(dst_ib + (size_t)k * 12u + 4u, i1);
                st_le32_u(dst_ib + (size_t)k * 12u + 8u, i2);
            }
            dd->base_vertex = cmd->base_vertex;
        }

        g73d_clean_cached(g_r3d.vm.boot, dst_ib, (uint64_t)trifan_out_bytes);
        g_r3d.trifan_ib_used_bytes = (ib_off + trifan_out_bytes + 15u) & ~15u;

        dd->prim_type   = G7_3D_PRIM_TRILIST;
        dd->indexed     = 1u;
        dd->ib_fmt_u32  = 1u;
        dd->ib_va       = res_gpu_va(trifan_r) + ib_off;
        dd->ib_bytes    = trifan_out_bytes;
        dd->start_index = 0u;
    }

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
                dd->textures[s].gpu_va              = res_gpu_va(tr);
                dd->textures[s].kind                = tr->res_kind == G7_3D_RES_KIND_RT
                                                          ? G7_3D_TEX_KIND_2D : tr->kind;
                dd->textures[s].fmt                 = tr->res_kind == G7_3D_RES_KIND_RT
                                                          ? (tr->fmt == G7_3D_RT_FMT_XRGB8
                                                                 ? G7_3D_TEX_FMT_XRGB8
                                                                 : G7_3D_TEX_FMT_BGRA8)
                                                          : tr->fmt;
                dd->textures[s].width               = tr->width;
                dd->textures[s].height              = tr->height;
                dd->textures[s].depth_or_faces      = tr->depth_or_faces ? tr->depth_or_faces : 1u;
                dd->textures[s].mip_levels          = tr->mip_levels ? tr->mip_levels : 1u;
                dd->textures[s].linear_stride_B     = tr->gpu_pitch;
                dd->textures[s].linear              = tr->linear;
                dd->textures[s].page_aligned_layers = tr->page_aligned_layers;
                dd->textures[s].tiled_layout_val    = tiled_layout_val;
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
            if ((sc.flags & G7_3D_SHADER_FLAG_FFP) != 0u &&
                sc.vs_bc_bytes == 0u && sc.ps_bc_bytes == 0u) {
                if (resolve_ffp_shader_slot() < 0)
                    return r3d_fail(G7_3D_ERR_UNPINNED_SHADER, 0);
            } else if (find_shader_slot(sc.vs_sha256, sc.ps_sha256) < 0) {
                int resolved = 0;
#if G73D_USE_SHADER_BUNDLE
                const g7_r3d_shader_blob_t *pvs = NULL, *pps = NULL;
                if (resolve_pinned_stage_blobs(&sc, &pvs, &pps))
                    resolved = 1;
#endif
                if (!resolved) {
#if G73D_USE_RUNTIME_SHADER && G73D_USE_SHADER_BUNDLE
                    /* If guest supplied bytecode, defer to handle_set_shader() so
                     * SM 2.0 compiles or unsupported SM 3.0 cleanly soft-rejects
                     * with G7_3D_ERR_ENCODE. */
                    if (sc.vs_bc_bytes == 0u && sc.ps_bc_bytes == 0u)
                        return r3d_fail(G7_3D_ERR_UNPINNED_SHADER, 0);
#else
                    return r3d_fail(G7_3D_ERR_UNPINNED_SHADER, 0);
#endif
                }
            }
        }
        off += oh.size_bytes;
    }
    return G7_3D_OK;
}

static uint32_t finish_batch_error(uint32_t err, uint32_t draws_before,
                                   uint64_t gpu_us_before,
                                   uint32_t *draws_out, uint64_t *gpu_us_out,
                                   int *is_hard_fault_out)
{
    int hard = err_is_hard_fault(err);

    unpin_all_resources();
    g_r3d.pass.has_work                = 0;
    g_r3d.pass.draw_count              = 0u;
    g_r3d.pass.clear_color_en          = 0u;
    g_r3d.pass.clear_depth_en          = 0u;
    g_r3d.pass.clear_stencil_en        = 0u;
    g_r3d.pass.clear_use_rect          = 0u;
    g_r3d.pass.has_partial_clear_draw0 = 0u;
    g_r3d.trifan_ib_used_bytes         = 0u;
    g_r3d.pclear_vb_used_bytes         = 0u;
    g_r3d.busy                         = 0u;

    if (hard) {
        if (!g_r3d.hard_fault)
            g_r3d.fault_count++;
        g_r3d.hard_fault = 1u;
        g_r3d.faulted    = 1u;
        g_r3d.soft_fault = 0u;
    } else {
        g_r3d.soft_fault = 1u;
        g_r3d.fault_count++;
    }

    if (draws_out != NULL)
        *draws_out = (g_r3d.draw_count >= draws_before)
                         ? (g_r3d.draw_count - draws_before) : 0u;
    if (gpu_us_out != NULL)
        *gpu_us_out = (g_r3d.total_gpu_us >= gpu_us_before)
                          ? (g_r3d.total_gpu_us - gpu_us_before) : 0u;
    if (is_hard_fault_out != NULL)
        *is_hard_fault_out = hard;
    return err;
}

uint32_t g7_render3d_submit_buf(g7_render3d_ctx_t *ctx,
                                const void *cmd_buf, uint32_t cmd_bytes,
                                uint32_t *draws_out, uint64_t *gpu_us_out,
                                int *is_hard_fault_out)
{
    const uint8_t *raw = (const uint8_t *)cmd_buf;
    G7_3D_CMD_HEADER hdr;
    uint32_t batch_draws = 0u;
    uint32_t draws_before = g_r3d.draw_count;
    uint64_t gpu_us_before = g_r3d.total_gpu_us;
    uint32_t off, op_idx, err;

    if (draws_out != NULL)
        *draws_out = 0u;
    if (gpu_us_out != NULL)
        *gpu_us_out = 0u;
    if (is_hard_fault_out != NULL)
        *is_hard_fault_out = 0;

    if (ctx != NULL && ctx != &g_r3d)
        return r3d_fail(G7_3D_ERR_ARGUMENT, 0);

    if (g_r3d.hard_fault || g_r3d.faulted ||
        (g_r3d.vm.shared != NULL && g_r3d.vm.shared->faulted)) {
        g_r3d.hard_fault = 1u;
        g_r3d.faulted    = 1u;
        g_r3d.soft_fault = 0u;
        if (is_hard_fault_out != NULL)
            *is_hard_fault_out = 1;
        return r3d_fail(G7_3D_ERR_GPU_FAULT, 0);
    }
    if (!g_r3d.initialized || g_r3d.closed)
        return r3d_fail(G7_3D_ERR_STATE, 0);
    if (!boot_live(g_r3d.vm.boot)) {
        g_r3d.hard_fault = 1u;
        g_r3d.faulted    = 1u;
        g_r3d.soft_fault = 0u;
        if (is_hard_fault_out != NULL)
            *is_hard_fault_out = 1;
        return r3d_fail(G7_3D_ERR_GPU_FAULT, 0);
    }
    if (g_r3d.busy)
        return r3d_fail(G7_3D_ERR_BUSY, 0);

    /* Phase 1: Complete fail-closed ABI validation before mutating any state! */
    err = g7_3d_validate_batch(raw, cmd_bytes, &batch_draws);
    if (err != G7_3D_OK) {
        (void)r3d_fail(err, 0);
        return finish_batch_error(err, draws_before, gpu_us_before,
                                  draws_out, gpu_us_out, is_hard_fault_out);
    }
    g7_3d_abi_copy(&hdr, raw, sizeof(hdr));

    /* Phase 2: Attestation gate — reject unpinned shaders before touching pools! */
    err = precheck_batch_shaders(raw, &hdr);
    if (err != G7_3D_OK) {
        return finish_batch_error(err, draws_before, gpu_us_before,
                                  draws_out, gpu_us_out, is_hard_fault_out);
    }

    g_r3d.busy                         = 1u;
    g_r3d.pass.has_work                = 0;
    g_r3d.pass.draw_count              = 0u;
    g_r3d.pass.clear_color_en          = 0u;
    g_r3d.pass.clear_depth_en          = 0u;
    g_r3d.pass.clear_stencil_en        = 0u;
    g_r3d.pass.clear_use_rect          = 0u;
    g_r3d.pass.has_partial_clear_draw0 = 0u;
    g_r3d.trifan_ib_used_bytes         = 0u;
    g_r3d.pclear_vb_used_bytes         = 0u;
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
            return finish_batch_error(err, draws_before, gpu_us_before,
                                      draws_out, gpu_us_out, is_hard_fault_out);
        }
        off += oh.size_bytes;
    }

    if (g_r3d.pass.has_work) {
        err = flush_render_pass();
        if (err != G7_3D_OK) {
            return finish_batch_error(err, draws_before, gpu_us_before,
                                      draws_out, gpu_us_out, is_hard_fault_out);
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
                return finish_batch_error(err, draws_before, gpu_us_before,
                                          draws_out, gpu_us_out, is_hard_fault_out);
            }
        }
    }

    unpin_all_resources();
    g_r3d.busy          = 0u;
    g_r3d.soft_fault    = 0u;
    g_r3d.completed_seq = hdr.seq;
    g_r3d.batch_count++;
    g_r3d.last_err      = G7_3D_OK;

    if (draws_out != NULL)
        *draws_out = (g_r3d.draw_count >= draws_before)
                         ? (g_r3d.draw_count - draws_before) : 0u;
    if (gpu_us_out != NULL)
        *gpu_us_out = (g_r3d.total_gpu_us >= gpu_us_before)
                          ? (g_r3d.total_gpu_us - gpu_us_before) : 0u;
    if (is_hard_fault_out != NULL)
        *is_hard_fault_out = 0;
    return G7_3D_OK;
}

uint32_t g7_render3d_submit_batch(const void *cmd_buf, uint32_t cmd_bytes)
{
    return g7_render3d_submit_buf(&g_r3d, cmd_buf, cmd_bytes, NULL, NULL, NULL);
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
        return g_r3d.initialized ? G7_3D_CAPS_DEFAULT : 0u;
    case G7_3D_REG_STATUS:
        if (!g_r3d.initialized)
            return g_r3d.hard_fault ? G7_3D_STATUS_FAULT : 0u;
        if (g_r3d.hard_fault || g_r3d.faulted)
            return G7_3D_STATUS_FAULT;
        if (g_r3d.busy)
            return G7_3D_STATUS_BUSY;
        if (g_r3d.soft_fault)
            return G7_3D_STATUS_IDLE | G7_3D_STATUS_FAULT;
        return G7_3D_STATUS_IDLE;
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

static void r3d_publish_ram_status(uint64_t ring_gpa,
                                   uint32_t done_seq,
                                   uint32_t status,
                                   uint32_t last_err)
{
    uint32_t blk[3];
    if (ring_gpa == 0u || (ring_gpa & UINT64_C(0xfff)) != 0u ||
        g_r3d.guest_ops.copy_guest == NULL ||
        !g7_3d_gpa_range_valid(ring_gpa + G7_3D_RAM_STATUS_OFF, sizeof(blk)))
        return;
    blk[0] = done_seq;
    blk[1] = status;
    blk[2] = last_err;
    (void)g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context,
                                     ring_gpa + G7_3D_RAM_STATUS_OFF,
                                     blk, (uint32_t)sizeof(blk), 0u);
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
        if (!g_r3d.initialized || g_r3d.closed || g_r3d.hard_fault || g_r3d.faulted) {
            uint32_t err = (g_r3d.hard_fault || g_r3d.faulted)
                               ? G7_3D_ERR_GPU_FAULT : G7_3D_ERR_STATE;
            (void)r3d_fail(err, 0);
            r3d_publish_ram_status(gpa, g_r3d.completed_seq,
                                   g7_render3d_mmio_read(G7_3D_REG_STATUS), err);
            break;
        }
        if (len < (uint32_t)sizeof(G7_3D_CMD_HEADER) || len > G7_3D_RING_MAX_BYTES ||
            !g7_3d_gpa_range_valid(gpa, (uint64_t)len)) {
            g_r3d.soft_fault = 1u;
            g_r3d.fault_count++;
            (void)r3d_fail(G7_3D_ERR_BOUNDS, 0);
            r3d_publish_ram_status(gpa, g_r3d.completed_seq,
                                   G7_3D_STATUS_IDLE | G7_3D_STATUS_FAULT, G7_3D_ERR_BOUNDS);
            break;
        }
        if (g_r3d.guest_ops.copy_guest(g_r3d.guest_ops.context, gpa,
                                       g_r3d.ring_staging, len, 1u) != 0) {
            g_r3d.soft_fault = 1u;
            g_r3d.fault_count++;
            (void)r3d_fail(G7_3D_ERR_GUEST_MEM, -1);
            r3d_publish_ram_status(gpa, g_r3d.completed_seq,
                                   G7_3D_STATUS_IDLE | G7_3D_STATUS_FAULT, G7_3D_ERR_GUEST_MEM);
            break;
        }
        (void)g7_render3d_submit_buf(&g_r3d, g_r3d.ring_staging, len, NULL, NULL, NULL);
        r3d_publish_ram_status(gpa, g_r3d.completed_seq,
                               g7_render3d_mmio_read(G7_3D_REG_STATUS), g_r3d.last_err);
        break;
    }
    case G7_3D_REG_RESET:
        if (value == G7_3D_RESET_MAGIC) {
            uint64_t gpa = (uint64_t)g_r3d.reg_ring_gpa_lo |
                           ((uint64_t)g_r3d.reg_ring_gpa_hi << 32);
            (void)g7_render3d_reset_soft(&g_r3d);
            r3d_publish_ram_status(gpa, g_r3d.completed_seq,
                                   g7_render3d_mmio_read(G7_3D_REG_STATUS), g_r3d.last_err);
        }
        break;
    default:
        break;
    }
}

/* ---- Soft Reset, Fault Query, Close & Status Telemetry ------------------ */

int g7_render3d_reset_soft(g7_render3d_ctx_t *ctx)
{
    uint32_t i;

    if (ctx != NULL && ctx != &g_r3d)
        return -1;
    /* Terminal hardware/GMMU faults remain latched until reboot. */
    if (g_r3d.hard_fault || g_r3d.faulted ||
        (g_r3d.vm.shared != NULL && g_r3d.vm.shared->faulted)) {
        g_r3d.hard_fault = 1u;
        g_r3d.faulted    = 1u;
        g_r3d.soft_fault = 0u;
        (void)r3d_fail(G7_3D_ERR_GPU_FAULT, 0);
        return -1;
    }
    if (!g_r3d.initialized || g_r3d.closed) {
        (void)r3d_fail(G7_3D_ERR_STATE, 0);
        return -1;
    }
    if (g_r3d.busy) {
        (void)r3d_fail(G7_3D_ERR_BUSY, 0);
        return -1;
    }

    for (i = 0u; i < G7_3D_MAX_CACHED_RESOURCES; ++i) {
        if (g_r3d.resources[i].in_use) {
            release_resource_pages(&g_r3d.resources[i]);
            memset(&g_r3d.resources[i], 0, sizeof(g_r3d.resources[i]));
        }
    }
    memset(&g_r3d.pass, 0, sizeof(g_r3d.pass));
    g_r3d.pass.color_slot      = -1;
    g_r3d.pass.depth_slot      = -1;
    g_r3d.pass.shader_slot     = -1;
    g_r3d.trifan_ib_used_bytes = 0u;
    g_r3d.pclear_vb_used_bytes = 0u;
    g_r3d.soft_fault           = 0u;
    g_r3d.last_err             = G7_3D_OK;
    g_r3d.last_upstream_status = 0;
    return 0;
}

int g7_render3d_is_hard_faulted(const g7_render3d_ctx_t *ctx)
{
    if (ctx != NULL && ctx != &g_r3d)
        return 1;
    return (g_r3d.hard_fault || g_r3d.faulted ||
            (g_r3d.vm.shared != NULL && g_r3d.vm.shared->faulted)) ? 1 : 0;
}

uint32_t g7_render3d_reset(void)
{
    if (g_r3d.hard_fault || g_r3d.faulted ||
        (g_r3d.vm.shared != NULL && g_r3d.vm.shared->faulted))
        return r3d_fail(G7_3D_ERR_GPU_FAULT, 0);
    if (!g_r3d.initialized || g_r3d.closed)
        return r3d_fail(G7_3D_ERR_STATE, 0);
    if (g_r3d.busy)
        return r3d_fail(G7_3D_ERR_BUSY, 0);
    return (g7_render3d_reset_soft(&g_r3d) == 0) ? G7_3D_OK : g_r3d.last_err;
}

void g7_render3d_close(void)
{
    if (!g_r3d.initialized && g_r3d.closed)
        return;
    if (g_r3d.busy && !g_r3d.hard_fault) {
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
        if (g_r3d.resources[i].in_use && g_r3d.resources[i].resident &&
            g_r3d.resources[i].res_kind != G73D_RES_KIND_INTERNAL) {
            res_cnt++;
            if (g_r3d.resources[i].is_shared_external)
                shared_cnt++;
        }
    }
    out->initialized          = g_r3d.initialized;
    out->closed               = g_r3d.closed;
    out->faulted              = g_r3d.hard_fault;
    out->busy                 = g_r3d.busy;
    out->context              = g_r3d.vm.context;
    out->verified_pages       = g_r3d.verified_pages;
    out->caps                 = g_r3d.initialized ? G7_3D_CAPS_DEFAULT : 0u;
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
