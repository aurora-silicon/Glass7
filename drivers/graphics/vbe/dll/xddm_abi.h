/*
 * Freestanding NT 6.0/6.1 AMD64 XDDM & VideoPort Public ABI Declarations
 * for Glass7 G7DISP.DLL.
 *
 * Uses fixed-width integer types so struct layouts are identical on both
 * Windows AMD64 (LLP64) cross-compilation and 64-bit POSIX host E2E tests.
 * Zero dependency on external driver sources or broken MinGW DDraw headers.
 */
#ifndef GLASS7_VBE_XDDM_ABI_H
#define GLASS7_VBE_XDDM_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef G7DISP_HOST_TEST
#define G7_API
#define G7_WIN32K_API extern
#else
#define G7_API        __stdcall
#define G7_WIN32K_API __declspec(dllimport)
#endif

/* Basic Win32 / NT / GDI scalar & handle types (AMD64 ABI) */
typedef int32_t   G7_BOOL;
typedef uint8_t   G7_BYTE;
typedef uint8_t   G7_UCHAR;
typedef int16_t   G7_SHORT;
typedef uint16_t  G7_USHORT;
typedef uint16_t  G7_WORD;
typedef uint16_t  G7_WCHAR;
typedef int32_t   G7_LONG;
typedef uint32_t  G7_ULONG;
typedef uint32_t  G7_DWORD;
typedef uint32_t  G7_FLONG;
typedef uint32_t  G7_ROP4;
typedef int32_t   G7_LDECI4;
typedef intptr_t  G7_LONG_PTR;
typedef uintptr_t G7_ULONG_PTR;
typedef void     *G7_PVOID;
typedef void     *G7_HANDLE;
typedef void     *G7_HDEV;
typedef void     *G7_DHPDEV;
typedef void     *G7_HSURF;
typedef void     *G7_DHSURF;
typedef void     *G7_HBITMAP;
typedef void     *G7_HPALETTE;

typedef G7_LONG_PTR (G7_API *G7_PFN)(void);

#define G7_FALSE 0
#define G7_TRUE  1

/* Standard Win32 error codes returned by EngDeviceIoControl */
#define G7_NO_ERROR               0u
#define G7_ERROR_INVALID_FUNCTION 1u
#define G7_ERROR_NOT_SUPPORTED    50u

/* GDI / DDI versions */
#define G7_DDI_DRIVER_VERSION_NT4       0x00020000u
#define G7_DDI_DRIVER_VERSION_NT5       0x00030000u
#define G7_DDI_DRIVER_VERSION_NT5_01    0x00030100u
#define G7_DDI_DRIVER_VERSION_NT5_01_SP1 0x00030101u
#define G7_GDI_DRIVER_VERSION           0x4000u

/* DRVFN indices (public winddi.h values) */
#define G7_INDEX_DrvEnablePDEV          0u
#define G7_INDEX_DrvCompletePDEV        1u
#define G7_INDEX_DrvDisablePDEV         2u
#define G7_INDEX_DrvEnableSurface       3u
#define G7_INDEX_DrvDisableSurface      4u
#define G7_INDEX_DrvAssertMode          5u
#define G7_INDEX_DrvResetPDEV           7u
#define G7_INDEX_DrvDisableDriver       8u
#define G7_INDEX_DrvBitBlt              18u
#define G7_INDEX_DrvCopyBits            19u
#define G7_INDEX_DrvSetPointerShape     29u
#define G7_INDEX_DrvMovePointer         30u
#define G7_INDEX_DrvGetModes            41u

/* Surface formats, types, flags */
#define G7_BMF_1BPP                     1u
#define G7_BMF_4BPP                     2u
#define G7_BMF_8BPP                     3u
#define G7_BMF_16BPP                    4u
#define G7_BMF_24BPP                    5u
#define G7_BMF_32BPP                    6u

#define G7_STYPE_BITMAP                 0u
#define G7_STYPE_DEVICE                 1u
#define G7_STYPE_DEVBITMAP              3u

#define G7_BMF_TOPDOWN                  0x0001u
#define G7_BMF_NOZEROINIT               0x0002u
#define G7_BMF_USERMEM                  0x0008u
#define G7_BMF_UMPDMEM                  0x0080u

/* EngAllocMem flags */
#define G7_FL_ZERO_MEMORY               0x00000001u

/* EngAssociateSurface hook flags */
#define G7_HOOK_BITBLT                  0x00000001u
#define G7_HOOK_COPYBITS                0x00000400u

/* EngCreatePalette modes */
#define G7_PAL_BITFIELDS                0x00000002u

/* DEVINFO capability flags */
#define G7_GCAPS_NO64BITMEMACCESS       0x00400000u

/* GDIINFO constants */
#define G7_DT_RASDISPLAY                1u
#define G7_TC_RA_ABLE                   0x00002000u
#define G7_PRIMARY_ORDER_CBA            4u
#define G7_HT_PATSIZE_4x4_M             3u
#define G7_HT_FORMAT_32BPP              7u
#define G7_HT_FLAG_ADDITIVE_PRIMS       0x00000004u
#define G7_PPC_DEFAULT                  0u
#define G7_PPG_DEFAULT                  0u

/* LOGFONTW constants */
#define G7_FW_NORMAL                    400
#define G7_FW_BOLD                      700
#define G7_ANSI_CHARSET                 0u
#define G7_OUT_DEFAULT_PRECIS           0u
#define G7_CLIP_DEFAULT_PRECIS          0u
#define G7_CLIP_STROKE_PRECIS           2u
#define G7_DEFAULT_QUALITY              0u
#define G7_PROOF_QUALITY                2u
#define G7_FIXED_PITCH                  1u
#define G7_VARIABLE_PITCH               2u
#define G7_FF_SWISS                     0x20u
#define G7_FF_MODERN                    0x30u

/* DEVMODEW constants */
#define G7_CCHDEVICENAME                32u
#define G7_CCHFORMNAME                  32u
#define G7_DM_SPECVERSION               0x0401u
#define G7_DM_BITSPERPEL                0x00040000u
#define G7_DM_PELSWIDTH                 0x00080000u
#define G7_DM_PELSHEIGHT                0x00100000u
#define G7_DM_DISPLAYFLAGS              0x00200000u
#define G7_DM_DISPLAYFREQUENCY          0x00400000u
#define G7_DM_INTERLACED                0x00000002u

/* DrvSetPointerShape return values */
#define G7_SPS_ERROR                    0x00000000u
#define G7_SPS_DECLINE                  0x00000001u
#define G7_SPS_ACCEPT_NOEXCLUDE         0x00000002u

/* CLIPOBJ constants */
#define G7_DC_TRIVIAL                   0u
#define G7_DC_RECT                      1u
#define G7_DC_COMPLEX                   3u

#define G7_CT_RECTANGLES                0u
#define G7_CD_RIGHTDOWN                 0x00000000u
#define G7_CD_LEFTDOWN                  0x00000001u
#define G7_CD_RIGHTUP                   0x00000002u
#define G7_CD_LEFTUP                    0x00000003u
#define G7_CD_ANY                       0x00000004u

/* XLATEOBJ constants */
#define G7_XO_TRIVIAL                   0x00000001u

/* Common ROP4 values (no mask: high byte == low byte) */
#define G7_ROP4_BLACKNESS               0x0000u
#define G7_ROP4_NOOP                    0xAAAAu
#define G7_ROP4_SRCCOPY                 0xCCCCu
#define G7_ROP4_PATCOPY                 0xF0F0u
#define G7_ROP4_WHITENESS               0xFFFFu

/* Standard VideoPort IOCTL_VIDEO_* codes (FILE_DEVICE_VIDEO=0x23, METHOD_BUFFERED=0, FILE_ANY_ACCESS=0) */
#define G7_IOCTL_VIDEO_QUERY_AVAIL_MODES     0x00230400u
#define G7_IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES 0x00230404u
#define G7_IOCTL_VIDEO_QUERY_CURRENT_MODE    0x00230408u
#define G7_IOCTL_VIDEO_SET_CURRENT_MODE      0x0023040Cu
#define G7_IOCTL_VIDEO_RESET_DEVICE          0x00230410u
#define G7_IOCTL_VIDEO_MAP_VIDEO_MEMORY      0x00230458u
#define G7_IOCTL_VIDEO_UNMAP_VIDEO_MEMORY    0x0023045Cu

/* VIDEO_MODE_INFORMATION.AttributeFlags */
#define G7_VIDEO_MODE_COLOR             0x0001u
#define G7_VIDEO_MODE_GRAPHICS          0x0002u
#define G7_VIDEO_MODE_PALETTE_DRIVEN    0x0004u
#define G7_VIDEO_MODE_MANAGED_PALETTE   0x0008u
#define G7_VIDEO_MODE_INTERLACED        0x0010u
#define G7_VIDEO_MODE_NO_OFF_SCREEN     0x0020u
#define G7_VIDEO_MODE_NO_64_BIT_ACCESS  0x0040u
#define G7_VIDEO_MODE_BANKED            0x0080u
#define G7_VIDEO_MODE_LINEAR            0x0100u

/* Geometry structures */
typedef struct _G7_POINTL {
    G7_LONG x;
    G7_LONG y;
} G7_POINTL;

typedef struct _G7_SIZEL {
    G7_LONG cx;
    G7_LONG cy;
} G7_SIZEL;

typedef struct _G7_RECTL {
    G7_LONG left;
    G7_LONG top;
    G7_LONG right;
    G7_LONG bottom;
} G7_RECTL;

/* Driver dispatch table structures */
typedef struct _G7_DRVFN {
    G7_ULONG iFunc;
    G7_PFN   pfn;
} G7_DRVFN;

typedef struct _G7_DRVENABLEDATA {
    G7_ULONG  iDriverVersion;
    G7_ULONG  c;
    G7_DRVFN *pdrvfn;
} G7_DRVENABLEDATA;

/* LOGFONTW */
typedef struct _G7_LOGFONTW {
    G7_LONG  lfHeight;
    G7_LONG  lfWidth;
    G7_LONG  lfEscapement;
    G7_LONG  lfOrientation;
    G7_LONG  lfWeight;
    G7_BYTE  lfItalic;
    G7_BYTE  lfUnderline;
    G7_BYTE  lfStrikeOut;
    G7_BYTE  lfCharSet;
    G7_BYTE  lfOutPrecision;
    G7_BYTE  lfClipPrecision;
    G7_BYTE  lfQuality;
    G7_BYTE  lfPitchAndFamily;
    G7_WCHAR lfFaceName[32];
} G7_LOGFONTW;

/* DEVMODEW (display subset + exact tail layout) */
typedef struct _G7_DEVMODEW {
    G7_WCHAR dmDeviceName[G7_CCHDEVICENAME];
    G7_WORD  dmSpecVersion;
    G7_WORD  dmDriverVersion;
    G7_WORD  dmSize;
    G7_WORD  dmDriverExtra;
    G7_DWORD dmFields;
    union {
        struct {
            G7_SHORT dmOrientation;
            G7_SHORT dmPaperSize;
            G7_SHORT dmPaperLength;
            G7_SHORT dmPaperWidth;
            G7_SHORT dmScale;
            G7_SHORT dmCopies;
            G7_SHORT dmDefaultSource;
            G7_SHORT dmPrintQuality;
        } printer;
        struct {
            G7_POINTL dmPosition;
            G7_DWORD  dmDisplayOrientation;
            G7_DWORD  dmDisplayFixedOutput;
        } display;
    } u1;
    G7_SHORT dmColor;
    G7_SHORT dmDuplex;
    G7_SHORT dmYResolution;
    G7_SHORT dmTTOption;
    G7_SHORT dmCollate;
    G7_WCHAR dmFormName[G7_CCHFORMNAME];
    G7_WORD  dmLogPixels;
    G7_DWORD dmBitsPerPel;
    G7_DWORD dmPelsWidth;
    G7_DWORD dmPelsHeight;
    G7_DWORD dmDisplayFlags;
    G7_DWORD dmDisplayFrequency;
    G7_DWORD dmICMMethod;
    G7_DWORD dmICMIntent;
    G7_DWORD dmMediaType;
    G7_DWORD dmDitherType;
    G7_DWORD dmReserved1;
    G7_DWORD dmReserved2;
    G7_DWORD dmPanningWidth;
    G7_DWORD dmPanningHeight;
} G7_DEVMODEW;

/* Color / Halftone structures for GDIINFO */
typedef struct _G7_CIECHROMA {
    G7_LDECI4 x;
    G7_LDECI4 y;
    G7_LDECI4 Y;
} G7_CIECHROMA;

typedef struct _G7_COLORINFO {
    G7_CIECHROMA Red;
    G7_CIECHROMA Green;
    G7_CIECHROMA Blue;
    G7_CIECHROMA Cyan;
    G7_CIECHROMA Magenta;
    G7_CIECHROMA Yellow;
    G7_CIECHROMA AlignmentWhite;
    G7_LDECI4    RedGamma;
    G7_LDECI4    GreenGamma;
    G7_LDECI4    BlueGamma;
    G7_LDECI4    MagentaInCyanDye;
    G7_LDECI4    YellowInCyanDye;
    G7_LDECI4    CyanInMagentaDye;
    G7_LDECI4    YellowInMagentaDye;
    G7_LDECI4    CyanInYellowDye;
    G7_LDECI4    MagentaInYellowDye;
} G7_COLORINFO;

typedef struct _G7_GDIINFO {
    G7_ULONG     ulVersion;
    G7_ULONG     ulTechnology;
    G7_ULONG     ulHorzSize;
    G7_ULONG     ulVertSize;
    G7_ULONG     ulHorzRes;
    G7_ULONG     ulVertRes;
    G7_ULONG     cBitsPixel;
    G7_ULONG     cPlanes;
    G7_ULONG     ulNumColors;
    G7_ULONG     flRaster;
    G7_ULONG     ulLogPixelsX;
    G7_ULONG     ulLogPixelsY;
    G7_ULONG     flTextCaps;
    G7_ULONG     ulDACRed;
    G7_ULONG     ulDACGreen;
    G7_ULONG     ulDACBlue;
    G7_ULONG     ulAspectX;
    G7_ULONG     ulAspectY;
    G7_ULONG     ulAspectXY;
    G7_LONG      xStyleStep;
    G7_LONG      yStyleStep;
    G7_LONG      denStyleStep;
    G7_POINTL    ptlPhysOffset;
    G7_SIZEL     szlPhysSize;
    G7_ULONG     ulNumPalReg;
    G7_COLORINFO ciDevice;
    G7_ULONG     ulDevicePelsDPI;
    G7_ULONG     ulPrimaryOrder;
    G7_ULONG     ulHTPatternSize;
    G7_ULONG     ulHTOutputFormat;
    G7_ULONG     flHTFlags;
    G7_ULONG     ulVRefresh;
    G7_ULONG     ulBltAlignment;
    G7_ULONG     ulPanningHorzRes;
    G7_ULONG     ulPanningVertRes;
    G7_ULONG     xPanningAlignment;
    G7_ULONG     yPanningAlignment;
    G7_ULONG     cxHTPat;
    G7_ULONG     cyHTPat;
    G7_BYTE     *pHTPatA;
    G7_BYTE     *pHTPatB;
    G7_BYTE     *pHTPatC;
    G7_ULONG     flShadeBlend;
    G7_ULONG     ulPhysicalPixelCharacteristics;
    G7_ULONG     ulPhysicalPixelGamma;
} G7_GDIINFO;

typedef struct _G7_DEVINFO {
    G7_FLONG    flGraphicsCaps;
    G7_LOGFONTW lfDefaultFont;
    G7_LOGFONTW lfAnsiVarFont;
    G7_LOGFONTW lfAnsiFixFont;
    G7_ULONG    cFonts;
    G7_ULONG    iDitherFormat;
    G7_USHORT   cxDither;
    G7_USHORT   cyDither;
    G7_HPALETTE hpalDefault;
    G7_FLONG    flGraphicsCaps2;
} G7_DEVINFO;

/* Drawing objects */
typedef struct _G7_SURFOBJ {
    G7_DHSURF dhsurf;
    G7_HSURF  hsurf;
    G7_DHPDEV dhpdev;
    G7_HDEV   hdev;
    G7_SIZEL  sizlBitmap;
    G7_ULONG  cjBits;
    G7_PVOID  pvBits;
    G7_PVOID  pvScan0;
    G7_LONG   lDelta;
    G7_ULONG  iUniq;
    G7_ULONG  iBitmapFormat;
    G7_USHORT iType;
    G7_USHORT fjBitmap;
} G7_SURFOBJ;

typedef struct _G7_CLIPOBJ {
    G7_ULONG iUniq;
    G7_RECTL rclBounds;
    G7_BYTE  iDComplexity;
    G7_BYTE  iFComplexity;
    G7_BYTE  iMode;
    G7_BYTE  fjOptions;
} G7_CLIPOBJ;

typedef struct _G7_BRUSHOBJ {
    G7_ULONG iSolidColor;
    G7_PVOID pvRbrush;
    G7_FLONG flColorType;
} G7_BRUSHOBJ;

typedef struct _G7_XLATEOBJ {
    G7_ULONG  iUniq;
    G7_FLONG  flXlate;
    G7_USHORT iSrcType;
    G7_USHORT iDstType;
    G7_ULONG  cEntries;
    G7_ULONG *pulXlate;
} G7_XLATEOBJ;

/* VideoPort IOCTL structures */
typedef struct _G7_VIDEO_NUM_MODES {
    G7_ULONG NumModes;
    G7_ULONG ModeInformationLength;
} G7_VIDEO_NUM_MODES;

typedef struct _G7_VIDEO_MODE {
    G7_ULONG RequestedMode;
} G7_VIDEO_MODE;

typedef struct _G7_VIDEO_MEMORY {
    G7_PVOID RequestedVirtualAddress;
} G7_VIDEO_MEMORY;

typedef struct _G7_VIDEO_MEMORY_INFORMATION {
    G7_PVOID VideoRamBase;
    G7_ULONG VideoRamLength;
    G7_PVOID FrameBufferBase;
    G7_ULONG FrameBufferLength;
} G7_VIDEO_MEMORY_INFORMATION;

typedef struct _G7_VIDEO_MODE_INFORMATION {
    G7_ULONG Length;
    G7_ULONG ModeIndex;
    G7_ULONG VisScreenWidth;
    G7_ULONG VisScreenHeight;
    G7_ULONG ScreenStride;
    G7_ULONG NumberOfPlanes;
    G7_ULONG BitsPerPlane;
    G7_ULONG Frequency;
    G7_ULONG XMillimeter;
    G7_ULONG YMillimeter;
    G7_ULONG NumberRedBits;
    G7_ULONG NumberGreenBits;
    G7_ULONG NumberBlueBits;
    G7_ULONG RedMask;
    G7_ULONG GreenMask;
    G7_ULONG BlueMask;
    G7_ULONG AttributeFlags;
    G7_ULONG VideoMemoryBitmapWidth;
    G7_ULONG VideoMemoryBitmapHeight;
    G7_ULONG DriverSpecificAttributeFlags;
} G7_VIDEO_MODE_INFORMATION;

/* Compile-time verification of exact NT 6.0/6.1 AMD64 ABI layout */
_Static_assert(sizeof(void *) == 8, "64-bit pointer ABI required");
_Static_assert(sizeof(G7_POINTL) == 8, "POINTL size");
_Static_assert(sizeof(G7_SIZEL) == 8, "SIZEL size");
_Static_assert(sizeof(G7_RECTL) == 16, "RECTL size");
_Static_assert(sizeof(G7_DRVFN) == 16, "DRVFN size");
_Static_assert(offsetof(G7_DRVFN, pfn) == 8, "DRVFN.pfn offset");
_Static_assert(sizeof(G7_DRVENABLEDATA) == 16, "DRVENABLEDATA size");
_Static_assert(offsetof(G7_DRVENABLEDATA, pdrvfn) == 8, "DRVENABLEDATA.pdrvfn offset");
_Static_assert(sizeof(G7_LOGFONTW) == 92, "LOGFONTW size");
_Static_assert(sizeof(G7_DEVMODEW) == 220, "DEVMODEW size");
_Static_assert(offsetof(G7_DEVMODEW, dmFields) == 72, "DEVMODEW.dmFields offset");
_Static_assert(offsetof(G7_DEVMODEW, dmLogPixels) == 166, "DEVMODEW.dmLogPixels offset");
_Static_assert(offsetof(G7_DEVMODEW, dmBitsPerPel) == 168, "DEVMODEW.dmBitsPerPel offset");
_Static_assert(offsetof(G7_DEVMODEW, dmPelsWidth) == 172, "DEVMODEW.dmPelsWidth offset");
_Static_assert(offsetof(G7_DEVMODEW, dmPelsHeight) == 176, "DEVMODEW.dmPelsHeight offset");
_Static_assert(offsetof(G7_DEVMODEW, dmDisplayFlags) == 180, "DEVMODEW.dmDisplayFlags offset");
_Static_assert(offsetof(G7_DEVMODEW, dmDisplayFrequency) == 184, "DEVMODEW.dmDisplayFrequency offset");
_Static_assert(sizeof(G7_COLORINFO) == 120, "COLORINFO size");
_Static_assert(sizeof(G7_GDIINFO) == 320, "GDIINFO size");
_Static_assert(offsetof(G7_GDIINFO, ciDevice) == 108, "GDIINFO.ciDevice offset");
_Static_assert(offsetof(G7_GDIINFO, pHTPatA) == 280, "GDIINFO.pHTPatA offset");
_Static_assert(offsetof(G7_GDIINFO, flShadeBlend) == 304, "GDIINFO.flShadeBlend offset");
_Static_assert(offsetof(G7_GDIINFO, ulPhysicalPixelGamma) == 312, "GDIINFO.ulPhysicalPixelGamma offset");
_Static_assert(sizeof(G7_DEVINFO) == 312, "DEVINFO size");
_Static_assert(offsetof(G7_DEVINFO, cFonts) == 280, "DEVINFO.cFonts offset");
_Static_assert(offsetof(G7_DEVINFO, hpalDefault) == 296, "DEVINFO.hpalDefault offset");
_Static_assert(offsetof(G7_DEVINFO, flGraphicsCaps2) == 304, "DEVINFO.flGraphicsCaps2 offset");
_Static_assert(sizeof(G7_SURFOBJ) == 80, "SURFOBJ size");
_Static_assert(offsetof(G7_SURFOBJ, sizlBitmap) == 32, "SURFOBJ.sizlBitmap offset");
_Static_assert(offsetof(G7_SURFOBJ, pvBits) == 48, "SURFOBJ.pvBits offset");
_Static_assert(offsetof(G7_SURFOBJ, pvScan0) == 56, "SURFOBJ.pvScan0 offset");
_Static_assert(offsetof(G7_SURFOBJ, lDelta) == 64, "SURFOBJ.lDelta offset");
_Static_assert(offsetof(G7_SURFOBJ, iBitmapFormat) == 72, "SURFOBJ.iBitmapFormat offset");
_Static_assert(offsetof(G7_SURFOBJ, iType) == 76, "SURFOBJ.iType offset");
_Static_assert(sizeof(G7_CLIPOBJ) == 24, "CLIPOBJ size");
_Static_assert(offsetof(G7_CLIPOBJ, iDComplexity) == 20, "CLIPOBJ.iDComplexity offset");
_Static_assert(sizeof(G7_BRUSHOBJ) == 24, "BRUSHOBJ size");
_Static_assert(offsetof(G7_BRUSHOBJ, pvRbrush) == 8, "BRUSHOBJ.pvRbrush offset");
_Static_assert(sizeof(G7_XLATEOBJ) == 24, "XLATEOBJ size");
_Static_assert(offsetof(G7_XLATEOBJ, pulXlate) == 16, "XLATEOBJ.pulXlate offset");
_Static_assert(sizeof(G7_VIDEO_NUM_MODES) == 8, "VIDEO_NUM_MODES size");
_Static_assert(sizeof(G7_VIDEO_MODE) == 4, "VIDEO_MODE size");
_Static_assert(sizeof(G7_VIDEO_MEMORY) == 8, "VIDEO_MEMORY size");
_Static_assert(sizeof(G7_VIDEO_MEMORY_INFORMATION) == 32, "VIDEO_MEMORY_INFORMATION size");
_Static_assert(offsetof(G7_VIDEO_MEMORY_INFORMATION, FrameBufferBase) == 16, "VMI.FrameBufferBase offset");
_Static_assert(sizeof(G7_VIDEO_MODE_INFORMATION) == 80, "VIDEO_MODE_INFORMATION size");

#ifndef G7DISP_ABI_TYPES_ONLY

/* Imported WIN32K.SYS engine services (strictly minimal NT4..NT6.1 set) */
G7_WIN32K_API G7_PVOID G7_API EngAllocMem(
    G7_ULONG Flags,
    G7_ULONG MemSize,
    G7_ULONG Tag);

G7_WIN32K_API void G7_API EngFreeMem(
    G7_PVOID Mem);

G7_WIN32K_API G7_DWORD G7_API EngDeviceIoControl(
    G7_HANDLE hDevice,
    G7_DWORD  dwIoControlCode,
    G7_PVOID  lpInBuffer,
    G7_DWORD  nInBufferSize,
    G7_PVOID  lpOutBuffer,
    G7_DWORD  nOutBufferSize,
    G7_DWORD *lpBytesReturned);

G7_WIN32K_API G7_HPALETTE G7_API EngCreatePalette(
    G7_ULONG  iMode,
    G7_ULONG  cColors,
    G7_ULONG *pulColors,
    G7_FLONG  flRed,
    G7_FLONG  flGreen,
    G7_FLONG  flBlue);

G7_WIN32K_API G7_BOOL G7_API EngDeletePalette(
    G7_HPALETTE hpal);

G7_WIN32K_API G7_HBITMAP G7_API EngCreateBitmap(
    G7_SIZEL sizl,
    G7_LONG  lWidth,
    G7_ULONG iFormat,
    G7_FLONG fl,
    G7_PVOID pvBits);

G7_WIN32K_API G7_BOOL G7_API EngDeleteSurface(
    G7_HSURF hsurf);

G7_WIN32K_API G7_BOOL G7_API EngAssociateSurface(
    G7_HSURF hsurf,
    G7_HDEV  hdev,
    G7_FLONG flHooks);

G7_WIN32K_API G7_BOOL G7_API EngBitBlt(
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
    G7_ROP4      rop4);

G7_WIN32K_API G7_BOOL G7_API EngCopyBits(
    G7_SURFOBJ  *psoDest,
    G7_SURFOBJ  *psoSrc,
    G7_CLIPOBJ  *pco,
    G7_XLATEOBJ *pxlo,
    G7_RECTL    *prclDest,
    G7_POINTL   *pptlSrc);

G7_WIN32K_API G7_ULONG G7_API CLIPOBJ_cEnumStart(
    G7_CLIPOBJ *pco,
    G7_BOOL     bAll,
    G7_ULONG    iType,
    G7_ULONG    iDirection,
    G7_ULONG    cLimit);

G7_WIN32K_API G7_BOOL G7_API CLIPOBJ_bEnum(
    G7_CLIPOBJ *pco,
    G7_ULONG    cj,
    G7_ULONG   *pv);

/* Exported & dispatch-table entry points implemented in g7disp.c */
G7_BOOL G7_API DrvEnableDriver(
    G7_ULONG          iEngineVersion,
    G7_ULONG          cj,
    G7_DRVENABLEDATA *pded);

#endif /* !G7DISP_ABI_TYPES_ONLY */

#endif /* GLASS7_VBE_XDDM_ABI_H */
