/*
 * Glass7 Native NT 6.0 - 6.3 AMD64 NDIS 6.0 Ethernet Miniport Driver (g7net.sys)
 *
 * Targets: Windows Vista x64 (NT 6.0), Windows 7 x64 (NT 6.1),
 *          Windows 8.1 x64 (NT 6.3).
 *
 * Connects Windows TCP/IP & DHCP to the Apple built-in Wi-Fi data path
 * (G9Tx / G9Rx / G9Link / G9Mac) presented by Mu / Aura NT desktop firmware
 * through the virtual AMD PCnet-PCI (Am79C970, PCI\VEN_1022&DEV_2000) NIC at
 * slot 00:03.0.
 *
 * Architecture & Safety Invariants:
 * - Native NDIS 6.0 (Major=6, Minor=0, Revision 1 structs): works natively across
 *   all of NT 6.0-6.3 without NDIS 5.x compatibility layers or internal
 *   NDIS_MINIPORT_BLOCK offsets.
 * - Strict PCI identity gate: verifies exact VEN=1022, DEV=2000, Class=02/00,
 *   HeaderType=0 via NdisMGetBusData before claiming any resources. Never
 *   touches Intel e1000, USB, host networking, or Wi-Fi control ports.
 * - 32-bit DMA enforcement: registers SG DMA with Flags=0 (32-bit addressing)
 *   and explicitly verifies HighPart==0, LowPart+Total<=0xFFFFFFFF, and 16-byte
 *   alignment required by PCnet SWSTYLE=2 and AuroraCsm PcnetDmaRangeValid.
 * - SMP & DIRQL safe: serializes all post-init RAP/CSR/BCR register accesses
 *   through NdisMSynchronizeWithInterruptEx so shared PCI IRQ 11 ISR cannot
 *   corrupt RAP on UP or SMP guests.
 * - Privacy & zero-logging: zero DbgPrint / EventLog calls; zero address,
 *   identifier, or secret logging; scrubs DMA & RX memory on reset and halt.
 * - Freestanding Ring 0: imports strictly Vista-baseline NDIS.SYS exports and
 *   HAL.DLL!KeStallExecutionProcessor; zero CRT, zero FPU/MMX/SSE, zero
 *   GlassXP / Glass9x dependencies.
 */
#ifndef G7NET_HOST_E2E
#include "ndis6_abi.h"
#endif

#define G7NET_TAG               0x4E374741u /* 'AG7N' */
#define G7NET_ETH_HDR_LEN       14u
#define G7NET_ETH_MIN_FRAME     60u
#define G7NET_ETH_MAX_FRAME     1514u
#define G7NET_ETH_MTU           1500u
#define G7NET_MAX_MCAST         64u
#define G7NET_LINK_SPEED_BPS    100000000ULL /* 100 Mbps nominal Ethernet */
#define G7NET_LINK_SPEED_100BPS 1000000u     /* Units of 100 bps for OID_GEN_LINK_SPEED */

#define G7NET_PCI_VEN_AMD       0x1022u
#define G7NET_PCI_DEV_PCNET     0x2000u

/* Contiguous 32-bit DMA layout (520 KiB, 16-byte / 4 KiB aligned) sized for burst TCP. */
#define G7NET_RING_LEN          128u
#define G7NET_RING_MASK         (G7NET_RING_LEN - 1u)
#define G7NET_RING_LOG2         7u
#define G7NET_BUF_STRIDE        2048u
#define G7NET_PCNET_RX_CAP      1536u
#define G7NET_RX_NBL_COUNT      256u

#define G7NET_OFF_INITBLK       0x00000u
#define G7NET_OFF_RXRING        0x00100u
#define G7NET_OFF_TXRING        0x01000u
#define G7NET_OFF_RXBUFS        0x02000u
#define G7NET_OFF_TXBUFS        (G7NET_OFF_RXBUFS + G7NET_RING_LEN * G7NET_BUF_STRIDE)
#define G7NET_DMA_TOTAL         (G7NET_OFF_TXBUFS + G7NET_RING_LEN * G7NET_BUF_STRIDE)

/* AMD PCnet-PCI (Am79C970) DWIO / WIO register offsets and bits */
#define PCNET_DWIO_RDP          0x10u
#define PCNET_DWIO_RAP          0x14u
#define PCNET_DWIO_RST          0x18u
#define PCNET_DWIO_BDP          0x1Cu
#define PCNET_WIO_RST           0x14u

#define PCNET_CSR0_INIT         0x0001u
#define PCNET_CSR0_STRT         0x0002u
#define PCNET_CSR0_STOP         0x0004u
#define PCNET_CSR0_TDMD         0x0008u
#define PCNET_CSR0_TXON         0x0010u
#define PCNET_CSR0_RXON         0x0020u
#define PCNET_CSR0_INEA         0x0040u
#define PCNET_CSR0_INTR         0x0080u
#define PCNET_CSR0_IDON         0x0100u
#define PCNET_CSR0_TINT         0x0200u
#define PCNET_CSR0_RINT         0x0400u
#define PCNET_CSR0_MERR         0x0800u
#define PCNET_CSR0_MISS         0x1000u
#define PCNET_CSR0_W1C          0x7F00u
#define PCNET_CSR3_IDONM        0x0100u
#define PCNET_BCR4_LNKSE_PSE    0x00C0u
#define PCNET_BCR4_LEDOUT       0x8000u
#define PCNET_BCR20_SWSTYLE2    0x0002u
#define PCNET_BCR20_SSIZE32     0x0100u
#define PCNET_MODE_DRCVBC       0x4000u
#define PCNET_MODE_PROM         0x8000u

/* Standard 64-byte PCI Type 0 configuration header */
typedef struct _G7NET_PCI_HDR {
    USHORT VendorID;
    USHORT DeviceID;
    USHORT Command;
    USHORT Status;
    UCHAR  RevisionID;
    UCHAR  ProgIf;
    UCHAR  SubClass;
    UCHAR  BaseClass;
    UCHAR  CacheLineSize;
    UCHAR  LatencyTimer;
    UCHAR  HeaderType;
    UCHAR  BIST;
    ULONG  Bar[6];
    ULONG  CIS;
    USHORT SubVendorID;
    USHORT SubSystemID;
    ULONG  ROMBase;
    UCHAR  CapPtr;
    UCHAR  Res1[3];
    ULONG  Res2;
    UCHAR  IntLine;
    UCHAR  IntPin;
    UCHAR  MinGrant;
    UCHAR  MaxLatency;
} G7NET_PCI_HDR;
_Static_assert(sizeof(G7NET_PCI_HDR) == 64u, "G7NET_PCI_HDR size");

/* PCnet 32-bit SWSTYLE=2 Init Block (28 bytes) and 16-byte TX/RX descriptor */
typedef struct _PCNET_INIT_BLK32 {
    USHORT Mode;
    UCHAR  Rlen;
    UCHAR  Tlen;
    UCHAR  Padr[6];
    USHORT Reserved;
    UCHAR  Ladrf[8];
    ULONG  Rdra;
    ULONG  Tdra;
} PCNET_INIT_BLK32;
_Static_assert(sizeof(PCNET_INIT_BLK32) == 28u, "PCNET_INIT_BLK32 size");

typedef struct _PCNET_DESC32 {
    ULONG Addr;
    ULONG Status;
    ULONG Misc;
    ULONG Reserved;
} PCNET_DESC32;
_Static_assert(sizeof(PCNET_DESC32) == 16u, "PCNET_DESC32 size");
_Static_assert((G7NET_RING_LEN & (G7NET_RING_LEN - 1u)) == 0u, "G7NET_RING_LEN pow2");
_Static_assert(G7NET_OFF_RXRING + G7NET_RING_LEN * sizeof(PCNET_DESC32) <= G7NET_OFF_TXRING, "RXRING overlap");
_Static_assert(G7NET_OFF_TXRING + G7NET_RING_LEN * sizeof(PCNET_DESC32) <= G7NET_OFF_RXBUFS, "TXRING overlap");
_Static_assert((G7NET_OFF_RXRING & 0x0Fu) == 0u && (G7NET_OFF_TXRING & 0x0Fu) == 0u, "Ring 16B align");

/* Pre-allocated NDIS 6.0 RX buffer/MDL/NBL slot */
typedef struct _G7NET_RX_SLOT {
    PNET_BUFFER_LIST Nbl;
    PMDL             Mdl;
    PUCHAR           Buf;
} G7NET_RX_SLOT;

typedef struct _G7NET_ADAPTER {
    NDIS_HANDLE           AdapterHandle;
    NDIS_HANDLE           DmaHandle;
    NDIS_HANDLE           InterruptHandle;

    /* Hardware BAR0 I/O (primary) or BAR1 MMIO (fallback) */
    PVOID                 IoPortBase;
    UINT                  IoPortStart;
    UINT                  IoPortLen;
    BOOLEAN               IoRegistered;

    PUCHAR                MmioBase;
    UINT                  MmioLen;
    BOOLEAN               MmioMapped;
    BOOLEAN               UseMmio;

    /* Contiguous 32-bit DMA shared memory */
    PUCHAR                DmaVirt;
    NDIS_PHYSICAL_ADDRESS DmaPhys;

    /* TX / RX hardware ring cursors */
    ULONG                 RxCons;
    ULONG                 TxProd;
    ULONG                 TxCons;
    ULONG                 TxInFlight;
    PNET_BUFFER_LIST      TxNbls[G7NET_RING_LEN];
    ULONG                 TxFrameLen[G7NET_RING_LEN];
    UCHAR                 TxFrameClass[G7NET_RING_LEN]; /* 0=ucast, 1=mcast, 2=bcast */

    /* Pre-allocated NDIS 6.0 RX NBL pool & sync low-water fallback slot */
    NDIS_HANDLE           RxNblPool;
    G7NET_RX_SLOT         RxSlots[G7NET_RX_NBL_COUNT];
    ULONG                 RxFreeStack[G7NET_RX_NBL_COUNT];
    ULONG                 RxFreeTop;
    G7NET_RX_SLOT         RxSyncSlot;

    /* Lifecycle & synchronization */
    NDIS_SPIN_LOCK        Lock;
    BOOLEAN               LockInit;
    BOOLEAN               HwRunning;
    BOOLEAN               Paused;
    BOOLEAN               PausePending;
    BOOLEAN               Halting;
    volatile BOOLEAN      InDpc;
    BOOLEAN               DpcRescan;
    ULONG                 DpcCount;
    volatile ULONG        IsrRxMiss;
    ULONG                 DpcRxMissSeen;
    ULONG                 OutstandingRx;

    /* Addressing, filter & link state */
    UCHAR                 PermMac[6];
    UCHAR                 CurrMac[6];
    ULONG                 PacketFilter;
    ULONG                 Lookahead;
    ULONG                 McastCount;
    UCHAR                 McastList[G7NET_MAX_MCAST][6];
    BOOLEAN               LinkUp;
    BOOLEAN               MediaIndicated;

    /* 64-bit NDIS 6.0 statistics */
    ULONG64               TxUcastPkts;
    ULONG64               TxMcastPkts;
    ULONG64               TxBcastPkts;
    ULONG64               TxUcastBytes;
    ULONG64               TxMcastBytes;
    ULONG64               TxBcastBytes;
    ULONG64               TxErr;
    ULONG64               TxDiscards;

    ULONG64               RxUcastPkts;
    ULONG64               RxMcastPkts;
    ULONG64               RxBcastPkts;
    ULONG64               RxUcastBytes;
    ULONG64               RxMcastBytes;
    ULONG64               RxBcastBytes;
    ULONG64               RxErr;
    ULONG64               RxDiscards;
} G7NET_ADAPTER, *PG7NET_ADAPTER;

typedef struct _G7NET_SYNC_CTX {
    PG7NET_ADAPTER Adapter;
    BOOLEAN        Result;
} G7NET_SYNC_CTX;

static NDIS_HANDLE g_G7NetDriverHandle = NULL;

static const NDIS_OID g_G7NetSupportedOids[] = {
    OID_GEN_SUPPORTED_LIST,
    OID_GEN_HARDWARE_STATUS,
    OID_GEN_MEDIA_SUPPORTED,
    OID_GEN_MEDIA_IN_USE,
    OID_GEN_PHYSICAL_MEDIUM,
    OID_GEN_PHYSICAL_MEDIUM_EX,
    OID_GEN_MAXIMUM_LOOKAHEAD,
    OID_GEN_MAXIMUM_FRAME_SIZE,
    OID_GEN_LINK_SPEED,
    OID_GEN_MAX_LINK_SPEED,
    OID_GEN_LINK_STATE,
    OID_GEN_LINK_PARAMETERS,
#ifdef OID_GEN_MEDIA_DUPLEX_STATE
    OID_GEN_MEDIA_DUPLEX_STATE,
#endif
#ifdef OID_GEN_TRANSMIT_QUEUE_LENGTH
    OID_GEN_TRANSMIT_QUEUE_LENGTH,
#endif
    OID_GEN_INTERRUPT_MODERATION,
    OID_GEN_TRANSMIT_BUFFER_SPACE,
    OID_GEN_RECEIVE_BUFFER_SPACE,
    OID_GEN_TRANSMIT_BLOCK_SIZE,
    OID_GEN_RECEIVE_BLOCK_SIZE,
    OID_GEN_VENDOR_ID,
    OID_GEN_VENDOR_DESCRIPTION,
    OID_GEN_VENDOR_DRIVER_VERSION,
    OID_GEN_CURRENT_PACKET_FILTER,
    OID_GEN_CURRENT_LOOKAHEAD,
    OID_GEN_DRIVER_VERSION,
    OID_GEN_MAXIMUM_TOTAL_SIZE,
    OID_GEN_MAC_OPTIONS,
    OID_GEN_MEDIA_CONNECT_STATUS,
    OID_GEN_MAXIMUM_SEND_PACKETS,
    OID_GEN_XMIT_OK,
    OID_GEN_RCV_OK,
    OID_GEN_XMIT_ERROR,
    OID_GEN_RCV_ERROR,
    OID_GEN_RCV_NO_BUFFER,
    OID_GEN_STATISTICS,
    OID_802_3_PERMANENT_ADDRESS,
    OID_802_3_CURRENT_ADDRESS,
    OID_802_3_MULTICAST_LIST,
    OID_802_3_MAXIMUM_LIST_SIZE,
    OID_802_3_RCV_ERROR_ALIGNMENT,
    OID_802_3_XMIT_ONE_COLLISION,
    OID_802_3_XMIT_MORE_COLLISIONS
};

#define G7NET_GEN_SUPPORTED_STATS \
    (NDIS_STATISTICS_XMIT_OK_SUPPORTED | \
     NDIS_STATISTICS_RCV_OK_SUPPORTED | \
     NDIS_STATISTICS_XMIT_ERROR_SUPPORTED | \
     NDIS_STATISTICS_RCV_ERROR_SUPPORTED | \
     NDIS_STATISTICS_RCV_NO_BUFFER_SUPPORTED | \
     NDIS_STATISTICS_DIRECTED_BYTES_XMIT_SUPPORTED | \
     NDIS_STATISTICS_DIRECTED_FRAMES_XMIT_SUPPORTED | \
     NDIS_STATISTICS_MULTICAST_BYTES_XMIT_SUPPORTED | \
     NDIS_STATISTICS_MULTICAST_FRAMES_XMIT_SUPPORTED | \
     NDIS_STATISTICS_BROADCAST_BYTES_XMIT_SUPPORTED | \
     NDIS_STATISTICS_BROADCAST_FRAMES_XMIT_SUPPORTED | \
     NDIS_STATISTICS_DIRECTED_BYTES_RCV_SUPPORTED | \
     NDIS_STATISTICS_DIRECTED_FRAMES_RCV_SUPPORTED | \
     NDIS_STATISTICS_MULTICAST_BYTES_RCV_SUPPORTED | \
     NDIS_STATISTICS_MULTICAST_FRAMES_RCV_SUPPORTED | \
     NDIS_STATISTICS_BROADCAST_BYTES_RCV_SUPPORTED | \
     NDIS_STATISTICS_BROADCAST_FRAMES_RCV_SUPPORTED)

#define G7NET_OID_STATS_VALID_FLAGS \
    (NDIS_STATISTICS_FLAGS_VALID_DIRECTED_FRAMES_RCV | \
     NDIS_STATISTICS_FLAGS_VALID_MULTICAST_FRAMES_RCV | \
     NDIS_STATISTICS_FLAGS_VALID_BROADCAST_FRAMES_RCV | \
     NDIS_STATISTICS_FLAGS_VALID_BYTES_RCV | \
     NDIS_STATISTICS_FLAGS_VALID_RCV_DISCARDS | \
     NDIS_STATISTICS_FLAGS_VALID_RCV_ERROR | \
     NDIS_STATISTICS_FLAGS_VALID_DIRECTED_FRAMES_XMIT | \
     NDIS_STATISTICS_FLAGS_VALID_MULTICAST_FRAMES_XMIT | \
     NDIS_STATISTICS_FLAGS_VALID_BROADCAST_FRAMES_XMIT | \
     NDIS_STATISTICS_FLAGS_VALID_BYTES_XMIT | \
     NDIS_STATISTICS_FLAGS_VALID_XMIT_ERROR | \
     NDIS_STATISTICS_FLAGS_VALID_XMIT_DISCARDS | \
     NDIS_STATISTICS_FLAGS_VALID_DIRECTED_BYTES_RCV | \
     NDIS_STATISTICS_FLAGS_VALID_MULTICAST_BYTES_RCV | \
     NDIS_STATISTICS_FLAGS_VALID_BROADCAST_BYTES_RCV | \
     NDIS_STATISTICS_FLAGS_VALID_DIRECTED_BYTES_XMIT | \
     NDIS_STATISTICS_FLAGS_VALID_MULTICAST_BYTES_XMIT | \
     NDIS_STATISTICS_FLAGS_VALID_BROADCAST_BYTES_XMIT)

/* Freestanding byte zero/copy/barrier helpers (zero CRT imports) */
static VOID
g7_zero(PVOID dst, ULONG len)
{
    volatile UCHAR *p = (volatile UCHAR *)dst;
    while (len > 0u) {
        *p++ = 0u;
        --len;
    }
}

static VOID
g7_copy(PVOID dst, const VOID *src, ULONG len)
{
    UCHAR *d = (UCHAR *)dst;
    const UCHAR *s = (const UCHAR *)src;
    while (len > 0u) {
        *d++ = *s++;
        --len;
    }
}

static VOID
g7_barrier(VOID)
{
    __asm__ __volatile__("" ::: "memory");
}

static BOOLEAN
g7_mac_valid(const UCHAR mac[6])
{
    ULONG i;
    if ((mac[0] & 0x01u) != 0u) {
        return FALSE;
    }
    for (i = 0u; i < 6u; ++i) {
        if (mac[i] != 0u) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN
g7_mac_eq(const UCHAR a[6], const UCHAR b[6])
{
    return (a[0] == b[0] && a[1] == b[1] && a[2] == b[2] &&
            a[3] == b[3] && a[4] == b[4] && a[5] == b[5]) ? TRUE : FALSE;
}

static UCHAR
g7_classify_dst_mac(const UCHAR *frame)
{
    if (frame[0] == 0xFFu && frame[1] == 0xFFu && frame[2] == 0xFFu &&
        frame[3] == 0xFFu && frame[4] == 0xFFu && frame[5] == 0xFFu) {
        return 2u; /* Broadcast */
    }
    if ((frame[0] & 0x01u) != 0u) {
        return 1u; /* Multicast */
    }
    return 0u; /* Unicast */
}

static BOOLEAN
g7_rx_filter_accept(PG7NET_ADAPTER a, const UCHAR *frame, UCHAR cls)
{
    ULONG pf = a->PacketFilter;
    ULONG i;
    if (pf == 0u) {
        return FALSE;
    }
    if ((pf & NDIS_PACKET_TYPE_PROMISCUOUS) != 0u) {
        return TRUE;
    }
    if (cls == 2u) {
        return ((pf & NDIS_PACKET_TYPE_BROADCAST) != 0u) ? TRUE : FALSE;
    }
    if (cls == 1u) {
        if ((pf & NDIS_PACKET_TYPE_ALL_MULTICAST) != 0u) {
            return TRUE;
        }
        if ((pf & NDIS_PACKET_TYPE_MULTICAST) == 0u) {
            return FALSE;
        }
        for (i = 0u; i < a->McastCount && i < G7NET_MAX_MCAST; ++i) {
            if (g7_mac_eq(frame, a->McastList[i])) {
                return TRUE;
            }
        }
        return FALSE;
    }
    if ((pf & NDIS_PACKET_TYPE_DIRECTED) == 0u) {
        return FALSE;
    }
    return g7_mac_eq(frame, a->CurrMac);
}

/* ------------------------------------------------------------------------- */
/* AMD PCnet-PCI (1022:2000) hardware primitives (BAR0 I/O or BAR1 MMIO)     */
/* ------------------------------------------------------------------------- */

static UCHAR
pcnet_rd8(PG7NET_ADAPTER a, ULONG off)
{
    if (a->UseMmio) {
        return *(volatile UCHAR *)(a->MmioBase + off);
    }
    return READ_PORT_UCHAR((PUCHAR)a->IoPortBase + off);
}

static USHORT
pcnet_rd16(PG7NET_ADAPTER a, ULONG off)
{
    if (a->UseMmio) {
        return *(volatile USHORT *)(a->MmioBase + off);
    }
    return READ_PORT_USHORT((PUSHORT)((PUCHAR)a->IoPortBase + off));
}

static ULONG
pcnet_rd32(PG7NET_ADAPTER a, ULONG off)
{
    if (a->UseMmio) {
        return *(volatile ULONG *)(a->MmioBase + off);
    }
    return READ_PORT_ULONG((PULONG)((PUCHAR)a->IoPortBase + off));
}

static VOID
pcnet_wr32(PG7NET_ADAPTER a, ULONG off, ULONG val)
{
    if (a->UseMmio) {
        *(volatile ULONG *)(a->MmioBase + off) = val;
        return;
    }
    WRITE_PORT_ULONG((PULONG)((PUCHAR)a->IoPortBase + off), val);
}

static ULONG
pcnet_rd_csr(PG7NET_ADAPTER a, ULONG reg)
{
    pcnet_wr32(a, PCNET_DWIO_RAP, reg & 0x7Fu);
    return pcnet_rd32(a, PCNET_DWIO_RDP) & 0xFFFFu;
}

static VOID
pcnet_wr_csr(PG7NET_ADAPTER a, ULONG reg, ULONG val)
{
    pcnet_wr32(a, PCNET_DWIO_RAP, reg & 0x7Fu);
    pcnet_wr32(a, PCNET_DWIO_RDP, val & 0xFFFFu);
}

static ULONG
pcnet_rd_bcr(PG7NET_ADAPTER a, ULONG reg)
{
    pcnet_wr32(a, PCNET_DWIO_RAP, reg & 0x1Fu);
    return pcnet_rd32(a, PCNET_DWIO_BDP) & 0xFFFFu;
}

static VOID
pcnet_wr_bcr(PG7NET_ADAPTER a, ULONG reg, ULONG val)
{
    pcnet_wr32(a, PCNET_DWIO_RAP, reg & 0x1Fu);
    pcnet_wr32(a, PCNET_DWIO_BDP, val & 0xFFFFu);
}

static ULONG
pcnet_ladrf_hash(const UCHAR addr[6])
{
    ULONG crc = 0xFFFFFFFFu;
    ULONG i, b;
    for (i = 0u; i < 6u; ++i) {
        UCHAR byte = addr[i];
        for (b = 0u; b < 8u; ++b) {
            ULONG bit = ((crc >> 31) ^ (ULONG)(byte & 1u)) & 1u;
            crc <<= 1;
            if (bit != 0u) {
                crc ^= 0x04C11DB7u;
            }
            byte >>= 1;
        }
    }
    return (crc >> 26) & 0x3Fu;
}

static VOID
pcnet_build_ladrf(PG7NET_ADAPTER a, UCHAR ladrf[8])
{
    ULONG i;
    if ((a->PacketFilter & (NDIS_PACKET_TYPE_ALL_MULTICAST | NDIS_PACKET_TYPE_PROMISCUOUS)) != 0u) {
        for (i = 0u; i < 8u; ++i) {
            ladrf[i] = 0xFFu;
        }
        return;
    }
    g7_zero(ladrf, 8u);
    if ((a->PacketFilter & NDIS_PACKET_TYPE_MULTICAST) != 0u) {
        for (i = 0u; i < a->McastCount && i < G7NET_MAX_MCAST; ++i) {
            ULONG h = pcnet_ladrf_hash(a->McastList[i]);
            ladrf[h >> 3] |= (UCHAR)(1u << (h & 7u));
        }
    }
}

static USHORT
pcnet_mode_word(PG7NET_ADAPTER a)
{
    USHORT mode = 0u;
    if ((a->PacketFilter & NDIS_PACKET_TYPE_PROMISCUOUS) != 0u) {
        mode |= PCNET_MODE_PROM;
    }
    if ((a->PacketFilter & (NDIS_PACKET_TYPE_BROADCAST | NDIS_PACKET_TYPE_PROMISCUOUS)) == 0u) {
        mode |= PCNET_MODE_DRCVBC;
    }
    return mode;
}

static BOOLEAN
pcnet_hw_mapped(PG7NET_ADAPTER a)
{
    return (a->UseMmio ? a->MmioMapped : a->IoRegistered);
}

static VOID
pcnet_hw_stop_raw(PG7NET_ADAPTER a)
{
    if (!pcnet_hw_mapped(a)) {
        return;
    }
    pcnet_wr_csr(a, 0u, PCNET_CSR0_STOP);
    a->HwRunning = FALSE;
}

static BOOLEAN
pcnet_hw_link_raw(PG7NET_ADAPTER a)
{
    if (!pcnet_hw_mapped(a)) {
        return FALSE;
    }
    return (pcnet_rd_bcr(a, 4u) & PCNET_BCR4_LEDOUT) != 0u;
}

static VOID
pcnet_apply_filter_raw(PG7NET_ADAPTER a)
{
    UCHAR ladrf[8];
    USHORT w;
    if (!pcnet_hw_mapped(a)) {
        return;
    }
    pcnet_build_ladrf(a, ladrf);
    w = (USHORT)((USHORT)ladrf[0] | ((USHORT)ladrf[1] << 8)); pcnet_wr_csr(a, 8u, w);
    w = (USHORT)((USHORT)ladrf[2] | ((USHORT)ladrf[3] << 8)); pcnet_wr_csr(a, 9u, w);
    w = (USHORT)((USHORT)ladrf[4] | ((USHORT)ladrf[5] << 8)); pcnet_wr_csr(a, 10u, w);
    w = (USHORT)((USHORT)ladrf[6] | ((USHORT)ladrf[7] << 8)); pcnet_wr_csr(a, 11u, w);
    pcnet_wr_csr(a, 15u, pcnet_mode_word(a));
}

static BOOLEAN
pcnet_hw_start_raw(PG7NET_ADAPTER a, BOOLEAN enableInterrupts)
{
    PCNET_INIT_BLK32 *ib;
    PCNET_DESC32 *rx;
    ULONG basePhys;
    ULONG csr0;
    ULONG chipIdLo;
    ULONG bcr20;
    ULONG i;

    if (!pcnet_hw_mapped(a) || a->DmaVirt == NULL) {
        return FALSE;
    }

    /* Strictly enforce 32-bit physical DMA ceiling and 16-byte alignment */
    if (a->DmaPhys.HighPart != 0 ||
        (a->DmaPhys.LowPart & 0x0Fu) != 0u ||
        (ULONGLONG)a->DmaPhys.LowPart + (ULONGLONG)G7NET_DMA_TOTAL > 0xFFFFFFFFULL) {
        return FALSE;
    }
    basePhys = a->DmaPhys.LowPart;

    /* Reset via both WIO and DWIO reset ports, then enter 32-bit DWIO mode */
    (void)pcnet_rd16(a, PCNET_WIO_RST);
    (void)pcnet_rd32(a, PCNET_DWIO_RST);
    KeStallExecutionProcessor(10u);
    pcnet_wr32(a, PCNET_DWIO_RDP, 0u);

    /* Confirm live Am79C97x silicon ID (bit 0 == 1, not floating bus 0xFFFF) */
    chipIdLo = pcnet_rd_csr(a, 88u);
    if ((chipIdLo & 0x0001u) == 0u || chipIdLo == 0xFFFFu) {
        return FALSE;
    }

    /* Program SWSTYLE=2 (32-bit PCI descriptors & Init Block) and verify SSIZE32 */
    pcnet_wr_bcr(a, 20u, PCNET_BCR20_SWSTYLE2);
    bcr20 = pcnet_rd_bcr(a, 20u);
    if ((bcr20 & PCNET_BCR20_SSIZE32) == 0u) {
        return FALSE;
    }

    /* Enable link LED reporting in BCR4.LEDOUT and standard CSR4/CSR3 */
    pcnet_wr_bcr(a, 4u, PCNET_BCR4_LNKSE_PSE);
    pcnet_wr_csr(a, 4u, 0x0915u);
    pcnet_wr_csr(a, 3u, PCNET_CSR3_IDONM);

    /* Scrub and initialize RX/TX descriptor rings */
    g7_zero(a->DmaVirt, G7NET_DMA_TOTAL);
    rx = (PCNET_DESC32 *)(a->DmaVirt + G7NET_OFF_RXRING);

    for (i = 0u; i < G7NET_RING_LEN; ++i) {
        rx[i].Addr = basePhys + G7NET_OFF_RXBUFS + i * G7NET_BUF_STRIDE;
        rx[i].Misc = 0u;
        rx[i].Reserved = 0u;
        rx[i].Status = 0x8000F000u | ((ULONG)(-(LONG)G7NET_PCNET_RX_CAP) & 0x0FFFu);
    }

    /* Populate 28-byte 32-bit SWSTYLE=2 Init Block */
    ib = (PCNET_INIT_BLK32 *)(a->DmaVirt + G7NET_OFF_INITBLK);
    ib->Mode = pcnet_mode_word(a);
    ib->Rlen = (UCHAR)(G7NET_RING_LOG2 << 4);
    ib->Tlen = (UCHAR)(G7NET_RING_LOG2 << 4);
    g7_copy(ib->Padr, a->CurrMac, 6u);
    pcnet_build_ladrf(a, ib->Ladrf);
    ib->Rdra = basePhys + G7NET_OFF_RXRING;
    ib->Tdra = basePhys + G7NET_OFF_TXRING;

    a->RxCons = 0u;
    a->TxProd = 0u;
    a->TxCons = 0u;
    a->TxInFlight = 0u;
    g7_barrier();

    pcnet_wr_csr(a, 1u, (basePhys + G7NET_OFF_INITBLK) & 0xFFFFu);
    pcnet_wr_csr(a, 2u, (basePhys + G7NET_OFF_INITBLK) >> 16);
    pcnet_wr_csr(a, 0u, PCNET_CSR0_INIT);

    csr0 = 0u;
    for (i = 0u; i < 2000u; ++i) {
        csr0 = pcnet_rd_csr(a, 0u);
        if ((csr0 & (PCNET_CSR0_IDON | PCNET_CSR0_MERR)) != 0u) {
            break;
        }
        KeStallExecutionProcessor(10u);
    }
    if ((csr0 & PCNET_CSR0_IDON) == 0u || (csr0 & PCNET_CSR0_MERR) != 0u) {
        pcnet_hw_stop_raw(a);
        return FALSE;
    }

    /* Clear IDON, start TX/RX engines, and optionally enable INEA */
    pcnet_wr_csr(a, 0u,
                 PCNET_CSR0_IDON | PCNET_CSR0_STRT |
                 (enableInterrupts ? PCNET_CSR0_INEA : 0u));
    a->HwRunning = TRUE;
    return TRUE;
}

/* ------------------------------------------------------------------------- */
/* DIRQL-synchronized hardware wrappers (prevent SMP/ISR RAP clobbering)     */
/* ------------------------------------------------------------------------- */

static BOOLEAN NTAPI
g7_sync_kick_tx_cb(IN PVOID ctx)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)ctx;
    if (a->HwRunning && !a->Halting && !a->Paused) {
        ULONG bits = PCNET_CSR0_TDMD | (a->InDpc ? 0u : PCNET_CSR0_INEA);
        pcnet_wr_csr(a, 0u, bits);
    }
    return TRUE;
}

static BOOLEAN NTAPI
g7_sync_enable_inea_cb(IN PVOID ctx)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)ctx;
    if (a->HwRunning && !a->Halting && !a->Paused) {
        pcnet_wr_csr(a, 0u, PCNET_CSR0_INEA);
    }
    return TRUE;
}

static BOOLEAN NTAPI
g7_sync_disable_inea_cb(IN PVOID ctx)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)ctx;
    if (pcnet_hw_mapped(a)) {
        pcnet_wr_csr(a, 0u, 0u);
    }
    return TRUE;
}

static BOOLEAN NTAPI
g7_sync_read_link_cb(IN PVOID ctx)
{
    G7NET_SYNC_CTX *sc = (G7NET_SYNC_CTX *)ctx;
    sc->Result = pcnet_hw_link_raw(sc->Adapter);
    return TRUE;
}

static BOOLEAN NTAPI
g7_sync_apply_filter_cb(IN PVOID ctx)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)ctx;
    if (a->HwRunning && !a->Halting) {
        pcnet_apply_filter_raw(a);
    }
    return TRUE;
}

static BOOLEAN NTAPI
g7_sync_hw_stop_cb(IN PVOID ctx)
{
    pcnet_hw_stop_raw((PG7NET_ADAPTER)ctx);
    return TRUE;
}

static BOOLEAN NTAPI
g7_sync_hw_start_cb(IN PVOID ctx)
{
    G7NET_SYNC_CTX *sc = (G7NET_SYNC_CTX *)ctx;
    sc->Result = pcnet_hw_start_raw(sc->Adapter, TRUE);
    return TRUE;
}

static VOID
g7_hw_stop_sync(PG7NET_ADAPTER a)
{
    if (a->InterruptHandle != NULL) {
        NdisMSynchronizeWithInterruptEx(a->InterruptHandle, 0u, g7_sync_hw_stop_cb, a);
    } else {
        pcnet_hw_stop_raw(a);
    }
}

static BOOLEAN
g7_hw_start_sync(PG7NET_ADAPTER a)
{
    G7NET_SYNC_CTX sc;
    sc.Adapter = a;
    sc.Result = FALSE;
    if (a->InterruptHandle != NULL) {
        NdisMSynchronizeWithInterruptEx(a->InterruptHandle, 0u, g7_sync_hw_start_cb, &sc);
        return sc.Result;
    }
    return pcnet_hw_start_raw(a, TRUE);
}

static BOOLEAN
g7_hw_link_sync(PG7NET_ADAPTER a)
{
    G7NET_SYNC_CTX sc;
    sc.Adapter = a;
    sc.Result = FALSE;
    if (a->InterruptHandle != NULL) {
        NdisMSynchronizeWithInterruptEx(a->InterruptHandle, 0u, g7_sync_read_link_cb, &sc);
        return sc.Result;
    }
    return pcnet_hw_link_raw(a);
}

static VOID
g7_hw_apply_filter_sync(PG7NET_ADAPTER a)
{
    if (a->InterruptHandle != NULL) {
        NdisMSynchronizeWithInterruptEx(a->InterruptHandle, 0u, g7_sync_apply_filter_cb, a);
    } else if (a->HwRunning) {
        pcnet_apply_filter_raw(a);
    }
}

static VOID
g7_hw_kick_tx_sync(PG7NET_ADAPTER a)
{
    if (a->InterruptHandle != NULL) {
        NdisMSynchronizeWithInterruptEx(a->InterruptHandle, 0u, g7_sync_kick_tx_cb, a);
    } else if (a->HwRunning) {
        pcnet_wr_csr(a, 0u, PCNET_CSR0_INEA | PCNET_CSR0_TDMD);
    }
}

/* ------------------------------------------------------------------------- */
/* Link state indication, RX pool & TX completion helpers                    */
/* ------------------------------------------------------------------------- */

static VOID
g7_indicate_link_state(PG7NET_ADAPTER a, BOOLEAN connected)
{
    NDIS_LINK_STATE ls;
    NDIS_STATUS_INDICATION ind;

    g7_zero(&ls, (ULONG)sizeof(ls));
    ls.Header.Type     = NDIS_OBJECT_TYPE_DEFAULT;
    ls.Header.Revision = NDIS_LINK_STATE_REVISION_1;
    ls.Header.Size     = (USHORT)NDIS_SIZEOF_LINK_STATE_REVISION_1;
    ls.MediaConnectState = connected ? MediaConnectStateConnected : MediaConnectStateDisconnected;
    ls.MediaDuplexState  = connected ? MediaDuplexStateFull : MediaDuplexStateUnknown;
    ls.XmitLinkSpeed     = connected ? G7NET_LINK_SPEED_BPS : 0ULL;
    ls.RcvLinkSpeed      = connected ? G7NET_LINK_SPEED_BPS : 0ULL;
    ls.PauseFunctions    = NdisPauseFunctionsUnsupported;

    g7_zero(&ind, (ULONG)sizeof(ind));
    ind.Header.Type      = NDIS_OBJECT_TYPE_STATUS_INDICATION;
    ind.Header.Revision  = NDIS_STATUS_INDICATION_REVISION_1;
    ind.Header.Size      = (USHORT)NDIS_SIZEOF_STATUS_INDICATION_REVISION_1;
    ind.SourceHandle     = a->AdapterHandle;
    ind.PortNumber       = NDIS_DEFAULT_PORT_NUMBER;
    ind.StatusCode       = NDIS_STATUS_LINK_STATE;
    ind.StatusBuffer     = &ls;
    ind.StatusBufferSize = (ULONG)sizeof(ls);

    NdisMIndicateStatusEx(a->AdapterHandle, &ind);
}

static VOID
g7_poll_and_indicate_link(PG7NET_ADAPTER a, BOOLEAN atDpc)
{
    BOOLEAN up = g7_hw_link_sync(a);
    BOOLEAN changed;

    if (atDpc) {
        NdisDprAcquireSpinLock(&a->Lock);
    } else {
        NdisAcquireSpinLock(&a->Lock);
    }
    changed = (!a->MediaIndicated || up != a->LinkUp) ? TRUE : FALSE;
    a->LinkUp = up;
    a->MediaIndicated = TRUE;
    if (atDpc) {
        NdisDprReleaseSpinLock(&a->Lock);
    } else {
        NdisReleaseSpinLock(&a->Lock);
    }

    if (changed && !a->Halting) {
        g7_indicate_link_state(a, up);
    }
}

static VOID
g7_nbl_chain_append(PNET_BUFFER_LIST *head, PNET_BUFFER_LIST *tail, PNET_BUFFER_LIST nbl)
{
    NET_BUFFER_LIST_NEXT_NBL(nbl) = NULL;
    if (*head == NULL) {
        *head = nbl;
        *tail = nbl;
    } else {
        NET_BUFFER_LIST_NEXT_NBL(*tail) = nbl;
        *tail = nbl;
    }
}

static VOID
g7_complete_tx_locked(PG7NET_ADAPTER a, PNET_BUFFER_LIST *doneHead, PNET_BUFFER_LIST *doneTail)
{
    PCNET_DESC32 *tx = (PCNET_DESC32 *)(a->DmaVirt + G7NET_OFF_TXRING);

    while (a->TxInFlight > 0u) {
        ULONG idx = a->TxCons;
        ULONG st = tx[idx].Status;
        PNET_BUFFER_LIST nbl;
        BOOLEAN err;

        if ((st & 0x80000000u) != 0u) {
            break;
        }
        err = ((st & 0x40000000u) != 0u) ? TRUE : FALSE;

        if (err) {
            a->TxErr++;
        } else {
            ULONG flen = a->TxFrameLen[idx];
            UCHAR cls = a->TxFrameClass[idx];
            if (cls == 2u) {
                a->TxBcastPkts++;
                a->TxBcastBytes += flen;
            } else if (cls == 1u) {
                a->TxMcastPkts++;
                a->TxMcastBytes += flen;
            } else {
                a->TxUcastPkts++;
                a->TxUcastBytes += flen;
            }
        }

        nbl = a->TxNbls[idx];
        a->TxNbls[idx] = NULL;
        a->TxFrameLen[idx] = 0u;
        a->TxCons = (idx + 1u) & G7NET_RING_MASK;
        a->TxInFlight--;

        if (nbl != NULL) {
            ULONG_PTR rem = (ULONG_PTR)nbl->MiniportReserved[0];
            if (err) {
                NET_BUFFER_LIST_STATUS(nbl) = NDIS_STATUS_FAILURE;
            }
            if (rem > 0u) {
                rem--;
                nbl->MiniportReserved[0] = (PVOID)rem;
            }
            if (rem == 0u) {
                g7_nbl_chain_append(doneHead, doneTail, nbl);
            }
        }
    }
}

static VOID
g7_abort_tx_locked(
    PG7NET_ADAPTER a,
    NDIS_STATUS abortStatus,
    PNET_BUFFER_LIST *doneHead,
    PNET_BUFFER_LIST *doneTail)
{
    ULONG i;
    for (i = 0u; i < G7NET_RING_LEN; ++i) {
        PNET_BUFFER_LIST nbl = a->TxNbls[i];
        a->TxNbls[i] = NULL;
        a->TxFrameLen[i] = 0u;
        if (nbl != NULL) {
            ULONG_PTR rem = (ULONG_PTR)nbl->MiniportReserved[0];
            NET_BUFFER_LIST_STATUS(nbl) = abortStatus;
            a->TxDiscards++;
            if (rem > 0u) {
                rem--;
                nbl->MiniportReserved[0] = (PVOID)rem;
            }
            if (rem == 0u) {
                g7_nbl_chain_append(doneHead, doneTail, nbl);
            }
        }
    }
    a->TxProd = 0u;
    a->TxCons = 0u;
    a->TxInFlight = 0u;
}

static BOOLEAN
g7_alloc_rx_slot(PG7NET_ADAPTER a, G7NET_RX_SLOT *slot, ULONG tagIndex)
{
    slot->Buf = (PUCHAR)NdisAllocateMemoryWithTagPriority(
        a->AdapterHandle, G7NET_BUF_STRIDE, G7NET_TAG, NormalPoolPriority);
    if (slot->Buf == NULL) {
        return FALSE;
    }
    g7_zero(slot->Buf, G7NET_BUF_STRIDE);

    slot->Mdl = NdisAllocateMdl(a->AdapterHandle, slot->Buf, G7NET_BUF_STRIDE);
    if (slot->Mdl == NULL) {
        NdisFreeMemory(slot->Buf, G7NET_BUF_STRIDE, 0u);
        slot->Buf = NULL;
        return FALSE;
    }

    slot->Nbl = NdisAllocateNetBufferAndNetBufferList(a->RxNblPool, 0u, 0u, slot->Mdl, 0u, 0u);
    if (slot->Nbl == NULL) {
        NdisFreeMdl(slot->Mdl);
        NdisFreeMemory(slot->Buf, G7NET_BUF_STRIDE, 0u);
        slot->Mdl = NULL;
        slot->Buf = NULL;
        return FALSE;
    }

    slot->Nbl->SourceHandle = a->AdapterHandle;
    slot->Nbl->MiniportReserved[0] = (PVOID)(ULONG_PTR)tagIndex;
    return TRUE;
}

static VOID
g7_free_rx_slot(G7NET_RX_SLOT *slot)
{
    if (slot->Nbl != NULL) {
        NdisFreeNetBufferList(slot->Nbl);
        slot->Nbl = NULL;
    }
    if (slot->Mdl != NULL) {
        NdisFreeMdl(slot->Mdl);
        slot->Mdl = NULL;
    }
    if (slot->Buf != NULL) {
        g7_zero(slot->Buf, G7NET_BUF_STRIDE);
        NdisFreeMemory(slot->Buf, G7NET_BUF_STRIDE, 0u);
        slot->Buf = NULL;
    }
}

static BOOLEAN
g7_alloc_rx_pool(PG7NET_ADAPTER a)
{
    NET_BUFFER_LIST_POOL_PARAMETERS pp;
    ULONG i;

    g7_zero(&pp, (ULONG)sizeof(pp));
    pp.Header.Type        = NDIS_OBJECT_TYPE_DEFAULT;
    pp.Header.Revision    = NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    pp.Header.Size        = (USHORT)NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    pp.ProtocolId         = NDIS_PROTOCOL_ID_DEFAULT;
    pp.fAllocateNetBuffer = TRUE;
    pp.ContextSize        = 0u;
    pp.PoolTag            = G7NET_TAG;
    pp.DataSize           = 0u;

    a->RxNblPool = NdisAllocateNetBufferListPool(a->AdapterHandle, &pp);
    if (a->RxNblPool == NULL) {
        return FALSE;
    }

    a->RxFreeTop = 0u;
    for (i = 0u; i < G7NET_RX_NBL_COUNT; ++i) {
        if (!g7_alloc_rx_slot(a, &a->RxSlots[i], i)) {
            return FALSE;
        }
        a->RxFreeStack[a->RxFreeTop++] = i;
    }

    if (!g7_alloc_rx_slot(a, &a->RxSyncSlot, G7NET_RX_NBL_COUNT)) {
        return FALSE;
    }
    return TRUE;
}

static VOID
g7_free_rx_pool(PG7NET_ADAPTER a)
{
    ULONG i;
    g7_free_rx_slot(&a->RxSyncSlot);
    for (i = 0u; i < G7NET_RX_NBL_COUNT; ++i) {
        g7_free_rx_slot(&a->RxSlots[i]);
    }
    a->RxFreeTop = 0u;
    if (a->RxNblPool != NULL) {
        NdisFreeNetBufferListPool(a->RxNblPool);
        a->RxNblPool = NULL;
    }
}

static VOID
g7_prep_rx_nbl(G7NET_RX_SLOT *slot, ULONG frameLen)
{
    PNET_BUFFER nb = NET_BUFFER_LIST_FIRST_NB(slot->Nbl);
    slot->Mdl->ByteCount = frameLen;
    NET_BUFFER_CURRENT_MDL(nb)        = slot->Mdl;
    NET_BUFFER_CURRENT_MDL_OFFSET(nb) = 0u;
    NET_BUFFER_DATA_OFFSET(nb)        = 0u;
    NET_BUFFER_DATA_LENGTH(nb)        = frameLen;
    NET_BUFFER_LIST_NEXT_NBL(slot->Nbl) = NULL;
    NET_BUFFER_LIST_STATUS(slot->Nbl)   = NDIS_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------------- */
/* NDIS 6.0 Interrupt, DPC, Send & Return Handlers                           */
/* ------------------------------------------------------------------------- */

static VOID NTAPI
G7NetDisableInterrupt(IN NDIS_HANDLE MiniportInterruptContext)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)MiniportInterruptContext;
    if (a != NULL && pcnet_hw_mapped(a)) {
        pcnet_wr_csr(a, 0u, 0u);
    }
}

static VOID NTAPI
G7NetEnableInterrupt(IN NDIS_HANDLE MiniportInterruptContext)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)MiniportInterruptContext;
    if (a != NULL && a->HwRunning && !a->Halting && !a->Paused) {
        pcnet_wr_csr(a, 0u, PCNET_CSR0_INEA);
    }
}

static BOOLEAN NTAPI
G7NetInterrupt(
    IN NDIS_HANDLE MiniportInterruptContext,
    OUT PBOOLEAN QueueDefaultInterruptDpc,
    OUT PULONG TargetProcessors)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)MiniportInterruptContext;
    ULONG csr0;

    *QueueDefaultInterruptDpc = FALSE;
    *TargetProcessors = 0u;

    if (a == NULL || !pcnet_hw_mapped(a)) {
        return FALSE;
    }

    csr0 = pcnet_rd_csr(a, 0u);
    if ((csr0 & PCNET_CSR0_INTR) == 0u) {
        /* Foreign interrupt on shared PCI IRQ 11: do not claim */
        return FALSE;
    }

    if ((csr0 & PCNET_CSR0_MISS) != 0u) {
        a->IsrRxMiss++;
    }

    /* Acknowledge W1C status bits and clear INEA so shared level IRQ deasserts */
    pcnet_wr_csr(a, 0u, csr0 & PCNET_CSR0_W1C);
    if (!a->Halting && !a->Paused) {
        *QueueDefaultInterruptDpc = TRUE;
    }
    return TRUE;
}

static VOID NTAPI
G7NetInterruptDpc(
    IN NDIS_HANDLE MiniportInterruptContext,
    IN PVOID MiniportDpcContext,
    IN PVOID ReceiveThrottleParameters,
    IN PVOID NdisReserved2)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)MiniportInterruptContext;
    BOOLEAN finishPause = FALSE;
    ULONG passLimit = 4u;

    (void)MiniportDpcContext;
    (void)ReceiveThrottleParameters;
    (void)NdisReserved2;

    if (a == NULL) {
        return;
    }

    NdisDprAcquireSpinLock(&a->Lock);
    if (a->Halting || a->Paused || !a->HwRunning) {
        NdisDprReleaseSpinLock(&a->Lock);
        return;
    }
    if (a->InDpc) {
        /* Another CPU is draining rings: request one rescan and avoid SMP races. */
        a->DpcRescan = TRUE;
        NdisDprReleaseSpinLock(&a->Lock);
        return;
    }
    a->InDpc = TRUE;

    do {
        PNET_BUFFER_LIST txDoneHead = NULL;
        PNET_BUFFER_LIST txDoneTail = NULL;
        PNET_BUFFER_LIST rxBatchHead = NULL;
        PNET_BUFFER_LIST rxBatchTail = NULL;
        ULONG rxBatchCount = 0u;
        ULONG budget;
        ULONG missSnap;
        BOOLEAN pollLink;

        a->DpcRescan = FALSE;
        a->DpcCount++;
        missSnap = a->IsrRxMiss;
        if (missSnap != a->DpcRxMissSeen) {
            a->RxDiscards += (ULONG)(missSnap - a->DpcRxMissSeen);
            a->DpcRxMissSeen = missSnap;
        }
        pollLink = (!a->LinkUp || !a->MediaIndicated || (a->DpcCount & 63u) == 0u) ? TRUE : FALSE;

        /* 1. Reap completed TX descriptors under lock */
        g7_complete_tx_locked(a, &txDoneHead, &txDoneTail);
        NdisDprReleaseSpinLock(&a->Lock);

        if (txDoneHead != NULL) {
            NdisMSendNetBufferListsComplete(
                a->AdapterHandle, txDoneHead, NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL);
        }

        /* 2. Check for link carrier changes (immediately when down, amortized when up) */
        if (pollLink) {
            g7_poll_and_indicate_link(a, TRUE);
        }

        /* 3. Drain bounded RX burst (up to G7NET_RING_LEN frames per pass) */
        for (budget = 0u; budget < G7NET_RING_LEN; ++budget) {
            PCNET_DESC32 *rx;
            ULONG idx;
            ULONG st;
            ULONG frameLen = 0u;
            const UCHAR *srcBuf = NULL;
            BOOLEAN dropForFilter = FALSE;
            UCHAR cls = 0u;

            NdisDprAcquireSpinLock(&a->Lock);
            if (a->Halting || a->Paused || !a->HwRunning) {
                NdisDprReleaseSpinLock(&a->Lock);
                break;
            }

            rx = (PCNET_DESC32 *)(a->DmaVirt + G7NET_OFF_RXRING);
            idx = a->RxCons;
            st = rx[idx].Status;
            if ((st & 0x80000000u) != 0u) {
                NdisDprReleaseSpinLock(&a->Lock);
                break;
            }

            if ((st & 0x40000000u) == 0u && (st & 0x03000000u) == 0x03000000u) {
                ULONG mcnt = rx[idx].Misc & 0x0FFFu;
                /* Strip 4-byte IEEE 802.3 FCS appended by AuroraCsm / Am79C970 */
                if (mcnt >= (G7NET_ETH_HDR_LEN + 4u)) {
                    mcnt -= 4u;
                }
                if (mcnt >= G7NET_ETH_HDR_LEN && mcnt <= G7NET_ETH_MAX_FRAME) {
                    srcBuf = a->DmaVirt + G7NET_OFF_RXBUFS + idx * G7NET_BUF_STRIDE;
                    cls = g7_classify_dst_mac(srcBuf);
                    if (!g7_rx_filter_accept(a, srcBuf, cls)) {
                        dropForFilter = TRUE;
                    } else {
                        frameLen = mcnt;
                    }
                } else {
                    a->RxErr++;
                }
            } else {
                a->RxErr++;
            }

            if (frameLen > 0u && srcBuf != NULL && !dropForFilter) {
                if (a->RxFreeTop > 0u) {
                    ULONG slotIdx = a->RxFreeStack[--a->RxFreeTop];
                    G7NET_RX_SLOT *slot = &a->RxSlots[slotIdx];
                    g7_copy(slot->Buf, srcBuf, frameLen);
                    g7_prep_rx_nbl(slot, frameLen);
                    g7_nbl_chain_append(&rxBatchHead, &rxBatchTail, slot->Nbl);
                    rxBatchCount++;
                    a->OutstandingRx++;
                    if (cls == 2u) {
                        a->RxBcastPkts++;
                        a->RxBcastBytes += frameLen;
                    } else if (cls == 1u) {
                        a->RxMcastPkts++;
                        a->RxMcastBytes += frameLen;
                    } else {
                        a->RxUcastPkts++;
                        a->RxUcastBytes += frameLen;
                    }

                    /* Re-arm RX descriptor immediately after copy */
                    rx[idx].Misc = 0u;
                    g7_barrier();
                    rx[idx].Status = 0x8000F000u | ((ULONG)(-(LONG)G7NET_PCNET_RX_CAP) & 0x0FFFu);
                    a->RxCons = (idx + 1u) & G7NET_RING_MASK;
                    NdisDprReleaseSpinLock(&a->Lock);
                } else {
                    /* Flush pending async batch first to preserve strict FIFO TCP ordering */
                    PNET_BUFFER_LIST flushHead = rxBatchHead;
                    ULONG flushCount = rxBatchCount;
                    rxBatchHead = NULL;
                    rxBatchTail = NULL;
                    rxBatchCount = 0u;

                    /* Low-water fallback: synchronous RESOURCES indication */
                    g7_copy(a->RxSyncSlot.Buf, srcBuf, frameLen);
                    g7_prep_rx_nbl(&a->RxSyncSlot, frameLen);
                    if (cls == 2u) {
                        a->RxBcastPkts++;
                        a->RxBcastBytes += frameLen;
                    } else if (cls == 1u) {
                        a->RxMcastPkts++;
                        a->RxMcastBytes += frameLen;
                    } else {
                        a->RxUcastPkts++;
                        a->RxUcastBytes += frameLen;
                    }

                    rx[idx].Misc = 0u;
                    g7_barrier();
                    rx[idx].Status = 0x8000F000u | ((ULONG)(-(LONG)G7NET_PCNET_RX_CAP) & 0x0FFFu);
                    a->RxCons = (idx + 1u) & G7NET_RING_MASK;
                    NdisDprReleaseSpinLock(&a->Lock);

                    if (flushHead != NULL && flushCount > 0u) {
                        NdisMIndicateReceiveNetBufferLists(
                            a->AdapterHandle,
                            flushHead,
                            NDIS_DEFAULT_PORT_NUMBER,
                            flushCount,
                            NDIS_RECEIVE_FLAGS_DISPATCH_LEVEL);
                    }
                    NdisMIndicateReceiveNetBufferLists(
                        a->AdapterHandle,
                        a->RxSyncSlot.Nbl,
                        NDIS_DEFAULT_PORT_NUMBER,
                        1u,
                        NDIS_RECEIVE_FLAGS_DISPATCH_LEVEL | NDIS_RECEIVE_FLAGS_RESOURCES);
                    a->RxSyncSlot.Mdl->ByteCount = G7NET_BUF_STRIDE;
                }
            } else {
                rx[idx].Misc = 0u;
                g7_barrier();
                rx[idx].Status = 0x8000F000u | ((ULONG)(-(LONG)G7NET_PCNET_RX_CAP) & 0x0FFFu);
                a->RxCons = (idx + 1u) & G7NET_RING_MASK;
                NdisDprReleaseSpinLock(&a->Lock);
            }
        }

        if (rxBatchHead != NULL && rxBatchCount > 0u) {
            NdisMIndicateReceiveNetBufferLists(
                a->AdapterHandle,
                rxBatchHead,
                NDIS_DEFAULT_PORT_NUMBER,
                rxBatchCount,
                NDIS_RECEIVE_FLAGS_DISPATCH_LEVEL);
        }

        /* 4. Reap any synchronous TX (e.g. TCP ACKs sent from receive indication) */
        txDoneHead = NULL;
        txDoneTail = NULL;
        NdisDprAcquireSpinLock(&a->Lock);
        if (a->HwRunning && a->DmaVirt != NULL) {
            g7_complete_tx_locked(a, &txDoneHead, &txDoneTail);
        }
        if (txDoneHead != NULL) {
            NdisDprReleaseSpinLock(&a->Lock);
            NdisMSendNetBufferListsComplete(
                a->AdapterHandle, txDoneHead, NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL);
            NdisDprAcquireSpinLock(&a->Lock);
        }
        passLimit--;
    } while (a->DpcRescan && passLimit > 0u && !a->Halting && !a->Paused && a->HwRunning);

    a->InDpc = FALSE;
    g7_barrier();
    if (a->PausePending && a->OutstandingRx == 0u) {
        a->PausePending = FALSE;
        finishPause = TRUE;
    }
    NdisDprReleaseSpinLock(&a->Lock);

    if (finishPause) {
        NdisMPauseComplete(a->AdapterHandle);
        return;
    }

    /* 5. Re-enable adapter interrupts if still running */
    if (!a->Halting && !a->Paused && a->HwRunning && a->InterruptHandle != NULL) {
        NdisMSynchronizeWithInterruptEx(a->InterruptHandle, 0u, g7_sync_enable_inea_cb, a);
    }
}

static VOID NTAPI
G7NetReturnNetBufferLists(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PNET_BUFFER_LIST NetBufferLists,
    IN ULONG ReturnFlags)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)MiniportAdapterContext;
    BOOLEAN atDpc = NDIS_TEST_RETURN_AT_DISPATCH_LEVEL(ReturnFlags);
    BOOLEAN finishPause = FALSE;
    PNET_BUFFER_LIST cur = NetBufferLists;

    if (a == NULL) {
        return;
    }

    if (atDpc) {
        NdisDprAcquireSpinLock(&a->Lock);
    } else {
        NdisAcquireSpinLock(&a->Lock);
    }

    while (cur != NULL) {
        PNET_BUFFER_LIST next = NET_BUFFER_LIST_NEXT_NBL(cur);
        ULONG slotIdx = (ULONG)(ULONG_PTR)cur->MiniportReserved[0];
        NET_BUFFER_LIST_NEXT_NBL(cur) = NULL;
        if (slotIdx < G7NET_RX_NBL_COUNT) {
            a->RxSlots[slotIdx].Mdl->ByteCount = G7NET_BUF_STRIDE;
            if (a->RxFreeTop < G7NET_RX_NBL_COUNT) {
                a->RxFreeStack[a->RxFreeTop++] = slotIdx;
            }
        }
        if (a->OutstandingRx > 0u) {
            a->OutstandingRx--;
        }
        cur = next;
    }

    if (a->PausePending && a->OutstandingRx == 0u && !a->InDpc) {
        a->PausePending = FALSE;
        finishPause = TRUE;
    }

    if (atDpc) {
        NdisDprReleaseSpinLock(&a->Lock);
    } else {
        NdisReleaseSpinLock(&a->Lock);
    }

    if (finishPause) {
        NdisMPauseComplete(a->AdapterHandle);
    }
}

static VOID NTAPI
G7NetSendNetBufferLists(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PNET_BUFFER_LIST NetBufferLists,
    IN NDIS_PORT_NUMBER PortNumber,
    IN ULONG SendFlags)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)MiniportAdapterContext;
    BOOLEAN atDpc = NDIS_TEST_SEND_AT_DISPATCH_LEVEL(SendFlags);
    ULONG completeFlags = atDpc ? NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL : 0u;
    PNET_BUFFER_LIST doneHead = NULL;
    PNET_BUFFER_LIST doneTail = NULL;
    PNET_BUFFER_LIST cur = NetBufferLists;
    BOOLEAN needKick = FALSE;

    (void)PortNumber;

    if (a == NULL) {
        return;
    }

    if (atDpc) {
        NdisDprAcquireSpinLock(&a->Lock);
    } else {
        NdisAcquireSpinLock(&a->Lock);
    }

    if (a->HwRunning && a->DmaVirt != NULL) {
        g7_complete_tx_locked(a, &doneHead, &doneTail);
    }

    while (cur != NULL) {
        PNET_BUFFER_LIST next = NET_BUFFER_LIST_NEXT_NBL(cur);
        NET_BUFFER_LIST_NEXT_NBL(cur) = NULL;

        if (a->Halting || a->Paused || !a->HwRunning) {
            NET_BUFFER_LIST_STATUS(cur) = a->Paused ? NDIS_STATUS_PAUSED : NDIS_STATUS_FAILURE;
            a->TxDiscards++;
            g7_nbl_chain_append(&doneHead, &doneTail, cur);
        } else {
            ULONG nbCount = 0u;
            BOOLEAN badLen = FALSE;
            PNET_BUFFER nb;

            for (nb = NET_BUFFER_LIST_FIRST_NB(cur); nb != NULL; nb = NET_BUFFER_NEXT_NB(nb)) {
                ULONG len = NET_BUFFER_DATA_LENGTH(nb);
                if (len < G7NET_ETH_HDR_LEN || len > G7NET_ETH_MAX_FRAME) {
                    badLen = TRUE;
                }
                nbCount++;
                if (nbCount >= G7NET_RING_LEN) {
                    break;
                }
            }

            if (nbCount == 0u) {
                NET_BUFFER_LIST_STATUS(cur) = NDIS_STATUS_SUCCESS;
                g7_nbl_chain_append(&doneHead, &doneTail, cur);
            } else if (badLen) {
                NET_BUFFER_LIST_STATUS(cur) = NDIS_STATUS_INVALID_LENGTH;
                a->TxErr++;
                g7_nbl_chain_append(&doneHead, &doneTail, cur);
            } else {
                if (nbCount < G7NET_RING_LEN &&
                    (a->TxInFlight + nbCount) > (G7NET_RING_LEN - 1u) &&
                    needKick) {
                    /* Kick TDMD mid-chain so burst TCP sends reclaim completed TX slots */
                    if (atDpc) {
                        NdisDprReleaseSpinLock(&a->Lock);
                    } else {
                        NdisReleaseSpinLock(&a->Lock);
                    }
                    g7_hw_kick_tx_sync(a);
                    needKick = FALSE;
                    if (atDpc) {
                        NdisDprAcquireSpinLock(&a->Lock);
                    } else {
                        NdisAcquireSpinLock(&a->Lock);
                    }
                    if (a->HwRunning && a->DmaVirt != NULL) {
                        g7_complete_tx_locked(a, &doneHead, &doneTail);
                    }
                }
                if (a->Halting || a->Paused || !a->HwRunning) {
                    NET_BUFFER_LIST_STATUS(cur) = a->Paused ? NDIS_STATUS_PAUSED : NDIS_STATUS_FAILURE;
                    a->TxDiscards++;
                    g7_nbl_chain_append(&doneHead, &doneTail, cur);
                } else if (nbCount >= G7NET_RING_LEN ||
                           (a->TxInFlight + nbCount) > (G7NET_RING_LEN - 1u)) {
                    NET_BUFFER_LIST_STATUS(cur) = NDIS_STATUS_RESOURCES;
                    a->TxDiscards++;
                    g7_nbl_chain_append(&doneHead, &doneTail, cur);
                } else {
                PCNET_DESC32 *tx = (PCNET_DESC32 *)(a->DmaVirt + G7NET_OFF_TXRING);
                ULONG enqueued = 0u;
                BOOLEAN copyFail = FALSE;

                NET_BUFFER_LIST_STATUS(cur) = NDIS_STATUS_SUCCESS;
                for (nb = NET_BUFFER_LIST_FIRST_NB(cur); nb != NULL; nb = NET_BUFFER_NEXT_NB(nb)) {
                    ULONG idx = a->TxProd;
                    ULONG origLen = NET_BUFFER_DATA_LENGTH(nb);
                    ULONG wireLen = origLen;
                    UCHAR *dst = a->DmaVirt + G7NET_OFF_TXBUFS + idx * G7NET_BUF_STRIDE;
                    const UCHAR *srcPtr = (const UCHAR *)NdisGetDataBuffer(nb, origLen, dst, 1u, 0u);

                    if (srcPtr == NULL) {
                        copyFail = TRUE;
                        a->TxErr++;
                        break;
                    }
                    if (srcPtr != dst) {
                        g7_copy(dst, srcPtr, origLen);
                    }
                    if (wireLen < G7NET_ETH_MIN_FRAME) {
                        g7_zero(dst + wireLen, G7NET_ETH_MIN_FRAME - wireLen);
                        wireLen = G7NET_ETH_MIN_FRAME;
                    }

                    a->TxNbls[idx] = cur;
                    a->TxFrameLen[idx] = origLen;
                    a->TxFrameClass[idx] = g7_classify_dst_mac(dst);

                    tx[idx].Addr = a->DmaPhys.LowPart + G7NET_OFF_TXBUFS + idx * G7NET_BUF_STRIDE;
                    tx[idx].Misc = 0u;
                    tx[idx].Reserved = 0u;
                    g7_barrier();
                    tx[idx].Status = 0x8300F000u | ((ULONG)(-(LONG)wireLen) & 0x0FFFu);

                    a->TxProd = (idx + 1u) & G7NET_RING_MASK;
                    a->TxInFlight++;
                    enqueued++;
                    needKick = TRUE;
                }

                if (copyFail) {
                    NET_BUFFER_LIST_STATUS(cur) = NDIS_STATUS_RESOURCES;
                }
                if (enqueued == 0u) {
                    g7_nbl_chain_append(&doneHead, &doneTail, cur);
                } else {
                    cur->MiniportReserved[0] = (PVOID)(ULONG_PTR)enqueued;
                }
                }
            }
        }
        cur = next;
    }

    if (atDpc) {
        NdisDprReleaseSpinLock(&a->Lock);
    } else {
        NdisReleaseSpinLock(&a->Lock);
    }

    if (needKick) {
        g7_hw_kick_tx_sync(a);
    }

    if (doneHead != NULL) {
        NdisMSendNetBufferListsComplete(a->AdapterHandle, doneHead, completeFlags);
    }
}

static VOID NTAPI
G7NetCancelSend(IN NDIS_HANDLE MiniportAdapterContext, IN PVOID CancelId)
{
    (void)MiniportAdapterContext;
    (void)CancelId;
}

/* ------------------------------------------------------------------------- */
/* NDIS 6.0 OID Request, Lifecycle & Control Handlers                        */
/* ------------------------------------------------------------------------- */

static NDIS_STATUS NTAPI
G7NetOidRequest(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PNDIS_OID_REQUEST OidRequest)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)MiniportAdapterContext;

    if (a == NULL || OidRequest == NULL) {
        return NDIS_STATUS_INVALID_DATA;
    }

    if (OidRequest->RequestType == NdisRequestQueryInformation ||
        OidRequest->RequestType == NdisRequestQueryStatistics) {
        static const char vendorDesc[] = "AuroraCsm AMD PCnet-PCI Ethernet Adapter (Glass7)";
        NDIS_OID oid = OidRequest->DATA.QUERY_INFORMATION.Oid;
        PVOID buf = OidRequest->DATA.QUERY_INFORMATION.InformationBuffer;
        ULONG bufLen = OidRequest->DATA.QUERY_INFORMATION.InformationBufferLength;
        ULONG u32 = 0u;
        USHORT u16 = 0u;
        ULONG64 u64 = 0ULL;
        NDIS_LINK_SPEED maxSpeed;
        NDIS_LINK_STATE linkState;
        NDIS_STATISTICS_INFO stats;
        NDIS_INTERRUPT_MODERATION_PARAMETERS intrMod;
        UCHAR mcastCopy[G7NET_MAX_MCAST][6];
        const VOID *src = &u32;
        ULONG srcLen = (ULONG)sizeof(u32);

        OidRequest->DATA.QUERY_INFORMATION.BytesWritten = 0u;
        OidRequest->DATA.QUERY_INFORMATION.BytesNeeded = 0u;

        switch (oid) {
        case OID_GEN_SUPPORTED_LIST:
            src = g_G7NetSupportedOids;
            srcLen = (ULONG)sizeof(g_G7NetSupportedOids);
            break;
        case OID_GEN_HARDWARE_STATUS:
            u32 = (ULONG)NdisHardwareStatusReady;
            break;
        case OID_GEN_MEDIA_SUPPORTED:
        case OID_GEN_MEDIA_IN_USE:
            u32 = (ULONG)NdisMedium802_3;
            break;
        case OID_GEN_PHYSICAL_MEDIUM:
        case OID_GEN_PHYSICAL_MEDIUM_EX:
            u32 = (ULONG)NdisPhysicalMedium802_3;
            break;
        case OID_GEN_MAXIMUM_LOOKAHEAD:
        case OID_GEN_MAXIMUM_FRAME_SIZE:
            u32 = G7NET_ETH_MTU;
            break;
        case OID_GEN_CURRENT_LOOKAHEAD:
            u32 = a->Lookahead;
            break;
        case OID_GEN_LINK_SPEED:
            u32 = G7NET_LINK_SPEED_100BPS;
            break;
        case OID_GEN_MAX_LINK_SPEED:
            maxSpeed.XmitLinkSpeed = G7NET_LINK_SPEED_BPS;
            maxSpeed.RcvLinkSpeed  = G7NET_LINK_SPEED_BPS;
            src = &maxSpeed;
            srcLen = (ULONG)sizeof(maxSpeed);
            break;
        case OID_GEN_LINK_STATE: {
            BOOLEAN up = g7_hw_link_sync(a);
            g7_zero(&linkState, (ULONG)sizeof(linkState));
            linkState.Header.Type     = NDIS_OBJECT_TYPE_DEFAULT;
            linkState.Header.Revision = NDIS_LINK_STATE_REVISION_1;
            linkState.Header.Size     = (USHORT)NDIS_SIZEOF_LINK_STATE_REVISION_1;
            linkState.MediaConnectState = up ? MediaConnectStateConnected : MediaConnectStateDisconnected;
            linkState.MediaDuplexState  = up ? MediaDuplexStateFull : MediaDuplexStateUnknown;
            linkState.XmitLinkSpeed     = up ? G7NET_LINK_SPEED_BPS : 0ULL;
            linkState.RcvLinkSpeed      = up ? G7NET_LINK_SPEED_BPS : 0ULL;
            linkState.PauseFunctions    = NdisPauseFunctionsUnsupported;
            src = &linkState;
            srcLen = (ULONG)sizeof(linkState);
            break;
        }
        case OID_GEN_INTERRUPT_MODERATION:
            g7_zero(&intrMod, (ULONG)sizeof(intrMod));
            intrMod.Header.Type     = NDIS_OBJECT_TYPE_DEFAULT;
            intrMod.Header.Revision = NDIS_INTERRUPT_MODERATION_PARAMETERS_REVISION_1;
            intrMod.Header.Size     = (USHORT)NDIS_SIZEOF_INTERRUPT_MODERATION_PARAMETERS_REVISION_1;
            intrMod.InterruptModeration = NdisInterruptModerationNotSupported;
            src = &intrMod;
            srcLen = (ULONG)sizeof(intrMod);
            break;
        case OID_GEN_TRANSMIT_BUFFER_SPACE:
        case OID_GEN_RECEIVE_BUFFER_SPACE:
            u32 = G7NET_RING_LEN * G7NET_ETH_MAX_FRAME;
            break;
        case OID_GEN_TRANSMIT_BLOCK_SIZE:
        case OID_GEN_RECEIVE_BLOCK_SIZE:
        case OID_GEN_MAXIMUM_TOTAL_SIZE:
            u32 = G7NET_ETH_MAX_FRAME;
            break;
        case OID_GEN_VENDOR_ID:
            u32 = ((ULONG)a->PermMac[0] << 16) | ((ULONG)a->PermMac[1] << 8) | (ULONG)a->PermMac[2];
            break;
        case OID_GEN_VENDOR_DESCRIPTION:
            src = vendorDesc;
            srcLen = (ULONG)sizeof(vendorDesc);
            break;
        case OID_GEN_VENDOR_DRIVER_VERSION:
            u32 = 0x00010000u;
            break;
        case OID_GEN_DRIVER_VERSION:
            u16 = 0x0600u;
            src = &u16;
            srcLen = (ULONG)sizeof(u16);
            break;
        case OID_GEN_CURRENT_PACKET_FILTER:
            u32 = a->PacketFilter;
            break;
        case OID_GEN_MAC_OPTIONS:
            u32 = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA |
                  NDIS_MAC_OPTION_TRANSFERS_NOT_PEND |
                  NDIS_MAC_OPTION_NO_LOOPBACK;
            break;
        case OID_GEN_MEDIA_CONNECT_STATUS: {
            BOOLEAN up = g7_hw_link_sync(a);
            u32 = up ? (ULONG)NdisMediaStateConnected : (ULONG)NdisMediaStateDisconnected;
            break;
        }
#ifdef OID_GEN_MEDIA_DUPLEX_STATE
        case OID_GEN_MEDIA_DUPLEX_STATE: {
            BOOLEAN up = g7_hw_link_sync(a);
            u32 = up ? (ULONG)MediaDuplexStateFull : (ULONG)MediaDuplexStateUnknown;
            break;
        }
#endif
#ifdef OID_GEN_TRANSMIT_QUEUE_LENGTH
        case OID_GEN_TRANSMIT_QUEUE_LENGTH:
            NdisAcquireSpinLock(&a->Lock);
            u32 = a->TxInFlight;
            NdisReleaseSpinLock(&a->Lock);
            break;
#endif
        case OID_GEN_MAXIMUM_SEND_PACKETS:
            u32 = 64u;
            break;
        case OID_GEN_XMIT_OK:
            NdisAcquireSpinLock(&a->Lock);
            u64 = a->TxUcastPkts + a->TxMcastPkts + a->TxBcastPkts;
            NdisReleaseSpinLock(&a->Lock);
            src = &u64;
            srcLen = (bufLen >= sizeof(ULONG64)) ? (ULONG)sizeof(ULONG64) : (ULONG)sizeof(ULONG);
            break;
        case OID_GEN_RCV_OK:
            NdisAcquireSpinLock(&a->Lock);
            u64 = a->RxUcastPkts + a->RxMcastPkts + a->RxBcastPkts;
            NdisReleaseSpinLock(&a->Lock);
            src = &u64;
            srcLen = (bufLen >= sizeof(ULONG64)) ? (ULONG)sizeof(ULONG64) : (ULONG)sizeof(ULONG);
            break;
        case OID_GEN_XMIT_ERROR:
            NdisAcquireSpinLock(&a->Lock);
            u32 = (ULONG)a->TxErr;
            NdisReleaseSpinLock(&a->Lock);
            break;
        case OID_GEN_RCV_ERROR:
            NdisAcquireSpinLock(&a->Lock);
            u32 = (ULONG)a->RxErr;
            NdisReleaseSpinLock(&a->Lock);
            break;
        case OID_GEN_RCV_NO_BUFFER:
            NdisAcquireSpinLock(&a->Lock);
            u32 = (ULONG)a->RxDiscards;
            NdisReleaseSpinLock(&a->Lock);
            break;
        case OID_GEN_STATISTICS:
            g7_zero(&stats, (ULONG)sizeof(stats));
            stats.Header.Type     = NDIS_OBJECT_TYPE_DEFAULT;
            stats.Header.Revision = NDIS_STATISTICS_INFO_REVISION_1;
            stats.Header.Size     = (USHORT)NDIS_SIZEOF_STATISTICS_INFO_REVISION_1;
            stats.SupportedStatistics = G7NET_OID_STATS_VALID_FLAGS;
            NdisAcquireSpinLock(&a->Lock);
            stats.ifInDiscards         = a->RxDiscards;
            stats.ifInErrors           = a->RxErr;
            stats.ifHCInUcastPkts      = a->RxUcastPkts;
            stats.ifHCInMulticastPkts  = a->RxMcastPkts;
            stats.ifHCInBroadcastPkts  = a->RxBcastPkts;
            stats.ifHCInUcastOctets    = a->RxUcastBytes;
            stats.ifHCInMulticastOctets = a->RxMcastBytes;
            stats.ifHCInBroadcastOctets = a->RxBcastBytes;
            stats.ifHCInOctets         = a->RxUcastBytes + a->RxMcastBytes + a->RxBcastBytes;
            stats.ifOutDiscards        = a->TxDiscards;
            stats.ifOutErrors          = a->TxErr;
            stats.ifHCOutUcastPkts     = a->TxUcastPkts;
            stats.ifHCOutMulticastPkts = a->TxMcastPkts;
            stats.ifHCOutBroadcastPkts = a->TxBcastPkts;
            stats.ifHCOutUcastOctets   = a->TxUcastBytes;
            stats.ifHCOutMulticastOctets = a->TxMcastBytes;
            stats.ifHCOutBroadcastOctets = a->TxBcastBytes;
            stats.ifHCOutOctets        = a->TxUcastBytes + a->TxMcastBytes + a->TxBcastBytes;
            NdisReleaseSpinLock(&a->Lock);
            src = &stats;
            srcLen = (ULONG)sizeof(stats);
            break;
        case OID_802_3_PERMANENT_ADDRESS:
            src = a->PermMac;
            srcLen = 6u;
            break;
        case OID_802_3_CURRENT_ADDRESS:
            src = a->CurrMac;
            srcLen = 6u;
            break;
        case OID_802_3_MULTICAST_LIST:
            NdisAcquireSpinLock(&a->Lock);
            srcLen = (a->McastCount <= G7NET_MAX_MCAST) ? (a->McastCount * 6u) : 0u;
            if (srcLen > 0u) {
                g7_copy(mcastCopy, a->McastList, srcLen);
            }
            NdisReleaseSpinLock(&a->Lock);
            src = mcastCopy;
            break;
        case OID_802_3_MAXIMUM_LIST_SIZE:
            u32 = G7NET_MAX_MCAST;
            break;
        case OID_802_3_RCV_ERROR_ALIGNMENT:
        case OID_802_3_XMIT_ONE_COLLISION:
        case OID_802_3_XMIT_MORE_COLLISIONS:
            u32 = 0u;
            break;
        default:
            return NDIS_STATUS_NOT_SUPPORTED;
        }

        if (bufLen < srcLen) {
            OidRequest->DATA.QUERY_INFORMATION.BytesNeeded = srcLen;
            return NDIS_STATUS_BUFFER_TOO_SHORT;
        }
        if (srcLen > 0u) {
            if (buf == NULL) {
                return NDIS_STATUS_INVALID_DATA;
            }
            g7_copy(buf, src, srcLen);
        }
        OidRequest->DATA.QUERY_INFORMATION.BytesWritten = srcLen;
        return NDIS_STATUS_SUCCESS;
    }

    if (OidRequest->RequestType == NdisRequestSetInformation) {
        NDIS_OID oid = OidRequest->DATA.SET_INFORMATION.Oid;
        PVOID buf = OidRequest->DATA.SET_INFORMATION.InformationBuffer;
        ULONG bufLen = OidRequest->DATA.SET_INFORMATION.InformationBufferLength;

        OidRequest->DATA.SET_INFORMATION.BytesRead = 0u;
        OidRequest->DATA.SET_INFORMATION.BytesNeeded = 0u;

        switch (oid) {
        case OID_GEN_CURRENT_PACKET_FILTER: {
            ULONG filter;
            if (bufLen < sizeof(ULONG)) {
                OidRequest->DATA.SET_INFORMATION.BytesNeeded = (ULONG)sizeof(ULONG);
                return NDIS_STATUS_INVALID_LENGTH;
            }
            if (buf == NULL) {
                return NDIS_STATUS_INVALID_DATA;
            }
            g7_copy(&filter, buf, (ULONG)sizeof(ULONG));
            if ((filter & ~(ULONG)(NDIS_PACKET_TYPE_DIRECTED |
                                   NDIS_PACKET_TYPE_MULTICAST |
                                   NDIS_PACKET_TYPE_ALL_MULTICAST |
                                   NDIS_PACKET_TYPE_BROADCAST |
                                   NDIS_PACKET_TYPE_PROMISCUOUS)) != 0u) {
                return NDIS_STATUS_NOT_SUPPORTED;
            }
            NdisAcquireSpinLock(&a->Lock);
            a->PacketFilter = filter;
            NdisReleaseSpinLock(&a->Lock);
            g7_hw_apply_filter_sync(a);
            OidRequest->DATA.SET_INFORMATION.BytesRead = (ULONG)sizeof(ULONG);
            return NDIS_STATUS_SUCCESS;
        }
        case OID_GEN_CURRENT_LOOKAHEAD: {
            ULONG look;
            if (bufLen < sizeof(ULONG)) {
                OidRequest->DATA.SET_INFORMATION.BytesNeeded = (ULONG)sizeof(ULONG);
                return NDIS_STATUS_INVALID_LENGTH;
            }
            if (buf == NULL) {
                return NDIS_STATUS_INVALID_DATA;
            }
            g7_copy(&look, buf, (ULONG)sizeof(ULONG));
            if (look > G7NET_ETH_MTU) {
                return NDIS_STATUS_INVALID_DATA;
            }
            a->Lookahead = look;
            OidRequest->DATA.SET_INFORMATION.BytesRead = (ULONG)sizeof(ULONG);
            return NDIS_STATUS_SUCCESS;
        }
        case OID_802_3_MULTICAST_LIST: {
            ULONG count;
            if ((bufLen % 6u) != 0u) {
                return NDIS_STATUS_INVALID_LENGTH;
            }
            count = bufLen / 6u;
            if (count > G7NET_MAX_MCAST) {
                return NDIS_STATUS_MULTICAST_FULL;
            }
            if (bufLen > 0u && buf == NULL) {
                return NDIS_STATUS_INVALID_DATA;
            }
            NdisAcquireSpinLock(&a->Lock);
            a->McastCount = count;
            if (bufLen > 0u) {
                g7_copy(a->McastList, buf, bufLen);
            }
            NdisReleaseSpinLock(&a->Lock);
            g7_hw_apply_filter_sync(a);
            OidRequest->DATA.SET_INFORMATION.BytesRead = bufLen;
            return NDIS_STATUS_SUCCESS;
        }
        case OID_GEN_LINK_PARAMETERS:
            if (bufLen < NDIS_SIZEOF_LINK_PARAMETERS_REVISION_1) {
                OidRequest->DATA.SET_INFORMATION.BytesNeeded = (ULONG)NDIS_SIZEOF_LINK_PARAMETERS_REVISION_1;
                return NDIS_STATUS_INVALID_LENGTH;
            }
            OidRequest->DATA.SET_INFORMATION.BytesRead = bufLen;
            return NDIS_STATUS_SUCCESS;
        default:
            return NDIS_STATUS_NOT_SUPPORTED;
        }
    }

    return NDIS_STATUS_NOT_SUPPORTED;
}

static VOID NTAPI
G7NetCancelOidRequest(IN NDIS_HANDLE MiniportAdapterContext, IN PVOID RequestId)
{
    (void)MiniportAdapterContext;
    (void)RequestId;
}

static BOOLEAN NTAPI
G7NetCheckForHang(IN NDIS_HANDLE MiniportAdapterContext)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)MiniportAdapterContext;
    if (a == NULL || a->Halting) {
        return FALSE;
    }
    g7_poll_and_indicate_link(a, FALSE);
    return FALSE;
}

static NDIS_STATUS NTAPI
G7NetReset(IN NDIS_HANDLE MiniportAdapterContext, OUT PBOOLEAN AddressingReset)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)MiniportAdapterContext;
    PNET_BUFFER_LIST abortedHead = NULL;
    PNET_BUFFER_LIST abortedTail = NULL;
    BOOLEAN shouldStart;
    BOOLEAN ok = TRUE;

    *AddressingReset = FALSE;
    if (a == NULL || a->Halting) {
        return NDIS_STATUS_FAILURE;
    }

    NdisAcquireSpinLock(&a->Lock);
    a->HwRunning = FALSE;
    NdisReleaseSpinLock(&a->Lock);

    g7_hw_stop_sync(a);

    NdisAcquireSpinLock(&a->Lock);
    g7_abort_tx_locked(a, NDIS_STATUS_RESET_IN_PROGRESS, &abortedHead, &abortedTail);
    shouldStart = (!a->Paused && !a->Halting) ? TRUE : FALSE;
    NdisReleaseSpinLock(&a->Lock);

    if (abortedHead != NULL) {
        NdisMSendNetBufferListsComplete(a->AdapterHandle, abortedHead, 0u);
    }

    if (shouldStart) {
        ok = g7_hw_start_sync(a);
    }
    return ok ? NDIS_STATUS_SUCCESS : NDIS_STATUS_FAILURE;
}

static NDIS_STATUS NTAPI
G7NetPause(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PNDIS_MINIPORT_PAUSE_PARAMETERS MiniportPauseParameters)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)MiniportAdapterContext;
    PNET_BUFFER_LIST abortedHead = NULL;
    PNET_BUFFER_LIST abortedTail = NULL;
    BOOLEAN pending;

    (void)MiniportPauseParameters;
    if (a == NULL) {
        return NDIS_STATUS_SUCCESS;
    }

    NdisAcquireSpinLock(&a->Lock);
    a->Paused = TRUE;
    NdisReleaseSpinLock(&a->Lock);

    if (a->InterruptHandle != NULL) {
        NdisMSynchronizeWithInterruptEx(a->InterruptHandle, 0u, g7_sync_disable_inea_cb, a);
    }
    g7_hw_stop_sync(a);

    NdisAcquireSpinLock(&a->Lock);
    g7_abort_tx_locked(a, NDIS_STATUS_PAUSED, &abortedHead, &abortedTail);
    pending = (a->OutstandingRx > 0u || a->InDpc) ? TRUE : FALSE;
    if (pending) {
        a->PausePending = TRUE;
    }
    NdisReleaseSpinLock(&a->Lock);

    if (abortedHead != NULL) {
        NdisMSendNetBufferListsComplete(a->AdapterHandle, abortedHead, 0u);
    }

    return pending ? NDIS_STATUS_PENDING : NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS NTAPI
G7NetRestart(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PNDIS_MINIPORT_RESTART_PARAMETERS MiniportRestartParameters)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)MiniportAdapterContext;
    (void)MiniportRestartParameters;

    if (a == NULL || a->Halting) {
        return NDIS_STATUS_FAILURE;
    }

    NdisAcquireSpinLock(&a->Lock);
    a->Paused = FALSE;
    a->PausePending = FALSE;
    NdisReleaseSpinLock(&a->Lock);

    if (!g7_hw_start_sync(a)) {
        NdisAcquireSpinLock(&a->Lock);
        a->Paused = TRUE;
        NdisReleaseSpinLock(&a->Lock);
        return NDIS_STATUS_FAILURE;
    }

    g7_poll_and_indicate_link(a, FALSE);
    return NDIS_STATUS_SUCCESS;
}

static VOID NTAPI
G7NetDevicePnPEventNotify(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PNET_DEVICE_PNP_EVENT NetDevicePnPEvent)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)MiniportAdapterContext;
    if (a != NULL && NetDevicePnPEvent != NULL &&
        NetDevicePnPEvent->DevicePnPEvent == NdisDevicePnPEventSurpriseRemoved) {
        a->Halting = TRUE;
        a->Paused = TRUE;
        g7_hw_stop_sync(a);
    }
}

static VOID NTAPI
G7NetShutdown(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN NDIS_SHUTDOWN_ACTION ShutdownAction)
{
    PG7NET_ADAPTER a = (PG7NET_ADAPTER)MiniportAdapterContext;
    (void)ShutdownAction;
    if (a != NULL) {
        a->Halting = TRUE;
        a->Paused = TRUE;
        /* Direct stop: ShutdownEx may execute at HIGH_LEVEL on bugcheck */
        pcnet_hw_stop_raw(a);
    }
}

static VOID NTAPI
G7NetProcessSGList(
    IN PDEVICE_OBJECT DeviceObject,
    IN PVOID Reserved,
    IN PSCATTER_GATHER_LIST ScatterGatherListBuffer,
    IN PVOID Context)
{
    (void)DeviceObject;
    (void)Reserved;
    (void)ScatterGatherListBuffer;
    (void)Context;
}

static VOID
g7_free_adapter(PG7NET_ADAPTER a)
{
    if (a == NULL) {
        return;
    }

    a->Halting = TRUE;
    a->Paused = TRUE;
    g7_hw_stop_sync(a);

    if (a->InterruptHandle != NULL) {
        NdisMDeregisterInterruptEx(a->InterruptHandle);
        a->InterruptHandle = NULL;
    }

    g7_free_rx_pool(a);

    if (a->DmaVirt != NULL) {
        g7_zero(a->DmaVirt, G7NET_DMA_TOTAL);
        NdisMFreeSharedMemory(a->AdapterHandle, G7NET_DMA_TOTAL, FALSE, a->DmaVirt, a->DmaPhys);
        a->DmaVirt = NULL;
    }

    if (a->DmaHandle != NULL) {
        NdisMDeregisterScatterGatherDma(a->DmaHandle);
        a->DmaHandle = NULL;
    }

    if (a->IoRegistered) {
        NdisMDeregisterIoPortRange(a->AdapterHandle, a->IoPortStart, a->IoPortLen, a->IoPortBase);
        a->IoRegistered = FALSE;
    }

    if (a->MmioMapped) {
        NdisMUnmapIoSpace(a->AdapterHandle, a->MmioBase, a->MmioLen);
        a->MmioMapped = FALSE;
    }

    if (a->LockInit) {
        NdisFreeSpinLock(&a->Lock);
        a->LockInit = FALSE;
    }

    NdisFreeMemory(a, (UINT)sizeof(*a), 0u);
}

static VOID NTAPI
G7NetHalt(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN NDIS_HALT_ACTION HaltAction)
{
    (void)HaltAction;
    g7_free_adapter((PG7NET_ADAPTER)MiniportAdapterContext);
}

static NDIS_STATUS NTAPI
G7NetInitialize(
    IN NDIS_HANDLE MiniportAdapterHandle,
    IN NDIS_HANDLE MiniportDriverContext,
    IN PNDIS_MINIPORT_INIT_PARAMETERS MiniportInitParameters)
{
    PG7NET_ADAPTER a = NULL;
    G7NET_PCI_HDR pci;
    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES regAttrs;
    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES genAttrs;
    NDIS_SG_DMA_DESCRIPTION sgDma;
    NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS intrChars;
    NDIS_CONFIGURATION_OBJECT cfgObj;
    NDIS_HANDLE cfgHandle = NULL;
    PNDIS_RESOURCE_LIST resList;
    NDIS_STATUS st;
    BOOLEAN foundPort = FALSE;
    BOOLEAN foundMem = FALSE;
    BOOLEAN foundIrq = FALSE;
    UINT portStart = 0u, portLen = 0u;
    NDIS_PHYSICAL_ADDRESS memStart;
    UINT memLen = 0u;
    ULONG i;

    (void)MiniportDriverContext;
    memStart.QuadPart = 0;

    if (MiniportInitParameters == NULL || MiniportInitParameters->AllocatedResources == NULL) {
        return NDIS_STATUS_ADAPTER_NOT_FOUND;
    }

    /* 1. Strict PCI identity check: AMD PCnet-PCI 1022:2000, Class 02/00, Type 0 */
    g7_zero(&pci, (ULONG)sizeof(pci));
    if (NdisMGetBusData(MiniportAdapterHandle, PCI_WHICHSPACE_CONFIG, 0u,
                        &pci, (ULONG)sizeof(pci)) < sizeof(pci)) {
        return NDIS_STATUS_ADAPTER_NOT_FOUND;
    }
    if (pci.VendorID != G7NET_PCI_VEN_AMD ||
        pci.DeviceID != G7NET_PCI_DEV_PCNET ||
        pci.BaseClass != 0x02u ||
        pci.SubClass != 0x00u ||
        (pci.HeaderType & 0x7Fu) != 0x00u) {
        return NDIS_STATUS_ADAPTER_NOT_FOUND;
    }

    /* 2. Parse PnP-assigned PCI resources (BAR0 I/O >= 32B or BAR1 MMIO >= 32B + IRQ) */
    resList = MiniportInitParameters->AllocatedResources;
    for (i = 0u; i < resList->Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &resList->PartialDescriptors[i];
        if (d->Type == CmResourceTypePort && !foundPort && d->u.Port.Length >= 32u) {
            foundPort = TRUE;
            portStart = (UINT)d->u.Port.Start.LowPart;
            portLen = d->u.Port.Length;
        } else if (d->Type == CmResourceTypeMemory && !foundMem && d->u.Memory.Length >= 32u) {
            foundMem = TRUE;
            memStart = d->u.Memory.Start;
            memLen = d->u.Memory.Length;
        } else if (d->Type == CmResourceTypeInterrupt && !foundIrq) {
            foundIrq = TRUE;
        }
    }
    if (!foundIrq || (!foundPort && !foundMem)) {
        return NDIS_STATUS_ADAPTER_NOT_FOUND;
    }

    /* 3. Allocate adapter context (NDIS 6.0 starts in Paused state until MiniportRestart) */
    a = (PG7NET_ADAPTER)NdisAllocateMemoryWithTagPriority(
        MiniportAdapterHandle, (UINT)sizeof(*a), G7NET_TAG, NormalPoolPriority);
    if (a == NULL) {
        return NDIS_STATUS_RESOURCES;
    }
    g7_zero(a, (ULONG)sizeof(*a));
    a->AdapterHandle = MiniportAdapterHandle;
    a->Paused = TRUE;
    a->Lookahead = G7NET_ETH_MTU;
    a->PacketFilter = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_BROADCAST;
    NdisAllocateSpinLock(&a->Lock);
    a->LockInit = TRUE;

    /* 4. Register NDIS 6.0 miniport registration attributes first (mandatory) */
    g7_zero(&regAttrs, (ULONG)sizeof(regAttrs));
    regAttrs.Header.Type     = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
    regAttrs.Header.Revision = NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
    regAttrs.Header.Size     = (USHORT)NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
    regAttrs.MiniportAdapterContext = a;
    regAttrs.AttributeFlags = NDIS_MINIPORT_ATTRIBUTES_HARDWARE_DEVICE |
                              NDIS_MINIPORT_ATTRIBUTES_BUS_MASTER |
                              NDIS_MINIPORT_ATTRIBUTES_SURPRISE_REMOVE_OK;
    regAttrs.CheckForHangTimeInSeconds = 2u;
    regAttrs.InterfaceType = NdisInterfacePci;

    st = NdisMSetMiniportAttributes(
        MiniportAdapterHandle, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&regAttrs);
    if (st != NDIS_STATUS_SUCCESS) {
        g7_free_adapter(a);
        return st;
    }

    /* 5. Map hardware register space (prefer BAR0 I/O; fall back to BAR1 MMIO) */
    if (foundPort) {
        st = NdisMRegisterIoPortRange(&a->IoPortBase, MiniportAdapterHandle, portStart, portLen);
        if (st != NDIS_STATUS_SUCCESS) {
            g7_free_adapter(a);
            return st;
        }
        a->IoPortStart = portStart;
        a->IoPortLen = portLen;
        a->IoRegistered = TRUE;
        a->UseMmio = FALSE;
    } else {
        st = NdisMMapIoSpace((PVOID *)&a->MmioBase, MiniportAdapterHandle, memStart, memLen);
        if (st != NDIS_STATUS_SUCCESS || a->MmioBase == NULL) {
            g7_free_adapter(a);
            return (st != NDIS_STATUS_SUCCESS) ? st : NDIS_STATUS_RESOURCES;
        }
        a->MmioLen = memLen;
        a->MmioMapped = TRUE;
        a->UseMmio = TRUE;
    }

    /* 6. Read permanent MAC from APROM and check optional NetworkAddress override */
    for (i = 0u; i < 6u; ++i) {
        a->PermMac[i] = pcnet_rd8(a, i);
    }
    if (!g7_mac_valid(a->PermMac)) {
        g7_free_adapter(a);
        return NDIS_STATUS_ADAPTER_NOT_FOUND;
    }
    g7_copy(a->CurrMac, a->PermMac, 6u);

    g7_zero(&cfgObj, (ULONG)sizeof(cfgObj));
    cfgObj.Header.Type     = NDIS_OBJECT_TYPE_CONFIGURATION_OBJECT;
    cfgObj.Header.Revision = NDIS_CONFIGURATION_OBJECT_REVISION_1;
    cfgObj.Header.Size     = (USHORT)NDIS_SIZEOF_CONFIGURATION_OBJECT_REVISION_1;
    cfgObj.NdisHandle      = MiniportAdapterHandle;
    cfgObj.Flags           = 0u;
    st = NdisOpenConfigurationEx(&cfgObj, &cfgHandle);
    if (st == NDIS_STATUS_SUCCESS && cfgHandle != NULL) {
        PVOID netAddr = NULL;
        UINT netAddrLen = 0u;
        NdisReadNetworkAddress(&st, &netAddr, &netAddrLen, cfgHandle);
        if (st == NDIS_STATUS_SUCCESS && netAddr != NULL && netAddrLen == 6u &&
            g7_mac_valid((const UCHAR *)netAddr)) {
            g7_copy(a->CurrMac, netAddr, 6u);
        }
        NdisCloseConfiguration(cfgHandle);
    }

    /* 7. Register 32-bit Scatter/Gather DMA (Flags=0 => strictly < 4 GiB) */
    g7_zero(&sgDma, (ULONG)sizeof(sgDma));
    sgDma.Header.Type     = NDIS_OBJECT_TYPE_SG_DMA_DESCRIPTION;
    sgDma.Header.Revision = NDIS_SG_DMA_DESCRIPTION_REVISION_1;
    sgDma.Header.Size     = (USHORT)NDIS_SIZEOF_SG_DMA_DESCRIPTION_REVISION_1;
    sgDma.Flags           = 0u; /* 32-bit DMA required by PCnet SWSTYLE=2 */
    sgDma.MaximumPhysicalMapping = G7NET_BUF_STRIDE;
    sgDma.ProcessSGListHandler   = G7NetProcessSGList;
    sgDma.SharedMemAllocateCompleteHandler = NULL;

    st = NdisMRegisterScatterGatherDma(MiniportAdapterHandle, &sgDma, &a->DmaHandle);
    if (st != NDIS_STATUS_SUCCESS || a->DmaHandle == NULL) {
        g7_free_adapter(a);
        return (st != NDIS_STATUS_SUCCESS) ? st : NDIS_STATUS_RESOURCES;
    }

    NdisMAllocateSharedMemory(MiniportAdapterHandle, G7NET_DMA_TOTAL, FALSE,
                              (PVOID *)&a->DmaVirt, &a->DmaPhys);
    if (a->DmaVirt == NULL ||
        a->DmaPhys.HighPart != 0 ||
        (a->DmaPhys.LowPart & 0x0Fu) != 0u ||
        (ULONGLONG)a->DmaPhys.LowPart + (ULONGLONG)G7NET_DMA_TOTAL > 0xFFFFFFFFULL) {
        g7_free_adapter(a);
        return NDIS_STATUS_RESOURCES;
    }
    g7_zero(a->DmaVirt, G7NET_DMA_TOTAL);

    /* 8. Verify PCnet DWIO/SWSTYLE=2 init block handshake, then quiesce until Restart */
    if (!pcnet_hw_start_raw(a, FALSE)) {
        g7_free_adapter(a);
        return NDIS_STATUS_DEVICE_FAILED;
    }
    a->LinkUp = pcnet_hw_link_raw(a);
    pcnet_hw_stop_raw(a);

    /* 9. Pre-allocate NDIS 6.0 RX NBL / MDL / buffer pool */
    if (!g7_alloc_rx_pool(a)) {
        g7_free_adapter(a);
        return NDIS_STATUS_RESOURCES;
    }

    /* 10. Register NDIS 6.0 general adapter attributes (mandatory, Revision 1) */
    g7_zero(&genAttrs, (ULONG)sizeof(genAttrs));
    genAttrs.Header.Type     = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
    genAttrs.Header.Revision = NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_1;
    genAttrs.Header.Size     = (USHORT)NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_1;
    genAttrs.MediaType           = NdisMedium802_3;
    genAttrs.PhysicalMediumType  = NdisPhysicalMedium802_3;
    genAttrs.MtuSize             = G7NET_ETH_MTU;
    genAttrs.MaxXmitLinkSpeed    = G7NET_LINK_SPEED_BPS;
    genAttrs.XmitLinkSpeed       = a->LinkUp ? G7NET_LINK_SPEED_BPS : 0ULL;
    genAttrs.MaxRcvLinkSpeed     = G7NET_LINK_SPEED_BPS;
    genAttrs.RcvLinkSpeed        = a->LinkUp ? G7NET_LINK_SPEED_BPS : 0ULL;
    genAttrs.MediaConnectState   = a->LinkUp ? MediaConnectStateConnected : MediaConnectStateDisconnected;
    genAttrs.MediaDuplexState    = a->LinkUp ? MediaDuplexStateFull : MediaDuplexStateUnknown;
    genAttrs.LookaheadSize       = G7NET_ETH_MTU;
    genAttrs.PowerManagementCapabilities = NULL;
    genAttrs.MacOptions          = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA |
                                   NDIS_MAC_OPTION_TRANSFERS_NOT_PEND |
                                   NDIS_MAC_OPTION_NO_LOOPBACK;
    genAttrs.SupportedPacketFilters = NDIS_PACKET_TYPE_DIRECTED |
                                      NDIS_PACKET_TYPE_MULTICAST |
                                      NDIS_PACKET_TYPE_ALL_MULTICAST |
                                      NDIS_PACKET_TYPE_BROADCAST |
                                      NDIS_PACKET_TYPE_PROMISCUOUS;
    genAttrs.MaxMulticastListSize = G7NET_MAX_MCAST;
    genAttrs.MacAddressLength     = 6u;
    g7_copy(genAttrs.PermanentMacAddress, a->PermMac, 6u);
    g7_copy(genAttrs.CurrentMacAddress, a->CurrMac, 6u);
    genAttrs.RecvScaleCapabilities = NULL;
    genAttrs.AccessType           = NET_IF_ACCESS_BROADCAST;
    genAttrs.DirectionType        = NET_IF_DIRECTION_SENDRECEIVE;
    genAttrs.ConnectionType       = NET_IF_CONNECTION_DEDICATED;
    genAttrs.IfType               = IF_TYPE_ETHERNET_CSMACD;
    genAttrs.IfConnectorPresent   = TRUE;
    genAttrs.SupportedStatistics  = G7NET_GEN_SUPPORTED_STATS;
    genAttrs.SupportedPauseFunctions = NdisPauseFunctionsUnsupported;
    genAttrs.DataBackFillSize     = 0u;
    genAttrs.ContextBackFillSize  = 0u;
    genAttrs.SupportedOidList     = (PNDIS_OID)g_G7NetSupportedOids;
    genAttrs.SupportedOidListLength = (ULONG)sizeof(g_G7NetSupportedOids);
    genAttrs.AutoNegotiationFlags = 0u;

    st = NdisMSetMiniportAttributes(
        MiniportAdapterHandle, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&genAttrs);
    if (st != NDIS_STATUS_SUCCESS) {
        g7_free_adapter(a);
        return st;
    }

    /* 11. Register line-based shared PCI interrupt (NDIS 6.0) */
    g7_zero(&intrChars, (ULONG)sizeof(intrChars));
    intrChars.Header.Type     = NDIS_OBJECT_TYPE_MINIPORT_INTERRUPT;
    intrChars.Header.Revision = NDIS_MINIPORT_INTERRUPT_REVISION_1;
    intrChars.Header.Size     = (USHORT)NDIS_SIZEOF_MINIPORT_INTERRUPT_CHARACTERISTICS_REVISION_1;
    intrChars.InterruptHandler        = G7NetInterrupt;
    intrChars.InterruptDpcHandler     = G7NetInterruptDpc;
    intrChars.DisableInterruptHandler = G7NetDisableInterrupt;
    intrChars.EnableInterruptHandler  = G7NetEnableInterrupt;
    intrChars.MsiSupported            = FALSE;
    intrChars.MsiSyncWithAllMessages  = FALSE;

    st = NdisMRegisterInterruptEx(MiniportAdapterHandle, a, &intrChars, &a->InterruptHandle);
    if (st != NDIS_STATUS_SUCCESS || a->InterruptHandle == NULL) {
        g7_free_adapter(a);
        return (st != NDIS_STATUS_SUCCESS) ? st : NDIS_STATUS_RESOURCES;
    }

    return NDIS_STATUS_SUCCESS;
}

static VOID NTAPI
G7NetDriverUnload(IN PDRIVER_OBJECT DriverObject)
{
    (void)DriverObject;
    if (g_G7NetDriverHandle != NULL) {
        NdisMDeregisterMiniportDriver(g_G7NetDriverHandle);
        g_G7NetDriverHandle = NULL;
    }
}

/* Guarantee a genuine DIR64 base relocation entry on AMD64 PE32+ images. */
static const PVOID g_G7NetRelocAnchor __attribute__((used)) = (PVOID)(ULONG_PTR)G7NetInitialize;

NTSTATUS NTAPI
DriverEntry(IN PDRIVER_OBJECT DriverObject, IN PUNICODE_STRING RegistryPath)
{
    NDIS_MINIPORT_DRIVER_CHARACTERISTICS chars;
    NDIS_STATUS status;

    g7_zero(&chars, (ULONG)sizeof(chars));
    chars.Header.Type     = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
    chars.Header.Revision = NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_1;
    chars.Header.Size     = (USHORT)NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_1;

    chars.MajorNdisVersion   = 6u;
    chars.MinorNdisVersion   = 0u;
    chars.MajorDriverVersion = 1u;
    chars.MinorDriverVersion = 0u;
    chars.Flags              = 0u;

    chars.SetOptionsHandler           = NULL;
    chars.InitializeHandlerEx         = G7NetInitialize;
    chars.HaltHandlerEx               = G7NetHalt;
    chars.UnloadHandler               = G7NetDriverUnload;
    chars.PauseHandler                = G7NetPause;
    chars.RestartHandler              = G7NetRestart;
    chars.OidRequestHandler           = G7NetOidRequest;
    chars.SendNetBufferListsHandler   = G7NetSendNetBufferLists;
    chars.ReturnNetBufferListsHandler = G7NetReturnNetBufferLists;
    chars.CancelSendHandler           = G7NetCancelSend;
    chars.CheckForHangHandlerEx       = G7NetCheckForHang;
    chars.ResetHandlerEx              = G7NetReset;
    chars.DevicePnPEventNotifyHandler = G7NetDevicePnPEventNotify;
    chars.ShutdownHandlerEx           = G7NetShutdown;
    chars.CancelOidRequestHandler     = G7NetCancelOidRequest;

    status = NdisMRegisterMiniportDriver(
        DriverObject, RegistryPath, NULL, &chars, &g_G7NetDriverHandle);
    if (status != NDIS_STATUS_SUCCESS) {
        g_G7NetDriverHandle = NULL;
        return (NTSTATUS)status;
    }
    return STATUS_SUCCESS;
}
