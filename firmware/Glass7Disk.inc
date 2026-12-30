// SPDX-License-Identifier: MIT
// Single BSP. Dirty blocks survive a guest reset, never a firmware exit.
// A tag of zero means absent. Clean lines may be refetched, dirty ones never are.
#define G7_BLOCK_BYTES 65536u
#define G7_CLEAN_COUNT 4096u
#define G7_DIRTY_COUNT 16384u
#define G7_MAX_BLOCKS  (32u * 16384u)
// Keep the 1 MiB block map out of the decompressed firmware volume.
// Place it after the last cache line in the same allocation, so the
// existing FreePages path owns both and ISO boots allocate neither.
#define G7_LINE_BYTES  ((UINTN)(G7_CLEAN_COUNT + G7_DIRTY_COUNT) * G7_BLOCK_BYTES)
#define G7_MAP_BYTES   ((UINTN)G7_MAX_BLOCKS * sizeof (UINT16))
#define G7_POOL_BYTES  (G7_LINE_BYTES + G7_MAP_BYTES)

STATIC UEFI_ISO_BACKING G7Source;
STATIC UINT32 G7Clean[G7_CLEAN_COUNT];
STATIC UINT16 *G7Dirty;
STATIC UINT32 G7Used;

// EL2 deducts USB transfer time from CNTVCT to keep the PC timers coherent.
// The SMC, its rate limiter and fan spin-up deadlines follow physical time.
STATIC UINT64
G7PowerNowNs (CONST UEFI_CSM_HOST_CTX *H)
{
  UINT64 Ticks;
#if defined(__aarch64__) || defined(_M_ARM64)
  __asm__ volatile ("mrs %0, cntpct_el0" : "=r"(Ticks));
#else
  Ticks = GetPerformanceCounter ();
#endif
  return H->TimerFreq == 1000000000ULL ? Ticks : GetTimeInNanoSecond (Ticks);
}

// Use the same physical interval in both paths. During a cold start
// Aura reports an unsettled policy (0). Do not skip a spin-up sample
// just because the next service opportunity is a disk read.
STATIC UINT64
G7PowerIntervalNs (CONST UEFI_CSM_HOST_CTX *H)
{
  return H->PowerRepublish || H->PowerLastFanPolicy == 0u ?
         1050000000ULL : 2000000000ULL;
}

STATIC VOID PollLegacyPower (UEFI_CSM_HOST_CTX *H, UINT64 NowNs);

STATIC CSM_BOOL
G7DiskIo (UEFI_CSM_HOST_CTX *H, UINT64 Off, UINT32 Len, VOID *Buf, BOOLEAN Write)
{
  UINT8 *Bytes = Buf;
  if (H->UsbHddBlk != NULL || H->RamDiskHdd == NULL || H->NumVcpus != 1 ||
      CsmGetVcpuId () != 0 || Off > H->RamDiskHddSize ||
      Len > H->RamDiskHddSize - Off || (Len && !Buf)) {
    return CSM_FALSE;
  }
  while (Len != 0) {
    UINT32 Block = (UINT32)(Off / G7_BLOCK_BYTES);
    UINT32 Pos = (UINT32)(Off % G7_BLOCK_BYTES);
    UINT32 Size = MIN (Len, G7_BLOCK_BYTES - Pos);
    UINT32 Index = Block % G7_CLEAN_COUNT;
    UINT8 *Line;
    if (G7Dirty[Block]) {
      Line = H->RamDiskHdd + (UINTN)(G7_CLEAN_COUNT + G7Dirty[Block] - 1) * G7_BLOCK_BYTES;
    } else {
      if (Write && G7Used == G7_DIRTY_COUNT) {
        DEBUG ((DEBUG_ERROR, "[G7] volatile write pool full\r\n"));
        return CSM_FALSE;
      }
      Line = H->RamDiskHdd + (UINTN)Index * G7_BLOCK_BYTES;
      if (G7Clean[Index] != Block + 1 && !(Write && Size == G7_BLOCK_BYTES)) {
        G7Clean[Index] = 0;
        if (!XferPreadRaw (&G7Source, Off - Pos, G7_BLOCK_BYTES, Line)) {
          DEBUG ((DEBUG_ERROR, "[G7] source read failed\r\n"));
          return CSM_FALSE;
        }
        G7Clean[Index] = Block + 1;
        // A long run of cold reads may span many seconds between input
        // polls. Service only an already open session, between transfers.
        if (H->PowerSessionOpen && !H->PowerReleased &&
            G7PowerNowNs (H) - H->PowerLastNs >= G7PowerIntervalNs (H)) {
          PollLegacyPower (H, UefiNowNs (H));
        }
      }
      if (Write) {
        UINT8 *Dest = H->RamDiskHdd + (UINTN)(G7_CLEAN_COUNT + G7Used) * G7_BLOCK_BYTES;
        if (Size != G7_BLOCK_BYTES) CopyMem (Dest, Line, G7_BLOCK_BYTES);
        G7Dirty[Block] = (UINT16)++G7Used;
        Line = Dest;
      }
    }
    if (Write) CopyMem (Line + Pos, Bytes, Size);
    else CopyMem (Bytes, Line + Pos, Size);
    Bytes += Size;
    Off += Size;
    Len -= Size;
  }
  return CSM_TRUE;
}

STATIC BOOLEAN
G7Mount (UEFI_CSM_HOST_CTX *H)
{
  EFI_PHYSICAL_ADDRESS Pool = 0;
  UINT8 Mbr[512];
  if (H->UsbHddBlk || H->NumVcpus != 1 || !H->AuraXferBase) return FALSE;
  if (H->Iso.Kind == ISO_SRC_HV_XFER && H->Iso.SizeBytes != 0) {
    H->CsmBootDeviceOrder = AURORA_CSM_BOOT_AUTO;
    DEBUG ((DEBUG_ERROR, "[G7] read-only optical media only\r\n"));
    return TRUE;
  }
  ZeroMem (&G7Source, sizeof (G7Source));
  if (!XferOpenBlk (&G7Source, H->AuraXferBase, "glass7.hdd")) return FALSE;
  if (G7Source.SizeBytes > (UINT64)G7_MAX_BLOCKS * G7_BLOCK_BYTES ||
      G7Source.SizeBytes % G7_BLOCK_BYTES ||
      EFI_ERROR (gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData,
                                     EFI_SIZE_TO_PAGES (G7_POOL_BYTES), &Pool))) return FALSE;
  H->RamDiskHdd = (UINT8 *)(UINTN)Pool;
  H->RamDiskHddSize = G7Source.SizeBytes;
  ZeroMem (G7Clean, sizeof (G7Clean));
  G7Dirty = (UINT16 *)(H->RamDiskHdd + G7_LINE_BYTES);
  ZeroMem (G7Dirty, G7_MAP_BYTES);
  G7Used = 0;
  if (!G7DiskIo (H, 0, sizeof (Mbr), Mbr, FALSE) || Mbr[510] != 0x55 || Mbr[511] != 0xaa)
    return FALSE;
  DEBUG ((DEBUG_ERROR, "[G7] volatile IDE, %lu MiB\r\n", H->RamDiskHddSize >> 20));
  return TRUE;
}
