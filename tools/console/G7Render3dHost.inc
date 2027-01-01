/* SPDX-License-Identifier: MIT
 * Aurora CSM Host BAR2 +0x640..+0x67C Register Handler & BSP Service Bridge
 * for Glass7 Render3D v2 (macOS Apple Silicon Metal 1:1 3D twin).
 *
 * Dual-mode include:
 *   1. Always provides the portable G7_RENDER3D_BAR2_STATE register state
 *      machine (g7_r3d_bar2_init / read / write / service / destroy) consuming
 *      P2A's locked render3d_abi.h BAR2 (+0x640..+0x67C) and 'G7D3' wire ABI.
 *   2. Under #ifdef AURORA_CSM_HOST, provides drop-in AuroraCsm wrappers
 *      (G7Render3dHostInit, G7Render3dRegister, G7Render3dService,
 *      G7Render3dReport) matching G7Accel2d.inc / G7Accel2dService.inc
 *      locking, guest physical page bounds checking, and ARM64 barriers.
 */
#ifndef G7_RENDER3D_HOST_INC
#define G7_RENDER3D_HOST_INC

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "render3d_metal.h"

typedef struct G7_RENDER3D_BAR2_STATE {
    g7_r3d_ctx       *engine;
    g7_r3d_host_ops   host_ops;

    volatile uint32_t status;         /* +0x64C: BUSY=1, FAULT=2, IDLE=4 */
    uint32_t          caps;           /* +0x648: G7_3D_CAP_* (bits 0..8) */
    uint32_t          ring_gpa_lo;    /* +0x650 */
    uint32_t          ring_gpa_hi;    /* +0x654 */
    uint32_t          ring_bytes;     /* +0x658: <= G7_3D_RING_MAX_BYTES */
    uint32_t          doorbell_seq;   /* +0x65C: last submitted seq */
    volatile uint32_t completed_seq;  /* +0x660: last retired seq */
    volatile uint32_t last_err;       /* +0x664: last G7_3D_ERR_* */
    volatile uint32_t batch_count;    /* +0x668 */
    volatile uint32_t draw_count;     /* +0x66C */
    volatile uint32_t fault_count;    /* +0x670 */
    volatile uint64_t gpu_us;         /* +0x674/+0x678 */
    volatile uint32_t soft_reject_count;
    volatile uint32_t reset_count;

    /* Pending doorbell snapshot (latched atomically on DOORBELL write) */
    volatile uint32_t pending;
    uint32_t          pending_seq;
    uint64_t          pending_ring_gpa;
    uint32_t          pending_ring_bytes;

    /* Snapshot buffer (256 KiB; keep struct static or heap-allocated) */
    uint8_t           ring_snap[G7_3D_RING_MAX_BYTES];
} G7_RENDER3D_BAR2_STATE;

static inline void g7_r3d_host_mem_barrier(void)
{
#if defined(__aarch64__) || defined(_M_ARM64)
    __asm__ volatile ("dsb ish" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline uint32_t g7_r3d_bar2_init(G7_RENDER3D_BAR2_STATE *st,
                                        void *mtl_device_ptr,
                                        void *mtl_queue_ptr,
                                        const char *shader_path,
                                        const g7_r3d_host_ops *ops)
{
    uint32_t err = G7_3D_OK;
    if (!st || !ops || !ops->guest_read || !ops->guest_write)
        return G7_3D_ERR_ARGUMENT;

    memset(st, 0, sizeof(*st));
    st->host_ops = *ops;
    st->engine = g7_r3d_metal_create(mtl_device_ptr, mtl_queue_ptr, shader_path, ops, &err);
    if (!st->engine || err != G7_3D_OK) {
        __atomic_store_n(&st->status, G7_3D_STATUS_DISABLED, __ATOMIC_RELEASE);
        __atomic_store_n(&st->last_err, err ? err : G7_3D_ERR_GPU_FAULT, __ATOMIC_RELEASE);
        return err ? err : G7_3D_ERR_GPU_FAULT;
    }

    st->caps = g7_r3d_metal_get_caps(st->engine);
    __atomic_store_n(&st->last_err, G7_3D_OK, __ATOMIC_RELEASE);
    __atomic_store_n(&st->status, G7_3D_STATUS_IDLE, __ATOMIC_RELEASE);
    return G7_3D_OK;
}

static inline void g7_r3d_bar2_destroy(G7_RENDER3D_BAR2_STATE *st)
{
    if (!st) return;
    if (st->engine) {
        g7_r3d_metal_destroy(st->engine);
        st->engine = NULL;
    }
    __atomic_store_n(&st->status, G7_3D_STATUS_DISABLED, __ATOMIC_RELEASE);
}

static inline void g7_r3d_bar2_refresh_telemetry(G7_RENDER3D_BAR2_STATE *st)
{
    if (!st || !st->engine) return;
    g7_r3d_metal_stats ms;
    g7_r3d_metal_get_stats(st->engine, &ms);
    __atomic_store_n(&st->batch_count, ms.batch_count, __ATOMIC_RELEASE);
    __atomic_store_n(&st->draw_count,  ms.draw_count,  __ATOMIC_RELEASE);
    __atomic_store_n(&st->gpu_us,      ms.gpu_us,      __ATOMIC_RELEASE);
}

static inline uint32_t g7_r3d_bar2_read(const G7_RENDER3D_BAR2_STATE *st, uint32_t off)
{
    if (!st) return 0u;
    uint32_t cur_status = __atomic_load_n(&st->status, __ATOMIC_ACQUIRE);
    if (cur_status == G7_3D_STATUS_DISABLED)
        return 0u;

    switch (off) {
    case G7_3D_REG_ID:            return G7_3D_ID;
    case G7_3D_REG_VERSION:       return G7_3D_VERSION;
    case G7_3D_REG_CAPS:          return st->caps;
    case G7_3D_REG_STATUS:        return cur_status;
    case G7_3D_REG_RING_GPA_LO:   return st->ring_gpa_lo;
    case G7_3D_REG_RING_GPA_HI:   return st->ring_gpa_hi;
    case G7_3D_REG_RING_BYTES:    return st->ring_bytes;
    case G7_3D_REG_DOORBELL:      return st->doorbell_seq;
    case G7_3D_REG_COMPLETED_SEQ: return __atomic_load_n(&st->completed_seq, __ATOMIC_ACQUIRE);
    case G7_3D_REG_LAST_ERR:      return __atomic_load_n(&st->last_err, __ATOMIC_ACQUIRE);
    case G7_3D_REG_BATCH_COUNT:   return __atomic_load_n(&st->batch_count, __ATOMIC_ACQUIRE);
    case G7_3D_REG_DRAW_COUNT:    return __atomic_load_n(&st->draw_count, __ATOMIC_ACQUIRE);
    case G7_3D_REG_FAULT_COUNT:   return __atomic_load_n(&st->fault_count, __ATOMIC_ACQUIRE);
    case G7_3D_REG_GPU_US_LO:     return (uint32_t)(__atomic_load_n(&st->gpu_us, __ATOMIC_ACQUIRE) & 0xFFFFFFFFu);
    case G7_3D_REG_GPU_US_HI:     return (uint32_t)(__atomic_load_n(&st->gpu_us, __ATOMIC_ACQUIRE) >> 32u);
    case G7_3D_REG_RESET:
    default:                      return 0u;
    }
}

static inline void g7_r3d_bar2_record_soft_reject(G7_RENDER3D_BAR2_STATE *st, uint32_t err)
{
    uint32_t fc = __atomic_load_n(&st->fault_count, __ATOMIC_RELAXED) + 1u;
    uint32_t sc = __atomic_load_n(&st->soft_reject_count, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&st->fault_count, fc, __ATOMIC_RELEASE);
    __atomic_store_n(&st->soft_reject_count, sc, __ATOMIC_RELEASE);
    __atomic_store_n(&st->last_err, err, __ATOMIC_RELEASE);
    __atomic_store_n(&st->status, G7_3D_STATUS_IDLE | G7_3D_STATUS_FAULT, __ATOMIC_RELEASE);
}

static inline void g7_r3d_bar2_write(G7_RENDER3D_BAR2_STATE *st,
                                     uint32_t off,
                                     uint32_t val,
                                     int *kick_out)
{
    if (kick_out) *kick_out = 0;
    if (!st) return;

    uint32_t cur_status = __atomic_load_n(&st->status, __ATOMIC_ACQUIRE);
    if (cur_status == G7_3D_STATUS_DISABLED)
        return;

    /* RESET (0x52535433) is always permitted when not actively executing on GPU */
    if (off == G7_3D_REG_RESET) {
        if (val == G7_3D_RESET_MAGIC && (cur_status & G7_3D_STATUS_BUSY) == 0u) {
            if (st->engine)
                g7_r3d_metal_reset(st->engine);
            st->ring_gpa_lo = 0u;
            st->ring_gpa_hi = 0u;
            st->ring_bytes = 0u;
            st->doorbell_seq = 0u;
            st->pending_seq = 0u;
            st->pending_ring_gpa = 0u;
            st->pending_ring_bytes = 0u;
            __atomic_store_n(&st->pending, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&st->completed_seq, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&st->last_err, G7_3D_OK, __ATOMIC_RELEASE);
            /* Preserve cumulative lifetime counters (batch_count, draw_count,
             * fault_count, gpu_us) across RESET so telemetry never zeros out. */
            __atomic_store_n(&st->reset_count,
                             __atomic_load_n(&st->reset_count, __ATOMIC_RELAXED) + 1u,
                             __ATOMIC_RELEASE);
            g7_r3d_bar2_refresh_telemetry(st);
            __atomic_store_n(&st->status, G7_3D_STATUS_IDLE, __ATOMIC_RELEASE);
        }
        return;
    }

    /* Hard GPU fault (FAULT without IDLE) requires RESET */
    if (cur_status == G7_3D_STATUS_FAULT) {
        __atomic_store_n(&st->last_err, G7_3D_ERR_GPU_FAULT, __ATOMIC_RELEASE);
        return;
    }

    /* Reject concurrent writes while BUSY */
    if ((cur_status & G7_3D_STATUS_BUSY) != 0u) {
        if (off == G7_3D_REG_DOORBELL)
            __atomic_store_n(&st->last_err, G7_3D_ERR_BUSY, __ATOMIC_RELEASE);
        return;
    }

    switch (off) {
    case G7_3D_REG_RING_GPA_LO:
        st->ring_gpa_lo = val;
        break;

    case G7_3D_REG_RING_GPA_HI:
        st->ring_gpa_hi = val;
        break;

    case G7_3D_REG_RING_BYTES:
        if (val == 0u || val > G7_3D_RING_MAX_BYTES || (val & 7u) != 0u) {
            st->ring_bytes = 0u;
            g7_r3d_bar2_record_soft_reject(st, G7_3D_ERR_BOUNDS);
        } else {
            st->ring_bytes = val;
        }
        break;

    case G7_3D_REG_DOORBELL: {
        uint32_t done = __atomic_load_n(&st->completed_seq, __ATOMIC_ACQUIRE);
        uint32_t expected = done + 1u;
        if (expected == 0u) expected = 1u;
        uint64_t gpa = ((uint64_t)st->ring_gpa_hi << 32u) | (uint64_t)st->ring_gpa_lo;

        if (val != expected) {
            g7_r3d_bar2_record_soft_reject(st, G7_3D_ERR_HEADER);
            return;
        }
        if (gpa == 0u || st->ring_bytes < (uint32_t)sizeof(G7_3D_CMD_HEADER) ||
            st->ring_bytes > G7_3D_RING_MAX_BYTES) {
            g7_r3d_bar2_record_soft_reject(st, (gpa == 0u) ? G7_3D_ERR_GUEST_MEM : G7_3D_ERR_BOUNDS);
            return;
        }

        st->doorbell_seq       = val;
        st->pending_seq        = val;
        st->pending_ring_gpa   = gpa;
        st->pending_ring_bytes = st->ring_bytes;
        __atomic_store_n(&st->status, G7_3D_STATUS_BUSY, __ATOMIC_RELEASE);
        __atomic_store_n(&st->pending, 1u, __ATOMIC_RELEASE);
        if (kick_out) *kick_out = 1;
        break;
    }

    default:
        break;
    }
}

static inline void g7_r3d_bar2_service(G7_RENDER3D_BAR2_STATE *st)
{
    if (!st || !st->engine) return;
    if (__atomic_load_n(&st->pending, __ATOMIC_ACQUIRE) == 0u)
        return;

    uint32_t seq   = st->pending_seq;
    uint64_t gpa   = st->pending_ring_gpa;
    uint32_t bytes = st->pending_ring_bytes;
    __atomic_store_n(&st->pending, 0u, __ATOMIC_RELEASE);

    g7_r3d_host_mem_barrier();

    uint32_t err = G7_3D_OK;
    if (bytes < (uint32_t)sizeof(G7_3D_CMD_HEADER) || bytes > G7_3D_RING_MAX_BYTES ||
        !st->host_ops.guest_read ||
        st->host_ops.guest_read(st->host_ops.ctx, gpa, st->ring_snap, bytes) != 0) {
        err = G7_3D_ERR_GUEST_MEM;
        g7_r3d_bar2_record_soft_reject(st, err);
        return;
    }

    err = g7_r3d_metal_submit_batch(st->engine, st->ring_snap, bytes, seq);
    g7_r3d_host_mem_barrier();
    g7_r3d_bar2_refresh_telemetry(st);

    if (err == G7_3D_OK) {
        __atomic_store_n(&st->completed_seq, seq, __ATOMIC_RELEASE);
        __atomic_store_n(&st->last_err, G7_3D_OK, __ATOMIC_RELEASE);
        __atomic_store_n(&st->status, G7_3D_STATUS_IDLE, __ATOMIC_RELEASE);
    } else if (err == G7_3D_ERR_GPU_FAULT) {
        uint32_t fc = __atomic_load_n(&st->fault_count, __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&st->fault_count, fc, __ATOMIC_RELEASE);
        __atomic_store_n(&st->last_err, err, __ATOMIC_RELEASE);
        __atomic_store_n(&st->status, G7_3D_STATUS_FAULT, __ATOMIC_RELEASE);
    } else {
        g7_r3d_bar2_record_soft_reject(st, err);
    }
}

/* Synchronous MMIO helper (writes register and services immediately if kicked). */
static inline uint32_t g7_r3d_bar2_mmio(G7_RENDER3D_BAR2_STATE *st,
                                        uint32_t off,
                                        int is_write,
                                        uint32_t val)
{
    if (!is_write)
        return g7_r3d_bar2_read(st, off);
    int kick = 0;
    g7_r3d_bar2_write(st, off, val, &kick);
    if (kick)
        g7_r3d_bar2_service(st);
    return 0u;
}

/* ---- Aurora CSM Host Build Integration (#ifdef AURORA_CSM_HOST) --------- */
#ifdef AURORA_CSM_HOST

static G7_RENDER3D_BAR2_STATE gG7Render3dBar2;

static inline CSM_U8 *G7Render3dRamPage(const CSM_MACHINE *M, CSM_U64 PhysPage)
{
    if (!M || !M->Ram || PhysPage == 0ULL || (PhysPage & 0xFFFULL) != 0ULL)
        return NULL;
    if (PhysPage < CSM_GPA_PCI_HOLE_BASE) {
        CSM_U64 LowLimit = M->FwReserveBase
                               ? M->FwReserveBase
                               : ((M->LowRamSize > CSM_FW_RESERVE_SIZE)
                                      ? (M->LowRamSize - CSM_FW_RESERVE_SIZE)
                                      : 0ULL);
        if (PhysPage >= LowLimit || (LowLimit - PhysPage) < 4096ULL)
            return NULL;
    }
    return CsmPhysGetRamPagePtr(M, PhysPage);
}

static int G7Render3dCsmGuestTransfer(void *Ctx, uint64_t Gpa, void *HostBuf,
                                       uint32_t Bytes, int IsWrite)
{
    CSM_MACHINE *M = (CSM_MACHINE *)Ctx;
    if (!M || !HostBuf || Gpa == 0ULL || Bytes == 0u)
        return -1;
    if (Gpa + (uint64_t)Bytes < Gpa)
        return -1;

    /* Validate every covered 4 KiB page before transferring any bytes */
    uint64_t cur = Gpa;
    uint32_t rem = Bytes;
    while (rem > 0u) {
        uint64_t page = cur & ~0xFFFULL;
        uint32_t poff = (uint32_t)(cur & 0xFFFULL);
        uint32_t chunk = 4096u - poff;
        if (chunk > rem) chunk = rem;
        if (!G7Render3dRamPage(M, page))
            return -1;
        cur += chunk;
        rem -= chunk;
    }

    if (!IsWrite)
        g7_r3d_host_mem_barrier();

    cur = Gpa;
    rem = Bytes;
    uint8_t *p = (uint8_t *)HostBuf;
    while (rem > 0u) {
        uint64_t page = cur & ~0xFFFULL;
        uint32_t poff = (uint32_t)(cur & 0xFFFULL);
        uint32_t chunk = 4096u - poff;
        if (chunk > rem) chunk = rem;
        CSM_U8 *gptr = G7Render3dRamPage(M, page) + poff;
        if (IsWrite)
            CsmCopyMem(gptr, p, chunk);
        else
            CsmCopyMem(p, gptr, chunk);
        p += chunk;
        cur += chunk;
        rem -= chunk;
    }

    if (IsWrite)
        g7_r3d_host_mem_barrier();
    return 0;
}

static int G7Render3dCsmGuestRead(void *Ctx, uint64_t Gpa, void *Dst, uint32_t Bytes)
{
    return G7Render3dCsmGuestTransfer(Ctx, Gpa, Dst, Bytes, 0);
}

static int G7Render3dCsmGuestWrite(void *Ctx, uint64_t Gpa, const void *Src, uint32_t Bytes)
{
    return G7Render3dCsmGuestTransfer(Ctx, Gpa, (void *)Src, Bytes, 1);
}

#ifdef G7_HOST_ACCEL2D
extern uint32_t g7_metal_2d_sync(uint32_t SyncOp, uint32_t SyncArg,
                                 const void *DescPage, uint32_t DescBytes);
static int G7Render3dCsmSync2d(void *Ctx, uint32_t SurfId, uint32_t Dir)
{
    (void)Ctx;
    if (SurfId == 0u) return 0;
    uint32_t op = (Dir == G7_3D_SYNC2D_TO_CPU) ? 1u : 2u; /* G7_2D_SYNC_TO_CPU / FROM_CPU */
    return (g7_metal_2d_sync(op, SurfId, NULL, 0u) == 0u) ? 0 : -1;
}
#endif

static void G7Render3dHostInit(CSM_MACHINE *M)
{
    if (!M) return;
    g7_r3d_host_ops ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx         = M;
    ops.guest_read  = G7Render3dCsmGuestRead;
    ops.guest_write = G7Render3dCsmGuestWrite;
#ifdef G7_HOST_ACCEL2D
    ops.sync_2d_surface = G7Render3dCsmSync2d;
#endif
    uint32_t rc = g7_r3d_bar2_init(&gG7Render3dBar2, NULL, NULL, "g7_render3d.metal", &ops);
    if (rc != G7_3D_OK) {
        fprintf(stderr, "[G73D] init failed rc=%u (disabled)\n", rc);
    }
}

static CSM_U32 G7Render3dRegister(CSM_MACHINE *M, CSM_U32 Off, CSM_BOOL Write,
                                  CSM_U32 Value, CSM_BOOL *KickOut)
{
    (void)M;
    if (KickOut) *KickOut = CSM_FALSE;
    if (Off < G7_3D_REG_BASE || Off > G7_3D_REG_END || (Off & 3u) != 0u)
        return 0u;
    if (!Write)
        return g7_r3d_bar2_read(&gG7Render3dBar2, Off);
    int kick = 0;
    g7_r3d_bar2_write(&gG7Render3dBar2, Off, Value, &kick);
    if (KickOut && kick) *KickOut = CSM_TRUE;
    return 0u;
}

static void G7Render3dService(CSM_MACHINE *M)
{
    if (!M || CsmGetVcpuId() != 0u) return;
    g7_r3d_bar2_service(&gG7Render3dBar2);
}

static void G7Render3dReport(void)
{
    g7_r3d_metal_stats st;
    g7_r3d_metal_get_stats(gG7Render3dBar2.engine, &st);
    uint32_t bar2_faults = __atomic_load_n(&gG7Render3dBar2.fault_count, __ATOMIC_ACQUIRE);
    uint32_t soft_rej    = __atomic_load_n(&gG7Render3dBar2.soft_reject_count, __ATOMIC_ACQUIRE);
    uint32_t resets      = __atomic_load_n(&gG7Render3dBar2.reset_count, __ATOMIC_ACQUIRE);
    uint32_t faults      = (bar2_faults > st.fault_count) ? bar2_faults : st.fault_count;
    fprintf(stderr,
            "[G73D] dev=\"%s\" batches=%u draws=%u faults=%u gpu_us=%llu "
            "sh_hit=%u sh_miss=%u pso_hit=%u pso_miss=%u bc_hw=%u "
            "soft_rej=%u resets=%u\n",
            st.device_name, st.batch_count, st.draw_count, faults,
            (unsigned long long)st.gpu_us, st.shader_cache_hits,
            st.shader_cache_misses, st.pso_cache_hits, st.pso_cache_misses,
            st.bc_hw_uploads, soft_rej, resets);
    g7_r3d_bar2_destroy(&gG7Render3dBar2);
}

#endif /* AURORA_CSM_HOST */

#endif /* G7_RENDER3D_HOST_INC */
