/* SPDX-License-Identifier: MIT
 * Included once in the opt-in offline J516c Glass7 AuroraCsm host.
 * Modes 1-3 power off before guest startup. Mode 4 (paired RAM console or
 * paired installed --live-status desktop) starts after MMIO guarding and
 * retains the device only for BSP presents, failing closed to CPU fallback.
 *
 * The separate triangle profile uses a bounded mailbox and no guest pointers.
 */
static EFI_CPU_ARCH_PROTOCOL *G7AgxCpu;
static BOOLEAN G7AgxRan;
static BOOLEAN G7AgxAdmitted;
static UINT64 G7AgxDramBase  = (1ULL << 40);
static UINT64 G7AgxPhysLimit = (1ULL << 42);
#ifdef G7_RENDER3D
static UINT64 G7AgxReserveBase;
static UINT64 G7AgxReserveBytes;
#endif

typedef struct {
  UINT32        ChipId;
  UINT32        BoardId;
  UINT64        DramBase;
  UINT64        PhysLimit;
  UINT64        SgxMaxSize;
  UINT64        AscSize;
  CONST CHAR8  *GfxNubPath;
  UINT32        MaxFbW;
  UINT32        MaxFbH;
  UINT32        ExpectedVcpus;
  UINT8         Qualified;
} G7_AGX_HOST_SOC_DESC;

/* Mirrors firmware/agx/host/g7_agx_soc_contract.c without adding extra host
 * imports or overlay header files (preserving EDK2 ABI & session.py digests). */
static CONST G7_AGX_HOST_SOC_DESC G7AgxHostSocs[] = {
  { 0x8103u, 0x26u, 0x800000000ULL,   (1ULL << 36), 0x2000000ULL, 0x6c000ULL, "/arm-io/gfx-asc/iop-gfx-nub",  8192u, 4608u,  8u, 0u },
  { 0x6000u, 0x0au, 0x10000000000ULL, (1ULL << 42), 0x0100000ULL, 0x6c000ULL, "/arm-io/gfx-asc/iop-gfx-nub0", 8192u, 4608u, 10u, 0u },
  { 0x6001u, 0x00u, 0x10000000000ULL, (1ULL << 42), 0x0100000ULL, 0x6c000ULL, "/arm-io/gfx-asc/iop-gfx-nub0", 8192u, 4608u, 10u, 0u },
  { 0x8112u, 0x28u, 0x800000000ULL,   (1ULL << 36), 0x2000000ULL, 0x6c000ULL, "/arm-io/gfx-asc/iop-gfx-nub",  8192u, 4608u,  8u, 0u },
  { 0x6020u, 0x04u, 0x10000000000ULL, (1ULL << 42), 0x0100000ULL, 0x6c000ULL, "/arm-io/gfx-asc/iop-gfx-nub0", 8192u, 4608u, 10u, 0u },
  { 0x6021u, 0x00u, 0x10000000000ULL, (1ULL << 42), 0x0100000ULL, 0x6c000ULL, "/arm-io/gfx-asc/iop-gfx-nub0", 8192u, 4608u, 12u, 0u },
  { 0x8122u, 0x00u, 0x10000000000ULL, (1ULL << 42), 0x2000000ULL, 0x6c000ULL, "/arm-io/gfx-asc/iop-gfx-nub",  8192u, 4608u,  8u, 0u },
  { 0x6030u, 0x04u, 0x10000000000ULL, (1ULL << 42), 0x2000000ULL, 0x6c000ULL, "/arm-io/gfx-asc/iop-gfx-nub",  8192u, 4608u, 11u, 0u },
  { 0x6031u, 0x46u, 0x10000000000ULL, (1ULL << 42), 0x2000000ULL, 0x6c000ULL, "/arm-io/gfx-asc/iop-gfx-nub0", 8192u, 4608u, 16u, 1u },
  { 0x8132u, 0x00u, 0x10000000000ULL, (1ULL << 42), 0x2000000ULL, 0x88000ULL, "/arm-io/gfx-asc/iop-gfx-nub",  8192u, 4608u, 10u, 0u },
  { 0x6040u, 0x04u, 0x10000000000ULL, (1ULL << 42), 0x2000000ULL, 0x88000ULL, "/arm-io/gfx-asc/iop-gfx-nub0", 8192u, 4608u, 14u, 0u },
  { 0x6041u, 0x06u, 0x10000000000ULL, (1ULL << 42), 0x2000000ULL, 0x88000ULL, "/arm-io/gfx-asc/iop-gfx-nub0", 8192u, 4608u, 14u, 0u },
  { 0x8142u, 0x24u, 0x10000000000ULL, (1ULL << 42), 0x1000000ULL, 0x88000ULL, "/arm-io/gfx-asc/iop-gfx-nub",  8192u, 4608u, 10u, 0u },
  { 0x6050u, 0x0eu, 0x10000000000ULL, (1ULL << 42), 0x2000000ULL, 0x88000ULL, "/arm-io/gfx-asc/iop-gfx-nub",  8192u, 4608u, 18u, 0u },
  { 0x8152u, 0x22u, 0x10000000000ULL, (1ULL << 42), 0x1000000ULL, 0x74000ULL, "/arm-io/gfx-asc/iop-gfx-nub",  8192u, 4608u, 12u, 0u }
};

static CONST G7_AGX_HOST_SOC_DESC *G7AgxHostSocLookup (UINT32 ChipId, UINT32 BoardId) {
  CONST G7_AGX_HOST_SOC_DESC *Wildcard = NULL;
  if (ChipId == 0u) return NULL;
  for (UINTN i = 0; i < ARRAY_SIZE (G7AgxHostSocs); ++i) {
    if (G7AgxHostSocs[i].ChipId != ChipId) continue;
    if (BoardId == 0u || G7AgxHostSocs[i].BoardId == BoardId) return &G7AgxHostSocs[i];
    if (G7AgxHostSocs[i].BoardId == 0u && Wildcard == NULL) Wildcard = &G7AgxHostSocs[i];
  }
  return Wildcard;
}
#if G7_AGX_MODE_ID == 4
static UEFI_CSM_HOST_CTX *G7PresentHost;
static BOOLEAN G7AgxAborting;
extern int g7_agx_idle (void);
#if !defined(G7_NATIVE_TRIANGLES) || defined(G7_COMBINED_PRESENT_TRIANGLE)
STATIC VOID G7DirectDcpRestoreGop (VOID);
STATIC VOID G7DisplayPromotionPoll (UEFI_CSM_HOST_CTX *Host);
#endif
#ifdef G7_ACCEL2D
static BOOLEAN G7Accel2dReported;
static BOOLEAN G7Accel2dFaulted;
void g7_agx_log (const char *phase, UINT64 a, UINT64 b, UINT64 c);
STATIC BOOLEAN G7PresentActive (VOID);
STATIC BOOLEAN G7PresentReady (VOID);
STATIC VOID G7PresentAbort (VOID);
#ifdef G7_ZEROCOPY_SCANOUT
#ifndef G7_2D_NO_FLOAT
#define G7_2D_NO_FLOAT 1
#endif
#include "accel2d_abi.h"
#include "g7_zerocopy_present.h"
static struct g7_zc_state gG7ZcState;
static uint32_t gG7ZcSeenVbeEpoch;
static uint32_t gG7ZcSeenBar0Epoch;
static CSM_BOOL G7ZeroCopyInit (CSM_MACHINE *M);
static void G7ZeroCopyOnGuestBar0Write (CSM_MACHINE *M, uint64_t Gpa, uint64_t Bytes);
static void G7ZeroCopyOnVbeModeOrPanChange (CSM_MACHINE *M);
static int G7ZeroCopyOnAccel2dPrimaryBind (const struct g7_zc_primary_bind_desc *Desc);
static int G7ZeroCopyOnAccel2dBatchRetired (CSM_MACHINE *M, uint32_t PrimarySurfId, uint64_t FenceSeq, uint64_t BatchStartCpuEpoch);
static void G7ZeroCopyOnAccel2dSyncOp (uint32_t SyncOp, uint32_t SyncArg);
static CSM_BOOL G7ZeroCopyCanEvictSlot (uint32_t SurfId);
static int G7ZeroCopyOnSlotEvicted (uint32_t SurfId);
static void G7ZeroCopyAbort (CSM_MACHINE *M);
static void G7ZeroCopySyncMmioEpochs (CSM_MACHINE *M) {
  if (!M) return;
  uint32_t CurVbe  = __atomic_load_n (&M->Vga.G7Accel2d.ZcVbeEpoch, __ATOMIC_ACQUIRE);
  uint32_t CurBar0 = __atomic_load_n (&M->Vga.G7Accel2d.ZcBar0Epoch, __ATOMIC_ACQUIRE);
  if (CurVbe != gG7ZcSeenVbeEpoch) {
    gG7ZcSeenVbeEpoch = CurVbe;
    G7ZeroCopyOnVbeModeOrPanChange (M);
  }
  if (CurBar0 != gG7ZcSeenBar0Epoch) {
    gG7ZcSeenBar0Epoch = CurBar0;
    G7ZeroCopyOnGuestBar0Write (M, CSM_GPA_LFB_BASE, CSM_GPA_LFB_SIZE);
  }
}
#endif
#include "G7Accel2dService.inc"
#endif
#ifdef G7_RENDER3D
static BOOLEAN G7Render3dReported;
static BOOLEAN G7Render3dFaulted;
#ifndef G7_ACCEL2D
void g7_agx_log (const char *phase, UINT64 a, UINT64 b, UINT64 c);
STATIC BOOLEAN G7PresentActive (VOID);
STATIC BOOLEAN G7PresentReady (VOID);
STATIC VOID G7PresentAbort (VOID);
#endif
#include "G7Render3dService.inc"
#endif
#endif

extern int g7_agx_start (const UINT64 *ranges);
extern void g7_agx_stop (void);
extern int g7_agx_run_selftest (void);

void g7_agx_log (const char *phase, UINT64 a, UINT64 b, UINT64 c) {
  DEBUG ((DEBUG_ERROR, "[G7AGX] %a %lx %lx %lx\r\n", phase, a, b, c));
}

void g7_agx_delay (unsigned us) {
  MicroSecondDelay (us);
}

static BOOLEAN G7AgxProp (const char *node, const char *name, UINT64 *v, UINTN bytes) {
  UINTN size = 0;
  const VOID *p = dt_get_prop (node, name, &size);
  if (p == NULL || size != bytes || bytes > sizeof (*v)) return FALSE;
  *v = 0;
  CopyMem (v, p, bytes);
  return TRUE;
}

/* Verify that EL1 Stage-1 translation resolves identity-mapped to the
 * advertised physical address with expected attributes. Only an absent
 * translation (Translation Fault L0..L3, PAR[6:3]==0b0001) may be populated
 * when allowMissing is TRUE. Never override RO, AF, or aliased mappings. */
static BOOLEAN G7AgxMapped (UINT64 pa, UINT64 length, BOOLEAN writable, BOOLEAN nc, BOOLEAN allowMissing) {
  if (!length || ((pa | length) & 4095ULL) || pa + length < pa) return FALSE;
  for (UINT64 p = pa; p < pa + length; p += 4096ULL) {
    UINT64 par;
    if (writable)
      __asm__ volatile ("at s1e1w, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(p) : "memory");
    else
      __asm__ volatile ("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(p) : "memory");
    if (allowMissing && (par & 1ULL) && ((par >> 3) & 15ULL) == 1ULL) continue;
    if ((par & 1ULL) || (par & 0x0000fffffffff000ULL) != p || (nc && (par >> 56) != 0x44ULL)) {
      g7_agx_log ("mapping-failed", p, par, nc ? 1ULL : 0ULL);
      return FALSE;
    }
    if (allowMissing && writable && (par >> 56) == 0xffULL)
      WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)p, 4096);
  }
  return TRUE;
}

int g7_agx_overlap (void *unused, UINT64 base, UINT64 size) {
  UINTN bytes = 0, key = 0, stride = 0;
  UINT32 version = 0;
  EFI_MEMORY_DESCRIPTOR *map;
  int conflict = 1;
  (void)unused;
  if (gBS->GetMemoryMap (&bytes, NULL, &key, &stride, &version) != EFI_BUFFER_TOO_SMALL ||
      stride < sizeof (EFI_MEMORY_DESCRIPTOR) || bytes > 0x400000) return 1;
  bytes += 8 * stride;
  map = AllocatePool (bytes);
  if (map == NULL) return 1;
  if (!EFI_ERROR (gBS->GetMemoryMap (&bytes, map, &key, &stride, &version)) && stride && bytes % stride == 0) {
    conflict = 0;
    for (UINTN offset = 0; offset < bytes; offset += stride) {
      EFI_MEMORY_DESCRIPTOR *m = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)map + offset);
      if (base < m->PhysicalStart + (m->NumberOfPages << EFI_PAGE_SHIFT) &&
          m->PhysicalStart < base + size && m->Type != EfiReservedMemoryType &&
          m->Type != EfiMemoryMappedIO) {
        g7_agx_log ("ram-overlap", base, size, m->Type);
        conflict = 1;
        break;
      }
    }
  }
  FreePool (map);
  return conflict;
}

int g7_agx_map (UINT64 base, UINT64 bytes, unsigned access) {
  if (!G7AgxCpu || !G7AgxMapped (base, bytes, access != 0, FALSE, access == 0 || access == 2)) return -1;
  if (access == 1) return 0;
  /* Map firmware text RO and carveouts/DMA WC+XP. Never access __DATA. */
  UINT64 attrs = EFI_MEMORY_WC | EFI_MEMORY_XP | (access == 0 ? EFI_MEMORY_RO : 0ULL);
  EFI_STATUS st = G7AgxCpu->SetMemoryAttributes (G7AgxCpu, base, bytes, attrs);
  if (EFI_ERROR (st) || !G7AgxMapped (base, bytes, access != 0, TRUE, FALSE)) {
    g7_agx_log ("wc-failed", base, bytes, (UINT64)st);
    return -1;
  }
  if (access != 0) InvalidateDataCacheRange ((VOID *)(UINTN)base, bytes);
  return 0;
}

UINT64 g7_agx_reserve (UINT64 bytes, UINT64 cached) {
  if (!bytes || ((bytes | cached) & 0x3fffULL) || bytes > (2048ULL << 20) || cached >= bytes) return 0;
  VOID *pool = AllocateAlignedReservedPages (EFI_SIZE_TO_PAGES (bytes), 0x4000);
  if (pool == NULL) return 0;
  UINT64 pa = (UINTN)pool;
  if ((pa & 0x3fffULL) || pa < G7AgxDramBase || bytes > G7AgxPhysLimit || pa > G7AgxPhysLimit - bytes) return 0;
  ZeroMem (pool, bytes);
  /* The cached tail holds CPU state and, in mode 4, a dedicated surface
   * cleaned before GPU ownership and invalidated after each retirement. */
#ifdef G7_RENDER3D
  UINT64 total_bytes = bytes;
#endif
  bytes -= cached;
  WriteBackInvalidateDataCacheRange (pool, bytes);
  if (g7_agx_map (pa, bytes, 3)) return 0;
#ifdef G7_RENDER3D
  G7AgxReserveBase  = pa;
  G7AgxReserveBytes = total_bytes;
#endif
  return pa;
}

static VOID G7AgxSelfTest (UEFI_CSM_HOST_CTX *H) {
  UINT64 r[21] = {0};
  struct { UINT64 phys, virt, remap; UINT32 size, flags; } seg;
  UINTN len = 0;
  const VOID *segments;
  dt_node_t *sgx, *asc;
#if G7_AGX_MODE_ID != 4
  BOOLEAN hasDisposableHdd;
  BOOLEAN hasDisposableIso;
#endif

  if (G7AgxRan) return;
  G7AgxRan = TRUE;

  g7_agx_log ("mode", (UINT64)G7_AGX_MODE_ID, 0, 0);

#if G7_AGX_MODE_ID == 4
  /* Both paired RAM trials and paired installed --live-status desktops
   * require EL2 to advertise bit 29 (AGX regions validated and mapped)
   * alongside bit 30 (paired standalone controller). Ordinary persistent
   * builds omit bit 29 and fail closed to CPU presentation. */
  if (!H || CsmGetVcpuId () != 0u || !H->Machine ||
      !H->Machine->HwMmuEnabled || !H->Machine->Cpu.HwMmu ||
      H->NumVcpus == 0u || H->NumVcpus > 64u || H->UsbHddBlk || !H->RamDiskHdd ||
      H->CsmNicEnable || H->HostSnpReady || H->Iso.SizeBytes ||
      !H->AuraXferBase || G7Source.XferBase != H->AuraXferBase ||
      (MmioRead32 ((UINTN)H->AuraXferBase + AURORA_XFER_REG_FEATURES) &
          (BIT29 | BIT30)) != (BIT29 | BIT30) ||
      !H->Gop || !H->Gop->Mode || !H->FbBase || !H->FbIs30Bit || !H->FullHeightScale ||
      !H->GopW || !H->GopH || H->GopW > H->FbStride ||
      H->FbStride > 8192u || H->GopH > 4608u ||
      (UINTN)H->FbStride * H->GopH * 4u > H->Gop->Mode->FrameBufferSize ||
      G7Stop || !H->PowerSessionOpen || H->PowerReleased || H->PowerInvalidStreak ||
#ifdef G7_COMBINED_PRESENT_TRIANGLE
      H->Machine->Vga.G7TriangleState != 0u ||
#endif
      EFI_ERROR (gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&G7AgxCpu)) ||
      !G7AgxCpu) {
    g7_agx_log ("desktop-refused", H ? H->GopW : 0, H ? H->GopH : 0, H ? H->FbStride : 0);
    return;
  }
#else
  /* Strict disposable single-CPU offline NT6 boot gate:
   * accept ONLY 1 vCPU, no USB/physical disk, offline (no NIC/SNP), active
   * Aura HvXfer, and either Glass7's volatile RAM-backed glass7.hdd or
   * read-only HvXfer glass7.iso. */
  hasDisposableHdd = (H != NULL && H->RamDiskHdd != NULL && H->Iso.Kind == ISO_SRC_NONE);
  hasDisposableIso = (H != NULL && H->Iso.Kind == ISO_SRC_HV_XFER && H->Iso.SizeBytes != 0ULL);
  if (H == NULL || H->NumVcpus != 1u || H->UsbHddBlk != NULL ||
      H->AuraXferBase == 0ULL || H->CsmNicEnable || H->HostSnpReady ||
      (!hasDisposableHdd && !hasDisposableIso) ||
      EFI_ERROR (gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&G7AgxCpu)) ||
      !G7AgxCpu) {
    g7_agx_log ("profile-refused",
                H ? (UINT64)H->NumVcpus : 0ULL,
                (hasDisposableHdd ? 1ULL : 0ULL) | (hasDisposableIso ? 2ULL : 0ULL),
                H ? (UINT64)H->Iso.Kind : 0ULL);
    return;
  }

#endif
  sgx = dt_get ("/arm-io/sgx");
  asc = dt_get ("/arm-io/gfx-asc");
  if (!sgx || !asc || !G7AgxProp ("/chosen", "chip-id", r, 4) ||
      !G7AgxProp ("/chosen", "board-id", r + 1, 4)) {
    g7_agx_log ("identity-refused", r[0], r[1], 0);
    return;
  }

  CONST G7_AGX_HOST_SOC_DESC *Soc = G7AgxHostSocLookup ((UINT32)r[0], (UINT32)r[1]);
  if (!Soc || !Soc->Qualified ||
      dt_node_reg (sgx, 0, r + 2, r + 3) ||
      dt_node_reg (asc, 0, r + 4, r + 5)) {
    g7_agx_log ("identity-refused", r[0], r[1], Soc ? (UINT64)Soc->Qualified : 0ULL);
    return;
  }
#if G7_AGX_MODE_ID == 4
  if (H->NumVcpus != Soc->ExpectedVcpus ||
      H->FbStride > Soc->MaxFbW || H->GopH > Soc->MaxFbH) {
    g7_agx_log ("desktop-refused", H->GopW, H->GopH, H->FbStride);
    return;
  }
#endif
  G7AgxDramBase  = Soc->DramBase;
  G7AgxPhysLimit = Soc->PhysLimit;

  /* Pinned T6031 G15C RTKit firmware identities (v27.2 / 26B123 and v27.3 / 26C60). */
  static CONST CHAR8 Uuids[][37] = {
    "87E2E970-B383-304E-BE0A-9D6888A8379B", "72FEEEBD-EBEE-3556-99FE-9CF5922235F2",
    "8F3FAA9A-E9D9-3C62-A89C-017299736C0E", "EB1A4C78-9AB9-36E9-93E7-E43A4A324BC1"
  };
  const VOID *uuid = dt_get_prop (Soc->GfxNubPath, "uuid", &len);
  if (!uuid) uuid = dt_get_prop ("/arm-io/gfx-asc/iop-gfx-nub0", "uuid", &len);
  if (!uuid) uuid = dt_get_prop ("/arm-io/gfx-asc/iop-gfx-nub", "uuid", &len);
  if (uuid && len == sizeof (Uuids[0])) {
    for (UINTN i = 0; i < ARRAY_SIZE (Uuids); ++i)
      if (CompareMem (uuid, Uuids[i], len) == 0) r[20] = i < 2 ? 41ULL : 60ULL;
  }
  if (!r[20]) {
    g7_agx_log ("unsupported-image", 0, 0, 0);
    return;
  }

  if (r[3] > Soc->SgxMaxSize) r[3] = Soc->SgxMaxSize;
  if (r[5] > 0ULL && r[5] <= Soc->AscSize) r[5] = (r[5] + 0x3fffULL) & ~0x3fffULL;
  g7_agx_log ("windows", r[2], r[4], r[5]);

#define G7_AGX_REGION(i, prefix) do { \
  if (!G7AgxProp ("/arm-io/sgx", prefix "-base", &r[6 + (i) * 2], 8) || \
      !G7AgxProp ("/arm-io/sgx", prefix "-size", &r[7 + (i) * 2], 8)) { \
    g7_agx_log ("adt-refused", (UINT64)(i), 0, 0); return; } \
  } while (0)
  G7_AGX_REGION (0, "gfx-handoff");
  G7_AGX_REGION (1, "gpu-region");
  G7_AGX_REGION (2, "gfx-shared-region");
  G7_AGX_REGION (3, "gfx-shared-l2-region");
  G7_AGX_REGION (5, "gfx-data");
  G7_AGX_REGION (6, "gfx-data-shared-ro");
#undef G7_AGX_REGION

  segments = dt_get_prop ("/arm-io/gfx-asc", "segment-ranges", &len);
  if (!segments || len < sizeof (seg)) {
    g7_agx_log ("segments-refused", (UINT64)len, 0, 0);
    return;
  }
  CopyMem (&seg, segments, sizeof (seg));
  r[14] = seg.phys;
  r[15] = seg.size;

  G7AgxAdmitted = (g7_agx_start (r) == 0);
  g7_agx_log ("admitted", G7AgxAdmitted ? 1ULL : 0ULL, r[20], 0);
  if (G7AgxAdmitted) {
    int rc = g7_agx_run_selftest ();
#if G7_AGX_MODE_ID == 4
    if (rc == 0) {
#ifdef G7_ACCEL2D
      UINT32 Rc2d = G7Accel2dUefiInit (H->Machine);
      if (Rc2d != G7_2D_OK) {
        g7_agx_log ("accel2d-open-failed", Rc2d, 0, 0);
        G7AgxAdmitted = FALSE;
        g7_agx_stop ();
        g7_agx_log ("selftest-done", (UINT64)G7_AGX_MODE_ID, 0ULL, (UINT64)Rc2d);
        return;
      }
      UINT32 Verified2d = 0u;
      g7_agx_2d_get_telemetry (NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &Verified2d);
#endif
#ifdef G7_RENDER3D
      int Rc3d = G7Render3dUefiInit (H->Machine);
      if (Rc3d != 0) {
        g7_agx_log ("render3d-open-failed", (UINT64)(UINT32)Rc3d, 0, 0);
        G7AgxAdmitted = FALSE;
        g7_agx_stop ();
        g7_agx_log ("selftest-done", (UINT64)G7_AGX_MODE_ID, 0ULL, (UINT64)(UINT32)Rc3d);
        return;
      }
#endif
      G7PresentHost = H;
#ifdef G7_COMBINED_PRESENT_TRIANGLE
      g7_agx_log ("desktop-ready", H->GopW, H->GopH, H->FbStride);
      H->Machine->Vga.G7TriangleState = G7_TRI_IDLE;
      g7_agx_log ("triangle-ready", 128, 128, G7_TRI_MAX_DRAWS);
#elif defined(G7_NATIVE_TRIANGLES)
      H->Machine->Vga.G7TriangleState = G7_TRI_IDLE;
      g7_agx_log ("triangle-ready", 128, 128, G7_TRI_MAX_DRAWS);
#else
      g7_agx_log ("desktop-ready", H->GopW, H->GopH, H->FbStride);
#endif
#ifdef G7_ACCEL2D
      g7_agx_log ("accel2d-ready", G7_2D_POOL_MB, Verified2d, 0);
#endif
#ifdef G7_RENDER3D
      g7_agx_log ("render3d-ready", (UINT64)H->Machine->Vga.G7Render3d.Caps, G7_3D_VERSION, 0);
#endif
      return;
    }
    G7AgxAdmitted = FALSE;
#endif
    g7_agx_stop ();
    g7_agx_log ("selftest-done", (UINT64)G7_AGX_MODE_ID, rc == 0 ? 1ULL : 0ULL, (UINT64)(UINT32)rc);
  }
}

#if G7_AGX_MODE_ID == 4
STATIC VOID G7PresentAbort (VOID) {
  if (CsmGetVcpuId () != 0u || G7AgxAborting) return;
  G7AgxAborting = TRUE;
  UEFI_CSM_HOST_CTX *Host = G7PresentHost;
  G7PresentHost = NULL;
  G7AgxAdmitted = FALSE;
#ifdef G7_ACCEL2D
  if (Host && !G7Accel2dReported) {
    UINT32  Batches = 0u, Ops = 0u, Blt = 0u, Quad = 0u, Blur = 0u, SyncOps = 0u, Faults = 0u;
    UINT64  GpuUs = 0ULL;
    G7Accel2dReported = TRUE;
    g7_agx_2d_get_telemetry (&Batches, &Ops, &Blt, &Quad, &Blur, &SyncOps, &Faults, &GpuUs, NULL);
    DEBUG ((DEBUG_ERROR,
            "[G72D] batches=%u ops=%u blt=%u quad=%u blur=%u sync=%u faults=%u gpu_us=%llu\r\n",
            Batches, Ops, Blt, Quad, Blur, SyncOps, Faults, GpuUs));
  }
#endif
#ifdef G7_RENDER3D
  if (Host && Host->Machine && !G7Render3dReported) {
    G7_RENDER3D_STATE *R3d = &Host->Machine->Vga.G7Render3d;
    G7Render3dReported = TRUE;
    DEBUG ((DEBUG_ERROR,
            "[G73D] batches=%u draws=%u faults=%u err=%u gpu_us=%llu\r\n",
            __atomic_load_n (&R3d->BatchCount, __ATOMIC_ACQUIRE),
            __atomic_load_n (&R3d->DrawCount, __ATOMIC_ACQUIRE),
            __atomic_load_n (&R3d->FaultCount, __ATOMIC_ACQUIRE),
            __atomic_load_n (&R3d->LastErr, __ATOMIC_ACQUIRE),
            (unsigned long long)__atomic_load_n (&R3d->GpuUs, __ATOMIC_ACQUIRE)));
  }
#endif
  if (Host) {
#if !defined(G7_NATIVE_TRIANGLES) || defined(G7_COMBINED_PRESENT_TRIANGLE)
    G7DirectDcpRestoreGop ();
#endif
#if defined(G7_NATIVE_TRIANGLES) || defined(G7_ACCEL2D) || defined(G7_RENDER3D)
    if (Host->Machine) {
#ifdef G7_ACCEL2D
      if (__atomic_load_n (&Host->Machine->Vga.G7Accel2d.Status, __ATOMIC_ACQUIRE) != G7_2D_STATUS_DISABLED) {
        CSM_U32  Abort2dErr = __atomic_load_n (&Host->Machine->Vga.G7Accel2d.LastErr, __ATOMIC_ACQUIRE);
        if (Abort2dErr == G7_2D_OK) {
          Abort2dErr = G7_2D_ERR_GPU_FAULT;
          __atomic_store_n (&Host->Machine->Vga.G7Accel2d.LastErr, Abort2dErr, __ATOMIC_RELEASE);
        }
        G7Accel2dSrvWriteRamStatus (Host->Machine,
                                    Host->Machine->Vga.G7Accel2d.PendingDescGpa
                                      ? Host->Machine->Vga.G7Accel2d.PendingDescGpa
                                      : Host->Machine->Vga.G7Accel2d.DescGpa,
                                    __atomic_load_n (&Host->Machine->Vga.G7Accel2d.DoneSeq, __ATOMIC_ACQUIRE),
                                    G7_2D_STATUS_FAULT, Abort2dErr);
        __atomic_store_n (&Host->Machine->Vga.G7Accel2d.Status, G7_2D_STATUS_FAULT, __ATOMIC_RELEASE);
      }
#endif
#ifdef G7_RENDER3D
      if (__atomic_load_n (&Host->Machine->Vga.G7Render3d.Status, __ATOMIC_ACQUIRE) != 0u) {
        CSM_U32  Abort3dErr = __atomic_load_n (&Host->Machine->Vga.G7Render3d.LastErr, __ATOMIC_ACQUIRE);
        CSM_U64  Abort3dGpa = Host->Machine->Vga.G7Render3d.PendingRingGpa
                              ? Host->Machine->Vga.G7Render3d.PendingRingGpa
                              : (((CSM_U64)Host->Machine->Vga.G7Render3d.RingGpaHi << 32) |
                                 (CSM_U64)Host->Machine->Vga.G7Render3d.RingGpaLo);
        if (Abort3dErr == G7_3D_OK) {
          Abort3dErr = G7_3D_ERR_GPU_FAULT;
          __atomic_store_n (&Host->Machine->Vga.G7Render3d.LastErr, Abort3dErr, __ATOMIC_RELEASE);
        }
        G7Render3dSrvWriteRamStatus (Host->Machine, Abort3dGpa,
                                     __atomic_load_n (&Host->Machine->Vga.G7Render3d.CompletedSeq, __ATOMIC_ACQUIRE),
                                     G7_3D_STATUS_FAULT, Abort3dErr);
        __atomic_store_n (&Host->Machine->Vga.G7Render3d.Status, G7_3D_STATUS_FAULT, __ATOMIC_RELEASE);
      }
#endif
      CsmDevLock (Host->Machine);
#ifdef G7_NATIVE_TRIANGLES
      Host->Machine->Vga.G7TriangleState = G7_TRI_FAULT;
#endif
#ifdef G7_ACCEL2D
      if (__atomic_load_n (&Host->Machine->Vga.G7Accel2d.Status, __ATOMIC_RELAXED) != G7_2D_STATUS_DISABLED) {
        if (__atomic_load_n (&Host->Machine->Vga.G7Accel2d.LastErr, __ATOMIC_RELAXED) == G7_2D_OK) {
          __atomic_store_n (&Host->Machine->Vga.G7Accel2d.LastErr, G7_2D_ERR_GPU_FAULT, __ATOMIC_RELEASE);
        }
        __atomic_store_n (&Host->Machine->Vga.G7Accel2d.Status, G7_2D_STATUS_FAULT, __ATOMIC_RELEASE);
      }
#endif
#ifdef G7_RENDER3D
      if (__atomic_load_n (&Host->Machine->Vga.G7Render3d.Status, __ATOMIC_RELAXED) != 0u) {
        Host->Machine->Vga.G7Render3d.HardFault = 1u;
        __atomic_store_n (&Host->Machine->Vga.G7Render3d.Pending, 0u, __ATOMIC_RELEASE);
        __atomic_store_n (&Host->Machine->Vga.G7Render3d.ResetPending, 0u, __ATOMIC_RELEASE);
        if (__atomic_load_n (&Host->Machine->Vga.G7Render3d.LastErr, __ATOMIC_RELAXED) == G7_3D_OK) {
          __atomic_store_n (&Host->Machine->Vga.G7Render3d.LastErr, G7_3D_ERR_GPU_FAULT, __ATOMIC_RELEASE);
        }
        __atomic_store_n (&Host->Machine->Vga.G7Render3d.Status, G7_3D_STATUS_FAULT, __ATOMIC_RELEASE);
      }
#endif
      CsmDevUnlock (Host->Machine);
    }
#endif
    Host->LastFrameValid = FALSE;
    Host->LastPresentW = 0;
    Host->LastPresentH = 0;
  }
#ifdef G7_ZEROCOPY_SCANOUT
  G7ZeroCopyAbort (Host ? Host->Machine : NULL);
#endif
#ifdef G7_RENDER3D
  g7_agx_3d_close ();
#endif
  g7_agx_stop ();
  G7AgxAborting = FALSE;
}

/* Side-effect-free readiness query for telemetry (e.g. PollLegacyPower HVC). */
STATIC BOOLEAN G7PresentActive (VOID) {
  return G7PresentHost != NULL && G7AgxAdmitted && CsmGetVcpuId () == 0u &&
         !G7Stop && G7PresentHost->PowerSessionOpen &&
         !G7PresentHost->PowerReleased && !G7PresentHost->PowerInvalidStreak
#ifdef G7_ACCEL2D
         && !G7Accel2dFaulted
#endif
#ifdef G7_RENDER3D
         && !G7Render3dFaulted
#endif
         ;
}

STATIC BOOLEAN G7PresentReady (VOID) {
  if (!G7PresentHost || CsmGetVcpuId () != 0u) return FALSE;
  if (G7PresentActive ()) return TRUE;
  G7PresentAbort ();
  return FALSE;
}

#ifdef G7_NATIVE_TRIANGLES
#include "G7TriangleService.inc"
#endif
STATIC VOID G7PresentService (VOID) {
  STATIC UINT64 Last;
  if (!G7PresentReady ()) return;
#if !defined(G7_NATIVE_TRIANGLES) || defined(G7_COMBINED_PRESENT_TRIANGLE)
  G7DisplayPromotionPoll (G7PresentHost);
  if (!G7PresentHost) return;
#endif
#ifdef G7_NATIVE_TRIANGLES
  G7TriangleService (G7PresentHost->Machine);
  if (!G7PresentHost) return;
#endif
#ifdef G7_ACCEL2D
  if (G7PresentHost && G7PresentHost->Machine) {
    G7Accel2dService (G7PresentHost->Machine);
    if (!G7PresentHost) return;
  }
#endif
#ifdef G7_RENDER3D
  if (G7PresentHost && G7PresentHost->Machine) {
    G7Render3dService (G7PresentHost->Machine);
    if (!G7PresentHost) return;
  }
#endif
  UINT64 Now = G7PowerNowNs (G7PresentHost);
  if (Now >= Last && Now - Last < 50000000ULL) return;
  Last = Now;
  if (g7_agx_idle ()) {
    g7_agx_log ("idle-fault", 0, 0, 0);
    G7PresentAbort ();
  }
}
#endif
