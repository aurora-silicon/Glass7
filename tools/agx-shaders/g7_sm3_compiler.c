/* SPDX-License-Identifier: MIT */
/*
 * Extended Mesa LLVM-free SPIR-V -> NIR -> G15C (T6031 / AGX3B / HAL200)
 * Direct3D 9 SM 2.0 / 2.a / 2.b / 3.0 graphics shader compiler & .g7sb v2
 * bundle packer.
 *
 * Supports:
 *   - General 8-sampler PS (s0..s7) and 4-sampler VS (s0..s3) native AGX3B
 *     2D / Cube / 3D texture sampling (texld, texldp, texldb, texldl, texldd)
 *     without requiring libagx.
 *   - Large UBO constant buffers (up to 256 VS float4s + 16 int4 + bool mask,
 *     224 PS float4s + 16 int4 + bool mask, dynamic c[a0.x + N] / c[aL + N])
 *     lowered to speculatable global constant loads from 64-bit Ioto preamble
 *     pointers, preventing Mesa AGX3B 0x100000000 speculative zero-page loads.
 *   - Structured dynamic branching and bounded loops (if/ifc/else/rep/loop/
 *     break/breakc/predication).
 *   - Fragment discard (texkill -> sample_mask_deferred_g17p + punch-through),
 *     depth output (oDepth -> gl_FragDepth -> store_zs_agx), vPos (gl_FragCoord),
 *     vFace (gl_FrontFacing), screen-space derivatives (dsx/dsy), and MRT
 *     oC0..oC3.
 *   - Strict nir_validate_shader() at every stage, post-compile NIR & AGX3B
 *     disassembly zero-page (0x100000000) audits, AGX3b.xml disassembly, and
 *     SHA-256-attested .g7sb v2 bundle emission.
 */

#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/macros.h"
#include "util/ralloc.h"
#include "util/format/u_format.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/spirv/nir_spirv.h"
#include "spirv_info.h"

#include "agx_compile.h"
#include "agx_nir.h"
#include "agx3_graphics_program.h"
#include "disasm.h"
#include "layout.h"
#include "agx_bg_eot_key.h"
#include "agx_bytes.h"
#include "agx_chip.h"
#include "agx_ioto_state_core.h"
#include "agx_pack.h"
#include "agx_tilebuffer.h"
#include "agx_uvs.h"
#include "agx_vdm_state_update_core.h"
#include "agx3_code_container_core.h"

#include "mesa_lead.h"
#include "g7_render.h"

#define G15C_CORES_PER_CLUSTER   10u
#define G15C_NUM_CLUSTERS        4u

/* Extended G7R_DATA_VA pointer slots (disjoint from G7R_VS_UNIFORM_OFF=0x0000
 * and G7R_CLEAR_COLOR_OFF=0x0040, and FS rodata at 0x0400). */
#define G7S_SM3_VS_UBO_PTR_OFF   0x0010u
#define G7S_SM3_PS_UBO_PTR_OFF   0x0020u
#define G7S_SM3_FS_RODATA_OFF    0x0400u
#define G7S_SM3_FS_RODATA_MAX    512u
#define G7S_SM3_UBO_BINDING      8u
#define G7S_SM3_MAX_PS_SAMPLERS  8u
#define G7S_SM3_MAX_VS_SAMPLERS  4u
#define G7S_SM3_MAX_RTS          4u

/* .g7sb v2 binary bundle wire format constants. */
#define G7SB_MAGIC               UINT32_C(0x42533747) /* "G7SB" */
#define G7SB_VERSION_V2          UINT32_C(2)
#define G7S_SM3_ABI_VERSION      UINT32_C(2)
#define G7S_CHIP_G15C            UINT32_C(0x6031)
#define G7S_ISA_AGX3B            UINT32_C(0x3342)
#define G7SB_HEADER_BYTES        128u
#define G7S_META_WIRE_BYTES      136u
#define G7S_SM3_ABI_WIRE_BYTES   160u

/* .g7sb v2 header flags */
#define G7S_V2_FLAG_Y_FLIP       (UINT32_C(1) << 0)
#define G7S_V2_FLAG_DISCARD      (UINT32_C(1) << 1)
#define G7S_V2_FLAG_DEPTH        (UINT32_C(1) << 2)
#define G7S_V2_FLAG_DERIVATIVES  (UINT32_C(1) << 3)
#define G7S_V2_FLAG_VS_UBO       (UINT32_C(1) << 4)
#define G7S_V2_FLAG_PS_UBO       (UINT32_C(1) << 5)
#define G7S_V2_FLAG_VS_LOOPS     (UINT32_C(1) << 6)
#define G7S_V2_FLAG_PS_LOOPS     (UINT32_C(1) << 7)

#ifdef G7_MESA_STANDALONE_NO_LIBAGX
/* Standalone LLVM-free stubs for libagx symbols referenced by agx_compile.c.
 * Unlike the SM 2.0 stub, agx_nir_pack_uniform_levels_ex is an optional
 * uniform-level optimization pass and safely returns false for textured shaders! */
nir_alu_type agx_image_store_base_type(const nir_intrinsic_instr *intr);
nir_alu_type agx_image_store_base_type(const nir_intrinsic_instr *intr)
{
    (void)intr;
    fprintf(stderr, "g7_sm3_compiler: fatal: storage image_store unsupported without libagx\n");
    abort();
}

bool agx_nir_pack_uniform_levels_ex(struct nir_shader *s, bool allow_half_stores);
bool agx_nir_pack_uniform_levels_ex(struct nir_shader *s, bool allow_half_stores)
{
    (void)s;
    (void)allow_half_stores;
    return false;
}
#endif

/* ---- Self-contained SHA-256 for .g7sb v2 attestation ---- */

static inline uint32_t rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

static void sha256_compute(const uint8_t *data, size_t len, uint8_t out[32])
{
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };

    uint64_t bit_len = (uint64_t)len * 8u;
    size_t padded = ((len + 9u + 63u) / 64u) * 64u;
    uint8_t *buf = (uint8_t *)calloc(1u, padded);
    if (!buf)
        abort();
    if (len > 0)
        memcpy(buf, data, len);
    buf[len] = 0x80u;
    for (unsigned i = 0; i < 8u; ++i)
        buf[padded - 1u - i] = (uint8_t)(bit_len >> (8u * i));

    for (size_t blk = 0; blk < padded; blk += 64u) {
        uint32_t w[64];
        for (unsigned i = 0; i < 16u; ++i) {
            const uint8_t *p = buf + blk + 4u * i;
            w[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                   ((uint32_t)p[2] << 8) | (uint32_t)p[3];
        }
        for (unsigned i = 16u; i < 64u; ++i) {
            uint32_t s0 = rotr32(w[i - 15u], 7) ^ rotr32(w[i - 15u], 18) ^ (w[i - 15u] >> 3);
            uint32_t s1 = rotr32(w[i - 2u], 17) ^ rotr32(w[i - 2u], 19) ^ (w[i - 2u] >> 10);
            w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (unsigned i = 0; i < 64u; ++i) {
            uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    free(buf);
    for (unsigned i = 0; i < 8u; ++i) {
        out[4u * i + 0u] = (uint8_t)(h[i] >> 24);
        out[4u * i + 1u] = (uint8_t)(h[i] >> 16);
        out[4u * i + 2u] = (uint8_t)(h[i] >> 8);
        out[4u * i + 3u] = (uint8_t)(h[i]);
    }
}

static void sha256_to_hex(const uint8_t digest[32], char hex_out[65])
{
    static const char hx[] = "0123456789abcdef";
    for (unsigned i = 0; i < 32u; ++i) {
        hex_out[2u * i] = hx[digest[i] >> 4];
        hex_out[2u * i + 1u] = hx[digest[i] & 0xfu];
    }
    hex_out[64] = '\0';
}

/* ---- Little-endian wire writers ---- */

static inline void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void put_le64(uint8_t *p, uint64_t v)
{
    put_le32(p, (uint32_t)(v & UINT64_C(0xffffffff)));
    put_le32(p + 4, (uint32_t)(v >> 32));
}

static inline size_t align_up(size_t v, size_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

/* ---- File I/O & NIR Helpers ---- */

static uint32_t *read_spirv(const char *path, size_t *word_count_out,
                            uint8_t sha256_out[32])
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "g7_sm3_compiler: failed to open SPIR-V %s\n", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || (sz & 3) != 0) {
        fclose(f);
        fprintf(stderr, "g7_sm3_compiler: invalid SPIR-V size %ld in %s\n", sz, path);
        return NULL;
    }
    rewind(f);
    uint32_t *words = (uint32_t *)malloc((size_t)sz);
    if (!words) {
        fclose(f);
        return NULL;
    }
    if (fread(words, 1, (size_t)sz, f) != (size_t)sz) {
        free(words);
        fclose(f);
        return NULL;
    }
    fclose(f);
    sha256_compute((const uint8_t *)words, (size_t)sz, sha256_out);
    *word_count_out = (size_t)sz / 4u;
    return words;
}

static bool write_binary_file(const char *dir, const char *name,
                              const void *data, size_t size)
{
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (n <= 0 || (size_t)n >= sizeof(path))
        return false;
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "g7_sm3_compiler: failed to open %s\n", path);
        return false;
    }
    if (size > 0 && fwrite(data, 1, size, f) != size) {
        fclose(f);
        return false;
    }
    return fclose(f) == 0;
}

static bool dump_nir_file(const char *dir, const char *name, nir_shader *nir)
{
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (n <= 0 || (size_t)n >= sizeof(path))
        return false;
    FILE *f = fopen(path, "w");
    if (!f)
        return false;
    nir_print_shader(nir, f);
    return fclose(f) == 0;
}

static unsigned count_nir_instrs(nir_shader *nir)
{
    unsigned count = 0u;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                (void)instr;
                count++;
            }
        }
    }
    return count;
}

static bool audit_nir_zero_page(nir_shader *nir, const char *stage_name)
{
    unsigned hits = 0u;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_load_const) {
                    nir_load_const_instr *lc = nir_instr_as_load_const(instr);
                    if (lc->def.bit_size == 64u) {
                        for (unsigned c = 0; c < lc->def.num_components; ++c) {
                            uint64_t v = lc->value[c].u64;
                            if (v >= UINT64_C(0x100000000) && v < UINT64_C(0x100004000)) {
                                fprintf(stderr,
                                        "g7_sm3_compiler: FORBIDDEN NIR 64-bit zero-page const 0x%" PRIx64
                                        " in %s!\n", v, stage_name);
                                hits++;
                            }
                        }
                    }
                } else if (instr->type == nir_instr_type_alu) {
                    nir_alu_instr *alu = nir_instr_as_alu(instr);
                    if (alu->op == nir_op_pack_64_2x32_split) {
                        nir_def *hi = alu->src[1].src.ssa;
                        nir_alu_instr *hi_alu = hi ? nir_def_as_alu_or_null(hi) : NULL;
                        if (nir_src_is_const(alu->src[1].src) &&
                            nir_src_as_uint(alu->src[1].src) == 1u) {
                            fprintf(stderr,
                                    "g7_sm3_compiler: FORBIDDEN split zero-page hi=1 in %s!\n",
                                    stage_name);
                            hits++;
                        } else if (hi_alu && hi_alu->op == nir_op_bcsel) {
                            bool a1 = nir_src_is_const(hi_alu->src[1].src) &&
                                      nir_src_as_uint(hi_alu->src[1].src) == 1u;
                            bool a2 = nir_src_is_const(hi_alu->src[2].src) &&
                                      nir_src_as_uint(hi_alu->src[2].src) == 1u;
                            if (a1 || a2) {
                                fprintf(stderr,
                                        "g7_sm3_compiler: FORBIDDEN bcsel zero-page hi=1 in %s!\n",
                                        stage_name);
                                hits++;
                            }
                        }
                    }
                }
            }
        }
    }
    return hits == 0u;
}

static bool disassemble_and_audit_agx3b(const char *dir, const char *name,
                                        const uint8_t *code, size_t size,
                                        unsigned *instr_count_out,
                                        unsigned *zero_page_hits_out)
{
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (n <= 0 || (size_t)n >= sizeof(path))
        return false;
    FILE *f = fopen(path, "w");
    if (!f)
        return false;

    size_t offset = 0;
    unsigned count = 0;
    bool hit_stop = false;
    while (offset < size) {
        uint8_t buf[64] = {0};
        size_t avail = size - offset;
        if (avail > sizeof(buf))
            avail = sizeof(buf);
        memcpy(buf, code + offset, avail);
        fprintf(f, "%04zx: ", offset);
        signed dec = agx3b_disassemble_instr(
            (BITSET_WORD *)buf, f, (unsigned)offset, avail, false);
        size_t len = dec < 0 ? (size_t)-dec : (size_t)dec;
        if (dec == 0 || len == 0 || len > avail) {
            fclose(f);
            fprintf(stderr, "g7_sm3_compiler: AGX3B disasm failed at +%#zx in %s\n",
                    offset, name);
            return false;
        }
        count++;
        if (len == 4 && agx_load_le32(buf) == UINT32_C(0x0000000e)) {
            hit_stop = true;
            offset += len;
            break;
        }
        offset += len;
    }
    fclose(f);
    if (!hit_stop) {
        fprintf(stderr, "g7_sm3_compiler: AGX3B shader %s never reached 0x0000000e stop\n", name);
        return false;
    }
    for (size_t i = offset; i < size; ++i) {
        if (code[i] != 0) {
            fprintf(stderr, "g7_sm3_compiler: nonzero byte %02x after stop in %s+%#zx\n",
                    code[i], name, i);
            return false;
        }
    }

    FILE *rf = fopen(path, "r");
    if (!rf)
        return false;
    char line[512];
    unsigned hits = 0u;
    while (fgets(line, sizeof(line), rf)) {
        if (strstr(line, "100000000") != NULL) {
            fprintf(stderr, "g7_sm3_compiler: FORBIDDEN 0x100000000 in %s: %s", name, line);
            hits++;
        }
    }
    fclose(rf);

    *instr_count_out = count;
    *zero_page_hits_out = hits;
    return hits == 0u;
}

/* ---- SM3 NIR Lowering Passes (Push Constants, UBOs, 8-Sampler Textures, ZS) ---- */

struct push_const_ctx {
    unsigned max_halfs;
    bool error;
};

static bool lower_push_constant_to_preamble(nir_builder *b,
                                            nir_intrinsic_instr *intr,
                                            void *data)
{
    struct push_const_ctx *ctx = (struct push_const_ctx *)data;
    if (intr->intrinsic != nir_intrinsic_load_push_constant)
        return false;
    if (!nir_src_is_const(intr->src[0])) {
        fprintf(stderr, "g7_sm3_compiler: non-constant push constant offset unsupported\n");
        ctx->error = true;
        return false;
    }
    unsigned byte_off = nir_intrinsic_base(intr) + nir_src_as_uint(intr->src[0]);
    unsigned byte_len = intr->def.num_components * (intr->def.bit_size / 8u);
    if ((byte_off & 1u) != 0u || (byte_len & 1u) != 0u) {
        fprintf(stderr, "g7_sm3_compiler: unaligned push constant load off=%u len=%u\n",
                byte_off, byte_len);
        ctx->error = true;
        return false;
    }
    unsigned start_half = byte_off / 2u;
    unsigned end_half = (byte_off + byte_len) / 2u;
    if (end_half > ctx->max_halfs) {
        fprintf(stderr, "g7_sm3_compiler: push constant half %u exceeds budget %u\n",
                end_half, ctx->max_halfs);
        ctx->error = true;
        return false;
    }
    b->cursor = nir_before_instr(&intr->instr);
    nir_def *val = nir_load_preamble(b, intr->def.num_components,
                                     intr->def.bit_size, start_half);
    nir_def_replace(&intr->def, val);
    return true;
}

struct ubo_lower_ctx {
    unsigned ubo_ptr_half;
    bool used_ubo;
    bool error;
};

static bool lower_ubo_to_speculatable_global(nir_builder *b,
                                             nir_intrinsic_instr *intr,
                                             void *data)
{
    struct ubo_lower_ctx *ctx = (struct ubo_lower_ctx *)data;
    if (intr->intrinsic != nir_intrinsic_load_ubo)
        return false;

    b->cursor = nir_before_instr(&intr->instr);
    nir_def *base_va = nir_load_preamble(b, 1, 64, ctx->ubo_ptr_half);
    nir_def *offset = intr->src[1].ssa;
    nir_def *off64 = offset->bit_size == 64 ? offset : nir_u2u64(b, offset);
    nir_def *addr = nir_iadd(b, base_va, off64);

    /* Mark every UBO constant load speculatable + reorderable + non-writable:
     * all dynamic indices are clamped to [0, max_consts-1] in GLSL so the
     * mapped 16 KiB constant page is unconditionally readable on all lanes,
     * preventing agx_nir_opt_flatten_loads from injecting 0x100000000 loads! */
    nir_def *val = nir_load_global_constant(
        b, intr->def.num_components, intr->def.bit_size, addr,
        .align_mul = MAX2(nir_intrinsic_align_mul(intr), 4u),
        .align_offset = nir_intrinsic_align_offset(intr),
        .access = ACCESS_CAN_SPECULATE | ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE);
    nir_def_replace(&intr->def, val);
    ctx->used_ubo = true;
    return true;
}

static bool drop_dead_vulkan_descriptors(nir_builder *b,
                                         nir_intrinsic_instr *intr,
                                         void *data)
{
    (void)data;
    if (intr->intrinsic != nir_intrinsic_vulkan_resource_index &&
        intr->intrinsic != nir_intrinsic_load_vulkan_descriptor &&
        intr->intrinsic != nir_intrinsic_vulkan_resource_reindex)
        return false;
    b->cursor = nir_before_instr(&intr->instr);
    nir_def_replace(&intr->def,
                    nir_undef(b, intr->def.num_components, intr->def.bit_size));
    return true;
}

struct tex_bind_ctx {
    unsigned max_samplers;
    uint32_t sampler_mask;
    bool error;
};

static bool lower_tex_derefs_to_indices(nir_builder *b, nir_tex_instr *tex,
                                        void *data)
{
    (void)b;
    struct tex_bind_ctx *ctx = (struct tex_bind_ctx *)data;
    int tex_deref_idx = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
    int smp_deref_idx = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);

    if (tex_deref_idx < 0 && smp_deref_idx < 0)
        return false;

    unsigned binding = 0u;
    if (tex_deref_idx >= 0) {
        nir_deref_instr *deref = nir_src_as_deref(tex->src[tex_deref_idx].src);
        nir_variable *var = deref ? nir_deref_instr_get_variable(deref) : NULL;
        if (!var) {
            fprintf(stderr, "g7_sm3_compiler: non-variable texture deref unsupported\n");
            ctx->error = true;
            return false;
        }
        binding = (unsigned)var->data.binding;
        nir_tex_instr_remove_src(tex, (unsigned)tex_deref_idx);
    }

    smp_deref_idx = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);
    if (smp_deref_idx >= 0) {
        nir_deref_instr *deref = nir_src_as_deref(tex->src[smp_deref_idx].src);
        nir_variable *var = deref ? nir_deref_instr_get_variable(deref) : NULL;
        if (!var) {
            fprintf(stderr, "g7_sm3_compiler: non-variable sampler deref unsupported\n");
            ctx->error = true;
            return false;
        }
        if ((unsigned)var->data.binding != binding) {
            fprintf(stderr, "g7_sm3_compiler: mismatched texture/sampler binding\n");
            ctx->error = true;
            return false;
        }
        nir_tex_instr_remove_src(tex, (unsigned)smp_deref_idx);
    }

    if (binding >= ctx->max_samplers) {
        fprintf(stderr, "g7_sm3_compiler: sampler binding %u exceeds max %u\n",
                binding, ctx->max_samplers);
        ctx->error = true;
        return false;
    }

    tex->texture_index = binding;
    tex->sampler_index = binding;
    ctx->sampler_mask |= (UINT32_C(1) << binding);
    return true;
}

static bool move_tex_coord_to_backend1(nir_builder *b, nir_tex_instr *tex,
                                       void *data)
{
    (void)b;
    (void)data;
    if (nir_tex_instr_src_index(tex, nir_tex_src_backend1) >= 0)
        return false;
    int cidx = nir_tex_instr_src_index(tex, nir_tex_src_coord);
    if (cidx < 0)
        return false;
    nir_def *coord = nir_steal_tex_src(tex, nir_tex_src_coord);
    nir_tex_instr_add_src(tex, nir_tex_src_backend1, coord);
    return true;
}

static bool fold_shader_part_tests_zs(nir_builder *b,
                                      nir_intrinsic_instr *intr,
                                      void *data)
{
    (void)data;
    if (intr->intrinsic != nir_intrinsic_load_shader_part_tests_zs_agx)
        return false;
    b->cursor = nir_before_instr(&intr->instr);
    nir_def_replace(&intr->def, nir_imm_intN_t(b, UINT16_MAX, intr->def.bit_size));
    return true;
}

static struct agx_device_key make_g15c_dev_key(void)
{
    return (struct agx_device_key){
        .chip = AGX_CHIP_G15C,
        .encoding = AGX_ISA_ENCODING_AGX3B,
        .needs_g13x_coherency = U_TRISTATE_NO,
        .soft_fault = false,
        .shader_quad_control = false,
        .emit_agx3d = false,
    };
}

static unsigned type_size_vec4(const struct glsl_type *type, bool bindless)
{
    (void)bindless;
    return glsl_count_attribute_slots(type, false);
}

struct stage_ingest_info {
    bool uses_ubo;
    uint32_t sampler_mask;
    unsigned reserved_halfs;
    uint8_t spv_sha256[32];
};

static nir_shader *spirv_sm3_to_nir(const char *path, mesa_shader_stage stage,
                                    struct stage_ingest_info *info_out)
{
    memset(info_out, 0, sizeof(*info_out));
    size_t word_count = 0;
    uint32_t *words = read_spirv(path, &word_count, info_out->spv_sha256);
    if (!words)
        return NULL;

    const struct spirv_capabilities spirv_caps = {
        .Shader = true,
        .PhysicalStorageBufferAddresses = true,
        .Int64 = true,
    };
    const struct spirv_to_nir_options spirv_opts = {
        .environment = NIR_SPIRV_VULKAN,
        .capabilities = &spirv_caps,
        .ssbo_addr_format = nir_address_format_64bit_global,
        .phys_ssbo_addr_format = nir_address_format_64bit_global,
        .ubo_addr_format = nir_address_format_32bit_index_offset,
        .push_const_addr_format = nir_address_format_32bit_offset,
        .shared_addr_format = nir_address_format_32bit_offset,
        .min_ssbo_alignment = 16,
        .min_ubo_alignment = 16,
    };

    nir_shader *nir = spirv_to_nir(words, word_count, NULL, stage, "main",
                                   &spirv_opts, &agx_nir_options);
    free(words);
    if (!nir) {
        fprintf(stderr, "g7_sm3_compiler: spirv_to_nir failed for %s\n", path);
        return NULL;
    }

    NIR_PASS(_, nir, nir_lower_variable_initializers, nir_var_function_temp);
    NIR_PASS(_, nir, nir_lower_returns);
    NIR_PASS(_, nir, nir_inline_functions);
    nir_remove_non_entrypoints(nir);
    NIR_PASS(_, nir, nir_opt_deref);
    NIR_PASS(_, nir, nir_lower_global_vars_to_local);
    NIR_PASS(_, nir, nir_lower_var_copies);
    NIR_PASS(_, nir, nir_split_struct_vars, nir_var_function_temp);

    bool progress;
    do {
        progress = false;
        NIR_PASS(progress, nir, nir_lower_vars_to_ssa);
        NIR_PASS(progress, nir, nir_opt_copy_prop);
        NIR_PASS(progress, nir, nir_opt_dce);
        NIR_PASS(progress, nir, nir_opt_constant_folding);
    } while (progress);

    NIR_PASS(_, nir, nir_lower_system_values);
    NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries,
             nir_shader_get_entrypoint(nir), nir_var_shader_out);
    NIR_PASS(_, nir, nir_lower_global_vars_to_local);
    NIR_PASS(_, nir, nir_lower_var_copies);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);

    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
             nir_address_format_32bit_offset);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ubo,
             nir_address_format_32bit_index_offset);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global,
             nir_address_format_64bit_global);

    do {
        progress = false;
        NIR_PASS(progress, nir, nir_opt_copy_prop);
        NIR_PASS(progress, nir, nir_opt_constant_folding);
        NIR_PASS(progress, nir, nir_opt_dce);
    } while (progress);

    /* Lower push constants (VS vertex buffer pointer at u0..u3). */
    const unsigned push_budget = (stage == MESA_SHADER_VERTEX) ? 4u : 0u;
    struct push_const_ctx pctx = {
        .max_halfs = push_budget,
        .error = false,
    };
    NIR_PASS(_, nir, nir_shader_intrinsics_pass,
             lower_push_constant_to_preamble,
             nir_metadata_control_flow, &pctx);
    if (pctx.error) {
        ralloc_free(nir);
        return NULL;
    }

    /* Lower std140 UBO constant buffers to speculatable global loads from
     * preamble 64-bit base pointer (VS: u4..u7, FS: u0..u3). */
    const unsigned ubo_ptr_half = (stage == MESA_SHADER_VERTEX) ? 4u : 0u;
    struct ubo_lower_ctx uctx = {
        .ubo_ptr_half = ubo_ptr_half,
        .used_ubo = false,
        .error = false,
    };
    NIR_PASS(_, nir, nir_shader_intrinsics_pass,
             lower_ubo_to_speculatable_global,
             nir_metadata_control_flow, &uctx);
    if (uctx.error) {
        ralloc_free(nir);
        return NULL;
    }
    info_out->uses_ubo = uctx.used_ubo;
    if (stage == MESA_SHADER_VERTEX) {
        info_out->reserved_halfs = uctx.used_ubo ? 8u : 4u;
    } else {
        info_out->reserved_halfs = uctx.used_ubo ? 4u : 0u;
    }

    /* Clean dead vulkan_resource_index / load_vulkan_descriptor after UBO lowering. */
    NIR_PASS(_, nir, nir_shader_intrinsics_pass,
             drop_dead_vulkan_descriptors,
             nir_metadata_control_flow, NULL);
    NIR_PASS(_, nir, nir_opt_dce);

    /* Lower shader I/O (varyings, gl_FragCoord, gl_FrontFacing, outputs). */
    NIR_PASS(_, nir, nir_lower_io,
             nir_var_shader_in | nir_var_shader_out,
             type_size_vec4,
             nir_lower_io_lower_64bit_to_32 |
             nir_lower_io_use_interpolated_input_intrinsics);

    /* Lower 8-sampler PS / 4-sampler VS textures cleanly to AGX3B native form. */
    struct tex_bind_ctx tctx = {
        .max_samplers = (stage == MESA_SHADER_VERTEX)
                            ? G7S_SM3_MAX_VS_SAMPLERS
                            : G7S_SM3_MAX_PS_SAMPLERS,
        .sampler_mask = 0u,
        .error = false,
    };
    NIR_PASS(_, nir, nir_shader_tex_pass, lower_tex_derefs_to_indices,
             nir_metadata_control_flow, &tctx);
    if (tctx.error) {
        ralloc_free(nir);
        return NULL;
    }
    info_out->sampler_mask = tctx.sampler_mask;

    if (tctx.sampler_mask != 0u) {
        const nir_lower_tex_options tex_opts = {
            .lower_txp = ~0u,
            .lower_invalid_implicit_lod = true,
            .lower_txd_cube_map = true,
        };
        NIR_PASS(_, nir, nir_lower_tex, &tex_opts);

        nir_tex_src_type_constraints c32 = {
            [nir_tex_src_coord] = {true, 32},
            [nir_tex_src_ddx] = {true, 32},
            [nir_tex_src_ddy] = {true, 32},
        };
        nir_tex_src_type_constraints c16 = {
            [nir_tex_src_lod] = {true, 16},
            [nir_tex_src_bias] = {true, 16},
        };
        NIR_PASS(_, nir, nir_legalize_16bit_sampler_srcs, c32);
        NIR_PASS(_, nir, nir_legalize_16bit_sampler_srcs, c16);
        NIR_PASS(_, nir, nir_opt_constant_folding);
        NIR_PASS(_, nir, nir_shader_tex_pass, move_tex_coord_to_backend1,
                 nir_metadata_control_flow, NULL);
    }

    /* Remove dead uniform variables (UBO / samplers) now lowered to intrinsics/indices. */
    nir_foreach_uniform_variable_safe(var, nir) {
        exec_node_remove(&var->node);
    }
    NIR_PASS(_, nir, nir_opt_dce);

    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    nir_validate_shader(nir, "after spirv_sm3_to_nir");
    return nir;
}

static bool pack_g15c_code_container(uint8_t *dst, size_t dst_cap,
                                     const struct agx_shader_part *part,
                                     bool fragment,
                                     size_t *container_bytes_out,
                                     size_t *entry_offset_out)
{
    const size_t lead_size = AGX3_CONTAINER_LEAD; /* 0x340 */
    const size_t main_span = MAX2(part->info.main_size, part->info.binary_size);
    const size_t block_size = agx3_code_block_size(main_span);

    if (!part->binary || !block_size || part->info.has_preamble ||
        part->info.main_size == 0 ||
        part->info.main_offset != 0 ||
        part->info.main_size > part->info.binary_size ||
        lead_size + block_size > dst_cap) {
        fprintf(stderr,
                "g7_sm3_compiler: invalid code container geometry: "
                "bin=%u main=%u@%u block=%zu cap=%zu\n",
                part->info.binary_size, part->info.main_size,
                part->info.main_offset, block_size, dst_cap);
        return false;
    }

    memset(dst, 0, lead_size + block_size);
    agx3_build_container_lead(dst, AGX_CHIP_G15C, G15C_CORES_PER_CLUSTER);
    if (!agx3_build_code_block(dst + lead_size, block_size,
                               (const uint8_t *)part->binary + part->info.main_offset,
                               part->info.main_size, main_span,
                               NULL, fragment)) {
        fprintf(stderr, "g7_sm3_compiler: agx3_build_code_block failed\n");
        return false;
    }

    uint8_t expected_const[AGX3_CONTAINER_CONSTANT_PROGRAM_SIZE];
    agx3_build_container_constant_program(expected_const, fragment, false);
    if (memcmp(dst + lead_size + AGX3_CODE_BLOCK_HEADER_SIZE,
               expected_const, sizeof(expected_const)) != 0) {
        fprintf(stderr, "g7_sm3_compiler: container constant program mismatch\n");
        return false;
    }

    *container_bytes_out = lead_size + block_size;
    *entry_offset_out = lead_size + AGX3_CODE_BLOCK_ENTRY_OFFSET;
    return ((*entry_offset_out & 63u) == 0u);
}

static void pack_meta_wire(uint8_t out[G7S_META_WIRE_BYTES],
                           const struct g7_render_program_meta *m)
{
    uint32_t *u = (uint32_t *)out;
    (void)u;
    size_t o = 0;
    const uint32_t fields[23] = {
        m->magic, m->version, m->uvs_size, m->uvs_user_size,
        m->vs_osel, m->counts_32, m->counts_16,
        m->fs_cf_bindings, m->fs_reads_z, m->fs_fragment_control,
        m->fs_early_tests, m->fs_depth_layout, m->fs_disable_tri_merging,
        m->vit_bytes, m->rodata_bytes,
        m->vs_ioto_bytes, m->fs_ioto_bytes, m->bg_ioto_bytes, m->eot_ioto_bytes,
        m->tile_sample_size_B, m->tile_width_px, m->tile_height_px, m->samples,
    };
    for (unsigned i = 0; i < 23u; ++i) {
        put_le32(out + o, fields[i]);
        o += 4u;
    }
    put_le64(out + o, m->bg_rsrc_spec); o += 8u;
    put_le64(out + o, m->eot_rsrc_spec); o += 8u;
    for (unsigned i = 0; i < 7u; ++i) {
        put_le32(out + o, m->vdm_state_words[i]);
        o += 4u;
    }
    assert(o == G7S_META_WIRE_BYTES);
}

struct sm3_abi_wire_info {
    uint32_t vs_d3d9_ver;
    uint32_t ps_d3d9_ver;
    uint32_t flags;
    uint32_t vs_sampler_mask;
    uint32_t ps_sampler_mask;
    uint32_t mrt_mask;
    uint32_t vs_main_bytes;
    uint32_t fs_main_bytes;
    uint32_t vs_agx3b_instrs;
    uint32_t fs_agx3b_instrs;
    uint32_t vs_gprs;
    uint32_t fs_gprs;
    uint32_t vs_reserved_halfs;
    uint32_t fs_reserved_halfs;
    uint64_t vs_ubo_ptr_va;
    uint64_t ps_ubo_ptr_va;
    uint8_t  vs_spv_sha256[32];
    uint8_t  ps_spv_sha256[32];
};

static bool write_g7sb_v2(const char *out_dir,
                          const struct g7_render_program_meta *meta,
                          const struct sm3_abi_wire_info *abi,
                          const uint8_t *usc_helper,
                          const uint8_t *usc_code,
                          const uint8_t *vit, size_t vit_bytes,
                          const uint8_t *rodata, size_t rodata_bytes,
                          uint8_t bundle_sha256_out[32],
                          size_t *bundle_bytes_out)
{
    uint8_t meta_wire[G7S_META_WIRE_BYTES];
    pack_meta_wire(meta_wire, meta);

    uint8_t abi_wire[G7S_SM3_ABI_WIRE_BYTES];
    memset(abi_wire, 0, sizeof(abi_wire));
    size_t o = 0;
    put_le32(abi_wire + o, G7S_SM3_ABI_VERSION); o += 4u;
    put_le32(abi_wire + o, abi->vs_d3d9_ver); o += 4u;
    put_le32(abi_wire + o, abi->ps_d3d9_ver); o += 4u;
    put_le32(abi_wire + o, abi->flags); o += 4u;
    put_le32(abi_wire + o, abi->vs_sampler_mask); o += 4u;
    put_le32(abi_wire + o, abi->ps_sampler_mask); o += 4u;
    put_le32(abi_wire + o, abi->mrt_mask); o += 4u;
    put_le32(abi_wire + o, abi->vs_main_bytes); o += 4u;
    put_le32(abi_wire + o, abi->fs_main_bytes); o += 4u;
    put_le32(abi_wire + o, abi->vs_agx3b_instrs); o += 4u;
    put_le32(abi_wire + o, abi->fs_agx3b_instrs); o += 4u;
    put_le32(abi_wire + o, abi->vs_gprs); o += 4u;
    put_le32(abi_wire + o, abi->fs_gprs); o += 4u;
    put_le32(abi_wire + o, abi->vs_reserved_halfs); o += 4u;
    put_le32(abi_wire + o, abi->fs_reserved_halfs); o += 4u;
    put_le32(abi_wire + o, 0u); o += 4u; /* align to 64 B */
    put_le64(abi_wire + o, abi->vs_ubo_ptr_va); o += 8u;
    put_le64(abi_wire + o, abi->ps_ubo_ptr_va); o += 8u;
    memcpy(abi_wire + o, abi->vs_spv_sha256, 32u); o += 32u;
    memcpy(abi_wire + o, abi->ps_spv_sha256, 32u); o += 32u;
    assert(o <= G7S_SM3_ABI_WIRE_BYTES);

    size_t meta_off = G7SB_HEADER_BYTES;
    size_t abi_off = meta_off + sizeof(meta_wire);
    size_t helper_off = align_up(abi_off + sizeof(abi_wire), 64u);
    size_t code_off = align_up(helper_off + G7R_USC_HELPER_SIZE, 64u);
    size_t vit_off = align_up(code_off + G7R_USC_CODE_SIZE, 64u);
    size_t rodata_off = align_up(vit_off + vit_bytes, 64u);
    size_t total_bytes = align_up(rodata_off + rodata_bytes, 64u);

    uint8_t *buf = (uint8_t *)calloc(1u, total_bytes);
    if (!buf)
        return false;

    put_le32(buf + 0u,  G7SB_MAGIC);
    put_le32(buf + 4u,  G7SB_VERSION_V2);
    put_le32(buf + 8u,  G7S_CHIP_G15C);
    put_le32(buf + 12u, G7S_ISA_AGX3B);
    put_le32(buf + 16u, G7SB_HEADER_BYTES);
    put_le32(buf + 20u, (uint32_t)total_bytes);
    put_le32(buf + 24u, abi->flags);
    put_le32(buf + 28u, 0u);

    put_le32(buf + 64u,  (uint32_t)meta_off);
    put_le32(buf + 68u,  (uint32_t)sizeof(meta_wire));
    put_le32(buf + 72u,  (uint32_t)abi_off);
    put_le32(buf + 76u,  (uint32_t)sizeof(abi_wire));
    put_le32(buf + 80u,  (uint32_t)helper_off);
    put_le32(buf + 84u,  (uint32_t)G7R_USC_HELPER_SIZE);
    put_le32(buf + 88u,  (uint32_t)code_off);
    put_le32(buf + 92u,  (uint32_t)G7R_USC_CODE_SIZE);
    put_le32(buf + 96u,  (uint32_t)vit_off);
    put_le32(buf + 100u, (uint32_t)vit_bytes);
    put_le32(buf + 104u, (uint32_t)rodata_off);
    put_le32(buf + 108u, (uint32_t)rodata_bytes);

    memcpy(buf + meta_off, meta_wire, sizeof(meta_wire));
    memcpy(buf + abi_off, abi_wire, sizeof(abi_wire));
    memcpy(buf + helper_off, usc_helper, G7R_USC_HELPER_SIZE);
    memcpy(buf + code_off, usc_code, G7R_USC_CODE_SIZE);
    if (vit_bytes > 0)
        memcpy(buf + vit_off, vit, vit_bytes);
    if (rodata_bytes > 0)
        memcpy(buf + rodata_off, rodata, rodata_bytes);

    uint8_t payload_sha[32];
    sha256_compute(buf + 64u, total_bytes - 64u, payload_sha);
    memcpy(buf + 32u, payload_sha, 32u);

    sha256_compute(buf, total_bytes, bundle_sha256_out);
    *bundle_bytes_out = total_bytes;

    bool ok = write_binary_file(out_dir, "program.g7sb", buf, total_bytes);
    free(buf);
    return ok;
}

static bool parse_u32(const char *s, uint32_t *out)
{
    char *end = NULL;
    if (!s || !*s)
        return false;
    unsigned long long v = strtoull(s, &end, 0);
    if (!end || *end != '\0' || v > UINT32_MAX)
        return false;
    *out = (uint32_t)v;
    return true;
}

int main(int argc, char **argv)
{
    if (argc != 7) {
        fprintf(stderr,
                "usage: %s <vs.spv> <fs.spv> <vs_d3d9_ver> <ps_d3d9_ver> <y_flip> <out_dir>\n",
                argv[0]);
        return 1;
    }

    const char *vs_spv_path = argv[1];
    const char *fs_spv_path = argv[2];
    uint32_t vs_d3d9_ver = 0u, ps_d3d9_ver = 0u, y_flip_u32 = 1u;
    const char *out_dir = argv[6];

    if (!parse_u32(argv[3], &vs_d3d9_ver) ||
        !parse_u32(argv[4], &ps_d3d9_ver) ||
        !parse_u32(argv[5], &y_flip_u32)) {
        fprintf(stderr, "g7_sm3_compiler: invalid integer argument\n");
        return 1;
    }

    glsl_type_singleton_init_or_ref();

    /* 1. Vertex shader: SPIR-V -> NIR -> UBO/Tex lowering -> UVS -> AGX3B. */
    struct stage_ingest_info vs_in = {0};
    nir_shader *vs_nir = spirv_sm3_to_nir(vs_spv_path, MESA_SHADER_VERTEX, &vs_in);
    if (!vs_nir)
        return 3;
    unsigned vs_nir_instrs = count_nir_instrs(vs_nir);
    if (!dump_nir_file(out_dir, "vs.nir", vs_nir)) {
        ralloc_free(vs_nir);
        return 3;
    }

    agx_preprocess_nir_native(vs_nir, AGX_CHIP_G15C);
    NIR_PASS(_, vs_nir, nir_lower_io_to_scalar, nir_var_shader_out, NULL, NULL);
    vs_nir->info.known_interpolation_qualifiers = true;
    vs_nir->info.perspective_varyings = vs_nir->info.outputs_written;
    vs_nir->info.linear_varyings = 0;

    struct agx_unlinked_uvs_layout uvs = {0};
    NIR_PASS(_, vs_nir, agx_nir_lower_uvs, &uvs, false, false, -1);
    nir_validate_shader(vs_nir, "after vs agx_nir_lower_uvs");
    unsigned vs_agx_nir_instrs = count_nir_instrs(vs_nir);
    if (!dump_nir_file(out_dir, "vs.agx.nir", vs_nir)) {
        ralloc_free(vs_nir);
        return 3;
    }

    struct agx_shader_key vs_key = {
        .dev = make_g15c_dev_key(),
        .reserved_preamble = (uint16_t)vs_in.reserved_halfs,
        .no_preamble = true,
        .has_scratch = false,
        .promote_constants = false,
    };
    struct agx_shader_part vs_part = {0};
    if (!agx_compile_shader_nir(vs_nir, &vs_key, &vs_part)) {
        fprintf(stderr, "g7_sm3_compiler: VS agx_compile_shader_nir failed\n");
        ralloc_free(vs_nir);
        return 4;
    }
    if (!audit_nir_zero_page(vs_nir, "vs")) {
        free(vs_part.binary);
        ralloc_free(vs_nir);
        return 5;
    }
    ralloc_free(vs_nir);

    if (vs_part.info.has_preamble || vs_part.info.scratch_size ||
        vs_part.info.agx3_spectpr_scratch_size || vs_part.info.local_size ||
        vs_part.info.uses_global_atomics || vs_part.info.uses_ray_traversal ||
        vs_part.info.uses_resource_info_query || !vs_part.info.agx3_staging_known ||
        vs_part.info.nr_gprs == 0 ||
        vs_part.info.rodata.size_16 * 2u > G7R_RODATA_MAX_BYTES) {
        fprintf(stderr,
                "g7_sm3_compiler: VS unsupported resource shape: "
                "preamble=%u scratch=%u spectpr=%u gprs=%u rodata=%u\n",
                vs_part.info.has_preamble, vs_part.info.scratch_size,
                vs_part.info.agx3_spectpr_scratch_size, vs_part.info.nr_gprs,
                vs_part.info.rodata.size_16 * 2u);
        return 5;
    }

    /* 2. Fragment shader: SPIR-V -> NIR -> discard/depth/tex/tib -> AGX3B. */
    struct stage_ingest_info fs_in = {0};
    nir_shader *fs_nir = spirv_sm3_to_nir(fs_spv_path, MESA_SHADER_FRAGMENT, &fs_in);
    if (!fs_nir)
        return 6;
    unsigned fs_nir_instrs = count_nir_instrs(fs_nir);
    if (!dump_nir_file(out_dir, "fs.nir", fs_nir)) {
        ralloc_free(fs_nir);
        return 6;
    }

    uint32_t mrt_mask = 0u;
    unsigned nr_rts = 1u;
    for (unsigned rt = 0; rt < G7S_SM3_MAX_RTS; ++rt) {
        if (fs_nir->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_DATA0 + rt)) {
            mrt_mask |= (UINT32_C(1) << rt);
            if (rt + 1u > nr_rts)
                nr_rts = rt + 1u;
        }
    }
    const bool fs_writes_depth =
        (fs_nir->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_DEPTH)) != 0;
    const bool fs_uses_discard = fs_nir->info.fs.uses_discard;

    enum pipe_format rt_fmts[G7S_SM3_MAX_RTS];
    uint8_t colormasks[8] = {0};
    for (unsigned rt = 0; rt < nr_rts; ++rt) {
        rt_fmts[rt] = PIPE_FORMAT_R8G8B8A8_UNORM;
        colormasks[rt] = (mrt_mask & (UINT32_C(1) << rt)) ? 0xfu : 0u;
    }
    if (mrt_mask == 0u)
        colormasks[0] = 0xfu;

    struct agx_tilebuffer_layout tib =
        agx_build_tilebuffer_layout_for_imageblock(rt_fmts, (uint8_t)nr_rts, 1,
                                                   false, 64, 32768, 0);
    if (tib.spilled[0] || tib.nr_samples != 1 || tib.tile_size != 32 * 32) {
        fprintf(stderr, "g7_sm3_compiler: unexpected tilebuffer layout\n");
        ralloc_free(fs_nir);
        return 6;
    }
    const struct agx_ioto_g17p_imageblock imageblock = {
        .sample_size_B = tib.sample_size_B,
        .nr_samples = tib.nr_samples,
        .tile_size_px = tib.tile_size,
    };

    if (fs_uses_discard || fs_writes_depth) {
        NIR_PASS(_, fs_nir, agx_nir_lower_discard_zs_emit);
        NIR_PASS(_, fs_nir, agx_nir_lower_sample_mask_deferred_g17p, NULL);
        NIR_PASS(_, fs_nir, nir_shader_intrinsics_pass,
                 fold_shader_part_tests_zs, nir_metadata_control_flow, NULL);
    }

    agx_preprocess_nir_native(fs_nir, AGX_CHIP_G15C);
    NIR_PASS(_, fs_nir, agx_nir_lower_interpolation, false);

    unsigned bindless_base = 0;
    bool translucent = false;
#if G7_MESA_TIB_X_ALPHA_ONE
    NIR_PASS(_, fs_nir, agx_nir_lower_tilebuffer_with_conversions, &tib,
             colormasks, &bindless_base, NULL, &translucent, false,
             false, false, true, false, false);
#else
    NIR_PASS(_, fs_nir, agx_nir_lower_tilebuffer_with_conversions, &tib,
             colormasks, &bindless_base, NULL, &translucent, false,
             false, false, true, false);
#endif
    NIR_PASS(_, fs_nir, agx_nir_lower_g17p_tile_samples, tib.nr_samples);
    nir_validate_shader(fs_nir, "after fs agx lowering");
    unsigned fs_agx_nir_instrs = count_nir_instrs(fs_nir);
    if (!dump_nir_file(out_dir, "fs.agx.nir", fs_nir)) {
        ralloc_free(fs_nir);
        return 6;
    }

    struct agx_shader_key fs_key = {
        .dev = make_g15c_dev_key(),
        .reserved_preamble = (uint16_t)fs_in.reserved_halfs,
        .no_preamble = true,
        .has_scratch = false,
        .promote_constants = false,
        .fs = {
            .nr_samples = 1,
        },
    };
    struct agx_shader_part fs_part = {0};
    if (!agx_compile_shader_nir(fs_nir, &fs_key, &fs_part)) {
        fprintf(stderr, "g7_sm3_compiler: FS agx_compile_shader_nir failed\n");
        ralloc_free(fs_nir);
        return 7;
    }
    if (!audit_nir_zero_page(fs_nir, "fs")) {
        free(fs_part.binary);
        ralloc_free(fs_nir);
        return 8;
    }
    ralloc_free(fs_nir);

    if (fs_part.info.has_preamble || fs_part.info.scratch_size ||
        fs_part.info.agx3_spectpr_scratch_size || fs_part.info.local_size ||
        fs_part.info.uses_global_atomics || fs_part.info.uses_ray_traversal ||
        fs_part.info.uses_resource_info_query || !fs_part.info.agx3_staging_known ||
        fs_part.info.nr_gprs == 0 ||
        fs_part.info.rodata.size_16 * 2u > G7S_SM3_FS_RODATA_MAX) {
        fprintf(stderr,
                "g7_sm3_compiler: FS unsupported resource shape: "
                "preamble=%u scratch=%u spectpr=%u gprs=%u rodata=%u\n",
                fs_part.info.has_preamble, fs_part.info.scratch_size,
                fs_part.info.agx3_spectpr_scratch_size, fs_part.info.nr_gprs,
                fs_part.info.rodata.size_16 * 2u);
        return 8;
    }

    /* 3. Link VS/FS varyings -> VIT + VDM state update. */
    struct agx_varyings_vs linked_vs = {0};
    agx_assign_uvs(&linked_vs, &uvs, 0, 0);

    uint8_t vit[G7R_VIT_MAX_BYTES] = {0};
    unsigned vit_bytes = 0;
    bool gen_prim_id = false;
    if (fs_part.info.varyings.fs.nr_bindings > 0) {
        vit_bytes = AGX_CF_BINDING_HEADER_LENGTH +
                    fs_part.info.varyings.fs.nr_bindings * AGX_CF_BINDING_LENGTH;
        if (vit_bytes > sizeof(vit)) {
            fprintf(stderr, "g7_sm3_compiler: VIT size %u exceeds %zu\n",
                    vit_bytes, sizeof(vit));
            return 9;
        }
        agx_link_varyings_vs_fs(vit, &linked_vs, uvs.user_size,
                                &fs_part.info.varyings.fs,
                                0, 0, &gen_prim_id);
        if (gen_prim_id) {
            fprintf(stderr, "g7_sm3_compiler: unexpected generate_primitive_id\n");
            return 10;
        }
    }

    const struct agx_g17p_vertex_compile_info vs_ci = {
        .hardware_vertex = true,
        .has_preamble = false,
        .constant_program_allowed = false,
        .preamble_staging_known = false,
        .uvs_written = uvs.written,
        .position_off = uvs.group_offs[UVS_POSITION],
        .varyings_off = uvs.group_offs[UVS_VARYINGS],
        .psiz_off = uvs.group_offs[UVS_PSIZ],
        .layer_viewport_off = uvs.group_offs[UVS_LAYER_VIEWPORT],
        .clip_off = uvs.group_offs[UVS_CLIP_DIST],
        .uvs_size = uvs.size,
        .user_size = uvs.user_size,
    };
    struct agx_vdm_state_update_program_info vdm_prog = {0};
    if (!agx_g17p_vertex_program_info(AGX_CHIP_G15C, &vs_ci, &vdm_prog)) {
        fprintf(stderr, "g7_sm3_compiler: agx_g17p_vertex_program_info rejected VS UVS\n");
        return 11;
    }

    /* 4. BG Clear & EOT Store shaders (RT0 tilebuffer clear/store). */
    const enum pipe_format rt0_fmt = PIPE_FORMAT_R8G8B8A8_UNORM;
    struct agx_tilebuffer_layout rt0_tib =
        agx_build_tilebuffer_layout_for_imageblock(&rt0_fmt, 1, 1, false, 64, 32768, 0);
    const struct agx_ioto_g17p_imageblock rt0_ib = {
        .sample_size_B = rt0_tib.sample_size_B,
        .nr_samples = rt0_tib.nr_samples,
        .tile_size_px = rt0_tib.tile_size,
    };

    nir_builder bg_b = nir_builder_init_simple_shader(
        MESA_SHADER_FRAGMENT, &agx_nir_options, "g7_sm3_bg_clear");
    bg_b.shader->info.fs.untyped_color_outputs = true;
    nir_def *clear_color = nir_load_preamble(&bg_b, 4, 32, 4);
    nir_store_output(&bg_b, clear_color, nir_imm_int(&bg_b, 0),
                     .write_mask = 0xf,
                     .src_type = nir_type_uint32,
                     .io_semantics.location = FRAG_RESULT_DATA0,
                     .io_semantics.num_slots = 1);
    bg_b.shader->info.outputs_written |= BITFIELD64_BIT(FRAG_RESULT_DATA0);
    agx_preprocess_nir(bg_b.shader);
    unsigned bg_bindless = 0;
#if G7_MESA_TIB_X_ALPHA_ONE
    NIR_PASS(_, bg_b.shader, agx_nir_lower_tilebuffer_with_conversions, &rt0_tib,
             NULL, &bg_bindless, NULL, NULL, false, false, false, true, false, false);
#else
    NIR_PASS(_, bg_b.shader, agx_nir_lower_tilebuffer_with_conversions, &rt0_tib,
             NULL, &bg_bindless, NULL, NULL, false, false, false, true, false);
#endif
    NIR_PASS(_, bg_b.shader, agx_nir_lower_g17p_tile_samples, rt0_tib.nr_samples);

    struct agx_shader_key bg_key = {
        .dev = make_g15c_dev_key(),
        .reserved_preamble = AGX3_G17P_RT0_CLEAR_PUSH_HALFS,
        .no_preamble = true,
        .has_scratch = false,
        .fs = { .ignore_tib_dependencies = true, .background = true, .nr_samples = 1 },
    };
    struct agx_shader_part bg_part = {0};
    if (!agx_compile_shader_nir(bg_b.shader, &bg_key, &bg_part)) {
        fprintf(stderr, "g7_sm3_compiler: BG Clear compile failed\n");
        return 12;
    }
    ralloc_free(bg_b.shader);

    nir_builder eot_b = nir_builder_init_simple_shader(
        MESA_SHADER_COMPUTE, &agx_nir_options, "g7_sm3_eot_store");
    nir_def *eot_xy = nir_trim_vector(&eot_b, nir_load_global_invocation_id(&eot_b, 32), 2);
    nir_image_store_block_agx(
        &eot_b, nir_imm_intN_t(&eot_b, 0, 16), nir_imm_int(&eot_b, 0), eot_xy,
        .format = agx_tilebuffer_physical_format(&rt0_tib, 0),
        .image_dim = GLSL_SAMPLER_DIM_2D,
        .image_array = false,
        .explicit_coord = true);
    agx_preprocess_nir(eot_b.shader);
    struct agx_shader_key eot_key = {
        .dev = make_g15c_dev_key(),
        .no_preamble = true,
        .has_scratch = false,
    };
    agx_g17p_configure_rt0_eot_key(rt0_fmt, &eot_key);
    struct agx_shader_part eot_part = {0};
    if (!agx_compile_shader_nir(eot_b.shader, &eot_key, &eot_part)) {
        fprintf(stderr, "g7_sm3_compiler: EOT Store compile failed\n");
        return 14;
    }
    ralloc_free(eot_b.shader);

    /* 5. Pack USC helper + 64 KiB USC code/Ioto image. */
    uint8_t usc_helper[G7R_USC_HELPER_SIZE];
    agx3_build_usc_base_page(usc_helper, sizeof(usc_helper),
                             AGX_CHIP_G15C, G15C_CORES_PER_CLUSTER, G15C_NUM_CLUSTERS);
    uint8_t *usc_code = (uint8_t *)calloc(1u, G7R_USC_CODE_SIZE);
    if (!usc_code)
        return 16;

    size_t vs_cbytes = 0, vs_entry = 0;
    size_t fs_cbytes = 0, fs_entry = 0;
    size_t bg_cbytes = 0, bg_entry = 0;
    size_t eot_cbytes = 0, eot_entry = 0;

    if (!pack_g15c_code_container(usc_code + G7R_USC_VS_CODE_OFF, G7R_USC_VS_CODE_CAP,
                                  &vs_part, false, &vs_cbytes, &vs_entry) ||
        !pack_g15c_code_container(usc_code + G7R_USC_FS_CODE_OFF, G7R_USC_FS_CODE_CAP,
                                  &fs_part, true, &fs_cbytes, &fs_entry) ||
        !pack_g15c_code_container(usc_code + G7R_USC_BG_CODE_OFF, G7R_USC_BG_CODE_CAP,
                                  &bg_part, true, &bg_cbytes, &bg_entry) ||
        !pack_g15c_code_container(usc_code + G7R_USC_EOT_CODE_OFF, G7R_USC_EOT_CODE_CAP,
                                  &eot_part, true, &eot_cbytes, &eot_entry))
        return 17;

    /* Build VS and FS Ioto uniform ranges (vb ptr + UBO base ptrs + rodata). */
    struct agx3_ioto_uniform_range vs_ranges[4];
    size_t vs_range_count = 0u;
    vs_ranges[vs_range_count++] = (struct agx3_ioto_uniform_range){
        .start_halfs = 0u,
        .size_halfs = 4u,
        .address = G7R_DATA_VA + G7R_VS_UNIFORM_OFF,
    };
    if (vs_in.uses_ubo) {
        vs_ranges[vs_range_count++] = (struct agx3_ioto_uniform_range){
            .start_halfs = 4u,
            .size_halfs = 4u,
            .address = G7R_DATA_VA + G7S_SM3_VS_UBO_PTR_OFF,
        };
    }

    uint8_t rodata[G7R_RODATA_MAX_BYTES] = {0};
    uint32_t rodata_bytes = (uint32_t)vs_part.info.rodata.size_16 * 2u;
    if (rodata_bytes > 0) {
        memcpy(rodata, (const uint8_t *)vs_part.binary + vs_part.info.rodata.offset,
               rodata_bytes);
        vs_ranges[vs_range_count++] = (struct agx3_ioto_uniform_range){
            .start_halfs = vs_part.info.rodata.base_uniform,
            .size_halfs = vs_part.info.rodata.size_16,
            .address = G7R_DATA_VA + G7R_RODATA_OFF,
        };
    }

    struct agx3_ioto_uniform_range fs_ranges[4];
    size_t fs_range_count = 0u;
    if (fs_in.uses_ubo) {
        fs_ranges[fs_range_count++] = (struct agx3_ioto_uniform_range){
            .start_halfs = 0u,
            .size_halfs = 4u,
            .address = G7R_DATA_VA + G7S_SM3_PS_UBO_PTR_OFF,
        };
    }
    if (fs_part.info.rodata.size_16 > 0) {
        fs_ranges[fs_range_count++] = (struct agx3_ioto_uniform_range){
            .start_halfs = fs_part.info.rodata.base_uniform,
            .size_halfs = fs_part.info.rodata.size_16,
            .address = G7R_DATA_VA + G7S_SM3_FS_RODATA_OFF,
        };
    }

    /* 6. Generate all 4 G15C Ioto stage programs. */
    const struct agx3_g17p_graphics_program_desc vs_prog_desc = {
        .program_va = G7R_USC_CODE_VA + G7R_USC_VS_IOTO_OFF,
        .shader_va = G7R_USC_CODE_VA + G7R_USC_VS_CODE_OFF + vs_entry,
        .uniform_ranges = vs_ranges,
        .uniform_range_count = vs_range_count,
        .shader_binary_size = vs_part.info.main_size,
        .scratch_size = 0,
        .nr_gprs = vs_part.info.nr_gprs,
        .compiler_d_valid = true,
        .compiler_d = (uint32_t)vs_part.info.agx3_staging_halfs * 2u,
        .fragment = false,
    };
    struct agx3_g17p_graphics_program vs_ioto = {0};
    if (!agx3_g17p_graphics_program_generate(AGX_CHIP_G15C, &vs_prog_desc, &vs_ioto) ||
        vs_ioto.length > G7R_USC_IOTO_SLOT_CAP) {
        fprintf(stderr, "g7_sm3_compiler: VS Ioto program generation failed\n");
        return 18;
    }
    memcpy(usc_code + G7R_USC_VS_IOTO_OFF, vs_ioto.bytes, vs_ioto.length);

    const uint8_t fs_colour_classes =
        fs_part.info.agx3_colour_link.colour_classes
            ? fs_part.info.agx3_colour_link.colour_classes
            : 1u;
    const struct agx3_g17p_graphics_program_desc fs_prog_desc = {
        .program_va = G7R_USC_CODE_VA + G7R_USC_FS_IOTO_OFF,
        .shader_va = G7R_USC_CODE_VA + G7R_USC_FS_CODE_OFF + fs_entry,
        .uniform_ranges = fs_range_count ? fs_ranges : NULL,
        .uniform_range_count = fs_range_count,
        .shader_binary_size = fs_part.info.main_size,
        .scratch_size = 0,
        .nr_gprs = fs_part.info.nr_gprs,
        .compiler_d_valid = true,
        .compiler_d = (uint32_t)fs_part.info.agx3_staging_halfs * 2u,
        .fragment = true,
        .writes_sample_mask = fs_part.info.writes_sample_mask,
        .colour_classes = fs_colour_classes,
        .imageblock = imageblock,
    };
    struct agx3_g17p_graphics_program fs_ioto = {0};
    if (!agx3_g17p_graphics_program_generate(AGX_CHIP_G15C, &fs_prog_desc, &fs_ioto) ||
        fs_ioto.length > G7R_USC_IOTO_SLOT_CAP) {
        fprintf(stderr, "g7_sm3_compiler: FS Ioto program generation failed\n");
        return 19;
    }
    memcpy(usc_code + G7R_USC_FS_IOTO_OFF, fs_ioto.bytes, fs_ioto.length);

    const struct agx3_g17p_rt0_bg_program_desc bg_prog_desc = {
        .program_va = G7R_USC_CODE_VA + G7R_USC_BG_IOTO_OFF,
        .shader_va = G7R_USC_CODE_VA + G7R_USC_BG_CODE_OFF + bg_entry,
        .clear_value_va = G7R_DATA_VA + G7R_CLEAR_COLOR_OFF,
        .shader_binary_size = bg_part.info.main_size,
        .scratch_size = 0,
        .nr_gprs = bg_part.info.nr_gprs,
        .staging_halfs = bg_part.info.agx3_staging_halfs,
        .clear_push_halfs = bg_part.info.push_count,
        .staging_known = bg_part.info.agx3_staging_known,
        .op = AGX3_G17P_RT0_BG_CLEAR,
        .imageblock = rt0_ib,
    };
    struct agx3_g17p_rt0_bg_program bg_ioto = {0};
    uint64_t bg_rsrc_spec = 0;
    if (!agx3_g17p_rt0_bg_program_generate(AGX_CHIP_G15C, &bg_prog_desc, &bg_ioto) ||
        !agx3_g17p_rt0_bg_resource_spec(AGX_CHIP_G15C, AGX3_G17P_RT0_BG_CLEAR, &bg_rsrc_spec) ||
        bg_ioto.length > G7R_USC_IOTO_SLOT_CAP) {
        fprintf(stderr, "g7_sm3_compiler: BG Clear Ioto failed\n");
        return 20;
    }
    memcpy(usc_code + G7R_USC_BG_IOTO_OFF, bg_ioto.bytes, bg_ioto.length);

    const struct agx3_g17p_rt0_eot_program_desc eot_prog_desc = {
        .program_va = G7R_USC_CODE_VA + G7R_USC_EOT_IOTO_OFF,
        .shader_va = G7R_USC_CODE_VA + G7R_USC_EOT_CODE_OFF + eot_entry,
        .pbe_argument_va = G7R_DATA_VA + G7R_PBE_OFF,
        .imageblock_offset_B = 0,
        .attachment_count = 1,
        .shader_binary_size = eot_part.info.binary_size,
        .scratch_size = 0,
        .nr_gprs = eot_part.info.nr_gprs,
        .staging_halfs = eot_part.info.agx3_staging_halfs,
        .imageblock = rt0_ib,
    };
    struct agx3_g17p_rt0_eot_program eot_ioto = {0};
    if (!agx3_g17p_rt0_eot_program_generate(AGX_CHIP_G15C, &eot_prog_desc, &eot_ioto) ||
        eot_ioto.length > G7R_USC_IOTO_SLOT_CAP) {
        fprintf(stderr, "g7_sm3_compiler: EOT Store Ioto failed\n");
        return 21;
    }
    memcpy(usc_code + G7R_USC_EOT_IOTO_OFF, eot_ioto.bytes, eot_ioto.length);

    struct agx_vdm_state_update_draw_info vdm_draw_info = {
        .source_layout = vdm_prog.source_layout,
        .draw_path = AGX_VDM_STATE_UPDATE_DRAW_DIRECT_NONINDEXED,
        .rasterization_enabled = true,
        .raw_provoking_selector = 0,
        .template_info = vdm_prog.template_info,
    };
    vdm_draw_info.template_info.pipeline = G7R_USC_CODE_VA + G7R_USC_VS_IOTO_OFF;
    struct agx_vdm_state_update vdm_state = {0};
    if (!agx_vdm_state_update_draw_pack(AGX_CHIP_G15C, &vdm_draw_info, &vdm_state) ||
        vdm_state.length != 28u) {
        fprintf(stderr, "g7_sm3_compiler: agx_vdm_state_update_draw_pack failed\n");
        return 22;
    }

    struct agx_fragment_control_packed fc_packed = {0};
    agx_pack(&fc_packed, FRAGMENT_CONTROL, cfg) {
        cfg.tag_write_disable = fs_part.info.tag_write_disable;
        cfg.disable_tri_merging = fs_part.info.disable_tri_merging;
        cfg.pass_type = fs_part.info.writes_sample_mask
                            ? AGX_PASS_TYPE_PUNCH_THROUGH
                            : AGX_PASS_TYPE_OPAQUE;
    }

    /* 7. Disassemble & zero-page-audit all 4 AGX3B executables. */
    unsigned vs_instrs = 0, fs_instrs = 0, bg_instrs = 0, eot_instrs = 0;
    unsigned vs_zp = 0, fs_zp = 0, bg_zp = 0, eot_zp = 0;
    if (!disassemble_and_audit_agx3b(out_dir, "vs.agx3b.asm",
                                     usc_code + G7R_USC_VS_CODE_OFF + vs_entry,
                                     vs_cbytes - vs_entry, &vs_instrs, &vs_zp) ||
        !disassemble_and_audit_agx3b(out_dir, "fs.agx3b.asm",
                                     usc_code + G7R_USC_FS_CODE_OFF + fs_entry,
                                     fs_cbytes - fs_entry, &fs_instrs, &fs_zp) ||
        !disassemble_and_audit_agx3b(out_dir, "bg_clear.agx3b.asm",
                                     usc_code + G7R_USC_BG_CODE_OFF + bg_entry,
                                     bg_cbytes - bg_entry, &bg_instrs, &bg_zp) ||
        !disassemble_and_audit_agx3b(out_dir, "eot_store.agx3b.asm",
                                     usc_code + G7R_USC_EOT_CODE_OFF + eot_entry,
                                     eot_cbytes - eot_entry, &eot_instrs, &eot_zp))
        return 23;

    /* 8. Emit attested .g7sb v2 bundle + raw artifacts. */
    struct g7_render_program_meta meta = {
        .magic = G7R_BUNDLE_MAGIC,
        .version = G7R_BUNDLE_VERSION,
        .uvs_size = uvs.size,
        .uvs_user_size = uvs.user_size,
        .vs_osel = uvs.osel.opaque[0],
        .counts_32 = linked_vs.counts_32.opaque[0],
        .counts_16 = linked_vs.counts_16.opaque[0],
        .fs_cf_bindings = fs_part.info.varyings.fs.nr_bindings,
        .fs_reads_z = fs_part.info.varyings.fs.reads_z ? 1u : 0u,
        .fs_fragment_control = fc_packed.opaque[0],
        .fs_early_tests = fs_part.info.early_fragment_tests ? 1u : 0u,
        .fs_depth_layout = fs_writes_depth ? 0u : 3u,
        .fs_disable_tri_merging = fs_part.info.disable_tri_merging ? 1u : 0u,
        .vit_bytes = vit_bytes,
        .rodata_bytes = rodata_bytes,
        .vs_ioto_bytes = vs_ioto.length,
        .fs_ioto_bytes = fs_ioto.length,
        .bg_ioto_bytes = bg_ioto.length,
        .eot_ioto_bytes = eot_ioto.length,
        .tile_sample_size_B = tib.sample_size_B,
        .tile_width_px = 32u,
        .tile_height_px = 32u,
        .samples = tib.nr_samples,
        .bg_rsrc_spec = bg_rsrc_spec,
        .eot_rsrc_spec = AGX_IOTO_G17P_EOT_RESOURCE_SPEC,
    };
    for (unsigned i = 0; i < 7u; ++i)
        meta.vdm_state_words[i] = agx_load_le32(&vdm_state.bytes[4u * i]);

    uint32_t v2_flags = 0u;
    if (y_flip_u32) v2_flags |= G7S_V2_FLAG_Y_FLIP;
    if (fs_uses_discard) v2_flags |= G7S_V2_FLAG_DISCARD;
    if (fs_writes_depth) v2_flags |= G7S_V2_FLAG_DEPTH;
    if (fs_part.info.needs_quad_derivatives) v2_flags |= G7S_V2_FLAG_DERIVATIVES;
    if (vs_in.uses_ubo) v2_flags |= G7S_V2_FLAG_VS_UBO;
    if (fs_in.uses_ubo) v2_flags |= G7S_V2_FLAG_PS_UBO;
    if (vs_part.info.has_loops) v2_flags |= G7S_V2_FLAG_VS_LOOPS;
    if (fs_part.info.has_loops) v2_flags |= G7S_V2_FLAG_PS_LOOPS;

    struct sm3_abi_wire_info abi_info = {
        .vs_d3d9_ver = vs_d3d9_ver,
        .ps_d3d9_ver = ps_d3d9_ver,
        .flags = v2_flags,
        .vs_sampler_mask = vs_in.sampler_mask,
        .ps_sampler_mask = fs_in.sampler_mask,
        .mrt_mask = mrt_mask,
        .vs_main_bytes = vs_part.info.main_size,
        .fs_main_bytes = fs_part.info.main_size,
        .vs_agx3b_instrs = vs_instrs,
        .fs_agx3b_instrs = fs_instrs,
        .vs_gprs = vs_part.info.nr_gprs,
        .fs_gprs = fs_part.info.nr_gprs,
        .vs_reserved_halfs = vs_in.reserved_halfs,
        .fs_reserved_halfs = fs_in.reserved_halfs,
        .vs_ubo_ptr_va = G7R_DATA_VA + G7S_SM3_VS_UBO_PTR_OFF,
        .ps_ubo_ptr_va = G7R_DATA_VA + G7S_SM3_PS_UBO_PTR_OFF,
    };
    memcpy(abi_info.vs_spv_sha256, vs_in.spv_sha256, 32u);
    memcpy(abi_info.ps_spv_sha256, fs_in.spv_sha256, 32u);

    uint8_t g7sb_sha[32];
    size_t g7sb_bytes = 0;
    if (!write_binary_file(out_dir, "usc_helper.page", usc_helper, sizeof(usc_helper)) ||
        !write_binary_file(out_dir, "usc_code.bin", usc_code, G7R_USC_CODE_SIZE) ||
        !write_binary_file(out_dir, "vit.bin", vit, vit_bytes) ||
        !write_binary_file(out_dir, "rodata.bin", rodata, rodata_bytes) ||
        !write_g7sb_v2(out_dir, &meta, &abi_info, usc_helper, usc_code,
                       vit, vit_bytes, rodata, rodata_bytes,
                       g7sb_sha, &g7sb_bytes))
        return 24;

    char g7sb_hex[65];
    sha256_to_hex(g7sb_sha, g7sb_hex);

    printf("{\n"
           "  \"chip\": \"G15C\",\n"
           "  \"isa_encoding\": \"AGX3B\",\n"
           "  \"g7sb_version\": 2,\n"
           "  \"g7sb_bytes\": %zu,\n"
           "  \"g7sb_sha256\": \"%s\",\n"
           "  \"zero_page_hits\": %u,\n"
           "  \"vs\": {\"nir_instrs\": %u, \"agx_nir_instrs\": %u, \"main_bytes\": %u, "
           "\"container_bytes\": %zu, \"ioto_bytes\": %u, \"gprs\": %u, "
           "\"agx3b_instrs\": %u, \"uses_ubo\": %s, \"sampler_mask\": %u, "
           "\"has_loops\": %s, \"uvs_size\": %u, \"uvs_user_size\": %u},\n"
           "  \"fs\": {\"nir_instrs\": %u, \"agx_nir_instrs\": %u, \"main_bytes\": %u, "
           "\"container_bytes\": %zu, \"ioto_bytes\": %u, \"gprs\": %u, "
           "\"agx3b_instrs\": %u, \"uses_ubo\": %s, \"sampler_mask\": %u, "
           "\"mrt_mask\": %u, \"writes_depth\": %s, \"uses_discard\": %s, "
           "\"writes_sample_mask\": %s, \"needs_quad_derivatives\": %s, "
           "\"has_loops\": %s, \"cf_bindings\": %u, \"vit_bytes\": %u}\n"
           "}\n",
           g7sb_bytes, g7sb_hex,
           vs_zp + fs_zp + bg_zp + eot_zp,
           vs_nir_instrs, vs_agx_nir_instrs, vs_part.info.main_size, vs_cbytes,
           vs_ioto.length, vs_part.info.nr_gprs, vs_instrs,
           vs_in.uses_ubo ? "true" : "false", vs_in.sampler_mask,
           vs_part.info.has_loops ? "true" : "false", uvs.size, uvs.user_size,
           fs_nir_instrs, fs_agx_nir_instrs, fs_part.info.main_size, fs_cbytes,
           fs_ioto.length, fs_part.info.nr_gprs, fs_instrs,
           fs_in.uses_ubo ? "true" : "false", fs_in.sampler_mask,
           mrt_mask, fs_writes_depth ? "true" : "false",
           fs_uses_discard ? "true" : "false",
           fs_part.info.writes_sample_mask ? "true" : "false",
           fs_part.info.needs_quad_derivatives ? "true" : "false",
           fs_part.info.has_loops ? "true" : "false",
           fs_part.info.varyings.fs.nr_bindings, vit_bytes);

    free(vs_part.binary);
    free(fs_part.binary);
    free(bg_part.binary);
    free(eot_part.binary);
    free(usc_code);
    glsl_type_singleton_decref();
    return 0;
}
