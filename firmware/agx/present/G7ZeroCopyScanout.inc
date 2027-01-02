/* SPDX-License-Identifier: MIT
 * BSP-only zero-copy scanout integration glue connecting G7Accel2dService.inc
 * (64 MiB GPU-resident primary surface pool in VM_present) to G7PresentFrame.inc
 * (G15C 30-bit RGB10A2 panel conversion shader).
 *
 * Included from AuroraCsmUefiHost.c under #ifdef G7_ZEROCOPY_SCANOUT after
 * G7Accel2dService.inc and G7PresentFrame.inc helpers are declared.
 *
 * Wave 2 integration hook points (strictly BSP-only, CsmGetVcpuId() == 0):
 *   1. drivers/graphics/wddm/accel2d_abi.h:
 *        Advertise G7_2D_CAP_ZEROCOPY_SCANOUT (1u << 4) in G7_2D_REG_CAPS.
 *   2. drivers/graphics/wddm/present.inc:
 *        When (a->accel2d_caps & G7_2D_CAP_ZEROCOPY_SCANOUT) != 0, omit
 *        G7_2D_SURF_FLAG_SYNC_AFTER on Primary VRAM draws so accel2d keeps
 *        the rendered primary GPU-resident without a 7.7 MiB CPU readback.
 *   3. firmware/agx/present/g7_present.comp & g7_present_submit.{h,c}:
 *        Extend PresentParams to the 64-byte struct g7_zc_present_uniform
 *        (bytes +0x00..+0x27 identical to struct g7_present, +0x28 src_gpu_va,
 *        +0x30 dst_gpu_va, +0x38 flags, +0x3C source_epoch) and expose
 *        g7_agx_present_submit_zc(), g7_agx_2d_pin_slot(), and
 *        g7_agx_2d_wait_fence().
 *   4. firmware/agx/present/G7Accel2dService.inc:
 *        - In G7Accel2dUefiInit(): call G7ZeroCopyInit(M) after g7_agx_2d_open()
 *          succeeds to advertise G7_2D_CAP_ZEROCOPY_SCANOUT in M->Vga.G7Accel2d.Caps.
 *        - Before g7_agx_2d_submit_batch(): snapshot CPU dirty epoch via
 *          g7_zc_primary_get_cpu_epoch().
 *        - After g7_agx_2d_submit_batch() retires cleanly: call
 *          G7ZeroCopyOnAccel2dPrimaryBind() + G7ZeroCopyOnAccel2dBatchRetired()
 *          to mark the primary GPU-clean and set M->Vga.Dirty = CSM_TRUE.
 *        - In G7Accel2dService() sync path: call G7ZeroCopyOnAccel2dSyncOp().
 *   5. AuroraCsmDevices.c:
 *        - On guest CPU BAR0/LFB MMIO writes or LfbTlbMapped dirty-page traps:
 *          call G7ZeroCopyOnGuestBar0Write(M, Gpa, Bytes).
 *        - On CsmVgaSetMode() or DISPI mode/geometry BgaRegs[1..7] writes:
 *          call G7ZeroCopyOnVbeModeOrPanChange(M).
 *   6. firmware/agx/present/G7PresentFrame.inc:
 *        - Near the top of G7PresentFrame(), before G7PresentSnapshotRow():
 *          if (G7ZeroCopyTryPresentFrame(Host, Host->Machine, Pixels, W, H,
 *                                        Pitch, 0u, H, ModeChanged)) return TRUE;
 *   7. firmware/agx/host/G7AgxHost.inc:
 *        - In G7PresentAbort(): call G7ZeroCopyAbort(G7PresentHost->Machine).
 *
 * Invariants:
 *   - All coordinator state lives in static .bss (zero UEFI stack risk).
 *   - Never executes GPU work on an AP or while holding CsmDevLock(M).
 *   - Any ineligible scanout state (CPU BAR0 write, mode/stride change,
 *     DISPI pan mismatch, non-32bpp, eviction) returns FALSE cleanly so
 *     G7PresentFrame() executes the existing CPU BAR0 snapshot path.
 */

#ifndef G7_ZEROCOPY_SCANOUT_INC
#define G7_ZEROCOPY_SCANOUT_INC

#include "g7_zerocopy_present.h"

#ifndef G7_ZC_LOG_INTERVAL
#define G7_ZC_LOG_INTERVAL  120u
#endif

/* Tri-state return from G7ZeroCopyTryPresentFrame():
 *   G7_ZC_TRY_FALLBACK  (0): ineligible/error -> run G7PresentFrame CPU path.
 *   G7_ZC_TRY_PRESENTED (1): frame presented via zero-copy (direct GOP or copy).
 *   G7_ZC_TRY_SKIPPED   (2): idle frame unchanged -> 0 GPU submit, 0 panel copy. */
#define G7_ZC_TRY_FALLBACK   0
#define G7_ZC_TRY_PRESENTED  1
#define G7_ZC_TRY_SKIPPED    2

/* Backend hooks implemented in g7_agx_platform.c / g7_present_submit.c /
 * g7_2d_submit.c (or provided by offline E2E harnesses). */
extern int g7_agx_present_submit_zc (
  const struct g7_zc_present_uniform  *Uniform,
  const uint32_t                      *CpuSource,
  uint32_t                            **ResultOut
  );
extern int g7_agx_present_map_gop (
  uint64_t  PhysBase,
  uint64_t  Bytes
  );
extern int g7_agx_2d_pin_slot (
  uint32_t  SurfId,
  uint32_t  Pin
  );
extern int g7_agx_2d_wait_fence (
  uint64_t  RequiredFenceSeq,
  uint64_t  *ObservedFenceOut
  );
extern int g7_agx_2d_is_healthy (
  void
  );
extern int g7_agx_2d_get_dirty_rows (
  uint32_t  SurfId,
  uint32_t  *MinYOut,
  uint32_t  *MaxYOut,
  uint32_t  Consume
  );

/* Static .bss zero-copy coordinator state (zero stack footprint). */
static struct g7_zc_state  gG7ZcState;
static uint32_t            gG7ZcSpotCursor;
static uint8_t             gG7ZcReported;
static uint64_t            gG7ZcGopMappedBase;
static uint64_t            gG7ZcGopMappedBytes;
static uint8_t             gG7ZcGopMapAttempted;
static uint8_t             gG7ZcGopMapReady;
static uint8_t             gG7ZcLastValid;
static uint32_t            gG7ZcLastSurfId;
static uint64_t            gG7ZcLastFenceSeq;
static uint64_t            gG7ZcLastGenEpoch;
static uint32_t            gG7ZcLastDispiX;
static uint32_t            gG7ZcLastDispiY;
static uint32_t            gG7ZcLastW;
static uint32_t            gG7ZcLastH;
static uint32_t            gG7ZcLastPitchPx;
static uint64_t            gG7ZcIdleSkipped;
static uint64_t            gG7ZcDirectGopFrames;

static void
G7ZeroCopyResetIdleTracker (
  void
  )
{
  gG7ZcLastValid = 0u;
}

static int
G7ZeroCopyRangesOverlap (
  uint64_t  ABase,
  uint64_t  ABytes,
  uint64_t  BBase,
  uint64_t  BBytes
  )
{
  if (ABytes == 0u || BBytes == 0u) {
    return 0;
  }
  if (ABase > UINT64_MAX - ABytes || BBase > UINT64_MAX - BBytes) {
    return 1;
  }
  return (ABase < BBase + BBytes) && (BBase < ABase + ABytes);
}

static int
G7ZeroCopyTryMapGop (
  UEFI_CSM_HOST_CTX  *Host,
  CSM_MACHINE        *M,
  const uint32_t     *CpuPixels,
  uint64_t           CpuBytes
  )
{
  uint64_t  PhysBase;
  uint64_t  RawBytes;
  uint64_t  AlignedBytes;

  if (!Host || !Host->FbBase || Host->FbStride == 0u || Host->GopH == 0u) {
    return 0;
  }
  PhysBase     = (uint64_t)(uintptr_t)Host->FbBase;
  RawBytes     = (uint64_t)Host->FbStride * (uint64_t)Host->GopH * UINT64_C (4);
  AlignedBytes = (RawBytes + (G7_ZC_PAGE_SIZE - UINT64_C (1))) &
                 ~(G7_ZC_PAGE_SIZE - UINT64_C (1));

  if (gG7ZcGopMapReady) {
    return (PhysBase == gG7ZcGopMappedBase &&
            AlignedBytes > 0u &&
            AlignedBytes <= gG7ZcGopMappedBytes) ? 1 : 0;
  }
  if (gG7ZcGopMapAttempted) {
    return 0;
  }
  gG7ZcGopMapAttempted = 1u;

  if (PhysBase == 0u || AlignedBytes == 0u ||
      AlignedBytes > G7_ZC_PRESENT_DST_SZ ||
      (PhysBase & (G7_ZC_PAGE_SIZE - UINT64_C (1))) != 0u) {
    return 0;
  }
  if (CpuPixels != NULL && CpuBytes != 0u &&
      G7ZeroCopyRangesOverlap (PhysBase, AlignedBytes,
                               (uint64_t)(uintptr_t)CpuPixels, CpuBytes)) {
    return 0;
  }
#ifdef EFI_BOOT_SERVICES_SIGNATURE
  /* Apple Silicon Retina panels (e.g. 3456x2234 = 0x1D73C00, 3024x1964) have
   * exact FrameBufferSize = Stride * Height * 4 that is not a multiple of
   * 16 KiB, whereas /vram itself is 16 KiB page-backed by iBoot/Aura and the
   * GPU shader writes strictly within [0, RawBytes). Compare RawBytes against
   * FrameBufferSize, while g7_agx_overlap() still verifies full 16 KiB-aligned
   * AlignedBytes disjointness against UEFI RAM and AGX carveouts. */
  if (Host->Gop == NULL || Host->Gop->Mode == NULL ||
      RawBytes > (uint64_t)Host->Gop->Mode->FrameBufferSize) {
    return 0;
  }
  if (M != NULL) {
    if (M->Vram != NULL &&
        G7ZeroCopyRangesOverlap (PhysBase, AlignedBytes,
                                 (uint64_t)(uintptr_t)M->Vram, CSM_GPA_LFB_SIZE)) {
      return 0;
    }
    if (M->Ram != NULL && M->RamSize != 0u &&
        G7ZeroCopyRangesOverlap (PhysBase, AlignedBytes,
                                 (uint64_t)(uintptr_t)M->Ram, M->RamSize)) {
      return 0;
    }
  }
#else
  (void)M;
#endif

  {
    int MapRc = g7_agx_present_map_gop (PhysBase, AlignedBytes);
    if (MapRc != 0) {
#ifdef EFI_BOOT_SERVICES_SIGNATURE
      DEBUG ((DEBUG_ERROR,
              "[G7GPU] direct_gop map failed rc=%d fb=0x%Lx bytes=0x%Lx\r\n",
              MapRc,
              (UINT64)PhysBase,
              (UINT64)AlignedBytes));
#endif
      return 0;
    }
  }
  gG7ZcGopMappedBase  = PhysBase;
  gG7ZcGopMappedBytes = AlignedBytes;
  gG7ZcGopMapReady    = 1u;
  return 1;
}

/* Clear ONLY letterbox border margins around [dst_x, dst_x + dst_width) x
 * [dst_y, dst_y + dst_height) after a direct-to-GOP NeedClear frame. On
 * full-panel modes (e.g., 3456x2234 or 1728x1117 -> 3456x2234), clears 0 B. */
static void
G7ZeroCopyClearMargins (
  UEFI_CSM_HOST_CTX        *Host,
  const struct g7_present  *P
  )
{
  uint32_t  Stride      = Host->FbStride;
  uint32_t  RightStart  = P->dst_x + P->dst_width;
  uint32_t  RightCount  = (Stride > RightStart) ? (Stride - RightStart) : 0u;
  uint32_t  BottomStart = P->dst_y + P->dst_height;
  uint8_t   Cleared     = 0u;

  if (P->dst_y > 0u) {
    CsmZeroMem (Host->FbBase, (size_t)P->dst_y * (size_t)Stride * sizeof (uint32_t));
    Cleared = 1u;
  }
  if (P->dst_x > 0u || RightCount > 0u) {
    uint32_t  Y;
    for (Y = 0u; Y < P->dst_height; ++Y) {
      uint32_t  *Row = Host->FbBase + (size_t)(P->dst_y + Y) * (size_t)Stride;
      if (P->dst_x > 0u) {
        CsmZeroMem (Row, (size_t)P->dst_x * sizeof (uint32_t));
      }
      if (RightCount > 0u) {
        CsmZeroMem (Row + RightStart, (size_t)RightCount * sizeof (uint32_t));
      }
    }
    Cleared = 1u;
  }
  if (BottomStart < Host->GopH) {
    CsmZeroMem (Host->FbBase + (size_t)BottomStart * (size_t)Stride,
                (size_t)(Host->GopH - BottomStart) * (size_t)Stride * sizeof (uint32_t));
    Cleared = 1u;
  }
  if (Cleared != 0u) {
#if defined(__aarch64__) || defined(_M_ARM64)
    __asm__ volatile ("dsb sy" ::: "memory");
#else
    __atomic_thread_fence (__ATOMIC_SEQ_CST);
#endif
  }
}

/* Single-cache-line ARM64 non-snooping invalidation for O(1) spot verification
 * of sampled pool pixels (avoids full-frame readback of the 7.7 MiB primary). */
static void
G7ZeroCopyInvalidateLine (
  void        *Ctx,
  const void  *Addr
  )
{
  (void)Ctx;
#if (defined(__aarch64__) || defined(_M_ARM64)) && !defined(__APPLE__)
  uint64_t   Ctr;
  uintptr_t  Step;
  uintptr_t  Line;
  __asm__ volatile ("mrs %0, ctr_el0" : "=r"(Ctr));
  Step = (uintptr_t)4u << ((Ctr >> 16) & 15u);
  Line = (uintptr_t)Addr & ~(Step - 1u);
  __asm__ volatile ("dc ivac, %0\n\tdsb sy" :: "r"(Line) : "memory");
#else
  (void)Addr;
#endif
}

static int
G7ZeroCopyOpIsHealthy (
  void  *Ctx
  )
{
  (void)Ctx;
  if (!G7PresentReady ()) {
    return 0;
  }
  return g7_agx_2d_is_healthy () != 0 ? 1 : 0;
}

static int
G7ZeroCopyOpPinSlot (
  void      *Ctx,
  uint32_t  SurfId,
  uint32_t  Pin
  )
{
  (void)Ctx;
  return g7_agx_2d_pin_slot (SurfId, Pin);
}

static int
G7ZeroCopyOpWaitFence (
  void      *Ctx,
  uint64_t  RequiredFenceSeq,
  uint64_t  *ObservedFenceOut
  )
{
  (void)Ctx;
  return g7_agx_2d_wait_fence (RequiredFenceSeq, ObservedFenceOut);
}

static int
G7ZeroCopyOpSubmitGpu (
  void                                *Ctx,
  const struct g7_zc_present_uniform  *Uniform,
  const uint32_t                      *CpuSource,
  uint32_t                            **ResultOut
  )
{
  (void)Ctx;
  return g7_agx_present_submit_zc (Uniform, CpuSource, ResultOut);
}

static const struct g7_zc_present_ops  gG7ZcOps = {
  NULL,
  G7ZeroCopyOpIsHealthy,
  G7ZeroCopyOpPinSlot,
  G7ZeroCopyOpWaitFence,
  G7ZeroCopyOpSubmitGpu
};

/* Initialize zero-copy scanout coordinator after G7Accel2dUefiInit() opens
 * accel2d on VM_present, and advertise G7_2D_CAP_ZEROCOPY_SCANOUT in BAR2
 * +0x614 (G7_2D_REG_CAPS). Strictly BSP-only. */
static CSM_BOOL
G7ZeroCopyInit (
  CSM_MACHINE  *M
  )
{
  if (!M || CsmGetVcpuId () != 0u) {
    return CSM_FALSE;
  }
  if (g7_zc_init (&gG7ZcState, 1u) != G7_ZC_OK) {
    return CSM_FALSE;
  }
  gG7ZcSpotCursor      = 0u;
  gG7ZcReported        = 0u;
  gG7ZcGopMappedBase   = 0u;
  gG7ZcGopMappedBytes  = 0u;
  gG7ZcGopMapAttempted = 0u;
  gG7ZcGopMapReady     = 0u;
  gG7ZcIdleSkipped     = 0u;
  gG7ZcDirectGopFrames = 0u;
  G7ZeroCopyResetIdleTracker ();

  CsmDevLock (M);
  if (__atomic_load_n (&M->Vga.G7Accel2d.Status, __ATOMIC_ACQUIRE) == G7_2D_STATUS_IDLE) {
    M->Vga.G7Accel2d.Caps |= G7_2D_CAP_ZEROCOPY_SCANOUT;
  }
  CsmDevUnlock (M);
  return CSM_TRUE;
}

/* Hook for guest CPU writes to BAR0 / LFB (both MMIO and LfbTlbMapped dirty
 * traps). Safe from any vCPU when called under CsmDevLock or atomic dirty
 * path; immediately forces the next Present onto the CPU BAR0 snapshot path. */
static void
G7ZeroCopyOnGuestBar0Write (
  CSM_MACHINE  *M,
  uint64_t     Gpa,
  uint64_t     Bytes
  )
{
  (void)M;
  if (!gG7ZcState.initialized) {
    return;
  }
  G7ZeroCopyResetIdleTracker ();
  (void)g7_zc_primary_mark_cpu_dirty (&gG7ZcState, Gpa, Bytes);
}

/* Hook for VBE mode switch, Bpp change, planar VGA switch, or DISPI
 * mode/geometry register writes (BgaRegs[1..7]). Forces epoch advance on all
 * bound slots; DISPI pan writes (BgaRegs[8..9]) are resolved per-frame against
 * bound primary offsets without invalidating slots. */
static void
G7ZeroCopyOnVbeModeOrPanChange (
  CSM_MACHINE  *M
  )
{
  (void)M;
  if (!gG7ZcState.initialized) {
    return;
  }
  G7ZeroCopyResetIdleTracker ();
  (void)g7_zc_primary_mark_cpu_dirty (&gG7ZcState, 0u, 0u);
}

/* Hook invoked from accel2d when a G7_2D_SEG_VRAM primary surface becomes
 * resident in the 64 MiB GPU pool. */
static int
G7ZeroCopyOnAccel2dPrimaryBind (
  const struct g7_zc_primary_bind_desc  *Desc
  )
{
  if (CsmGetVcpuId () != 0u || !gG7ZcState.initialized) {
    return G7_ZC_ERR_STATE;
  }
  return g7_zc_primary_bind (&gG7ZcState, Desc);
}

/* Hook invoked from G7Accel2dService() immediately after g7_agx_2d_submit_batch()
 * retires a batch targeting Primary VRAM on q_cp (WITHOUT CPU readback).
 * Promotes the primary slot to GPU-clean and wakes scanout (M->Vga.Dirty). */
static int
G7ZeroCopyOnAccel2dBatchRetired (
  CSM_MACHINE  *M,
  uint32_t     PrimarySurfId,
  uint64_t     FenceSeq,
  uint64_t     BatchStartCpuEpoch
  )
{
  int  Rc;

  if (!M || CsmGetVcpuId () != 0u || !gG7ZcState.initialized) {
    return G7_ZC_ERR_STATE;
  }
  Rc = g7_zc_primary_mark_gpu_clean (&gG7ZcState, PrimarySurfId,
                                     FenceSeq, BatchStartCpuEpoch);
  if (Rc == G7_ZC_OK) {
    M->Vga.Dirty = CSM_TRUE;
#ifdef G7_DISP_REG_BASE
    __atomic_store_n (&M->Vga.DispFlipPending, 1u, __ATOMIC_RELEASE);
#endif
  }
  return Rc;
}

/* Hook invoked from G7Accel2dService() when the guest issues BAR2 SYNC_OP. */
static void
G7ZeroCopyOnAccel2dSyncOp (
  uint32_t  SyncOp,
  uint32_t  SyncArg
  )
{
  if (CsmGetVcpuId () != 0u || !gG7ZcState.initialized) {
    return;
  }
  if (SyncOp == G7_2D_SYNC_FROM_CPU) {
    G7ZeroCopyResetIdleTracker ();
    if (SyncArg != 0u) {
      (void)g7_zc_primary_mark_surf_cpu_dirty (&gG7ZcState, SyncArg);
    } else {
      (void)g7_zc_primary_mark_cpu_dirty (&gG7ZcState, 0u, 0u);
    }
  } else if (SyncOp == G7_2D_SYNC_UNREGISTER) {
    if (SyncArg == gG7ZcLastSurfId) {
      G7ZeroCopyResetIdleTracker ();
    }
    (void)g7_zc_primary_evict_notify (&gG7ZcState, SyncArg);
  }
}

/* Queried by g7_2d_submit.c's evict_one_lru() before selecting a victim. */
static CSM_BOOL
G7ZeroCopyCanEvictSlot (
  uint32_t  SurfId
  )
{
  if (!gG7ZcState.initialized) {
    return CSM_TRUE;
  }
  return g7_zc_primary_can_evict (&gG7ZcState, SurfId) != 0 ? CSM_TRUE : CSM_FALSE;
}

static int
G7ZeroCopyOnSlotEvicted (
  uint32_t  SurfId
  )
{
  if (!gG7ZcState.initialized) {
    return G7_ZC_OK;
  }
  if (SurfId == gG7ZcLastSurfId) {
    G7ZeroCopyResetIdleTracker ();
  }
  return g7_zc_primary_evict_notify (&gG7ZcState, SurfId);
}

/* Called from G7PresentFrame() BEFORE CPU BAR0 snapshotting (G7PresentSnapshotRow).
 *
 * Returns:
 *   G7_ZC_TRY_SKIPPED   (2): identical primary slot & fence with !NeedClear ->
 *                            0 GPU submit, 0 panel copy (caller increments
 *                            SkippedFrames without incrementing PresentedFrames).
 *   G7_ZC_TRY_PRESENTED (1): frame converted directly from accel2d's
 *                            GPU-resident primary slot (directly into Host->FbBase
 *                            when G7_ZC_PRESENT_GOP_DST_VA is mapped, or copied
 *                            from G7_ZC_PRESENT_DST_VA fallback) and spot-verified.
 *                            Caller increments Host->PresentCount once.
 *   G7_ZC_TRY_FALLBACK  (0): fall back seamlessly to G7PresentFrame()'s CPU BAR0
 *                            snapshot path. */
static int
G7ZeroCopyTryPresentFrame (
  UEFI_CSM_HOST_CTX  *Host,
  CSM_MACHINE        *M,
  const uint32_t     *CpuPixels,
  uint32_t           W,
  uint32_t           H,
  uint32_t           PitchPx,
  uint32_t           FirstRow,
  uint32_t           EndRow,
  CSM_BOOL           NeedClear
  )
{
  struct g7_zc_present_request  Req;
  struct g7_zc_present_outcome  Out;
  struct g7_zc_resolved_source  Probe;
  uint32_t                      BadX = 0u, BadY = 0u, Want = 0u, Got = 0u;
  uint32_t                      DirtyFirst = FirstRow;
  uint32_t                      DirtyEnd   = EndRow;
  int                           UseDirectGop;
  int                           SamePrimaryView;
  int                           Rc;

  if (!Host || !M || CsmGetVcpuId () != 0u ||
      !gG7ZcState.initialized || !gG7ZcState.enabled || gG7ZcState.faulted) {
    G7ZeroCopyResetIdleTracker ();
    return G7_ZC_TRY_FALLBACK;
  }
  if (!G7PresentReady () || !Host->FbBase || !Host->FbIs30Bit || !Host->FullHeightScale) {
    G7ZeroCopyResetIdleTracker ();
    return G7_ZC_TRY_FALLBACK;
  }
  if (W == 0u || H == 0u || PitchPx < W ||
      W > G7_ZC_MAX_SRC_WIDTH || H > G7_ZC_MAX_SRC_HEIGHT ||
      PitchPx > G7_ZC_MAX_SRC_PITCH_PX) {
    G7ZeroCopyResetIdleTracker ();
    return G7_ZC_TRY_FALLBACK;
  }

  /* Populate scanout query directly from live VBE/DISPI (and BAR2 primary pitch/offset) registers. */
  CsmZeroMem (&Req, sizeof (Req));
  Req.query.primary_gpa        = CSM_GPA_LFB_BASE;
  Req.query.width              = W;
  Req.query.height             = H;
  Req.query.pitch_bytes        = PitchPx * 4u;
  Req.query.format             = G7_ZC_FMT_ANY_32BPP_BGRX;
  Req.query.bpp                = M->Vga.Bpp;
  Req.query.vbe_enabled        = M->Vga.VbeEnabled ? 1u : 0u;
  Req.query.dispi_x_offset     = (uint32_t)M->Vga.BgaRegs[8];
  Req.query.dispi_y_offset     = (uint32_t)M->Vga.BgaRegs[9];
#ifdef G7_DISP_REG_BASE
  Req.query.virt_width         = (M->Vga.DispPriPitch != 0u)
                                 ? PitchPx
                                 : ((M->Vga.BgaRegs[6] >= W) ? (uint32_t)M->Vga.BgaRegs[6] : PitchPx);
  Req.query.explicit_byte_off  = (Req.query.dispi_x_offset == 0u && Req.query.dispi_y_offset == 0u)
                                 ? M->Vga.DispPriOffset : 0u;
#else
  Req.query.virt_width         = (M->Vga.BgaRegs[6] >= W) ? (uint32_t)M->Vga.BgaRegs[6] : PitchPx;
  Req.query.explicit_byte_off  = 0u;
#endif
  Req.query.expected_gen_epoch = 0u;

  /* Fast side-effect-free eligibility probe: if ineligible (CPU dirty, mode
   * switch, DISPI pan mismatch), let G7PresentFrame run its existing diff/band
   * CPU snapshot path without duplicating a full-frame CPU submit here. */
  if (g7_zc_resolve_source (&gG7ZcState, &Req.query, &Probe) != G7_ZC_OK ||
      Probe.eligible == 0u) {
    if (Probe.reason < G7_ZC_SRC_REASON_COUNT) {
      gG7ZcState.stats.reason_counts[Probe.reason]++;
    }
    gG7ZcState.stats.cpu_fallback_frames++;
    G7ZeroCopyResetIdleTracker ();
    return G7_ZC_TRY_FALLBACK;
  }

  SamePrimaryView = (!NeedClear &&
                     gG7ZcLastValid != 0u &&
                     Probe.surf_id == gG7ZcLastSurfId &&
                     Req.query.dispi_x_offset == gG7ZcLastDispiX &&
                     Req.query.dispi_y_offset == gG7ZcLastDispiY &&
                     W == gG7ZcLastW &&
                     H == gG7ZcLastH &&
                     PitchPx == gG7ZcLastPitchPx);

  /* Idle-frame skip: exact same primary slot, fence, generation, pan, and
   * geometry with !NeedClear -> 0 GPU submit, 0 panel copy. */
  if (SamePrimaryView &&
      Probe.gpu_fence_seq == gG7ZcLastFenceSeq &&
      Probe.gpu_gen_epoch == gG7ZcLastGenEpoch) {
    gG7ZcIdleSkipped++;
    return G7_ZC_TRY_SKIPPED;
  }

  /* Forward Accel2D accumulated vertical dirty rows [MinY, MaxY) on in-place
   * updates to the same primary surface (peek without consuming until submit
   * succeeds so errors never drop dirty rows). */
  if (SamePrimaryView && FirstRow == 0u && EndRow == H) {
    uint32_t  AccMinY = 0u;
    uint32_t  AccMaxY = 0u;
    if (g7_agx_2d_get_dirty_rows (Probe.surf_id, &AccMinY, &AccMaxY, 0u) == 0 &&
        AccMinY < AccMaxY && AccMaxY <= H) {
      DirtyFirst = AccMinY;
      DirtyEnd   = AccMaxY;
    }
  }

  UseDirectGop = G7ZeroCopyTryMapGop (Host, M, CpuPixels,
                                      (uint64_t)H * (uint64_t)PitchPx * UINT64_C (4));

  Req.panel_w         = Host->GopW;
  Req.panel_h         = Host->GopH;
  Req.panel_stride_px = Host->FbStride;
  Req.dst_bytes       = (size_t)Host->GopH * (size_t)Host->FbStride * sizeof (uint32_t);
  Req.dirty_first_row = DirtyFirst;
  Req.dirty_end_row   = DirtyEnd;
  Req.cpu_source      = CpuPixels;
  Req.cpu_pitch_px    = PitchPx;
  Req.cpu_src_bytes   = (size_t)H * (size_t)PitchPx * sizeof (uint32_t);
  Req.dst_gpu_va      = UseDirectGop ? G7_ZC_PRESENT_GOP_DST_VA : G7_ZC_PRESENT_DST_VA;

  Rc = g7_zc_present_submit_frame (&gG7ZcState, &gG7ZcOps, &Req, &Out);
  if (Rc == G7_ZC_ERR_SUBMIT) {
    G7ZeroCopyResetIdleTracker ();
    g7_zc_mark_faulted (&gG7ZcState);
    G7PresentAbort ();
    return G7_ZC_TRY_FALLBACK;
  }
  if (Rc != G7_ZC_OK || Out.used_zerocopy == 0u || Out.result_pixels == NULL) {
    G7ZeroCopyResetIdleTracker ();
    return G7_ZC_TRY_FALLBACK;
  }

  /* Targeted O(1) spot verification against pool_cpu_ptr (<= 6 cache lines
   * invalidated via dc ivac — never reads back the full primary). */
  if (Out.pool_cpu_ptr != NULL) {
    int  Vrc = g7_zc_verify_spot_pixels (&Out.uniform.base,
                                         (const uint32_t *)Out.pool_cpu_ptr,
                                         Out.result_pixels,
                                         gG7ZcSpotCursor++,
                                         G7ZeroCopyInvalidateLine,
                                         NULL,
                                         &BadX, &BadY, &Want, &Got);
    if (Vrc != G7_ZC_OK) {
      G7ZeroCopyResetIdleTracker ();
      g7_zc_mark_faulted (&gG7ZcState);
      G7PresentAbort ();
      return G7_ZC_TRY_FALLBACK;
    }
  }

  if (Out.used_direct_gop != 0u) {
    /* GPU already wrote 30-bit pixels directly into Host->FbBase (panel_us=0). */
    if (NeedClear) {
      G7ZeroCopyClearMargins (Host, &Out.uniform.base);
    }
    gG7ZcDirectGopFrames++;
  } else {
    G7PresentCopyToGop (Host, &Out.uniform.base, Out.result_pixels,
                        NeedClear, 0u, Out.uniform.base.dst_width);
  }

  /* Clear accumulated Accel2D dirty rows only after proven retirement + verify. */
  (void)g7_agx_2d_get_dirty_rows (Probe.surf_id, NULL, NULL, 1u);

  gG7ZcLastValid    = 1u;
  gG7ZcLastSurfId   = Probe.surf_id;
  gG7ZcLastFenceSeq = Probe.gpu_fence_seq;
  gG7ZcLastGenEpoch = Probe.gpu_gen_epoch;
  gG7ZcLastDispiX   = Req.query.dispi_x_offset;
  gG7ZcLastDispiY   = Req.query.dispi_y_offset;
  gG7ZcLastW        = W;
  gG7ZcLastH        = H;
  gG7ZcLastPitchPx  = PitchPx;

  Host->LastPresentW   = W;
  Host->LastPresentH   = H;
  Host->LastFrameValid = CSM_FALSE;
  return G7_ZC_TRY_PRESENTED;
}

/* Resolve an eligible, retired GPU-resident primary slot in Arena 1
 * (g_2d.pool_mem) for Direct Zero-Copy DCP Scanout (zero AGX shader,
 * zero 30.8 MiB GOP copy, zero dc cvac). */
static int
G7ZeroCopyResolvePrimaryForDcp (
  CSM_MACHINE                   *M,
  uint32_t                      W,
  uint32_t                      H,
  uint32_t                      PitchPx,
  struct g7_zc_resolved_source  *ProbeOut
  )
{
  struct g7_zc_scanout_query  Query;
  uint64_t                    ObsFence = 0u;

  if (!M || !ProbeOut || CsmGetVcpuId () != 0u ||
      !gG7ZcState.initialized || !gG7ZcState.enabled || gG7ZcState.faulted) {
    return 0;
  }
  if (!g7_agx_2d_is_healthy ()) {
    return 0;
  }
  if (W == 0u || H == 0u || PitchPx < W ||
      W > G7_ZC_MAX_SRC_WIDTH || H > G7_ZC_MAX_SRC_HEIGHT ||
      PitchPx > G7_ZC_MAX_SRC_PITCH_PX) {
    return 0;
  }

  CsmZeroMem (&Query, sizeof (Query));
  Query.primary_gpa        = CSM_GPA_LFB_BASE;
  Query.width              = W;
  Query.height             = H;
  Query.pitch_bytes        = PitchPx * 4u;
  Query.format             = G7_ZC_FMT_ANY_32BPP_BGRX;
  Query.bpp                = M->Vga.Bpp;
  Query.vbe_enabled        = M->Vga.VbeEnabled ? 1u : 0u;
  Query.dispi_x_offset     = (uint32_t)M->Vga.BgaRegs[8];
  Query.dispi_y_offset     = (uint32_t)M->Vga.BgaRegs[9];
#ifdef G7_DISP_REG_BASE
  Query.virt_width         = (M->Vga.DispPriPitch != 0u)
                             ? PitchPx
                             : ((M->Vga.BgaRegs[6] >= W) ? (uint32_t)M->Vga.BgaRegs[6] : PitchPx);
  Query.explicit_byte_off  = (Query.dispi_x_offset == 0u && Query.dispi_y_offset == 0u)
                             ? M->Vga.DispPriOffset : 0u;
#else
  Query.virt_width         = (M->Vga.BgaRegs[6] >= W) ? (uint32_t)M->Vga.BgaRegs[6] : PitchPx;
  Query.explicit_byte_off  = 0u;
#endif
  Query.expected_gen_epoch = 0u;

  if (g7_zc_resolve_source (&gG7ZcState, &Query, ProbeOut) != G7_ZC_OK ||
      ProbeOut->eligible == 0u || ProbeOut->pool_pa == 0u) {
    return 0;
  }
  if (g7_agx_2d_wait_fence (ProbeOut->gpu_fence_seq, &ObsFence) != 0 ||
      ObsFence < ProbeOut->gpu_fence_seq) {
    return 0;
  }
  return 1;
}

/* Terminal fault/teardown hook invoked from G7PresentAbort(). */
static void
G7ZeroCopyAbort (
  CSM_MACHINE  *M
  )
{
  if (CsmGetVcpuId () != 0u) {
    return;
  }
  G7ZeroCopyResetIdleTracker ();
  gG7ZcGopMapReady = 0u;
  if (M != NULL) {
    CsmDevLock (M);
    M->Vga.G7Accel2d.Caps &= ~G7_2D_CAP_ZEROCOPY_SCANOUT;
    CsmDevUnlock (M);
  }
  if (gG7ZcState.initialized && !gG7ZcReported) {
    struct g7_zc_stats  St;
    gG7ZcReported = 1u;
    g7_zc_get_stats (&gG7ZcState, &St);
#ifdef G7_ZC_DEBUG_LOG
    G7_ZC_DEBUG_LOG (St.zc_frames, St.cpu_fallback_frames,
                     St.bytes_saved, St.barrier_waits,
                     St.evictions_blocked, St.faults);
#endif
  }
  g7_zc_mark_faulted (&gG7ZcState);
}

#endif /* G7_ZEROCOPY_SCANOUT_INC */
