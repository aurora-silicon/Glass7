/* SPDX-License-Identifier: MIT */
#ifndef G7_AGX_SHADER_ABI_H
#define G7_AGX_SHADER_ABI_H

/*
 * Concrete freestanding C11 ABI for Direct3D 9 (SM 2.0) -> Mesa NIR -> G15C
 * AGX3B translated shaders integrated with Glass7's firmware/agx/render contract.
 *
 * Design invariants:
 *   - Strictly ZERO floating-point types or instructions (all float constants
 *     are passed as IEEE-754 binary32 bit patterns in uint32_t), so this header
 *     and g7_agx_shader_abi.c compile cleanly for both host tools and
 *     --target=aarch64-windows-msvc -ffreestanding -mstrict-align with zero
 *     _fltused, zero __chkstk, and zero stur qN instructions.
 *   - Physical-compatible with struct g7_render_program_bundle (g7_render.h):
 *     validated .g7sb bundles produce a direct zero-copy g7_render_program_bundle
 *     view ready for g7_render_validate_bundle() and g7_render_install_program().
 *   - No unsafe firmware loading: g7s_validate_binary_bundle() requires a
 *     caller-pinned 32-byte SHA-256 digest by default and refuses unpinned or
 *     tampered blobs fail-closed.
 */

#include <stddef.h>
#include <stdint.h>

#include "g7_render.h"

#if defined(__cplusplus)
extern "C" {
#endif

/* Fixed G7R_DATA_VA constant windows inside the unused 0x0400..0x0FFF gap
 * between G7R_RODATA_OFF (0x0200..0x03FF) and G7R_VERTEX_BUF_OFF (0x1000). */
#define G7S_VS_CONST_OFF        0x0400u
#define G7S_VS_CONST_SIZE       0x0200u /* 32 x vec4 (512 B) */
#define G7S_PS_CONST_OFF        0x0600u
#define G7S_PS_CONST_SIZE       0x0200u /* 32 x vec4 (512 B) */
#define G7S_MAX_CONSTS          32u
#define G7S_CONST_SLOT_BYTES    16u
#define G7S_MAX_PACKED_CONSTS   24u     /* Fits AGX3B Ioto + FS 252-half ceiling */

#define G7S_VS_CONST_GPU_VA     (G7R_DATA_VA + (uint64_t)G7S_VS_CONST_OFF)
#define G7S_PS_CONST_GPU_VA     (G7R_DATA_VA + (uint64_t)G7S_PS_CONST_OFF)

_Static_assert(G7R_RODATA_OFF + G7R_RODATA_MAX_BYTES <= G7S_VS_CONST_OFF,
               "VS const window must not overlap G7R_RODATA_OFF");
_Static_assert(G7S_VS_CONST_OFF + G7S_VS_CONST_SIZE <= G7S_PS_CONST_OFF,
               "VS and PS const windows must be disjoint");
_Static_assert(G7S_PS_CONST_OFF + G7S_PS_CONST_SIZE <= G7R_VERTEX_BUF_OFF,
               "PS const window must lie strictly before G7R_VERTEX_BUF_OFF");
_Static_assert((G7S_VS_CONST_OFF & 63u) == 0u && (G7S_PS_CONST_OFF & 63u) == 0u,
               "const windows must be 64-byte aligned");

/* D3D9 SM 2.0 bounds and version tokens. */
#define G7S_D3D9_VS_2_0         UINT32_C(0xFFFE0200)
#define G7S_D3D9_PS_2_0         UINT32_C(0xFFFF0200)
#define G7S_D3D9_END_TOKEN      UINT32_C(0x0000FFFF)
#define G7S_D3D9_MAX_WORDS      4096u
#define G7S_D3D9_MAX_INSNS      256u
#define G7S_D3D9_MAX_TEMPS      12u

/* Semantic input/output bitmasks in struct g7s_d3d9_shader_abi. */
#define G7S_VS_IN_POS0          (UINT32_C(1) << 0)
#define G7S_VS_IN_COLOR0        (UINT32_C(1) << 1)
#define G7S_VS_IN_TEX0          (UINT32_C(1) << 2)
#define G7S_VS_IN_TEX1          (UINT32_C(1) << 3)

#define G7S_VS_OUT_POS          (UINT32_C(1) << 0)
#define G7S_VS_OUT_COLOR0       (UINT32_C(1) << 1)
#define G7S_VS_OUT_TEX0         (UINT32_C(1) << 2)
#define G7S_VS_OUT_TEX1         (UINT32_C(1) << 3)

#define G7S_PS_IN_COLOR0        (UINT32_C(1) << 0)
#define G7S_PS_IN_TEX0          (UINT32_C(1) << 1)
#define G7S_PS_IN_TEX1          (UINT32_C(1) << 2)

#define G7S_PS_OUT_COLOR0       (UINT32_C(1) << 0)

/* Translation ABI flags. */
#define G7S_ABI_FLAG_Y_FLIP            (UINT32_C(1) << 0)
#define G7S_ABI_FLAG_HALF_PIXEL_OFFSET (UINT32_C(1) << 1)
#define G7S_POINT_SHIFT                2u
#define G7S_POINT_MASK                 (3u << G7S_POINT_SHIFT)
#define G7S_ABI_FLAGS_MASK             (G7S_ABI_FLAG_Y_FLIP | G7S_ABI_FLAG_HALF_PIXEL_OFFSET | G7S_POINT_MASK)
#define G7S_TILE_OFFSET                0x0800u
#define G7S_TILE_BYTES                 1024u
_Static_assert(G7S_PS_CONST_OFF + G7S_PS_CONST_SIZE <= G7S_TILE_OFFSET &&
               G7S_TILE_OFFSET + 2u * G7S_TILE_BYTES <= G7R_VERTEX_BUF_OFF,
               "resident point images overlap constants or vertices");

/* Physical-compatible binary shader bundle (.g7sb) wire format constants. */
#define G7S_BUNDLE_MAGIC        UINT32_C(0x42533747) /* "G7SB" */
#define G7S_BUNDLE_VERSION      UINT32_C(1)
#define G7S_ABI_VERSION         UINT32_C(1)
#define G7S_CHIP_G15C           UINT32_C(0x6031)
#define G7S_ISA_AGX3B           UINT32_C(0x3342)
#define G7S_BUNDLE_HEADER_BYTES 128u
#define G7S_META_WIRE_BYTES     136u
#define G7S_ABI_WIRE_BYTES      136u

/* Validation policy flags for g7s_validate_binary_bundle().
 * Default (0) strictly requires a non-NULL caller-pinned expected_sha256[32]
 * to prevent unsafe loading of untrusted blobs. Host offline inspection may
 * explicitly pass G7S_VERIFY_ALLOW_SELF_DIGEST when expected_sha256 is NULL. */
#define G7S_VERIFY_REQUIRE_PINNED_SHA256 UINT32_C(0)
#define G7S_VERIFY_ALLOW_SELF_DIGEST     (UINT32_C(1) << 0)

enum g7s_result {
    G7S_OK                 =  0,
    G7S_ERR_ARGUMENT       = -1,
    G7S_ERR_VERSION        = -2,
    G7S_ERR_TRUNCATED      = -3,
    G7S_ERR_SYNTAX         = -4,
    G7S_ERR_UNSUPPORTED_OP = -5,
    G7S_ERR_REGISTER       = -6,
    G7S_ERR_MODIFIER       = -7,
    G7S_ERR_OUTPUT         = -8,
    G7S_ERR_LINKAGE        = -9,
    G7S_ERR_MAGIC          = -10,
    G7S_ERR_TARGET         = -11,
    G7S_ERR_LAYOUT         = -12,
    G7S_ERR_DIGEST         = -13,
    G7S_ERR_UNPINNED       = -14,
    G7S_ERR_BUNDLE_META    = -15,
    G7S_ERR_CONST_RANGE    = -16,
    G7S_ERR_NONFINITE      = -17
};

/* Summary emitted by freestanding g7s_d3d9_validate_tokens(). */
struct g7s_d3d9_token_summary {
    uint32_t version_token;
    uint32_t is_pixel_shader;
    uint32_t word_count;
    uint32_t insn_count;
    uint32_t input_mask;
    uint32_t output_mask;
    uint32_t const_read_mask;
    uint32_t def_const_mask;
    uint32_t runtime_const_mask;
    uint32_t temp_mask;
    uint32_t sampler_mask;
};

/* Concrete D3D9 <-> G15C AGX shader ABI descriptor paired with a bundle. */
struct g7s_d3d9_shader_abi {
    uint32_t abi_version;
    uint32_t vs_d3d9_version;
    uint32_t ps_d3d9_version;
    uint32_t vertex_stride_bytes;
    uint32_t vs_input_mask;
    uint32_t vs_output_mask;
    uint32_t ps_input_mask;
    uint32_t ps_output_mask;
    uint32_t vs_const_mask;
    uint32_t ps_const_mask;
    uint32_t vs_const_data_offset;
    uint32_t ps_const_data_offset;
    uint32_t flags;
    uint32_t reserved;
    uint64_t vs_const_gpu_va;
    uint64_t ps_const_gpu_va;
    uint8_t  vs_bytecode_sha256[32];
    uint8_t  ps_bytecode_sha256[32];
};

/* Validated zero-copy view of a physical-compatible .g7sb binary bundle.
 * Pointers inside `render_bundle` alias the caller-owned `blob` buffer. */
struct g7s_bundle_view {
    struct g7_render_program_bundle render_bundle;
    struct g7s_d3d9_shader_abi abi;
    uint32_t chip_id;
    uint32_t isa_encoding;
    uint32_t flags;
    uint8_t  bundle_sha256[32];
    uint8_t  payload_sha256[32];
};

/* Pure freestanding SHA-256 (zero CRT/libcrypto dependencies). */
void g7s_sha256(const uint8_t *data, size_t len, uint8_t out[32]);

/* Freestanding D3D9 SM 2.0 (vs_2_0 / ps_2_0) token stream validator & inspector.
 * Rejects unsupported versions, opcodes, flags, relative addressing, unsupported sampler types,
 * MRT/oDepth, OOB registers, and incomplete mandatory outputs fail-closed. */
int g7s_d3d9_validate_tokens(const uint32_t *words, size_t word_count,
                             struct g7s_d3d9_token_summary *out);

/* Validate cross-stage VS -> PS varying linkage from two validated summaries. */
int g7s_d3d9_validate_linkage(const struct g7s_d3d9_token_summary *vs,
                              const struct g7s_d3d9_token_summary *ps);

/* Validate a .g7sb binary bundle and populate a zero-copy g7_render_program_bundle
 * view. Unless G7S_VERIFY_ALLOW_SELF_DIGEST is set, expected_sha256 MUST be
 * non-NULL and match the full-file SHA-256. Never modifies output on error. */
int g7s_validate_binary_bundle(const uint8_t *blob, size_t blob_len,
                               const uint8_t expected_sha256[32],
                               uint32_t verify_flags,
                               struct g7s_bundle_view *out);

/* For an idle, installed program only. The source contains exactly w*h
 * native 0xAARRGGBB words and must not alias the GPU data arena. */
int g7s_stage_point_image(const struct g7s_d3d9_shader_abi *abi, void *data_cpu,
                          uint32_t bank, uint32_t w, uint32_t h,
                          const uint32_t *pixels, size_t count);

/* Stage IEEE-754 binary32 constant registers into G7R_DATA_VA CPU backing
 * (data_cpu, 64 KiB). Rejects non-finite bits (NaN/Inf) and OOB indices. */
int g7s_stage_vs_const_bits(void *data_cpu, uint32_t reg_idx,
                            const uint32_t xyzw_bits[4]);
int g7s_stage_ps_const_bits(void *data_cpu, uint32_t reg_idx,
                            const uint32_t xyzw_bits[4]);

/* Stage all active VS/PS constant slots referenced by `abi` into `data_cpu`.
 * Inactive slots are zeroed deterministically. */
int g7s_stage_consts_from_abi(const struct g7s_d3d9_shader_abi *abi,
                              void *data_cpu,
                              const uint32_t vs_consts[G7S_MAX_CONSTS][4],
                              const uint32_t ps_consts[G7S_MAX_CONSTS][4]);

#if defined(__cplusplus)
}
#endif

#endif /* G7_AGX_SHADER_ABI_H */
