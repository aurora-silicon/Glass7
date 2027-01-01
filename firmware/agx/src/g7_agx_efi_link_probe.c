/* SPDX-License-Identifier: MIT */
/*
 * Freestanding ARM64 UEFI EFI_APPLICATION closed-link probe for Glass7 AGX.
 *
 * Linked with:
 *   lld-link /machine:arm64 /subsystem:efi_application /entry:EfiMain
 *            /nodefaultlib /opt:ref /opt:icf
 * against G7Agx.lib (with synthetic host-callback stubs) to prove that the
 * entire J516c G15C engine + self-test archive closed-links with zero WDK,
 * CRT, __chkstk, _fltused, or unresolved symbols.
 *
 * Not intended for live hardware execution: returns EFI_UNSUPPORTED unless
 * invoked with an impossible synthetic handle sentinel, keeping all symbols
 * live across /opt:ref dead-stripping without touching any hardware.
 */

#include <stddef.h>
#include <stdint.h>

#include "g7_agx_platform.h"

#define EFI_UNSUPPORTED (UINT64_C(0x8000000000000003))

extern int g7_agx_start(const uint64_t *ranges);
extern void g7_agx_stop(void);
extern int g7_agx_run_selftest(void);
#if defined(G7_AGX_MODE) && (G7_AGX_MODE == 4 || G7_AGX_MODE == 5 || G7_AGX_MODE == 6)
extern int g7_agx_idle(void);
#endif
#if defined(G7_AGX_MODE) && (G7_AGX_MODE == 4 || G7_AGX_MODE == 6)
struct g7_present;
extern int g7_present_submit(const struct g7_present *params,
                             const uint32_t *source,
                             uint32_t **result);
#endif
#if defined(G7_AGX_MODE) && (G7_AGX_MODE == 5 || G7_AGX_MODE == 6)
extern int g7_agx_triangle(void *tri);
#endif
#if defined(G7_ACCEL2D) && defined(G7_AGX_MODE) && (G7_AGX_MODE == 4 || G7_AGX_MODE == 6)
struct agxw_g17_job_memory;
extern int g7_agx_alloc_accel2d_pool(uint32_t purpose, uint64_t n, struct agxw_g17_job_memory *mem);
extern uint32_t g7_agx_2d_open(void *guest_ctx, void *copy_fn);
extern uint32_t g7_agx_2d_submit_batch(const void *desc_page, uint32_t desc_bytes);
extern uint32_t g7_agx_2d_sync(uint32_t sync_op, uint32_t sync_arg,
                               const void *desc_page, uint32_t desc_bytes);
extern uint32_t g7_agx_2d_is_faulted(void);
extern void g7_agx_2d_get_telemetry(uint32_t *batches, uint32_t *ops,
                                    uint32_t *blt, uint32_t *quad, uint32_t *blur,
                                    uint32_t *sync_ops, uint32_t *faults,
                                    uint64_t *gpu_us, uint32_t *verified_pages);
#endif

/* Synthetic BSP host stubs for standalone EFI closed-link verification only. */
void g7_agx_log(const char *phase, uint64_t a, uint64_t b, uint64_t c)
{
    (void)phase; (void)a; (void)b; (void)c;
}

void g7_agx_delay(unsigned us)
{
    (void)us;
}

int g7_agx_map(uint64_t base, uint64_t bytes, unsigned access)
{
    (void)base; (void)bytes; (void)access;
    return -1;
}

int g7_agx_overlap(void *ctx, uint64_t base, uint64_t size)
{
    (void)ctx; (void)base; (void)size;
    return 1;
}

uint64_t g7_agx_reserve(uint64_t bytes, uint64_t cached)
{
    (void)bytes; (void)cached;
    return 0u;
}

static uint64_t g_probe_ranges[21];

uintptr_t EfiMain(void *ImageHandle, void *SystemTable)
{
    size_t boot_sz = 0u, job_sz = 0u, g15_sz = 0u;
    int rc = 0;

    g7_agx_j516c_struct_sizes(&boot_sz, &job_sz, &g15_sz);

    if ((uintptr_t)ImageHandle == (uintptr_t)0x1u && SystemTable == NULL) {
        rc |= g7_agx_j516c_user_va_valid(UINT64_C(0x1000800000), UINT64_C(0x4000));
        rc |= g7_agx_j516c_vdm_va_valid(UINT64_C(0x1000800000), UINT64_C(0x4000));
        rc |= g7_agx_start(g_probe_ranges);
        rc |= g7_agx_run_selftest();
#if defined(G7_AGX_MODE) && (G7_AGX_MODE == 4 || G7_AGX_MODE == 5 || G7_AGX_MODE == 6)
        rc |= g7_agx_idle();
#endif
#if defined(G7_AGX_MODE) && (G7_AGX_MODE == 4 || G7_AGX_MODE == 6)
        rc |= g7_present_submit(NULL, NULL, NULL);
#endif
#if defined(G7_AGX_MODE) && (G7_AGX_MODE == 5 || G7_AGX_MODE == 6)
        rc |= g7_agx_triangle(NULL);
#endif
#if defined(G7_ACCEL2D) && defined(G7_AGX_MODE) && (G7_AGX_MODE == 4 || G7_AGX_MODE == 6)
        rc |= g7_agx_alloc_accel2d_pool(0u, 0u, NULL);
        rc |= (int)g7_agx_2d_open(NULL, NULL);
        rc |= (int)g7_agx_2d_submit_batch(NULL, 0u);
        rc |= (int)g7_agx_2d_sync(0u, 0u, NULL, 0u);
        rc |= (int)g7_agx_2d_is_faulted();
        g7_agx_2d_get_telemetry(NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
#endif
        g7_agx_stop();
        return (uintptr_t)(rc != 0 || boot_sz == 0u || job_sz == 0u || g15_sz == 0u);
    }

    return (uintptr_t)EFI_UNSUPPORTED;
}
