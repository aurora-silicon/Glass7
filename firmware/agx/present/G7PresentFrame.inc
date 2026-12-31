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

#define G7_PRESENT_MAX_SRC_W        2048u
#define G7_PRESENT_MAX_SRC_PITCH    2048u
#define G7_PRESENT_MAX_SRC_H        1536u
#define G7_PRESENT_MAX_DST_PITCH    4096u
#define G7_PRESENT_MAX_DST_H        2304u

#define G7_PRESENT_SNAP_PIXELS      (G7_PRESENT_MAX_SRC_W * G7_PRESENT_MAX_SRC_H)
#define G7_PRESENT_SNAP_BYTES       ((UINTN)G7_PRESENT_SNAP_PIXELS * sizeof (UINT32))
#define G7_PRESENT_SNAP_ALIGN       0x4000u

#define G7_PRESENT_LOG_INTERVAL     120u
#define G7_PRESENT_VERIFY_INTERVAL  120u
#define G7_PRESENT_MAX_GUARDS       24u

#define G7_PRESENT_FNV_OFFSET       0xCBF29CE484222325ULL
#define G7_PRESENT_FNV_PRIME        0x00000100000001B3ULL

// Total completed real GPU -> GOP frame copies (visible to console telemetry).
STATIC UINT32  G7PresentedFrames = 0u;
STATIC UINT64  G7SubmitNs, G7VerifyNs, G7PanelNs;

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
  G7PresentState.Valid            = FALSE;
  G7PresentState.LastW            = 0u;
  G7PresentState.LastH            = 0u;
  G7PresentState.BorderGuardValid = FALSE;
  G7PresentState.PrevResult       = NULL;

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

// Allocate the private 12 MiB snapshot buffer at most once per firmware session.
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

// Single-pass snapshot-and-diff for one guest row.
// Every guest pixel word is loaded exactly once via relaxed atomic load so
// concurrent guest AP writes cannot cause compare-then-copy TOCTOU mismatches
// between the GPU submission buffer and the CPU reference verifier.
STATIC BOOLEAN
G7PresentSnapshotRow (
  IN OUT UINT32        *SnapRow,
  IN     CONST UINT32  *SrcRow,
  IN     UINT32        W,
  IN     BOOLEAN       ForceCopy,
  OUT    UINT32        *ChangedXOut,
  OUT    BOOLEAN       *HasRgbChangeOut
  )
{
  BOOLEAN  Dirty     = FALSE;
  BOOLEAN  HasRgb    = FALSE;
  UINT32   ChangedX  = 0u;
  BOOLEAN  Aligned64 = ((((UINTN)SrcRow | (UINTN)SnapRow) & 7u) == 0u);

  if (Aligned64) {
    CONST UINT64  *S64   = (CONST UINT64 *)SrcRow;
    UINT64        *D64   = (UINT64 *)SnapRow;
    UINT32        Pairs  = W >> 1;
    UINT32        TailX  = Pairs << 1;

    if (ForceCopy) {
      for (UINT32 I = 0u; I < Pairs; I++) {
        D64[I] = __atomic_load_n (&S64[I], __ATOMIC_RELAXED);
      }
      if ((W & 1u) != 0u) {
        SnapRow[TailX] = __atomic_load_n (&SrcRow[TailX], __ATOMIC_RELAXED);
      }
      *ChangedXOut     = 0u;
      *HasRgbChangeOut = FALSE;
      return TRUE;
    }

    for (UINT32 I = 0u; I < Pairs; I++) {
      UINT64  NewPair = __atomic_load_n (&S64[I], __ATOMIC_RELAXED);
      UINT64  OldPair = D64[I];
      if (NewPair != OldPair) {
        D64[I] = NewPair;
        if (!HasRgb) {
          UINT32  OldLo = (UINT32)OldPair;
          UINT32  NewLo = (UINT32)NewPair;
          UINT32  OldHi = (UINT32)(OldPair >> 32);
          UINT32  NewHi = (UINT32)(NewPair >> 32);
          if (((OldLo ^ NewLo) & 0x00FFFFFFu) != 0u) {
            ChangedX = I << 1;
            HasRgb   = TRUE;
          } else if (((OldHi ^ NewHi) & 0x00FFFFFFu) != 0u) {
            ChangedX = (I << 1) + 1u;
            HasRgb   = TRUE;
          } else if (!Dirty) {
            ChangedX = (OldLo != NewLo) ? (I << 1) : ((I << 1) + 1u);
          }
        }
        Dirty = TRUE;
      }
    }

    if ((W & 1u) != 0u) {
      UINT32  NewPx = __atomic_load_n (&SrcRow[TailX], __ATOMIC_RELAXED);
      UINT32  OldPx = SnapRow[TailX];
      if (NewPx != OldPx) {
        SnapRow[TailX] = NewPx;
        if (!HasRgb && (((OldPx ^ NewPx) & 0x00FFFFFFu) != 0u)) {
          ChangedX = TailX;
          HasRgb   = TRUE;
        } else if (!Dirty) {
          ChangedX = TailX;
        }
        Dirty = TRUE;
      }
    }
  } else {
    if (ForceCopy) {
      for (UINT32 X = 0u; X < W; X++) {
        SnapRow[X] = __atomic_load_n (&SrcRow[X], __ATOMIC_RELAXED);
      }
      *ChangedXOut     = 0u;
      *HasRgbChangeOut = FALSE;
      return TRUE;
    }

    for (UINT32 X = 0u; X < W; X++) {
      UINT32  NewPx = __atomic_load_n (&SrcRow[X], __ATOMIC_RELAXED);
      UINT32  OldPx = SnapRow[X];
      if (NewPx != OldPx) {
        SnapRow[X] = NewPx;
        if (!HasRgb && (((OldPx ^ NewPx) & 0x00FFFFFFu) != 0u)) {
          ChangedX = X;
          HasRgb   = TRUE;
        } else if (!Dirty) {
          ChangedX = X;
        }
        Dirty = TRUE;
      }
    }
  }

  *ChangedXOut     = ChangedX;
  *HasRgbChangeOut = HasRgb;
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

// Both rows use the same pitch and x offset. Peel the odd letterbox
// pixels, then issue full-width stores to the write-combining panel.
STATIC VOID
G7PresentCopyRow (UINT32 *Dst, CONST UINT32 *Src, UINT32 Pixels)
{
#if defined(__aarch64__) || defined(_M_ARM64)
  while (Pixels && ((UINTN)Dst & 15u)) {
    *Dst++ = *Src++;
    Pixels--;
  }
  if (!((UINTN)Src & 15u)) {
    while (Pixels >= 32u) {
      __asm__ volatile (
        "ldp q0, q1, [%0]\n\t"
        "ldp q2, q3, [%0, #32]\n\t"
        "ldp q4, q5, [%0, #64]\n\t"
        "ldp q6, q7, [%0, #96]\n\t"
        "stp q0, q1, [%1]\n\t"
        "stp q2, q3, [%1, #32]\n\t"
        "stp q4, q5, [%1, #64]\n\t"
        "stp q6, q7, [%1, #96]"
        :: "r"(Src), "r"(Dst)
        : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "memory");
      Src += 32;
      Dst += 32;
      Pixels -= 32;
    }
  }
#endif
  if (Pixels) CopyMem (Dst, Src, (UINTN)Pixels * sizeof (UINT32));
}

STATIC VOID
G7PresentCopyToGop (
  IN OUT UEFI_CSM_HOST_CTX        *Host,
  IN     CONST struct g7_present  *P,
  IN     CONST UINT32             *Result,
  IN     BOOLEAN                  NeedClear
  )
{
  UINT32  Stride       = Host->FbStride;

  if (NeedClear) {
    UINT32  RightStart  = P->dst_x + P->dst_width;
    UINT32  RightCount  = (Stride > RightStart) ? (Stride - RightStart) : 0u;
    UINT32  BottomStart = P->dst_y + P->dst_height;

    if (P->dst_y > 0u) {
      ZeroMem (Host->FbBase, (UINTN)P->dst_y * (UINTN)Stride * sizeof (UINT32));
    }
    for (UINT32 Y = 0u; Y < P->dst_height; Y++) {
      UINT32        PanelY = P->dst_y + Y;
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
    if (BottomStart < Host->GopH) {
      ZeroMem (
        Host->FbBase + (UINTN)BottomStart * (UINTN)Stride,
        (UINTN)(Host->GopH - BottomStart) * (UINTN)Stride * sizeof (UINT32)
        );
    }
  } else {
    for (UINT32 R = 0u; R < P->row_count; R++) {
      UINT32        PanelY = P->dst_y + P->first_row + R;
      UINT32        *Dst   = Host->FbBase + (UINTN)PanelY * (UINTN)Stride + P->dst_x;
      CONST UINT32  *Src   = Result + (UINTN)PanelY * (UINTN)P->dst_pitch + P->dst_x;
      G7PresentCopyRow (Dst, Src, P->dst_width);
    }
  }
  MemoryFence ();
}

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
  UINTN              SrcBytes;
  UINTN              GuestBytes;
  UINTN              DstBytes;
  BOOLEAN            WarmRestart;
  BOOLEAN            CpuRanBetween;
  BOOLEAN            ModeChanged;
  BOOLEAN            NeedFull;
  BOOLEAN            NeedClear;
  UINT32             FirstDirty;
  UINT32             EndDirty;
  BOOLEAN            HasChangedPx;
  BOOLEAN            HasRgbChange;
  UINT32             ChangedSrcX;
  UINT32             ChangedSrcY;
  UINT32             *GpuResult;
  INT32              Rc;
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
  if (!Host->FbIs30Bit || !Host->FullHeightScale ||
      (((UINTN)Pixels) & 3u) != 0u || (((UINTN)Host->FbBase) & 3u) != 0u ||
      Pitch < W || W > G7_PRESENT_MAX_SRC_W || Pitch > G7_PRESENT_MAX_SRC_PITCH ||
      H > G7_PRESENT_MAX_SRC_H ||
      Host->FbStride < Host->GopW || Host->FbStride > G7_PRESENT_MAX_DST_PITCH ||
      Host->GopH > G7_PRESENT_MAX_DST_H ||
      W > Host->GopW || H > Host->GopH) {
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
  DstBytes   = (UINTN)Host->GopH * (UINTN)Host->FbStride * sizeof (UINT32);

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

  WarmRestart   = (G7PresentState.LastStartNs != 0ULL && Host->StartNs < G7PresentState.LastStartNs);
  CpuRanBetween = (G7PresentState.Valid &&
                   (Host->LastFrameValid || Host->PresentCount != G7PresentState.LastPresentCount));
  ModeChanged   = (!G7PresentState.Valid ||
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
  NeedFull  = ModeChanged;
  NeedClear = ModeChanged;

  // Snapshot guest rows with zero compare-then-copy races and compute dirty band.
  FirstDirty   = H;
  EndDirty     = 0u;
  HasChangedPx = FALSE;
  HasRgbChange = FALSE;
  ChangedSrcX  = 0u;
  ChangedSrcY  = 0u;

  for (UINT32 Row = 0u; Row < H; Row++) {
    UINT32        *SnapRow = G7PresentState.SnapBuf + (UINTN)Row * (UINTN)W;
    CONST UINT32  *SrcRow  = (CONST UINT32 *)Pixels + (UINTN)Row * (UINTN)Pitch;
    UINT32        RowChgX  = 0u;
    BOOLEAN       RowRgb   = FALSE;

    if (G7PresentSnapshotRow (SnapRow, SrcRow, W, NeedFull, &RowChgX, &RowRgb)) {
      if (Row < FirstDirty) {
        FirstDirty = Row;
      }
      EndDirty = Row + 1u;
      if (!NeedFull && (!HasChangedPx || (!HasRgbChange && RowRgb))) {
        ChangedSrcX  = RowChgX;
        ChangedSrcY  = Row;
        HasChangedPx = TRUE;
        HasRgbChange = RowRgb;
      }
    }
  }

  if (!NeedFull && EndDirty == 0u) {
    G7PresentState.SkippedFrames++;
    return TRUE;
  }

  if (NeedFull) {
    CopyMem (&Params, &FullParams, sizeof (Params));
  } else {
    if (!g7_present_region (
           &Params,
           W, H, W, SrcBytes,
           Host->GopW, Host->GopH, Host->FbStride, DstBytes,
           FirstDirty, EndDirty) ||
        Params.src_width != W || Params.src_height != H || Params.src_pitch != W ||
        Params.dst_width == 0u || Params.dst_height == 0u ||
        Params.dst_pitch != Host->FbStride || Params.row_count == 0u ||
        Params.first_row > Params.dst_height ||
        Params.row_count > Params.dst_height - Params.first_row ||
        Params.dst_x > Host->GopW || Params.dst_width > Host->GopW - Params.dst_x ||
        Params.dst_y > Host->GopH || Params.dst_height > Host->GopH - Params.dst_y) {
      G7PresentFailAbort (Host, "region-invalid", -10, FirstDirty, EndDirty, W, H);
      return FALSE;
    }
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
  IsPartial  = (Params.row_count < Params.dst_height);
  FullVerify = (G7PresentedFrames == 0u ||
                ModeChanged ||
                (IsPartial && G7PresentState.PartialFrames == 0u) ||
                ((G7PresentedFrames + 1u) % G7_PRESENT_VERIFY_INTERVAL) == 0u);
  SampleHash = G7_PRESENT_FNV_OFFSET;
  if (!G7PresentVerifyOutput (
         Host,
         &Params,
         G7PresentState.SnapBuf,
         GpuResult,
         ModeChanged,
         FullVerify,
         HasChangedPx,
         ChangedSrcX,
         ChangedSrcY,
         &SampleHash)) {
    return FALSE;
  }

  // Proven GPU success: CPU copy verified rows to physical GOP scanout.
  UINT64 CopyStart = G7PowerNowNs (Host);
  G7PresentCopyToGop (Host, &Params, GpuResult, NeedClear);
  G7SubmitNs += VerifyStart - SubmitStart;
  G7VerifyNs += CopyStart - VerifyStart;
  G7PanelNs  += G7PowerNowNs (Host) - CopyStart;

  G7PresentedFrames++;
  if (IsPartial) {
    G7PresentState.PartialFrames++;
  }
  if (FullVerify) {
    G7PresentState.VerifiedFrames++;
  }
  G7PresentState.CopiedPixels    += (UINT64)Params.dst_width * (UINT64)Params.row_count;
  G7PresentState.LastW            = W;
  G7PresentState.LastH            = H;
  G7PresentState.LastGopW         = Host->GopW;
  G7PresentState.LastGopH         = Host->GopH;
  G7PresentState.LastFbStride     = Host->FbStride;
  G7PresentState.LastFbBase       = Host->FbBase;
  G7PresentState.Valid            = TRUE;
  G7PresentState.GpuOwnedDisplay  = TRUE;
  G7PresentState.LastStartNs      = Host->StartNs;
  G7PresentState.SpotCursor++;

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
      Params.src_width,
      Params.src_height,
      Pitch,
      Params.dst_width,
      Params.dst_height,
      Params.dst_x,
      Params.dst_y,
      Params.dst_pitch,
      Params.first_row,
      Params.row_count,
      G7PresentState.CopiedPixels,
      SampleHash
      ));
  }

  return TRUE;
}
