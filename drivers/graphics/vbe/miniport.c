/*
 * Glass7 Opt-in NT 6.0 / 6.1 AMD64 XPDM VideoPort Display Miniport (G7VBE.SYS)
 *
 * Emulated PCI 1234:1111 Bochs VBE DISPI VGA miniport for Windows 7 SP1 x64
 * (and Vista SP2 x64) on QEMU std VGA (-vga std) and Glass7 AuroraCsm.
 *
 * Compatible with Microsoft inbox framebuf.dll and custom XPDM GDI display DLLs
 * using standard IOCTL_VIDEO_* interfaces.
 *
 * Security & Safety Invariants:
 * - Strict PCI Type 0 identity gate: VEN_1234 & DEV_1111, Class 03, ProgIf 00,
 *   valid memory BAR0 >= 2 MiB above 1 MiB. Never touches any other device.
 * - Zero arbitrary/unclaimed I/O: declares 0x01CE..0x01D0 strictly for 1234:1111
 *   via HwGetLegacyResources and maps ONLY PnP-assigned ranges returned by
 *   VideoPortGetAccessRanges via VideoPortGetDeviceBase (with optional BAR2 MMIO
 *   fallback on QEMU if 0x01CE is absent).
 * - Strict Bochs DISPI version negotiation (ID4 0xB0C4 or ID5 0xB0C5 only),
 *   never writing VBE_DISPI_GETCAPS (which disrupts AuroraCsm live scanout).
 * - Actual VRAM size = MIN(BAR0 length, DISPI VIDEO_MEMORY_64K * 65536). Every
 *   advertised and programmed 32bpp XRGB8888 mode is checked against actual VRAM
 *   and 8-pixel horizontal alignment with overflow-free 64-bit arithmetic.
 * - Full hardware readback validation on mode set, mode query, and reset.
 * - Multi-slot active LFB mapping table guards concurrent Win32k mode switches,
 *   truncation, double-unmap, and invalid-pointer unmap.
 * - Non-pageable, lock-free HwVidResetHw disables VBE DISPI cleanly and returns
 *   FALSE so HAL / bootvid can restore standard VGA mode on BSOD/reboot.
 * - Freestanding Ring 0: imports strictly from VIDEOPRT.SYS; zero CRT, zero
 *   FPU/MMX/SSE, zero DbgPrint/PII logging.
 */

#include "miniport.h"

/* ---------------------------------------------------------------------------
 * Candidate 32bpp XRGB8888 Mode Table
 *
 * Every width is divisible by 8 (QEMU / Bochs DISPI requirement).
 * Includes all required modes: 800x600, 1024x768, 1280x720, 1280x1024,
 * 1600x900, 1920x1080, plus standard 4:3/16:9/16:10 and J516c 1728x1117.
 * Filtered dynamically against actual verified VRAM during HwVidFindAdapter.
 * --------------------------------------------------------------------------- */
typedef struct _G7VBE_MODE_SPEC {
    ULONG Width;
    ULONG Height;
} G7VBE_MODE_SPEC;

static const G7VBE_MODE_SPEC g_G7VbeCandidateModes[] = {
    {  640u,  480u },
    {  800u,  600u },
    { 1024u,  768u },
    { 1152u,  864u },
    { 1280u,  720u },
    { 1280u,  800u },
    { 1280u,  960u },
    { 1280u, 1024u },
    { 1360u,  768u },
    { 1440u,  900u },
    { 1600u,  900u },
    { 1600u, 1200u },
    { 1680u, 1050u },
    { 1728u, 1117u },
    { 1920u, 1080u },
    { 1920u, 1200u }
};

#define G7VBE_CANDIDATE_COUNT \
    ((ULONG)(sizeof(g_G7VbeCandidateModes) / sizeof(g_G7VbeCandidateModes[0])))

_Static_assert(G7VBE_CANDIDATE_COUNT <= G7VBE_MAX_MODES, "Candidate modes exceed G7VBE_MAX_MODES");

/* Legacy Bochs DISPI I/O resource claimed via HwGetLegacyResources strictly for 1234:1111 */
static VIDEO_ACCESS_RANGE g_G7VbeLegacyResources[1] = {
    {
        { { G7VBE_DISPI_IOPORT_INDEX, 0L } },
        G7VBE_DISPI_IOPORT_LEN,
        1u, /* RangeInIoSpace = TRUE */
        0u, /* RangeVisible   = FALSE */
        1u, /* RangeShareable = TRUE */
        0u  /* RangePassive   = 0 */
    }
};

/* Informational UTF-16LE adapter metadata written to the device software key */
static WCHAR g_G7VbeKeyAdapterString[] = L"HardwareInformation.AdapterString";
static WCHAR g_G7VbeKeyChipType[]      = L"HardwareInformation.ChipType";
static WCHAR g_G7VbeKeyDacType[]       = L"HardwareInformation.DacType";
static WCHAR g_G7VbeKeyBiosString[]    = L"HardwareInformation.BiosString";
static WCHAR g_G7VbeKeyMemorySize[]    = L"HardwareInformation.MemorySize";

static WCHAR g_G7VbeAdapterString[]    = L"Glass7 Bochs VBE Display Adapter";
static WCHAR g_G7VbeChipType[]         = L"Bochs DISPI VBE";
static WCHAR g_G7VbeDacType[]          = L"Integrated RAMDAC";
static WCHAR g_G7VbeBiosString[]       = L"Glass7 VBE DISPI";

typedef struct _G7VBE_REG_STR_PARAM {
    PWSTR Name;
    PWSTR Value;
    ULONG ValueBytes;
} G7VBE_REG_STR_PARAM;

static const G7VBE_REG_STR_PARAM g_G7VbeRegStrParams[] = {
    { g_G7VbeKeyAdapterString, g_G7VbeAdapterString, sizeof(g_G7VbeAdapterString) },
    { g_G7VbeKeyChipType,      g_G7VbeChipType,      sizeof(g_G7VbeChipType)      },
    { g_G7VbeKeyDacType,       g_G7VbeDacType,       sizeof(g_G7VbeDacType)       },
    { g_G7VbeKeyBiosString,    g_G7VbeBiosString,    sizeof(g_G7VbeBiosString)    }
};

#define G7VBE_REG_STR_PARAM_COUNT \
    ((ULONG)(sizeof(g_G7VbeRegStrParams) / sizeof(g_G7VbeRegStrParams[0])))

/* ---------------------------------------------------------------------------
 * Freestanding Memory Helpers (avoid implicit compiler memset/memcpy calls)
 * --------------------------------------------------------------------------- */
static VOID
G7VbeZeroMem(
    PVOID Dst,
    ULONG Length
    )
{
    volatile UCHAR *p = (volatile UCHAR *)Dst;
    ULONG i;

    for (i = 0u; i < Length; i++) {
        p[i] = 0u;
    }
}

static ULONG
G7VbePageAlignUp(
    ULONG Value
    )
{
    if (Value > (0xFFFFFFFFu - G7VBE_PAGE_MASK)) {
        return 0u;
    }
    return (Value + G7VBE_PAGE_MASK) & ~G7VBE_PAGE_MASK;
}

/* ---------------------------------------------------------------------------
 * Bochs VBE DISPI Register Accessors (strictly through VideoPort-mapped bases)
 * --------------------------------------------------------------------------- */
static BOOLEAN
G7VbeHasDispiInterface(
    const G7VBE_DEVICE_EXT *DevExt
    )
{
    if (!DevExt) {
        return FALSE;
    }
    if (DevExt->DispiUseMmio) {
        return (DevExt->DispiMmioBase != NULL) ? TRUE : FALSE;
    }
    return (DevExt->DispiIndexPort != NULL && DevExt->DispiDataPort != NULL) ? TRUE : FALSE;
}

static USHORT
G7VbeDispiRead(
    const G7VBE_DEVICE_EXT *DevExt,
    USHORT Index
    )
{
    if (!G7VbeHasDispiInterface(DevExt) || Index > VBE_DISPI_INDEX_VIDEO_MEMORY_64K) {
        return 0xFFFFu;
    }

    if (DevExt->DispiUseMmio) {
        PUSHORT reg = (PUSHORT)(DevExt->DispiMmioBase + G7VBE_MMIO_DISPI_OFFSET + ((ULONG)Index << 1));
        return VideoPortReadRegisterUshort(reg);
    }

    VideoPortWritePortUshort(DevExt->DispiIndexPort, Index);
    return VideoPortReadPortUshort(DevExt->DispiDataPort);
}

static VOID
G7VbeDispiWrite(
    const G7VBE_DEVICE_EXT *DevExt,
    USHORT Index,
    USHORT Value
    )
{
    if (!G7VbeHasDispiInterface(DevExt) || Index > VBE_DISPI_INDEX_VIDEO_MEMORY_64K) {
        return;
    }

    if (DevExt->DispiUseMmio) {
        PUSHORT reg = (PUSHORT)(DevExt->DispiMmioBase + G7VBE_MMIO_DISPI_OFFSET + ((ULONG)Index << 1));
        VideoPortWriteRegisterUshort(reg, Value);
        return;
    }

    VideoPortWritePortUshort(DevExt->DispiIndexPort, Index);
    VideoPortWritePortUshort(DevExt->DispiDataPort, Value);
}

/*
 * Ensure QEMU's VGA Attribute Controller Palette Address Source (PAS, bit 5)
 * is set so qemu hw/display/vga.c never stays in GMODE_BLANK after mode switch.
 * Uses ONLY the PnP-assigned 0x03C0..0x03DF range when present.
 */
static VOID
G7VbeEnsureVgaUnblanked(
    const G7VBE_DEVICE_EXT *DevExt
    )
{
    if (!DevExt || DevExt->VgaInputStatus1Port == NULL || DevExt->VgaAttrPort == NULL) {
        return;
    }

    /* Reading 0x03DA resets the Attribute Controller flip-flop to index mode. */
    (VOID)VideoPortReadPortUchar(DevExt->VgaInputStatus1Port);
    VideoPortWritePortUchar(DevExt->VgaAttrPort, G7VBE_VGA_ATTR_PAS_ENABLE);
}

/* ---------------------------------------------------------------------------
 * Mode Table Construction, Formatting, Programming & Hardware Readback
 * --------------------------------------------------------------------------- */
static VOID
G7VbeBuildModeTable(
    PG7VBE_DEVICE_EXT DevExt
    )
{
    ULONG i;
    ULONG count = 0u;

    DevExt->ModeCount = 0u;

    for (i = 0u; i < G7VBE_CANDIDATE_COUNT; i++) {
        ULONG w = g_G7VbeCandidateModes[i].Width;
        ULONG h = g_G7VbeCandidateModes[i].Height;
        ULONGLONG stride64;
        ULONGLONG bytes64;

        if (w < 640u || h < 480u || (w & 7u) != 0u || w > 0xFFFFu || h > 0xFFFFu) {
            continue;
        }

        stride64 = (ULONGLONG)w * 4ULL;
        bytes64  = stride64 * (ULONGLONG)h;

        if (stride64 == 0ULL || stride64 > 0xFFFFFFFFULL) {
            continue;
        }
        if (bytes64 == 0ULL || bytes64 > (ULONGLONG)DevExt->VramSize) {
            continue;
        }

        DevExt->Modes[count].Width      = w;
        DevExt->Modes[count].Height     = h;
        DevExt->Modes[count].Stride     = (ULONG)stride64;
        DevExt->Modes[count].FrameBytes = (ULONG)bytes64;
        count++;
    }

    /* Inspect live boot DISPI geometry so native/2x panel modes across Apple Silicon
     * Macs (e.g. 1280x832, 1512x982, 1440x932, 1728x1117, 2240x1260) work dynamically
     * with one G7VBE.SYS binary without recompiling. */
    {
        ULONG liveW = (ULONG)G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_XRES);
        ULONG liveH = (ULONG)G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_YRES);

        if (liveW >= 640u && liveH >= 480u &&
            liveW <= 4096u && liveH <= 4096u &&
            (liveW & 7u) == 0u) {
            ULONGLONG stride64 = (ULONGLONG)liveW * 4ULL;
            ULONGLONG bytes64  = stride64 * (ULONGLONG)liveH;

            if (stride64 != 0ULL && stride64 <= 0xFFFFFFFFULL &&
                bytes64 != 0ULL && bytes64 <= (ULONGLONG)DevExt->VramSize) {
                BOOLEAN found = FALSE;
                for (i = 0u; i < count; i++) {
                    if (DevExt->Modes[i].Width == liveW &&
                        DevExt->Modes[i].Height == liveH) {
                        found = TRUE;
                        break;
                    }
                }
                if (!found) {
                    ULONG slot = (count < G7VBE_MAX_MODES) ? count : (G7VBE_MAX_MODES - 1u);
                    DevExt->Modes[slot].Width      = liveW;
                    DevExt->Modes[slot].Height     = liveH;
                    DevExt->Modes[slot].Stride     = (ULONG)stride64;
                    DevExt->Modes[slot].FrameBytes = (ULONG)bytes64;
                    if (count < G7VBE_MAX_MODES) {
                        count++;
                    }
                }
            }
        }
    }

    DevExt->ModeCount = count;
}

static VOID
G7VbeFillModeInfo(
    const G7VBE_DEVICE_EXT *DevExt,
    ULONG ModeIndex,
    PVIDEO_MODE_INFORMATION OutInfo
    )
{
    const G7VBE_MODE_ENTRY *m = &DevExt->Modes[ModeIndex];

    G7VbeZeroMem(OutInfo, sizeof(VIDEO_MODE_INFORMATION));

    OutInfo->Length                       = sizeof(VIDEO_MODE_INFORMATION);
    OutInfo->ModeIndex                    = ModeIndex;
    OutInfo->VisScreenWidth               = m->Width;
    OutInfo->VisScreenHeight              = m->Height;
    OutInfo->ScreenStride                 = m->Stride;
    OutInfo->NumberOfPlanes               = 1u;
    OutInfo->BitsPerPlane                 = 32u;
    OutInfo->Frequency                    = G7VBE_DEFAULT_REFRESH_HZ;
    /* Nominal 96 DPI physical dimensions in millimeters: round(px * 25.4 / 96) */
    OutInfo->XMillimeter                  = (m->Width  * 254u + 480u) / 960u;
    OutInfo->YMillimeter                  = (m->Height * 254u + 480u) / 960u;
    OutInfo->NumberRedBits                = 8u;
    OutInfo->NumberGreenBits              = 8u;
    OutInfo->NumberBlueBits               = 8u;
    OutInfo->RedMask                      = 0x00FF0000u;
    OutInfo->GreenMask                    = 0x0000FF00u;
    OutInfo->BlueMask                     = 0x000000FFu;
    OutInfo->AttributeFlags               = VIDEO_MODE_COLOR |
                                            VIDEO_MODE_GRAPHICS |
                                            VIDEO_MODE_LINEAR;
    OutInfo->VideoMemoryBitmapWidth       = m->Width;
    OutInfo->VideoMemoryBitmapHeight      = m->Height;
    OutInfo->DriverSpecificAttributeFlags = 0u;
}

/*
 * Verify live hardware Bochs DISPI registers match the specified table mode.
 * Returns TRUE only when ID, ENABLE+LFB, XRES, YRES, BPP, VIRT_WIDTH,
 * VIRT_HEIGHT (>= Height), X_OFFSET==0, and Y_OFFSET==0 all match cleanly.
 */
static BOOLEAN
G7VbeVerifyHardwareMode(
    const G7VBE_DEVICE_EXT *DevExt,
    ULONG ModeIndex
    )
{
    const G7VBE_MODE_ENTRY *m;
    USHORT rbId;
    USHORT rbEnable;
    USHORT rbXres;
    USHORT rbYres;
    USHORT rbBpp;
    USHORT rbVirtW;
    USHORT rbVirtH;
    USHORT rbXoff;
    USHORT rbYoff;

    if (!DevExt || !DevExt->HwReady || ModeIndex >= DevExt->ModeCount) {
        return FALSE;
    }

    m = &DevExt->Modes[ModeIndex];

    rbId = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_ID);
    if (rbId != DevExt->DispiId) {
        return FALSE;
    }

    rbEnable = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_ENABLE);
    if ((rbEnable & (VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED)) !=
        (VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED)) {
        return FALSE;
    }

    rbXres  = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_XRES);
    rbYres  = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_YRES);
    rbBpp   = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_BPP);
    rbVirtW = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_VIRT_WIDTH);
    rbVirtH = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_VIRT_HEIGHT);
    rbXoff  = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_X_OFFSET);
    rbYoff  = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_Y_OFFSET);

    if ((ULONG)rbXres != m->Width ||
        (ULONG)rbYres != m->Height ||
        rbBpp != VBE_DISPI_BPP_32 ||
        (ULONG)rbVirtW != m->Width ||
        (ULONG)rbVirtH < m->Height ||
        rbXoff != 0u ||
        rbYoff != 0u) {
        return FALSE;
    }

    return TRUE;
}

/* A BIOS reset may revert DISPI to an earlier interface revision. Only
 * restore our negotiated ID on a known device, before a mutating operation.
 * Read-only queries must still report any hardware drift. */
static BOOLEAN
G7VbeEnsureDispiId(PG7VBE_DEVICE_EXT DevExt)
{
    USHORT id = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_ID);
    if (id == DevExt->DispiId) {
        return TRUE;
    }
    if (id < VBE_DISPI_ID0 || id > VBE_DISPI_ID5) {
        return FALSE;
    }
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_ID, DevExt->DispiId);
    return G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_ID) == DevExt->DispiId;
}

/*
 * Guarded hardware disable/reset helper. Non-pageable, zero locks, zero heap.
 * Safe to invoke from both IOCTL_VIDEO_RESET_DEVICE and HwVidResetHw.
 */
static BOOLEAN
G7VbeDisableVbeHardware(
    PG7VBE_DEVICE_EXT DevExt
    )
{
    USHORT rbEnable;

    if (!DevExt || !DevExt->HwReady || !G7VbeHasDispiInterface(DevExt)) {
        return FALSE;
    }

    if (!G7VbeEnsureDispiId(DevExt)) {
        DevExt->ModeSet = FALSE;
        return FALSE;
    }

    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_BANK, 0u);
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_X_OFFSET, 0u);
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_Y_OFFSET, 0u);

    rbEnable = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_ENABLE);
    DevExt->ModeSet          = FALSE;
    DevExt->CurrentModeIndex = 0u;

    return ((rbEnable & VBE_DISPI_ENABLED) == 0u) ? TRUE : FALSE;
}

/*
 * Program Bochs DISPI to a validated table mode and verify full readback.
 * Works identically on both QEMU std VGA and AuroraCsm:
 *   1. Verify DISPI ID and VRAM bounds.
 *   2. Disable VBE first (mandatory on QEMU before XRES/YRES/BPP writes).
 *   3. Write XRES, YRES, BPP, BANK=0, VIRT_WIDTH=W, VIRT_HEIGHT=H, XOFF=0, YOFF=0
 *      (prevents stale downscale VIRT_WIDTH in AuroraCsm CsmVgaSetMode).
 *   4. Enable VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED (| NOCLEARMEM if requested).
 *   5. Re-clamp VIRT_WIDTH=W, XOFF=0, YOFF=0 after enable (QEMU post-enable sync).
 *   6. Unblank VGA Attribute PAS bit if PnP assigned 0x03C0..0x03DF.
 *   7. Read back all geometry & enable registers; on any mismatch, disable VBE
 *      and fail closed.
 */
static VP_STATUS
G7VbeProgramMode(
    PG7VBE_DEVICE_EXT DevExt,
    ULONG ModeIndex,
    BOOLEAN NoZeroMemory
    )
{
    const G7VBE_MODE_ENTRY *m;
    USHORT enableFlags;

    if (!DevExt || !DevExt->HwReady || !G7VbeHasDispiInterface(DevExt)) {
        return ERROR_DEV_NOT_EXIST;
    }

    if (ModeIndex >= DevExt->ModeCount) {
        return ERROR_INVALID_PARAMETER;
    }

    m = &DevExt->Modes[ModeIndex];
    if ((m->Width & 7u) != 0u ||
        m->FrameBytes == 0u ||
        m->FrameBytes > DevExt->VramSize) {
        return ERROR_INVALID_PARAMETER;
    }

    if (!G7VbeEnsureDispiId(DevExt)) {
        DevExt->ModeSet = FALSE;
        return ERROR_DEV_NOT_EXIST;
    }

    /* Step 1: Disable VBE before changing resolution/BPP */
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);

    /* Step 2: Program geometry, format, virtual pitch and origin */
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_XRES, (USHORT)m->Width);
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_YRES, (USHORT)m->Height);
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_BPP, VBE_DISPI_BPP_32);
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_BANK, 0u);
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_VIRT_WIDTH, (USHORT)m->Width);
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_VIRT_HEIGHT, (USHORT)m->Height);
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_X_OFFSET, 0u);
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_Y_OFFSET, 0u);

    /* Step 3: Enable VBE + LFB */
    enableFlags = VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED;
    if (NoZeroMemory) {
        enableFlags |= VBE_DISPI_NOCLEARMEM;
    }
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_ENABLE, enableFlags);

    /* Step 4: Post-enable stride/origin clamp for QEMU + AuroraCsm parity */
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_VIRT_WIDTH, (USHORT)m->Width);
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_X_OFFSET, 0u);
    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_Y_OFFSET, 0u);

    /* Step 5: Ensure VGA display output is not blanked in QEMU */
    G7VbeEnsureVgaUnblanked(DevExt);

    /* Step 6: Strict hardware readback verification */
    if (!G7VbeVerifyHardwareMode(DevExt, ModeIndex)) {
        (VOID)G7VbeDisableVbeHardware(DevExt);
        return ERROR_GEN_FAILURE;
    }

    DevExt->CurrentModeIndex = ModeIndex;
    DevExt->ModeSet          = TRUE;
    DevExt->PowerState       = VideoPowerOn;
    return NO_ERROR;
}

/*
 * Check if live hardware is already configured in one of our validated table
 * modes (e.g., handoff from boot firmware before first SET_CURRENT_MODE).
 */
static BOOLEAN
G7VbeFindLiveHardwareMode(
    const G7VBE_DEVICE_EXT *DevExt,
    PULONG OutModeIndex
    )
{
    USHORT rbId;
    USHORT rbEnable;
    USHORT rbXres;
    USHORT rbYres;
    USHORT rbBpp;
    USHORT rbVirtW;
    USHORT rbVirtH;
    USHORT rbXoff;
    USHORT rbYoff;
    ULONG i;

    if (!DevExt || !DevExt->HwReady || !OutModeIndex) {
        return FALSE;
    }

    rbId = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_ID);
    if (rbId != DevExt->DispiId) {
        return FALSE;
    }

    rbEnable = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_ENABLE);
    if ((rbEnable & (VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED)) !=
        (VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED)) {
        return FALSE;
    }

    rbXres  = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_XRES);
    rbYres  = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_YRES);
    rbBpp   = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_BPP);
    rbVirtW = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_VIRT_WIDTH);
    rbVirtH = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_VIRT_HEIGHT);
    rbXoff  = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_X_OFFSET);
    rbYoff  = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_Y_OFFSET);

    if (rbBpp != VBE_DISPI_BPP_32 || rbXoff != 0u || rbYoff != 0u) {
        return FALSE;
    }

    for (i = 0u; i < DevExt->ModeCount; i++) {
        const G7VBE_MODE_ENTRY *m = &DevExt->Modes[i];
        if ((ULONG)rbXres == m->Width &&
            (ULONG)rbYres == m->Height &&
            (ULONG)rbVirtW == m->Width &&
            (ULONG)rbVirtH >= m->Height) {
            *OutModeIndex = i;
            return TRUE;
        }
    }

    return FALSE;
}

/* ---------------------------------------------------------------------------
 * Cleanup Helper for HwVidFindAdapter Error Paths
 * --------------------------------------------------------------------------- */
static VOID
G7VbeReleaseMappedBases(
    PG7VBE_DEVICE_EXT DevExt
    )
{
    if (!DevExt) {
        return;
    }

    if (DevExt->DispiIoBase != NULL) {
        VideoPortFreeDeviceBase(DevExt, DevExt->DispiIoBase);
        DevExt->DispiIoBase    = NULL;
        DevExt->DispiIndexPort = NULL;
        DevExt->DispiDataPort  = NULL;
    }

    if (DevExt->DispiMmioBase != NULL) {
        VideoPortFreeDeviceBase(DevExt, DevExt->DispiMmioBase);
        DevExt->DispiMmioBase = NULL;
    }

    if (DevExt->VgaIoBase != NULL) {
        VideoPortFreeDeviceBase(DevExt, DevExt->VgaIoBase);
        DevExt->VgaIoBase           = NULL;
        DevExt->VgaAttrPort         = NULL;
        DevExt->VgaInputStatus1Port = NULL;
    }

    DevExt->DispiUseMmio = FALSE;
    DevExt->HwReady      = FALSE;
}

/* ---------------------------------------------------------------------------
 * VideoPort Miniport Callbacks
 * --------------------------------------------------------------------------- */
static VOID
NTAPI
G7VbeGetLegacyResources(
    ULONG VendorId,
    ULONG DeviceId,
    PVIDEO_ACCESS_RANGE *LegacyResourceList,
    PULONG LegacyResourceCount
    )
{
    if (!LegacyResourceList || !LegacyResourceCount) {
        return;
    }

    if (VendorId == G7VBE_PCI_VENDOR_ID && DeviceId == G7VBE_PCI_DEVICE_ID) {
        *LegacyResourceList  = g_G7VbeLegacyResources;
        *LegacyResourceCount = 1u;
    } else {
        *LegacyResourceList  = NULL;
        *LegacyResourceCount = 0u;
    }
}

static VP_STATUS
NTAPI
G7VbeFindAdapter(
    PVOID HwDeviceExtension,
    PVOID HwContext,
    PWSTR ArgumentString,
    PVIDEO_PORT_CONFIG_INFO ConfigInfo,
    PUCHAR Again
    )
{
    PG7VBE_DEVICE_EXT DevExt = (PG7VBE_DEVICE_EXT)HwDeviceExtension;
    G7VBE_PCI_HDR pciHdr;
    VIDEO_ACCESS_RANGE accessRanges[G7VBE_MAX_ACCESS_RANGES];
    VP_STATUS status;
    ULONG busBytes;
    ULONGLONG bar0Base = 0ULL;
    ULONGLONG bar2Base = 0ULL;
    BOOLEAN foundBar0 = FALSE;
    BOOLEAN foundDispiIo = FALSE;
    BOOLEAN foundBar2 = FALSE;
    BOOLEAN foundVgaIo = FALSE;
    PHYSICAL_ADDRESS bar0Start;
    ULONG bar0Len = 0u;
    PHYSICAL_ADDRESS dispiIoStart;
    ULONG dispiIoLen = 0u;
    PHYSICAL_ADDRESS bar2Start;
    PHYSICAL_ADDRESS vgaIoStart;
    ULONG vgaIoLen = 0u;
    ULONG i;
    USHORT initialId;
    USHORT negotiatedId;
    USHORT vram64k;
    ULONGLONG dispiVramBytes;
    ULONGLONG effectiveVram;

    (VOID)HwContext;
    (VOID)ArgumentString;

    if (!DevExt || !ConfigInfo || !Again) {
        return ERROR_INVALID_PARAMETER;
    }

    *Again = 0u;
    G7VbeZeroMem(DevExt, sizeof(G7VBE_DEVICE_EXT));

    if (ConfigInfo->Length < sizeof(VIDEO_PORT_CONFIG_INFO)) {
        return ERROR_INVALID_PARAMETER;
    }

    if (ConfigInfo->AdapterInterfaceType != PCIBus) {
        return ERROR_DEV_NOT_EXIST;
    }

    /* 1. Strict PCI Type 0 configuration header verification */
    G7VbeZeroMem(&pciHdr, sizeof(pciHdr));
    busBytes = VideoPortGetBusData(
        DevExt,
        PCIConfiguration,
        0u,
        &pciHdr,
        0u,
        sizeof(pciHdr)
    );
    if (busBytes != sizeof(pciHdr)) {
        return ERROR_DEV_NOT_EXIST;
    }

    if (pciHdr.VendorID != G7VBE_PCI_VENDOR_ID ||
        pciHdr.DeviceID != G7VBE_PCI_DEVICE_ID) {
        return ERROR_DEV_NOT_EXIST;
    }

    if ((pciHdr.HeaderType & 0x7Fu) != 0u) {
        return ERROR_DEV_NOT_EXIST;
    }

    if (pciHdr.BaseClass != G7VBE_PCI_CLASS_DISPLAY ||
        pciHdr.ProgIf != G7VBE_PCI_PROGIF_STANDARD ||
        (pciHdr.SubClass != G7VBE_PCI_SUBCLASS_VGA &&
         pciHdr.SubClass != G7VBE_PCI_SUBCLASS_OTHER)) {
        return ERROR_DEV_NOT_EXIST;
    }

    /* PCI Memory decode must be enabled for BAR0 LFB access */
    if ((pciHdr.Command & G7VBE_PCI_CMD_MEM_ENABLE) == 0u) {
        return ERROR_DEV_NOT_EXIST;
    }

    /* BAR0 must be a valid 32-bit or 64-bit memory BAR above 1 MiB */
    if ((pciHdr.Bar[0] & 0x01u) != 0u) {
        return ERROR_DEV_NOT_EXIST;
    }
    if ((pciHdr.Bar[0] & 0x06u) == 0x04u) {
        bar0Base = ((ULONGLONG)pciHdr.Bar[1] << 32) | (ULONGLONG)(pciHdr.Bar[0] & ~0x0Fu);
    } else if ((pciHdr.Bar[0] & 0x06u) == 0x00u) {
        bar0Base = (ULONGLONG)(pciHdr.Bar[0] & ~0x0Fu);
    } else {
        return ERROR_DEV_NOT_EXIST;
    }

    if (bar0Base < G7VBE_MIN_LFB_PHYS || (bar0Base & G7VBE_PAGE_MASK) != 0ULL) {
        return ERROR_DEV_NOT_EXIST;
    }

    /* Optional BAR2 on QEMU and Glass7. Older AuroraCsm builds omit it. */
    if ((pciHdr.Bar[2] & 0x01u) == 0u && (pciHdr.Bar[2] & ~0x0Fu) != 0u) {
        if ((pciHdr.Bar[2] & 0x06u) == 0x04u) {
            bar2Base = ((ULONGLONG)pciHdr.Bar[3] << 32) | (ULONGLONG)(pciHdr.Bar[2] & ~0x0Fu);
        } else if ((pciHdr.Bar[2] & 0x06u) == 0x00u) {
            bar2Base = (ULONGLONG)(pciHdr.Bar[2] & ~0x0Fu);
        }
    }

    /* 2. Retrieve PnP-assigned hardware access ranges */
    G7VbeZeroMem(accessRanges, sizeof(accessRanges));
    status = VideoPortGetAccessRanges(
        DevExt,
        0u,
        NULL,
        G7VBE_MAX_ACCESS_RANGES,
        accessRanges,
        NULL,
        NULL,
        NULL
    );
    if (status != NO_ERROR) {
        return status;
    }

    bar0Start.QuadPart    = 0LL;
    dispiIoStart.QuadPart = 0LL;
    bar2Start.QuadPart    = 0LL;
    vgaIoStart.QuadPart   = 0LL;

    for (i = 0u; i < G7VBE_MAX_ACCESS_RANGES; i++) {
        ULONGLONG start;
        ULONG len = accessRanges[i].RangeLength;

        if (len == 0u) {
            continue;
        }

        start = (ULONGLONG)accessRanges[i].RangeStart.QuadPart;

        if ((accessRanges[i].RangeInIoSpace & VIDEO_MEMORY_SPACE_IO) == 0u) {
            /* Match exact PCI BAR0 LFB aperture */
            if (!foundBar0 &&
                start == bar0Base &&
                len >= G7VBE_MIN_VRAM_BYTES &&
                len <= G7VBE_MAX_VRAM_BYTES &&
                (len & G7VBE_PAGE_MASK) == 0u) {
                bar0Start = accessRanges[i].RangeStart;
                bar0Len   = len;
                foundBar0 = TRUE;
            } else if (!foundBar2 &&
                       bar2Base != 0ULL &&
                       start == bar2Base &&
                       len >= G7VBE_MMIO_BAR2_MIN_LEN) {
                bar2Start = accessRanges[i].RangeStart;
                foundBar2 = TRUE;
            }
        } else {
            /* Overflow-safe I/O range bounds check */
            if (start <= 0xFFFFULL && (ULONGLONG)len <= (0x10000ULL - start)) {
                ULONGLONG endExcl = start + (ULONGLONG)len;

                if (!foundDispiIo &&
                    start <= (ULONGLONG)G7VBE_DISPI_IOPORT_INDEX &&
                    endExcl >= ((ULONGLONG)G7VBE_DISPI_IOPORT_INDEX + G7VBE_DISPI_IOPORT_LEN)) {
                    dispiIoStart = accessRanges[i].RangeStart;
                    dispiIoLen   = len;
                    foundDispiIo = TRUE;
                } else if (!foundVgaIo &&
                           start <= (ULONGLONG)G7VBE_VGA_IOPORT_BASE &&
                           endExcl >= ((ULONGLONG)G7VBE_VGA_IOPORT_END + 1ULL)) {
                    vgaIoStart = accessRanges[i].RangeStart;
                    vgaIoLen   = len;
                    foundVgaIo = TRUE;
                }
            }
        }
    }

    if (!foundBar0) {
        return ERROR_DEV_NOT_EXIST;
    }

    /* 3. Map ONLY PnP-assigned Bochs DISPI control registers (no arbitrary I/O) */
    if (foundDispiIo && (pciHdr.Command & G7VBE_PCI_CMD_IO_ENABLE) != 0u) {
        DevExt->DispiIoBase = VideoPortGetDeviceBase(
            DevExt,
            dispiIoStart,
            dispiIoLen,
            VIDEO_MEMORY_SPACE_IO
        );
        if (DevExt->DispiIoBase != NULL) {
            ULONG idxOff = G7VBE_DISPI_IOPORT_INDEX - dispiIoStart.LowPart;
            ULONG datOff = G7VBE_DISPI_IOPORT_DATA  - dispiIoStart.LowPart;
            DevExt->DispiIndexPort = (PUSHORT)((PUCHAR)DevExt->DispiIoBase + idxOff);
            DevExt->DispiDataPort  = (PUSHORT)((PUCHAR)DevExt->DispiIoBase + datOff);
            DevExt->DispiUseMmio   = FALSE;
        }
    }

    /* Fallback to BAR2 MMIO only when PnP did not assign 0x01CE..0x01D0 I/O */
    if (!G7VbeHasDispiInterface(DevExt) && foundBar2) {
        DevExt->DispiMmioBase = (PUCHAR)VideoPortGetDeviceBase(
            DevExt,
            bar2Start,
            G7VBE_MMIO_BAR2_MIN_LEN,
            VIDEO_MEMORY_SPACE_MEMORY
        );
        if (DevExt->DispiMmioBase != NULL) {
            DevExt->DispiUseMmio = TRUE;
        }
    }

    if (!G7VbeHasDispiInterface(DevExt)) {
        G7VbeReleaseMappedBases(DevExt);
        return ERROR_DEV_NOT_EXIST;
    }

    /* Map optional PnP-assigned VGA I/O range solely for QEMU PAS unblank */
    if (foundVgaIo && (pciHdr.Command & G7VBE_PCI_CMD_IO_ENABLE) != 0u) {
        DevExt->VgaIoBase = VideoPortGetDeviceBase(
            DevExt,
            vgaIoStart,
            vgaIoLen,
            VIDEO_MEMORY_SPACE_IO
        );
        if (DevExt->VgaIoBase != NULL) {
            ULONG attrOff = G7VBE_VGA_PORT_ATTR_INDEX    - vgaIoStart.LowPart;
            ULONG is1Off  = G7VBE_VGA_PORT_INPUT_STATUS1 - vgaIoStart.LowPart;
            DevExt->VgaAttrPort         = (PUCHAR)DevExt->VgaIoBase + attrOff;
            DevExt->VgaInputStatus1Port = (PUCHAR)DevExt->VgaIoBase + is1Off;
        }
    }

    /* 4. Probe and negotiate supported Bochs DISPI ID (ID4 0xB0C4 or ID5 0xB0C5) */
    initialId = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_ID);
    if (initialId < VBE_DISPI_ID0 || initialId > VBE_DISPI_ID5) {
        G7VbeReleaseMappedBases(DevExt);
        return ERROR_DEV_NOT_EXIST;
    }

    G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_ID, VBE_DISPI_ID5);
    negotiatedId = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_ID);
    if (negotiatedId != VBE_DISPI_ID5) {
        G7VbeDispiWrite(DevExt, VBE_DISPI_INDEX_ID, VBE_DISPI_ID4);
        negotiatedId = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_ID);
    }

    if (negotiatedId != VBE_DISPI_ID4 && negotiatedId != VBE_DISPI_ID5) {
        G7VbeReleaseMappedBases(DevExt);
        return ERROR_DEV_NOT_EXIST;
    }

    /* 5. Query actual VRAM via DISPI VIDEO_MEMORY_64K and clamp to PCI BAR0 */
    vram64k = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_VIDEO_MEMORY_64K);
    if (vram64k == 0u || vram64k == 0xFFFFu) {
        G7VbeReleaseMappedBases(DevExt);
        return ERROR_DEV_NOT_EXIST;
    }

    dispiVramBytes = (ULONGLONG)vram64k * 65536ULL;
    effectiveVram  = (dispiVramBytes < (ULONGLONG)bar0Len) ? dispiVramBytes : (ULONGLONG)bar0Len;
    if (effectiveVram > (ULONGLONG)G7VBE_MAX_VRAM_BYTES) {
        effectiveVram = (ULONGLONG)G7VBE_MAX_VRAM_BYTES;
    }
    effectiveVram &= ~(ULONGLONG)G7VBE_PAGE_MASK;

    if (effectiveVram < (ULONGLONG)G7VBE_MIN_VRAM_BYTES) {
        G7VbeReleaseMappedBases(DevExt);
        return ERROR_DEV_NOT_EXIST;
    }

    /* 6. Commit verified device state and build checked 32bpp mode table */
    DevExt->VendorId    = pciHdr.VendorID;
    DevExt->DeviceId    = pciHdr.DeviceID;
    DevExt->RevisionId  = pciHdr.RevisionID;
    DevExt->SubClass    = pciHdr.SubClass;
    DevExt->DispiId     = negotiatedId;
    DevExt->LfbPhysBase = bar0Start;
    DevExt->Bar0Length  = bar0Len;
    DevExt->VramSize    = (ULONG)effectiveVram;
    DevExt->PowerState  = VideoPowerOn;
    DevExt->HwReady     = TRUE;

    G7VbeBuildModeTable(DevExt);
    if (DevExt->ModeCount == 0u) {
        G7VbeReleaseMappedBases(DevExt);
        return ERROR_DEV_NOT_EXIST;
    }

    /* 7. Populate VideoPort ConfigInfo (no VDM / legacy hardware state save) */
    ConfigInfo->NumEmulatorAccessEntries               = 0u;
    ConfigInfo->EmulatorAccessEntries                  = NULL;
    ConfigInfo->EmulatorAccessEntriesContext           = 0u;
    ConfigInfo->VdmPhysicalVideoMemoryAddress.QuadPart = 0LL;
    ConfigInfo->VdmPhysicalVideoMemoryLength           = 0u;
    ConfigInfo->HardwareStateSize                      = 0u;

    /* 8. Publish non-fatal adapter metadata for Control Panel / Display Properties */
    for (i = 0u; i < G7VBE_REG_STR_PARAM_COUNT; i++) {
        (VOID)VideoPortSetRegistryParameters(
            DevExt,
            g_G7VbeRegStrParams[i].Name,
            g_G7VbeRegStrParams[i].Value,
            g_G7VbeRegStrParams[i].ValueBytes
        );
    }
    (VOID)VideoPortSetRegistryParameters(
        DevExt,
        g_G7VbeKeyMemorySize,
        &DevExt->VramSize,
        sizeof(DevExt->VramSize)
    );

    return NO_ERROR;
}

static BOOLEAN
NTAPI
G7VbeInitialize(
    PVOID HwDeviceExtension
    )
{
    PG7VBE_DEVICE_EXT DevExt = (PG7VBE_DEVICE_EXT)HwDeviceExtension;
    USHORT rbId;

    if (!DevExt || !DevExt->HwReady || !G7VbeHasDispiInterface(DevExt)) {
        return FALSE;
    }

    rbId = G7VbeDispiRead(DevExt, VBE_DISPI_INDEX_ID);
    if (rbId != DevExt->DispiId) {
        return FALSE;
    }

    DevExt->Initialized = TRUE;
    DevExt->PowerState  = VideoPowerOn;
    return TRUE;
}

/*
 * Non-pageable, lock-free hardware reset for HAL / bugcheck / soft reboot.
 * Disables Bochs VBE DISPI so standard VGA is restored, then returns FALSE
 * so HAL / x86bios / bootvid completes standard VGA mode initialization.
 */
static BOOLEAN
NTAPI
G7VbeResetHw(
    PVOID HwDeviceExtension,
    ULONG Columns,
    ULONG Rows
    )
{
    PG7VBE_DEVICE_EXT DevExt = (PG7VBE_DEVICE_EXT)HwDeviceExtension;

    (VOID)Columns;
    (VOID)Rows;

    (VOID)G7VbeDisableVbeHardware(DevExt);
    return FALSE;
}

static VP_STATUS
NTAPI
G7VbeGetPowerState(
    PVOID HwDeviceExtension,
    ULONG HwId,
    PVIDEO_POWER_MANAGEMENT VideoPowerControl
    )
{
    PG7VBE_DEVICE_EXT DevExt = (PG7VBE_DEVICE_EXT)HwDeviceExtension;

    if (!DevExt || !DevExt->HwReady || !VideoPowerControl) {
        return ERROR_INVALID_PARAMETER;
    }
    if (VideoPowerControl->Length < sizeof(VIDEO_POWER_MANAGEMENT)) {
        return ERROR_INSUFFICIENT_BUFFER;
    }
    if (HwId != DISPLAY_ADAPTER_HW_ID) {
        return ERROR_INVALID_PARAMETER;
    }

    switch (VideoPowerControl->PowerState) {
    case VideoPowerOn:
    case VideoPowerStandBy:
    case VideoPowerSuspend:
    case VideoPowerOff:
    case VideoPowerHibernate:
    case VideoPowerShutdown:
        return NO_ERROR;
    default:
        return ERROR_INVALID_FUNCTION;
    }
}

static VP_STATUS
NTAPI
G7VbeSetPowerState(
    PVOID HwDeviceExtension,
    ULONG HwId,
    PVIDEO_POWER_MANAGEMENT VideoPowerControl
    )
{
    PG7VBE_DEVICE_EXT DevExt = (PG7VBE_DEVICE_EXT)HwDeviceExtension;

    if (!DevExt || !DevExt->HwReady || !VideoPowerControl) {
        return ERROR_INVALID_PARAMETER;
    }
    if (VideoPowerControl->Length < sizeof(VIDEO_POWER_MANAGEMENT)) {
        return ERROR_INSUFFICIENT_BUFFER;
    }
    if (HwId != DISPLAY_ADAPTER_HW_ID) {
        return ERROR_INVALID_PARAMETER;
    }

    switch (VideoPowerControl->PowerState) {
    case VideoPowerOn:
        /* Re-program active mode without clearing VRAM if hardware lost state */
        if (DevExt->ModeSet &&
            !G7VbeVerifyHardwareMode(DevExt, DevExt->CurrentModeIndex)) {
            return G7VbeProgramMode(DevExt, DevExt->CurrentModeIndex, TRUE);
        }
        DevExt->PowerState = VideoPowerOn;
        return NO_ERROR;

    case VideoPowerStandBy:
    case VideoPowerSuspend:
    case VideoPowerOff:
    case VideoPowerHibernate:
        DevExt->PowerState = (VIDEO_POWER_STATE)VideoPowerControl->PowerState;
        return NO_ERROR;

    case VideoPowerShutdown:
        (VOID)G7VbeDisableVbeHardware(DevExt);
        DevExt->PowerState = VideoPowerShutdown;
        return NO_ERROR;

    default:
        return ERROR_INVALID_FUNCTION;
    }
}

static VP_STATUS
NTAPI
G7VbeGetVideoChildDescriptor(
    PVOID HwDeviceExtension,
    PVIDEO_CHILD_ENUM_INFO ChildEnumInfo,
    PVIDEO_CHILD_TYPE VideoChildType,
    PUCHAR pChildDescriptor,
    PULONG UId,
    PULONG pUnused
    )
{
    (VOID)HwDeviceExtension;
    (VOID)ChildEnumInfo;
    (VOID)VideoChildType;
    (VOID)pChildDescriptor;
    (VOID)UId;
    (VOID)pUnused;

    /*
     * Neither AuroraCsm nor baseline QEMU std VGA provides DDC2/I2C EDID.
     * Returning VIDEO_ENUM_NO_MORE_DEVICES lets Windows attach Default_Monitor
     * cleanly with zero EDID mode pruning.
     */
    return VIDEO_ENUM_NO_MORE_DEVICES;
}

/* ---------------------------------------------------------------------------
 * IOCTL_VIDEO_* Handlers (called from G7VbeStartIO)
 * --------------------------------------------------------------------------- */
static VP_STATUS
G7VbeIoctlMapVideoMemory(
    PG7VBE_DEVICE_EXT DevExt,
    PVIDEO_REQUEST_PACKET Vrp
    )
{
    PVIDEO_MEMORY inMem;
    PVIDEO_MEMORY_INFORMATION outInfo;
    ULONG freeSlot = G7VBE_MAX_MAPPINGS;
    ULONG i;
    ULONG inIoSpace;
    ULONG mapLen;
    ULONG fbLen;
    PVOID virtAddr;
    VP_STATUS status;

    if (!Vrp->InputBuffer || Vrp->InputBufferLength < sizeof(VIDEO_MEMORY)) {
        return ERROR_INSUFFICIENT_BUFFER;
    }
    if (!Vrp->OutputBuffer || Vrp->OutputBufferLength < sizeof(VIDEO_MEMORY_INFORMATION)) {
        return ERROR_INSUFFICIENT_BUFFER;
    }
    if (!DevExt->HwReady || DevExt->LfbPhysBase.QuadPart == 0LL || DevExt->VramSize == 0u) {
        return ERROR_DEV_NOT_EXIST;
    }

    for (i = 0u; i < G7VBE_MAX_MAPPINGS; i++) {
        if (!DevExt->Mappings[i].InUse) {
            freeSlot = i;
            break;
        }
    }
    if (freeSlot >= G7VBE_MAX_MAPPINGS) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    if (DevExt->ModeSet && DevExt->CurrentModeIndex < DevExt->ModeCount) {
        ULONG modeBytes = DevExt->Modes[DevExt->CurrentModeIndex].FrameBytes;
        fbLen = G7VbePageAlignUp(modeBytes);
        if (fbLen == 0u || fbLen > DevExt->VramSize) {
            return ERROR_INVALID_PARAMETER;
        }
    } else {
        fbLen = DevExt->VramSize;
    }

    inMem    = (PVIDEO_MEMORY)Vrp->InputBuffer;
    outInfo  = (PVIDEO_MEMORY_INFORMATION)Vrp->OutputBuffer;
    /* G7DISP only needs system-space mappings. A requested address can
     * select a process mapping with a different lifetime and unmap contract. */
    if (inMem->RequestedVirtualAddress != NULL) {
        return ERROR_INVALID_PARAMETER;
    }

    /* Prefer write-combining (P6CACHE) in system space, fall back to uncached memory */
    inIoSpace = VIDEO_MEMORY_SPACE_MEMORY | VIDEO_MEMORY_SPACE_P6CACHE;
    mapLen    = DevExt->VramSize;
    virtAddr  = NULL;

    status = VideoPortMapMemory(
        DevExt,
        DevExt->LfbPhysBase,
        &mapLen,
        &inIoSpace,
        &virtAddr
    );
    if (status != NO_ERROR) {
        inIoSpace = VIDEO_MEMORY_SPACE_MEMORY;
        mapLen    = DevExt->VramSize;
        virtAddr  = NULL;
        status = VideoPortMapMemory(
            DevExt,
            DevExt->LfbPhysBase,
            &mapLen,
            &inIoSpace,
            &virtAddr
        );
    }

    if (status != NO_ERROR) {
        return status;
    }

    if (virtAddr == NULL || mapLen < fbLen || mapLen > DevExt->VramSize) {
        if (virtAddr != NULL) {
            (VOID)VideoPortUnmapMemory(DevExt, virtAddr, NULL);
        }
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    DevExt->Mappings[freeSlot].InUse          = TRUE;
    DevExt->Mappings[freeSlot].VirtualAddress = virtAddr;
    DevExt->Mappings[freeSlot].Length         = mapLen;

    G7VbeZeroMem(outInfo, sizeof(VIDEO_MEMORY_INFORMATION));
    outInfo->VideoRamBase      = virtAddr;
    outInfo->VideoRamLength    = mapLen;
    outInfo->FrameBufferBase   = virtAddr;
    outInfo->FrameBufferLength = fbLen;

    Vrp->StatusBlock->Information = sizeof(VIDEO_MEMORY_INFORMATION);
    return NO_ERROR;
}

static VP_STATUS
G7VbeIoctlUnmapVideoMemory(
    PG7VBE_DEVICE_EXT DevExt,
    PVIDEO_REQUEST_PACKET Vrp
    )
{
    PVIDEO_MEMORY inMem;
    PVOID targetVa;
    ULONG matchSlot = G7VBE_MAX_MAPPINGS;
    ULONG i;
    VP_STATUS status;

    if (!Vrp->InputBuffer || Vrp->InputBufferLength < sizeof(VIDEO_MEMORY)) {
        return ERROR_INSUFFICIENT_BUFFER;
    }

    inMem    = (PVIDEO_MEMORY)Vrp->InputBuffer;
    targetVa = inMem->RequestedVirtualAddress;
    if (targetVa == NULL) {
        return ERROR_INVALID_PARAMETER;
    }

    for (i = 0u; i < G7VBE_MAX_MAPPINGS; i++) {
        if (DevExt->Mappings[i].InUse &&
            DevExt->Mappings[i].VirtualAddress == targetVa) {
            matchSlot = i;
            break;
        }
    }

    /* Fail closed on untracked or already-unmapped addresses */
    if (matchSlot >= G7VBE_MAX_MAPPINGS) {
        return ERROR_INVALID_PARAMETER;
    }

    status = VideoPortUnmapMemory(DevExt, targetVa, NULL);
    if (status == NO_ERROR) {
        DevExt->Mappings[matchSlot].InUse          = FALSE;
        DevExt->Mappings[matchSlot].VirtualAddress = NULL;
        DevExt->Mappings[matchSlot].Length         = 0u;
    }

    return status;
}

static BOOLEAN
NTAPI
G7VbeStartIO(
    PVOID HwDeviceExtension,
    PVIDEO_REQUEST_PACKET RequestPacket
    )
{
    PG7VBE_DEVICE_EXT DevExt = (PG7VBE_DEVICE_EXT)HwDeviceExtension;
    VP_STATUS status = ERROR_INVALID_FUNCTION;

    if (!RequestPacket || !RequestPacket->StatusBlock) {
        return FALSE;
    }

    RequestPacket->StatusBlock->Information = 0u;

    if (!DevExt || !DevExt->HwReady) {
        RequestPacket->StatusBlock->Status = ERROR_DEV_NOT_EXIST;
        return TRUE;
    }

    switch (RequestPacket->IoControlCode) {
    case IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES:
    {
        PVIDEO_NUM_MODES numModes;

        if (!RequestPacket->OutputBuffer ||
            RequestPacket->OutputBufferLength < sizeof(VIDEO_NUM_MODES)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        numModes = (PVIDEO_NUM_MODES)RequestPacket->OutputBuffer;
        numModes->NumModes              = DevExt->ModeCount;
        numModes->ModeInformationLength = sizeof(VIDEO_MODE_INFORMATION);

        RequestPacket->StatusBlock->Information = sizeof(VIDEO_NUM_MODES);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIDEO_QUERY_AVAIL_MODES:
    {
        PVIDEO_MODE_INFORMATION modesOut;
        ULONG totalBytes;
        ULONG i;

        if (DevExt->ModeCount > (0xFFFFFFFFu / (ULONG)sizeof(VIDEO_MODE_INFORMATION))) {
            status = ERROR_GEN_FAILURE;
            break;
        }
        totalBytes = DevExt->ModeCount * (ULONG)sizeof(VIDEO_MODE_INFORMATION);

        if (!RequestPacket->OutputBuffer ||
            RequestPacket->OutputBufferLength < totalBytes) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        modesOut = (PVIDEO_MODE_INFORMATION)RequestPacket->OutputBuffer;
        for (i = 0u; i < DevExt->ModeCount; i++) {
            G7VbeFillModeInfo(DevExt, i, &modesOut[i]);
        }

        RequestPacket->StatusBlock->Information = totalBytes;
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIDEO_QUERY_CURRENT_MODE:
    {
        PVIDEO_MODE_INFORMATION modeOut;
        ULONG liveIdx = 0u;

        if (!RequestPacket->OutputBuffer ||
            RequestPacket->OutputBufferLength < sizeof(VIDEO_MODE_INFORMATION)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        modeOut = (PVIDEO_MODE_INFORMATION)RequestPacket->OutputBuffer;

        if (DevExt->ModeSet) {
            if (!G7VbeVerifyHardwareMode(DevExt, DevExt->CurrentModeIndex)) {
                /* Detect silent hardware drift or external VGA reset */
                DevExt->ModeSet = FALSE;
                status = ERROR_INVALID_FUNCTION;
                break;
            }
            G7VbeFillModeInfo(DevExt, DevExt->CurrentModeIndex, modeOut);
            RequestPacket->StatusBlock->Information = sizeof(VIDEO_MODE_INFORMATION);
            status = NO_ERROR;
            break;
        }

        /* Allow honest readback if boot firmware already left hardware in a valid table mode */
        if (G7VbeFindLiveHardwareMode(DevExt, &liveIdx)) {
            G7VbeFillModeInfo(DevExt, liveIdx, modeOut);
            RequestPacket->StatusBlock->Information = sizeof(VIDEO_MODE_INFORMATION);
            status = NO_ERROR;
            break;
        }

        status = ERROR_INVALID_FUNCTION;
        break;
    }

    case IOCTL_VIDEO_SET_CURRENT_MODE:
    {
        PVIDEO_MODE reqMode;
        ULONG rawMode;
        ULONG modeIdx;
        BOOLEAN noZeroMem;

        if (!RequestPacket->InputBuffer ||
            RequestPacket->InputBufferLength < sizeof(VIDEO_MODE)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        reqMode   = (PVIDEO_MODE)RequestPacket->InputBuffer;
        rawMode   = reqMode->RequestedMode;
        noZeroMem = ((rawMode & VIDEO_MODE_NO_ZERO_MEMORY) != 0u) ? TRUE : FALSE;
        modeIdx   = rawMode & ~G7VBE_SUPPORTED_MODE_FLAGS;

        if (modeIdx >= DevExt->ModeCount) {
            status = ERROR_INVALID_PARAMETER;
            break;
        }

        status = G7VbeProgramMode(DevExt, modeIdx, noZeroMem);
        break;
    }

    case IOCTL_VIDEO_RESET_DEVICE:
    {
        if (G7VbeDisableVbeHardware(DevExt)) {
            status = NO_ERROR;
        } else {
            status = ERROR_GEN_FAILURE;
        }
        break;
    }

    case IOCTL_VIDEO_MAP_VIDEO_MEMORY:
    {
        status = G7VbeIoctlMapVideoMemory(DevExt, RequestPacket);
        break;
    }

    case IOCTL_VIDEO_UNMAP_VIDEO_MEMORY:
    {
        status = G7VbeIoctlUnmapVideoMemory(DevExt, RequestPacket);
        break;
    }

    case IOCTL_VIDEO_QUERY_COLOR_CAPABILITIES:
    {
        PVIDEO_COLOR_CAPABILITIES caps;

        if (!RequestPacket->OutputBuffer ||
            RequestPacket->OutputBufferLength < sizeof(VIDEO_COLOR_CAPABILITIES)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        caps = (PVIDEO_COLOR_CAPABILITIES)RequestPacket->OutputBuffer;
        G7VbeZeroMem(caps, sizeof(VIDEO_COLOR_CAPABILITIES));
        caps->Length            = sizeof(VIDEO_COLOR_CAPABILITIES);
        caps->AttributeFlags    = VIDEO_DEVICE_COLOR;
        caps->RedChromaticity_x   = 6400;
        caps->RedChromaticity_y   = 3300;
        caps->GreenChromaticity_x = 3000;
        caps->GreenChromaticity_y = 6000;
        caps->BlueChromaticity_x  = 1500;
        caps->BlueChromaticity_y  = 600;
        caps->WhiteChromaticity_x = 3127;
        caps->WhiteChromaticity_y = 3290;
        caps->WhiteChromaticity_Y = 10000;
        caps->WhiteGamma          = 22000;
        caps->RedGamma            = 22000;
        caps->GreenGamma          = 22000;
        caps->BlueGamma           = 22000;

        RequestPacket->StatusBlock->Information = sizeof(VIDEO_COLOR_CAPABILITIES);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIDEO_QUERY_POINTER_CAPABILITIES:
    {
        PVIDEO_POINTER_CAPABILITIES ptrCaps;

        if (!RequestPacket->OutputBuffer ||
            RequestPacket->OutputBufferLength < sizeof(VIDEO_POINTER_CAPABILITIES)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        /* Bochs DISPI has no hardware cursor; GDI / framebuf renders software pointer */
        ptrCaps = (PVIDEO_POINTER_CAPABILITIES)RequestPacket->OutputBuffer;
        G7VbeZeroMem(ptrCaps, sizeof(VIDEO_POINTER_CAPABILITIES));

        RequestPacket->StatusBlock->Information = sizeof(VIDEO_POINTER_CAPABILITIES);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIDEO_GET_POWER_MANAGEMENT:
    {
        PVIDEO_POWER_MANAGEMENT pmOut;

        if (!RequestPacket->OutputBuffer ||
            RequestPacket->OutputBufferLength < sizeof(VIDEO_POWER_MANAGEMENT)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        pmOut = (PVIDEO_POWER_MANAGEMENT)RequestPacket->OutputBuffer;
        pmOut->Length      = sizeof(VIDEO_POWER_MANAGEMENT);
        pmOut->DPMSVersion = 0x0100u;
        pmOut->PowerState  = (ULONG)DevExt->PowerState;

        RequestPacket->StatusBlock->Information = sizeof(VIDEO_POWER_MANAGEMENT);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIDEO_SET_POWER_MANAGEMENT:
    {
        if (!RequestPacket->InputBuffer ||
            RequestPacket->InputBufferLength < sizeof(VIDEO_POWER_MANAGEMENT)) {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        status = G7VbeSetPowerState(
            DevExt,
            DISPLAY_ADAPTER_HW_ID,
            (PVIDEO_POWER_MANAGEMENT)RequestPacket->InputBuffer
        );
        break;
    }

    case IOCTL_VIDEO_SET_COLOR_REGISTERS:
    case IOCTL_VIDEO_QUERY_PUBLIC_ACCESS_RANGES:
    case IOCTL_VIDEO_FREE_PUBLIC_ACCESS_RANGES:
    case IOCTL_VIDEO_SHARE_VIDEO_MEMORY:
    case IOCTL_VIDEO_UNSHARE_VIDEO_MEMORY:
    default:
        status = ERROR_INVALID_FUNCTION;
        break;
    }

    RequestPacket->StatusBlock->Status = status;
    return TRUE;
}

/* ---------------------------------------------------------------------------
 * Driver Entry Point
 * --------------------------------------------------------------------------- */
ULONG
NTAPI
DriverEntry(
    PVOID Context1,
    PVOID Context2
    )
{
    VIDEO_HW_INITIALIZATION_DATA hwInitData;

    G7VbeZeroMem(&hwInitData, sizeof(hwInitData));

    hwInitData.HwInitDataSize            = sizeof(VIDEO_HW_INITIALIZATION_DATA);
    hwInitData.AdapterInterfaceType      = PCIBus;
    hwInitData.HwFindAdapter             = G7VbeFindAdapter;
    hwInitData.HwInitialize              = G7VbeInitialize;
    hwInitData.HwInterrupt               = NULL;
    hwInitData.HwStartIO                 = G7VbeStartIO;
    hwInitData.HwDeviceExtensionSize     = sizeof(G7VBE_DEVICE_EXT);
    hwInitData.StartingDeviceNumber      = 0u;
    hwInitData.HwResetHw                 = G7VbeResetHw;
    hwInitData.HwTimer                   = NULL;
    hwInitData.HwStartDma                = NULL;
    hwInitData.HwSetPowerState           = G7VbeSetPowerState;
    hwInitData.HwGetPowerState           = G7VbeGetPowerState;
    hwInitData.HwGetVideoChildDescriptor = G7VbeGetVideoChildDescriptor;
    hwInitData.HwQueryInterface          = NULL;
    hwInitData.HwChildDeviceExtensionSize = 0u;
    hwInitData.HwLegacyResourceList      = NULL;
    hwInitData.HwLegacyResourceCount     = 0u;
    hwInitData.HwGetLegacyResources      = G7VbeGetLegacyResources;
    hwInitData.AllowEarlyEnumeration     = FALSE;
    hwInitData.Reserved                  = 0u;

    return VideoPortInitialize(Context1, Context2, &hwInitData, NULL);
}
