/* SPDX-License-Identifier: MIT */
#ifndef G7_AGX_SOCS_H
#define G7_AGX_SOCS_H

/*
 * Multi-SoC Apple Silicon AGX hardware descriptor table and generic resource
 * validation contract covering 15 representative M1-M6 boards.
 *
 * All physical bases, sizes, ASCWrap versions, nub paths, and qualification
 * states mirror the ADT-derived glass7.target.v2 profiles under targets/boards/.
 * Only live-qualified boards (currently J516c / T6031 / board 0x46) carry
 * G7_AGX_QUAL_QUALIFIED; all other entries fail closed as UNVERIFIED.
 */

#include <stddef.h>
#include <stdint.h>

#include "g7_agx_platform.h"

#ifdef __cplusplus
extern "C" {
#endif

enum g7_agx_backend_kind {
    G7_AGX_BACKEND_G14 = 0,       /* G13/G14 single-ASC v27.2 (M1/M2 family) */
    G7_AGX_BACKEND_G15 = 1,       /* G15/G16G single-ASC (M3 family, M4 base) */
    G7_AGX_BACKEND_G16X = 2,      /* G16S/C single-ASC (M4 Pro/Max) */
    G7_AGX_BACKEND_AGX3_DUAL = 3, /* G17 dual-ASC (M5 family) */
    G7_AGX_BACKEND_G18 = 4        /* G18 dual-ASC ASCWrap-v8 post-office (M6) */
};

enum g7_agx_qualification {
    G7_AGX_QUAL_UNVERIFIED = 0,
    G7_AGX_QUAL_QUALIFIED = 1
};

struct g7_agx_soc_desc {
    const char *slug;
    const char *soc_name;
    uint32_t chip_id;
    uint32_t board_id;            /* 0 = wildcard (extracted-only / unpinned board) */
    uint32_t agxw_profile_id;     /* enum agxw_profile_id from agxw_profile.h */
    uint32_t backend_kind;        /* enum g7_agx_backend_kind */
    uint64_t dram_base;           /* 0x800000000 (36-bit) or 0x10000000000 (42-bit) */
    uint64_t phys_limit;          /* 1<<36 (M1/M2 base) or 1<<42 (Pro/Max & M3-M6) */
    uint64_t sgx_base;
    uint64_t sgx_size;            /* mapped SGX MMIO aperture cap */
    uint64_t asc_base;
    uint64_t asc_size;            /* 0x6c000 (M1-M3), 0x88000 (M4-M5), 0x74000 (M6) */
    uint64_t asc1_base;           /* 0 when single-ASC */
    uint64_t asc1_size;           /* 0 when single-ASC */
    const char *gfx_nub_path;     /* /arm-io/gfx-asc/iop-gfx-nub or iop-gfx-nub0 */
    uint32_t ascwrap_version;     /* 4, 6, or 8 */
    uint8_t needs_uat_clean;      /* 1 when GPU UAT walker does not snoop CPU caches */
    uint8_t uat_ias_bits;         /* 39 or 42 */
    uint8_t uat_oas_bits;         /* 40 or 42 */
    uint8_t qualification;        /* enum g7_agx_qualification */
    uint32_t max_fb_w;            /* <= 8192 */
    uint32_t max_fb_h;            /* <= 4608 */
    uint32_t expected_vcpus;
    uint32_t pad0;
    uint64_t min_text_size;
    uint64_t min_data_size;
    uint64_t min_shared_ro_size;
};

/* Look up a representative M1-M6 SoC descriptor by (chip_id, board_id).
 * Prefers an exact (chip_id, board_id) match; falls back to an entry with
 * matching chip_id and board_id == 0 (or first chip_id match when board_id == 0).
 * Returns NULL on unknown chip or mismatched pinned board_id. */
const struct g7_agx_soc_desc *g7_agx_soc_lookup(uint32_t chip_id, uint32_t board_id);

/* Introspection helpers for host verification and diagnostics. */
size_t g7_agx_soc_count(void);
const struct g7_agx_soc_desc *g7_agx_soc_at(size_t index);

/* Generic multi-SoC resource admission check.
 * Dynamically validates identity, SGX/ASC/ASC1 MMIO bounds, 16-KiB alignment,
 * SoC-specific DRAM bounds ([dram_base, phys_limit)), firmware segment sizes,
 * __DATA/__SHARED_RO non-mapping invariant, pairwise disjointness, optional
 * OS/UEFI RAM disjointness, and agxw_profile_lookup(soc->agxw_profile_id).
 * Pure check: zero hardware access. */
int g7_agx_soc_validate_resources(const struct g7_agx_soc_desc *soc,
                                  const struct g7_agx_j516c_resources *res,
                                  g7_agx_ram_overlap_fn ram_overlap,
                                  void *ram_ctx);

#ifdef __cplusplus
}
#endif

#endif /* G7_AGX_SOCS_H */
