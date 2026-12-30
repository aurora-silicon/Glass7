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
        g7_agx_stop();
        return (uintptr_t)(rc != 0 || boot_sz == 0u || job_sz == 0u || g15_sz == 0u);
    }

    return (uintptr_t)EFI_UNSUPPORTED;
}
