/* SPDX-License-Identifier: MIT
 * BSP-only service loop and safe guest-memory transfer bridge for Glass7
 * Render3D v2 ('G73D', BAR2 +0x640..+0x67C).
 *
 * Invariants:
 * - Strictly BSP-only (CsmGetVcpuId() == 0).
 * - Non-reentrant via g_r3d_in_service and non-blocking G7Render3dTryDevLock
 *   so recursive invocations from CsmDevLock's BspService spin-wait NEVER
 *   deadlock or recurse.
 * - Releases CsmDevLock BEFORE reading guest RAM/VRAM, calling soft reset,
 *   or submitting to AGX.
 * - Places the 256 KiB command ring snapshot in static .bss (zero UEFI stack risk).
 * - Rejects any guest RAM transfer overlapping AGX reserved DRAM.
 * - Handles BAR0 LFB VRAM transfers, marking M->Vga.Dirty and bumping
 *   ZcBar0Epoch on writes.
 * - Distinguishes recoverable soft-rejects (IDLE | FAULT) from genuine
 *   terminal GPU faults (FAULT alone, HardFault = 1).
 * - Refreshes PollLegacyPower(H, UefiNowNs(H), FALSE) when cumulative active
 *   3D GPU time crosses 250 ms or when the thermal poll interval is overdue.
 */
#include "render3d_abi.h"

#ifndef G7_3D_CAP_RAM_STATUS
#define G7_3D_CAP_RAM_STATUS  (1u << 9)
#endif
#ifndef G7_3D_RAM_STATUS_OFF
#define G7_3D_RAM_STATUS_OFF  0xFF00u
#endif

#if defined(__has_include) && __has_include("g7_render3d_bridge_api.h")
#include "g7_render3d_bridge_api.h"
#else
typedef int (*g7_r3d_guest_xfer_fn)(void *ctx, uint64_t gpa, void *buf, uint32_t len, int is_write);
extern int      g7_agx_3d_open (void *guest_ctx, g7_r3d_guest_xfer_fn xfer, uint32_t *caps_out);
extern uint32_t g7_agx_3d_submit_batch (const void *cmd_buf, uint32_t cmd_bytes,
                                        uint32_t *draws_out, uint64_t *gpu_us_out,
                                        int *is_hard_fault_out);
extern int      g7_agx_3d_reset_soft (void);
extern int      g7_agx_3d_is_faulted (void);
extern void     g7_agx_3d_close (void);
#endif

static CSM_U8    gG7Render3dCmdBuf[G7_3D_RING_MAX_BYTES];
static CSM_U32   g_r3d_in_service;
static uint64_t  gG7Render3dLastPowerGpuUs;

static inline void
G7Render3dMemBarrier (
  void
  )
{
#if defined(__aarch64__) || defined(_M_ARM64)
  __asm__ volatile ("dsb ish" ::: "memory");
#else
  __atomic_thread_fence (__ATOMIC_SEQ_CST);
#endif
}

static inline CSM_BOOL
G7Render3dOverlapsAgx (
  uint64_t  Addr,
  uint64_t  Bytes
  )
{
#ifndef G7_HOST_RENDER3D
  uint64_t  AgxBase  = G7AgxReserveBase;
  uint64_t  AgxBytes = G7AgxReserveBytes;

  if (AgxBytes != 0ULL && Bytes != 0ULL) {
    if (Addr > ~0ULL - Bytes || AgxBase > ~0ULL - AgxBytes) {
      return CSM_TRUE;
    }
    if (Addr < AgxBase + AgxBytes && AgxBase < Addr + Bytes) {
      return CSM_TRUE;
    }
  }
#else
  (void)Addr;
  (void)Bytes;
#endif
  return CSM_FALSE;
}

static inline CSM_U8 *
G7Render3dSrvRamPage (
  const CSM_MACHINE  *M,
  CSM_U64            PhysPage
  )
{
  CSM_U8  *Ptr;

  if (!M || !M->Ram || PhysPage == 0ULL || (PhysPage & 0xFFFULL) != 0ULL) {
    return NULL;
  }
  if (G7Render3dOverlapsAgx (PhysPage, 4096ULL)) {
    return NULL;
  }
  if (PhysPage < CSM_GPA_PCI_HOLE_BASE) {
    CSM_U64  LowLimit = M->FwReserveBase
                        ? M->FwReserveBase
                        : ((M->LowRamSize > CSM_FW_RESERVE_SIZE)
                           ? (M->LowRamSize - CSM_FW_RESERVE_SIZE)
                           : 0ULL);
    if (PhysPage >= LowLimit || (LowLimit - PhysPage) < 4096ULL) {
      return NULL;
    }
  }
  Ptr = CsmPhysGetRamPagePtr (M, PhysPage);
  if (!Ptr) {
    return NULL;
  }
  if (G7Render3dOverlapsAgx ((uint64_t)(uintptr_t)Ptr, 4096ULL)) {
    return NULL;
  }
  return Ptr;
}

static inline void
G7Render3dSrvWriteRamStatus (
  const CSM_MACHINE  *M,
  CSM_U64            RingGpa,
  CSM_U32            DoneSeq,
  CSM_U32            Status,
  CSM_U32            LastErr
  )
{
  CSM_U64           StatusGpa;
  CSM_U8            *PagePtr;
  volatile CSM_U32  *Blk;

  if (!M || RingGpa == 0ULL || (RingGpa & 0xFFFULL) != 0ULL) {
    return;
  }
  StatusGpa = RingGpa + (CSM_U64)G7_3D_RAM_STATUS_OFF;
  if (StatusGpa < RingGpa) {
    return;
  }
  PagePtr = G7Render3dSrvRamPage (M, StatusGpa & ~0xFFFULL);
  if (!PagePtr) {
    return;
  }
  Blk = (volatile CSM_U32 *)(void *)(PagePtr + (StatusGpa & 0xFFFULL));
  Blk[2] = LastErr;
  Blk[0] = DoneSeq;
#if defined(__aarch64__) || defined(_M_ARM64)
  __asm__ volatile ("dmb ishst" ::: "memory");
#else
  __atomic_thread_fence (__ATOMIC_RELEASE);
#endif
  __atomic_store_n (&Blk[1], Status, __ATOMIC_RELEASE);
}

static int
G7Render3dGuestTransfer (
  void      *Ctx,
  uint64_t  Gpa,
  void      *Buf,
  uint32_t  Len,
  int       IsWrite
  )
{
  CSM_MACHINE  *M = (CSM_MACHINE *)Ctx;
  uint64_t     FirstPage;
  uint64_t     LastPage;
  uint64_t     Pg;
  uint64_t     CurGpa;
  uint64_t     Remaining;
  CSM_U8       *HostPtr;

  if (!M || !Buf) {
    return -1;
  }
  if (Len == 0u) {
    return 0;
  }
  if (Gpa < 0x1000ULL || (uint64_t)Len > ~0ULL - Gpa) {
    return -1;
  }

  /* 1. BAR0 Linear Framebuffer VRAM [CSM_GPA_LFB_BASE, CSM_GPA_LFB_BASE + CSM_GPA_LFB_SIZE). */
  if (Gpa >= CSM_GPA_LFB_BASE && Gpa < CSM_GPA_LFB_BASE + CSM_GPA_LFB_SIZE) {
    uint64_t  LfbOff = Gpa - CSM_GPA_LFB_BASE;

    if (!M->Vram || (uint64_t)Len > CSM_GPA_LFB_SIZE - LfbOff) {
      return -1;
    }
    if (IsWrite != 0) {
      CsmCopyMem (M->Vram + LfbOff, Buf, (CSM_SIZE)Len);
      G7Render3dMemBarrier ();
      M->Vga.Dirty = CSM_TRUE;
#if defined(G7_ACCEL2D) && defined(G7_ZEROCOPY_SCANOUT)
      __atomic_add_fetch (&M->Vga.G7Accel2d.ZcBar0Epoch, 1u, __ATOMIC_RELEASE);
#endif
    } else {
      G7Render3dMemBarrier ();
      CsmCopyMem (Buf, M->Vram + LfbOff, (CSM_SIZE)Len);
    }
    return 0;
  }

  /* 2. Guest RAM pages: pre-validate every 4 KiB page before copying any byte. */
  FirstPage = Gpa & ~0xFFFULL;
  LastPage  = (Gpa + (uint64_t)Len - 1ULL) & ~0xFFFULL;
  for (Pg = FirstPage; ; Pg += 4096ULL) {
    if (G7Render3dSrvRamPage (M, Pg) == NULL) {
      return -1;
    }
    if (Pg == LastPage) {
      break;
    }
  }

  if (IsWrite == 0) {
    G7Render3dMemBarrier ();
  }

  CurGpa    = Gpa;
  Remaining = (uint64_t)Len;
  HostPtr   = (CSM_U8 *)Buf;

  while (Remaining > 0ULL) {
    uint64_t  PageBase = CurGpa & ~0xFFFULL;
    uint32_t  PageOff  = (uint32_t)(CurGpa & 0xFFFULL);
    CSM_U8    *Base    = G7Render3dSrvRamPage (M, PageBase);
    uint64_t  Chunk    = 4096ULL - (uint64_t)PageOff;
    CSM_U8    *RunPtr;
    uint64_t  RunBytes;
    uint64_t  NextPage;

    if (!Base) {
      return -1;
    }
    if (Chunk > Remaining) {
      Chunk = Remaining;
    }
    RunPtr   = Base + PageOff;
    RunBytes = Chunk;
    NextPage = PageBase + 4096ULL;

    /* Coalesce contiguous host RAM pages for faster bulk transfers. */
    while (RunBytes < Remaining && NextPage > PageBase) {
      CSM_U8    *Next = G7Render3dSrvRamPage (M, NextPage);
      uint64_t  Add;
      if (Next != RunPtr + RunBytes) {
        break;
      }
      Add = Remaining - RunBytes;
      if (Add > 4096ULL) {
        Add = 4096ULL;
      }
      RunBytes += Add;
      PageBase  = NextPage;
      NextPage += 4096ULL;
    }

    if (IsWrite != 0) {
      CsmCopyMem (RunPtr, HostPtr, (CSM_SIZE)RunBytes);
    } else {
      CsmCopyMem (HostPtr, RunPtr, (CSM_SIZE)RunBytes);
    }
    CurGpa    += RunBytes;
    HostPtr   += RunBytes;
    Remaining -= RunBytes;
  }

  if (IsWrite != 0) {
    G7Render3dMemBarrier ();
  }
  return 0;
}

static CSM_BOOL
G7Render3dTryDevLock (
  CSM_MACHINE  *M
  )
{
  CSM_U32  Expected = 0u;

  if (!M || M->NumVcpus <= 1u) {
    return CSM_TRUE;
  }
  if (!__atomic_compare_exchange_n (&M->DevLockOwner, &Expected, 1u, CSM_FALSE,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    return CSM_FALSE;
  }
  M->DevLockDepth = 1u;
  return CSM_TRUE;
}

static void
G7Render3dLatchHardFault (
  CSM_MACHINE  *M,
  uint32_t     Err
  )
{
  G7_RENDER3D_STATE  *R       = &M->Vga.G7Render3d;
  uint32_t           FinalErr = (Err != G7_3D_OK) ? Err : G7_3D_ERR_GPU_FAULT;
  CSM_U64            RingGpa;

  CsmDevLock (M);
  RingGpa = R->PendingRingGpa ? R->PendingRingGpa
            : (((CSM_U64)R->RingGpaHi << 32) | (CSM_U64)R->RingGpaLo);
  G7Render3dSrvWriteRamStatus (M, RingGpa,
                               __atomic_load_n (&R->CompletedSeq, __ATOMIC_RELAXED),
                               G7_3D_STATUS_FAULT, FinalErr);
  R->HardFault = 1u;
  __atomic_store_n (&R->Pending, 0u, __ATOMIC_RELEASE);
  __atomic_store_n (&R->ResetPending, 0u, __ATOMIC_RELEASE);
  __atomic_store_n (&R->LastErr, FinalErr, __ATOMIC_RELEASE);
  __atomic_add_fetch (&R->FaultCount, 1u, __ATOMIC_RELEASE);
  __atomic_store_n (&R->Status, G7_3D_STATUS_FAULT, __ATOMIC_RELEASE);
  CsmDevUnlock (M);
}

static void
G7Render3dService (
  CSM_MACHINE  *M
  )
{
  G7_RENDER3D_STATE  *R;
  CSM_U32            Status;
  CSM_BOOL           DoReset         = CSM_FALSE;
  CSM_BOOL           DoBatch         = CSM_FALSE;
  CSM_BOOL           PostResetNeeded = CSM_FALSE;
  CSM_U32            Seq             = 0u;
  CSM_U64            RingGpa         = 0ULL;
  CSM_U32            RingBytes       = 0u;
  uint32_t           Err             = G7_3D_OK;
  uint32_t           Draws           = 0u;
  uint64_t           BatchGpuUs      = 0ULL;
  uint64_t           CurGpuUs        = 0ULL;
  int                IsHardFault     = 0;

  if (!M || CsmGetVcpuId () != 0u) {
    return;
  }
  if (g_r3d_in_service != 0u) {
    return;
  }

  R      = &M->Vga.G7Render3d;
  Status = __atomic_load_n (&R->Status, __ATOMIC_ACQUIRE);
  if (Status == 0u) {
    return;
  }
  if (__atomic_load_n (&R->Pending, __ATOMIC_ACQUIRE) == 0u &&
      __atomic_load_n (&R->ResetPending, __ATOMIC_ACQUIRE) == 0u) {
    return;
  }

  g_r3d_in_service = 1u;

#ifndef G7_HOST_RENDER3D
  if (G7AgxAborting || !G7PresentActive ()) {
    if (!G7AgxAborting && G7PresentHost != NULL) {
      G7PresentAbort ();
    }
    if (G7Render3dTryDevLock (M)) {
      if (__atomic_load_n (&R->Status, __ATOMIC_RELAXED) != 0u) {
        CSM_U64  AbortRingGpa = R->PendingRingGpa ? R->PendingRingGpa
                                : (((CSM_U64)R->RingGpaHi << 32) | (CSM_U64)R->RingGpaLo);
        G7Render3dSrvWriteRamStatus (M, AbortRingGpa,
                                     __atomic_load_n (&R->CompletedSeq, __ATOMIC_RELAXED),
                                     G7_3D_STATUS_FAULT, G7_3D_ERR_GPU_FAULT);
        R->HardFault = 1u;
        __atomic_store_n (&R->Pending, 0u, __ATOMIC_RELEASE);
        __atomic_store_n (&R->ResetPending, 0u, __ATOMIC_RELEASE);
        __atomic_store_n (&R->LastErr, G7_3D_ERR_GPU_FAULT, __ATOMIC_RELEASE);
        __atomic_add_fetch (&R->FaultCount, 1u, __ATOMIC_RELEASE);
        __atomic_store_n (&R->Status, G7_3D_STATUS_FAULT, __ATOMIC_RELEASE);
      }
      CsmDevUnlock (M);
    }
    g_r3d_in_service = 0u;
    return;
  }
#endif

  if (!G7Render3dTryDevLock (M)) {
    g_r3d_in_service = 0u;
    return;
  }

  if (R->HardFault != 0u) {
    __atomic_store_n (&R->Pending, 0u, __ATOMIC_RELEASE);
    __atomic_store_n (&R->ResetPending, 0u, __ATOMIC_RELEASE);
    __atomic_store_n (&R->Status, G7_3D_STATUS_FAULT, __ATOMIC_RELEASE);
    CsmDevUnlock (M);
    g_r3d_in_service = 0u;
    return;
  }

  if (__atomic_load_n (&R->ResetPending, __ATOMIC_RELAXED) != 0u) {
    __atomic_store_n (&R->ResetPending, 0u, __ATOMIC_RELEASE);
    DoReset = CSM_TRUE;
  } else if (__atomic_load_n (&R->Pending, __ATOMIC_RELAXED) != 0u) {
    Seq       = R->PendingSeq;
    RingGpa   = R->PendingRingGpa;
    RingBytes = R->PendingRingBytes;
    __atomic_store_n (&R->Pending, 0u, __ATOMIC_RELEASE);
    DoBatch = CSM_TRUE;
  }

  /* Release CsmDevLock BEFORE soft reset, guest transfer, or AGX submit. */
  CsmDevUnlock (M);

  if (DoReset) {
    int  ResetRc = g7_agx_3d_reset_soft ();
    if (ResetRc != 0 || g7_agx_3d_is_faulted () != 0) {
      G7Render3dLatchHardFault (M, G7_3D_ERR_GPU_FAULT);
#ifndef G7_HOST_RENDER3D
      G7Render3dFaulted = TRUE;
      g7_agx_log ("render3d-reset-fault", (UINT64)(UINT32)ResetRc, 0, 0);
      G7PresentAbort ();
#endif
      g_r3d_in_service = 0u;
      return;
    }

    /* Check if a doorbell arrived immediately after RESET while unlocked. */
    if (G7Render3dTryDevLock (M)) {
      if (R->HardFault == 0u &&
          __atomic_load_n (&R->ResetPending, __ATOMIC_RELAXED) == 0u &&
          __atomic_load_n (&R->Pending, __ATOMIC_RELAXED) != 0u) {
        Seq       = R->PendingSeq;
        RingGpa   = R->PendingRingGpa;
        RingBytes = R->PendingRingBytes;
        __atomic_store_n (&R->Pending, 0u, __ATOMIC_RELEASE);
        DoBatch = CSM_TRUE;
      }
      CsmDevUnlock (M);
    }
  }

  if (!DoBatch) {
    g_r3d_in_service = 0u;
    return;
  }

  if (RingBytes < (CSM_U32)sizeof (G7_3D_CMD_HEADER) ||
      RingBytes > G7_3D_RING_MAX_BYTES ||
      (RingBytes & 7u) != 0u) {
    Err         = G7_3D_ERR_BOUNDS;
    IsHardFault = 0;
  } else if (G7Render3dGuestTransfer (M, RingGpa, gG7Render3dCmdBuf, RingBytes, 0) != 0) {
    Err         = G7_3D_ERR_GUEST_MEM;
    IsHardFault = 0;
  } else {
    Err = g7_agx_3d_submit_batch (gG7Render3dCmdBuf, RingBytes,
                                  &Draws, &BatchGpuUs, &IsHardFault);
  }

  G7Render3dMemBarrier ();

  if (IsHardFault != 0 ||
      Err == G7_3D_ERR_GPU_FAULT ||
      Err == G7_3D_ERR_GPU_TIMEOUT ||
      Err == G7_3D_ERR_GPU_SUBMIT ||
      g7_agx_3d_is_faulted () != 0) {
    IsHardFault = 1;
  }

  /* Commit result in strict release order (RAM status block BEFORE BAR2 fields & Status). */
  CsmDevLock (M);
  if (IsHardFault != 0 || R->HardFault != 0u) {
    uint32_t  FinalErr = (Err != G7_3D_OK) ? Err : G7_3D_ERR_GPU_FAULT;
    G7Render3dSrvWriteRamStatus (M, RingGpa,
                                 __atomic_load_n (&R->CompletedSeq, __ATOMIC_RELAXED),
                                 G7_3D_STATUS_FAULT, FinalErr);
    R->HardFault = 1u;
    __atomic_store_n (&R->Pending, 0u, __ATOMIC_RELEASE);
    __atomic_store_n (&R->ResetPending, 0u, __ATOMIC_RELEASE);
    __atomic_store_n (&R->LastErr, FinalErr, __ATOMIC_RELEASE);
    __atomic_add_fetch (&R->FaultCount, 1u, __ATOMIC_RELEASE);
    __atomic_store_n (&R->Status, G7_3D_STATUS_FAULT, __ATOMIC_RELEASE);
  } else if (Err == G7_3D_OK) {
    CSM_BOOL  ResetNow = (__atomic_load_n (&R->ResetPending, __ATOMIC_RELAXED) != 0u);
    if (!ResetNow) {
      G7Render3dSrvWriteRamStatus (M, RingGpa, Seq, G7_3D_STATUS_IDLE, G7_3D_OK);
    }
    __atomic_store_n (&R->LastErr, G7_3D_OK, __ATOMIC_RELEASE);
    __atomic_store_n (&R->CompletedSeq, Seq, __ATOMIC_RELEASE);
    __atomic_add_fetch (&R->BatchCount, 1u, __ATOMIC_RELEASE);
    if (Draws > 0u) {
      __atomic_add_fetch (&R->DrawCount, Draws, __ATOMIC_RELEASE);
    }
    if (BatchGpuUs > 0ULL) {
      CurGpuUs = __atomic_add_fetch (&R->GpuUs, BatchGpuUs, __ATOMIC_RELEASE);
    } else {
      CurGpuUs = __atomic_load_n (&R->GpuUs, __ATOMIC_RELAXED);
    }
    if (ResetNow) {
      __atomic_store_n (&R->ResetPending, 0u, __ATOMIC_RELEASE);
      PostResetNeeded = CSM_TRUE;
    } else {
      __atomic_store_n (&R->Status, G7_3D_STATUS_IDLE, __ATOMIC_RELEASE);
    }
  } else {
    /* Recoverable soft-reject: Status = IDLE | FAULT. */
    CSM_BOOL  ResetNow = (__atomic_load_n (&R->ResetPending, __ATOMIC_RELAXED) != 0u);
    if (!ResetNow) {
      G7Render3dSrvWriteRamStatus (M, RingGpa,
                                   __atomic_load_n (&R->CompletedSeq, __ATOMIC_RELAXED),
                                   G7_3D_STATUS_IDLE | G7_3D_STATUS_FAULT, Err);
    }
    __atomic_store_n (&R->LastErr, Err, __ATOMIC_RELEASE);
    __atomic_add_fetch (&R->FaultCount, 1u, __ATOMIC_RELEASE);
    if (ResetNow) {
      __atomic_store_n (&R->ResetPending, 0u, __ATOMIC_RELEASE);
      PostResetNeeded = CSM_TRUE;
    } else {
      __atomic_store_n (&R->Status, G7_3D_STATUS_IDLE | G7_3D_STATUS_FAULT, __ATOMIC_RELEASE);
    }
  }
  CsmDevUnlock (M);

  if (PostResetNeeded) {
    int  PostRc = g7_agx_3d_reset_soft ();
    if (PostRc != 0 || g7_agx_3d_is_faulted () != 0) {
      IsHardFault = 1;
      G7Render3dLatchHardFault (M, G7_3D_ERR_GPU_FAULT);
    } else {
      CsmDevLock (M);
      G7Render3dSrvWriteRamStatus (M, RingGpa,
                                   __atomic_load_n (&R->CompletedSeq, __ATOMIC_RELAXED),
                                   G7_3D_STATUS_IDLE, G7_3D_OK);
      __atomic_store_n (&R->LastErr, G7_3D_OK, __ATOMIC_RELEASE);
      __atomic_store_n (&R->Status, G7_3D_STATUS_IDLE, __ATOMIC_RELEASE);
      CsmDevUnlock (M);
    }
  }

#ifndef G7_HOST_RENDER3D
  if (IsHardFault != 0) {
    G7Render3dFaulted = TRUE;
    g7_agx_log ("render3d-fault", Err, Seq, RingBytes);
    G7PresentAbort ();
  } else if (G7PresentHost != NULL &&
             G7PresentHost->PowerSessionOpen &&
             !G7PresentHost->PowerReleased) {
    UINT64   PowerNowNs  = G7PowerNowNs (G7PresentHost);
    BOOLEAN  GpuQuotaHit = (CurGpuUs >= gG7Render3dLastPowerGpuUs + 250000ULL);
    BOOLEAN  WallDue     = (PowerNowNs >= G7PresentHost->PowerLastNs &&
                            PowerNowNs - G7PresentHost->PowerLastNs >=
                            G7PowerIntervalNs (G7PresentHost));
    if (GpuQuotaHit || WallDue) {
      gG7Render3dLastPowerGpuUs = CurGpuUs;
      /* Refresh thermal telemetry without sleeping during sustained 3D load. */
      PollLegacyPower (G7PresentHost, UefiNowNs (G7PresentHost), FALSE);
    }
  }
#endif

  g_r3d_in_service = 0u;
}

#ifndef G7_HOST_RENDER3D
static int
G7Render3dUefiInit (
  CSM_MACHINE  *M
  )
{
  uint32_t  Caps = 0u;
  int       Rc;

  if (!M) {
    return (int)G7_3D_ERR_ARGUMENT;
  }
  CsmZeroMem (&M->Vga.G7Render3d, sizeof (M->Vga.G7Render3d));
  g_r3d_in_service          = 0u;
  gG7Render3dLastPowerGpuUs = 0ULL;

  Rc = g7_agx_3d_open (M, G7Render3dGuestTransfer, &Caps);
  if (Rc == 0) {
    M->Vga.G7Render3d.Caps = Caps | G7_3D_CAP_RAM_STATUS;
    __atomic_store_n (&M->Vga.G7Render3d.Status, G7_3D_STATUS_IDLE, __ATOMIC_RELEASE);
  } else {
    __atomic_store_n (&M->Vga.G7Render3d.Status, 0u, __ATOMIC_RELEASE);
  }
  return Rc;
}
#endif
