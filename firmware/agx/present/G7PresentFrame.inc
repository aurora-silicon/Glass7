// SPDX-License-Identifier: MIT
// Windows guest framebuffer -> AGX compute -> UEFI GOP presentation frontend.
//
// Included immediately before UefiPresentFb in AuroraCsmUefiHost.c.
// Expects an EDK2-compatible "g7_present.h" (included beforehand or found via
// the include path) and host/backend symbols:
//   int     g7_present_submit (const struct g7_present *params,
//                              const uint32_t *source, uint32_t **result);
//   BOOLEAN G7PresentReady (VOID);
//   VOID    G7PresentAbort (VOID);
//
// Design invariants:
// - BSP-only; zero hosted C headers; zero per-frame Boot Services allocations.
// - Single-read-per-word snapshot of changed guest rows into a private 16 KiB-
//   aligned buffer (no direct guest DMA, no compare-then-copy TOCTOU races).
// - Identical frames are skipped without GPU submission or GOP copy.
// - GPU never owns scanout: Result is guarded (alignment, non-overlap with GOP
//   and source buffers, border/letterbox/padding integrity) and verified against
//   an independent CPU 30-bit reference before any pixel is copied to FbBase.
// - Any GPU/output/verification error fails closed via G7PresentAbort(), resets
//   CPU shadow/geometry state (LastFrameValid, LastPresentW/H), and falls back
//   cleanly to UefiPresentFb on the same frame.

#ifndef G7_PRESENT_H
#include "g7_present.h"
#endif

#define G7_PRESENT_MAX_SRC_W        4096u
#define G7_PRESENT_MAX_SRC_PITCH    4096u
#define G7_PRESENT_MAX_SRC_H        2304u
#define G7_PRESENT_MAX_DST_PITCH    4096u
#define G7_PRESENT_MAX_DST_H        2304u

#define G7_PRESENT_SNAP_PIXELS      (G7_PRESENT_MAX_SRC_W * G7_PRESENT_MAX_SRC_H)
#define G7_PRESENT_SNAP_BYTES       ((UINTN)G7_PRESENT_SNAP_PIXELS * sizeof (UINT32))
#define G7_PRESENT_SNAP_ALIGN       0x4000u

#define G7_PRESENT_LOG_INTERVAL     120u
#define G7_PRESENT_VERIFY_INTERVAL  120u
#define G7_PRESENT_MAX_GUARDS       24u
#define G7_PRESENT_MAX_BANDS        4u
#define G7_PRESENT_BAND_GAP_ROWS    64u

#define G7_PRESENT_FNV_OFFSET       0xCBF29CE484222325ULL
#define G7_PRESENT_FNV_PRIME        0x00000100000001B3ULL

// Total completed real GPU -> GOP frame copies (visible to console telemetry).
STATIC UINT32  G7PresentedFrames = 0u;
STATIC UINT64  G7SubmitNs, G7VerifyNs, G7PanelNs;

// Optional Aura EL2 ProMotion 120 Hz display control (HV_CSM_CTL_OP_DISPLAY_*).
// Probed lazily once on the BSP via AURORA_CSM_CTL_OP_QUERY BIT7; stays a
// zero-cost no-op on older Aura builds or non-ProMotion Macs and fails closed
// to the active GOP framebuffer on any init/present/watchdog error.
#define G7_CSM_CTL_MAGIC              0x4155524143534D43ULL
#define G7_CSM_CTL_ACK                0x4155524143534D41ULL
#define G7_CSM_CTL_OP_QUERY           0ULL
#define G7_CSM_CTL_OP_DISPLAY_INIT    11ULL
#define G7_CSM_CTL_OP_DISPLAY_PRESENT 12ULL
#define G7_CSM_CTL_OP_DISPLAY_STATS   13ULL
#define G7_CSM_CTL_CAP_PROMOTION_120  (1ULL << 7)

STATIC BOOLEAN  G7PromoChecked        = FALSE;
STATIC BOOLEAN  G7PromoActive         = FALSE;
STATIC BOOLEAN  G7PromoFailed         = FALSE;
STATIC BOOLEAN  G7PromoCoalescedDirty = FALSE;
STATIC UINT64   G7PromoLastTryNs      = 0ULL;
STATIC UINT32   G7PromoW              = 0u;
STATIC UINT32   G7PromoH              = 0u;
STATIC UINT32   G7PromoHz             = 0u;

STATIC VOID
G7DisplayPromotionMaybeInit (
  VOID
  )
{
#if defined(EFI_BOOT_SERVICES_SIGNATURE) && (defined(__aarch64__) || defined(_M_ARM64))
  ARM_HVC_ARGS  Args;
  INT64         Rc;

  if (G7PromoChecked || G7PromoFailed || CsmGetVcpuId () != 0u) {
    return;
  }
  G7PromoChecked = TRUE;

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = G7_CSM_CTL_MAGIC;
  Args.Arg1 = G7_CSM_CTL_OP_QUERY;
  ArmCallHvc (&Args);
  if (Args.Arg0 != G7_CSM_CTL_ACK ||
      (Args.Arg1 & G7_CSM_CTL_CAP_PROMOTION_120) == 0ULL) {
    return;
  }

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = G7_CSM_CTL_MAGIC;
  Args.Arg1 = G7_CSM_CTL_OP_DISPLAY_INIT;
  ArmCallHvc (&Args);
  Rc = (INT64)Args.Arg1;
  if (Args.Arg0 != G7_CSM_CTL_ACK || Rc < 0) {
    G7PromoFailed = TRUE;
    DEBUG ((
      DEBUG_ERROR,
      "[G7DISP] promotion init failed ack=0x%Lx rc=%Ld diag=0x%Lx (staying on GOP)\r\n",
      Args.Arg0,
      Rc,
      Args.Arg3
      ));
    return;
  }

  G7PromoHz     = (UINT32)((Args.Arg2 >> 32) & 0xFFFFu);
  G7PromoW      = (UINT32)((Args.Arg2 >> 16) & 0xFFFFu);
  G7PromoH      = (UINT32)(Args.Arg2 & 0xFFFFu);
  G7PromoActive = TRUE;
  DEBUG ((
    DEBUG_ERROR,
    "[G7DISP] promotion active mode=%ux%u@%uHz\r\n",
    G7PromoW,
    G7PromoH,
    G7PromoHz
    ));
#endif
}

STATIC VOID
G7DisplayPromotionPresent (
  IN UEFI_CSM_HOST_CTX  *Host,
  IN BOOLEAN            LogStats
  )
{
#if defined(EFI_BOOT_SERVICES_SIGNATURE) && (defined(__aarch64__) || defined(_M_ARM64))
  ARM_HVC_ARGS  Args;
  INT64         Rc;

  if (CsmGetVcpuId () != 0u || G7PromoFailed) {
    return;
  }
  if (!G7PromoChecked) {
    G7DisplayPromotionMaybeInit ();
  }
  if (!G7PromoActive) {
    return;
  }

  __asm__ volatile ("dsb sy" ::: "memory");
  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = G7_CSM_CTL_MAGIC;
  Args.Arg1 = G7_CSM_CTL_OP_DISPLAY_PRESENT;
  Args.Arg2 = 0ULL;
  ArmCallHvc (&Args);
  Rc = (INT64)Args.Arg1;
  if (Args.Arg0 != G7_CSM_CTL_ACK || Rc < 0) {
    G7PromoFailed         = TRUE;
    G7PromoActive         = FALSE;
    G7PromoCoalescedDirty = FALSE;
    DEBUG ((
      DEBUG_ERROR,
      "[G7DISP] promotion present failed ack=0x%Lx rc=%Ld diag=0x%Lx (fallback GOP)\r\n",
      Args.Arg0,
      Rc,
      Args.Arg3
      ));
    return;
  }

  if (Rc > 0) {
    G7PromoCoalescedDirty = TRUE;
    G7PromoLastTryNs      = (Host != NULL) ? G7PowerNowNs (Host) : 0ULL;
  } else {
    G7PromoCoalescedDirty = FALSE;
  }

  if (LogStats) {
    ZeroMem (&Args, sizeof (Args));
    Args.Arg0 = G7_CSM_CTL_MAGIC;
    Args.Arg1 = G7_CSM_CTL_OP_DISPLAY_STATS;
    ArmCallHvc (&Args);
    if (Args.Arg0 == G7_CSM_CTL_ACK) {
      UINT64  Swaps  = Args.Arg1;
      UINT64  Coal   = Args.Arg2 & 0x00FFFFFFFFFFFFFFULL;
      UINT32  State  = (UINT32)(Args.Arg2 >> 56);
      UINT32  MaxUs  = (UINT32)(Args.Arg3 & 0xFFFFFFFFULL);
      UINT32  LastUs = (UINT32)(Args.Arg3 >> 32);
      DEBUG ((
        DEBUG_ERROR,
        "[G7DISP] stat swaps=%Lu coalesced=%Lu state=%u last_us=%u max_us=%u mode=%ux%u@%uHz\r\n",
        Swaps,
        Coal,
        State,
        LastUs,
        MaxUs,
        G7PromoW,
        G7PromoH,
        G7PromoHz
        ));
      if (State == 3u) {
        G7PromoFailed         = TRUE;
        G7PromoActive         = FALSE;
        G7PromoCoalescedDirty = FALSE;
      }
    }
  }
#else
  (VOID)Host;
  (VOID)LogStats;
#endif
}

STATIC VOID
G7DisplayPromotionFlushCoalesced (
  IN UEFI_CSM_HOST_CTX  *Host
  )
{
#if defined(EFI_BOOT_SERVICES_SIGNATURE) && (defined(__aarch64__) || defined(_M_ARM64))
  if (!G7PromoActive || G7PromoFailed || !G7PromoCoalescedDirty || CsmGetVcpuId () != 0u) {
    return;
  }
  if (Host != NULL && (G7PowerNowNs (Host) - G7PromoLastTryNs) < 2000000ULL) {
    return;
  }
  G7DisplayPromotionPresent (Host, FALSE);
#else
  (VOID)Host;
#endif
}

extern int g7_present_submit (
  const struct g7_present  *params,
  const UINT32             *source,
  UINT32                   **result
  );
extern BOOLEAN G7PresentReady (VOID);
extern VOID G7PresentAbort (VOID);

typedef struct {
  UINT32                *SnapBuf;
  EFI_PHYSICAL_ADDRESS  SnapRawPa;
  UINTN                 SnapPages;

  CONST UINT32          *PrevResult;
  CONST UINT32          *LastFbBase;
  UINT64                CopiedPixels;
  UINT64                LastStartNs;

  UINT32                LastW;
  UINT32                LastH;
  UINT32                LastGopW;
  UINT32                LastGopH;
  UINT32                LastFbStride;
  UINT32                LastPresentCount;

  UINT32                PartialFrames;
  UINT32                ModePartialFrames;
  UINT32                SkippedFrames;
  UINT32                VerifiedFrames;
  UINT32                SpotCursor;

  UINT32                GuardOff[G7_PRESENT_MAX_GUARDS];
  UINT32                GuardVal[G7_PRESENT_MAX_GUARDS];
  UINT32                GuardCount;
  UINT32                GuardDstX;
  UINT32                GuardDstY;
  UINT32                GuardDstW;
  UINT32                GuardDstH;
  UINT32                GuardDstPitch;

  BOOLEAN               Valid;
  BOOLEAN               Aborted;
  BOOLEAN               GpuOwnedDisplay;
  BOOLEAN               BorderGuardValid;
} G7_PRESENT_STATE;

STATIC G7_PRESENT_STATE  G7PresentState;

STATIC inline UINT64
G7PresentFnvMixU32 (
  IN UINT64  Hash,
  IN UINT32  Val
  )
{
  Hash ^= (UINT64)(Val & 0xFFu);
  Hash *= G7_PRESENT_FNV_PRIME;
  Hash ^= (UINT64)((Val >> 8) & 0xFFu);
  Hash *= G7_PRESENT_FNV_PRIME;
  Hash ^= (UINT64)((Val >> 16) & 0xFFu);
  Hash *= G7_PRESENT_FNV_PRIME;
  Hash ^= (UINT64)((Val >> 24) & 0xFFu);
  Hash *= G7_PRESENT_FNV_PRIME;
  return Hash;
}

// Independent CPU reference for XRGB8888 -> 30-bit Apple Display pixel format.
STATIC inline UINT32
G7PresentPack30Ref (
  IN UINT32  Xrgb
  )
{
  UINT32  R = (Xrgb >> 16) & 0xFFu;
  UINT32  G = (Xrgb >> 8)  & 0xFFu;
  UINT32  B = Xrgb & 0xFFu;

  return 0xC0000000u | (R << 22) | (G << 12) | (B << 2);
}

STATIC BOOLEAN
G7PresentRangesOverlap (
  IN UINTN  ABase,
  IN UINTN  ABytes,
  IN UINTN  BBase,
  IN UINTN  BBytes
  )
{
  UINTN  MaxAddr = ~(UINTN)0u;

  if (ABytes == 0u || BBytes == 0u) {
    return FALSE;
  }
  if (ABase > MaxAddr - ABytes || BBase > MaxAddr - BBytes) {
    return TRUE;
  }
  return (ABase < BBase + BBytes) && (BBase < ABase + ABytes);
}

STATIC VOID
G7PresentResetForCpuFallback (
  IN OUT UEFI_CSM_HOST_CTX  *Host,
  IN     BOOLEAN            ForceHostReset
  )
{
  G7PresentState.Valid             = FALSE;
  G7PresentState.LastW             = 0u;
  G7PresentState.LastH             = 0u;
  G7PresentState.ModePartialFrames = 0u;
  G7PresentState.BorderGuardValid  = FALSE;
  G7PresentState.PrevResult        = NULL;

  // Resetting LastPresentW/H ensures UefiPresentFb clears letterbox margins,
  // rebuilds ScaleXEnd[] for the active width, and invalidates its CPU shadow.
  if (Host != NULL && (ForceHostReset || G7PresentState.GpuOwnedDisplay)) {
    Host->LastFrameValid           = FALSE;
    Host->LastPresentW             = 0u;
    Host->LastPresentH             = 0u;
    G7PresentState.GpuOwnedDisplay = FALSE;
  }
}

STATIC VOID
G7PresentFailAbort (
  IN OUT UEFI_CSM_HOST_CTX  *Host,
  IN     CONST CHAR8        *Reason,
  IN     INT32              Rc,
  IN     UINT32             A,
  IN     UINT32             B,
  IN     UINT32             C,
  IN     UINT32             D
  )
{
  DEBUG ((
    DEBUG_ERROR,
    "[G7GPU] abort reason=%a rc=%d frames=%u a=0x%x b=0x%x c=0x%x d=0x%x\r\n",
    Reason,
    Rc,
    G7PresentedFrames,
    A,
    B,
    C,
    D
    ));
  G7PresentState.Aborted = TRUE;
  G7PresentAbort ();
  G7PresentResetForCpuFallback (Host, TRUE);
}

// Allocate the private 36 MiB snapshot buffer at most once per firmware session.
STATIC BOOLEAN
G7PresentEnsureSnapBuf (
  IN OUT UEFI_CSM_HOST_CTX  *Host
  )
{
  UINTN                 ExtraPages;
  UINTN                 TotalPages;
  EFI_PHYSICAL_ADDRESS  RawPa;
  UINT64                AlignedPa;

  if (G7PresentState.SnapBuf != NULL) {
    return TRUE;
  }
  ExtraPages = (G7_PRESENT_SNAP_ALIGN > EFI_PAGE_SIZE)
               ? ((G7_PRESENT_SNAP_ALIGN / EFI_PAGE_SIZE) - 1u)
               : 0u;
  TotalPages = EFI_SIZE_TO_PAGES (G7_PRESENT_SNAP_BYTES) + ExtraPages;
  RawPa      = 0ULL;
  if (gBS == NULL || gBS->AllocatePages == NULL ||
      EFI_ERROR (gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, TotalPages, &RawPa)) ||
      RawPa == 0ULL) {
    G7PresentFailAbort (Host, "snap-alloc", -1, (UINT32)TotalPages, 0u, 0u, 0u);
    return FALSE;
  }

  AlignedPa = ((UINT64)RawPa + (UINT64)(G7_PRESENT_SNAP_ALIGN - 1u)) &
              ~((UINT64)(G7_PRESENT_SNAP_ALIGN - 1u));
  G7PresentState.SnapRawPa = RawPa;
  G7PresentState.SnapPages = TotalPages;
  G7PresentState.SnapBuf   = (UINT32 *)(UINTN)AlignedPa;
  ZeroMem (G7PresentState.SnapBuf, G7_PRESENT_SNAP_BYTES);
  return TRUE;
}

typedef struct {
  UINT32   FirstRow;
  UINT32   EndRow;
  UINT32   MinX;
  UINT32   MaxX;
  UINT32   ChangedSrcX;
  UINT32   ChangedSrcY;
  BOOLEAN  HasChangedPx;
  BOOLEAN  HasRgbChange;
} G7_PRESENT_BAND;

// Single-pass snapshot-and-diff for one guest row.
// Every guest pixel word is loaded from SrcRow strictly once (aligned 16-byte
// NEON ldp on AArch64 or relaxed atomic scalar load on unaligned/tail words) so
// concurrent guest AP writes cannot cause compare-then-copy TOCTOU mismatches
// between the GPU submission buffer and the CPU reference verifier.
STATIC BOOLEAN
G7PresentSnapshotRow (
  IN OUT UINT32        *SnapRow,
  IN     CONST UINT32  *SrcRow,
  IN     UINT32        W,
  IN     BOOLEAN       ForceCopy,
  IN     BOOLEAN       NeedRgbSample,
  OUT    UINT32        *ChangedXOut,
  OUT    BOOLEAN       *HasRgbChangeOut,
  OUT    UINT32        *MinXOut,
  OUT    UINT32        *MaxXOut
  )
{
  BOOLEAN  Dirty    = FALSE;
  BOOLEAN  HasRgb   = FALSE;
  UINT32   ChangedX = 0u;
  UINT32   MinX     = W;
  UINT32   MaxX     = 0u;
  UINT32   X        = 0u;

  if (ForceCopy) {
#if defined(__aarch64__) || defined(_M_ARM64)
    if ((((UINTN)SrcRow | (UINTN)SnapRow) & 15u) == 0u) {
      UINT32  B128 = W >> 5;
      if (B128 > 0u) {
        CONST UINT32  *S  = SrcRow;
        UINT32        *D  = SnapRow;
        UINT32        Rem = B128;
        __asm__ volatile (
          "1:\n\t"
          "ldp q0, q1, [%[s]]\n\t"
          "ldp q2, q3, [%[s], #32]\n\t"
          "ldp q4, q5, [%[s], #64]\n\t"
          "ldp q6, q7, [%[s], #96]\n\t"
          "add %[s], %[s], #128\n\t"
          "stp q0, q1, [%[d]]\n\t"
          "stp q2, q3, [%[d], #32]\n\t"
          "stp q4, q5, [%[d], #64]\n\t"
          "stp q6, q7, [%[d], #96]\n\t"
          "add %[d], %[d], #128\n\t"
          "subs %w[rem], %w[rem], #1\n\t"
          "b.ne 1b\n\t"
          : [s] "+&r"(S), [d] "+&r"(D), [rem] "+&r"(Rem)
          :
          : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "cc", "memory"
          );
        X = B128 << 5;
      }
    }
#endif
    if (X < W && ((((UINTN)(SrcRow + X) | (UINTN)(SnapRow + X)) & 7u) == 0u)) {
      CONST UINT64  *S64  = (CONST UINT64 *)(SrcRow + X);
      UINT64        *D64  = (UINT64 *)(SnapRow + X);
      UINT32        Pairs = (W - X) >> 1;
      for (UINT32 I = 0u; I < Pairs; I++) {
        D64[I] = __atomic_load_n (&S64[I], __ATOMIC_RELAXED);
      }
      X += Pairs << 1;
    }
    for (; X < W; X++) {
      SnapRow[X] = __atomic_load_n (&SrcRow[X], __ATOMIC_RELAXED);
    }
    *ChangedXOut     = 0u;
    *HasRgbChangeOut = FALSE;
    *MinXOut         = 0u;
    *MaxXOut         = W;
    return TRUE;
  }

#if defined(__aarch64__) || defined(_M_ARM64)
  if ((((UINTN)SrcRow | (UINTN)SnapRow) & 15u) == 0u && W >= 16u) {
    UINT32        Blocks = W >> 4;
    CONST UINT32  *S     = SrcRow;
    UINT32        *D     = SnapRow;
    UINT32        CurBlk = 0u;

    while (CurBlk < Blocks && NeedRgbSample && !HasRgb) {
      UINT32  Rem  = Blocks - CurBlk;
      UINT64  Diff = 0ULL;
      UINT32  Tmp[16] __attribute__((aligned (16)));

      __asm__ volatile (
        "1:\n\t"
        "ldp q0, q1, [%[s]]\n\t"
        "ldp q2, q3, [%[s], #32]\n\t"
        "add %[s], %[s], #64\n\t"
        "ldp q4, q5, [%[d]]\n\t"
        "ldp q6, q7, [%[d], #32]\n\t"
        "add %[d], %[d], #64\n\t"
        "eor v16.16b, v0.16b, v4.16b\n\t"
        "eor v17.16b, v1.16b, v5.16b\n\t"
        "eor v18.16b, v2.16b, v6.16b\n\t"
        "eor v19.16b, v3.16b, v7.16b\n\t"
        "orr v16.16b, v16.16b, v17.16b\n\t"
        "orr v18.16b, v18.16b, v19.16b\n\t"
        "orr v16.16b, v16.16b, v18.16b\n\t"
        "umaxp v16.4s, v16.4s, v16.4s\n\t"
        "fmov %[diff], d16\n\t"
        "cbnz %[diff], 2f\n\t"
        "subs %w[rem], %w[rem], #1\n\t"
        "b.ne 1b\n\t"
        "b 3f\n\t"
        "2:\n\t"
        "stp q0, q1, [%[tmp]]\n\t"
        "stp q2, q3, [%[tmp], #32]\n\t"
        "3:\n\t"
        : [s] "+&r"(S), [d] "+&r"(D), [rem] "+&r"(Rem), [diff] "=&r"(Diff)
        : [tmp] "r"(Tmp)
        : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "cc", "memory"
        );
      if (Diff == 0ULL) {
        CurBlk = Blocks;
        break;
      }

      UINT32  HitBlk   = Blocks - Rem;
      UINT32  BaseX    = HitBlk << 4;
      UINT32  *SnapBlk = SnapRow + BaseX;
      for (UINT32 K = 0u; K < 16u; K++) {
        UINT32  NewPx = Tmp[K];
        UINT32  OldPx = SnapBlk[K];
        if (NewPx != OldPx) {
          UINT32  Px = BaseX + K;
          SnapBlk[K] = NewPx;
          if (Px < MinX) {
            MinX = Px;
          }
          if (Px + 1u > MaxX) {
            MaxX = Px + 1u;
          }
          if (!HasRgb && (((OldPx ^ NewPx) & 0x00FFFFFFu) != 0u)) {
            ChangedX = Px;
            HasRgb   = TRUE;
          } else if (!Dirty) {
            ChangedX = Px;
          }
          Dirty = TRUE;
        }
      }
      CurBlk = HitBlk + 1u;
    }

    if (CurBlk < Blocks) {
      UINT32  Rem      = Blocks - CurBlk;
      UINT32  FirstBlk = Blocks;
      UINT32  LastBlk  = 0u;
      UINT32  Idx      = CurBlk;
      UINT64  Diff     = 0ULL;

      __asm__ volatile (
        "1:\n\t"
        "ldp q0, q1, [%[s]]\n\t"
        "ldp q2, q3, [%[s], #32]\n\t"
        "add %[s], %[s], #64\n\t"
        "ldp q4, q5, [%[d]]\n\t"
        "ldp q6, q7, [%[d], #32]\n\t"
        "eor v16.16b, v0.16b, v4.16b\n\t"
        "eor v17.16b, v1.16b, v5.16b\n\t"
        "eor v18.16b, v2.16b, v6.16b\n\t"
        "eor v19.16b, v3.16b, v7.16b\n\t"
        "orr v16.16b, v16.16b, v17.16b\n\t"
        "orr v18.16b, v18.16b, v19.16b\n\t"
        "orr v16.16b, v16.16b, v18.16b\n\t"
        "umaxp v16.4s, v16.4s, v16.4s\n\t"
        "fmov %[diff], d16\n\t"
        "cbz %[diff], 2f\n\t"
        "stp q0, q1, [%[d]]\n\t"
        "stp q2, q3, [%[d], #32]\n\t"
        "cmp %w[fb], %w[blks]\n\t"
        "csel %w[fb], %w[idx], %w[fb], eq\n\t"
        "add %w[lb], %w[idx], #1\n\t"
        "2:\n\t"
        "add %[d], %[d], #64\n\t"
        "add %w[idx], %w[idx], #1\n\t"
        "subs %w[rem], %w[rem], #1\n\t"
        "b.ne 1b\n\t"
        : [s] "+&r"(S), [d] "+&r"(D), [rem] "+&r"(Rem),
          [idx] "+&r"(Idx), [fb] "+&r"(FirstBlk), [lb] "+&r"(LastBlk),
          [diff] "=&r"(Diff)
        : [blks] "r"(Blocks)
        : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "cc", "memory"
        );
      if (FirstBlk < Blocks) {
        UINT32  BMin = FirstBlk << 4;
        UINT32  BMax = LastBlk << 4;
        if (BMin < MinX) {
          MinX = BMin;
        }
        if (BMax > MaxX) {
          MaxX = BMax;
        }
        if (!Dirty) {
          ChangedX = BMin;
        }
        Dirty = TRUE;
      }
    }
    X = Blocks << 4;
  }
#endif

  if (X < W && ((((UINTN)(SrcRow + X) | (UINTN)(SnapRow + X)) & 7u) == 0u)) {
    CONST UINT64  *S64  = (CONST UINT64 *)(SrcRow + X);
    UINT64        *D64  = (UINT64 *)(SnapRow + X);
    UINT32        Pairs = (W - X) >> 1;

    for (UINT32 I = 0u; I < Pairs; I++) {
      UINT64  NewPair = __atomic_load_n (&S64[I], __ATOMIC_RELAXED);
      UINT64  OldPair = D64[I];
      if (NewPair != OldPair) {
        UINT32  OldLo = (UINT32)OldPair;
        UINT32  NewLo = (UINT32)NewPair;
        UINT32  OldHi = (UINT32)(OldPair >> 32);
        UINT32  NewHi = (UINT32)(NewPair >> 32);
        UINT32  PxLo  = X + (I << 1);
        UINT32  PxHi  = PxLo + 1u;

        D64[I] = NewPair;
        if (OldLo != NewLo) {
          if (PxLo < MinX) MinX = PxLo;
          if (PxLo + 1u > MaxX) MaxX = PxLo + 1u;
        }
        if (OldHi != NewHi) {
          if (PxHi < MinX) MinX = PxHi;
          if (PxHi + 1u > MaxX) MaxX = PxHi + 1u;
        }
        if (!HasRgb) {
          if (((OldLo ^ NewLo) & 0x00FFFFFFu) != 0u) {
            ChangedX = PxLo;
            HasRgb   = TRUE;
          } else if (((OldHi ^ NewHi) & 0x00FFFFFFu) != 0u) {
            ChangedX = PxHi;
            HasRgb   = TRUE;
          } else if (!Dirty) {
            ChangedX = (OldLo != NewLo) ? PxLo : PxHi;
          }
        }
        Dirty = TRUE;
      }
    }
    X += Pairs << 1;
  }

  for (; X < W; X++) {
    UINT32  NewPx = __atomic_load_n (&SrcRow[X], __ATOMIC_RELAXED);
    UINT32  OldPx = SnapRow[X];
    if (NewPx != OldPx) {
      SnapRow[X] = NewPx;
      if (X < MinX) {
        MinX = X;
      }
      if (X + 1u > MaxX) {
        MaxX = X + 1u;
      }
      if (!HasRgb && (((OldPx ^ NewPx) & 0x00FFFFFFu) != 0u)) {
        ChangedX = X;
        HasRgb   = TRUE;
      } else if (!Dirty) {
        ChangedX = X;
      }
      Dirty = TRUE;
    }
  }

  *ChangedXOut     = ChangedX;
  *HasRgbChangeOut = HasRgb;
  *MinXOut         = MinX;
  *MaxXOut         = MaxX;
  return Dirty;
}

STATIC VOID
G7PresentAddUniqueU32 (
  IN OUT UINT32  *Arr,
  IN OUT UINT32  *Count,
  IN     UINT32  Cap,
  IN     UINT32  Val
  )
{
  for (UINT32 I = 0u; I < *Count; I++) {
    if (Arr[I] == Val) {
      return;
    }
  }
  if (*Count < Cap) {
    Arr[*Count] = Val;
    (*Count)++;
  }
}

STATIC VOID
G7PresentAddGuard (
  IN UINT32        PanelX,
  IN UINT32        PanelY,
  IN UINT32        DstPitch,
  IN CONST UINT32  *Result
  )
{
  UINT32  Off;

  if (G7PresentState.GuardCount >= G7_PRESENT_MAX_GUARDS) {
    return;
  }
  Off = PanelY * DstPitch + PanelX;
  for (UINT32 I = 0u; I < G7PresentState.GuardCount; I++) {
    if (G7PresentState.GuardOff[I] == Off) {
      return;
    }
  }
  G7PresentState.GuardOff[G7PresentState.GuardCount] = Off;
  G7PresentState.GuardVal[G7PresentState.GuardCount] = Result[Off];
  G7PresentState.GuardCount++;
}

// Record border, letterbox, and stride-padding guard positions strictly outside
// [dst_x, dst_x + dst_width) x [dst_y, dst_y + dst_height).
STATIC VOID
G7PresentRecordBorderGuards (
  IN CONST struct g7_present  *P,
  IN UINT32                   GopW,
  IN UINT32                   GopH,
  IN CONST UINT32             *Result
  )
{
  UINT32  Rows[3];
  UINT32  RowCount = 0u;
  UINT32  Cols[3];
  UINT32  ColCount = 0u;
  UINT32  RightX   = P->dst_x + P->dst_width;
  UINT32  BottomY  = P->dst_y + P->dst_height;

  G7PresentState.GuardCount = 0u;

  G7PresentAddUniqueU32 (Rows, &RowCount, 3u, P->dst_y);
  G7PresentAddUniqueU32 (Rows, &RowCount, 3u, P->dst_y + (P->dst_height / 2u));
  G7PresentAddUniqueU32 (Rows, &RowCount, 3u, BottomY - 1u);

  for (UINT32 I = 0u; I < RowCount; I++) {
    UINT32  Py = Rows[I];
    if (P->dst_x > 0u) {
      G7PresentAddGuard (P->dst_x - 1u, Py, P->dst_pitch, Result);
      if (P->dst_x > 1u) {
        G7PresentAddGuard (0u, Py, P->dst_pitch, Result);
      }
    }
    if (RightX < GopW) {
      G7PresentAddGuard (RightX, Py, P->dst_pitch, Result);
      if (RightX + 1u < GopW) {
        G7PresentAddGuard (GopW - 1u, Py, P->dst_pitch, Result);
      }
    }
    if (P->dst_pitch > GopW) {
      G7PresentAddGuard (GopW, Py, P->dst_pitch, Result);
      if (P->dst_pitch > GopW + 1u) {
        G7PresentAddGuard (P->dst_pitch - 1u, Py, P->dst_pitch, Result);
      }
    }
  }

  G7PresentAddUniqueU32 (Cols, &ColCount, 3u, P->dst_x);
  G7PresentAddUniqueU32 (Cols, &ColCount, 3u, P->dst_x + (P->dst_width / 2u));
  G7PresentAddUniqueU32 (Cols, &ColCount, 3u, RightX - 1u);

  if (P->dst_y > 0u) {
    for (UINT32 I = 0u; I < ColCount; I++) {
      G7PresentAddGuard (Cols[I], P->dst_y - 1u, P->dst_pitch, Result);
    }
  }
  if (BottomY < GopH) {
    for (UINT32 I = 0u; I < ColCount; I++) {
      G7PresentAddGuard (Cols[I], BottomY, P->dst_pitch, Result);
    }
  }

  G7PresentState.GuardDstX        = P->dst_x;
  G7PresentState.GuardDstY        = P->dst_y;
  G7PresentState.GuardDstW        = P->dst_width;
  G7PresentState.GuardDstH        = P->dst_height;
  G7PresentState.GuardDstPitch    = P->dst_pitch;
  G7PresentState.PrevResult       = Result;
  G7PresentState.BorderGuardValid = TRUE;
}

STATIC BOOLEAN
G7PresentVerifySample (
  IN     CONST struct g7_present  *P,
  IN     CONST UINT32             *SnapBuf,
  IN     CONST UINT32             *Result,
  IN     UINT32                   DstX,
  IN     UINT32                   DstY,
  IN OUT UINT64                   *Hash,
  OUT    UINT32                   *WantOut,
  OUT    UINT32                   *GotOut
  )
{
  UINT32  SrcX = (UINT32)(((UINT64)DstX * (UINT64)P->src_width) / (UINT64)P->dst_width);
  UINT32  SrcY = (UINT32)(((UINT64)DstY * (UINT64)P->src_height) / (UINT64)P->dst_height);
  UINT32  Xrgb = SnapBuf[(UINTN)SrcY * (UINTN)P->src_pitch + SrcX];
  UINT32  Want = G7PresentPack30Ref (Xrgb);
  UINT32  Got  = Result[(UINTN)(P->dst_y + DstY) * (UINTN)P->dst_pitch + (P->dst_x + DstX)];

  *Hash = G7PresentFnvMixU32 (*Hash, Got);
  if (Got != Want) {
    *WantOut = Want;
    *GotOut  = Got;
    return FALSE;
  }
  return TRUE;
}

STATIC BOOLEAN
G7PresentVerifyOutput (
  IN OUT UEFI_CSM_HOST_CTX        *Host,
  IN     CONST struct g7_present  *P,
  IN     CONST UINT32             *SnapBuf,
  IN     CONST UINT32             *Result,
  IN     BOOLEAN                  ModeChanged,
  IN     BOOLEAN                  FullVerify,
  IN     BOOLEAN                  HasChangedPx,
  IN     UINT32                   ChangedSrcX,
  IN     UINT32                   ChangedSrcY,
  OUT    UINT64                   *SampleHashOut
  )
{
  UINT64  Hash   = G7_PRESENT_FNV_OFFSET;
  UINT32  DstW   = P->dst_width;
  UINT32  Y0     = P->first_row;
  UINT32  Rows   = P->row_count;
  UINT32  Y1     = Y0 + Rows;
  UINT32  Want   = 0u;
  UINT32  Got    = 0u;

  // 1. Check saved border/letterbox/padding guards on steady-state dispatches
  // targeting the same output surface and geometry (edge 8x8 workgroup safety).
  if (!ModeChanged &&
      G7PresentState.BorderGuardValid &&
      G7PresentState.PrevResult == Result &&
      G7PresentState.GuardDstX == P->dst_x &&
      G7PresentState.GuardDstY == P->dst_y &&
      G7PresentState.GuardDstW == P->dst_width &&
      G7PresentState.GuardDstH == P->dst_height &&
      G7PresentState.GuardDstPitch == P->dst_pitch) {
    for (UINT32 I = 0u; I < G7PresentState.GuardCount; I++) {
      UINT32  Off = G7PresentState.GuardOff[I];
      UINT32  Cur = Result[Off];
      if (Cur != G7PresentState.GuardVal[I]) {
        G7PresentFailAbort (Host, "border-guard", -2, Off, G7PresentState.GuardVal[I], Cur, I);
        return FALSE;
      }
    }
  }

  // 1b. Check untouched band-boundary rows immediately outside [Y0, Y1) on
  // steady-state partial updates (especially full-panel 1728x1117 where
  // letterbox/padding GuardCount == 0 and bottom edge 8x8 groups have OOB lanes).
  if (!ModeChanged && Rows < P->dst_height && G7PresentState.PrevResult == Result) {
    UINT32  BandCols[3];
    UINT32  BandColCount = 0u;

    G7PresentAddUniqueU32 (BandCols, &BandColCount, 3u, 0u);
    G7PresentAddUniqueU32 (BandCols, &BandColCount, 3u, DstW / 2u);
    G7PresentAddUniqueU32 (BandCols, &BandColCount, 3u, DstW - 1u);

    if (Y0 > 0u) {
      for (UINT32 I = 0u; I < BandColCount; I++) {
        if (!G7PresentVerifySample (P, SnapBuf, Result, BandCols[I], Y0 - 1u, &Hash, &Want, &Got)) {
          G7PresentFailAbort (Host, "band-guard", -14, BandCols[I], Y0 - 1u, Want, Got);
          return FALSE;
        }
      }
    }
    if (Y1 < P->dst_height) {
      for (UINT32 I = 0u; I < BandColCount; I++) {
        if (!G7PresentVerifySample (P, SnapBuf, Result, BandCols[I], Y1, &Hash, &Want, &Got)) {
          G7PresentFailAbort (Host, "band-guard", -14, BandCols[I], Y1, Want, Got);
          return FALSE;
        }
      }
    }
  }

  Hash = G7PresentFnvMixU32 (Hash, P->src_width);
  Hash = G7PresentFnvMixU32 (Hash, P->src_height);
  Hash = G7PresentFnvMixU32 (Hash, P->dst_width);
  Hash = G7PresentFnvMixU32 (Hash, P->dst_height);
  Hash = G7PresentFnvMixU32 (Hash, P->first_row);
  Hash = G7PresentFnvMixU32 (Hash, P->row_count);

  // 2. Verify active rendered pixels against independent CPU reference.
  if (FullVerify) {
    UINT32  Xs[12];
    UINT32  Ys[12];
    UINT32  Xn = 0u;
    UINT32  Yn = 0u;

    G7PresentAddUniqueU32 (Xs, &Xn, 12u, 0u);
    if (DstW > 1u) G7PresentAddUniqueU32 (Xs, &Xn, 12u, 1u);
    if (DstW > 7u) G7PresentAddUniqueU32 (Xs, &Xn, 12u, 7u);
    if (DstW > 8u) G7PresentAddUniqueU32 (Xs, &Xn, 12u, 8u);
    G7PresentAddUniqueU32 (Xs, &Xn, 12u, DstW / 4u);
    G7PresentAddUniqueU32 (Xs, &Xn, 12u, DstW / 2u);
    G7PresentAddUniqueU32 (Xs, &Xn, 12u, (DstW * 3u) / 4u);
    if (DstW > 9u) G7PresentAddUniqueU32 (Xs, &Xn, 12u, DstW - 9u);
    if (DstW > 8u) G7PresentAddUniqueU32 (Xs, &Xn, 12u, DstW - 8u);
    if (DstW > 2u) G7PresentAddUniqueU32 (Xs, &Xn, 12u, DstW - 2u);
    G7PresentAddUniqueU32 (Xs, &Xn, 12u, DstW - 1u);

    G7PresentAddUniqueU32 (Ys, &Yn, 12u, Y0);
    if (Rows > 1u) G7PresentAddUniqueU32 (Ys, &Yn, 12u, Y0 + 1u);
    if (Rows > 7u) G7PresentAddUniqueU32 (Ys, &Yn, 12u, Y0 + 7u);
    if (Rows > 8u) G7PresentAddUniqueU32 (Ys, &Yn, 12u, Y0 + 8u);
    G7PresentAddUniqueU32 (Ys, &Yn, 12u, Y0 + Rows / 4u);
    G7PresentAddUniqueU32 (Ys, &Yn, 12u, Y0 + Rows / 2u);
    G7PresentAddUniqueU32 (Ys, &Yn, 12u, Y0 + (Rows * 3u) / 4u);
    if (Rows > 9u) G7PresentAddUniqueU32 (Ys, &Yn, 12u, Y1 - 9u);
    if (Rows > 8u) G7PresentAddUniqueU32 (Ys, &Yn, 12u, Y1 - 8u);
    if (Rows > 2u) G7PresentAddUniqueU32 (Ys, &Yn, 12u, Y1 - 2u);
    G7PresentAddUniqueU32 (Ys, &Yn, 12u, Y1 - 1u);

    for (UINT32 Iy = 0u; Iy < Yn; Iy++) {
      for (UINT32 Ix = 0u; Ix < Xn; Ix++) {
        if (!G7PresentVerifySample (P, SnapBuf, Result, Xs[Ix], Ys[Iy], &Hash, &Want, &Got)) {
          G7PresentFailAbort (Host, "ref-edge", -3, Xs[Ix], Ys[Iy], Want, Got);
          return FALSE;
        }
      }
    }

    for (UINT32 Gy = 0u; Gy < 16u; Gy++) {
      UINT32  Y = Y0 + (UINT32)(((UINT64)Gy * (UINT64)Rows) / 16ULL);
      for (UINT32 Gx = 0u; Gx < 16u; Gx++) {
        UINT32  X = (UINT32)(((UINT64)Gx * (UINT64)DstW) / 16ULL);
        if (!G7PresentVerifySample (P, SnapBuf, Result, X, Y, &Hash, &Want, &Got)) {
          G7PresentFailAbort (Host, "ref-grid", -4, X, Y, Want, Got);
          return FALSE;
        }
      }
    }
  } else {
    UINT32  SpotX[4];
    UINT32  SpotY[4];
    UINT32  Cur = G7PresentState.SpotCursor;

    SpotX[0] = 0u;
    SpotY[0] = Y0;
    SpotX[1] = DstW - 1u;
    SpotY[1] = Y0;
    SpotX[2] = 0u;
    SpotY[2] = Y1 - 1u;
    SpotX[3] = DstW - 1u;
    SpotY[3] = Y1 - 1u;

    for (UINT32 I = 0u; I < 4u; I++) {
      if (!G7PresentVerifySample (P, SnapBuf, Result, SpotX[I], SpotY[I], &Hash, &Want, &Got)) {
        G7PresentFailAbort (Host, "ref-corner", -5, SpotX[I], SpotY[I], Want, Got);
        return FALSE;
      }
    }

    // Center and rotating interior point across the active band.
    if (!G7PresentVerifySample (P, SnapBuf, Result, DstW / 2u, Y0 + (Rows / 2u), &Hash, &Want, &Got)) {
      G7PresentFailAbort (Host, "ref-center", -6, DstW / 2u, Y0 + (Rows / 2u), Want, Got);
      return FALSE;
    }
    {
      UINT32  RotX = (UINT32)(((UINT64)(Cur * 257u + 13u)) % (UINT64)DstW);
      UINT32  RotY = Y0 + (UINT32)(((UINT64)(Cur * 131u + 7u)) % (UINT64)Rows);
      if (!G7PresentVerifySample (P, SnapBuf, Result, RotX, RotY, &Hash, &Want, &Got)) {
        G7PresentFailAbort (Host, "ref-spot", -7, RotX, RotY, Want, Got);
        return FALSE;
      }
    }
  }

  // Always verify the changed pixel (mapped via ceil(Src * Dst / SrcDim), which
  // is guaranteed to invert back to (ChangedSrcX, ChangedSrcY) without downscaling).
  // Catches stale/no-op GPU buffers on every non-skipped frame.
  if (HasChangedPx && ChangedSrcX < P->src_width && ChangedSrcY < P->src_height) {
    UINT32  ChgDstX = (UINT32)(((UINT64)ChangedSrcX * (UINT64)P->dst_width + (UINT64)P->src_width - 1ULL) /
                               (UINT64)P->src_width);
    UINT32  ChgDstY = (UINT32)(((UINT64)ChangedSrcY * (UINT64)P->dst_height + (UINT64)P->src_height - 1ULL) /
                               (UINT64)P->src_height);
    if (ChgDstX < P->dst_width && ChgDstY >= Y0 && ChgDstY < Y1) {
      if (!G7PresentVerifySample (P, SnapBuf, Result, ChgDstX, ChgDstY, &Hash, &Want, &Got)) {
        G7PresentFailAbort (Host, "ref-dirty", -8, ChgDstX, ChgDstY, Want, Got);
        return FALSE;
      }
    }
  }

  // Refresh border guards on mode change, first frame, or buffer switch.
  if (ModeChanged ||
      !G7PresentState.BorderGuardValid ||
      G7PresentState.PrevResult != Result ||
      G7PresentState.GuardDstX != P->dst_x ||
      G7PresentState.GuardDstY != P->dst_y ||
      G7PresentState.GuardDstW != P->dst_width ||
      G7PresentState.GuardDstH != P->dst_height ||
      G7PresentState.GuardDstPitch != P->dst_pitch) {
    G7PresentRecordBorderGuards (P, Host->GopW, Host->GopH, Result);
  }

  *SampleHashOut = Hash;
  return TRUE;
}

// Both rows use the same pitch and x offset. Peel the odd letterbox or span
// pixels, then issue aligned 128-byte/64-byte/16-byte stores to the WC panel.
STATIC VOID
G7PresentCopyRow (UINT32 *Dst, CONST UINT32 *Src, UINT32 Pixels)
{
#if defined(__aarch64__) || defined(_M_ARM64)
  while (Pixels && ((UINTN)Dst & 15u)) {
    *Dst++ = *Src++;
    Pixels--;
  }
  if (!((UINTN)Src & 15u)) {
    UINT32  B128 = Pixels >> 5;
    if (B128 > 0u) {
      __asm__ volatile (
        "1:\n\t"
        "ldp q0, q1, [%[s]]\n\t"
        "ldp q2, q3, [%[s], #32]\n\t"
        "ldp q4, q5, [%[s], #64]\n\t"
        "ldp q6, q7, [%[s], #96]\n\t"
        "add %[s], %[s], #128\n\t"
        "stp q0, q1, [%[d]]\n\t"
        "stp q2, q3, [%[d], #32]\n\t"
        "stp q4, q5, [%[d], #64]\n\t"
        "stp q6, q7, [%[d], #96]\n\t"
        "add %[d], %[d], #128\n\t"
        "subs %w[rem], %w[rem], #1\n\t"
        "b.ne 1b\n\t"
        : [s] "+&r"(Src), [d] "+&r"(Dst), [rem] "+&r"(B128)
        :
        : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "cc", "memory");
      Pixels &= 31u;
    }
    if (Pixels >= 16u) {
      __asm__ volatile (
        "ldp q0, q1, [%[s]]\n\t"
        "ldp q2, q3, [%[s], #32]\n\t"
        "stp q0, q1, [%[d]]\n\t"
        "stp q2, q3, [%[d], #32]\n\t"
        :
        : [s] "r"(Src), [d] "r"(Dst)
        : "v0", "v1", "v2", "v3", "memory");
      Src    += 16u;
      Dst    += 16u;
      Pixels -= 16u;
    }
    while (Pixels >= 4u) {
      __asm__ volatile (
        "ldr q0, [%[s]]\n\t"
        "str q0, [%[d]]\n\t"
        :
        : [s] "r"(Src), [d] "r"(Dst)
        : "v0", "memory");
      Src    += 4u;
      Dst    += 4u;
      Pixels -= 4u;
    }
    while (Pixels > 0u) {
      *Dst++ = *Src++;
      Pixels--;
    }
    return;
  }
#endif
  if (Pixels) CopyMem (Dst, Src, (UINTN)Pixels * sizeof (UINT32));
}

STATIC VOID
G7PresentCopyToGop (
  IN OUT UEFI_CSM_HOST_CTX        *Host,
  IN     CONST struct g7_present  *P,
  IN     CONST UINT32             *Result,
  IN     BOOLEAN                  NeedClear,
  IN     UINT32                   CopyX0,
  IN     UINT32                   CopyX1
  )
{
  UINT32  Stride = Host->FbStride;

  if (NeedClear) {
    UINT32  RightStart  = P->dst_x + P->dst_width;
    UINT32  RightCount  = (Stride > RightStart) ? (Stride - RightStart) : 0u;
    UINT32  BottomStart = P->dst_y + P->dst_height;

    if (P->dst_y > 0u) {
      ZeroMem (Host->FbBase, (UINTN)P->dst_y * (UINTN)Stride * sizeof (UINT32));
    }
    if (P->dst_x == 0u && RightCount == 0u && P->dst_width == Stride && P->dst_pitch == Stride) {
      UINT32        *DstBase = Host->FbBase + (UINTN)P->dst_y * (UINTN)Stride;
      CONST UINT32  *SrcBase = Result + (UINTN)P->dst_y * (UINTN)P->dst_pitch;
      G7PresentCopyRow (DstBase, SrcBase, P->dst_height * Stride);
    } else {
      for (UINT32 Y = 0u; Y < P->dst_height; Y++) {
        UINT32        PanelY  = P->dst_y + Y;
        UINT32        *DstRow = Host->FbBase + (UINTN)PanelY * (UINTN)Stride;
        CONST UINT32  *SrcRow = Result + (UINTN)PanelY * (UINTN)P->dst_pitch + P->dst_x;
        if (P->dst_x > 0u) {
          ZeroMem (DstRow, (UINTN)P->dst_x * sizeof (UINT32));
        }
        G7PresentCopyRow (DstRow + P->dst_x, SrcRow, P->dst_width);
        if (RightCount > 0u) {
          ZeroMem (DstRow + RightStart, (UINTN)RightCount * sizeof (UINT32));
        }
      }
    }
    if (BottomStart < Host->GopH) {
      ZeroMem (
        Host->FbBase + (UINTN)BottomStart * (UINTN)Stride,
        (UINTN)(Host->GopH - BottomStart) * (UINTN)Stride * sizeof (UINT32)
        );
    }
  } else {
    UINT32  SpanW = CopyX1 - CopyX0;
    if (P->dst_x == 0u && CopyX0 == 0u && SpanW == Stride && P->dst_pitch == Stride) {
      UINT32        PanelY0 = P->dst_y + P->first_row;
      UINT32        *Dst    = Host->FbBase + (UINTN)PanelY0 * (UINTN)Stride;
      CONST UINT32  *Src    = Result + (UINTN)PanelY0 * (UINTN)P->dst_pitch;
      G7PresentCopyRow (Dst, Src, P->row_count * Stride);
    } else {
      for (UINT32 R = 0u; R < P->row_count; R++) {
        UINT32        PanelY = P->dst_y + P->first_row + R;
        UINT32        *Dst   = Host->FbBase + (UINTN)PanelY * (UINTN)Stride + P->dst_x + CopyX0;
        CONST UINT32  *Src   = Result + (UINTN)PanelY * (UINTN)P->dst_pitch + P->dst_x + CopyX0;
        G7PresentCopyRow (Dst, Src, SpanW);
      }
    }
  }
  MemoryFence ();
}

#ifdef G7_ZEROCOPY_SCANOUT
#include "G7ZeroCopyScanout.inc"
#endif

// Entry hook called from UefiPresentFb:
//   if (G7PresentFrame (Host, Pixels, W, H, Pitch)) { return; }
// Returns TRUE if the frame was skipped (identical) or successfully presented
// via AGX -> verified CPU copy -> GOP. Returns FALSE to fall back to CPU
// UefiPresentFb cleanly.
STATIC BOOLEAN
G7PresentFrame (
  IN OUT UEFI_CSM_HOST_CTX  *Host,
  IN     CONST CSM_U32      *Pixels,
  IN     CSM_U32            W,
  IN     CSM_U32            H,
  IN     CSM_U32            Pitch
  )
{
  struct g7_present  FullParams;
  struct g7_present  Params;
  struct g7_present  LogParams;
  G7_PRESENT_BAND    Bands[G7_PRESENT_MAX_BANDS];
  UINT32             BandCount;
  UINTN              SrcBytes;
  UINTN              GuestBytes;
  UINTN              DstBytes;
  BOOLEAN            WarmRestart;
  BOOLEAN            CpuRanBetween;
  BOOLEAN            SnapInvalid;
  BOOLEAN            ModeChanged;
  BOOLEAN            NeedFull;
  BOOLEAN            NeedClear;
  UINT32             TotalDstRows;
  UINT64             FrameCopiedPixels;
  BOOLEAN            IsPartial;
  BOOLEAN            FullVerify;
  UINT64             SampleHash;
  CONST CHAR8        *LogTag;

  if (CsmGetVcpuId () != 0u) {
    return FALSE;
  }
  if (Host == NULL || Host->FbBase == NULL || Pixels == NULL ||
      W == 0u || H == 0u || Host->GopW == 0u || Host->GopH == 0u) {
    return FALSE;
  }

  if (G7PresentState.Aborted || !G7PresentReady ()) {
    if (G7PresentState.GpuOwnedDisplay) {
      G7PresentResetForCpuFallback (Host, FALSE);
    } else {
      G7PresentState.Valid            = FALSE;
      G7PresentState.BorderGuardValid = FALSE;
    }
    return FALSE;
  }

  // Enforce native 30-bit centered scaling, alignment, and source/dest caps.
  // Eligibility misses fall back to CPU without aborting the GPU lifecycle.
  DstBytes = (UINTN)Host->GopH * (UINTN)Host->FbStride * sizeof (UINT32);
  if (!Host->FbIs30Bit || !Host->FullHeightScale ||
      (((UINTN)Pixels) & 3u) != 0u || (((UINTN)Host->FbBase) & 3u) != 0u ||
      Pitch < W || W > G7_PRESENT_MAX_SRC_W || Pitch > G7_PRESENT_MAX_SRC_PITCH ||
      H > G7_PRESENT_MAX_SRC_H ||
      Host->FbStride < Host->GopW || Host->FbStride > G7_PRESENT_MAX_DST_PITCH ||
      Host->GopH > G7_PRESENT_MAX_DST_H ||
      W > Host->GopW || H > Host->GopH ||
      (Host->Gop != NULL && Host->Gop->Mode != NULL &&
       DstBytes > (UINTN)Host->Gop->Mode->FrameBufferSize)) {
    if (G7PresentState.GpuOwnedDisplay) {
      DEBUG ((
        DEBUG_ERROR,
        "[G7GPU] fallback-cpu src=%ux%u(p=%u) gop=%ux%u(s=%u) b30=%u fit=%u\r\n",
        W, H, Pitch, Host->GopW, Host->GopH, Host->FbStride,
        Host->FbIs30Bit ? 1u : 0u, Host->FullHeightScale ? 1u : 0u
        ));
      G7PresentResetForCpuFallback (Host, FALSE);
    } else {
      G7PresentState.Valid            = FALSE;
      G7PresentState.BorderGuardValid = FALSE;
    }
    return FALSE;
  }

  SrcBytes   = (UINTN)W * (UINTN)H * sizeof (UINT32);
  GuestBytes = (UINTN)Pitch * (UINTN)H * sizeof (UINT32);

  // Pre-validate full-frame region geometry before mutating any state.
  if (!g7_present_region (
         &FullParams,
         W, H, W, SrcBytes,
         Host->GopW, Host->GopH, Host->FbStride, DstBytes,
         0u, H) ||
      FullParams.dst_width == 0u || FullParams.dst_height == 0u ||
      FullParams.row_count != FullParams.dst_height || FullParams.first_row != 0u ||
      FullParams.dst_pitch != Host->FbStride ||
      FullParams.dst_x > Host->GopW || FullParams.dst_width > Host->GopW - FullParams.dst_x ||
      FullParams.dst_y > Host->GopH || FullParams.dst_height > Host->GopH - FullParams.dst_y) {
    if (G7PresentState.GpuOwnedDisplay) {
      DEBUG ((
        DEBUG_ERROR,
        "[G7GPU] fallback-cpu src=%ux%u(p=%u) gop=%ux%u(s=%u) b30=%u fit=%u\r\n",
        W, H, Pitch, Host->GopW, Host->GopH, Host->FbStride,
        Host->FbIs30Bit ? 1u : 0u, Host->FullHeightScale ? 1u : 0u
        ));
      G7PresentResetForCpuFallback (Host, FALSE);
    } else {
      G7PresentState.Valid            = FALSE;
      G7PresentState.BorderGuardValid = FALSE;
    }
    return FALSE;
  }

  // One-time private snapshot allocation (never per-frame).
  if (!G7PresentEnsureSnapBuf (Host)) {
    return FALSE;
  }
  if (G7PresentRangesOverlap ((UINTN)G7PresentState.SnapBuf, G7_PRESENT_SNAP_BYTES, (UINTN)Pixels, GuestBytes) ||
      G7PresentRangesOverlap ((UINTN)G7PresentState.SnapBuf, G7_PRESENT_SNAP_BYTES, (UINTN)Host->FbBase, DstBytes)) {
    G7PresentFailAbort (Host, "snap-overlap", -9, W, H, Host->GopW, Host->GopH);
    return FALSE;
  }

  WarmRestart   = (G7PresentState.LastStartNs != 0ULL && Host->StartNs != G7PresentState.LastStartNs);
  CpuRanBetween = (G7PresentState.GpuOwnedDisplay &&
                   (Host->LastFrameValid || Host->PresentCount != G7PresentState.LastPresentCount));
  SnapInvalid   = !G7PresentState.Valid;
  ModeChanged   = (G7PresentedFrames == 0u ||
                   !G7PresentState.GpuOwnedDisplay ||
                   W != G7PresentState.LastW ||
                   H != G7PresentState.LastH ||
                   Host->GopW != G7PresentState.LastGopW ||
                   Host->GopH != G7PresentState.LastGopH ||
                   Host->FbStride != G7PresentState.LastFbStride ||
                   Host->FbBase != G7PresentState.LastFbBase ||
                   W != Host->LastPresentW ||
                   H != Host->LastPresentH ||
                   WarmRestart ||
                   CpuRanBetween);
#ifdef G7_ZEROCOPY_SCANOUT
  if (Host->Machine != NULL) {
    INT32  ZcStatus;
    G7ZeroCopySyncMmioEpochs (Host->Machine);
    ZcStatus = G7ZeroCopyTryPresentFrame (Host, Host->Machine, Pixels, W, H, Pitch,
                                          0u, H, ModeChanged);
    if (ZcStatus == G7_ZC_TRY_SKIPPED) {
      G7PresentState.SkippedFrames++;
      G7DisplayPromotionFlushCoalesced (Host);
      return TRUE;
    }
    if (ZcStatus == G7_ZC_TRY_PRESENTED) {
      BOOLEAN  ZcLog = FALSE;
      G7PresentedFrames++;
      G7PresentState.VerifiedFrames++;
      G7PresentState.Valid            = FALSE;
      G7PresentState.BorderGuardValid = FALSE;
      G7PresentState.LastW            = W;
      G7PresentState.LastH            = H;
      G7PresentState.LastGopW         = Host->GopW;
      G7PresentState.LastGopH         = Host->GopH;
      G7PresentState.LastFbStride     = Host->FbStride;
      G7PresentState.LastFbBase       = Host->FbBase;
      G7PresentState.GpuOwnedDisplay  = TRUE;
      G7PresentState.LastStartNs      = Host->StartNs;
      Host->LastPresentW              = W;
      Host->LastPresentH              = H;
      Host->LastFrameValid            = FALSE;
      Host->PresentCount++;
      G7PresentState.LastPresentCount = Host->PresentCount;
      if (G7PresentedFrames == 1u || ModeChanged ||
          (G7PresentedFrames % G7_PRESENT_LOG_INTERVAL) == 0u) {
        CONST CHAR8  *ZcTag = (G7PresentedFrames == 1u) ? "first"
                              : (ModeChanged ? "mode" : "stat");
        ZcLog = TRUE;
        DEBUG ((
          DEBUG_ERROR,
          "[G7GPU] %a frames=%u partial=%u skipped=%u verified=%u src=%ux%u(p=%u) zc=1 direct_gop=%u\r\n",
          ZcTag,
          G7PresentedFrames,
          G7PresentState.PartialFrames,
          G7PresentState.SkippedFrames,
          G7PresentState.VerifiedFrames,
          W,
          H,
          Pitch,
          gG7ZcGopMapReady ? 1u : 0u
          ));
      }
      G7DisplayPromotionPresent (Host, ZcLog);
      return TRUE;
    }
    if (G7PresentState.Aborted || !G7PresentReady ()) {
      G7PresentResetForCpuFallback (Host, TRUE);
      return FALSE;
    }
  }
#endif
  NeedFull  = ModeChanged || SnapInvalid;
  NeedClear = ModeChanged;

  // Snapshot guest rows with zero compare-then-copy races and collect up to
  // G7_PRESENT_MAX_BANDS disjoint vertical dirty bands (split across clean gaps
  // >= G7_PRESENT_BAND_GAP_ROWS) plus per-band horizontal dirty extents.
  BandCount = 0u;
  if (NeedFull) {
    for (UINT32 Row = 0u; Row < H; Row++) {
      UINT32        *SnapRow = G7PresentState.SnapBuf + (UINTN)Row * (UINTN)W;
      CONST UINT32  *SrcRow  = (CONST UINT32 *)Pixels + (UINTN)Row * (UINTN)Pitch;
      UINT32        RowChgX  = 0u;
      UINT32        RowMinX  = 0u;
      UINT32        RowMaxX  = 0u;
      BOOLEAN       RowRgb   = FALSE;
      (VOID)G7PresentSnapshotRow (SnapRow, SrcRow, W, TRUE, FALSE,
                                  &RowChgX, &RowRgb, &RowMinX, &RowMaxX);
    }
    Bands[0].FirstRow     = 0u;
    Bands[0].EndRow       = H;
    Bands[0].MinX         = 0u;
    Bands[0].MaxX         = W;
    Bands[0].ChangedSrcX  = 0u;
    Bands[0].ChangedSrcY  = 0u;
    Bands[0].HasChangedPx = FALSE;
    Bands[0].HasRgbChange = FALSE;
    BandCount             = 1u;
  } else {
    for (UINT32 Row = 0u; Row < H; Row++) {
      UINT32        *SnapRow = G7PresentState.SnapBuf + (UINTN)Row * (UINTN)W;
      CONST UINT32  *SrcRow  = (CONST UINT32 *)Pixels + (UINTN)Row * (UINTN)Pitch;
      UINT32        RowChgX  = 0u;
      UINT32        RowMinX  = W;
      UINT32        RowMaxX  = 0u;
      BOOLEAN       RowRgb   = FALSE;
      BOOLEAN       StartsNewBand = (BandCount == 0u ||
                                     (BandCount < G7_PRESENT_MAX_BANDS &&
                                      Row >= Bands[BandCount - 1u].EndRow + G7_PRESENT_BAND_GAP_ROWS));
      BOOLEAN       NeedRgbSample = (StartsNewBand || !Bands[BandCount - 1u].HasRgbChange);

      if (G7PresentSnapshotRow (SnapRow, SrcRow, W, FALSE, NeedRgbSample,
                                &RowChgX, &RowRgb, &RowMinX, &RowMaxX)) {
        G7_PRESENT_BAND  *B;
        if (StartsNewBand) {
          B               = &Bands[BandCount++];
          B->FirstRow     = Row;
          B->EndRow       = Row + 1u;
          B->MinX         = RowMinX;
          B->MaxX         = RowMaxX;
          B->ChangedSrcX  = RowChgX;
          B->ChangedSrcY  = Row;
          B->HasChangedPx = TRUE;
          B->HasRgbChange = RowRgb;
        } else {
          B         = &Bands[BandCount - 1u];
          B->EndRow = Row + 1u;
          if (RowMinX < B->MinX) {
            B->MinX = RowMinX;
          }
          if (RowMaxX > B->MaxX) {
            B->MaxX = RowMaxX;
          }
          if (!B->HasChangedPx || (!B->HasRgbChange && RowRgb)) {
            B->ChangedSrcX  = RowChgX;
            B->ChangedSrcY  = Row;
            B->HasChangedPx = TRUE;
            B->HasRgbChange = RowRgb;
          }
        }
      }
    }

    if (BandCount == 0u) {
      G7PresentState.SkippedFrames++;
      G7DisplayPromotionFlushCoalesced (Host);
      return TRUE;
    }
  }

  // Pre-compute destination coverage to decide per-mode full verification.
  TotalDstRows = 0u;
  if (NeedFull) {
    TotalDstRows = FullParams.dst_height;
  } else {
    for (UINT32 Bi = 0u; Bi < BandCount; Bi++) {
      struct g7_present  CheckP;
      if (!g7_present_region (
             &CheckP,
             W, H, W, SrcBytes,
             Host->GopW, Host->GopH, Host->FbStride, DstBytes,
             Bands[Bi].FirstRow, Bands[Bi].EndRow) ||
          CheckP.src_width != W || CheckP.src_height != H || CheckP.src_pitch != W ||
          CheckP.dst_width == 0u || CheckP.dst_height == 0u ||
          CheckP.dst_pitch != Host->FbStride || CheckP.row_count == 0u ||
          CheckP.first_row > CheckP.dst_height ||
          CheckP.row_count > CheckP.dst_height - CheckP.first_row ||
          CheckP.dst_x > Host->GopW || CheckP.dst_width > Host->GopW - CheckP.dst_x ||
          CheckP.dst_y > Host->GopH || CheckP.dst_height > Host->GopH - CheckP.dst_y) {
        G7PresentFailAbort (Host, "region-invalid", -10, Bands[Bi].FirstRow, Bands[Bi].EndRow, W, H);
        return FALSE;
      }
      TotalDstRows += CheckP.row_count;
    }
  }

  IsPartial  = (TotalDstRows < FullParams.dst_height);
  FullVerify = (G7PresentedFrames == 0u ||
                ModeChanged ||
                (IsPartial && G7PresentState.ModePartialFrames == 0u) ||
                ((G7PresentedFrames + 1u) % G7_PRESENT_VERIFY_INTERVAL) == 0u);
  SampleHash        = G7_PRESENT_FNV_OFFSET;
  FrameCopiedPixels = 0ULL;
  CopyMem (&LogParams, &FullParams, sizeof (LogParams));

  for (UINT32 Bi = 0u; Bi < BandCount; Bi++) {
    CONST G7_PRESENT_BAND  *B = &Bands[Bi];
    UINT32                 *GpuResult;
    INT32                  Rc;
    UINT64                 BandHash;
    UINT32                 CopyX0;
    UINT32                 CopyX1;

    if (NeedFull) {
      CopyMem (&Params, &FullParams, sizeof (Params));
    } else {
      (VOID)g7_present_region (
              &Params,
              W, H, W, SrcBytes,
              Host->GopW, Host->GopH, Host->FbStride, DstBytes,
              B->FirstRow, B->EndRow);
    }

    // Submit frozen private snapshot (never guest VRAM) to AGX compute backend.
    GpuResult = NULL;
    UINT64 SubmitStart = G7PowerNowNs (Host);
    MemoryFence ();
    Rc = g7_present_submit (&Params, G7PresentState.SnapBuf, &GpuResult);
    if (Rc != 0) {
      G7PresentFailAbort (Host, "submit", Rc, W, H, Params.first_row, Params.row_count);
      return FALSE;
    }

    // Guard GPU output pointer: non-NULL, aligned, and disjoint from GOP and source.
    if (GpuResult == NULL || (((UINTN)GpuResult) & 3u) != 0u) {
      G7PresentFailAbort (Host, "result-ptr", -11, (UINT32)(UINTN)GpuResult, 0u, W, H);
      return FALSE;
    }
    if (G7PresentRangesOverlap ((UINTN)GpuResult, DstBytes, (UINTN)Host->FbBase, DstBytes)) {
      G7PresentFailAbort (Host, "result-aliases-gop", -12, W, H, Host->GopW, Host->GopH);
      return FALSE;
    }
    if (G7PresentRangesOverlap ((UINTN)GpuResult, DstBytes, (UINTN)G7PresentState.SnapBuf, G7_PRESENT_SNAP_BYTES) ||
        G7PresentRangesOverlap ((UINTN)GpuResult, DstBytes, (UINTN)Pixels, GuestBytes)) {
      G7PresentFailAbort (Host, "result-aliases-src", -13, W, H, Pitch, 0u);
      return FALSE;
    }
    MemoryFence ();

    // Verify output guards and independent CPU 30-bit reference before touching FbBase.
    UINT64 VerifyStart = G7PowerNowNs (Host);
    BandHash = G7_PRESENT_FNV_OFFSET;
    if (!G7PresentVerifyOutput (
           Host,
           &Params,
           G7PresentState.SnapBuf,
           GpuResult,
           ModeChanged,
           FullVerify,
           B->HasChangedPx,
           B->ChangedSrcX,
           B->ChangedSrcY,
           &BandHash)) {
      return FALSE;
    }
    SampleHash = G7PresentFnvMixU32 (SampleHash, (UINT32)BandHash);
    SampleHash = G7PresentFnvMixU32 (SampleHash, (UINT32)(BandHash >> 32));

    if (NeedClear || B->MinX >= B->MaxX || B->MaxX > W) {
      CopyX0 = 0u;
      CopyX1 = Params.dst_width;
    } else {
      CopyX0 = (UINT32)(((UINT64)B->MinX * (UINT64)Params.dst_width + (UINT64)W - 1ULL) / (UINT64)W);
      CopyX1 = (UINT32)(((UINT64)B->MaxX * (UINT64)Params.dst_width + (UINT64)W - 1ULL) / (UINT64)W);
      if (CopyX1 > Params.dst_width) {
        CopyX1 = Params.dst_width;
      }
      if (CopyX0 >= CopyX1) {
        CopyX0 = 0u;
        CopyX1 = Params.dst_width;
      }
    }

    // Proven GPU success: CPU copy verified rows/columns to physical GOP scanout.
    UINT64 CopyStart = G7PowerNowNs (Host);
    G7PresentCopyToGop (Host, &Params, GpuResult, NeedClear, CopyX0, CopyX1);
    G7SubmitNs += VerifyStart - SubmitStart;
    G7VerifyNs += CopyStart - VerifyStart;
    G7PanelNs  += G7PowerNowNs (Host) - CopyStart;

    FrameCopiedPixels += (UINT64)(CopyX1 - CopyX0) * (UINT64)Params.row_count;
    G7PresentState.SpotCursor++;
    if (Bi == 0u) {
      CopyMem (&LogParams, &Params, sizeof (LogParams));
    } else {
      LogParams.row_count = (Params.first_row + Params.row_count) - LogParams.first_row;
    }
  }

  G7PresentedFrames++;
  if (ModeChanged) {
    G7PresentState.ModePartialFrames = 0u;
  }
  if (IsPartial) {
    G7PresentState.PartialFrames++;
    G7PresentState.ModePartialFrames++;
  }
  if (FullVerify) {
    G7PresentState.VerifiedFrames++;
  }
  G7PresentState.CopiedPixels    += FrameCopiedPixels;
  G7PresentState.LastW            = W;
  G7PresentState.LastH            = H;
  G7PresentState.LastGopW         = Host->GopW;
  G7PresentState.LastGopH         = Host->GopH;
  G7PresentState.LastFbStride     = Host->FbStride;
  G7PresentState.LastFbBase       = Host->FbBase;
  G7PresentState.Valid            = TRUE;
  G7PresentState.GpuOwnedDisplay  = TRUE;
  G7PresentState.LastStartNs      = Host->StartNs;

  Host->LastPresentW              = W;
  Host->LastPresentH              = H;
  Host->LastFrameValid            = FALSE;
  Host->PresentCount++;
  G7PresentState.LastPresentCount = Host->PresentCount;

  LogTag = NULL;
  if (G7PresentedFrames == 1u) {
    LogTag = "first";
  } else if (ModeChanged) {
    LogTag = "mode";
  } else if (IsPartial && G7PresentState.PartialFrames == 1u) {
    LogTag = "partial";
  } else if ((G7PresentedFrames % G7_PRESENT_LOG_INTERVAL) == 0u) {
    LogTag = "stat";
  }
  if (LogTag != NULL) {
    DEBUG ((DEBUG_ERROR, "[G7GPU] us submit=%Lu verify=%Lu panel=%Lu\r\n",
            G7SubmitNs / 1000, G7VerifyNs / 1000, G7PanelNs / 1000));
    DEBUG ((
      DEBUG_ERROR,
      "[G7GPU] %a frames=%u partial=%u skipped=%u verified=%u src=%ux%u(p=%u) dst=%ux%u@%u,%u(s=%u) span=%u+%u px=%Lu hash=%016lx\r\n",
      LogTag,
      G7PresentedFrames,
      G7PresentState.PartialFrames,
      G7PresentState.SkippedFrames,
      G7PresentState.VerifiedFrames,
      LogParams.src_width,
      LogParams.src_height,
      Pitch,
      LogParams.dst_width,
      LogParams.dst_height,
      LogParams.dst_x,
      LogParams.dst_y,
      LogParams.dst_pitch,
      LogParams.first_row,
      LogParams.row_count,
      G7PresentState.CopiedPixels,
      SampleHash
      ));
  }

  G7DisplayPromotionPresent (Host, LogTag != NULL);
  return TRUE;
}
