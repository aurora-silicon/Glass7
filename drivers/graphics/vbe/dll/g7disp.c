/*
 * Glass7 AMD64 XDDM GDI Display Driver (G7DISP.DLL)
 *
 * Targets NT 6.0 (Windows Vista SP2) and NT 6.1 (Windows 7 SP1) x64 on top of
 * the VideoPort miniport G7VBE.SYS via standard IOCTL_VIDEO_* requests for
 * 32-bpp linear XRGB8888 framebuffers.
 *
 * Design principles:
 * - Freestanding Ring-0 session DLL importing solely from WIN32K.SYS.
 * - GDI-managed top-down 32-bpp standard bitmap surface via EngCreateBitmap
 *   and EngAssociateSurface so all GDI primitives work reliably via engine.
 * - Software cursor support via explicit SPS_DECLINE delegation to win32k's
 *   sprite manager (full mono, color, and alpha cursor support + exclusion).
 * - Safe accelerated fast paths for common 32-bpp solid fills (PATCOPY,
 *   BLACKNESS, WHITENESS, NOOP) and 32-bpp trivial-xlate copies/scrolls
 *   (DrvCopyBits / DrvBitBlt SRCCOPY) with full clipping, 4-quadrant overlap
 *   handling, NO_64_BIT_ACCESS compliance, and immediate engine fallback.
 * - Zero fake AGX, DirectDraw, OpenGL ICD, or WDDM capabilities.
 */

#include "xddm_abi.h"

#define G7DISP_POOL_TAG          0x44374756u /* 'VG7D' */
#define G7DISP_MAX_MODES         512u
#define G7DISP_MAX_MODE_INFO_LEN 4096u
#define G7DISP_MIN_WIDTH         320u
#define G7DISP_MIN_HEIGHT        200u
#define G7DISP_MAX_WIDTH         8192u
#define G7DISP_MAX_HEIGHT        8192u
#define G7DISP_MAX_STRIDE        65536u
#define G7DISP_MAX_FB_BYTES      0x10000000ULL /* 256 MiB sanity cap */
#define G7DISP_CLIP_BATCH        32u

#define G7DISP_XRGB8888_RMASK    0x00FF0000u
#define G7DISP_XRGB8888_GMASK    0x0000FF00u
#define G7DISP_XRGB8888_BMASK    0x000000FFu

typedef struct _G7DISP_PDEV {
    G7_HANDLE hDriver;
    G7_HDEV   hdev;
    G7_HSURF  hsurfScreen;
    G7_HPALETTE hpalDefault;
    G7_PVOID  pjVideoRamBase;
    G7_PVOID  pjScreen;
    G7_ULONG  ulVideoRamLength;
    G7_ULONG  ulFrameBufferLength;
    G7_ULONG  ulModeIndex;
    G7_ULONG  cxScreen;
    G7_ULONG  cyScreen;
    G7_LONG   lDeltaScreen;
    G7_ULONG  ulFrequency;
    G7_ULONG  ulXMillimeter;
    G7_ULONG  ulYMillimeter;
    G7_ULONG  ulRedBits;
    G7_ULONG  ulGreenBits;
    G7_ULONG  ulBlueBits;
    G7_FLONG  flRed;
    G7_FLONG  flGreen;
    G7_FLONG  flBlue;
    G7_ULONG  ulAttributeFlags;
    G7_BOOL   bNo64BitAccess;
    G7_BOOL   bEnabled;
} G7DISP_PDEV;

typedef struct _G7DISP_CLIP_ENUM {
    G7_ULONG c;
    G7_RECTL arcl[G7DISP_CLIP_BATCH];
} G7DISP_CLIP_ENUM;

/*
 * Global atomic reference count of active PDEVs reporting
 * VIDEO_MODE_NO_64_BIT_ACCESS. Avoids dereferencing pso->dhpdev inside
 * DrvBitBlt/DrvCopyBits where a surface may belong to another device.
 */
static volatile G7_LONG g_no64Count = 0;

static G7_BOOL
g7disp_no64_active(void)
{
    return __atomic_load_n(&g_no64Count, __ATOMIC_ACQUIRE) > 0 ? G7_TRUE : G7_FALSE;
}

/* Freestanding memory helpers (no CRT, zero SIMD/FPU) */
static void
g7_memzero(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    size_t i;
    for (i = 0; i < n; ++i) {
        p[i] = 0;
    }
}

static void
g7_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t i;
    for (i = 0; i < n; ++i) {
        d[i] = s[i];
    }
}

static void
g7_copy_ascii_utf16(G7_WCHAR *dst, size_t dstChars, const char *src)
{
    size_t i = 0;
    if (dstChars == 0) {
        return;
    }
    while (i + 1 < dstChars && src[i] != '\0') {
        dst[i] = (G7_WCHAR)(uint8_t)src[i];
        ++i;
    }
    while (i < dstChars) {
        dst[i] = 0;
        ++i;
    }
}

/* Validate a miniport VIDEO_MODE_INFORMATION entry for 32-bpp linear XRGB8888 */
static G7_BOOL
g7disp_mode_is_valid(const G7_VIDEO_MODE_INFORMATION *m)
{
    uint64_t rowBytes;
    uint64_t totalBytes;

    if (m == NULL) {
        return G7_FALSE;
    }
    if (m->Length < (G7_ULONG)offsetof(G7_VIDEO_MODE_INFORMATION, DriverSpecificAttributeFlags)) {
        return G7_FALSE;
    }
    if ((m->AttributeFlags & (G7_VIDEO_MODE_COLOR | G7_VIDEO_MODE_GRAPHICS)) !=
        (G7_VIDEO_MODE_COLOR | G7_VIDEO_MODE_GRAPHICS)) {
        return G7_FALSE;
    }
    if ((m->AttributeFlags & G7_VIDEO_MODE_PALETTE_DRIVEN) != 0) {
        return G7_FALSE;
    }
    if ((m->AttributeFlags & G7_VIDEO_MODE_BANKED) != 0 &&
        (m->AttributeFlags & G7_VIDEO_MODE_LINEAR) == 0) {
        return G7_FALSE;
    }
    if (m->NumberOfPlanes != 1u || m->BitsPerPlane != 32u) {
        return G7_FALSE;
    }
    if (m->RedMask != G7DISP_XRGB8888_RMASK ||
        m->GreenMask != G7DISP_XRGB8888_GMASK ||
        m->BlueMask != G7DISP_XRGB8888_BMASK) {
        return G7_FALSE;
    }
    if (m->VisScreenWidth < G7DISP_MIN_WIDTH || m->VisScreenWidth > G7DISP_MAX_WIDTH ||
        m->VisScreenHeight < G7DISP_MIN_HEIGHT || m->VisScreenHeight > G7DISP_MAX_HEIGHT) {
        return G7_FALSE;
    }
    rowBytes = (uint64_t)m->VisScreenWidth * 4ULL;
    if (m->ScreenStride < rowBytes || m->ScreenStride > G7DISP_MAX_STRIDE ||
        (m->ScreenStride & 3u) != 0) {
        return G7_FALSE;
    }
    totalBytes = (uint64_t)m->ScreenStride * (uint64_t)m->VisScreenHeight;
    if (totalBytes == 0 || totalBytes > G7DISP_MAX_FB_BYTES || totalBytes > 0x7FFFFFFFULL) {
        return G7_FALSE;
    }
    return G7_TRUE;
}

/* Query full mode table from miniport via standard IOCTL_VIDEO_QUERY_* */
static G7_BOOL
g7disp_query_modes(
    G7_HANDLE  hDriver,
    uint8_t  **ppBuf,
    G7_ULONG  *pCount,
    G7_ULONG  *pStride)
{
    G7_VIDEO_NUM_MODES numModes;
    G7_DWORD cbRet = 0;
    G7_DWORD err;
    uint64_t allocBytes;
    uint8_t *buf;
    G7_ULONG availCount;

    *ppBuf = NULL;
    *pCount = 0;
    *pStride = 0;

    if (hDriver == NULL) {
        return G7_FALSE;
    }

    g7_memzero(&numModes, sizeof(numModes));
    err = EngDeviceIoControl(
        hDriver,
        G7_IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES,
        NULL,
        0,
        &numModes,
        (G7_DWORD)sizeof(numModes),
        &cbRet);
    if (err != G7_NO_ERROR || cbRet < (G7_DWORD)sizeof(numModes)) {
        return G7_FALSE;
    }
    if (numModes.NumModes == 0 || numModes.NumModes > G7DISP_MAX_MODES) {
        return G7_FALSE;
    }
    if (numModes.ModeInformationLength < (G7_ULONG)sizeof(G7_VIDEO_MODE_INFORMATION) ||
        numModes.ModeInformationLength > G7DISP_MAX_MODE_INFO_LEN) {
        return G7_FALSE;
    }

    allocBytes = (uint64_t)numModes.NumModes * (uint64_t)numModes.ModeInformationLength;
    if (allocBytes == 0 || allocBytes > (uint64_t)G7DISP_MAX_MODES * G7DISP_MAX_MODE_INFO_LEN) {
        return G7_FALSE;
    }

    buf = (uint8_t *)EngAllocMem(G7_FL_ZERO_MEMORY, (G7_ULONG)allocBytes, G7DISP_POOL_TAG);
    if (buf == NULL) {
        return G7_FALSE;
    }

    cbRet = 0;
    err = EngDeviceIoControl(
        hDriver,
        G7_IOCTL_VIDEO_QUERY_AVAIL_MODES,
        NULL,
        0,
        buf,
        (G7_DWORD)allocBytes,
        &cbRet);
    if (err != G7_NO_ERROR || cbRet < numModes.ModeInformationLength) {
        EngFreeMem(buf);
        return G7_FALSE;
    }

    availCount = cbRet / numModes.ModeInformationLength;
    if (availCount > numModes.NumModes) {
        availCount = numModes.NumModes;
    }
    if (availCount == 0) {
        EngFreeMem(buf);
        return G7_FALSE;
    }

    *ppBuf = buf;
    *pCount = availCount;
    *pStride = numModes.ModeInformationLength;
    return G7_TRUE;
}

static const G7_VIDEO_MODE_INFORMATION *
g7disp_mode_at(const uint8_t *buf, G7_ULONG idx, G7_ULONG stride)
{
    return (const G7_VIDEO_MODE_INFORMATION *)(const void *)(buf + (size_t)idx * (size_t)stride);
}

static void
g7disp_fill_devmode(G7_DEVMODEW *dm, const G7_VIDEO_MODE_INFORMATION *m)
{
    g7_memzero(dm, sizeof(*dm));
    g7_copy_ascii_utf16(dm->dmDeviceName, G7_CCHDEVICENAME, "G7DISP");
    dm->dmSpecVersion = G7_DM_SPECVERSION;
    dm->dmDriverVersion = G7_DM_SPECVERSION;
    dm->dmSize = (G7_WORD)sizeof(G7_DEVMODEW);
    dm->dmDriverExtra = 0;
    dm->dmFields = G7_DM_BITSPERPEL | G7_DM_PELSWIDTH | G7_DM_PELSHEIGHT |
                   G7_DM_DISPLAYFREQUENCY | G7_DM_DISPLAYFLAGS;
    dm->dmBitsPerPel = m->BitsPerPlane * m->NumberOfPlanes;
    dm->dmPelsWidth = m->VisScreenWidth;
    dm->dmPelsHeight = m->VisScreenHeight;
    dm->dmDisplayFlags = (m->AttributeFlags & G7_VIDEO_MODE_INTERLACED) ? G7_DM_INTERLACED : 0u;
    dm->dmDisplayFrequency = m->Frequency;
}

static G7_BOOL
g7disp_select_mode(
    G7_HANDLE                  hDriver,
    const G7_DEVMODEW         *pdm,
    G7_VIDEO_MODE_INFORMATION *outMode)
{
    uint8_t *buf = NULL;
    G7_ULONG count = 0;
    G7_ULONG stride = 0;
    G7_ULONG i;
    G7_BOOL wantDefault;
    G7_BOOL found = G7_FALSE;
    G7_VIDEO_MODE_INFORMATION curMode;
    G7_DWORD cbRet = 0;
    G7_BOOL hasCurMode = G7_FALSE;

    if (!g7disp_query_modes(hDriver, &buf, &count, &stride)) {
        return G7_FALSE;
    }

    wantDefault = (pdm == NULL) ||
                  (pdm->dmPelsWidth == 0 && pdm->dmPelsHeight == 0 && pdm->dmBitsPerPel == 0);

    if (wantDefault) {
        /* Prefer current active valid 32bpp mode if miniport reports one */
        g7_memzero(&curMode, sizeof(curMode));
        if (EngDeviceIoControl(
                hDriver,
                G7_IOCTL_VIDEO_QUERY_CURRENT_MODE,
                NULL,
                0,
                &curMode,
                (G7_DWORD)sizeof(curMode),
                &cbRet) == G7_NO_ERROR &&
            cbRet >= (G7_DWORD)sizeof(curMode) &&
            g7disp_mode_is_valid(&curMode)) {
            hasCurMode = G7_TRUE;
        }

        if (hasCurMode) {
            for (i = 0; i < count; ++i) {
                const G7_VIDEO_MODE_INFORMATION *m = g7disp_mode_at(buf, i, stride);
                if (g7disp_mode_is_valid(m) &&
                    m->VisScreenWidth == curMode.VisScreenWidth &&
                    m->VisScreenHeight == curMode.VisScreenHeight) {
                    *outMode = *m;
                    found = G7_TRUE;
                    break;
                }
            }
        }

        /* Otherwise prefer standard desktop fallback sizes, else first valid 32bpp mode */
        if (!found) {
            static const G7_ULONG prefW[3] = { 1024u, 800u, 1280u };
            static const G7_ULONG prefH[3] = { 768u, 600u, 800u };
            size_t p;
            for (p = 0; p < 3 && !found; ++p) {
                for (i = 0; i < count; ++i) {
                    const G7_VIDEO_MODE_INFORMATION *m = g7disp_mode_at(buf, i, stride);
                    if (g7disp_mode_is_valid(m) &&
                        m->VisScreenWidth == prefW[p] &&
                        m->VisScreenHeight == prefH[p]) {
                        *outMode = *m;
                        found = G7_TRUE;
                        break;
                    }
                }
            }
        }
        if (!found) {
            for (i = 0; i < count; ++i) {
                const G7_VIDEO_MODE_INFORMATION *m = g7disp_mode_at(buf, i, stride);
                if (g7disp_mode_is_valid(m)) {
                    *outMode = *m;
                    found = G7_TRUE;
                    break;
                }
            }
        }
    } else {
        /* Reject explicit non-32bpp request honestly */
        if (pdm->dmBitsPerPel != 0 && pdm->dmBitsPerPel != 32u) {
            EngFreeMem(buf);
            return G7_FALSE;
        }
        /* Pass 1: exact width, height, 32bpp, and matching or wildcard frequency */
        for (i = 0; i < count; ++i) {
            const G7_VIDEO_MODE_INFORMATION *m = g7disp_mode_at(buf, i, stride);
            if (!g7disp_mode_is_valid(m)) {
                continue;
            }
            if (pdm->dmPelsWidth != 0 && m->VisScreenWidth != pdm->dmPelsWidth) {
                continue;
            }
            if (pdm->dmPelsHeight != 0 && m->VisScreenHeight != pdm->dmPelsHeight) {
                continue;
            }
            if (pdm->dmDisplayFrequency == 0 || pdm->dmDisplayFrequency == 1u ||
                m->Frequency == 0 || m->Frequency == 1u ||
                m->Frequency == pdm->dmDisplayFrequency) {
                *outMode = *m;
                found = G7_TRUE;
                break;
            }
        }
        /* Pass 2: relaxed frequency fallback if exact dimensions matched */
        if (!found) {
            for (i = 0; i < count; ++i) {
                const G7_VIDEO_MODE_INFORMATION *m = g7disp_mode_at(buf, i, stride);
                if (!g7disp_mode_is_valid(m)) {
                    continue;
                }
                if (pdm->dmPelsWidth != 0 && m->VisScreenWidth != pdm->dmPelsWidth) {
                    continue;
                }
                if (pdm->dmPelsHeight != 0 && m->VisScreenHeight != pdm->dmPelsHeight) {
                    continue;
                }
                *outMode = *m;
                found = G7_TRUE;
                break;
            }
        }
    }

    EngFreeMem(buf);
    return found;
}

static void
g7disp_init_gdiinfo(G7_GDIINFO *gdi, const G7DISP_PDEV *pdev, const G7_DEVMODEW *pdm)
{
    G7_ULONG dpi;

    g7_memzero(gdi, sizeof(*gdi));
    dpi = (pdm != NULL && pdm->dmLogPixels >= 48u && pdm->dmLogPixels <= 480u)
              ? (G7_ULONG)pdm->dmLogPixels
              : 96u;

    gdi->ulVersion = G7_GDI_DRIVER_VERSION;
    gdi->ulTechnology = G7_DT_RASDISPLAY;
    gdi->ulHorzSize = (pdev->ulXMillimeter != 0)
                          ? pdev->ulXMillimeter
                          : (G7_ULONG)(((uint64_t)pdev->cxScreen * 254ULL + (uint64_t)dpi * 5ULL) /
                                       ((uint64_t)dpi * 10ULL));
    gdi->ulVertSize = (pdev->ulYMillimeter != 0)
                          ? pdev->ulYMillimeter
                          : (G7_ULONG)(((uint64_t)pdev->cyScreen * 254ULL + (uint64_t)dpi * 5ULL) /
                                       ((uint64_t)dpi * 10ULL));
    if (gdi->ulHorzSize == 0) {
        gdi->ulHorzSize = 320u;
    }
    if (gdi->ulVertSize == 0) {
        gdi->ulVertSize = 240u;
    }
    gdi->ulHorzRes = pdev->cxScreen;
    gdi->ulVertRes = pdev->cyScreen;
    gdi->cBitsPixel = 32u;
    gdi->cPlanes = 1u;
    gdi->ulNumColors = 0xFFFFFFFFu;
    gdi->flRaster = 0u;
    gdi->ulLogPixelsX = dpi;
    gdi->ulLogPixelsY = dpi;
    gdi->flTextCaps = G7_TC_RA_ABLE;
    gdi->ulDACRed = pdev->ulRedBits;
    gdi->ulDACGreen = pdev->ulGreenBits;
    gdi->ulDACBlue = pdev->ulBlueBits;
    gdi->ulAspectX = 0x24u;
    gdi->ulAspectY = 0x24u;
    gdi->ulAspectXY = 0x33u;
    gdi->xStyleStep = 1;
    gdi->yStyleStep = 1;
    gdi->denStyleStep = 3;
    gdi->ptlPhysOffset.x = 0;
    gdi->ptlPhysOffset.y = 0;
    gdi->szlPhysSize.cx = 0;
    gdi->szlPhysSize.cy = 0;
    gdi->ulNumPalReg = 0u;

    /* Standard CRT/LCD sRGB-class display chromaticity */
    gdi->ciDevice.Red.x = 6700;
    gdi->ciDevice.Red.y = 3300;
    gdi->ciDevice.Red.Y = 0;
    gdi->ciDevice.Green.x = 2100;
    gdi->ciDevice.Green.y = 7100;
    gdi->ciDevice.Green.Y = 0;
    gdi->ciDevice.Blue.x = 1400;
    gdi->ciDevice.Blue.y = 800;
    gdi->ciDevice.Blue.Y = 0;
    gdi->ciDevice.Cyan.x = 1750;
    gdi->ciDevice.Cyan.y = 3950;
    gdi->ciDevice.Cyan.Y = 0;
    gdi->ciDevice.Magenta.x = 4050;
    gdi->ciDevice.Magenta.y = 2050;
    gdi->ciDevice.Magenta.Y = 0;
    gdi->ciDevice.Yellow.x = 4400;
    gdi->ciDevice.Yellow.y = 5200;
    gdi->ciDevice.Yellow.Y = 0;
    gdi->ciDevice.AlignmentWhite.x = 3127;
    gdi->ciDevice.AlignmentWhite.y = 3290;
    gdi->ciDevice.AlignmentWhite.Y = 0;
    gdi->ciDevice.RedGamma = 20000;
    gdi->ciDevice.GreenGamma = 20000;
    gdi->ciDevice.BlueGamma = 20000;

    gdi->ulDevicePelsDPI = 0u;
    gdi->ulPrimaryOrder = G7_PRIMARY_ORDER_CBA;
    gdi->ulHTPatternSize = G7_HT_PATSIZE_4x4_M;
    gdi->ulHTOutputFormat = G7_HT_FORMAT_32BPP;
    gdi->flHTFlags = G7_HT_FLAG_ADDITIVE_PRIMS;
    gdi->ulVRefresh = pdev->ulFrequency;
    gdi->ulBltAlignment = 0u;
    gdi->flShadeBlend = 0u;
    gdi->ulPhysicalPixelCharacteristics = G7_PPC_DEFAULT;
    gdi->ulPhysicalPixelGamma = G7_PPG_DEFAULT;
}

static void
g7disp_init_devinfo(G7_DEVINFO *di, const G7DISP_PDEV *pdev)
{
    g7_memzero(di, sizeof(*di));

    /* Strictly honest capabilities: no DirectDraw, no OpenGL ICD, no HW cursor */
    di->flGraphicsCaps = pdev->bNo64BitAccess ? G7_GCAPS_NO64BITMEMACCESS : 0u;
    di->flGraphicsCaps2 = 0u;

    /* Default System font */
    di->lfDefaultFont.lfHeight = 16;
    di->lfDefaultFont.lfWidth = 7;
    di->lfDefaultFont.lfWeight = G7_FW_BOLD;
    di->lfDefaultFont.lfCharSet = G7_ANSI_CHARSET;
    di->lfDefaultFont.lfOutPrecision = G7_OUT_DEFAULT_PRECIS;
    di->lfDefaultFont.lfClipPrecision = G7_CLIP_DEFAULT_PRECIS;
    di->lfDefaultFont.lfQuality = G7_DEFAULT_QUALITY;
    di->lfDefaultFont.lfPitchAndFamily = G7_VARIABLE_PITCH | G7_FF_SWISS;
    g7_copy_ascii_utf16(di->lfDefaultFont.lfFaceName, 32u, "System");

    /* ANSI Variable font */
    di->lfAnsiVarFont.lfHeight = 12;
    di->lfAnsiVarFont.lfWidth = 9;
    di->lfAnsiVarFont.lfWeight = G7_FW_NORMAL;
    di->lfAnsiVarFont.lfCharSet = G7_ANSI_CHARSET;
    di->lfAnsiVarFont.lfOutPrecision = G7_OUT_DEFAULT_PRECIS;
    di->lfAnsiVarFont.lfClipPrecision = G7_CLIP_STROKE_PRECIS;
    di->lfAnsiVarFont.lfQuality = G7_PROOF_QUALITY;
    di->lfAnsiVarFont.lfPitchAndFamily = G7_VARIABLE_PITCH | G7_FF_SWISS;
    g7_copy_ascii_utf16(di->lfAnsiVarFont.lfFaceName, 32u, "MS Sans Serif");

    /* ANSI Fixed font */
    di->lfAnsiFixFont.lfHeight = 12;
    di->lfAnsiFixFont.lfWidth = 9;
    di->lfAnsiFixFont.lfWeight = G7_FW_NORMAL;
    di->lfAnsiFixFont.lfCharSet = G7_ANSI_CHARSET;
    di->lfAnsiFixFont.lfOutPrecision = G7_OUT_DEFAULT_PRECIS;
    di->lfAnsiFixFont.lfClipPrecision = G7_CLIP_STROKE_PRECIS;
    di->lfAnsiFixFont.lfQuality = G7_PROOF_QUALITY;
    di->lfAnsiFixFont.lfPitchAndFamily = G7_FIXED_PITCH | G7_FF_MODERN;
    g7_copy_ascii_utf16(di->lfAnsiFixFont.lfFaceName, 32u, "Courier");

    di->cFonts = 0u;
    di->iDitherFormat = G7_BMF_32BPP;
    di->cxDither = 0u;
    di->cyDither = 0u;
    di->hpalDefault = pdev->hpalDefault;
}

/* =========================================================================
 * Fast 32-bpp Integer Fill & Copy Primitives (Zero SIMD/FPU, GPR-only)
 * ========================================================================= */

static void
g7disp_fill_span32(uint32_t *dst, uint32_t count, uint32_t color, G7_BOOL no64)
{
    uint32_t i = 0;

    if (!no64 && count >= 4u) {
        uint64_t c64 = ((uint64_t)color << 32) | (uint64_t)color;
        if (((uintptr_t)dst & 7u) != 0) {
            dst[0] = color;
            ++dst;
            --count;
        }
        uint64_t *dst64 = (uint64_t *)(void *)dst;
        uint32_t pairs = count >> 1;
        while (pairs >= 4u) {
            dst64[0] = c64;
            dst64[1] = c64;
            dst64[2] = c64;
            dst64[3] = c64;
            dst64 += 4;
            pairs -= 4u;
        }
        while (pairs > 0u) {
            *dst64++ = c64;
            --pairs;
        }
        if ((count & 1u) != 0) {
            ((uint32_t *)(void *)dst64)[0] = color;
        }
        return;
    }

    while (i + 4u <= count) {
        dst[i] = color;
        dst[i + 1u] = color;
        dst[i + 2u] = color;
        dst[i + 3u] = color;
        i += 4u;
    }
    while (i < count) {
        dst[i] = color;
        ++i;
    }
}

static void
g7disp_copy_span32_fwd(uint32_t *dst, const uint32_t *src, uint32_t count, G7_BOOL no64)
{
    uint32_t i = 0;

    if (!no64 && count >= 4u && (((uintptr_t)dst & 7u) == ((uintptr_t)src & 7u))) {
        if (((uintptr_t)dst & 7u) != 0) {
            *dst++ = *src++;
            --count;
        }
        uint64_t *d64 = (uint64_t *)(void *)dst;
        const uint64_t *s64 = (const uint64_t *)(const void *)src;
        uint32_t pairs = count >> 1;
        while (pairs >= 4u) {
            d64[0] = s64[0];
            d64[1] = s64[1];
            d64[2] = s64[2];
            d64[3] = s64[3];
            d64 += 4;
            s64 += 4;
            pairs -= 4u;
        }
        while (pairs > 0u) {
            *d64++ = *s64++;
            --pairs;
        }
        if ((count & 1u) != 0) {
            ((uint32_t *)(void *)d64)[0] = ((const uint32_t *)(const void *)s64)[0];
        }
        return;
    }

    while (i + 4u <= count) {
        dst[i] = src[i];
        dst[i + 1u] = src[i + 1u];
        dst[i + 2u] = src[i + 2u];
        dst[i + 3u] = src[i + 3u];
        i += 4u;
    }
    while (i < count) {
        dst[i] = src[i];
        ++i;
    }
}

static void
g7disp_copy_span32_bwd(uint32_t *dst, const uint32_t *src, uint32_t count)
{
    while (count > 0u) {
        --count;
        dst[count] = src[count];
    }
}

static G7_BOOL
g7disp_intersect_rect(const G7_RECTL *a, const G7_RECTL *b, G7_RECTL *out)
{
    G7_LONG l = (a->left > b->left) ? a->left : b->left;
    G7_LONG t = (a->top > b->top) ? a->top : b->top;
    G7_LONG r = (a->right < b->right) ? a->right : b->right;
    G7_LONG bt = (a->bottom < b->bottom) ? a->bottom : b->bottom;
    if (l >= r || t >= bt) {
        return G7_FALSE;
    }
    out->left = l;
    out->top = t;
    out->right = r;
    out->bottom = bt;
    return G7_TRUE;
}

static G7_BOOL
g7disp_surf_is_fast32(const G7_SURFOBJ *pso)
{
    if (pso == NULL) {
        return G7_FALSE;
    }
    if (pso->iType != G7_STYPE_BITMAP || pso->iBitmapFormat != G7_BMF_32BPP) {
        return G7_FALSE;
    }
    if (pso->pvScan0 == NULL || pso->sizlBitmap.cx <= 0 || pso->sizlBitmap.cy <= 0) {
        return G7_FALSE;
    }
    /* GDI can hand us a user DIB on either side of a screen copy.
     * Only the engine may access potentially faulting user pages. */
    if (pso->fjBitmap & (G7_BMF_USERMEM | G7_BMF_UMPDMEM)) {
        return G7_FALSE;
    }
    if (((uintptr_t)pso->pvScan0 & 3u) != 0 || (pso->lDelta & 3) != 0) {
        return G7_FALSE;
    }
    {
        int64_t absDelta = (pso->lDelta < 0) ? -(int64_t)pso->lDelta : (int64_t)pso->lDelta;
        uintptr_t scan = (uintptr_t)pso->pvScan0;
        uintptr_t rows = (uintptr_t)absDelta * (uintptr_t)(pso->sizlBitmap.cy - 1);
        uintptr_t width = (uintptr_t)pso->sizlBitmap.cx * 4u;
        uintptr_t start = pso->lDelta < 0 ? scan - rows : scan;
        if ((uintptr_t)absDelta < width || start > scan ||
            start > UINTPTR_MAX - rows - width) {
            return G7_FALSE;
        }
#ifndef G7DISP_HOST_TEST
        /* The entire bitmap must be in the x64 kernel half, including a
         * bottom-up bitmap whose first logical row is its highest address. */
        if (start < UINT64_C(0xffff800000000000)) {
            return G7_FALSE;
        }
#endif
        if (pso->cjBits && (pso->pvBits == NULL || rows + width > pso->cjBits ||
            start - (uintptr_t)pso->pvBits > pso->cjBits - (rows + width))) {
            return G7_FALSE;
        }
    }
    return G7_TRUE;
}

static void
g7disp_fill_rect32_raw(
    uint8_t       *pvScan0,
    intptr_t       lDelta,
    const G7_RECTL *rcl,
    uint32_t       color,
    G7_BOOL        no64)
{
    uint32_t width = (uint32_t)(rcl->right - rcl->left);
    G7_LONG y;
    uint8_t *row = pvScan0 + (intptr_t)rcl->top * lDelta + (intptr_t)rcl->left * 4;

    for (y = rcl->top; y < rcl->bottom; ++y) {
        g7disp_fill_span32((uint32_t *)(void *)row, width, color, no64);
        row += lDelta;
    }
}

static void
g7disp_surf_byte_range(const G7_SURFOBJ *pso, uintptr_t *loOut, uintptr_t *hiOut)
{
    uintptr_t scan0 = (uintptr_t)pso->pvScan0;
    int64_t delta = (int64_t)pso->lDelta;
    int64_t absDelta = (delta < 0) ? -delta : delta;
    uintptr_t rows = (uintptr_t)absDelta * (uintptr_t)(pso->sizlBitmap.cy - 1);
    *loOut = delta < 0 ? scan0 - rows : scan0;
    *hiOut = *loOut + rows + (uintptr_t)pso->sizlBitmap.cx * 4u;
}

static G7_BOOL
g7disp_surfaces_overlap(const G7_SURFOBJ *dst, const G7_SURFOBJ *src)
{
    uintptr_t dLo, dHi, sLo, sHi;

    if (dst == src || dst->pvScan0 == src->pvScan0) {
        return G7_TRUE;
    }
    if (dst->pvBits != NULL && src->pvBits != NULL && dst->pvBits == src->pvBits) {
        return G7_TRUE;
    }
    g7disp_surf_byte_range(dst, &dLo, &dHi);
    g7disp_surf_byte_range(src, &sLo, &sHi);
    if (dLo < sHi && sLo < dHi) {
        return G7_TRUE;
    }
    return G7_FALSE;
}

static void
g7disp_copy_rect32_raw(
    const G7_SURFOBJ *psoDest,
    const G7_SURFOBJ *psoSrc,
    const G7_RECTL   *rclClipDest,
    int64_t           dx,
    int64_t           dy,
    G7_BOOL           bottomUp,
    G7_BOOL           rightToLeft,
    G7_BOOL           no64)
{
    uint32_t width = (uint32_t)(rclClipDest->right - rclClipDest->left);
    intptr_t dDelta = (intptr_t)psoDest->lDelta;
    intptr_t sDelta = (intptr_t)psoSrc->lDelta;
    int64_t srcLeft = (int64_t)rclClipDest->left - dx;
    G7_LONG y;

    if (bottomUp) {
        for (y = rclClipDest->bottom - 1; y >= rclClipDest->top; --y) {
            int64_t sy = (int64_t)y - dy;
            uint32_t *dRow = (uint32_t *)(void *)((uint8_t *)psoDest->pvScan0 +
                                                  (intptr_t)y * dDelta +
                                                  (intptr_t)rclClipDest->left * 4);
            const uint32_t *sRow = (const uint32_t *)(const void *)((const uint8_t *)psoSrc->pvScan0 +
                                                                    (intptr_t)sy * sDelta +
                                                                    (intptr_t)srcLeft * 4);
            if (rightToLeft) {
                g7disp_copy_span32_bwd(dRow, sRow, width);
            } else {
                g7disp_copy_span32_fwd(dRow, sRow, width, no64);
            }
        }
    } else {
        for (y = rclClipDest->top; y < rclClipDest->bottom; ++y) {
            int64_t sy = (int64_t)y - dy;
            uint32_t *dRow = (uint32_t *)(void *)((uint8_t *)psoDest->pvScan0 +
                                                  (intptr_t)y * dDelta +
                                                  (intptr_t)rclClipDest->left * 4);
            const uint32_t *sRow = (const uint32_t *)(const void *)((const uint8_t *)psoSrc->pvScan0 +
                                                                    (intptr_t)sy * sDelta +
                                                                    (intptr_t)srcLeft * 4);
            if (rightToLeft) {
                g7disp_copy_span32_bwd(dRow, sRow, width);
            } else {
                g7disp_copy_span32_fwd(dRow, sRow, width, no64);
            }
        }
    }
}

/* Attempt fast 32-bpp solid fill; returns TRUE if handled, FALSE to fall back */
static G7_BOOL
g7disp_try_solid_fill32(
    G7_SURFOBJ     *psoTrg,
    G7_CLIPOBJ     *pco,
    const G7_RECTL *prclTrg,
    uint32_t        color)
{
    G7_RECTL surfRect;
    G7_RECTL dstRect;
    G7_BOOL no64;

    if (!g7disp_surf_is_fast32(psoTrg) || prclTrg == NULL) {
        return G7_FALSE;
    }
    if (prclTrg->left > prclTrg->right || prclTrg->top > prclTrg->bottom) {
        return G7_FALSE;
    }

    surfRect.left = 0;
    surfRect.top = 0;
    surfRect.right = psoTrg->sizlBitmap.cx;
    surfRect.bottom = psoTrg->sizlBitmap.cy;

    if (!g7disp_intersect_rect(prclTrg, &surfRect, &dstRect)) {
        return G7_TRUE; /* Empty or fully outside destination surface */
    }

    no64 = g7disp_no64_active();

    if (pco == NULL || pco->iDComplexity == G7_DC_TRIVIAL) {
        g7disp_fill_rect32_raw((uint8_t *)psoTrg->pvScan0, (intptr_t)psoTrg->lDelta,
                               &dstRect, color, no64);
        return G7_TRUE;
    }
    if (pco->iDComplexity == G7_DC_RECT) {
        G7_RECTL clipped;
        if (g7disp_intersect_rect(&dstRect, &pco->rclBounds, &clipped)) {
            g7disp_fill_rect32_raw((uint8_t *)psoTrg->pvScan0, (intptr_t)psoTrg->lDelta,
                                   &clipped, color, no64);
        }
        return G7_TRUE;
    }
    if (pco->iDComplexity == G7_DC_COMPLEX) {
        G7DISP_CLIP_ENUM clipEnum;
        G7_BOOL bMore;

        (void)CLIPOBJ_cEnumStart(pco, G7_FALSE, G7_CT_RECTANGLES, G7_CD_ANY, 0u);
        do {
            G7_ULONG i;
            G7_ULONG count;
            clipEnum.c = 0u;
            bMore = CLIPOBJ_bEnum(pco, (G7_ULONG)sizeof(clipEnum), &clipEnum.c);
            count = (clipEnum.c <= G7DISP_CLIP_BATCH) ? clipEnum.c : G7DISP_CLIP_BATCH;
            for (i = 0; i < count; ++i) {
                G7_RECTL clipped;
                if (g7disp_intersect_rect(&dstRect, &clipEnum.arcl[i], &clipped)) {
                    g7disp_fill_rect32_raw((uint8_t *)psoTrg->pvScan0, (intptr_t)psoTrg->lDelta,
                                           &clipped, color, no64);
                }
            }
        } while (bMore);
        return G7_TRUE;
    }

    return G7_FALSE;
}

/* Attempt fast 32-bpp SRCCOPY / CopyBits; returns TRUE if handled, FALSE to fall back */
static G7_BOOL
g7disp_try_copy32(
    G7_SURFOBJ      *psoDest,
    G7_SURFOBJ      *psoSrc,
    G7_CLIPOBJ      *pco,
    G7_XLATEOBJ     *pxlo,
    const G7_RECTL  *prclDest,
    const G7_POINTL *pptlSrc)
{
    G7_RECTL surfRect;
    G7_RECTL dstRect;
    G7_RECTL boundRect;
    int64_t dx;
    int64_t dy;
    int64_t srcL, srcT, srcR, srcB;
    G7_BOOL overlap;
    G7_BOOL bottomUp = G7_FALSE;
    G7_BOOL rightToLeft = G7_FALSE;
    G7_BOOL no64;

    if (!g7disp_surf_is_fast32(psoDest) || !g7disp_surf_is_fast32(psoSrc)) {
        return G7_FALSE;
    }
    if (prclDest == NULL || pptlSrc == NULL) {
        return G7_FALSE;
    }
    if (pxlo != NULL && (pxlo->flXlate & G7_XO_TRIVIAL) == 0) {
        return G7_FALSE;
    }
    if (prclDest->left > prclDest->right || prclDest->top > prclDest->bottom) {
        return G7_FALSE;
    }

    surfRect.left = 0;
    surfRect.top = 0;
    surfRect.right = psoDest->sizlBitmap.cx;
    surfRect.bottom = psoDest->sizlBitmap.cy;

    if (!g7disp_intersect_rect(prclDest, &surfRect, &dstRect)) {
        return G7_TRUE;
    }

    boundRect = dstRect;
    if (pco != NULL && (pco->iDComplexity == G7_DC_RECT || pco->iDComplexity == G7_DC_COMPLEX)) {
        if (!g7disp_intersect_rect(&dstRect, &pco->rclBounds, &boundRect)) {
            return G7_TRUE;
        }
    } else if (pco != NULL && pco->iDComplexity != G7_DC_TRIVIAL) {
        return G7_FALSE;
    }

    /* Pre-validate entire mapped source bounding rectangle before any writes */
    dx = (int64_t)prclDest->left - (int64_t)pptlSrc->x;
    dy = (int64_t)prclDest->top - (int64_t)pptlSrc->y;
    srcL = (int64_t)boundRect.left - dx;
    srcT = (int64_t)boundRect.top - dy;
    srcR = (int64_t)boundRect.right - dx;
    srcB = (int64_t)boundRect.bottom - dy;
    if (srcL < 0 || srcT < 0 ||
        srcR > (int64_t)psoSrc->sizlBitmap.cx ||
        srcB > (int64_t)psoSrc->sizlBitmap.cy) {
        return G7_FALSE;
    }

    overlap = g7disp_surfaces_overlap(psoDest, psoSrc);
    if (overlap) {
        /* Exotic distinct-stride aliasing falls back cleanly to engine */
        if (psoDest->pvScan0 != psoSrc->pvScan0 || psoDest->lDelta != psoSrc->lDelta) {
            return G7_FALSE;
        }
        if (dx == 0 && dy == 0) {
            return G7_TRUE;
        }
        if (dy > 0) {
            bottomUp = G7_TRUE;
        } else if (dy == 0 && dx > 0) {
            rightToLeft = G7_TRUE;
        }
    }

    no64 = g7disp_no64_active();

    if (pco == NULL || pco->iDComplexity == G7_DC_TRIVIAL || pco->iDComplexity == G7_DC_RECT) {
        g7disp_copy_rect32_raw(psoDest, psoSrc, &boundRect, dx, dy, bottomUp, rightToLeft, no64);
        return G7_TRUE;
    }

    /* DC_COMPLEX: match clip enumeration order to scroll direction on self-blit */
    {
        G7_ULONG enumDir = G7_CD_ANY;
        G7DISP_CLIP_ENUM clipEnum;
        G7_BOOL bMore;

        if (overlap) {
            if (dy > 0) {
                enumDir = (dx > 0) ? G7_CD_LEFTUP : G7_CD_RIGHTUP;
            } else {
                enumDir = (dx > 0) ? G7_CD_LEFTDOWN : G7_CD_RIGHTDOWN;
            }
        }

        (void)CLIPOBJ_cEnumStart(pco, G7_FALSE, G7_CT_RECTANGLES, enumDir, 0u);
        do {
            G7_ULONG i;
            G7_ULONG count;
            clipEnum.c = 0u;
            bMore = CLIPOBJ_bEnum(pco, (G7_ULONG)sizeof(clipEnum), &clipEnum.c);
            count = (clipEnum.c <= G7DISP_CLIP_BATCH) ? clipEnum.c : G7DISP_CLIP_BATCH;
            for (i = 0; i < count; ++i) {
                G7_RECTL clipped;
                if (g7disp_intersect_rect(&boundRect, &clipEnum.arcl[i], &clipped)) {
                    g7disp_copy_rect32_raw(psoDest, psoSrc, &clipped, dx, dy,
                                           bottomUp, rightToLeft, no64);
                }
            }
        } while (bMore);
        return G7_TRUE;
    }
}

/* =========================================================================
 * XDDM GDI Display Driver Entry Points
 * ========================================================================= */

static void G7_API
DrvDisableDriver(void)
{
    /* No global heap allocations to release. */
}

static G7_ULONG G7_API
DrvGetModes(
    G7_HANDLE    hDriver,
    G7_ULONG     cjSize,
    G7_DEVMODEW *pdm)
{
    uint8_t *buf = NULL;
    G7_ULONG count = 0;
    G7_ULONG stride = 0;
    G7_ULONG validCount = 0;
    G7_ULONG written = 0;
    G7_ULONG maxOut = 0;
    G7_ULONG i;

    if (!g7disp_query_modes(hDriver, &buf, &count, &stride)) {
        return 0u;
    }

    if (pdm != NULL) {
        maxOut = cjSize / (G7_ULONG)sizeof(G7_DEVMODEW);
    }

    for (i = 0; i < count; ++i) {
        const G7_VIDEO_MODE_INFORMATION *m = g7disp_mode_at(buf, i, stride);
        if (!g7disp_mode_is_valid(m)) {
            continue;
        }
        ++validCount;
        if (pdm != NULL && written < maxOut) {
            g7disp_fill_devmode(&pdm[written], m);
            ++written;
        }
    }

    EngFreeMem(buf);
    if (pdm == NULL) {
        return validCount * (G7_ULONG)sizeof(G7_DEVMODEW);
    }
    return written * (G7_ULONG)sizeof(G7_DEVMODEW);
}

static G7_DHPDEV G7_API
DrvEnablePDEV(
    G7_DEVMODEW *pdm,
    G7_WCHAR    *pwszLogAddress,
    G7_ULONG     cPat,
    G7_HSURF    *phsurfPatterns,
    G7_ULONG     cjCaps,
    G7_ULONG    *pdevcaps,
    G7_ULONG     cjDevInfo,
    G7_DEVINFO  *pdi,
    G7_HDEV      hdev,
    G7_WCHAR    *pwszDeviceName,
    G7_HANDLE    hDriver)
{
    G7_VIDEO_MODE_INFORMATION mode;
    G7DISP_PDEV *pdev;
    G7_GDIINFO gdi;
    G7_DEVINFO di;

    (void)pwszLogAddress;
    (void)pwszDeviceName;

    if (hDriver == NULL) {
        return NULL;
    }

    if (phsurfPatterns != NULL && cPat > 0u) {
        g7_memzero(phsurfPatterns, (size_t)cPat * sizeof(G7_HSURF));
    }

    g7_memzero(&mode, sizeof(mode));
    if (!g7disp_select_mode(hDriver, pdm, &mode)) {
        return NULL;
    }

    pdev = (G7DISP_PDEV *)EngAllocMem(G7_FL_ZERO_MEMORY, (G7_ULONG)sizeof(G7DISP_PDEV), G7DISP_POOL_TAG);
    if (pdev == NULL) {
        return NULL;
    }

    pdev->hDriver = hDriver;
    pdev->hdev = hdev;
    pdev->ulModeIndex = mode.ModeIndex;
    pdev->cxScreen = mode.VisScreenWidth;
    pdev->cyScreen = mode.VisScreenHeight;
    pdev->lDeltaScreen = (G7_LONG)mode.ScreenStride;
    pdev->ulFrequency = mode.Frequency;
    pdev->ulXMillimeter = mode.XMillimeter;
    pdev->ulYMillimeter = mode.YMillimeter;
    pdev->ulRedBits = (mode.NumberRedBits != 0u) ? mode.NumberRedBits : 8u;
    pdev->ulGreenBits = (mode.NumberGreenBits != 0u) ? mode.NumberGreenBits : 8u;
    pdev->ulBlueBits = (mode.NumberBlueBits != 0u) ? mode.NumberBlueBits : 8u;
    pdev->flRed = mode.RedMask;
    pdev->flGreen = mode.GreenMask;
    pdev->flBlue = mode.BlueMask;
    pdev->ulAttributeFlags = mode.AttributeFlags;
    pdev->bNo64BitAccess = ((mode.AttributeFlags & G7_VIDEO_MODE_NO_64_BIT_ACCESS) != 0u)
                               ? G7_TRUE
                               : G7_FALSE;

    pdev->hpalDefault = EngCreatePalette(
        G7_PAL_BITFIELDS,
        0u,
        NULL,
        pdev->flRed,
        pdev->flGreen,
        pdev->flBlue);
    if (pdev->hpalDefault == NULL) {
        EngFreeMem(pdev);
        return NULL;
    }

    if (pdev->bNo64BitAccess) {
        (void)__atomic_fetch_add(&g_no64Count, 1, __ATOMIC_ACQ_REL);
    }

    g7disp_init_gdiinfo(&gdi, pdev, pdm);
    if (pdevcaps != NULL && cjCaps > 0u) {
        size_t copyLen = (cjCaps < (G7_ULONG)sizeof(gdi)) ? (size_t)cjCaps : sizeof(gdi);
        g7_memzero(pdevcaps, (size_t)cjCaps);
        g7_memcpy(pdevcaps, &gdi, copyLen);
    }

    g7disp_init_devinfo(&di, pdev);
    if (pdi != NULL && cjDevInfo > 0u) {
        size_t copyLen = (cjDevInfo < (G7_ULONG)sizeof(di)) ? (size_t)cjDevInfo : sizeof(di);
        g7_memzero(pdi, (size_t)cjDevInfo);
        g7_memcpy(pdi, &di, copyLen);
    }

    return (G7_DHPDEV)pdev;
}

static void G7_API
DrvCompletePDEV(
    G7_DHPDEV dhpdev,
    G7_HDEV   hdev)
{
    G7DISP_PDEV *pdev = (G7DISP_PDEV *)dhpdev;
    if (pdev != NULL) {
        pdev->hdev = hdev;
    }
}

static void G7_API
DrvDisableSurface(G7_DHPDEV dhpdev)
{
    G7DISP_PDEV *pdev = (G7DISP_PDEV *)dhpdev;
    G7_VIDEO_MEMORY vmem;
    G7_DWORD cbRet = 0;

    if (pdev == NULL) {
        return;
    }

    if (pdev->hsurfScreen != NULL) {
        (void)EngDeleteSurface(pdev->hsurfScreen);
        pdev->hsurfScreen = NULL;
    }

    if (pdev->pjVideoRamBase != NULL) {
        vmem.RequestedVirtualAddress = pdev->pjVideoRamBase;
        (void)EngDeviceIoControl(
            pdev->hDriver,
            G7_IOCTL_VIDEO_UNMAP_VIDEO_MEMORY,
            &vmem,
            (G7_DWORD)sizeof(vmem),
            NULL,
            0u,
            &cbRet);
        pdev->pjVideoRamBase = NULL;
    }

    pdev->pjScreen = NULL;
    pdev->ulVideoRamLength = 0u;
    pdev->ulFrameBufferLength = 0u;
    pdev->bEnabled = G7_FALSE;
}

static void G7_API
DrvDisablePDEV(G7_DHPDEV dhpdev)
{
    G7DISP_PDEV *pdev = (G7DISP_PDEV *)dhpdev;
    if (pdev == NULL) {
        return;
    }

    /* Defensive cleanup if surface was not torn down first */
    if (pdev->hsurfScreen != NULL || pdev->pjVideoRamBase != NULL) {
        DrvDisableSurface(dhpdev);
    }
    if (pdev->hpalDefault != NULL) {
        (void)EngDeletePalette(pdev->hpalDefault);
        pdev->hpalDefault = NULL;
    }
    if (pdev->bNo64BitAccess) {
        (void)__atomic_fetch_sub(&g_no64Count, 1, __ATOMIC_ACQ_REL);
        pdev->bNo64BitAccess = G7_FALSE;
    }

    EngFreeMem(pdev);
}

static G7_HSURF G7_API
DrvEnableSurface(G7_DHPDEV dhpdev)
{
    G7DISP_PDEV *pdev = (G7DISP_PDEV *)dhpdev;
    G7_VIDEO_MODE vm;
    G7_VIDEO_MODE_INFORMATION curMode;
    G7_VIDEO_MEMORY vmem;
    G7_VIDEO_MEMORY_INFORMATION vmi;
    G7_DWORD cbRet = 0;
    G7_DWORD err;
    uint64_t requiredBytes;
    G7_SIZEL sizl;
    G7_HBITMAP hbm;
    G7_RECTL clearRect;

    if (pdev == NULL || pdev->hDriver == NULL || pdev->hdev == NULL) {
        return NULL;
    }

    if (pdev->hsurfScreen != NULL || pdev->pjVideoRamBase != NULL) {
        DrvDisableSurface(dhpdev);
    }

    vm.RequestedMode = pdev->ulModeIndex;
    err = EngDeviceIoControl(
        pdev->hDriver,
        G7_IOCTL_VIDEO_SET_CURRENT_MODE,
        &vm,
        (G7_DWORD)sizeof(vm),
        NULL,
        0u,
        &cbRet);
    if (err != G7_NO_ERROR) {
        return NULL;
    }

    /* Do not touch the aperture if the miniport lost the mode or the
     * stride no longer belongs to the requested screen. */
    g7_memzero(&curMode, sizeof(curMode));
    cbRet = 0;
    if (EngDeviceIoControl(
            pdev->hDriver,
            G7_IOCTL_VIDEO_QUERY_CURRENT_MODE,
            NULL,
            0u,
            &curMode,
            (G7_DWORD)sizeof(curMode),
            &cbRet) != G7_NO_ERROR ||
        cbRet != (G7_DWORD)sizeof(curMode) ||
        !g7disp_mode_is_valid(&curMode) ||
        curMode.ModeIndex != pdev->ulModeIndex ||
        curMode.VisScreenWidth != pdev->cxScreen ||
        curMode.VisScreenHeight != pdev->cyScreen) {
        return NULL;
    }
    pdev->lDeltaScreen = (G7_LONG)curMode.ScreenStride;

    vmem.RequestedVirtualAddress = NULL;
    g7_memzero(&vmi, sizeof(vmi));
    cbRet = 0;
    err = EngDeviceIoControl(
        pdev->hDriver,
        G7_IOCTL_VIDEO_MAP_VIDEO_MEMORY,
        &vmem,
        (G7_DWORD)sizeof(vmem),
        &vmi,
        (G7_DWORD)sizeof(vmi),
        &cbRet);
    if (err != G7_NO_ERROR) {
        return NULL;
    }

    pdev->pjVideoRamBase = vmi.VideoRamBase;
    pdev->pjScreen = vmi.FrameBufferBase;
    pdev->ulVideoRamLength = vmi.VideoRamLength;
    pdev->ulFrameBufferLength = vmi.FrameBufferLength;

    requiredBytes = (uint64_t)(uint32_t)pdev->lDeltaScreen * (uint64_t)pdev->cyScreen;
    if (cbRet != (G7_DWORD)sizeof(vmi) ||
        pdev->pjVideoRamBase == NULL || pdev->pjScreen == NULL ||
        ((uintptr_t)pdev->pjScreen & 3u) != 0 ||
        (uintptr_t)pdev->pjVideoRamBase > UINTPTR_MAX - pdev->ulVideoRamLength ||
        pdev->ulFrameBufferLength > pdev->ulVideoRamLength ||
        (uintptr_t)pdev->pjScreen - (uintptr_t)pdev->pjVideoRamBase >
            pdev->ulVideoRamLength - pdev->ulFrameBufferLength ||
        (uint64_t)pdev->ulFrameBufferLength < requiredBytes) {
        DrvDisableSurface(dhpdev);
        return NULL;
    }

    /* Clear visible framebuffer cleanly to black before presenting surface to GDI */
    clearRect.left = 0;
    clearRect.top = 0;
    clearRect.right = (G7_LONG)pdev->cxScreen;
    clearRect.bottom = (G7_LONG)pdev->cyScreen;
    g7disp_fill_rect32_raw(
        (uint8_t *)pdev->pjScreen,
        (intptr_t)pdev->lDeltaScreen,
        &clearRect,
        0x00000000u,
        pdev->bNo64BitAccess);

    sizl.cx = (G7_LONG)pdev->cxScreen;
    sizl.cy = (G7_LONG)pdev->cyScreen;
    hbm = EngCreateBitmap(
        sizl,
        pdev->lDeltaScreen,
        G7_BMF_32BPP,
        G7_BMF_TOPDOWN | G7_BMF_NOZEROINIT,
        pdev->pjScreen);
    if (hbm == NULL) {
        DrvDisableSurface(dhpdev);
        return NULL;
    }

    if (!EngAssociateSurface((G7_HSURF)hbm, pdev->hdev, G7_HOOK_BITBLT | G7_HOOK_COPYBITS)) {
        (void)EngDeleteSurface((G7_HSURF)hbm);
        DrvDisableSurface(dhpdev);
        return NULL;
    }

    pdev->hsurfScreen = (G7_HSURF)hbm;
    pdev->bEnabled = G7_TRUE;
    return pdev->hsurfScreen;
}

static G7_BOOL G7_API
DrvAssertMode(
    G7_DHPDEV dhpdev,
    G7_BOOL   bEnable)
{
    G7DISP_PDEV *pdev = (G7DISP_PDEV *)dhpdev;
    G7_DWORD cbRet = 0;
    G7_DWORD err;

    if (pdev == NULL || pdev->hDriver == NULL) {
        return G7_FALSE;
    }

    if (bEnable) {
        G7_VIDEO_MODE vm;
        vm.RequestedMode = pdev->ulModeIndex;
        err = EngDeviceIoControl(
            pdev->hDriver,
            G7_IOCTL_VIDEO_SET_CURRENT_MODE,
            &vm,
            (G7_DWORD)sizeof(vm),
            NULL,
            0u,
            &cbRet);
        if (err != G7_NO_ERROR) {
            return G7_FALSE;
        }
        pdev->bEnabled = G7_TRUE;
        return G7_TRUE;
    }

    err = EngDeviceIoControl(
        pdev->hDriver,
        G7_IOCTL_VIDEO_RESET_DEVICE,
        NULL,
        0u,
        NULL,
        0u,
        &cbRet);
    pdev->bEnabled = G7_FALSE;
    if (err == G7_NO_ERROR ||
        err == G7_ERROR_INVALID_FUNCTION ||
        err == G7_ERROR_NOT_SUPPORTED) {
        return G7_TRUE;
    }
    return G7_FALSE;
}

static G7_BOOL G7_API
DrvResetPDEV(
    G7_DHPDEV dhpdevOld,
    G7_DHPDEV dhpdevNew)
{
    if (dhpdevOld == NULL || dhpdevNew == NULL) {
        return G7_FALSE;
    }
    return G7_TRUE;
}

/* Software cursor delegation: win32k sprite manager renders mono/color/alpha cursors */
static G7_ULONG G7_API
DrvSetPointerShape(
    G7_SURFOBJ  *pso,
    G7_SURFOBJ  *psoMask,
    G7_SURFOBJ  *psoColor,
    G7_XLATEOBJ *pxlo,
    G7_LONG      xHot,
    G7_LONG      yHot,
    G7_LONG      x,
    G7_LONG      y,
    G7_RECTL    *prcl,
    G7_FLONG     fl)
{
    (void)pso;
    (void)psoMask;
    (void)psoColor;
    (void)pxlo;
    (void)xHot;
    (void)yHot;
    (void)x;
    (void)y;
    (void)prcl;
    (void)fl;
    return G7_SPS_DECLINE;
}

static void G7_API
DrvMovePointer(
    G7_SURFOBJ *pso,
    G7_LONG     x,
    G7_LONG     y,
    G7_RECTL   *prcl)
{
    (void)pso;
    (void)x;
    (void)y;
    (void)prcl;
}

static G7_BOOL G7_API
DrvBitBlt(
    G7_SURFOBJ  *psoTrg,
    G7_SURFOBJ  *psoSrc,
    G7_SURFOBJ  *psoMask,
    G7_CLIPOBJ  *pco,
    G7_XLATEOBJ *pxlo,
    G7_RECTL    *prclTrg,
    G7_POINTL   *pptlSrc,
    G7_POINTL   *pptlMask,
    G7_BRUSHOBJ *pbo,
    G7_POINTL   *pptlBrush,
    G7_ROP4      rop4)
{
    if (psoMask == NULL) {
        if (rop4 == G7_ROP4_NOOP) {
            return G7_TRUE;
        }
        if (rop4 == G7_ROP4_BLACKNESS) {
            if (g7disp_try_solid_fill32(psoTrg, pco, prclTrg, 0x00000000u)) {
                return G7_TRUE;
            }
        } else if (rop4 == G7_ROP4_WHITENESS) {
            if (g7disp_try_solid_fill32(psoTrg, pco, prclTrg, 0xFFFFFFFFu)) {
                return G7_TRUE;
            }
        } else if (rop4 == G7_ROP4_PATCOPY && pbo != NULL && pbo->iSolidColor != 0xFFFFFFFFu) {
            if (g7disp_try_solid_fill32(psoTrg, pco, prclTrg, pbo->iSolidColor)) {
                return G7_TRUE;
            }
        } else if (rop4 == G7_ROP4_SRCCOPY) {
            if (g7disp_try_copy32(psoTrg, psoSrc, pco, pxlo, prclTrg, pptlSrc)) {
                return G7_TRUE;
            }
        }
    }

    return EngBitBlt(
        psoTrg,
        psoSrc,
        psoMask,
        pco,
        pxlo,
        prclTrg,
        pptlSrc,
        pptlMask,
        pbo,
        pptlBrush,
        rop4);
}

static G7_BOOL G7_API
DrvCopyBits(
    G7_SURFOBJ  *psoDest,
    G7_SURFOBJ  *psoSrc,
    G7_CLIPOBJ  *pco,
    G7_XLATEOBJ *pxlo,
    G7_RECTL    *prclDest,
    G7_POINTL   *pptlSrc)
{
    if (g7disp_try_copy32(psoDest, psoSrc, pco, pxlo, prclDest, pptlSrc)) {
        return G7_TRUE;
    }

    return EngCopyBits(psoDest, psoSrc, pco, pxlo, prclDest, pptlSrc);
}

#define G7_MK_PFN(fn) ((G7_PFN)(G7_ULONG_PTR)(fn))

static G7_DRVFN g_drvfn[] = {
    { G7_INDEX_DrvDisableDriver,   G7_MK_PFN(DrvDisableDriver) },
    { G7_INDEX_DrvEnablePDEV,      G7_MK_PFN(DrvEnablePDEV) },
    { G7_INDEX_DrvCompletePDEV,    G7_MK_PFN(DrvCompletePDEV) },
    { G7_INDEX_DrvDisablePDEV,     G7_MK_PFN(DrvDisablePDEV) },
    { G7_INDEX_DrvEnableSurface,   G7_MK_PFN(DrvEnableSurface) },
    { G7_INDEX_DrvDisableSurface,  G7_MK_PFN(DrvDisableSurface) },
    { G7_INDEX_DrvAssertMode,      G7_MK_PFN(DrvAssertMode) },
    { G7_INDEX_DrvResetPDEV,       G7_MK_PFN(DrvResetPDEV) },
    { G7_INDEX_DrvGetModes,        G7_MK_PFN(DrvGetModes) },
    { G7_INDEX_DrvSetPointerShape, G7_MK_PFN(DrvSetPointerShape) },
    { G7_INDEX_DrvMovePointer,     G7_MK_PFN(DrvMovePointer) },
    { G7_INDEX_DrvBitBlt,          G7_MK_PFN(DrvBitBlt) },
    { G7_INDEX_DrvCopyBits,        G7_MK_PFN(DrvCopyBits) },
};

G7_BOOL G7_API
DrvEnableDriver(
    G7_ULONG          iEngineVersion,
    G7_ULONG          cj,
    G7_DRVENABLEDATA *pded)
{
    if (pded == NULL || cj < (G7_ULONG)sizeof(G7_DRVENABLEDATA)) {
        return G7_FALSE;
    }
    if (iEngineVersion < G7_DDI_DRIVER_VERSION_NT4) {
        return G7_FALSE;
    }

    pded->iDriverVersion = G7_DDI_DRIVER_VERSION_NT5_01_SP1;
    pded->c = (G7_ULONG)(sizeof(g_drvfn) / sizeof(g_drvfn[0]));
    pded->pdrvfn = g_drvfn;
    return G7_TRUE;
}
