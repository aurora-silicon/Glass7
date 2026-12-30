/* SPDX-License-Identifier: MIT */
#ifndef G7_AGX_PLATFORM_H
#define G7_AGX_PLATFORM_H

/*
 * Freestanding ARM64 EDK II-compatible contract for the Glass7 opt-in offline
 * J516c (T6031, M3 Max, G15C, 26B123 / 26C60) AGX firmware self-test overlay.
 *
 * Wraps public upstream WDK-free AuroraSilicon/drivers/AppleAgxWddm/core
 * headers strictly by reference at build time (zero vendoring) and states the
 * fail-closed J516c admission and platform callback contracts.
 *
 * STACK WARNING:
 *   struct agxw_g17_boot and struct agxw_g17_job are tens of KiB each.
 *   Never place them on a UEFI stack; allocate them in static .bss or UEFI
 *   pool using g7_agx_j516c_struct_sizes().
 */

#include <stddef.h>
#include <stdint.h>

#include "agx_uat.h"
#include "agxw_agx3_boot.h"
#include "agxw_agx3_job.h"
#include "agxw_g15_boot.h"
#include "agxw_g15_job.h"
#include "agxw_kernel_uat.h"
#include "agxw_profile.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Exact J516c (T6031 / Mac15,9 / G15C) hardware and VA constants. */
#define G7_AGX_J516C_CHIP_ID           UINT32_C(0x6031)
#define G7_AGX_J516C_BOARD_ID          UINT32_C(0x46)
#define G7_AGX_J516C_PAGE_SIZE         UINT64_C(0x4000)
#define G7_AGX_J516C_DRAM_BASE         UINT64_C(0x10000000000)
#define G7_AGX_J516C_PHYS_LIMIT        (UINT64_C(1) << 42)
#define G7_AGX_J516C_CARVEOUT_MAX      (UINT64_C(16) << 20)
#define G7_AGX_J516C_COUNTER_HZ_NATIVE UINT64_C(24000000)

/* G15C user-VM apertures matching agxw_profile.c (AGXW_PROFILE_J516C),
 * agxw_g15_job.c, and Mesa AGX runtime holes. */
#define G7_AGX_J516C_USC_WINDOW_BASE   UINT64_C(0x10000000000)
#define G7_AGX_J516C_VDM_COMPACT_BASE  UINT64_C(0x1000000000)
#define G7_AGX_J516C_VDM_COMPACT_END   UINT64_C(0x9000000000)
#define G7_AGX_J516C_KMD_HOLE1_START   UINT64_C(0x1002000000)
#define G7_AGX_J516C_KMD_HOLE1_END     UINT64_C(0x1080000000)
#define G7_AGX_J516C_KMD_HOLE2_START   UINT64_C(0x7000000000)
#define G7_AGX_J516C_KMD_HOLE2_END     UINT64_C(0x7100000000)

/* Recommended retained DMA headroom before agxw_g15_job_open() on T6031 G15C. */
#define G7_AGX_J516C_JOB_OPEN_RECOMMENDED_BYTES (UINT64_C(1536) << 20)

enum g7_agx_contract_status {
    G7_AGX_OK = 0,
    G7_AGX_ERR_ARGUMENT = -1,
    G7_AGX_ERR_IDENTITY = -2,
    G7_AGX_ERR_MMIO_WINDOW = -3,
    G7_AGX_ERR_CARVEOUT_BOUNDS = -4,
    G7_AGX_ERR_CARVEOUT_OVERLAP = -5,
    G7_AGX_ERR_RAM_OVERLAP = -6,
    G7_AGX_ERR_HOOK_MISSING = -7,
    G7_AGX_ERR_VA_RANGE = -8
};

struct g7_agx_phys_range {
    uint64_t base;
    uint64_t size;
};

/* J516c hardware inventory supplied by the firmware ADT reader. */
struct g7_agx_j516c_resources {
    uint32_t chip_id;  /* must equal G7_AGX_J516C_CHIP_ID (0x6031) */
    uint32_t board_id; /* 0 = not checked; otherwise must equal 0x46 */
    struct g7_agx_phys_range sgx_mmio;
    struct g7_agx_phys_range asc_mmio;
    /* 7 iBoot carveouts from /arm-io/sgx and /arm-io/gfx-asc/segment-ranges[0].
     * gfx_data.cpu MUST be NULL (host never writes __DATA).
     * gfx_text.cpu is optional read-only view for v27.3 detection. */
    struct agxw_g17_memory_region handoff;
    struct agxw_g17_memory_region ttbs;
    struct agxw_g17_memory_region pagetables;
    struct agxw_g17_memory_region shared_l2;
    struct agxw_g17_memory_region gfx_text;
    struct agxw_g17_memory_region gfx_data;
    struct agxw_g17_memory_region gfx_shared_ro;
};

/* Caller-provided predicate checking whether [base, base + size) overlaps any
 * OS/UEFI conventional memory range. Return 0 when proven disjoint, nonzero on
 * overlap or unknown. */
typedef int (*g7_agx_ram_overlap_fn)(void *ctx, uint64_t base, uint64_t size);

/* Validate exact T6031 MMIO bases/sizes, 16-KiB alignment, exact firmware
 * segment lengths, 42-bit DRAM bounds, pairwise disjointness, and optional
 * OS/UEFI RAM disjointness. Pure check: zero hardware access. */
int g7_agx_j516c_validate_resources(const struct g7_agx_j516c_resources *res,
                                    g7_agx_ram_overlap_fn ram_overlap,
                                    void *ram_ctx);

/* Fail-closed builder for struct agxw_g17_boot_config targeting J516c G15C.
 * Requires valid resources, all mandatory agxw_g17_boot_ops (including
 * clean_poc for non-snooping T6031 UAT), valid lower_root, uat_ops, graph_ops,
 * and a valid whole-MHz counter_hz in [1..1000] MHz. */
int g7_agx_j516c_init_boot_config(const struct g7_agx_j516c_resources *res,
                                  g7_agx_ram_overlap_fn ram_overlap,
                                  void *ram_ctx,
                                  const struct agxw_g17_boot_ops *ops,
                                  const struct agxw_kernel_uat_page *lower_root,
                                  const struct agxw_kernel_uat_ops *uat_ops,
                                  const struct agxw_g17_ops *graph_ops,
                                  uint64_t counter_hz,
                                  struct agxw_g17_boot_config *out_cfg);

/* Returns 1 if [va, va + size) lies wholly inside J516c user VA space
 * (excluding both KMD driver holes), 0 otherwise. */
int g7_agx_j516c_user_va_valid(uint64_t va, uint64_t size);

/* Returns 1 if [va, va + size) is a valid 4-byte-aligned VDM compact-aperture
 * range inside J516c user VA space, 0 otherwise. */
int g7_agx_j516c_vdm_va_valid(uint64_t va, uint64_t size);

/* Report exact byte sizes of the large heap/static G15C state structures. */
void g7_agx_j516c_struct_sizes(size_t *boot_bytes, size_t *job_bytes,
                               size_t *g15_boot_state_bytes);

#ifdef __cplusplus
}
#endif

#endif /* G7_AGX_PLATFORM_H */
