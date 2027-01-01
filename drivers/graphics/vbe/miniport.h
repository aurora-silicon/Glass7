/*
 * Glass7 Opt-in NT 6.0 / 6.1 AMD64 XPDM VideoPort Display Miniport (G7VBE.SYS)
 *
 * Targets: Windows Vista SP2 (NT 6.0) and Windows 7 SP1 (NT 6.1) x64 on
 * QEMU standard VGA (-vga std) and Glass7 AuroraCsm emulated PCI 1234:1111
 * Bochs VBE DISPI VGA.
 *
 * Pure freestanding Ring-0 VideoPort miniport importing exclusively from
 * VIDEOPRT.SYS (zero NTOSKRNL, HAL, CRT, FPU/MMX/SSE, or sibling Glass deps).
 */
#ifndef GLASS7_VBE_MINIPORT_H
#define GLASS7_VBE_MINIPORT_H

#ifndef _AMD64_
#define _AMD64_ 1
#endif

#include <ntdef.h>
#include <winerror.h>
#include <devioctl.h>
#include <ddk/miniport.h>
#include <ddk/video.h>

/* ---------------------------------------------------------------------------
 * PCI & Bochs VBE DISPI Hardware Contract (AuroraCsm + QEMU std VGA)
 * --------------------------------------------------------------------------- */
#define G7VBE_PCI_VENDOR_ID             0x1234u
#define G7VBE_PCI_DEVICE_ID             0x1111u
#define G7VBE_PCI_CLASS_DISPLAY         0x03u
#define G7VBE_PCI_SUBCLASS_VGA          0x00u
#define G7VBE_PCI_SUBCLASS_OTHER        0x80u
#define G7VBE_PCI_PROGIF_STANDARD       0x00u

#define G7VBE_PCI_CMD_IO_ENABLE         0x0001u
#define G7VBE_PCI_CMD_MEM_ENABLE        0x0002u

/*
 * Bochs VBE DISPI legacy I/O ports:
 *   0x01CE (16-bit index: bytes 0x01CE..0x01CF)
 *   0x01CF (16-bit data:  bytes 0x01CF..0x01D0)
 * Byte span is strictly 3 bytes [0x01CE, 0x01D0].
 */
#define G7VBE_DISPI_IOPORT_INDEX        0x01CEu
#define G7VBE_DISPI_IOPORT_DATA         0x01CFu
#define G7VBE_DISPI_IOPORT_LEN          3u

/* Optional QEMU std VGA / bochs-display BAR2 MMIO register layout */
#define G7VBE_MMIO_BAR2_MIN_LEN         0x1000u
#define G7VBE_MMIO_DISPI_OFFSET         0x0500u

/* Optional PnP-assigned legacy VGA I/O range (used solely for PAS unblank) */
#define G7VBE_VGA_IOPORT_BASE           0x03C0u
#define G7VBE_VGA_IOPORT_END            0x03DFu
#define G7VBE_VGA_PORT_ATTR_INDEX       0x03C0u
#define G7VBE_VGA_PORT_INPUT_STATUS1    0x03DAu
#define G7VBE_VGA_ATTR_PAS_ENABLE       0x20u

/* Bochs VBE DISPI register indices (AuroraCsmDevices.c + QEMU hw/display/vga.c) */
#define VBE_DISPI_INDEX_ID              0x0000u
#define VBE_DISPI_INDEX_XRES            0x0001u
#define VBE_DISPI_INDEX_YRES            0x0002u
#define VBE_DISPI_INDEX_BPP             0x0003u
#define VBE_DISPI_INDEX_ENABLE          0x0004u
#define VBE_DISPI_INDEX_BANK            0x0005u
#define VBE_DISPI_INDEX_VIRT_WIDTH      0x0006u
#define VBE_DISPI_INDEX_VIRT_HEIGHT     0x0007u
#define VBE_DISPI_INDEX_X_OFFSET        0x0008u
#define VBE_DISPI_INDEX_Y_OFFSET        0x0009u
#define VBE_DISPI_INDEX_VIDEO_MEMORY_64K 0x000Au

/* Bochs VBE DISPI ID versions */
#define VBE_DISPI_ID0                   0xB0C0u
#define VBE_DISPI_ID1                   0xB0C1u
#define VBE_DISPI_ID2                   0xB0C2u
#define VBE_DISPI_ID3                   0xB0C3u
#define VBE_DISPI_ID4                   0xB0C4u
#define VBE_DISPI_ID5                   0xB0C5u

/* Bochs VBE DISPI enable register bits */
#define VBE_DISPI_DISABLED              0x0000u
#define VBE_DISPI_ENABLED               0x0001u
#define VBE_DISPI_GETCAPS               0x0002u /* Never written: breaks AuroraCsm */
#define VBE_DISPI_8BIT_DAC              0x0020u
#define VBE_DISPI_LFB_ENABLED           0x0040u
#define VBE_DISPI_NOCLEARMEM            0x0080u

#define VBE_DISPI_BPP_32                0x0020u

/* Strict VRAM and mode bounds */
#define G7VBE_MIN_LFB_PHYS              0x00100000ULL       /* Above 1 MiB / legacy VGA */
#define G7VBE_MIN_VRAM_BYTES            (2u * 1024u * 1024u) /* >= 2 MiB (800x600x32 = 1.83 MiB) */
#define G7VBE_MAX_VRAM_BYTES            (256u * 1024u * 1024u)
#define G7VBE_PAGE_SIZE                 0x1000u
#define G7VBE_PAGE_MASK                 (G7VBE_PAGE_SIZE - 1u)

#define G7VBE_MAX_ACCESS_RANGES         16u
#define G7VBE_MAX_MODES                 16u
#define G7VBE_MAX_MAPPINGS              16u
#define G7VBE_DEFAULT_REFRESH_HZ        60u
#define G7VBE_SUPPORTED_MODE_FLAGS      (VIDEO_MODE_NO_ZERO_MEMORY | VIDEO_MODE_MAP_MEM_LINEAR)

/* Standard 64-byte PCI Type 0 configuration header */
typedef struct _G7VBE_PCI_HDR {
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
} G7VBE_PCI_HDR;

typedef struct _G7VBE_MODE_ENTRY {
    ULONG Width;
    ULONG Height;
    ULONG Stride;
    ULONG FrameBytes;
} G7VBE_MODE_ENTRY;

typedef struct _G7VBE_MAPPING_SLOT {
    BOOLEAN InUse;
    PVOID   VirtualAddress;
    ULONG   Length;
} G7VBE_MAPPING_SLOT;

typedef struct _G7VBE_DEVICE_EXT {
    /* Verified hardware identity */
    BOOLEAN           HwReady;
    BOOLEAN           Initialized;
    USHORT            VendorId;
    USHORT            DeviceId;
    USHORT            DispiId;
    UCHAR             RevisionId;
    UCHAR             SubClass;

    /* Verified LFB aperture (BAR0 clamped by DISPI VIDEO_MEMORY_64K) */
    PHYSICAL_ADDRESS  LfbPhysBase;
    ULONG             Bar0Length;
    ULONG             VramSize;

    /* PnP-assigned Bochs DISPI register interface (I/O primary, BAR2 MMIO fallback) */
    BOOLEAN           DispiUseMmio;
    PVOID             DispiIoBase;
    PUSHORT           DispiIndexPort;
    PUSHORT           DispiDataPort;
    PUCHAR            DispiMmioBase;

    /* Optional PnP-assigned VGA I/O range (0x03C0..0x03DF) for Attribute PAS unblank */
    PVOID             VgaIoBase;
    PUCHAR            VgaAttrPort;
    PUCHAR            VgaInputStatus1Port;

    /* Validated 32bpp mode table (all entries strictly fit inside VramSize) */
    ULONG             ModeCount;
    G7VBE_MODE_ENTRY  Modes[G7VBE_MAX_MODES];

    /* Active mode & power state */
    BOOLEAN           ModeSet;
    ULONG             CurrentModeIndex;
    VIDEO_POWER_STATE PowerState;

    /* Tracked system-space LFB mappings for safe concurrent mode switches & unmap guards */
    G7VBE_MAPPING_SLOT Mappings[G7VBE_MAX_MAPPINGS];
} G7VBE_DEVICE_EXT, *PG7VBE_DEVICE_EXT;

/* ---------------------------------------------------------------------------
 * Compile-time NT 6.0 / 6.1 AMD64 VideoPort ABI layout assertions
 * --------------------------------------------------------------------------- */
_Static_assert(sizeof(void *) == 8u, "G7VBE.SYS requires AMD64 LP64/LLP64 64-bit pointers");
_Static_assert(sizeof(G7VBE_PCI_HDR) == 64u, "G7VBE_PCI_HDR size mismatch");
_Static_assert(sizeof(VIDEO_HW_INITIALIZATION_DATA) == 0x90u, "VIDEO_HW_INITIALIZATION_DATA x64 size mismatch");
_Static_assert(__builtin_offsetof(VIDEO_HW_INITIALIZATION_DATA, HwFindAdapter) == 0x08u, "HwFindAdapter offset");
_Static_assert(__builtin_offsetof(VIDEO_HW_INITIALIZATION_DATA, HwStartIO) == 0x20u, "HwStartIO offset");
_Static_assert(__builtin_offsetof(VIDEO_HW_INITIALIZATION_DATA, HwResetHw) == 0x30u, "HwResetHw offset");
_Static_assert(__builtin_offsetof(VIDEO_HW_INITIALIZATION_DATA, HwSetPowerState) == 0x48u, "HwSetPowerState offset");
_Static_assert(__builtin_offsetof(VIDEO_HW_INITIALIZATION_DATA, HwGetPowerState) == 0x50u, "HwGetPowerState offset");
_Static_assert(__builtin_offsetof(VIDEO_HW_INITIALIZATION_DATA, HwGetVideoChildDescriptor) == 0x58u, "HwGetVideoChildDescriptor offset");
_Static_assert(__builtin_offsetof(VIDEO_HW_INITIALIZATION_DATA, HwGetLegacyResources) == 0x80u, "HwGetLegacyResources offset");
_Static_assert(sizeof(VIDEO_PORT_CONFIG_INFO) == 0x80u, "VIDEO_PORT_CONFIG_INFO x64 size mismatch");
_Static_assert(sizeof(VIDEO_ACCESS_RANGE) == 0x10u, "VIDEO_ACCESS_RANGE x64 size mismatch");
_Static_assert(sizeof(STATUS_BLOCK) == 0x10u, "STATUS_BLOCK x64 size mismatch");
_Static_assert(sizeof(VIDEO_REQUEST_PACKET) == 0x30u, "VIDEO_REQUEST_PACKET x64 size mismatch");
_Static_assert(sizeof(VIDEO_MODE) == 4u, "VIDEO_MODE size mismatch");
_Static_assert(sizeof(VIDEO_NUM_MODES) == 8u, "VIDEO_NUM_MODES size mismatch");
_Static_assert(sizeof(VIDEO_MODE_INFORMATION) == 80u, "VIDEO_MODE_INFORMATION size mismatch");
_Static_assert(sizeof(VIDEO_MEMORY) == 8u, "VIDEO_MEMORY x64 size mismatch");
_Static_assert(sizeof(VIDEO_MEMORY_INFORMATION) == 32u, "VIDEO_MEMORY_INFORMATION x64 size mismatch");
_Static_assert(sizeof(VIDEO_POWER_MANAGEMENT) == 12u, "VIDEO_POWER_MANAGEMENT size mismatch");
_Static_assert(sizeof(VIDEO_COLOR_CAPABILITIES) == 72u, "VIDEO_COLOR_CAPABILITIES size mismatch");
_Static_assert(sizeof(VIDEO_POINTER_CAPABILITIES) == 20u, "VIDEO_POINTER_CAPABILITIES size mismatch");
_Static_assert(sizeof(VIDEO_CHILD_ENUM_INFO) == 24u, "VIDEO_CHILD_ENUM_INFO x64 size mismatch");

/* Standard IOCTL code numeric verification */
_Static_assert(IOCTL_VIDEO_QUERY_AVAIL_MODES == 0x00230400u, "IOCTL_VIDEO_QUERY_AVAIL_MODES code");
_Static_assert(IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES == 0x00230404u, "IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES code");
_Static_assert(IOCTL_VIDEO_QUERY_CURRENT_MODE == 0x00230408u, "IOCTL_VIDEO_QUERY_CURRENT_MODE code");
_Static_assert(IOCTL_VIDEO_SET_CURRENT_MODE == 0x0023040Cu, "IOCTL_VIDEO_SET_CURRENT_MODE code");
_Static_assert(IOCTL_VIDEO_RESET_DEVICE == 0x00230410u, "IOCTL_VIDEO_RESET_DEVICE code");
_Static_assert(IOCTL_VIDEO_QUERY_POINTER_CAPABILITIES == 0x00230450u, "IOCTL_VIDEO_QUERY_POINTER_CAPABILITIES code");
_Static_assert(IOCTL_VIDEO_MAP_VIDEO_MEMORY == 0x00230458u, "IOCTL_VIDEO_MAP_VIDEO_MEMORY code");
_Static_assert(IOCTL_VIDEO_UNMAP_VIDEO_MEMORY == 0x0023045Cu, "IOCTL_VIDEO_UNMAP_VIDEO_MEMORY code");
_Static_assert(IOCTL_VIDEO_QUERY_COLOR_CAPABILITIES == 0x00230468u, "IOCTL_VIDEO_QUERY_COLOR_CAPABILITIES code");
_Static_assert(IOCTL_VIDEO_SET_POWER_MANAGEMENT == 0x0023046Cu, "IOCTL_VIDEO_SET_POWER_MANAGEMENT code");
_Static_assert(IOCTL_VIDEO_GET_POWER_MANAGEMENT == 0x00230470u, "IOCTL_VIDEO_GET_POWER_MANAGEMENT code");

#endif /* GLASS7_VBE_MINIPORT_H */
