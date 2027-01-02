/* SPDX-License-Identifier: MIT
 * BAR2 +0x640..+0x67C register interface for Glass7 Render3D v2 ('G73D').
 *
 * Included from AuroraCsmDevices.c under #ifdef G7_RENDER3D.
 * Accessed strictly under CsmDevLock(M). Never executes GPU work under lock
 * or on an AP: doorbells and soft resets snapshot request state, publish
 * Status with release semantics, and signal the caller to kick BSP service
 * (or wake BSP from an AP via CsmWakeEvent) strictly AFTER CsmDevUnlock(M).
 */
#include "render3d_abi.h"

#ifndef G7_3D_CAP_RAM_STATUS
#define G7_3D_CAP_RAM_STATUS  (1u << 9)
#endif
#ifndef G7_3D_RAM_STATUS_OFF
#define G7_3D_RAM_STATUS_OFF  0xFF00u
#endif

static inline void
G7Render3dWriteRamStatus (
  const CSM_MACHINE  *M,
  CSM_U64            RingGpa,
  CSM_U32            DoneSeq,
  CSM_U32            Status,
  CSM_U32            LastErr
  )
{
  CSM_U64           StatusGpa;
  CSM_U64           PageBase;
  CSM_U8            *PagePtr;
  volatile CSM_U32  *Blk;

  if (!M || !M->Ram || RingGpa == 0ULL || (RingGpa & 0xFFFULL) != 0ULL) {
    return;
  }
  StatusGpa = RingGpa + (CSM_U64)G7_3D_RAM_STATUS_OFF;
  if (StatusGpa < RingGpa) {
    return;
  }
  PageBase = StatusGpa & ~0xFFFULL;
  if (PageBase < CSM_GPA_PCI_HOLE_BASE) {
    CSM_U64  LowLimit = M->FwReserveBase
                        ? M->FwReserveBase
                        : ((M->LowRamSize > CSM_FW_RESERVE_SIZE)
                           ? (M->LowRamSize - CSM_FW_RESERVE_SIZE)
                           : 0ULL);
    if (PageBase >= LowLimit || (LowLimit - PageBase) < 4096ULL) {
      return;
    }
  }
  PagePtr = CsmPhysGetRamPagePtr (M, PageBase);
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

static CSM_U32
G7Render3dRegister (
  CSM_MACHINE  *M,
  CSM_U32      Off,
  CSM_BOOL     Write,
  CSM_U32      Value,
  CSM_BOOL     *KickOut
  )
{
  G7_RENDER3D_STATE  *R      = &M->Vga.G7Render3d;
  CSM_U32            Status  = __atomic_load_n (&R->Status, __ATOMIC_ACQUIRE);

  if (KickOut) {
    *KickOut = CSM_FALSE;
  }
  if (Status == 0u) {
    return 0u;
  }

  if (!Write) {
    switch (Off) {
      case G7_3D_REG_ID:
        return G7_3D_ID;
      case G7_3D_REG_VERSION:
        return G7_3D_VERSION;
      case G7_3D_REG_CAPS:
        return R->Caps;
      case G7_3D_REG_STATUS:
        return Status;
      case G7_3D_REG_RING_GPA_LO:
        return R->RingGpaLo;
      case G7_3D_REG_RING_GPA_HI:
        return R->RingGpaHi;
      case G7_3D_REG_RING_BYTES:
        return R->RingBytes;
      case G7_3D_REG_COMPLETED_SEQ:
        return __atomic_load_n (&R->CompletedSeq, __ATOMIC_ACQUIRE);
      case G7_3D_REG_LAST_ERR:
        return __atomic_load_n (&R->LastErr, __ATOMIC_ACQUIRE);
      case G7_3D_REG_BATCH_COUNT:
        return __atomic_load_n (&R->BatchCount, __ATOMIC_ACQUIRE);
      case G7_3D_REG_DRAW_COUNT:
        return __atomic_load_n (&R->DrawCount, __ATOMIC_ACQUIRE);
      case G7_3D_REG_FAULT_COUNT:
        return __atomic_load_n (&R->FaultCount, __ATOMIC_ACQUIRE);
      case G7_3D_REG_GPU_US_LO:
        return (CSM_U32)(__atomic_load_n (&R->GpuUs, __ATOMIC_ACQUIRE) & 0xFFFFFFFFULL);
      case G7_3D_REG_GPU_US_HI:
        return (CSM_U32)(__atomic_load_n (&R->GpuUs, __ATOMIC_ACQUIRE) >> 32);
      case G7_3D_REG_DOORBELL:
      case G7_3D_REG_RESET:
      default:
        return 0u;
    }
  }

  if (Off == G7_3D_REG_RESET) {
    if (Value == G7_3D_RESET_MAGIC) {
      CSM_U64  RingGpa = ((CSM_U64)R->RingGpaHi << 32) | (CSM_U64)R->RingGpaLo;
      if (R->HardFault != 0u) {
        /* Never resurrect a terminally wedged/faulted GPU. */
        G7Render3dWriteRamStatus (M, RingGpa,
                                  __atomic_load_n (&R->CompletedSeq, __ATOMIC_RELAXED),
                                  G7_3D_STATUS_FAULT,
                                  __atomic_load_n (&R->LastErr, __ATOMIC_RELAXED));
        __atomic_store_n (&R->Status, G7_3D_STATUS_FAULT, __ATOMIC_RELEASE);
      } else if ((Status & G7_3D_STATUS_BUSY) != 0u &&
                 __atomic_load_n (&R->Pending, __ATOMIC_RELAXED) == 0u) {
        /* BSP already popped the batch and is executing unlocked; defer soft reset. */
        __atomic_store_n (&R->ResetPending, 1u, __ATOMIC_RELEASE);
        if (KickOut) {
          *KickOut = CSM_TRUE;
        }
      } else {
        /* Safe soft reset preserving monotonic lifetime telemetry counters. */
        __atomic_store_n (&R->Pending, 0u, __ATOMIC_RELEASE);
        __atomic_store_n (&R->LastErr, G7_3D_OK, __ATOMIC_RELEASE);
        __atomic_store_n (&R->ResetPending, 1u, __ATOMIC_RELEASE);
        G7Render3dWriteRamStatus (M, RingGpa,
                                  __atomic_load_n (&R->CompletedSeq, __ATOMIC_RELAXED),
                                  G7_3D_STATUS_IDLE, G7_3D_OK);
        __atomic_store_n (&R->Status, G7_3D_STATUS_IDLE, __ATOMIC_RELEASE);
        if (KickOut) {
          *KickOut = CSM_TRUE;
        }
      }
    }
    return 0u;
  }

  if (R->HardFault != 0u) {
    __atomic_store_n (&R->Status, G7_3D_STATUS_FAULT, __ATOMIC_RELEASE);
    return 0u;
  }

  if ((Status & G7_3D_STATUS_BUSY) != 0u) {
    if (Off == G7_3D_REG_DOORBELL) {
      __atomic_store_n (&R->LastErr, G7_3D_ERR_BUSY, __ATOMIC_RELEASE);
      __atomic_add_fetch (&R->FaultCount, 1u, __ATOMIC_RELEASE);
    }
    return 0u;
  }

  switch (Off) {
    case G7_3D_REG_RING_GPA_LO:
      R->RingGpaLo = Value;
      break;

    case G7_3D_REG_RING_GPA_HI:
      R->RingGpaHi = Value;
      break;

    case G7_3D_REG_RING_BYTES:
      R->RingBytes = Value;
      break;

    case G7_3D_REG_DOORBELL:
    {
      CSM_U64  RingGpa = ((CSM_U64)R->RingGpaHi << 32) | (CSM_U64)R->RingGpaLo;
      CSM_U32  Err     = G7_3D_OK;

      if (Value == 0u) {
        Err = G7_3D_ERR_ARGUMENT;
      } else if (R->RingBytes < (CSM_U32)sizeof (G7_3D_CMD_HEADER) ||
                 R->RingBytes > G7_3D_RING_MAX_BYTES) {
        Err = G7_3D_ERR_BOUNDS;
      } else if ((R->RingBytes & 7u) != 0u) {
        Err = G7_3D_ERR_ALIGNMENT;
      } else if (!g7_3d_gpa_range_valid (RingGpa, (CSM_U64)R->RingBytes)) {
        Err = G7_3D_ERR_GUEST_MEM;
      }

      if (Err != G7_3D_OK) {
        /* Recoverable soft-reject: keep engine alive (IDLE | FAULT). */
        G7Render3dWriteRamStatus (M, RingGpa,
                                  __atomic_load_n (&R->CompletedSeq, __ATOMIC_RELAXED),
                                  G7_3D_STATUS_IDLE | G7_3D_STATUS_FAULT, Err);
        __atomic_store_n (&R->LastErr, Err, __ATOMIC_RELEASE);
        __atomic_add_fetch (&R->FaultCount, 1u, __ATOMIC_RELEASE);
        __atomic_store_n (&R->Status, G7_3D_STATUS_IDLE | G7_3D_STATUS_FAULT, __ATOMIC_RELEASE);
      } else {
        R->PendingSeq       = Value;
        R->PendingRingGpa   = RingGpa;
        R->PendingRingBytes = R->RingBytes;
        /* Only pre-write BUSY into RAM[+0xFF04] when command payload does not
         * overlap the +0xFF00..+0xFF0B status trailer. */
        if (R->RingBytes <= G7_3D_RAM_STATUS_OFF) {
          G7Render3dWriteRamStatus (M, RingGpa,
                                    __atomic_load_n (&R->CompletedSeq, __ATOMIC_RELAXED),
                                    G7_3D_STATUS_BUSY,
                                    __atomic_load_n (&R->LastErr, __ATOMIC_RELAXED));
        }
        __atomic_store_n (&R->Pending, 1u, __ATOMIC_RELEASE);
        __atomic_store_n (&R->Status, G7_3D_STATUS_BUSY, __ATOMIC_RELEASE);
        if (KickOut) {
          *KickOut = CSM_TRUE;
        }
      }
      break;
    }

    default:
      break;
  }

  return 0u;
}
