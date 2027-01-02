/* SPDX-License-Identifier: MIT */
/*
 * Glass7 Render3D v2 — Freestanding Pure-Integer ARM64 Runtime D3D9 SM 2.0 -> AGX3B
 * Bytecode Compiler & 64-Entry SHA-256 LRU Cache.
 *
 * Target: Apple Silicon G15C (T6031 / AGX3B / HAL200).
 *
 * STRICT FREESTANDING C11:
 *   - ZERO float/double types or FP/NEON instructions.
 *   - ZERO libc headers (<stdint.h>, <stddef.h>, <stdbool.h> only).
 *   - Stack frames strictly < 2 KiB, zero _fltused, zero __chkstk.
 */
#ifndef G7_3D_AGX_SHADER_H
#define G7_3D_AGX_SHADER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* g7_3d_compiled_shader_t::flags bits */
#define G7_3D_CSH_FLAG_KILLS       (UINT32_C(1) << 0)
#define G7_3D_CSH_FLAG_USES_BLEND  (UINT32_C(1) << 1)
#define G7_3D_CSH_FLAG_USES_CUBE   (UINT32_C(1) << 2)

/* 64-entry SHA-256 LRU compiled shader cache geometry */
#define G7_3D_SHADER_CACHE_ENTRIES     64u
#define G7_3D_SHADER_CACHE_SLOT_BYTES  8192u /* 8 KiB per cached AGX3B container */

typedef struct {
    uint32_t code_bytes;
    uint32_t entry_offset;
    uint32_t reg_count;
    uint32_t output_count;
    uint32_t sampled_mask;
    uint32_t flags;         /* bit0: kills, bit1: uses_blend, bit2: uses_cube */
    uint8_t  ps_v_mask;     /* PS declared/used v0..v1 bitmask */
    uint8_t  ps_t_mask;     /* PS declared/used t0..t7 bitmask */
    uint8_t  staging_halfs; /* Staging halfs required by IOTO spectpr (4 or 12) */
    uint8_t  pad0;
} g7_3d_compiled_shader_t;

/* Compile D3D9 SM 2.0 VS or PS bytecode into an AGX3B container in out_buf.
 * Returns 0 on success, negative error code on unsupported/malformed bytecode
 * (clean soft-reject for G7_3D_ERR_ENCODE). */
int g7_3d_agx_compile_sm2(const uint32_t *bc_words, uint32_t word_count,
                          int is_ps, uint32_t vdecl_mask, uint32_t vertex_stride,
                          uint32_t tex_mask,
                          uint8_t *out_buf, uint32_t out_cap,
                          g7_3d_compiled_shader_t *out_meta);

/* Synthesize a branchless specialized G15C AGX3B FFP vertex shader for the
 * exact (vdecl_mask, vertex_stride, out_v_mask, out_t_mask) varying contract
 * required by a paired runtime SM 2.0 or FFP pixel shader. */
int g7_3d_agx_compile_ffp_vs(uint32_t vdecl_mask, uint32_t vertex_stride,
                             uint8_t out_v_mask, uint8_t out_t_mask,
                             uint8_t *out_buf, uint32_t out_cap,
                             g7_3d_compiled_shader_t *out_meta);

/* Freestanding pure-integer SHA-256 (FIPS 180-4) for shader cache keying. */
void g7_3d_shader_sha256(const uint8_t *data, uint32_t len, uint8_t out[32]);

/* ---- 64-Entry SHA-256 LRU Compiled Shader Cache ---- */

typedef struct g7_3d_shader_cache_entry {
    uint8_t                 in_use;
    uint8_t                 is_ps;
    uint16_t                slot_index;
    uint32_t                lru_tick;
    uint8_t                 key_sha256[32];
    g7_3d_compiled_shader_t meta;
} g7_3d_shader_cache_entry_t;

typedef struct g7_3d_shader_cache {
    uint8_t                   *arena;       /* Caller-owned backing memory */
    uint32_t                   arena_cap;   /* Bytes (>= max_entries * slot_bytes) */
    uint32_t                   slot_bytes;  /* Per-entry container capacity (e.g. 8192) */
    uint32_t                   max_entries; /* <= G7_3D_SHADER_CACHE_ENTRIES (64) */
    uint32_t                   tick;
    uint32_t                   hits;
    uint32_t                   misses;
    uint32_t                   evictions;
    g7_3d_shader_cache_entry_t entries[G7_3D_SHADER_CACHE_ENTRIES];
} g7_3d_shader_cache_t;

/* Initialize 64-entry LRU cache over a caller-provided arena buffer.
 * Returns 0 on success, < 0 on invalid arguments. */
int g7_3d_shader_cache_init(g7_3d_shader_cache_t *cache,
                            uint8_t *arena, uint32_t arena_cap,
                            uint32_t slot_bytes);

/* Look up compiled AGX3B container by (bc_words, is_ps, vdecl_mask, vertex_stride,
 * tex_mask) SHA-256 key; on cache miss, compiles via g7_3d_agx_compile_sm2() and
 * inserts (evicting the least-recently-used slot if full).
 * On success, returns 0 and sets *out_code_ptr, *out_slot_index, *out_meta,
 * and *out_cache_hit (1 on hit, 0 on miss). Returns < 0 on soft-reject. */
int g7_3d_shader_cache_get_or_compile(g7_3d_shader_cache_t *cache,
                                      const uint32_t *bc_words,
                                      uint32_t word_count,
                                      int is_ps,
                                      uint32_t vdecl_mask,
                                      uint32_t vertex_stride,
                                      uint32_t tex_mask,
                                      const uint8_t **out_code_ptr,
                                      uint32_t *out_slot_index,
                                      g7_3d_compiled_shader_t *out_meta,
                                      int *out_cache_hit);

/* Look up or synthesize a branchless FFP VS container keyed by
 * (vdecl_mask, vertex_stride, out_v_mask, out_t_mask) in the shared LRU cache. */
int g7_3d_shader_cache_get_or_compile_ffp_vs(g7_3d_shader_cache_t *cache,
                                             uint32_t vdecl_mask,
                                             uint32_t vertex_stride,
                                             uint8_t out_v_mask,
                                             uint8_t out_t_mask,
                                             const uint8_t **out_code_ptr,
                                             uint32_t *out_slot_index,
                                             g7_3d_compiled_shader_t *out_meta,
                                             int *out_cache_hit);

#if defined(__cplusplus)
}
#endif

#endif /* G7_3D_AGX_SHADER_H */
