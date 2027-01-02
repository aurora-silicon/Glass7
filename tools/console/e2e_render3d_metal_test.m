// SPDX-License-Identifier: MIT
// Real Apple Silicon Metal GPU E2E Test Suite for Glass7 Render3D v2
// (render3d_abi.h + render3d_metal.{h,m} + g7_render3d.metal + G7Render3dHost.inc).
//
// Exercises the exact P2A render3d_abi.h BAR2 +0x640..+0x67C register protocol
// and 'G7D3' command packets over a checked guest physical memory arena and
// emits a verifiable JSON artifact (via --json, G7_R3D_E2E_JSON, or temp dir).

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <CommonCrypto/CommonDigest.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "render3d_metal.h"
#include "G7Render3dHost.inc"

/* ---- Checked Simulated Guest Physical RAM (32 MiB) ---------------------- */

#define MOCK_RAM_BASE  0x00100000ULL
#define MOCK_RAM_SIZE  (32ULL * 1024ULL * 1024ULL)

typedef struct MockGuestRam {
    uint8_t *mem;
    uint64_t base_gpa;
    uint64_t size;
    uint64_t alloc_cursor; /* Bump allocator for guest payloads */
    uint32_t sync2d_to_cpu_calls;
    uint32_t sync2d_from_cpu_calls;
} MockGuestRam;

static int mock_guest_read(void *ctx, uint64_t gpa, void *dst, uint32_t bytes)
{
    MockGuestRam *r = (MockGuestRam *)ctx;
    if (!r || !dst || bytes == 0u || gpa < r->base_gpa) return -1;
    uint64_t off = gpa - r->base_gpa;
    if (off > r->size || (uint64_t)bytes > r->size - off) return -1;
    memcpy(dst, r->mem + off, bytes);
    return 0;
}

static int mock_guest_write(void *ctx, uint64_t gpa, const void *src, uint32_t bytes)
{
    MockGuestRam *r = (MockGuestRam *)ctx;
    if (!r || !src || bytes == 0u || gpa < r->base_gpa) return -1;
    uint64_t off = gpa - r->base_gpa;
    if (off > r->size || (uint64_t)bytes > r->size - off) return -1;
    memcpy(r->mem + off, src, bytes);
    return 0;
}

static int mock_sync_2d(void *ctx, uint32_t surf_id, uint32_t dir)
{
    MockGuestRam *r = (MockGuestRam *)ctx;
    if (!r || surf_id == 0u) return 0;
    if (dir == G7_3D_SYNC2D_TO_CPU) r->sync2d_to_cpu_calls++;
    else if (dir == G7_3D_SYNC2D_FROM_CPU) r->sync2d_from_cpu_calls++;
    return 0;
}

/* Upload arbitrary guest payload into bump-allocated guest RAM region */
static uint64_t guest_stage(MockGuestRam *ram, const void *data, uint32_t bytes)
{
    uint64_t aligned = (ram->alloc_cursor + 15ULL) & ~15ULL;
    if (aligned + bytes > ram->size) {
        fprintf(stderr, "FATAL: mock guest RAM exhausted\n");
        exit(2);
    }
    memcpy(ram->mem + aligned, data, bytes);
    ram->alloc_cursor = aligned + bytes;
    return ram->base_gpa + aligned;
}

/* ---- Command Batch Builder matching P2A render3d_abi.h 1:1 -------------- */

typedef struct BatchBuilder {
    uint8_t  buf[G7_3D_RING_MAX_BYTES];
    uint32_t pos;
    uint32_t op_count;
} BatchBuilder;

static void bb_begin(BatchBuilder *bb, uint32_t seq, uint32_t flags)
{
    memset(bb, 0, sizeof(*bb));
    G7_3D_CMD_HEADER hdr = {0};
    hdr.magic   = G7_RENDER_3D_MAGIC;
    hdr.version = G7_RENDER_3D_VERSION;
    hdr.seq     = seq;
    hdr.flags   = flags;
    memcpy(bb->buf, &hdr, sizeof(hdr));
    bb->pos = (uint32_t)sizeof(hdr);
    bb->op_count = 0u;
}

static void bb_append_op(BatchBuilder *bb, uint16_t opcode, uint32_t flags,
                         const void *cmd_struct, uint16_t struct_bytes)
{
    if (bb->pos + struct_bytes > G7_3D_RING_MAX_BYTES || (struct_bytes & 7u) != 0u) {
        fprintf(stderr, "FATAL: batch builder overflow/alignment\n");
        exit(2);
    }
    uint8_t *dst = bb->buf + bb->pos;
    memcpy(dst, cmd_struct, struct_bytes);
    G7_3D_OP_HDR oh;
    oh.opcode = opcode;
    oh.size_bytes = struct_bytes;
    oh.flags = flags;
    memcpy(dst, &oh, sizeof(oh));
    bb->pos += struct_bytes;
    bb->op_count++;
}

static uint32_t bb_finish(BatchBuilder *bb)
{
    G7_3D_CMD_HEADER hdr;
    memcpy(&hdr, bb->buf, sizeof(hdr));
    hdr.op_count = bb->op_count;
    hdr.total_bytes = bb->pos;
    memcpy(bb->buf, &hdr, sizeof(hdr));
    return bb->pos;
}

static uint32_t bar2_submit(G7_RENDER3D_BAR2_STATE *bar2,
                            MockGuestRam *ram,
                            uint64_t ring_gpa,
                            BatchBuilder *bb,
                            uint32_t seq)
{
    uint32_t len = bb_finish(bb);
    if (mock_guest_write(ram, ring_gpa, bb->buf, len) != 0)
        return G7_3D_ERR_GUEST_MEM;
    g7_r3d_bar2_mmio(bar2, G7_3D_REG_RING_GPA_LO, 1, (uint32_t)(ring_gpa & 0xFFFFFFFFu));
    g7_r3d_bar2_mmio(bar2, G7_3D_REG_RING_GPA_HI, 1, (uint32_t)(ring_gpa >> 32u));
    g7_r3d_bar2_mmio(bar2, G7_3D_REG_RING_BYTES,  1, len);
    g7_r3d_bar2_mmio(bar2, G7_3D_REG_DOORBELL,    1, seq);
    return g7_r3d_bar2_mmio(bar2, G7_3D_REG_LAST_ERR, 0, 0);
}

static void init_default_state(G7_3D_CMD_SET_STATE *st, uint32_t w, uint32_t h)
{
    memset(st, 0, sizeof(*st));
    st->vp_x_bits        = g7_3d_f32_to_bits(0.0f);
    st->vp_y_bits        = g7_3d_f32_to_bits(0.0f);
    st->vp_w_bits        = g7_3d_f32_to_bits((float)w);
    st->vp_h_bits        = g7_3d_f32_to_bits((float)h);
    st->vp_minz_bits     = G7_3D_F32_ZERO;
    st->vp_maxz_bits     = G7_3D_F32_ONE;
    st->depth_enable     = 0u;
    st->depth_write      = 0u;
    st->depth_func       = G7_3D_CMP_LEQUAL;
    st->stencil_func     = G7_3D_CMP_ALWAYS;
    st->stencil_read_mask  = 0xFFu;
    st->stencil_write_mask = 0xFFu;
    st->blend_src        = G7_3D_BLEND_ONE;
    st->blend_dst        = G7_3D_BLEND_ZERO;
    st->blend_op         = G7_3D_BLENDOP_ADD;
    st->blend_src_alpha  = G7_3D_BLEND_ONE;
    st->blend_dst_alpha  = G7_3D_BLEND_ZERO;
    st->blend_op_alpha   = G7_3D_BLENDOP_ADD;
    st->color_write_mask = 0x0Fu;
    st->cull_mode        = G7_3D_CULL_NONE;
    st->alpha_test_func  = G7_3D_CMP_ALWAYS;
    st->blend_factor_argb = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < G7_3D_MAX_SAMPLERS; ++i)
        st->samplers[i].max_aniso = 1u;
}

static void init_ffp_shader(G7_3D_CMD_SET_SHADER *sh)
{
    memset(sh, 0, sizeof(*sh));
    memset(sh->vs_sha256, G7_3D_FFP_TAG_BYTE, 32u);
    memset(sh->ps_sha256, G7_3D_FFP_TAG_BYTE, 32u);
    sh->flags = G7_3D_SHADER_FLAG_FFP;
}

/* ---- Vertex & Pixel Helpers --------------------------------------------- */

typedef struct VertPosCol {
    float    x, y, z;
    uint32_t color; /* 0xAARRGGBB */
} VertPosCol;

typedef struct VertPosColUv2 {
    float    x, y, z;
    uint32_t color;
    float    u, v;
} VertPosColUv2;

static int channel_near(uint32_t px, int r, int g, int b, int a, int tol)
{
    int pa = (int)((px >> 24u) & 0xFFu);
    int pr = (int)((px >> 16u) & 0xFFu);
    int pg = (int)((px >>  8u) & 0xFFu);
    int pb = (int)( px         & 0xFFu);
    return (abs(pr - r) <= tol) && (abs(pg - g) <= tol) &&
           (abs(pb - b) <= tol) && (abs(pa - a) <= tol);
}

static uint32_t read_pixel(const MockGuestRam *ram, uint64_t fb_gpa,
                           uint32_t pitch_bytes, uint32_t x, uint32_t y)
{
    uint64_t off = (fb_gpa - ram->base_gpa) + (uint64_t)y * pitch_bytes + (uint64_t)x * 4u;
    uint32_t px = 0u;
    memcpy(&px, ram->mem + off, 4u);
    return px;
}

/* ---- D3D9 SM 2.0 / SM 3.0 Bytecode Token Encoders ----------------------- */

static uint32_t enc_op(uint32_t op, uint32_t inst_len, uint32_t ctrl)
{
    return (op & 0xFFFFu) | ((ctrl & 0xFFu) << 16u) | ((inst_len & 0xFu) << 24u);
}

static uint32_t enc_dst(uint32_t rt, uint32_t rn, uint32_t wmask, uint32_t sat)
{
    return 0x80000000u |
           ((rt & 7u) << 28u) |
           (((rt >> 3u) & 3u) << 11u) |
           (rn & 0x7FFu) |
           ((wmask & 0xFu) << 16u) |
           (sat ? 0x00100000u : 0u);
}

static uint32_t enc_src(uint32_t rt, uint32_t rn, uint32_t swz, uint32_t mod)
{
    return 0x80000000u |
           ((rt & 7u) << 28u) |
           (((rt >> 3u) & 3u) << 11u) |
           (rn & 0x7FFu) |
           ((swz & 0xFFu) << 16u) |
           ((mod & 0xFu) << 24u);
}

static uint32_t enc_dcl_usage(uint32_t usage, uint32_t usage_idx)
{
    return 0x80000000u | (usage & 0x1Fu) | ((usage_idx & 0xFu) << 16u);
}

/* ---- Global BAR2 State (static .bss) ------------------------------------ */
static G7_RENDER3D_BAR2_STATE g_bar2;

int main(int argc, char **argv)
{
    @autoreleasepool {
        printf("=== Glass7 Render3D v2 Host Metal E2E Suite (render3d_abi.h 1:1) ===\n");

        const char *shader_arg = NULL;
        const char *json_arg = NULL;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--shader") == 0 && i + 1 < argc) {
                shader_arg = argv[++i];
            } else if (strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
                json_arg = argv[++i];
            } else if (argv[i][0] != '-') {
                size_t len = strlen(argv[i]);
                if (len >= 6u && strcmp(argv[i] + len - 6u, ".metal") == 0 && !shader_arg)
                    shader_arg = argv[i];
                else if (len >= 5u && strcmp(argv[i] + len - 5u, ".json") == 0 && !json_arg)
                    json_arg = argv[i];
            }
        }

        const char *shader_path = shader_arg ? shader_arg : getenv("G7_RENDER3D_METAL_PATH");
        NSString *defaultJsonNs = [NSTemporaryDirectory() stringByAppendingPathComponent:@"render3d_metal_e2e.json"];
        const char *env_json = getenv("G7_R3D_E2E_JSON");
        const char *json_path = json_arg ? json_arg
                              : ((env_json && env_json[0] != '\0') ? env_json : defaultJsonNs.UTF8String);

        MockGuestRam ram;
        memset(&ram, 0, sizeof(ram));
        ram.base_gpa = MOCK_RAM_BASE;
        ram.size = MOCK_RAM_SIZE;
        ram.mem = (uint8_t *)calloc(1, (size_t)MOCK_RAM_SIZE);
        if (!ram.mem) {
            fprintf(stderr, "FATAL: failed to allocate 32 MiB mock guest RAM\n");
            return 1;
        }

        /* Memory map inside 32 MiB mock guest RAM:
         *   +0x000000..+0x040000: Command ring (256 KiB)
         *   +0x100000..+0x900000: Framebuffer readback arena (8 MiB, covers 1728x1117x4)
         *   +0xA00000..+0x2000000: Bump-allocated guest VB/IB/Tex/Shader/Const payloads */
        const uint64_t RING_GPA = MOCK_RAM_BASE + 0x000000ULL;
        const uint64_t FB_GPA   = MOCK_RAM_BASE + 0x100000ULL;
        ram.alloc_cursor        = 0xA00000ULL;

        g7_r3d_host_ops ops = { &ram, mock_guest_read, mock_guest_write, mock_sync_2d };

        /* Verify default SM3+SHARED_VM-masked caps (0x07F) and opt-in SM3 caps (0x0FF). */
        const char *orig_sm3_env = getenv("G7_3D_ENABLE_SM3");
        NSString *saved_sm3_env = orig_sm3_env ? [NSString stringWithUTF8String:orig_sm3_env] : nil;

        unsetenv("G7_3D_ENABLE_SM3");
        uint32_t init_err = g7_r3d_bar2_init(&g_bar2, NULL, NULL, shader_path, &ops);
        if (init_err != G7_3D_OK) {
            fprintf(stderr, "FATAL: g7_r3d_bar2_init failed err=%u\n", init_err);
            return 1;
        }

        /* Probe opt-in G7_3D_ENABLE_SM3=1 on a secondary context, then restore env. */
        uint32_t optin_caps = 0u;
        {
            setenv("G7_3D_ENABLE_SM3", "1", 1);
            uint32_t optin_err = G7_3D_OK;
            g7_r3d_ctx *optin_ctx = g7_r3d_metal_create(NULL, NULL, shader_path, &ops, &optin_err);
            if (optin_ctx && optin_err == G7_3D_OK) {
                optin_caps = g7_r3d_metal_get_caps(optin_ctx);
                g7_r3d_metal_destroy(optin_ctx);
            }
            if (saved_sm3_env)
                setenv("G7_3D_ENABLE_SM3", saved_sm3_env.UTF8String, 1);
            else
                unsetenv("G7_3D_ENABLE_SM3");
        }

        /* ---- Probe BAR2 +0x640..+0x64C ---- */
        uint32_t reg_id     = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_ID, 0, 0);
        uint32_t reg_ver    = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_VERSION, 0, 0);
        uint32_t reg_caps   = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_CAPS, 0, 0);
        uint32_t reg_status = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_STATUS, 0, 0);
        const uint32_t expected_optin_caps = G7_3D_CAPS_ALL_V2 & ~G7_3D_CAP_SHARED_VM_WITH_2D;
        const uint32_t expected_default_caps = expected_optin_caps & ~G7_3D_CAP_SM3_DYNAMIC;
        BOOL bar2_ok = (reg_id == G7_3D_ID &&
                        reg_ver == G7_3D_VERSION &&
                        reg_caps == expected_default_caps &&
                        optin_caps == expected_optin_caps &&
                        reg_status == G7_3D_STATUS_IDLE);

        g7_r3d_metal_stats init_stats;
        g7_r3d_metal_get_stats(g_bar2.engine, &init_stats);
        printf("[BAR2] id=0x%08X ver=0x%08X caps=0x%08X(optin=0x%08X) status=%u gpu=\"%s\" bc_hw=%u d24s8=%u -> %s\n",
               reg_id, reg_ver, reg_caps, optin_caps, reg_status, init_stats.device_name,
               init_stats.supports_bc_compression, init_stats.depth24_stencil8_supported,
               bar2_ok ? "PASS" : "FAIL");

        uint32_t seq = 0u;
        BatchBuilder *bb = (BatchBuilder *)malloc(sizeof(BatchBuilder));
        if (!bb) return 1;

        /* =================================================================
         * TEST 1: Arbitrary-Resolution (320x240 and 1728x1117) Clear +
         *         Indexed Lit 3D Quad + Hardware Depth Occlusion + Flip
         * ================================================================= */
        BOOL t1_320_ok = NO, t1_flip_ok = NO, t1_1728_ok = NO;
        uint32_t t1_320_bg = 0, t1_320_outer = 0, t1_320_center = 0, t1_320_flipped = 0;
        uint32_t t1_1728_bg = 0, t1_1728_outer = 0, t1_1728_center = 0;
        {
            const VertPosCol verts[8] = {
                /* Quad A (back, z=0.7, GREEN) */
                {-0.6f,  0.6f, 0.7f, 0xFF00FF00u},
                { 0.6f,  0.6f, 0.7f, 0xFF00FF00u},
                { 0.6f, -0.6f, 0.7f, 0xFF00FF00u},
                {-0.6f, -0.6f, 0.7f, 0xFF00FF00u},
                /* Quad B (front, z=0.3, RED) */
                {-0.3f,  0.3f, 0.3f, 0xFFFF0000u},
                { 0.3f,  0.3f, 0.3f, 0xFFFF0000u},
                { 0.3f, -0.3f, 0.3f, 0xFFFF0000u},
                {-0.3f, -0.3f, 0.3f, 0xFFFF0000u},
            };
            const uint16_t indices[12] = { 0,1,2, 0,2,3,  4,5,6, 4,6,7 };
            uint64_t vb_gpa = guest_stage(&ram, verts, sizeof(verts));
            uint64_t ib_gpa = guest_stage(&ram, indices, sizeof(indices));

            /* Batch 1: 320x240 clear + draw front RED then back GREEN with LEQUAL */
            bb_begin(bb, ++seq, 0u);

            G7_3D_CMD_BIND_RT brt = {0};
            brt.color.surf_id = 1u; brt.color.flags = G7_3D_RT_FLAG_STORE | G7_3D_RT_FLAG_SHARED_2D;
            brt.color.gpa = FB_GPA; brt.color.w = 320u; brt.color.h = 240u;
            brt.color.pitch = 320u * 4u; brt.color.fmt = G7_3D_RT_FMT_BGRA8;
            brt.depth.surf_id = 10u; brt.depth.flags = G7_3D_RT_FLAG_STORE;
            brt.depth.w = 320u; brt.depth.h = 240u; brt.depth.fmt = G7_3D_RT_FMT_D24S8;
            bb_append_op(bb, G7_3D_OP_BIND_RT, 0u, &brt, sizeof(brt));

            G7_3D_CMD_CLEAR clr = {0};
            clr.color_argb = 0xFF102030u;
            clr.depth_f32_bits = G7_3D_F32_ONE;
            clr.stencil_u8 = 0u;
            bb_append_op(bb, G7_3D_OP_CLEAR,
                         G7_3D_CLEAR_COLOR | G7_3D_CLEAR_DEPTH | G7_3D_CLEAR_STENCIL,
                         &clr, sizeof(clr));

            G7_3D_CMD_UPLOAD_BUF uvb = {0};
            uvb.buf_id = 1u; uvb.kind = G7_3D_BUF_KIND_VB; uvb.gpa = vb_gpa;
            uvb.size_bytes = sizeof(verts); uvb.stride = sizeof(VertPosCol);
            bb_append_op(bb, G7_3D_OP_UPLOAD_BUF, 0u, &uvb, sizeof(uvb));

            G7_3D_CMD_UPLOAD_BUF uib = {0};
            uib.buf_id = 2u; uib.kind = G7_3D_BUF_KIND_IB; uib.gpa = ib_gpa;
            uib.size_bytes = sizeof(indices); uib.stride = 2u;
            bb_append_op(bb, G7_3D_OP_UPLOAD_BUF, 0u, &uib, sizeof(uib));

            G7_3D_CMD_SET_SHADER ffp;
            init_ffp_shader(&ffp);
            bb_append_op(bb, G7_3D_OP_SET_SHADER, 0u, &ffp, sizeof(ffp));

            G7_3D_CMD_SET_STATE st;
            init_default_state(&st, 320u, 240u);
            st.depth_enable = 1u; st.depth_write = 1u; st.depth_func = G7_3D_CMP_LEQUAL;
            bb_append_op(bb, G7_3D_OP_SET_STATE, 0u, &st, sizeof(st));

            G7_3D_CMD_DRAW drw = {0};
            drw.prim_type = G7_3D_PRIM_TRILIST; drw.indexed = 1u;
            drw.vb_id = 1u; drw.ib_id = 2u; drw.ib_fmt_u32 = 0u;
            drw.vertex_stride = sizeof(VertPosCol);
            drw.vertex_decl_mask = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE;
            drw.start_index = 6u; drw.prim_count = 2u; drw.num_vertices = 8u;
            bb_append_op(bb, G7_3D_OP_DRAW, 0u, &drw, sizeof(drw)); /* Front RED */

            drw.start_index = 0u;
            bb_append_op(bb, G7_3D_OP_DRAW, 0u, &drw, sizeof(drw)); /* Back GREEN */

            G7_3D_CMD_SYNC_READ sr = {0};
            sr.surf_id = 1u; sr.pitch = 320u * 4u; sr.dst_gpa = FB_GPA;
            sr.w = 320u; sr.h = 240u; sr.fmt = G7_3D_RT_FMT_BGRA8;
            bb_append_op(bb, G7_3D_OP_SYNC_READ, 0u, &sr, sizeof(sr));

            uint32_t err1 = bar2_submit(&g_bar2, &ram, RING_GPA, bb, seq);
            t1_320_bg     = read_pixel(&ram, FB_GPA, 320u * 4u, 4u, 4u);
            t1_320_outer  = read_pixel(&ram, FB_GPA, 320u * 4u, 80u, 120u);
            t1_320_center = read_pixel(&ram, FB_GPA, 320u * 4u, 160u, 120u);
            t1_320_ok = (err1 == G7_3D_OK &&
                         t1_320_bg == 0xFF102030u &&
                         t1_320_outer == 0xFF00FF00u &&
                         t1_320_center == 0xFFFF0000u &&
                         ram.sync2d_from_cpu_calls >= 1u);

            /* Batch 2: Flip depth func to GREATER (no clear!) -> back GREEN now wins center! */
            bb_begin(bb, ++seq, 0u);
            st.depth_func = G7_3D_CMP_GREATER;
            bb_append_op(bb, G7_3D_OP_SET_STATE, 0u, &st, sizeof(st));
            drw.start_index = 0u;
            bb_append_op(bb, G7_3D_OP_DRAW, 0u, &drw, sizeof(drw));
            bb_append_op(bb, G7_3D_OP_SYNC_READ, 0u, &sr, sizeof(sr));

            uint32_t err2 = bar2_submit(&g_bar2, &ram, RING_GPA, bb, seq);
            t1_320_flipped = read_pixel(&ram, FB_GPA, 320u * 4u, 160u, 120u);
            t1_flip_ok = (err2 == G7_3D_OK && t1_320_flipped == 0xFF00FF00u);

            /* Batch 3: Arbitrary non-POT resolution 1728x1117 + D32F depth occlusion + TRIFAN */
            const VertPosCol verts1728[8] = {
                {-0.7f,  0.7f, 0.75f, 0xFFE0D020u},
                { 0.7f,  0.7f, 0.75f, 0xFFE0D020u},
                { 0.7f, -0.7f, 0.75f, 0xFFE0D020u},
                {-0.7f, -0.7f, 0.75f, 0xFFE0D020u},
                {-0.25f,  0.25f, 0.25f, 0xFF2060E0u},
                { 0.25f,  0.25f, 0.25f, 0xFF2060E0u},
                { 0.25f, -0.25f, 0.25f, 0xFF2060E0u},
                {-0.25f, -0.25f, 0.25f, 0xFF2060E0u},
            };
            uint64_t vb1728_gpa = guest_stage(&ram, verts1728, sizeof(verts1728));

            bb_begin(bb, ++seq, 0u);
            G7_3D_CMD_BIND_RT brt2 = {0};
            brt2.color.surf_id = 2u; brt2.color.flags = G7_3D_RT_FLAG_STORE;
            brt2.color.gpa = FB_GPA; brt2.color.w = 1728u; brt2.color.h = 1117u;
            brt2.color.pitch = 1728u * 4u; brt2.color.fmt = G7_3D_RT_FMT_BGRA8;
            brt2.depth.surf_id = 11u; brt2.depth.flags = G7_3D_RT_FLAG_STORE;
            brt2.depth.w = 1728u; brt2.depth.h = 1117u; brt2.depth.fmt = G7_3D_RT_FMT_D32F;
            bb_append_op(bb, G7_3D_OP_BIND_RT, 0u, &brt2, sizeof(brt2));

            clr.color_argb = 0xFF081018u;
            bb_append_op(bb, G7_3D_OP_CLEAR, G7_3D_CLEAR_COLOR | G7_3D_CLEAR_DEPTH, &clr, sizeof(clr));

            uvb.buf_id = 3u; uvb.gpa = vb1728_gpa; uvb.size_bytes = sizeof(verts1728);
            bb_append_op(bb, G7_3D_OP_UPLOAD_BUF, 0u, &uvb, sizeof(uvb));

            init_default_state(&st, 1728u, 1117u);
            st.depth_enable = 1u; st.depth_write = 1u; st.depth_func = G7_3D_CMP_LEQUAL;
            bb_append_op(bb, G7_3D_OP_SET_STATE, 0u, &st, sizeof(st));

            /* Front BLUE quad via indexed tri-list */
            drw.vb_id = 3u; drw.start_index = 6u;
            bb_append_op(bb, G7_3D_OP_DRAW, 0u, &drw, sizeof(drw));

            /* Back YELLOW quad via non-indexed TRIFAN */
            G7_3D_CMD_DRAW fan = {0};
            fan.prim_type = G7_3D_PRIM_TRIFAN; fan.indexed = 0u;
            fan.vb_id = 3u; fan.vertex_stride = sizeof(VertPosCol);
            fan.vertex_decl_mask = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE;
            fan.start_index = 0u; fan.prim_count = 2u; fan.num_vertices = 4u;
            bb_append_op(bb, G7_3D_OP_DRAW, 0u, &fan, sizeof(fan));

            G7_3D_CMD_SYNC_READ sr2 = {0};
            sr2.surf_id = 2u; sr2.pitch = 1728u * 4u; sr2.dst_gpa = FB_GPA;
            sr2.w = 1728u; sr2.h = 1117u; sr2.fmt = G7_3D_RT_FMT_BGRA8;
            bb_append_op(bb, G7_3D_OP_SYNC_READ, 0u, &sr2, sizeof(sr2));

            uint32_t err3 = bar2_submit(&g_bar2, &ram, RING_GPA, bb, seq);
            t1_1728_bg     = read_pixel(&ram, FB_GPA, 1728u * 4u, 5u, 5u);
            t1_1728_outer  = read_pixel(&ram, FB_GPA, 1728u * 4u, 450u, 558u);
            t1_1728_center = read_pixel(&ram, FB_GPA, 1728u * 4u, 864u, 558u);
            t1_1728_ok = (err3 == G7_3D_OK &&
                          t1_1728_bg == 0xFF081018u &&
                          t1_1728_outer == 0xFFE0D020u &&
                          t1_1728_center == 0xFF2060E0u);

            printf("[TEST 1] 320x240 depth=%s (bg=%08X outer=%08X center=%08X) flip=%s (%08X) "
                   "1728x1117=%s (bg=%08X outer=%08X center=%08X)\n",
                   t1_320_ok ? "PASS" : "FAIL", t1_320_bg, t1_320_outer, t1_320_center,
                   t1_flip_ok ? "PASS" : "FAIL", t1_320_flipped,
                   t1_1728_ok ? "PASS" : "FAIL", t1_1728_bg, t1_1728_outer, t1_1728_center);
        }

        /* =================================================================
         * TEST 2: Alpha Blending (SRCALPHA / INVSRCALPHA) Over Background
         * ================================================================= */
        BOOL t2_ok = NO;
        uint32_t t2_bg = 0, t2_blended = 0;
        {
            const VertPosCol bverts[4] = {
                {-0.5f,  0.5f, 0.5f, 0x80C86432u},
                { 0.5f,  0.5f, 0.5f, 0x80C86432u},
                { 0.5f, -0.5f, 0.5f, 0x80C86432u},
                {-0.5f, -0.5f, 0.5f, 0x80C86432u},
            };
            uint64_t bvb_gpa = guest_stage(&ram, bverts, sizeof(bverts));

            bb_begin(bb, ++seq, 0u);
            G7_3D_CMD_BIND_RT brt = {0};
            brt.color.surf_id = 3u; brt.color.flags = G7_3D_RT_FLAG_STORE;
            brt.color.gpa = FB_GPA; brt.color.w = 256u; brt.color.h = 256u;
            brt.color.pitch = 256u * 4u; brt.color.fmt = G7_3D_RT_FMT_BGRA8;
            bb_append_op(bb, G7_3D_OP_BIND_RT, 0u, &brt, sizeof(brt));

            G7_3D_CMD_CLEAR clr = {0};
            clr.color_argb = 0xFF2850A0u; clr.depth_f32_bits = G7_3D_F32_ONE;
            bb_append_op(bb, G7_3D_OP_CLEAR, G7_3D_CLEAR_COLOR, &clr, sizeof(clr));

            G7_3D_CMD_UPLOAD_BUF uvb = {0};
            uvb.buf_id = 4u; uvb.kind = G7_3D_BUF_KIND_VB; uvb.gpa = bvb_gpa;
            uvb.size_bytes = sizeof(bverts); uvb.stride = sizeof(VertPosCol);
            bb_append_op(bb, G7_3D_OP_UPLOAD_BUF, 0u, &uvb, sizeof(uvb));

            G7_3D_CMD_SET_SHADER ffp;
            init_ffp_shader(&ffp);
            bb_append_op(bb, G7_3D_OP_SET_SHADER, 0u, &ffp, sizeof(ffp));

            G7_3D_CMD_SET_STATE st;
            init_default_state(&st, 256u, 256u);
            st.blend_enable = 1u;
            st.blend_src = G7_3D_BLEND_SRCALPHA;
            st.blend_dst = G7_3D_BLEND_INVSRCALPHA;
            st.blend_op  = G7_3D_BLENDOP_ADD;
            st.blend_src_alpha = G7_3D_BLEND_SRCALPHA;
            st.blend_dst_alpha = G7_3D_BLEND_INVSRCALPHA;
            st.blend_op_alpha  = G7_3D_BLENDOP_ADD;
            bb_append_op(bb, G7_3D_OP_SET_STATE, 0u, &st, sizeof(st));

            G7_3D_CMD_DRAW drw = {0};
            drw.prim_type = G7_3D_PRIM_TRIFAN; drw.indexed = 0u;
            drw.vb_id = 4u; drw.vertex_stride = sizeof(VertPosCol);
            drw.vertex_decl_mask = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE;
            drw.start_index = 0u; drw.prim_count = 2u; drw.num_vertices = 4u;
            bb_append_op(bb, G7_3D_OP_DRAW, 0u, &drw, sizeof(drw));

            G7_3D_CMD_SYNC_READ sr = {0};
            sr.surf_id = 3u; sr.pitch = 256u * 4u; sr.dst_gpa = FB_GPA;
            sr.w = 256u; sr.h = 256u; sr.fmt = G7_3D_RT_FMT_BGRA8;
            bb_append_op(bb, G7_3D_OP_SYNC_READ, 0u, &sr, sizeof(sr));

            uint32_t err = bar2_submit(&g_bar2, &ram, RING_GPA, bb, seq);
            t2_bg      = read_pixel(&ram, FB_GPA, 256u * 4u, 8u, 8u);
            t2_blended = read_pixel(&ram, FB_GPA, 256u * 4u, 128u, 128u);
            t2_ok = (err == G7_3D_OK &&
                     t2_bg == 0xFF2850A0u &&
                     channel_near(t2_blended, 120, 90, 105, 191, 1));
            printf("[TEST 2] alpha blend=%s (bg=%08X blended=%08X rgb=(%u,%u,%u) expect=(120,90,105))\n",
                   t2_ok ? "PASS" : "FAIL", t2_bg, t2_blended,
                   (t2_blended >> 16u) & 0xFFu, (t2_blended >> 8u) & 0xFFu, t2_blended & 0xFFu);
        }

        /* =================================================================
         * TEST 3: Multi-Texture (8 Textures Bound Simultaneously + Bilinear +
         *         Mipmaps + Hardware DXT1/BC1 + DXT5/BC3 + Cubemap + L8/A8/XRGB8)
         * ================================================================= */
        BOOL t3_ok = NO;
        uint32_t t3_px_all8 = 0, t3_px_cube_px = 0;
        uint32_t t3_bc_hw_uploads = 0;
        {
            /* Stage all 8 textures in mock guest RAM */
            /* s0 (100): 2x2 BGRA8 bilinear: left=0xFF000000, right=0xFF800000 => at u=0.5: R=64 */
            const uint32_t tex0_px[4] = { 0xFF000000u, 0xFF800000u, 0xFF000000u, 0xFF800000u };
            uint64_t t0_gpa = guest_stage(&ram, tex0_px, sizeof(tex0_px));

            /* s1 (101): 16x16 BGRA8 5-level packed mip chain; mip4 (1x1) = 0xFF004000 (G=64)
             * Sampled with explicit texldl level=4.0 => G=64! */
            uint32_t mip_chain[256 + 64 + 16 + 4 + 1];
            int p = 0;
            for (int i = 0; i < 256; ++i) mip_chain[p++] = 0xFF001000u; /* mip 0 */
            for (int i = 0; i < 64;  ++i) mip_chain[p++] = 0xFF002000u; /* mip 1 */
            for (int i = 0; i < 16;  ++i) mip_chain[p++] = 0xFF003000u; /* mip 2 */
            for (int i = 0; i < 4;   ++i) mip_chain[p++] = 0xFF003800u; /* mip 3 */
            mip_chain[p++] = 0xFF004000u;                               /* mip 4 (1x1) */
            uint64_t t1_gpa = guest_stage(&ram, mip_chain, sizeof(mip_chain));

            /* s2 (102): 4x4 Hardware DXT1 (BC1_RGBA) c0=0x0008 => B=66 */
            const uint8_t dxt1_blk[8] = { 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
            uint64_t t2_gpa = guest_stage(&ram, dxt1_blk, sizeof(dxt1_blk));

            /* s3 (103): 4x4 Cubemap (6 faces tightly packed) */
            const uint32_t face_colors[6] = {
                0xFF300000u, /* +X: R=48 */
                0xFF003000u, /* -X */
                0xFF000030u, /* +Y */
                0xFF303000u, /* -Y */
                0xFF002020u, /* +Z: G=32, B=32 */
                0xFF200020u  /* -Z */
            };
            uint32_t cube_data[6 * 16];
            for (int f = 0; f < 6; ++f)
                for (int k = 0; k < 16; ++k) cube_data[f * 16 + k] = face_colors[f];
            uint64_t t3_gpa = guest_stage(&ram, cube_data, sizeof(cube_data));

            /* s4 (104): 4x4 L8 (L=20 => (20,20,20,255)) */
            uint8_t l8_px[16]; memset(l8_px, 20, sizeof(l8_px));
            uint64_t t4_gpa = guest_stage(&ram, l8_px, sizeof(l8_px));

            /* s5 (105): 4x4 A8 (A=30 => (0,0,0,30)) */
            uint8_t a8_px[16]; memset(a8_px, 30, sizeof(a8_px));
            uint64_t t5_gpa = guest_stage(&ram, a8_px, sizeof(a8_px));

            /* s6 (106): 4x4 Hardware DXT5 (BC3_RGBA) alpha=255, c0=0x0100 => G=33 */
            const uint8_t dxt5_blk[16] = {
                0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
                0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
            };
            uint64_t t6_gpa = guest_stage(&ram, dxt5_blk, sizeof(dxt5_blk));

            /* s7 (107): 4x4 XRGB8 raw alpha=0x00, B=24 => swizzled (0,0,24,255) */
            uint32_t xrgb_px[16];
            for (int k = 0; k < 16; ++k) xrgb_px[k] = 0x00000018u;
            uint64_t t7_gpa = guest_stage(&ram, xrgb_px, sizeof(xrgb_px));

            /* Quad with uv=(0.5, 0.5) */
            const VertPosColUv2 qv[4] = {
                {-1.0f,  1.0f, 0.5f, 0xFFFFFFFFu, 0.5f, 0.5f},
                { 1.0f,  1.0f, 0.5f, 0xFFFFFFFFu, 0.5f, 0.5f},
                { 1.0f, -1.0f, 0.5f, 0xFFFFFFFFu, 0.5f, 0.5f},
                {-1.0f, -1.0f, 0.5f, 0xFFFFFFFFu, 0.5f, 0.5f},
            };
            uint64_t qv_gpa = guest_stage(&ram, qv, sizeof(qv));

            /* ps_3_0 bytecode sampling ALL 8 textures simultaneously:
             *   s0 (bilinear 2D), s1 (texldl explicit mip 4.0 via c1!),
             *   s2 (HW DXT1), s3 (Cubemap via c0!), s4 (L8), s5 (A8),
             *   s6 (HW DXT5), s7 (XRGB8 alpha swizzle=1.0). */
            const uint32_t ps8_bc[] = {
                0xFFFF0300u, /* ps_3_0 */
                enc_op(0x1Fu, 2u, 0u), enc_dcl_usage(5u, 0u), enc_dst(1u, 0u, 0xFu, 0u), /* dcl_texcoord0 v0 */
                enc_op(0x1Fu, 2u, 0u), 0x90000000u, enc_dst(10u, 0u, 0xFu, 0u), /* dcl_2d s0 */
                enc_op(0x1Fu, 2u, 0u), 0x90000000u, enc_dst(10u, 1u, 0xFu, 0u), /* dcl_2d s1 */
                enc_op(0x1Fu, 2u, 0u), 0x90000000u, enc_dst(10u, 2u, 0xFu, 0u), /* dcl_2d s2 */
                enc_op(0x1Fu, 2u, 0u), 0x98000000u, enc_dst(10u, 3u, 0xFu, 0u), /* dcl_cube s3 */
                enc_op(0x1Fu, 2u, 0u), 0x90000000u, enc_dst(10u, 4u, 0xFu, 0u), /* dcl_2d s4 */
                enc_op(0x1Fu, 2u, 0u), 0x90000000u, enc_dst(10u, 5u, 0xFu, 0u), /* dcl_2d s5 */
                enc_op(0x1Fu, 2u, 0u), 0x90000000u, enc_dst(10u, 6u, 0xFu, 0u), /* dcl_2d s6 */
                enc_op(0x1Fu, 2u, 0u), 0x90000000u, enc_dst(10u, 7u, 0xFu, 0u), /* dcl_2d s7 */

                /* texld r0, v0, s0 (bilinear) */
                enc_op(0x42u, 3u, 0u), enc_dst(0u, 0u, 0xFu, 0u), enc_src(1u, 0u, 0xE4u, 0u), enc_src(10u, 0u, 0xE4u, 0u),
                /* texldl r1, c1, s1 (explicit mip level 4.0 from c1=(0.5,0.5,0,4.0)) */
                enc_op(0x5Fu, 3u, 0u), enc_dst(0u, 1u, 0xFu, 0u), enc_src(2u, 1u, 0xE4u, 0u), enc_src(10u, 1u, 0xE4u, 0u),
                /* texld r2..r7 from s2..s7 (s3 uses cube dir c0!) */
                enc_op(0x42u, 3u, 0u), enc_dst(0u, 2u, 0xFu, 0u), enc_src(1u, 0u, 0xE4u, 0u), enc_src(10u, 2u, 0xE4u, 0u),
                enc_op(0x42u, 3u, 0u), enc_dst(0u, 3u, 0xFu, 0u), enc_src(2u, 0u, 0xE4u, 0u), enc_src(10u, 3u, 0xE4u, 0u),
                enc_op(0x42u, 3u, 0u), enc_dst(0u, 4u, 0xFu, 0u), enc_src(1u, 0u, 0xE4u, 0u), enc_src(10u, 4u, 0xE4u, 0u),
                enc_op(0x42u, 3u, 0u), enc_dst(0u, 5u, 0xFu, 0u), enc_src(1u, 0u, 0xE4u, 0u), enc_src(10u, 5u, 0xE4u, 0u),
                enc_op(0x42u, 3u, 0u), enc_dst(0u, 6u, 0xFu, 0u), enc_src(1u, 0u, 0xE4u, 0u), enc_src(10u, 6u, 0xE4u, 0u),
                enc_op(0x42u, 3u, 0u), enc_dst(0u, 7u, 0xFu, 0u), enc_src(1u, 0u, 0xE4u, 0u), enc_src(10u, 7u, 0xE4u, 0u),

                /* Combine all 8 textures */
                enc_op(0x02u, 3u, 0u), enc_dst(0u, 8u, 0x7u, 0u), enc_src(0u, 0u, 0xE4u, 0u), enc_src(0u, 1u, 0xE4u, 0u),
                enc_op(0x02u, 3u, 0u), enc_dst(0u, 8u, 0x7u, 0u), enc_src(0u, 8u, 0xE4u, 0u), enc_src(0u, 2u, 0xE4u, 0u),
                enc_op(0x02u, 3u, 0u), enc_dst(0u, 8u, 0x7u, 0u), enc_src(0u, 8u, 0xE4u, 0u), enc_src(0u, 3u, 0xE4u, 0u),
                enc_op(0x02u, 3u, 0u), enc_dst(0u, 8u, 0x7u, 0u), enc_src(0u, 8u, 0xE4u, 0u), enc_src(0u, 4u, 0xE4u, 0u),
                enc_op(0x02u, 3u, 0u), enc_dst(0u, 8u, 0x7u, 0u), enc_src(0u, 8u, 0xE4u, 0u), enc_src(0u, 6u, 0xE4u, 0u),
                enc_op(0x02u, 3u, 0u), enc_dst(0u, 8u, 0x7u, 0u), enc_src(0u, 8u, 0xE4u, 0u), enc_src(0u, 7u, 0xE4u, 0u),
                enc_op(0x02u, 3u, 0u), enc_dst(0u, 8u, 0x1u, 0u), enc_src(0u, 8u, 0xE4u, 0u), enc_src(0u, 5u, 0xFFu, 0u),
                enc_op(0x01u, 2u, 0u), enc_dst(0u, 8u, 0x8u, 0u), enc_src(0u, 7u, 0xE4u, 0u),
                enc_op(0x01u, 2u, 0u), enc_dst(8u, 0u, 0xFu, 0u), enc_src(0u, 8u, 0xE4u, 0u),
                0x0000FFFFu
            };
            uint64_t ps8_gpa = guest_stage(&ram, ps8_bc, sizeof(ps8_bc));
            uint8_t ps8_sha[32];
            CC_SHA256(ps8_bc, (CC_LONG)sizeof(ps8_bc), ps8_sha);

            const float ps8_c_posZ[2][4] = {
                {0.0f, 0.0f, 1.0f, 0.0f}, /* c0: +Z cubemap dir */
                {0.5f, 0.5f, 0.0f, 4.0f}  /* c1: (u, v, 0, lod=4) */
            };
            const float ps8_c_posX[2][4] = {
                {1.0f, 0.0f, 0.0f, 0.0f}, /* c0: +X cubemap dir */
                {0.5f, 0.5f, 0.0f, 4.0f}
            };
            uint64_t ps8_cZ_gpa = guest_stage(&ram, ps8_c_posZ, sizeof(ps8_c_posZ));
            uint64_t ps8_cX_gpa = guest_stage(&ram, ps8_c_posX, sizeof(ps8_c_posX));

            bb_begin(bb, ++seq, 0u);
            G7_3D_CMD_UPLOAD_TEX ut;

            memset(&ut, 0, sizeof(ut));
            ut.tex_id = 100u; ut.kind = G7_3D_TEX_KIND_2D; ut.fmt = G7_3D_TEX_FMT_BGRA8;
            ut.w = 2u; ut.h = 2u; ut.depth_or_faces = 1u; ut.mip_levels = 1u;
            ut.gpa = t0_gpa; ut.total_bytes = sizeof(tex0_px);
            bb_append_op(bb, G7_3D_OP_UPLOAD_TEX, 0u, &ut, sizeof(ut));

            memset(&ut, 0, sizeof(ut));
            ut.tex_id = 101u; ut.kind = G7_3D_TEX_KIND_2D; ut.fmt = G7_3D_TEX_FMT_BGRA8;
            ut.w = 16u; ut.h = 16u; ut.depth_or_faces = 1u; ut.mip_levels = 5u;
            ut.gpa = t1_gpa; ut.total_bytes = sizeof(mip_chain);
            bb_append_op(bb, G7_3D_OP_UPLOAD_TEX, 0u, &ut, sizeof(ut));

            memset(&ut, 0, sizeof(ut));
            ut.tex_id = 102u; ut.kind = G7_3D_TEX_KIND_2D; ut.fmt = G7_3D_TEX_FMT_DXT1;
            ut.w = 4u; ut.h = 4u; ut.depth_or_faces = 1u; ut.mip_levels = 1u;
            ut.gpa = t2_gpa; ut.total_bytes = sizeof(dxt1_blk);
            bb_append_op(bb, G7_3D_OP_UPLOAD_TEX, 0u, &ut, sizeof(ut));

            memset(&ut, 0, sizeof(ut));
            ut.tex_id = 103u; ut.kind = G7_3D_TEX_KIND_CUBE; ut.fmt = G7_3D_TEX_FMT_BGRA8;
            ut.w = 4u; ut.h = 4u; ut.depth_or_faces = 6u; ut.mip_levels = 1u;
            ut.gpa = t3_gpa; ut.total_bytes = sizeof(cube_data);
            bb_append_op(bb, G7_3D_OP_UPLOAD_TEX, 0u, &ut, sizeof(ut));

            memset(&ut, 0, sizeof(ut));
            ut.tex_id = 104u; ut.kind = G7_3D_TEX_KIND_2D; ut.fmt = G7_3D_TEX_FMT_L8;
            ut.w = 4u; ut.h = 4u; ut.depth_or_faces = 1u; ut.mip_levels = 1u;
            ut.gpa = t4_gpa; ut.total_bytes = sizeof(l8_px);
            bb_append_op(bb, G7_3D_OP_UPLOAD_TEX, 0u, &ut, sizeof(ut));

            memset(&ut, 0, sizeof(ut));
            ut.tex_id = 105u; ut.kind = G7_3D_TEX_KIND_2D; ut.fmt = G7_3D_TEX_FMT_A8;
            ut.w = 4u; ut.h = 4u; ut.depth_or_faces = 1u; ut.mip_levels = 1u;
            ut.gpa = t5_gpa; ut.total_bytes = sizeof(a8_px);
            bb_append_op(bb, G7_3D_OP_UPLOAD_TEX, 0u, &ut, sizeof(ut));

            memset(&ut, 0, sizeof(ut));
            ut.tex_id = 106u; ut.kind = G7_3D_TEX_KIND_2D; ut.fmt = G7_3D_TEX_FMT_DXT5;
            ut.w = 4u; ut.h = 4u; ut.depth_or_faces = 1u; ut.mip_levels = 1u;
            ut.gpa = t6_gpa; ut.total_bytes = sizeof(dxt5_blk);
            bb_append_op(bb, G7_3D_OP_UPLOAD_TEX, 0u, &ut, sizeof(ut));

            memset(&ut, 0, sizeof(ut));
            ut.tex_id = 107u; ut.kind = G7_3D_TEX_KIND_2D; ut.fmt = G7_3D_TEX_FMT_XRGB8;
            ut.w = 4u; ut.h = 4u; ut.depth_or_faces = 1u; ut.mip_levels = 1u;
            ut.gpa = t7_gpa; ut.total_bytes = sizeof(xrgb_px);
            bb_append_op(bb, G7_3D_OP_UPLOAD_TEX, 0u, &ut, sizeof(ut));

            G7_3D_CMD_UPLOAD_BUF uvb = {0};
            uvb.buf_id = 5u; uvb.kind = G7_3D_BUF_KIND_VB; uvb.gpa = qv_gpa;
            uvb.size_bytes = sizeof(qv); uvb.stride = sizeof(VertPosColUv2);
            bb_append_op(bb, G7_3D_OP_UPLOAD_BUF, 0u, &uvb, sizeof(uvb));

            G7_3D_CMD_BIND_RT brt = {0};
            brt.color.surf_id = 4u; brt.color.flags = G7_3D_RT_FLAG_STORE;
            brt.color.gpa = FB_GPA; brt.color.w = 64u; brt.color.h = 64u;
            brt.color.pitch = 64u * 4u; brt.color.fmt = G7_3D_RT_FMT_BGRA8;
            bb_append_op(bb, G7_3D_OP_BIND_RT, 0u, &brt, sizeof(brt));

            G7_3D_CMD_CLEAR clr = {0};
            clr.color_argb = 0xFF000000u; clr.depth_f32_bits = G7_3D_F32_ONE;
            bb_append_op(bb, G7_3D_OP_CLEAR, G7_3D_CLEAR_COLOR, &clr, sizeof(clr));

            /* Pair FFP VS + dynamic ps_3_0 sampling all 8 textures! */
            G7_3D_CMD_SET_SHADER sh = {0};
            memset(sh.vs_sha256, G7_3D_FFP_TAG_BYTE, 32u);
            memcpy(sh.ps_sha256, ps8_sha, 32u);
            sh.ps_bc_gpa = ps8_gpa; sh.ps_bc_bytes = sizeof(ps8_bc);
            sh.ps_const_gpa = ps8_cZ_gpa; sh.ps_const_vec4_count = 2u;
            sh.flags = G7_3D_SHADER_FLAG_FFP | G7_3D_SHADER_FLAG_SM3;
            bb_append_op(bb, G7_3D_OP_SET_SHADER, 0u, &sh, sizeof(sh));

            G7_3D_CMD_SET_STATE st;
            init_default_state(&st, 64u, 64u);
            for (uint32_t i = 0u; i < 8u; ++i) {
                st.samplers[i].tex_id     = 100u + i;
                st.samplers[i].addr_u     = G7_3D_ADDR_CLAMP;
                st.samplers[i].addr_v     = G7_3D_ADDR_CLAMP;
                st.samplers[i].addr_w     = G7_3D_ADDR_CLAMP;
                st.samplers[i].min_filter = (i == 0u) ? G7_3D_FILTER_LINEAR : G7_3D_FILTER_POINT;
                st.samplers[i].mag_filter = (i == 0u) ? G7_3D_FILTER_LINEAR : G7_3D_FILTER_POINT;
                st.samplers[i].mip_filter = (i == 1u) ? G7_3D_MIP_POINT : G7_3D_MIP_NONE;
                st.samplers[i].max_aniso  = 1u;
            }
            bb_append_op(bb, G7_3D_OP_SET_STATE, 0u, &st, sizeof(st));

            G7_3D_CMD_DRAW drw = {0};
            drw.prim_type = G7_3D_PRIM_TRIFAN; drw.indexed = 0u;
            drw.vb_id = 5u; drw.vertex_stride = sizeof(VertPosColUv2);
            drw.vertex_decl_mask = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE | G7_3D_VDECL_TEX0;
            drw.start_index = 0u; drw.prim_count = 2u; drw.num_vertices = 4u;
            bb_append_op(bb, G7_3D_OP_DRAW, 0u, &drw, sizeof(drw));

            G7_3D_CMD_SYNC_READ sr = {0};
            sr.surf_id = 4u; sr.pitch = 64u * 4u; sr.dst_gpa = FB_GPA;
            sr.w = 64u; sr.h = 64u; sr.fmt = G7_3D_RT_FMT_BGRA8;
            bb_append_op(bb, G7_3D_OP_SYNC_READ, 0u, &sr, sizeof(sr));

            uint32_t err1 = bar2_submit(&g_bar2, &ram, RING_GPA, bb, seq);
            t3_px_all8 = read_pixel(&ram, FB_GPA, 64u * 4u, 32u, 32u);

            /* Second draw: switch cubemap direction to +X via constant buffer */
            bb_begin(bb, ++seq, 0u);
            sh.ps_const_gpa = ps8_cX_gpa;
            bb_append_op(bb, G7_3D_OP_SET_SHADER, 0u, &sh, sizeof(sh));
            bb_append_op(bb, G7_3D_OP_DRAW, 0u, &drw, sizeof(drw));
            bb_append_op(bb, G7_3D_OP_SYNC_READ, 0u, &sr, sizeof(sr));
            uint32_t err2 = bar2_submit(&g_bar2, &ram, RING_GPA, bb, seq);
            t3_px_cube_px = read_pixel(&ram, FB_GPA, 64u * 4u, 32u, 32u);

            g7_r3d_metal_stats s3;
            g7_r3d_metal_get_stats(g_bar2.engine, &s3);
            t3_bc_hw_uploads = s3.bc_hw_uploads;

            t3_ok = (err1 == G7_3D_OK && err2 == G7_3D_OK &&
                     channel_near(t3_px_all8,    114, 149, 142, 255, 2) &&
                     channel_near(t3_px_cube_px, 162, 117, 110, 255, 2) &&
                     t3_bc_hw_uploads >= 2u);
            printf("[TEST 3] 8-tex+bilinear+mip+DXT1/5+cube=%s "
                   "(all8_cubeZ=%08X expect~(114,149,142,255) cubeX=%08X expect~(162,117,110,255) bc_hw=%u)\n",
                   t3_ok ? "PASS" : "FAIL", t3_px_all8, t3_px_cube_px, t3_bc_hw_uploads);
        }

        /* =================================================================
         * TEST 4: Real Runtime D3D9 SM 2.0 + SM 3.0 Bytecode -> MSL,
         *         Changing Constants, Exact Pixels & SHA-256 Cache Hit!
         * ================================================================= */
        BOOL t4_sm2_ok = NO, t4_sm3_ok = NO;
        uint32_t t4_sm2_pxA = 0, t4_sm2_pxB = 0;
        uint32_t t4_sm2_hits_delta = 0, t4_sm2_misses_delta = 0;
        uint32_t t4_sm3_pxTrue = 0, t4_sm3_pxFalse = 0;
        uint32_t t4_sm3_hits_delta = 0, t4_sm3_misses_delta = 0;
        {
            /* ---- Test 4A: vs_2_0 + ps_2_0 ---- */
            const uint32_t vs20_bc[] = {
                0xFFFE0200u, /* vs_2_0 */
                enc_op(0x1Fu, 2u, 0u), enc_dcl_usage(0u, 0u),  enc_dst(1u, 0u, 0xFu, 0u),
                enc_op(0x1Fu, 2u, 0u), enc_dcl_usage(10u, 0u), enc_dst(1u, 1u, 0xFu, 0u),
                enc_op(0x1Fu, 2u, 0u), enc_dcl_usage(5u, 0u),  enc_dst(1u, 2u, 0xFu, 0u),
                enc_op(0x14u, 3u, 0u), enc_dst(4u, 0u, 0xFu, 0u), enc_src(1u, 0u, 0xE4u, 0u), enc_src(2u, 0u, 0xE4u, 0u), /* m4x4 oPos, v0, c0 */
                enc_op(0x05u, 3u, 0u), enc_dst(0u, 0u, 0xFu, 0u), enc_src(1u, 1u, 0xE4u, 0u), enc_src(2u, 4u, 0xE4u, 0u), /* mul r0, v1, c4 */
                enc_op(0x02u, 3u, 0u), enc_dst(5u, 0u, 0xFu, 1u), enc_src(0u, 0u, 0xE4u, 0u), enc_src(2u, 5u, 0xE4u, 0u), /* add_sat oD0, r0, c5 */
                enc_op(0x01u, 2u, 0u), enc_dst(6u, 0u, 0xFu, 0u), enc_src(1u, 2u, 0xE4u, 0u),                              /* mov oT0, v2 */
                0x0000FFFFu
            };
            const uint32_t ps20_bc[] = {
                0xFFFF0200u, /* ps_2_0 */
                enc_op(0x51u, 5u, 0u), enc_dst(2u, 10u, 0xFu, 0u),
                    g7_3d_f32_to_bits(0.1f), g7_3d_f32_to_bits(0.0f), g7_3d_f32_to_bits(0.0f), g7_3d_f32_to_bits(1.0f),
                enc_op(0x1Fu, 2u, 0u), 0x80000000u, enc_dst(1u, 0u, 0xFu, 0u), /* dcl v0 */
                enc_op(0x1Fu, 2u, 0u), 0x80000000u, enc_dst(3u, 0u, 0xFu, 0u), /* dcl t0 */
                enc_op(0x12u, 4u, 0u), enc_dst(0u, 0u, 0xFu, 0u),
                    enc_src(2u, 0u, 0xE4u, 0u), enc_src(1u, 0u, 0xE4u, 0u), enc_src(2u, 1u, 0xE4u, 0u), /* lrp r0, c0, v0, c1 */
                enc_op(0x5Au, 4u, 0u), enc_dst(0u, 1u, 0xFu, 0u),
                    enc_src(3u, 0u, 0xE4u, 0u), enc_src(2u, 2u, 0xE4u, 0u), enc_src(2u, 10u, 0x00u, 0u), /* dp2add */
                enc_op(0x04u, 4u, 0u), enc_dst(0u, 0u, 0x7u, 1u),
                    enc_src(0u, 0u, 0xE4u, 0u), enc_src(2u, 3u, 0xE4u, 0u), enc_src(0u, 1u, 0x00u, 0u), /* mad_sat */
                enc_op(0x01u, 2u, 0u), enc_dst(8u, 0u, 0xFu, 0u), enc_src(0u, 0u, 0xE4u, 0u),            /* mov oC0, r0 */
                0x0000FFFFu
            };
            uint64_t vs20_gpa = guest_stage(&ram, vs20_bc, sizeof(vs20_bc));
            uint64_t ps20_gpa = guest_stage(&ram, ps20_bc, sizeof(ps20_bc));
            uint8_t vs20_sha[32], ps20_sha[32];
            CC_SHA256(vs20_bc, (CC_LONG)sizeof(vs20_bc), vs20_sha);
            CC_SHA256(ps20_bc, (CC_LONG)sizeof(ps20_bc), ps20_sha);

            const float vs_cA[6][4] = {
                {1,0,0,0}, {0,1,0,0}, {0,0,1,0}, {0,0,0,1},
                {0.4f, 0.2f, 0.8f, 1.0f}, {0.2f, 0.2f, 0.0f, 0.0f}
            };
            const float ps_cA[4][4] = {
                {0.5f, 0.5f, 0.5f, 1.0f}, {0.2f, 0.8f, 0.0f, 1.0f},
                {0.2f, 0.2f, 0.0f, 0.0f}, {1.0f, 0.5f, 0.5f, 1.0f}
            };
            const float vs_cB[6][4] = {
                {1,0,0,0}, {0,1,0,0}, {0,0,1,0}, {0,0,0,1},
                {0.1f, 0.8f, 0.2f, 1.0f}, {0.1f, 0.0f, 0.4f, 0.0f}
            };
            const float ps_cB[4][4] = {
                {1.0f, 1.0f, 1.0f, 1.0f}, {0.0f, 0.0f, 0.0f, 1.0f},
                {0.0f, 0.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 1.0f, 1.0f}
            };
            uint64_t vs_cA_gpa = guest_stage(&ram, vs_cA, sizeof(vs_cA));
            uint64_t ps_cA_gpa = guest_stage(&ram, ps_cA, sizeof(ps_cA));
            uint64_t vs_cB_gpa = guest_stage(&ram, vs_cB, sizeof(vs_cB));
            uint64_t ps_cB_gpa = guest_stage(&ram, ps_cB, sizeof(ps_cB));

            g7_r3d_metal_stats pre4a;
            g7_r3d_metal_get_stats(g_bar2.engine, &pre4a);

            G7_3D_CMD_DRAW drw = {0};
            drw.prim_type = G7_3D_PRIM_TRIFAN; drw.indexed = 0u;
            drw.vb_id = 5u; drw.vertex_stride = sizeof(VertPosColUv2);
            drw.vertex_decl_mask = G7_3D_VDECL_POS | G7_3D_VDECL_DIFFUSE | G7_3D_VDECL_TEX0;
            drw.start_index = 0u; drw.prim_count = 2u; drw.num_vertices = 4u;

            G7_3D_CMD_SYNC_READ sr = {0};
            sr.surf_id = 4u; sr.pitch = 64u * 4u; sr.dst_gpa = FB_GPA;
            sr.w = 64u; sr.h = 64u; sr.fmt = G7_3D_RT_FMT_BGRA8;

            /* Batch A: compile vs_2_0 + ps_2_0 with Constants A */
            bb_begin(bb, ++seq, 0u);
            G7_3D_CMD_SET_SHADER sh2 = {0};
            memcpy(sh2.vs_sha256, vs20_sha, 32u);
            memcpy(sh2.ps_sha256, ps20_sha, 32u);
            sh2.vs_bc_gpa = vs20_gpa; sh2.vs_bc_bytes = sizeof(vs20_bc);
            sh2.ps_bc_gpa = ps20_gpa; sh2.ps_bc_bytes = sizeof(ps20_bc);
            sh2.vs_const_gpa = vs_cA_gpa; sh2.vs_const_vec4_count = 6u;
            sh2.ps_const_gpa = ps_cA_gpa; sh2.ps_const_vec4_count = 4u;
            sh2.flags = G7_3D_SHADER_FLAG_SM2;
            bb_append_op(bb, G7_3D_OP_SET_SHADER, 0u, &sh2, sizeof(sh2));
            bb_append_op(bb, G7_3D_OP_DRAW, 0u, &drw, sizeof(drw));
            bb_append_op(bb, G7_3D_OP_SYNC_READ, 0u, &sr, sizeof(sr));

            uint32_t errA = bar2_submit(&g_bar2, &ram, RING_GPA, bb, seq);
            t4_sm2_pxA = read_pixel(&ram, FB_GPA, 64u * 4u, 32u, 32u);

            g7_r3d_metal_stats mid4a;
            g7_r3d_metal_get_stats(g_bar2.engine, &mid4a);

            /* Batch B: same vs_2_0 + ps_2_0 bytecode, different Constants B -> SHA-256 cache hits (+2)! */
            bb_begin(bb, ++seq, 0u);
            sh2.vs_const_gpa = vs_cB_gpa;
            sh2.ps_const_gpa = ps_cB_gpa;
            bb_append_op(bb, G7_3D_OP_SET_SHADER, 0u, &sh2, sizeof(sh2));
            bb_append_op(bb, G7_3D_OP_DRAW, 0u, &drw, sizeof(drw));
            bb_append_op(bb, G7_3D_OP_SYNC_READ, 0u, &sr, sizeof(sr));

            uint32_t errB = bar2_submit(&g_bar2, &ram, RING_GPA, bb, seq);
            t4_sm2_pxB = read_pixel(&ram, FB_GPA, 64u * 4u, 32u, 32u);

            g7_r3d_metal_stats post4a;
            g7_r3d_metal_get_stats(g_bar2.engine, &post4a);
            t4_sm2_misses_delta = mid4a.shader_cache_misses - pre4a.shader_cache_misses;
            t4_sm2_hits_delta   = post4a.shader_cache_hits - mid4a.shader_cache_hits;

            t4_sm2_ok = (errA == G7_3D_OK && errB == G7_3D_OK &&
                         channel_near(t4_sm2_pxA, 179, 153, 128, 255, 1) &&
                         channel_near(t4_sm2_pxB,  51, 128, 179, 255, 1) &&
                         t4_sm2_misses_delta == 2u &&
                         t4_sm2_hits_delta == 2u &&
                         post4a.shader_cache_misses == mid4a.shader_cache_misses);

            /* ---- Test 4B: Real SM 3.0 (vs_3_0 + ps_3_0) with if_gt/else/endif + rep/endrep + sincos ---- */
            const uint32_t vs30_bc[] = {
                0xFFFE0300u, /* vs_3_0 */
                enc_op(0x1Fu, 2u, 0u), enc_dcl_usage(0u, 0u),  enc_dst(1u, 0u, 0xFu, 0u), /* dcl_position v0 */
                enc_op(0x1Fu, 2u, 0u), enc_dcl_usage(0u, 0u),  enc_dst(6u, 0u, 0xFu, 0u), /* dcl_position o0 */
                enc_op(0x1Fu, 2u, 0u), enc_dcl_usage(10u, 0u), enc_dst(6u, 1u, 0xFu, 0u), /* dcl_color0 o1 */
                enc_op(0x01u, 2u, 0u), enc_dst(6u, 0u, 0xFu, 0u), enc_src(1u, 0u, 0xE4u, 0u), /* mov o0, v0 */
                /* if_gt c2.x, c3.x  (ctrl=1 => GT) */
                enc_op(0x29u, 2u, 1u), enc_src(2u, 2u, 0x00u, 0u), enc_src(2u, 3u, 0x00u, 0u),
                enc_op(0x01u, 2u, 0u), enc_dst(6u, 1u, 0xFu, 0u), enc_src(2u, 0u, 0xE4u, 0u), /*   mov o1, c0 */
                enc_op(0x2Au, 0u, 0u),                                                        /* else */
                enc_op(0x01u, 2u, 0u), enc_dst(6u, 1u, 0xFu, 0u), enc_src(2u, 1u, 0xE4u, 0u), /*   mov o1, c1 */
                enc_op(0x2Bu, 0u, 0u),                                                        /* endif */
                0x0000FFFFu
            };
            const uint32_t ps30_bc[] = {
                0xFFFF0300u, /* ps_3_0 */
                enc_op(0x1Fu, 2u, 0u), enc_dcl_usage(10u, 0u), enc_dst(1u, 0u, 0xFu, 0u), /* dcl_color0 v0 */
                enc_op(0x30u, 5u, 0u), enc_dst(7u, 0u, 0xFu, 0u), 3u, 0u, 0u, 0u,         /* defi i0, 3, 0, 0, 0 */
                enc_op(0x51u, 5u, 0u), enc_dst(2u, 5u, 0xFu, 0u),                         /* def c5, 0.1, 0, 0, 0 */
                    g7_3d_f32_to_bits(0.1f), g7_3d_f32_to_bits(0.0f), g7_3d_f32_to_bits(0.0f), g7_3d_f32_to_bits(0.0f),
                enc_op(0x01u, 2u, 0u), enc_dst(0u, 0u, 0xFu, 0u), enc_src(1u, 0u, 0xE4u, 0u),
                enc_op(0x26u, 1u, 0u), enc_src(7u, 0u, 0xE4u, 0u),                           /* rep i0 */
                enc_op(0x02u, 3u, 0u), enc_dst(0u, 0u, 0xFu, 0u), enc_src(0u, 0u, 0xE4u, 0u), enc_src(2u, 5u, 0xE4u, 0u),
                enc_op(0x27u, 0u, 0u),                                                        /* endrep */
                enc_op(0x25u, 2u, 0u), enc_dst(0u, 1u, 0x3u, 0u), enc_src(2u, 0u, 0x00u, 0u), /* sincos r1.xy, c0.x */
                enc_op(0x05u, 3u, 0u), enc_dst(0u, 0u, 0x2u, 0u), enc_src(0u, 0u, 0xE4u, 0u), enc_src(0u, 1u, 0x00u, 0u),
                enc_op(0x01u, 2u, 0u), enc_dst(8u, 0u, 0xFu, 1u), enc_src(0u, 0u, 0xE4u, 0u), /* mov_sat oC0, r0 */
                0x0000FFFFu
            };
            uint64_t vs30_gpa = guest_stage(&ram, vs30_bc, sizeof(vs30_bc));
            uint64_t ps30_gpa = guest_stage(&ram, ps30_bc, sizeof(ps30_bc));
            uint8_t vs30_sha[32], ps30_sha[32];
            CC_SHA256(vs30_bc, (CC_LONG)sizeof(vs30_bc), vs30_sha);
            CC_SHA256(ps30_bc, (CC_LONG)sizeof(ps30_bc), ps30_sha);

            const float vs3_cTrue[4][4] = {
                {0.2f, 0.8f, 0.1f, 1.0f}, /* c0 (if branch -> +0.3 R = (128, 204, 26)) */
                {0.6f, 0.2f, 0.9f, 1.0f}, /* c1 (else branch -> +0.3 R = (230, 51, 230)) */
                {1.0f, 0.0f, 0.0f, 0.0f}, /* c2.x = 1.0 > 0.5 => TRUE */
                {0.5f, 0.0f, 0.0f, 0.0f}
            };
            const float vs3_cFalse[4][4] = {
                {0.2f, 0.8f, 0.1f, 1.0f},
                {0.6f, 0.2f, 0.9f, 1.0f},
                {0.0f, 0.0f, 0.0f, 0.0f}, /* c2.x = 0.0 > 0.5 => FALSE */
                {0.5f, 0.0f, 0.0f, 0.0f}
            };
            const float ps3_c[1][4] = { {0.0f, 0.0f, 0.0f, 0.0f} };
            uint64_t vs3_cT_gpa = guest_stage(&ram, vs3_cTrue, sizeof(vs3_cTrue));
            uint64_t vs3_cF_gpa = guest_stage(&ram, vs3_cFalse, sizeof(vs3_cFalse));
            uint64_t ps3_c_gpa  = guest_stage(&ram, ps3_c, sizeof(ps3_c));

            g7_r3d_metal_stats pre4b;
            g7_r3d_metal_get_stats(g_bar2.engine, &pre4b);

            bb_begin(bb, ++seq, 0u);
            G7_3D_CMD_SET_SHADER sh3 = {0};
            memcpy(sh3.vs_sha256, vs30_sha, 32u);
            memcpy(sh3.ps_sha256, ps30_sha, 32u);
            sh3.vs_bc_gpa = vs30_gpa; sh3.vs_bc_bytes = sizeof(vs30_bc);
            sh3.ps_bc_gpa = ps30_gpa; sh3.ps_bc_bytes = sizeof(ps30_bc);
            sh3.vs_const_gpa = vs3_cT_gpa; sh3.vs_const_vec4_count = 4u;
            sh3.ps_const_gpa = ps3_c_gpa;  sh3.ps_const_vec4_count = 1u;
            sh3.flags = G7_3D_SHADER_FLAG_SM3;
            bb_append_op(bb, G7_3D_OP_SET_SHADER, 0u, &sh3, sizeof(sh3));
            bb_append_op(bb, G7_3D_OP_DRAW, 0u, &drw, sizeof(drw));
            bb_append_op(bb, G7_3D_OP_SYNC_READ, 0u, &sr, sizeof(sr));

            uint32_t err3T = bar2_submit(&g_bar2, &ram, RING_GPA, bb, seq);
            t4_sm3_pxTrue = read_pixel(&ram, FB_GPA, 64u * 4u, 32u, 32u);

            g7_r3d_metal_stats mid4b;
            g7_r3d_metal_get_stats(g_bar2.engine, &mid4b);

            /* Second SM3 submit: hash-only lookup (vs_bc_bytes=0, ps_bc_bytes=0!) + FALSE branch! */
            bb_begin(bb, ++seq, 0u);
            sh3.vs_bc_gpa = 0u; sh3.vs_bc_bytes = 0u;
            sh3.ps_bc_gpa = 0u; sh3.ps_bc_bytes = 0u;
            sh3.vs_const_gpa = vs3_cF_gpa;
            bb_append_op(bb, G7_3D_OP_SET_SHADER, 0u, &sh3, sizeof(sh3));
            bb_append_op(bb, G7_3D_OP_DRAW, 0u, &drw, sizeof(drw));
            bb_append_op(bb, G7_3D_OP_SYNC_READ, 0u, &sr, sizeof(sr));

            uint32_t err3F = bar2_submit(&g_bar2, &ram, RING_GPA, bb, seq);
            t4_sm3_pxFalse = read_pixel(&ram, FB_GPA, 64u * 4u, 32u, 32u);

            g7_r3d_metal_stats post4b;
            g7_r3d_metal_get_stats(g_bar2.engine, &post4b);
            t4_sm3_misses_delta = mid4b.shader_cache_misses - pre4b.shader_cache_misses;
            t4_sm3_hits_delta   = post4b.shader_cache_hits - mid4b.shader_cache_hits;

            t4_sm3_ok = (err3T == G7_3D_OK && err3F == G7_3D_OK &&
                         channel_near(t4_sm3_pxTrue,  128, 204,  26, 255, 1) &&
                         channel_near(t4_sm3_pxFalse, 230,  51, 230, 255, 1) &&
                         t4_sm3_misses_delta == 2u &&
                         t4_sm3_hits_delta == 2u &&
                         post4b.shader_cache_misses == mid4b.shader_cache_misses);

            printf("[TEST 4] SM2=%s (pxA=%08X pxB=%08X miss=%u hit=%u) "
                   "SM3=%s (true:%08X false:%08X miss=%u hit=%u)\n",
                   t4_sm2_ok ? "PASS" : "FAIL", t4_sm2_pxA, t4_sm2_pxB, t4_sm2_misses_delta, t4_sm2_hits_delta,
                   t4_sm3_ok ? "PASS" : "FAIL", t4_sm3_pxTrue, t4_sm3_pxFalse, t4_sm3_misses_delta, t4_sm3_hits_delta);
        }

        /* =================================================================
         * TEST 5: Negative / Rejection Tests + Clean Recovery + BAR2 RESET
         * ================================================================= */
        BOOL t5_magic_ok = NO, t5_oob_ok = NO, t5_badbc_ok = NO, t5_recover_ok = NO, t5_reset_ok = NO;
        uint32_t t5_err_magic = 0, t5_err_oob = 0, t5_err_badbc = 0;
        uint32_t t5_recover_px = 0, t5_post_reset_px = 0;
        {
            uint32_t seq_before = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_COMPLETED_SEQ, 0, 0);
            uint32_t fc0        = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_FAULT_COUNT, 0, 0);

            /* 5A: Invalid magic */
            bb_begin(bb, seq_before + 1u, 0u);
            uint32_t bad_magic = 0xDEADBEEFu;
            memcpy(bb->buf, &bad_magic, 4u);
            t5_err_magic = bar2_submit(&g_bar2, &ram, RING_GPA, bb, seq_before + 1u);
            uint32_t st_a  = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_STATUS, 0, 0);
            uint32_t seq_a = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_COMPLETED_SEQ, 0, 0);
            uint32_t fc1   = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_FAULT_COUNT, 0, 0);
            t5_magic_ok = (t5_err_magic == G7_3D_ERR_HEADER &&
                           (st_a & G7_3D_STATUS_FAULT) != 0u &&
                           seq_a == seq_before && fc1 == fc0 + 1u);

            /* 5B: Out-of-bounds GPA */
            uint64_t oob_gpa = 0x0000FFFF00000000ULL;
            g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_RING_GPA_LO, 1, (uint32_t)(oob_gpa & 0xFFFFFFFFu));
            g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_RING_GPA_HI, 1, (uint32_t)(oob_gpa >> 32u));
            g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_RING_BYTES,  1, 64u);
            g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_DOORBELL,    1, seq_before + 1u);
            t5_err_oob     = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_LAST_ERR, 0, 0);
            uint32_t st_b  = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_STATUS, 0, 0);
            uint32_t seq_b = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_COMPLETED_SEQ, 0, 0);
            uint32_t fc2   = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_FAULT_COUNT, 0, 0);
            t5_oob_ok = (t5_err_oob == G7_3D_ERR_GUEST_MEM &&
                         (st_b & G7_3D_STATUS_FAULT) != 0u &&
                         seq_b == seq_before && fc2 == fc1 + 1u);

            /* 5C: Malformed SM2/3 bytecode (unknown opcode 0x00FF, missing END) */
            const uint32_t bad_bc[4] = { 0xFFFF0200u, 0x020000FFu, 0x800F0000u, 0x80E40000u };
            uint64_t bad_bc_gpa = guest_stage(&ram, bad_bc, sizeof(bad_bc));
            bb_begin(bb, seq_before + 1u, 0u);
            G7_3D_CMD_SET_SHADER bad_sh = {0};
            memset(bad_sh.vs_sha256, G7_3D_FFP_TAG_BYTE, 32u);
            memset(bad_sh.ps_sha256, 0xBAu, 32u);
            bad_sh.ps_bc_gpa = bad_bc_gpa; bad_sh.ps_bc_bytes = sizeof(bad_bc);
            bad_sh.flags = G7_3D_SHADER_FLAG_FFP | G7_3D_SHADER_FLAG_SM2;
            bb_append_op(bb, G7_3D_OP_SET_SHADER, 0u, &bad_sh, sizeof(bad_sh));
            t5_err_badbc = bar2_submit(&g_bar2, &ram, RING_GPA, bb, seq_before + 1u);
            uint32_t st_c  = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_STATUS, 0, 0);
            uint32_t seq_c = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_COMPLETED_SEQ, 0, 0);
            uint32_t fc3   = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_FAULT_COUNT, 0, 0);
            t5_badbc_ok = (t5_err_badbc == G7_3D_ERR_ENCODE &&
                           (st_c & G7_3D_STATUS_FAULT) != 0u &&
                           seq_c == seq_before && fc3 == fc2 + 1u);

            /* 5D: Next valid batch immediately recovers cleanly! */
            seq = seq_before + 1u;
            bb_begin(bb, seq, 0u);
            G7_3D_CMD_CLEAR clr = {0};
            clr.color_argb = 0xFF4284C6u; clr.depth_f32_bits = G7_3D_F32_ONE;
            bb_append_op(bb, G7_3D_OP_CLEAR, G7_3D_CLEAR_COLOR, &clr, sizeof(clr));
            G7_3D_CMD_SYNC_READ sr = {0};
            sr.surf_id = 4u; sr.pitch = 64u * 4u; sr.dst_gpa = FB_GPA;
            sr.w = 64u; sr.h = 64u; sr.fmt = G7_3D_RT_FMT_BGRA8;
            bb_append_op(bb, G7_3D_OP_SYNC_READ, 0u, &sr, sizeof(sr));
            uint32_t err_rec = bar2_submit(&g_bar2, &ram, RING_GPA, bb, seq);
            uint32_t st_rec  = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_STATUS, 0, 0);
            uint32_t seq_rec = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_COMPLETED_SEQ, 0, 0);
            t5_recover_px = read_pixel(&ram, FB_GPA, 64u * 4u, 16u, 16u);
            t5_recover_ok = (err_rec == G7_3D_OK &&
                             st_rec == G7_3D_STATUS_IDLE &&
                             seq_rec == seq &&
                             t5_recover_px == 0xFF4284C6u);

            /* Capture pre-reset telemetry */
            g7_r3d_metal_stats pre_reset_stats;
            g7_r3d_metal_get_stats(g_bar2.engine, &pre_reset_stats);
            uint32_t total_batches = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_BATCH_COUNT, 0, 0);
            uint32_t total_draws   = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_DRAW_COUNT, 0, 0);
            uint32_t total_faults  = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_FAULT_COUNT, 0, 0);
            uint64_t total_gpu_us  = ((uint64_t)g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_GPU_US_HI, 0, 0) << 32u) |
                                     (uint64_t)g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_GPU_US_LO, 0, 0);

            /* 5E: BAR2 RESET (bad magic ignored, 0x52535433 resets queue/resources
             *     while preserving lifetime telemetry, post-reset batch succeeds) */
            g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_RESET, 1, 0x12345678u);
            uint32_t seq_after_bad_rst = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_COMPLETED_SEQ, 0, 0);
            g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_RESET, 1, G7_3D_RESET_MAGIC);
            uint32_t seq_after_rst   = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_COMPLETED_SEQ, 0, 0);
            uint32_t st_after_rst    = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_STATUS, 0, 0);
            uint32_t batch_after_rst = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_BATCH_COUNT, 0, 0);
            uint32_t draw_after_rst  = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_DRAW_COUNT, 0, 0);
            uint32_t fault_after_rst = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_FAULT_COUNT, 0, 0);
            uint64_t gpu_after_rst   = ((uint64_t)g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_GPU_US_HI, 0, 0) << 32u) |
                                       (uint64_t)g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_GPU_US_LO, 0, 0);

            bb_begin(bb, 1u, G7_3D_BATCH_FLAG_SYNC_RT_AFTER);
            G7_3D_CMD_BIND_RT brt = {0};
            brt.color.surf_id = 50u; brt.color.flags = G7_3D_RT_FLAG_STORE;
            brt.color.gpa = FB_GPA; brt.color.w = 32u; brt.color.h = 32u;
            brt.color.pitch = 32u * 4u; brt.color.fmt = G7_3D_RT_FMT_BGRA8;
            bb_append_op(bb, G7_3D_OP_BIND_RT, 0u, &brt, sizeof(brt));
            clr.color_argb = 0xFF13579Bu;
            bb_append_op(bb, G7_3D_OP_CLEAR, G7_3D_CLEAR_COLOR, &clr, sizeof(clr));
            G7_3D_CMD_DISCARD_RES disc = {0};
            disc.res_kind = G7_3D_RES_KIND_BUF; disc.res_id = 999u;
            bb_append_op(bb, G7_3D_OP_DISCARD_RES, 0u, &disc, sizeof(disc));
            uint32_t err_post = bar2_submit(&g_bar2, &ram, RING_GPA, bb, 1u);
            t5_post_reset_px = read_pixel(&ram, FB_GPA, 32u * 4u, 8u, 8u);
            uint32_t batch_after_post = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_BATCH_COUNT, 0, 0);

            BOOL t5_telemetry_preserved = (batch_after_rst == total_batches &&
                                           draw_after_rst == total_draws &&
                                           fault_after_rst == total_faults &&
                                           gpu_after_rst == total_gpu_us &&
                                           batch_after_post == total_batches + 1u &&
                                           g_bar2.reset_count == 1u);

            t5_reset_ok = (seq_after_bad_rst == seq &&
                           seq_after_rst == 0u &&
                           st_after_rst == G7_3D_STATUS_IDLE &&
                           t5_telemetry_preserved &&
                           err_post == G7_3D_OK &&
                           t5_post_reset_px == 0xFF13579Bu);

            printf("[TEST 5] invalid_magic=%s(err=%u) oob_gpa=%s(err=%u) bad_bc=%s(err=%u) "
                   "recover=%s(%08X) reset=%s(%08X preserved=%s resets=%u)\n",
                   t5_magic_ok ? "PASS" : "FAIL", t5_err_magic,
                   t5_oob_ok ? "PASS" : "FAIL", t5_err_oob,
                   t5_badbc_ok ? "PASS" : "FAIL", t5_err_badbc,
                   t5_recover_ok ? "PASS" : "FAIL", t5_recover_px,
                   t5_reset_ok ? "PASS" : "FAIL", t5_post_reset_px,
                   t5_telemetry_preserved ? "YES" : "NO", g_bar2.reset_count);

            /* =================================================================
             * TEST 6: D3D9 XYZRHW Half-Pixel Center Exact Parity Regression
             *         (matches draw_verify.inc TWO_TEXTURES & EIGHT_TEXTURES
             *         at 128x128: exact 16384/16384 pixel match on both)
             * ================================================================= */
            BOOL t6_multi_ok = NO, t6_eight_ok = NO;
            uint32_t t6_multi_matched = 0u, t6_eight_matched = 0u;
            {
                static const uint32_t two_colors[2][2] = {
                    {0xFF102040u, 0xFF104010u},
                    {0xFF404010u, 0xFF202040u}
                };
                uint32_t post_seq = 1u;

                for (int pass = 0; pass < 2; ++pass) {
                    uint32_t count = (pass == 0) ? 2u : 8u;
                    uint32_t prog[1 + 8 * (3 + 3 + 4) + 7 * 4 + 4];
                    uint32_t *pp = prog;
                    *pp++ = 0xFFFF0200u; /* ps_2_0 */
                    for (uint32_t i = 0u; i < count; ++i) {
                        *pp++ = 0x0200001Fu; *pp++ = 0x80000000u; *pp++ = 0xB0030000u | i;
                    }
                    for (uint32_t i = 0u; i < count; ++i) {
                        *pp++ = 0x0200001Fu; *pp++ = 0x90000000u; *pp++ = 0xA00F0800u | i;
                    }
                    for (uint32_t i = 0u; i < count; ++i) {
                        *pp++ = 0x03000042u; *pp++ = 0x800F0000u | i;
                        *pp++ = 0xB0E40000u | i; *pp++ = 0xA0E40800u | i;
                    }
                    for (uint32_t i = 1u; i < count; ++i) {
                        *pp++ = 0x03000002u; *pp++ = 0x800F0000u;
                        *pp++ = 0x80E40000u; *pp++ = 0x80E40000u | i;
                    }
                    *pp++ = 0x02000001u; *pp++ = 0x800F0800u; *pp++ = 0x80E40000u;
                    *pp++ = 0x0000FFFFu;
                    uint32_t prog_bytes = (uint32_t)((size_t)(pp - prog) * sizeof(uint32_t));
                    uint64_t ps_gpa = guest_stage(&ram, prog, prog_bytes);
                    uint8_t ps_sha[32];
                    CC_SHA256(prog, (CC_LONG)prog_bytes, ps_sha);

                    float quad[4 * (4 + 2 * 8)];
                    uint32_t stride_floats = 4u + count * 2u;
                    for (uint32_t j = 0u; j < 4u; ++j) {
                        float *v = quad + j * stride_floats;
                        v[0] = (j & 1u) ? 127.5f : -0.5f;
                        v[1] = (j & 2u) ? 127.5f : -0.5f;
                        v[2] = 0.5f;
                        v[3] = 1.0f;
                        for (uint32_t i = 0u; i < count; ++i) {
                            float u = (count == 2u) ? (float)(j & 1u)
                                : (0.5f + (v[0] + 0.5f - (float)(8u + 16u * i)) / 256.0f);
                            v[4u + i * 2u] = (i & 1u) ? (1.0f - u) : u;
                            v[5u + i * 2u] = 0.5f;
                        }
                    }
                    uint32_t vb_stride = stride_floats * (uint32_t)sizeof(float);
                    uint64_t vb_gpa = guest_stage(&ram, quad, 4u * vb_stride);

                    bb_begin(bb, ++post_seq, 0u);

                    G7_3D_CMD_BIND_RT brt6 = {0};
                    brt6.color.surf_id = 60u + (uint32_t)pass;
                    brt6.color.flags = G7_3D_RT_FLAG_STORE;
                    brt6.color.gpa = FB_GPA;
                    brt6.color.w = 128u; brt6.color.h = 128u;
                    brt6.color.pitch = 128u * 4u;
                    brt6.color.fmt = G7_3D_RT_FMT_XRGB8;
                    bb_append_op(bb, G7_3D_OP_BIND_RT, 0u, &brt6, sizeof(brt6));

                    G7_3D_CMD_CLEAR clr6 = {0};
                    clr6.color_argb = 0xFF080808u;
                    clr6.depth_f32_bits = G7_3D_F32_ONE;
                    bb_append_op(bb, G7_3D_OP_CLEAR, G7_3D_CLEAR_COLOR, &clr6, sizeof(clr6));

                    G7_3D_CMD_UPLOAD_BUF uvb6 = {0};
                    uvb6.buf_id = 60u + (uint32_t)pass;
                    uvb6.kind = G7_3D_BUF_KIND_VB;
                    uvb6.gpa = vb_gpa;
                    uvb6.size_bytes = 4u * vb_stride;
                    uvb6.stride = vb_stride;
                    bb_append_op(bb, G7_3D_OP_UPLOAD_BUF, 0u, &uvb6, sizeof(uvb6));

                    for (uint32_t i = 0u; i < count; ++i) {
                        uint32_t tex_px[2];
                        tex_px[0] = (count == 2u) ? two_colors[i][0] : (0xFF000000u | (1u << (16u + i)));
                        tex_px[1] = (count == 2u) ? two_colors[i][1] : (0xFF000000u | (1u << (8u + i)));
                        uint64_t tgpa = guest_stage(&ram, tex_px, sizeof(tex_px));

                        G7_3D_CMD_UPLOAD_TEX ut6 = {0};
                        ut6.tex_id = 200u + (uint32_t)pass * 16u + i;
                        ut6.kind = G7_3D_TEX_KIND_2D;
                        ut6.fmt = G7_3D_TEX_FMT_BGRA8;
                        ut6.w = 2u; ut6.h = 1u;
                        ut6.depth_or_faces = 1u; ut6.mip_levels = 1u;
                        ut6.gpa = tgpa; ut6.total_bytes = sizeof(tex_px);
                        bb_append_op(bb, G7_3D_OP_UPLOAD_TEX, 0u, &ut6, sizeof(ut6));
                    }

                    G7_3D_CMD_SET_SHADER sh6 = {0};
                    memset(sh6.vs_sha256, G7_3D_FFP_TAG_BYTE, 32u);
                    memcpy(sh6.ps_sha256, ps_sha, 32u);
                    sh6.ps_bc_gpa = ps_gpa;
                    sh6.ps_bc_bytes = prog_bytes;
                    sh6.flags = G7_3D_SHADER_FLAG_FFP | G7_3D_SHADER_FLAG_SM2;
                    bb_append_op(bb, G7_3D_OP_SET_SHADER, 0u, &sh6, sizeof(sh6));

                    G7_3D_CMD_SET_STATE st6;
                    init_default_state(&st6, 128u, 128u);
                    for (uint32_t i = 0u; i < count; ++i) {
                        st6.samplers[i].tex_id     = 200u + (uint32_t)pass * 16u + i;
                        st6.samplers[i].addr_u     = G7_3D_ADDR_WRAP;
                        st6.samplers[i].addr_v     = G7_3D_ADDR_WRAP;
                        st6.samplers[i].addr_w     = G7_3D_ADDR_WRAP;
                        st6.samplers[i].min_filter = G7_3D_FILTER_POINT;
                        st6.samplers[i].mag_filter = G7_3D_FILTER_POINT;
                        st6.samplers[i].mip_filter = G7_3D_MIP_NONE;
                        st6.samplers[i].max_aniso  = 1u;
                    }
                    bb_append_op(bb, G7_3D_OP_SET_STATE, 0u, &st6, sizeof(st6));

                    uint32_t decl_mask = G7_3D_VDECL_RHW;
                    for (uint32_t i = 0u; i < count; ++i)
                        decl_mask |= (G7_3D_VDECL_TEX0 << i);

                    G7_3D_CMD_DRAW drw6 = {0};
                    drw6.prim_type = G7_3D_PRIM_TRISTRIP;
                    drw6.indexed = 0u;
                    drw6.vb_id = 60u + (uint32_t)pass;
                    drw6.vertex_stride = vb_stride;
                    drw6.vertex_decl_mask = decl_mask;
                    drw6.start_index = 0u;
                    drw6.prim_count = 2u;
                    drw6.num_vertices = 4u;
                    bb_append_op(bb, G7_3D_OP_DRAW, 0u, &drw6, sizeof(drw6));

                    G7_3D_CMD_SYNC_READ sr6 = {0};
                    sr6.surf_id = 60u + (uint32_t)pass;
                    sr6.pitch = 128u * 4u;
                    sr6.dst_gpa = FB_GPA;
                    sr6.w = 128u; sr6.h = 128u;
                    sr6.fmt = G7_3D_RT_FMT_XRGB8;
                    bb_append_op(bb, G7_3D_OP_SYNC_READ, 0u, &sr6, sizeof(sr6));

                    uint32_t err6 = bar2_submit(&g_bar2, &ram, RING_GPA, bb, post_seq);
                    uint32_t matched = 0u;
                    if (err6 == G7_3D_OK) {
                        for (uint32_t y = 0u; y < 128u; ++y) {
                            for (uint32_t x = 0u; x < 128u; ++x) {
                                uint32_t px = read_pixel(&ram, FB_GPA, 128u * 4u, x, y);
                                uint32_t want;
                                if (count == 2u) {
                                    want = (x < 64u) ? 0xFF304080u : 0xFF508020u;
                                } else {
                                    want = 0u;
                                    for (uint32_t i = 0u; i < 8u; ++i) {
                                        uint32_t right = (x >= 8u + 16u * i) ^ (i & 1u);
                                        want |= 1u << (i + (right ? 8u : 16u));
                                    }
                                }
                                if (((px ^ want) & 0xFFFFFFu) == 0u)
                                    matched++;
                            }
                        }
                    }
                    if (pass == 0) {
                        t6_multi_matched = matched;
                        t6_multi_ok = (err6 == G7_3D_OK && matched == 16384u);
                    } else {
                        t6_eight_matched = matched;
                        t6_eight_ok = (err6 == G7_3D_OK && matched == 16384u);
                    }
                }
                printf("[TEST 6] d3d9_rhw_half_pixel multi_ps=%s(%u/16384) eight_ps=%s(%u/16384)\n",
                       t6_multi_ok ? "PASS" : "FAIL", t6_multi_matched,
                       t6_eight_ok ? "PASS" : "FAIL", t6_eight_matched);
            }

            /* Refresh final lifetime telemetry after post-reset tests */
            g7_r3d_metal_stats final_stats;
            g7_r3d_metal_get_stats(g_bar2.engine, &final_stats);
            total_batches = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_BATCH_COUNT, 0, 0);
            total_draws   = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_DRAW_COUNT, 0, 0);
            total_faults  = g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_FAULT_COUNT, 0, 0);
            total_gpu_us  = ((uint64_t)g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_GPU_US_HI, 0, 0) << 32u) |
                            (uint64_t)g7_r3d_bar2_mmio(&g_bar2, G7_3D_REG_GPU_US_LO, 0, 0);

            BOOL all_passed = bar2_ok && t1_320_ok && t1_flip_ok && t1_1728_ok &&
                              t2_ok && t3_ok && t4_sm2_ok && t4_sm3_ok &&
                              t5_magic_ok && t5_oob_ok && t5_badbc_ok &&
                              t5_recover_ok && t5_reset_ok &&
                              t6_multi_ok && t6_eight_ok;

            FILE *jf = fopen(json_path, "w");
            if (!jf) { fprintf(stderr, "FATAL: cannot write %s\n", json_path); return 1; }
            fprintf(jf,
                "{\n"
                "  \"schema\": \"glass7.render3d.metal.e2e.v1\",\n"
                "  \"abi_header\": \"drivers/graphics/wddm/render3d_abi.h\",\n"
                "  \"executed_on_real_metal_gpu\": true,\n"
                "  \"device_name\": \"%s\",\n"
                "  \"supports_bc_compression\": %s,\n"
                "  \"depth24_stencil8_supported\": %s,\n"
                "  \"bar2_probe\": {\n"
                "    \"passed\": %s,\n"
                "    \"id\": \"0x%08X\",\n"
                "    \"version\": \"0x%08X\",\n"
                "    \"caps_default\": \"0x%08X\",\n"
                "    \"caps_sm3_optin\": \"0x%08X\",\n"
                "    \"initial_status\": %u\n"
                "  },\n"
                "  \"tests\": {\n"
                "    \"test1_res_depth\": {\n"
                "      \"passed\": %s,\n"
                "      \"res_320x240_passed\": %s,\n"
                "      \"res_320x240_bg\": \"0x%08X\",\n"
                "      \"res_320x240_outer_back\": \"0x%08X\",\n"
                "      \"res_320x240_center_occluded\": \"0x%08X\",\n"
                "      \"depth_func_flip_passed\": %s,\n"
                "      \"depth_func_flip_center\": \"0x%08X\",\n"
                "      \"res_1728x1117_passed\": %s,\n"
                "      \"res_1728x1117_bg\": \"0x%08X\",\n"
                "      \"res_1728x1117_outer_fan\": \"0x%08X\",\n"
                "      \"res_1728x1117_center_occluded\": \"0x%08X\",\n"
                "      \"shared_2d_sync_from_cpu_calls\": %u\n"
                "    },\n"
                "    \"test2_alpha_blend\": {\n"
                "      \"passed\": %s,\n"
                "      \"bg_pixel\": \"0x%08X\",\n"
                "      \"blended_pixel\": \"0x%08X\",\n"
                "      \"blended_rgb\": [%u, %u, %u],\n"
                "      \"expected_rgb\": [120, 90, 105]\n"
                "    },\n"
                "    \"test3_multitex_dxt_cube\": {\n"
                "      \"passed\": %s,\n"
                "      \"simultaneous_textures_bound\": 8,\n"
                "      \"pixel_all8_cube_posZ\": \"0x%08X\",\n"
                "      \"expected_rgba_cube_posZ\": [114, 149, 142, 255],\n"
                "      \"pixel_all8_cube_posX\": \"0x%08X\",\n"
                "      \"expected_rgba_cube_posX\": [162, 117, 110, 255],\n"
                "      \"bc_hw_uploads\": %u\n"
                "    },\n"
                "    \"test4_sm2_sm3_dynamic\": {\n"
                "      \"passed\": %s,\n"
                "      \"sm2_passed\": %s,\n"
                "      \"sm2_const_set_a_pixel\": \"0x%08X\",\n"
                "      \"sm2_const_set_b_pixel\": \"0x%08X\",\n"
                "      \"sm2_sha256_cache_misses\": %u,\n"
                "      \"sm2_sha256_cache_hits\": %u,\n"
                "      \"sm3_passed\": %s,\n"
                "      \"sm3_branch_true_pixel\": \"0x%08X\",\n"
                "      \"sm3_branch_false_pixel\": \"0x%08X\",\n"
                "      \"sm3_sha256_cache_misses\": %u,\n"
                "      \"sm3_sha256_cache_hits\": %u\n"
                "    },\n"
                "    \"test5_negative_recovery\": {\n"
                "      \"passed\": %s,\n"
                "      \"invalid_magic_rejected\": %s,\n"
                "      \"invalid_magic_err\": %u,\n"
                "      \"oob_gpa_rejected\": %s,\n"
                "      \"oob_gpa_err\": %u,\n"
                "      \"malformed_bytecode_rejected\": %s,\n"
                "      \"malformed_bytecode_err\": %u,\n"
                "      \"next_valid_batch_recovered\": %s,\n"
                "      \"recovered_pixel\": \"0x%08X\",\n"
                "      \"bar2_reset_verified\": %s,\n"
                "      \"telemetry_preserved_across_reset\": %s,\n"
                "      \"post_reset_pixel\": \"0x%08X\"\n"
                "    },\n"
                "    \"test6_d3d9_half_pixel_multitex\": {\n"
                "      \"passed\": %s,\n"
                "      \"multi_ps_matched\": %u,\n"
                "      \"eight_ps_matched\": %u,\n"
                "      \"expected_pixels\": 16384\n"
                "    }\n"
                "  },\n"
                "  \"telemetry\": {\n"
                "    \"batch_count\": %u,\n"
                "    \"draw_count\": %u,\n"
                "    \"fault_count\": %u,\n"
                "    \"soft_reject_count\": %u,\n"
                "    \"reset_count\": %u,\n"
                "    \"gpu_us\": %llu,\n"
                "    \"shader_cache_hits\": %u,\n"
                "    \"shader_cache_misses\": %u,\n"
                "    \"shader_cache_entries\": %u,\n"
                "    \"pso_cache_hits\": %u,\n"
                "    \"pso_cache_misses\": %u,\n"
                "    \"pso_cache_entries\": %u,\n"
                "    \"dss_cache_entries\": %u,\n"
                "    \"sampler_cache_entries\": %u,\n"
                "    \"bc_hw_uploads\": %u,\n"
                "    \"bc_sw_uploads\": %u\n"
                "  },\n"
                "  \"all_passed\": %s\n"
                "}\n",
                init_stats.device_name,
                init_stats.supports_bc_compression ? "true" : "false",
                init_stats.depth24_stencil8_supported ? "true" : "false",
                bar2_ok ? "true" : "false",
                reg_id, reg_ver, reg_caps, optin_caps, reg_status,
                (t1_320_ok && t1_flip_ok && t1_1728_ok) ? "true" : "false",
                t1_320_ok ? "true" : "false", t1_320_bg, t1_320_outer, t1_320_center,
                t1_flip_ok ? "true" : "false", t1_320_flipped,
                t1_1728_ok ? "true" : "false", t1_1728_bg, t1_1728_outer, t1_1728_center,
                ram.sync2d_from_cpu_calls,
                t2_ok ? "true" : "false", t2_bg, t2_blended,
                (t2_blended >> 16u) & 0xFFu, (t2_blended >> 8u) & 0xFFu, t2_blended & 0xFFu,
                t3_ok ? "true" : "false", t3_px_all8, t3_px_cube_px, t3_bc_hw_uploads,
                (t4_sm2_ok && t4_sm3_ok) ? "true" : "false",
                t4_sm2_ok ? "true" : "false", t4_sm2_pxA, t4_sm2_pxB,
                t4_sm2_misses_delta, t4_sm2_hits_delta,
                t4_sm3_ok ? "true" : "false", t4_sm3_pxTrue, t4_sm3_pxFalse,
                t4_sm3_misses_delta, t4_sm3_hits_delta,
                (t5_magic_ok && t5_oob_ok && t5_badbc_ok && t5_recover_ok && t5_reset_ok) ? "true" : "false",
                t5_magic_ok ? "true" : "false", t5_err_magic,
                t5_oob_ok ? "true" : "false", t5_err_oob,
                t5_badbc_ok ? "true" : "false", t5_err_badbc,
                t5_recover_ok ? "true" : "false", t5_recover_px,
                t5_reset_ok ? "true" : "false",
                t5_telemetry_preserved ? "true" : "false",
                t5_post_reset_px,
                (t6_multi_ok && t6_eight_ok) ? "true" : "false",
                t6_multi_matched, t6_eight_matched,
                total_batches, total_draws, total_faults,
                g_bar2.soft_reject_count, g_bar2.reset_count,
                (unsigned long long)total_gpu_us,
                final_stats.shader_cache_hits, final_stats.shader_cache_misses,
                final_stats.shader_cache_entries,
                final_stats.pso_cache_hits, final_stats.pso_cache_misses,
                final_stats.pso_cache_entries,
                final_stats.dss_cache_entries, final_stats.sampler_cache_entries,
                final_stats.bc_hw_uploads, final_stats.bc_sw_uploads,
                all_passed ? "true" : "false");
            fclose(jf);

            printf("=== RESULT: %s (artifact: %s) ===\n",
                   all_passed ? "ALL TESTS PASSED" : "FAILED", json_path);

            g7_r3d_bar2_destroy(&g_bar2);
            free(bb);
            free(ram.mem);
            return all_passed ? 0 : 1;
        }
    }
}
