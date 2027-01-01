/* SPDX-License-Identifier: MIT */
/* Glass7 J516c volatile CSM radio backend. BSP polling only.
 * Adapted from MIT Aurora GlassXP for standalone Glass7 NT6 x64 builds.
 *
 * Security & safety invariants:
 * - J516c-only identity (chip-id 0x6031, board-id 0x46, exact apcie0/dart regs).
 * - Single BSP only, zero USB/physical HDD exposure, Aura HvXfer required.
 * - Accepts both ISO_SRC_NONE (Glass7 raw glass7.hdd-only boot via G7Mount)
 *   and ISO_SRC_HV_XFER (optical boot), rejecting UEFI-file/NTFS media.
 * - G9Private is permanently TRUE (all captures/uploads/TempSave remain off).
 * - Ethernet datapath is unconditionally restricted to BOOTP/DHCP for Radio.mac
 *   (identical to GlassXP lab_join): non-DHCP TX/RX frames are dropped, RX drop
 *   buffers are wiped, and the first post-DHCPACK guest IPv4 source attempt is
 *   logged with a fixed marker and blocked.
 */
#include <Library/HobLib.h>
#include <IndustryStandard/WirelessHandoff.h>
#include "radio.h"
#include "G9Image.h"

#define G9_RC   0x580000000ULL
#define G9_EP   0x580100000ULL
#define G9_DART 0x594000000ULL
#define G9_DMA_SIZE 0x400000u
#define G9_L1_SLOT 16
static struct g9_hardware Radio;
static UINT64 G9Tables;
static BOOLEAN G9Pci, G9Dma, G9Ready, G9Dirty;
static UINT32 SavedBars[4], SavedBridge;
static UINT16 SavedCommand;
static const char *RadioPhase = "initialization";
static UINT32 RadioError;
static UINT8 G9Entropy[4096];
static UINT32 G9Available;

static void G9Wipe(VOID *p, UINTN n) {
  volatile UINT8 *b = (volatile UINT8 *)p;
  while (n--) *b++ = 0;
  MemoryFence();
}

void g9_delay_us(unsigned n) { MicroSecondDelay(n); }
g9_u64 g9_time_us(void) { return GetTimeInNanoSecond(GetPerformanceCounter()) / 1000; }
void *g9_alloc(g9_u64 n) { return n && n <= 32u * 1024u * 1024u ? AllocateZeroPool((UINTN)n) : NULL; }
void g9_free(void *p) { if (p) FreePool(p); }
void g9_stage(const char *s, unsigned code) {
  RadioPhase = s;
  RadioError = code;
  DEBUG((DEBUG_ERROR, "[G9WIFI] %a %08x\r\n", s, code));
}
void g9_log(const char *s, ...) { /* vendor trace can include private data */ (void)s; }

int g9_random(void *p, unsigned n) {
  if (!p || !n || n > G9Available) return 0;
  G9Available -= n;
  CopyMem(p, G9Entropy + G9Available, n);
  G9Wipe(G9Entropy + G9Available, n);
  return 1;
}
int g9_config_read(unsigned ofs, void *ptr, unsigned len) {
  if (!G9Pci || !ptr || ofs >= 4096u || len > 4096u - ofs) return 0;
  if (len == 4 && !(ofs & 3u)) { WriteUnaligned32((UINT32 *)ptr, MmioRead32(G9_EP + ofs)); return 4; }
  if (len == 2 && !(ofs & 1u)) { WriteUnaligned16((UINT16 *)ptr, MmioRead16(G9_EP + ofs)); return 2; }
  if (len == 1) { *(UINT8 *)ptr = MmioRead8(G9_EP + ofs); return 1; }
  return 0;
}
int g9_config_write(unsigned ofs, const void *ptr, unsigned len) {
  if (!G9Pci || !ptr || ofs >= 4096u || len > 4096u - ofs) return 0;
  if (ofs == 4 && len >= 2 && (ReadUnaligned16((const UINT16 *)ptr) & 4u) && !G9Dma) return 0;
  if (len == 4 && !(ofs & 3u)) { MmioWrite32(G9_EP + ofs, ReadUnaligned32((const UINT32 *)ptr)); return 4; }
  if (len == 2 && !(ofs & 1u)) { MmioWrite16(G9_EP + ofs, ReadUnaligned16((const UINT16 *)ptr)); return 2; }
  if (len == 1 && ofs >= 0x40) { MmioWrite8(G9_EP + ofs, *(const UINT8 *)ptr); return 1; }
  return 0;
}
static BOOLEAN G9Flush(void) {
  MmioWrite32(G9_DART + 0x80, 0x101);
  for (UINTN i = 0; i < 10000; i++) {
    if (!(MmioRead32(G9_DART + 0x80) & BIT31)) return TRUE;
    MicroSecondDelay(1);
  }
  return FALSE;
}
static UINT64 G9Pte(UINT64 pa) {
  return (0xfffULL << 40) | (((pa >> 14) & 0x3fffffffULL) << 10) | 1;
}
static BOOLEAN G9VerifyHandoff(void) {
  EFI_GUID key = NTASI_WIRELESS_DART_RESERVATION_HOB_GUID;
  VOID *hob = GetFirstGuidHob(&key);
  if (!hob || GET_GUID_HOB_DATA_SIZE(hob) < sizeof(NTASI_WIRELESS_DART_RESERVATION_HOB)) {
    RadioError = __LINE__;
    return FALSE;
  }
  CONST NTASI_WIRELESS_DART_RESERVATION_HOB *r = GET_GUID_HOB_DATA(hob);
  if (r->Signature != NTASI_WIRELESS_DART_RESERVATION_HOB_SIGNATURE ||
      r->Version != NTASI_WIRELESS_DART_RESERVATION_HOB_VERSION ||
      r->StructureSize != sizeof(*r) ||
      !r->ReservationBase || r->ReservationSize != 0x10000 ||
      !NtasiValidateWirelessHandoffV2(r->ReservationBase, (UINT32)r->ReservationSize, r->GuestMemoryTop)) {
    RadioError = __LINE__;
    return FALSE;
  }
  UINT64 base = r->ReservationBase;
  UINT32 ttbr = 1u | ((UINT32)((base >> 14) & 0xfffffff) << 2);
  if (MmioRead32(G9_DART + 0x1404) != ttbr || MmioRead32(G9_DART + 0x1004) != 1 ||
      !(MmioRead32(G9_DART + 0xc00) & 2) || (MmioRead32(G9_DART + 0x100) & BIT31) ||
      (MmioRead32(G9_DART + 0x80) & BIT31)) {
    RadioError = __LINE__;
    return FALSE;
  }
  UINT64 *l1 = (UINT64 *)(UINTN)base;
  if (l1[127] != G9Pte(base + 0x4000)) { RadioError = __LINE__; return FALSE; }
  for (UINTN i = 0; i < 2048; i++) {
    if (i != 127 && l1[i]) { RadioError = __LINE__; return FALSE; }
  }
  G9Tables = base;
  return TRUE;
}
static BOOLEAN G9MapArena(void) {
  if (!G9Tables || G9Dma || (MmioRead16(G9_EP + 4) & 4) || (MmioRead16(G9_EP + 4096 + 4) & 4)) return FALSE;
  UINT64 *l1 = (UINT64 *)(UINTN)G9Tables, *l2 = (UINT64 *)(UINTN)(G9Tables + 0x8000);
  for (UINTN i = 0; i < 2048; i++) if (l2[i] != 0) return FALSE;
  if (!Radio.arena || ((UINTN)Radio.arena & 0x3fff)) return FALSE;
  ZeroMem(Radio.arena, G9_DMA_SIZE);
  WriteBackInvalidateDataCacheRange(Radio.arena, G9_DMA_SIZE);
  for (UINTN i = 0; i < G9_DMA_SIZE / 0x4000; i++) l2[i] = G9Pte((UINTN)Radio.arena + (i << 14));
  WriteBackDataCacheRange(l2, 0x4000);
  l1[G9_L1_SLOT] = G9Pte((UINTN)l2);
  G9Dirty = TRUE;
  WriteBackDataCacheRange(l1, 0x4000);
  MemoryFence();
  G9Dma = G9Flush();
  return G9Dma;
}
int g9_master(void) {
  if (!G9Dma || !G9Pci || (MmioRead16(G9_EP + 4096 + 4) & 4) || (MmioRead32(G9_DART + 0x100) & BIT31)) return 0;
  MmioOr16(G9_EP + 4, 6);
  return (MmioRead16(G9_EP + 4) & 6) == 6;
}
static BOOLEAN G9PciAssign(void) {
  /* Match board, bridge bus, unowned endpoints and both native BAR sizes
     before assigning any decode windows. Leave Bluetooth quiescent. */
  if ((MmioRead32(G9_RC + 0x18) & 0xffffff) != 0x010100 || MmioRead32(G9_EP) != 0x443414e4 ||
      MmioRead32(G9_EP + 0x1000) != 0x5f7214e4 || (MmioRead16(G9_EP + 4) & 7) ||
      (MmioRead16(G9_EP + 0x1004) & 7)) {
    RadioError = __LINE__;
    return FALSE;
  }
  SavedCommand = MmioRead16(G9_RC + 4);
  SavedBridge = MmioRead32(G9_RC + 0x20);
  for (UINT32 i = 0; i < 4; i++) SavedBars[i] = MmioRead32(G9_EP + 16 + i * 4);
  if ((SavedBars[0] & 15) != 4 || (SavedBars[2] & 15) != 4) { RadioError = __LINE__; return FALSE; }
  for (UINT32 i = 0; i < 4; i += 2) {
    UINTN off = G9_EP + 16 + i * 4;
    MmioWrite32(off, MAX_UINT32);
    MmioWrite32(off + 4, MAX_UINT32);
    UINT32 lo = MmioRead32(off), hi = MmioRead32(off + 4);
    MmioWrite32(off + 4, SavedBars[i + 1]);
    MmioWrite32(off, SavedBars[i]);
    if (hi != MAX_UINT32 || (lo & ~15u) != (i ? 0xff000000u : 0xffff0000u)) {
      RadioError = __LINE__;
      return FALSE;
    }
  }
  G9Pci = TRUE;
  /* T6031 apcie0 non-prefetchable PCI bus [c0000000..c20fffff]. */
  MmioWrite32(G9_RC + 0x20, 0xc200c000);
  MmioWrite32(G9_EP + 0x14, 0);
  MmioWrite32(G9_EP + 0x10, 0xc2000000);
  MmioWrite32(G9_EP + 0x1c, 0);
  MmioWrite32(G9_EP + 0x18, 0xc0000000);
  if ((MmioRead32(G9_RC + 0x20) & 0xfff0fff0u) != 0xc200c000 ||
      MmioRead32(G9_EP + 0x10) != 0xc2000004 || MmioRead32(G9_EP + 0x18) != 0xc0000004 ||
      MmioRead32(G9_EP + 0x14) || MmioRead32(G9_EP + 0x1c)) {
    RadioError = __LINE__;
    return FALSE;
  }
  MmioOr16(G9_RC + 4, 6);
  MmioOr16(G9_EP + 4, 2);
  Radio.bar0 = (VOID *)(UINTN)0x5c2000000ULL;
  Radio.bar2 = (VOID *)(UINTN)0x5c0000000ULL;
  return (MmioRead16(G9_EP + 4) & 6) == 2 && (MmioRead16(G9_RC + 4) & 6) == 6;
}
int g9_dma_alloc(g9_u64 n, g9_u64 align, void **va, g9_u64 *pa) {
  if (!G9Tables || !G9Pci || Radio.arena || n != G9_DMA_SIZE || align != 0x4000 || !va || !pa) return 0;
  Radio.arena = AllocateAlignedPages(EFI_SIZE_TO_PAGES(G9_DMA_SIZE), 0x4000);
  if (!Radio.arena) return 0;
  *va = Radio.arena;
  *pa = (UINTN)Radio.arena;
  return 1;
}
int g9_dma_map(g9_u64 pa, g9_u64 n, g9_u64 *out) {
  if (!out || !pa || pa != (UINTN)Radio.arena || n != G9_DMA_SIZE || G9Dirty || pa > 0x40000000000ULL - n) return 0;
  if (!G9MapArena()) return 0;
  *out = Radio.arena_iova;
  return 1;
}
int g9_dma_unmap(g9_u64 addr, g9_u64 n) {
  if (!G9Pci || addr != Radio.arena_iova || n != G9_DMA_SIZE || (MmioRead16(G9_EP + 4) & 4)) return 0;
  if (G9Dirty) {
    UINT64 *l1 = (UINT64 *)(UINTN)G9Tables;
    l1[G9_L1_SLOT] = 0;
    WriteBackDataCacheRange(l1, 0x4000);
    MemoryFence();
    if (!G9Flush()) return 0;
    ZeroMem(l1 + 4096, 0x4000);
    WriteBackDataCacheRange(l1 + 4096, 0x4000);
    G9Dirty = FALSE;
    G9Dma = FALSE;
  }
  return 1;
}
void g9_dma_free(void *va, g9_u64 pa, g9_u64 n) {
  if (G9Dirty || G9Dma || va != Radio.arena || pa != (UINTN)va || n != G9_DMA_SIZE) return;
  if (Radio.arena) {
    ZeroMem(Radio.arena, G9_DMA_SIZE);
    FreeAlignedPages(Radio.arena, EFI_SIZE_TO_PAGES(G9_DMA_SIZE));
    Radio.arena = NULL;
  }
}

static UINT32 G9StatusCount, G9ScanCount;
static BOOLEAN G9AutoDone;
static UINT8 G9Cmd[88];
static BOOLEAN G9Pending;
static BOOLEAN G9Private = TRUE;
static UINT64 G9Begin;
static UINT32 G9Sent, G9Got, G9TxDhcp, G9RxDhcp;
static UINT8 GxpXid[4], GxpLease[4];
static BOOLEAN GxpDhcpSent, GxpAwaitSource;

static BOOLEAN G9IsAllowedL3Frame(const UINT8 *p, UINT32 n, BOOLEAN tx) {
  if (!p || n < 14u || n > 1514u) return FALSE;
  UINT16 ethType = (UINT16)(((UINT16)p[12] << 8) | (UINT16)p[13]);
  /* Allow IPv4 (0x0800), ARP (0x0806), and IPv6 (0x86DD) only;
     block EAPOL (0x888E), BCM events (0x886C), and raw L2 control frames. */
  if (ethType != 0x0800u && ethType != 0x0806u && ethType != 0x86DDu) return FALSE;
  if (tx && CompareMem(p + 6, Radio.mac, 6) != 0) return FALSE;
  return TRUE;
}
static BOOLEAN G9IsDhcp(const UINT8 *p, UINT32 n, UINT32 port) {
  return n >= 42 && p[12] == 8 && p[13] == 0 && p[14] == 0x45 && p[23] == 17 &&
    !p[36] && p[37] == port;
}
static BOOLEAN GxpLeaseFrame(const UINT8 *p, UINT32 n, BOOLEAN tx) {
  if (n < 285 || !G9IsDhcp(p, n, tx ? 67 : 68) || p[34] || p[35] != (tx ? 68 : 67) ||
      (p[20] & 0x3f) || p[21] || p[42] != (tx ? 1 : 2) || p[43] != 1 || p[44] != 6 ||
      CompareMem(p + 70, Radio.mac, 6) || p[278] != 99 || p[279] != 130 ||
      p[280] != 83 || p[281] != 99) return FALSE;
  UINT32 udp = ((UINT32)p[38] << 8) | p[39];
  UINT32 ip = ((UINT32)p[16] << 8) | p[17];
  if (udp < 251u || ip != udp + 20u || n != ip + 14u) return FALSE;
  return tx ? !CompareMem(p + 6, Radio.mac, 6) :
              (GxpDhcpSent && !CompareMem(p + 46, GxpXid, 4));
}

#include "G9Lease.inc"

static VOID G9ResetGuest(VOID) {
  G9Pending = FALSE;
  G9Wipe(G9Cmd, sizeof(G9Cmd));
  GxpDhcpSent = FALSE;
  GxpAwaitSource = FALSE;
  G9LeaseReported = FALSE;
  G9Wipe(GxpXid, sizeof(GxpXid));
  G9Wipe(GxpLease, sizeof(GxpLease));
}

static VOID G9Shutdown(VOID) {
  G9ResetGuest();
  if (G9Ready) { g9_stop(); G9Ready = FALSE; }
  if (G9Pci) {
    MmioAnd16(G9_EP + 4, (UINT16)~7u);
    if ((MmioRead16(G9_EP + 4) & 7) != 0) { g9_stage("quiesce", 1); return; }
    MicroSecondDelay(1000);
  }
  if (G9Dirty && !g9_dma_unmap(Radio.arena_iova, G9_DMA_SIZE)) { g9_stage("DMA drain", 1); return; }
  if (Radio.arena) g9_dma_free(Radio.arena, (UINTN)Radio.arena, G9_DMA_SIZE);
  if (G9Pci) {
    for (INTN i = 3; i >= 0; i--) MmioWrite32(G9_EP + 16 + i * 4, SavedBars[i]);
    MmioWrite32(G9_RC + 0x20, SavedBridge);
    MmioWrite16(G9_RC + 4, SavedCommand);
    G9Pci = FALSE;
  }
}

static BOOLEAN G9Board(VOID) {
  dt_node_t *chosen = dt_get("/chosen"), *wlan = dt_get("/arm-io/wlan"),
            *ap = dt_get("/arm-io/apcie0"), *dart = dt_get("/arm-io/dart-apcie0");
  UINTN n = 0;
  UINT64 a = 0, b = 0;
  if (!chosen || !ap || !dart || dt_node_reg(ap, 0, &a, &b) != 0 || a != G9_RC || b < 0x102000 ||
      dt_node_reg(dart, 0, &a, &b) != 0 || a != G9_DART || b < 0x1410) {
    RadioError = __LINE__;
    return FALSE;
  }
  CONST UINT32 *chip = dt_prop(chosen, "chip-id", &n);
  if (!chip || n < 4 || ReadUnaligned32(chip) != 0x6031) { RadioError = __LINE__; return FALSE; }
  CONST UINT32 *board = dt_prop(chosen, "board-id", &n);
  if (!board || n < 4 || ReadUnaligned32(board) != 0x46) { RadioError = __LINE__; return FALSE; }
  UINT8 *mac = dt_prop(chosen, "mac-address-wifi0", &n);
  if ((!mac || n < 6) && wlan) mac = dt_prop(wlan, "local-mac-address", &n);
  if (mac && n >= 6 && !(mac[0] & 1) && !IsZeroBuffer(mac, 6)) CopyMem(Radio.mac, mac, 6);
  return TRUE;
}
static VOID G9Startup(UEFI_CSM_HOST_CTX *H) {
  UEFI_ISO_BACKING file;
  ZeroMem(&file, sizeof(file));
  g9_stage("board checks", 0);
  /* Glass7 HDD-only boot leaves H->Iso.Kind == ISO_SRC_NONE while G7Source
     serves glass7.hdd over H->AuraXferBase. Still refuse USB/physical disks
     and non-HvXfer ISOs. */
  if (H->NumVcpus != 1 || H->UsbHddBlk != NULL || H->AuraXferBase == 0ULL ||
      (H->Iso.Kind != ISO_SRC_NONE && H->Iso.Kind != ISO_SRC_HV_XFER) || !G9Board()) {
    g9_stage("board identity", RadioError ? RadioError : 1);
    return;
  }
  g9_stage("wireless handoff", 0);
  if (!G9VerifyHandoff()) { g9_stage("DART handoff", RadioError ? RadioError : 1); return; }
  g9_stage("loading package", 0);
  if (!XferOpenBlk(&file, H->AuraXferBase, "j516wifi.bin")) { g9_stage("radio package", 1); return; }
  UINT8 *image = g9_alloc(G9_IMAGE_BYTES);
  BOOLEAN valid = image && file.SizeBytes == G9_IMAGE_BYTES && XferPreadRaw(&file, 0, G9_IMAGE_BYTES, image);
  MmioWrite32(file.XferBase + AURORA_XFER_REG_TAG, file.XferStreamTag);
  MmioWrite32(file.XferBase + AURORA_XFER_REG_CMD, AURORA_XFER_CMD_CLOSE);
  if (!valid) g9_stage("radio read", 1);
  else if (!G9PciAssign()) g9_stage("PCI ownership", RadioError ? RadioError : 1);
  else {
    Radio.arena_iova = (UINT64)G9_L1_SLOT << 25;
    g9_stage("PCI and DART ready", 0);
    CopyMem(G9Entropy, image + G9_IMAGE_BYTES - sizeof(G9Entropy), sizeof(G9Entropy));
    G9Available = sizeof(G9Entropy);
    G9Ready = (BOOLEAN)g9_start(&Radio, image, G9_IMAGE_BYTES);
    G9Available = 0;
    G9Wipe(G9Entropy, sizeof(G9Entropy));
  }
  if (image) { G9Wipe(image, G9_IMAGE_BYTES); g9_free(image); }
  if (!G9Ready) G9Shutdown();
}

static CSM_BOOL WebSend(void *ctx, const CSM_U8 *req, CSM_U32 n) {
  (void)ctx;
  G9Wipe(G9Cmd, sizeof(G9Cmd));
  G9Pending = FALSE;
#if defined(G7_RADIO_READONLY_CONTROL) && G7_RADIO_READONLY_CONTROL
  if (n < 20 || n > 84 || (CsmReadLe32(req + 8) != 4u && CsmReadLe32(req + 8) != 6u)) {
    DEBUG((DEBUG_ERROR, "[GXP] lab control denied\r\n"));
    return 0;
  }
#else
  if (n < 20 || n > 84 || CsmReadLe32(req + 8) < 4u || CsmReadLe32(req + 8) > 7u) return 0;
#endif
  G9Private = TRUE;
  if (CsmReadLe32(req + 8) == 6u) G9StatusCount++;
  if (CsmReadLe32(req + 8) == 4u) G9ScanCount++;
  G9AutoDone = TRUE;
  CopyMem(G9Cmd, req, n);
  G9Begin = g9_time_us();
  G9Pending = TRUE;
  return 1;
}
static CSM_U32 WebPoll(void *ctx, CSM_U32 seq, CSM_U8 *out) {
  (void)ctx;
  if (!G9Pending || CsmReadLe32(G9Cmd + 4) != seq) return ~0u;
  ZeroMem(out, 6432);
  char *status = (char *)out + 2080;
  int kind = 3;
  if (!G9Ready) AsciiSPrint(status, 256, "Built-in Wi-Fi unavailable at %a (0x%08x).", RadioPhase, RadioError);
  else if (g9_time_us() - G9Begin > 25000000ULL) AsciiStrCpyS(status, 256, "The Wi-Fi radio timed out.");
  else {
    kind = g9_request(CsmReadLe32(G9Cmd + 8), CsmReadLe32(G9Cmd + 12), CsmReadLe32(G9Cmd + 16),
                      (char *)G9Cmd + 20, (char *)out + 32, status, (char *)out + 2336);
    if (kind == 0) return 0;
    if (CsmReadLe32(G9Cmd + 8) == 6u && kind == 3) {
      DEBUG((DEBUG_ERROR, "[GXP] guest radio status\r\n"));
    }
    if (kind == 2) DEBUG((DEBUG_ERROR, "[G9WIFI] scan complete. Results present=%u\r\n", out[2336] != 0));
  }
  G9Pending = FALSE;
  G9Wipe(G9Cmd, sizeof(G9Cmd));
  CsmWriteLe32(out, 0x42573947);
  CsmWriteLe32(out + 4, seq);
  CsmWriteLe32(out + 8, (UINT32)kind);
  return 6432;
}
static VOID G9Service(VOID) {
  static UINT64 next;
  if (!G9Ready) return;
  UINT64 now = g9_time_us();
  if (now >= next) {
#if defined(G7_RADIO_FULL_NET) && G7_RADIO_FULL_NET
    next = now + 250;
#else
    next = now + 2000;
#endif
    if (MmioRead32(G9_DART + 0x100) & BIT31) {
      g9_stage("DART fault", 1);
      G9Ready = FALSE;
      G9Shutdown();
      return;
    }
    g9_tick();
    static UINT32 prevTx, prevRx;
    static UINT64 report;
    if (now >= report && (prevTx != G9Sent || prevRx != G9Got)) {
      DEBUG((DEBUG_ERROR, "[G9WIFI] packets tx=%u rx=%u DHCP tx=%u rx=%u\r\n", G9Sent, G9Got, G9TxDhcp, G9RxDhcp));
      prevTx = G9Sent;
      prevRx = G9Got;
      report = now + 15000000ULL;
    }
    if (!G9AutoDone && !G9Pending) {
      static CHAR8 gen[2048], msg[256], list[4096];
      int r = g9_request(4, 0, 0, "", gen, msg, list);
      if (r) {
        UINT32 count = 0;
        for (UINTN i = 0; i < sizeof(list) && list[i]; i++) if (list[i] == 10) count++;
        DEBUG((DEBUG_ERROR, "[G9WIFI] first radio scan response=%u rows=%u\r\n", (UINT32)r, count));
        G9Wipe(gen, sizeof(gen));
        G9Wipe(list, sizeof(list));
        G9Wipe(msg, sizeof(msg));
        G9AutoDone = TRUE;
      }
    }
  }
  if (G9Pending && now - G9Begin > 30000000ULL) {
    G9Wipe(G9Cmd, sizeof(G9Cmd));
    G9Pending = FALSE;
  }
}
static CSM_BOOL G9Tx(void *c, const CSM_U8 *p, CSM_U32 n) {
  (void)c;
#if defined(G7_RADIO_FULL_NET) && G7_RADIO_FULL_NET
  if (!G9IsAllowedL3Frame(p, n, TRUE)) return 0;
  if (!G9Ready || !g9_tx(p, n)) return 0;
  G9Sent++;
  if (GxpLeaseFrame(p, n, TRUE)) {
    CopyMem(GxpXid, p + 46, 4);
    GxpDhcpSent = TRUE;
    G9TxDhcp++;
  }
  return 1;
#else
  if (!GxpLeaseFrame(p, n, TRUE)) {
    if (GxpAwaitSource && n >= 34 && !CompareMem(p + 6, Radio.mac, 6) &&
        p[12] == 8 && p[13] == 0 && p[14] == 0x45 &&
        !CompareMem(p + 26, GxpLease, 4)) {
      DEBUG((DEBUG_ERROR, "[GXP] Guest used leased IPv4 source (blocked)\r\n"));
      G9Wipe(GxpLease, sizeof(GxpLease));
      GxpAwaitSource = FALSE;
    }
    return 0;
  }
  if (!G9Ready || !g9_tx(p, n)) return 0;
  CopyMem(GxpXid, p + 46, 4);
  GxpDhcpSent = TRUE;
  G9Sent++;
  G9TxDhcp++;
  return 1;
#endif
}
static CSM_U32 G9Rx(void *c, CSM_U8 *p, CSM_U32 n) {
  (void)c;
  UINT32 len = G9Ready ? g9_rx(p, n) : 0;
#if defined(G7_RADIO_FULL_NET) && G7_RADIO_FULL_NET
  if (len && (len > n || !G9IsAllowedL3Frame(p, len, FALSE))) {
    if (p) G9Wipe(p, len <= n ? len : n);
    return 0;
  }
  if (len) {
    if (GxpLeaseFrame(p, len, FALSE)) {
      G9LeaseEvent(p, len);
      G9RxDhcp++;
    }
    G9Got++;
  }
  return len;
#else
  if (len && (len > n || !GxpLeaseFrame(p, len, FALSE))) {
    if (p) G9Wipe(p, len <= n ? len : n);
    return 0;
  }
  if (len) {
    G9LeaseEvent(p, len);
    G9Got++;
    G9RxDhcp++;
  }
  return len;
#endif
}
static CSM_BOOL G9Link(void *c) { (void)c; return G9Ready && g9_link(); }
static void G9Mac(void *c, CSM_U8 p[6]) { (void)c; CopyMem(p, Radio.mac, 6); }

/* The only permitted allocation is the existing, dedicated 4 MiB
   translation. Radio shutdown retracts it before releasing the pages. */
void g9_dma_sync_for_device(void *p, g9_u64 size) {
  (void)p;
  (void)size;
  __asm__ volatile("dsb sy" ::: "memory");
}
void g9_dma_sync_for_cpu(void *p, g9_u64 size) {
  (void)p;
  (void)size;
  __asm__ volatile("dsb sy" ::: "memory");
}
