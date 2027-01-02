/* SPDX-License-Identifier: MIT */
#ifndef G7_RENDER3D_BRIDGE_API_H
#define G7_RENDER3D_BRIDGE_API_H

/*
 * Shared C bridge contract between the freestanding Render3D v2 core engine
 * (firmware/agx/render/g7_render3d_submit.c), the AGX platform glue
 * (firmware/agx/host/g7_agx_platform.c), and the UEFI/CSM BAR2 +0x640..+0x67C
 * service (firmware/agx/render/G7Render3dService.inc).
 *
 * STRICT FREESTANDING C11: zero float/double, zero libc dependencies.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Guest physical memory transfer callback:
 *   is_write == 0: read  `len` bytes from guest physical `gpa` into `buf` (guest -> GPU/host)
 *   is_write != 0: write `len` bytes from `buf` into guest physical `gpa` (GPU/host -> guest)
 * Returns 0 on success, nonzero on OOB / invalid GPA. */
typedef int (*g7_r3d_guest_xfer_fn)(void *ctx, uint64_t gpa, void *buf, uint32_t len, int is_write);

/* Platform-level wrappers implemented in g7_agx_platform.c calling g7_render3d_*: */
int      g7_agx_3d_open(void *guest_ctx, g7_r3d_guest_xfer_fn xfer, uint32_t *caps_out);

/* Returns G7_3D_OK (0) on success, or positive G7_3D_ERR_*.
 * *is_hard_fault_out = 1 iff terminal GPU fault (STATUS=FAULT),
 * 0 for soft-reject (STATUS=IDLE|FAULT). */
uint32_t g7_agx_3d_submit_batch(const void *cmd_buf, uint32_t cmd_bytes,
                                uint32_t *draws_out, uint64_t *gpu_us_out,
                                int *is_hard_fault_out);

int      g7_agx_3d_reset_soft(void);
int      g7_agx_3d_is_faulted(void);
void     g7_agx_3d_close(void);

#ifdef __cplusplus
}
#endif

#endif /* G7_RENDER3D_BRIDGE_API_H */
