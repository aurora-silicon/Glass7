/* SPDX-License-Identifier: MIT
 * BSP-only service loop and safe guest-page transfer bridge for Glass7
 * 2D/Quad/Blur8 GPU offload (shared by host Metal bench and J516c UEFI).
 *
 * Invariants:
 * - Strictly BSP-only (CsmGetVcpuId() == 0).
 * - Uses non-blocking trylock on CsmDevLock so recursive invocations from
 *   CsmDevLock's BspService spin-wait NEVER deadlock or recurse.
 * - Releases CsmDevLock BEFORE any GPU execution or guest RAM copy.
 * - Emits ARM64 dsb ish before reading guest pages and after writing back to
 *   guest RAM / VRAM before releasing DoneSeq and Status.
 * - Places the 64 KiB descriptor snapshot in static .bss (zero UEFI stack risk).
 */
#ifndef G7_2D_NO_FLOAT
#define G7_2D_NO_FLOAT 1
#endif
#include "accel2d_abi.h"

#ifndef G7_2D_CAP_RAM_STATUS
#define G7_2D_CAP_RAM_STATUS  (1u << 6)
#endif
#ifndef G7_2D_RAM_STATUS_OFF
#define G7_2D_RAM_STATUS_OFF  0xFF00u
#endif

typedef int (*G7_ACCEL2D_GUEST_COPY_FN)(
  void            *Ctx,
  uint32_t        Seg,
  uint32_t        VramOrByteOff,
  const uint32_t  *Pfns,
  uint32_t        PfnCount,
  uint32_t        Width,
  uint32_t        Height,
  uint32_t        Pitch,
  void            *GpuCpuBuf,
  uint32_t        ToGpu
  );

#ifdef G7_HOST_ACCEL2D
extern uint32_t g7_metal_2d_init (void *GuestCtx, G7_ACCEL2D_GUEST_COPY_FN CopyFn);
extern uint32_t g7_metal_2d_submit_batch (const void *DescPage, uint32_t DescBytes);
extern uint32_t g7_metal_2d_sync (uint32_t SyncOp, uint32_t SyncArg,
                                  const void *DescPage, uint32_t DescBytes);
extern uint32_t g7_metal_2d_is_faulted (void);
#else
extern uint32_t g7_agx_2d_open (void *GuestCtx, G7_ACCEL2D_GUEST_COPY_FN CopyFn);
extern uint32_t g7_agx_2d_submit_batch (const void *DescPage, uint32_t DescBytes);
extern uint32_t g7_agx_2d_sync (uint32_t SyncOp, uint32_t SyncArg,
                                const void *DescPage, uint32_t DescBytes);
extern uint32_t g7_agx_2d_is_faulted (void);
extern void g7_agx_2d_get_telemetry (uint32_t *Batches, uint32_t *Ops,
                                     uint32_t *Blt, uint32_t *Quad, uint32_t *Blur,
                                     uint32_t *SyncOps, uint32_t *Faults,
                                     uint64_t *GpuUs, uint32_t *VerifiedPages);
#ifdef G7_ZEROCOPY_SCANOUT
extern void g7_agx_2d_set_zc_hooks (
  void  *Ctx,
  int   (*CanEvictSlot)(void *Ctx, uint32_t SurfId),
  void  (*OnVramResident)(void *Ctx, uint32_t SurfId, uint32_t SlotIndex,
                          uint32_t VramByteOffset, uint32_t Width,
                          uint32_t Height, uint32_t PitchBytes,
                          uint32_t Format, uint64_t GpuVa,
                          uint64_t PoolPa, void *PoolCpuPtr,
                          uint32_t PoolPageStart, uint32_t PoolPageCount),
  void  (*OnVramEvicted)(void *Ctx, uint32_t SurfId)
  );
extern uint32_t g7_agx_2d_get_last_vram_dsts (uint32_t *SurfIdsOut,
                                              uint32_t MaxOut,
                                              uint64_t *FenceSeqOut);
#endif
#endif

static CSM_U8  gG7Accel2dDescSnap[G7_2D_DESC_PAGE_BYTES];

#if !defined(G7_HOST_ACCEL2D) && defined(G7_ZEROCOPY_SCANOUT)
typedef struct {
  uint32_t  SurfId;
  uint64_t  StartEpoch;
} G7_ACCEL2D_ZC_EPOCH_SNAP;

static G7_ACCEL2D_ZC_EPOCH_SNAP  gG7ZcBatchEpochs[G7_ZC_MAX_PRIMARY_SLOTS];
static uint32_t                  gG7ZcBatchEpochCount;

static void
G7Accel2dZcRecordEpoch (
  uint32_t  SurfId,
  uint64_t  Epoch
  )
{
  uint32_t  I;

  if (SurfId == 0u) {
    return;
  }
  for (I = 0u; I < gG7ZcBatchEpochCount; ++I) {
    if (gG7ZcBatchEpochs[I].SurfId == SurfId) {
      gG7ZcBatchEpochs[I].StartEpoch = Epoch;
      return;
    }
  }
  if (gG7ZcBatchEpochCount < G7_ZC_MAX_PRIMARY_SLOTS) {
    gG7ZcBatchEpochs[gG7ZcBatchEpochCount].SurfId     = SurfId;
    gG7ZcBatchEpochs[gG7ZcBatchEpochCount].StartEpoch = Epoch;
    gG7ZcBatchEpochCount++;
  }
}

static uint64_t
G7Accel2dZcLookupEpoch (
  uint32_t  SurfId
  )
{
  uint32_t  I;

  for (I = 0u; I < gG7ZcBatchEpochCount; ++I) {
    if (gG7ZcBatchEpochs[I].SurfId == SurfId) {
      return gG7ZcBatchEpochs[I].StartEpoch;
    }
  }
  return 0u;
}

static int
G7Accel2dZcCanEvictCb (
  void      *Ctx,
  uint32_t  SurfId
  )
{
  (void)Ctx;
  return G7ZeroCopyCanEvictSlot (SurfId) ? 1 : 0;
}

static void
G7Accel2dZcOnVramResidentCb (
  void      *Ctx,
  uint32_t  SurfId,
  uint32_t  SlotIndex,
  uint32_t  VramByteOffset,
  uint32_t  Width,
  uint32_t  Height,
  uint32_t  PitchBytes,
  uint32_t  Format,
  uint64_t  GpuVa,
  uint64_t  PoolPa,
  void      *PoolCpuPtr,
  uint32_t  PoolPageStart,
  uint32_t  PoolPageCount
  )
{
  struct g7_zc_primary_bind_desc  Desc;
  uint64_t                        Epoch = 0u;

  (void)Ctx;
  CsmZeroMem (&Desc, sizeof (Desc));
  Desc.surf_id         = SurfId;
  Desc.slot_index      = SlotIndex;
  Desc.primary_gpa     = CSM_GPA_LFB_BASE;
  Desc.byte_offset     = VramByteOffset;
  Desc.width           = Width;
  Desc.height          = Height;
  Desc.pitch_bytes     = PitchBytes;
  Desc.format          = Format;
  Desc.gpu_va          = GpuVa;
  Desc.pool_pa         = PoolPa;
  Desc.pool_cpu_ptr    = PoolCpuPtr;
  Desc.pool_page_start = PoolPageStart;
  Desc.pool_page_count = PoolPageCount;

  if (G7ZeroCopyOnAccel2dPrimaryBind (&Desc) == G7_ZC_OK) {
    if (g7_zc_primary_get_cpu_epoch (&gG7ZcState, SurfId, &Epoch) == G7_ZC_OK) {
      G7Accel2dZcRecordEpoch (SurfId, Epoch);
    }
  }
}

static void
G7Accel2dZcOnVramEvictedCb (
  void      *Ctx,
  uint32_t  SurfId
  )
{
  (void)Ctx;
  (void)G7ZeroCopyOnSlotEvicted (SurfId);
}
#endif

static inline void
G7Accel2dMemBarrier (
  void
  )
{
#if defined(__aarch64__) || defined(_M_ARM64)
  __asm__ volatile ("dsb ish" ::: "memory");
#else
  __atomic_thread_fence (__ATOMIC_SEQ_CST);
#endif
}

static inline CSM_U8 *
G7Accel2dSrvRamPage (
  const CSM_MACHINE  *M,
  CSM_U64            PhysPage
  )
{
  if (!M || !M->Ram || PhysPage == 0ULL || (PhysPage & 0xFFFULL) != 0ULL) {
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
  return CsmPhysGetRamPagePtr (M, PhysPage);
}

static inline void
G7Accel2dSrvWriteRamStatus (
  const CSM_MACHINE  *M,
  CSM_U64            DescGpa,
  CSM_U32            DoneSeq,
  CSM_U32            Status,
  CSM_U32            LastErr
  )
{
  CSM_U8            *Page15;
  volatile CSM_U32  *Blk;

  if (!M || DescGpa == 0ULL || (DescGpa & 0xFFFULL) != 0ULL) {
    return;
  }
  Page15 = G7Accel2dSrvRamPage (M, DescGpa + (G7_2D_RAM_STATUS_OFF & ~0xFFFu));
  if (!Page15) {
    return;
  }
  Blk = (volatile CSM_U32 *)(void *)(Page15 + (G7_2D_RAM_STATUS_OFF & 0xFFFu));
  Blk[2] = LastErr;
  Blk[0] = DoneSeq;
#if defined(__aarch64__) || defined(_M_ARM64)
  __asm__ volatile ("dmb ishst" ::: "memory");
#else
  __atomic_thread_fence (__ATOMIC_RELEASE);
#endif
  __atomic_store_n (&Blk[1], Status, __ATOMIC_RELEASE);
}

static CSM_BOOL
G7Accel2dSnapshotDescPage (
  const CSM_MACHINE  *M,
  CSM_U64            DescGpa,
  uint32_t           *TotalBytesOut
  )
{
  CSM_U8       *Base;
  CSM_U32      Pg;
  G7_2D_BATCH  Hdr;

  if (!TotalBytesOut || DescGpa == 0ULL || (DescGpa & 0xFFFULL) != 0ULL) {
    return CSM_FALSE;
  }
  Base = G7Accel2dSrvRamPage (M, DescGpa);
  if (!Base) {
    return CSM_FALSE;
  }
  for (Pg = 1u; Pg < (G7_2D_DESC_PAGE_BYTES / 4096u); ++Pg) {
    CSM_U64  Gpa = DescGpa + (CSM_U64)Pg * 4096ULL;
    if (Gpa < DescGpa || G7Accel2dSrvRamPage (M, Gpa) != Base + (CSM_SIZE)Pg * 4096u) {
      return CSM_FALSE;
    }
  }

  G7Accel2dMemBarrier ();
  CsmCopyMem (&Hdr, Base, sizeof (Hdr));
  if (Hdr.total_bytes < sizeof (G7_2D_BATCH) || Hdr.total_bytes > G7_2D_DESC_PAGE_BYTES) {
    return CSM_FALSE;
  }
  CsmCopyMem (gG7Accel2dDescSnap, Base, (CSM_SIZE)Hdr.total_bytes);
  *TotalBytesOut = Hdr.total_bytes;
  return CSM_TRUE;
}

static int
G7Accel2dGuestCopy (
  void            *Ctx,
  uint32_t        Seg,
  uint32_t        VramOrByteOff,
  const uint32_t  *Pfns,
  uint32_t        PfnCount,
  uint32_t        Width,
  uint32_t        Height,
  uint32_t        Pitch,
  void            *GpuCpuBuf,
  uint32_t        ToGpu
  )
{
  CSM_MACHINE  *M = (CSM_MACHINE *)Ctx;
  uint64_t     TotalBytes;

  if (!M || !GpuCpuBuf || Width == 0u || Height == 0u ||
      Pitch < Width * 4u || (Pitch & 3u) != 0u || Pitch > G7_2D_MAX_PITCH) {
    return -1;
  }
  TotalBytes = (uint64_t)Height * (uint64_t)Pitch;
  if (TotalBytes == 0u || TotalBytes > G7_2D_MAX_SURF_BYTES) {
    return -1;
  }

  if (Seg == G7_2D_SEG_VRAM) {
    if (!M->Vram || TotalBytes > CSM_GPA_LFB_SIZE ||
        (uint64_t)VramOrByteOff > CSM_GPA_LFB_SIZE - TotalBytes) {
      return -1;
    }
    if (ToGpu != 0u) {
      G7Accel2dMemBarrier ();
      CsmCopyMem (GpuCpuBuf, M->Vram + VramOrByteOff, (CSM_SIZE)TotalBytes);
    } else {
      CsmCopyMem (M->Vram + VramOrByteOff, GpuCpuBuf, (CSM_SIZE)TotalBytes);
      G7Accel2dMemBarrier ();
      M->Vga.Dirty = CSM_TRUE;
    }
    return 0;
  }

  if (Seg == G7_2D_SEG_APERTURE) {
    uint64_t  SpanBytes;
    uint32_t  NeedPfns;
    uint32_t  Idx;
    uint64_t  Remaining;
    uint32_t  PageOff;
    CSM_U8    *GpuPtr;

    if (!Pfns || VramOrByteOff >= 4096u || (VramOrByteOff & 3u) != 0u) {
      return -1;
    }
    SpanBytes = (uint64_t)VramOrByteOff + TotalBytes;
    NeedPfns  = (uint32_t)((SpanBytes + 4095u) >> 12);
    if (NeedPfns == 0u || NeedPfns > PfnCount || NeedPfns > G7_2D_MAX_SURF_PFNS) {
      return -1;
    }

    /* Pre-validate every guest PFN before touching guest RAM or GPU pool. */
    for (Idx = 0u; Idx < NeedPfns; ++Idx) {
      if (G7Accel2dSrvRamPage (M, (CSM_U64)Pfns[Idx] << 12) == NULL) {
        return -1;
      }
    }

    if (ToGpu != 0u) {
      G7Accel2dMemBarrier ();
    }

    Remaining = TotalBytes;
    Idx       = 0u;
    PageOff   = VramOrByteOff;
    GpuPtr    = (CSM_U8 *)GpuCpuBuf;

    while (Remaining > 0u) {
      CSM_U8    *Base = G7Accel2dSrvRamPage (M, (CSM_U64)Pfns[Idx] << 12);
      uint64_t  Chunk = 4096u - (uint64_t)PageOff;
      CSM_U8    *RunPtr;
      uint64_t  RunBytes;

      if (!Base) {
        return -1;
      }
      if (Chunk > Remaining) {
        Chunk = Remaining;
      }
      RunPtr   = Base + PageOff;
      RunBytes = Chunk;
      Idx++;
      PageOff  = 0u;

      /* Merge contiguous guest physical pages for faster bulk copy. */
      while (RunBytes < Remaining && Idx < NeedPfns) {
        CSM_U8  *Next = G7Accel2dSrvRamPage (M, (CSM_U64)Pfns[Idx] << 12);
        if (Next != RunPtr + RunBytes) {
          break;
        }
        uint64_t  Add = Remaining - RunBytes;
        if (Add > 4096u) {
          Add = 4096u;
        }
        RunBytes += Add;
        Idx++;
      }

      if (ToGpu != 0u) {
        CsmCopyMem (GpuPtr, RunPtr, (CSM_SIZE)RunBytes);
      } else {
        CsmCopyMem (RunPtr, GpuPtr, (CSM_SIZE)RunBytes);
      }
      GpuPtr    += RunBytes;
      Remaining -= RunBytes;
    }

    if (ToGpu == 0u) {
      G7Accel2dMemBarrier ();
    }
    return 0;
  }

  return -1;
}

static CSM_BOOL
G7Accel2dTryDevLock (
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
G7Accel2dService (
  CSM_MACHINE  *M
  )
{
  G7_ACCEL2D_STATE  *A;
  CSM_U32           Kind;
  CSM_U32           Seq;
  CSM_U32           SyncOp;
  CSM_U32           SyncArg;
  CSM_U64           DescGpa;
  uint32_t          Err = G7_2D_OK;
  CSM_BOOL          Fatal = CSM_FALSE;

  if (!M || CsmGetVcpuId () != 0u) {
    return;
  }
  A = &M->Vga.G7Accel2d;
  if (__atomic_load_n (&A->Status, __ATOMIC_ACQUIRE) != G7_2D_STATUS_PENDING) {
    return;
  }
#ifndef G7_HOST_ACCEL2D
  if (G7AgxAborting || !G7PresentActive ()) {
    if (!G7AgxAborting && G7PresentHost != NULL) {
      G7PresentAbort ();
    }
    if (G7Accel2dTryDevLock (M)) {
      if (__atomic_load_n (&A->Status, __ATOMIC_RELAXED) == G7_2D_STATUS_PENDING) {
        G7Accel2dSrvWriteRamStatus (M, A->PendingDescGpa ? A->PendingDescGpa : A->DescGpa,
                                    __atomic_load_n (&A->DoneSeq, __ATOMIC_RELAXED),
                                    G7_2D_STATUS_FAULT, G7_2D_ERR_GPU_FAULT);
        __atomic_store_n (&A->LastErr, G7_2D_ERR_GPU_FAULT, __ATOMIC_RELEASE);
        __atomic_store_n (&A->Status, G7_2D_STATUS_FAULT, __ATOMIC_RELEASE);
      }
      CsmDevUnlock (M);
    }
    return;
  }
#endif
  if (!G7Accel2dTryDevLock (M)) {
    return;
  }
  if (__atomic_load_n (&A->Status, __ATOMIC_RELAXED) != G7_2D_STATUS_PENDING) {
    CsmDevUnlock (M);
    return;
  }

  Kind    = A->PendingKind;
  Seq     = A->PendingSeq;
  SyncOp  = A->PendingSyncOp;
  SyncArg = A->PendingSyncArg;
  DescGpa = A->PendingDescGpa;
  __atomic_store_n (&A->Status, G7_2D_STATUS_BUSY, __ATOMIC_RELEASE);
  CsmDevUnlock (M);

  if (Kind == 1u) {
    uint32_t     TotalBytes = 0u;
    G7_2D_BATCH  BatchHdr;
    if (!G7Accel2dSnapshotDescPage (M, DescGpa, &TotalBytes)) {
      Err = G7_2D_ERR_GUEST_MEM;
    } else {
      CsmCopyMem (&BatchHdr, gG7Accel2dDescSnap, sizeof (BatchHdr));
      if (BatchHdr.seq != Seq) {
        Err = G7_2D_ERR_BATCH;
      } else {
#ifdef G7_HOST_ACCEL2D
        Err = g7_metal_2d_submit_batch (gG7Accel2dDescSnap, TotalBytes);
#else
#ifdef G7_ZEROCOPY_SCANOUT
        G7ZeroCopySyncMmioEpochs (M);
        gG7ZcBatchEpochCount = 0u;
        {
          uint32_t  Si;
          for (Si = 0u; Si < G7_ZC_MAX_PRIMARY_SLOTS; ++Si) {
            if (gG7ZcState.slots[Si].in_use) {
              uint64_t  Ep = 0u;
              if (g7_zc_primary_get_cpu_epoch (&gG7ZcState,
                                               gG7ZcState.slots[Si].surf_id,
                                               &Ep) == G7_ZC_OK) {
                G7Accel2dZcRecordEpoch (gG7ZcState.slots[Si].surf_id, Ep);
              }
            }
          }
        }
#endif
        Err = g7_agx_2d_submit_batch (gG7Accel2dDescSnap, TotalBytes);
#ifdef G7_ZEROCOPY_SCANOUT
        if (Err == G7_2D_OK) {
          uint32_t  VramDstIds[G7_ZC_MAX_PRIMARY_SLOTS];
          uint64_t  FenceSeq = 0u;
          uint32_t  DstCnt   = g7_agx_2d_get_last_vram_dsts (VramDstIds,
                                                             G7_ZC_MAX_PRIMARY_SLOTS,
                                                             &FenceSeq);
          uint32_t  Di;
          G7ZeroCopySyncMmioEpochs (M);
          if (FenceSeq != 0u) {
            for (Di = 0u; Di < DstCnt; ++Di) {
              uint64_t  StartEp = G7Accel2dZcLookupEpoch (VramDstIds[Di]);
              (void)G7ZeroCopyOnAccel2dBatchRetired (M, VramDstIds[Di],
                                                     FenceSeq, StartEp);
            }
          }
        }
#endif
#endif
      }
    }
  } else if (Kind == 2u) {
    if (SyncOp == G7_2D_SYNC_REGISTER) {
      uint32_t  TotalBytes = 0u;
      if (!G7Accel2dSnapshotDescPage (M, DescGpa, &TotalBytes)) {
        Err = G7_2D_ERR_GUEST_MEM;
      } else {
#ifdef G7_HOST_ACCEL2D
        Err = g7_metal_2d_sync (SyncOp, SyncArg, gG7Accel2dDescSnap, TotalBytes);
#else
        Err = g7_agx_2d_sync (SyncOp, SyncArg, gG7Accel2dDescSnap, TotalBytes);
#endif
      }
    } else {
#ifdef G7_HOST_ACCEL2D
      Err = g7_metal_2d_sync (SyncOp, SyncArg, NULL, 0u);
#else
      Err = g7_agx_2d_sync (SyncOp, SyncArg, NULL, 0u);
#ifdef G7_ZEROCOPY_SCANOUT
      if (Err == G7_2D_OK) {
        G7ZeroCopyOnAccel2dSyncOp (SyncOp, SyncArg);
      }
#endif
#endif
    }
  } else {
    Err = G7_2D_ERR_STATE;
  }

  G7Accel2dMemBarrier ();

  if (Err == G7_2D_ERR_GPU_FAULT || Err == G7_2D_ERR_GPU_TIMEOUT ||
      Err == G7_2D_ERR_GPU_SUBMIT ||
#ifdef G7_HOST_ACCEL2D
      g7_metal_2d_is_faulted () != 0u
#else
      g7_agx_2d_is_faulted () != 0u
#endif
      ) {
    Fatal = CSM_TRUE;
  }

  CsmDevLock (M);
  {
    CSM_U32  NewDone   = (Kind == 1u && Err == G7_2D_OK)
                         ? Seq
                         : __atomic_load_n (&A->DoneSeq, __ATOMIC_RELAXED);
    CSM_U32  NewStatus = (Fatal || __atomic_load_n (&A->Status, __ATOMIC_RELAXED) != G7_2D_STATUS_BUSY)
                         ? G7_2D_STATUS_FAULT
                         : G7_2D_STATUS_IDLE;
    /* Publish RAM-resident completion status (+0xFF00..+0xFF08) with release
     * barrier BEFORE updating BAR2 registers so lockless guest RAM polls see
     * coherent DoneSeq/Status/LastErr with zero MMIO HWMMU bails. */
    G7Accel2dSrvWriteRamStatus (M, DescGpa ? DescGpa : A->DescGpa,
                                NewDone, NewStatus, Err);
    __atomic_store_n (&A->LastErr, Err, __ATOMIC_RELEASE);
    if (Kind == 1u && Err == G7_2D_OK) {
      __atomic_store_n (&A->DoneSeq, Seq, __ATOMIC_RELEASE);
    }
    __atomic_store_n (&A->Status, NewStatus, __ATOMIC_RELEASE);
  }
  CsmDevUnlock (M);

#ifndef G7_HOST_ACCEL2D
  if (Fatal) {
    G7Accel2dFaulted = TRUE;
    g7_agx_log ("accel2d-fault", Err, Kind, Seq);
    G7PresentAbort ();
  } else if (G7PresentHost != NULL &&
             G7PresentHost->PowerSessionOpen &&
             !G7PresentHost->PowerReleased) {
    UINT64  PowerNowNs = G7PowerNowNs (G7PresentHost);
    if (PowerNowNs >= G7PresentHost->PowerLastNs &&
        PowerNowNs - G7PresentHost->PowerLastNs >= G7PowerIntervalNs (G7PresentHost)) {
      /* Refresh thermal telemetry without sleeping during sustained 2D bursts. */
      PollLegacyPower (G7PresentHost, UefiNowNs (G7PresentHost), FALSE);
    }
  }
#endif
}

#ifdef G7_HOST_ACCEL2D
static void
G7Accel2dHostInit (
  CSM_MACHINE  *M
  )
{
  uint32_t  Rc;

  if (!M) {
    return;
  }
  CsmZeroMem (&M->Vga.G7Accel2d, sizeof (M->Vga.G7Accel2d));
  Rc = g7_metal_2d_init (M, G7Accel2dGuestCopy);
  if (Rc == G7_2D_OK) {
    M->Vga.G7Accel2d.Caps = G7_2D_CAPS_CORE | G7_2D_CAP_BACKEND_METAL | G7_2D_CAP_RAM_STATUS;
    __atomic_store_n (&M->Vga.G7Accel2d.Status, G7_2D_STATUS_IDLE, __ATOMIC_RELEASE);
  } else {
    fprintf (stderr, "[G72D] init failed rc=%u (disabled)\n", Rc);
    __atomic_store_n (&M->Vga.G7Accel2d.Status, G7_2D_STATUS_DISABLED, __ATOMIC_RELEASE);
  }
}
#else
static uint32_t
G7Accel2dUefiInit (
  CSM_MACHINE  *M
  )
{
  uint32_t  Rc;

  if (!M) {
    return G7_2D_ERR_ARGUMENT;
  }
  CsmZeroMem (&M->Vga.G7Accel2d, sizeof (M->Vga.G7Accel2d));
  Rc = g7_agx_2d_open (M, G7Accel2dGuestCopy);
  if (Rc == G7_2D_OK) {
    M->Vga.G7Accel2d.Caps = G7_2D_CAPS_CORE | G7_2D_CAP_BACKEND_G15C | G7_2D_CAP_RAM_STATUS;
    __atomic_store_n (&M->Vga.G7Accel2d.Status, G7_2D_STATUS_IDLE, __ATOMIC_RELEASE);
#ifdef G7_ZEROCOPY_SCANOUT
    gG7ZcSeenVbeEpoch  = __atomic_load_n (&M->Vga.G7Accel2d.ZcVbeEpoch, __ATOMIC_ACQUIRE);
    gG7ZcSeenBar0Epoch = __atomic_load_n (&M->Vga.G7Accel2d.ZcBar0Epoch, __ATOMIC_ACQUIRE);
    if (G7ZeroCopyInit (M)) {
      g7_agx_2d_set_zc_hooks (M,
                              G7Accel2dZcCanEvictCb,
                              G7Accel2dZcOnVramResidentCb,
                              G7Accel2dZcOnVramEvictedCb);
    }
#endif
  } else {
    __atomic_store_n (&M->Vga.G7Accel2d.Status, G7_2D_STATUS_DISABLED, __ATOMIC_RELEASE);
  }
  return Rc;
}
#endif
