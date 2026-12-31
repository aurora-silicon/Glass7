/*
 * Host End-to-End Behavioral Harness for Glass7 G7DISP.DLL
 *
 * Simulates win32k.sys GDI engine services + a standard VideoPort G7VBE.SYS
 * miniport in-process under ASan/UBSan and exercises every failure mode from
 * FAILURE_MODES.md (FM-D04 .. FM-D18), emitting a repeatable JSON report.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xddm_abi.h"

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            fprintf(stderr, "E2E FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            exit(1);                                                               \
        }                                                                          \
    } while (0)

/* =========================================================================
 * Simulated win32k.sys + G7VBE.SYS VideoPort State
 * ========================================================================= */

typedef struct _SIM_PALETTE {
    uint32_t magic;
    G7_ULONG mode;
    G7_FLONG r, g, b;
} SIM_PALETTE;

typedef struct _SIM_SURFACE {
    uint32_t   magic;
    G7_SURFOBJ so;
    G7_HDEV    associatedHdev;
    G7_FLONG   flHooks;
} SIM_SURFACE;

typedef struct _SIM_CLIP {
    G7_CLIPOBJ co;
    G7_RECTL   rects[64];
    uint32_t   rectCount;
    uint32_t   enumCursor;
    G7_ULONG   lastDir;
    uint32_t   enumStartCalls;
    uint32_t   enumBatchCalls;
} SIM_CLIP;

typedef struct _SIM_MINIPORT {
    G7_VIDEO_MODE_INFORMATION modes[16];
    uint32_t modeCount;
    uint32_t modeInfoStride; /* May exceed sizeof(VIDEO_MODE_INFORMATION) */
    uint32_t currentModeIdx;
    int      hasCurrentMode;
    int      modeSetCalls;
    int      resetCalls;
    int      mapCalls;
    int      unmapCalls;
    G7_DWORD resetReturnCode;
    G7_DWORD setModeReturnCode;
    G7_DWORD mapReturnCode;
    int      failNextAlloc;
    int      failNextPalette;
    int      failNextBitmap;
    int      failNextAssociate;
    uint32_t overrideMapLength;
    uint32_t overrideCurrentStride;
    uint8_t *vramBuf;
    uint32_t vramSize;
    uint32_t fbOffset; /* Simulates VideoRamBase != FrameBufferBase */
    int      mapped;
} SIM_MINIPORT;

static SIM_MINIPORT g_mp;
static int g_liveAllocs = 0;
static int g_livePalettes = 0;
static int g_liveSurfaces = 0;
static int g_engBitBltFallbacks = 0;
static int g_engCopyBitsFallbacks = 0;
static G7_ROP4 g_lastFallbackRop4 = 0;

/* Simulated WIN32K.SYS imports */
G7_PVOID G7_API
EngAllocMem(G7_ULONG Flags, G7_ULONG MemSize, G7_ULONG Tag)
{
    void *p;
    (void)Tag;
    if (g_mp.failNextAlloc) {
        g_mp.failNextAlloc = 0;
        return NULL;
    }
    p = malloc(MemSize ? MemSize : 1u);
    if (p && (Flags & G7_FL_ZERO_MEMORY)) {
        memset(p, 0, MemSize);
    }
    if (p) {
        ++g_liveAllocs;
    }
    return p;
}

void G7_API
EngFreeMem(G7_PVOID Mem)
{
    if (Mem != NULL) {
        --g_liveAllocs;
        CHECK(g_liveAllocs >= 0, "double EngFreeMem");
        free(Mem);
    }
}

G7_HPALETTE G7_API
EngCreatePalette(
    G7_ULONG  iMode,
    G7_ULONG  cColors,
    G7_ULONG *pulColors,
    G7_FLONG  flRed,
    G7_FLONG  flGreen,
    G7_FLONG  flBlue)
{
    SIM_PALETTE *pal;
    (void)cColors;
    (void)pulColors;
    if (g_mp.failNextPalette) {
        g_mp.failNextPalette = 0;
        return NULL;
    }
    pal = (SIM_PALETTE *)calloc(1, sizeof(*pal));
    CHECK(pal != NULL, "host OOM");
    pal->magic = 0x50414C37u;
    pal->mode = iMode;
    pal->r = flRed;
    pal->g = flGreen;
    pal->b = flBlue;
    ++g_livePalettes;
    return (G7_HPALETTE)pal;
}

G7_BOOL G7_API
EngDeletePalette(G7_HPALETTE hpal)
{
    SIM_PALETTE *pal = (SIM_PALETTE *)hpal;
    CHECK(pal != NULL && pal->magic == 0x50414C37u, "invalid HPALETTE");
    pal->magic = 0;
    free(pal);
    --g_livePalettes;
    CHECK(g_livePalettes >= 0, "palette underflow");
    return G7_TRUE;
}

G7_HBITMAP G7_API
EngCreateBitmap(
    G7_SIZEL sizl,
    G7_LONG  lWidth,
    G7_ULONG iFormat,
    G7_FLONG fl,
    G7_PVOID pvBits)
{
    SIM_SURFACE *s;
    if (g_mp.failNextBitmap) {
        g_mp.failNextBitmap = 0;
        return NULL;
    }
    CHECK((fl & G7_BMF_TOPDOWN) != 0, "EngCreateBitmap must set BMF_TOPDOWN");
    CHECK(iFormat == G7_BMF_32BPP, "EngCreateBitmap must use BMF_32BPP");
    CHECK(pvBits != NULL, "EngCreateBitmap must receive framebuffer bits");
    s = (SIM_SURFACE *)calloc(1, sizeof(*s));
    CHECK(s != NULL, "host OOM");
    s->magic = 0x53524637u;
    s->so.hsurf = (G7_HSURF)s;
    s->so.sizlBitmap = sizl;
    s->so.pvBits = pvBits;
    s->so.pvScan0 = pvBits;
    s->so.lDelta = lWidth;
    s->so.cjBits = (G7_ULONG)((int64_t)lWidth * (int64_t)sizl.cy);
    s->so.iBitmapFormat = iFormat;
    s->so.iType = G7_STYPE_BITMAP;
    s->so.fjBitmap = (G7_USHORT)fl;
    ++g_liveSurfaces;
    return (G7_HBITMAP)s;
}

G7_BOOL G7_API
EngAssociateSurface(G7_HSURF hsurf, G7_HDEV hdev, G7_FLONG flHooks)
{
    SIM_SURFACE *s = (SIM_SURFACE *)hsurf;
    if (g_mp.failNextAssociate) {
        g_mp.failNextAssociate = 0;
        return G7_FALSE;
    }
    CHECK(s != NULL && s->magic == 0x53524637u, "invalid HSURF in EngAssociateSurface");
    s->associatedHdev = hdev;
    s->flHooks = flHooks;
    s->so.hdev = hdev;
    return G7_TRUE;
}

G7_BOOL G7_API
EngDeleteSurface(G7_HSURF hsurf)
{
    SIM_SURFACE *s = (SIM_SURFACE *)hsurf;
    CHECK(s != NULL && s->magic == 0x53524637u, "invalid HSURF in EngDeleteSurface");
    s->magic = 0;
    free(s);
    --g_liveSurfaces;
    CHECK(g_liveSurfaces >= 0, "surface underflow");
    return G7_TRUE;
}

G7_DWORD G7_API
EngDeviceIoControl(
    G7_HANDLE hDevice,
    G7_DWORD  dwIoControlCode,
    G7_PVOID  lpInBuffer,
    G7_DWORD  nInBufferSize,
    G7_PVOID  lpOutBuffer,
    G7_DWORD  nOutBufferSize,
    G7_DWORD *lpBytesReturned)
{
    SIM_MINIPORT *mp = (SIM_MINIPORT *)hDevice;
    CHECK(mp == &g_mp, "unexpected hDriver handle");
    CHECK(lpBytesReturned != NULL, "lpBytesReturned NULL");
    *lpBytesReturned = 0;

    switch (dwIoControlCode) {
    case G7_IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES: {
        G7_VIDEO_NUM_MODES *out = (G7_VIDEO_NUM_MODES *)lpOutBuffer;
        if (nOutBufferSize < sizeof(*out)) {
            return 122u;
        }
        out->NumModes = mp->modeCount;
        out->ModeInformationLength = mp->modeInfoStride;
        *lpBytesReturned = (G7_DWORD)sizeof(*out);
        return G7_NO_ERROR;
    }
    case G7_IOCTL_VIDEO_QUERY_AVAIL_MODES: {
        uint32_t need = mp->modeCount * mp->modeInfoStride;
        uint32_t i;
        if (nOutBufferSize < need) {
            return 122u;
        }
        memset(lpOutBuffer, 0, need);
        for (i = 0; i < mp->modeCount; ++i) {
            memcpy((uint8_t *)lpOutBuffer + i * mp->modeInfoStride,
                   &mp->modes[i],
                   sizeof(G7_VIDEO_MODE_INFORMATION));
        }
        *lpBytesReturned = need;
        return G7_NO_ERROR;
    }
    case G7_IOCTL_VIDEO_QUERY_CURRENT_MODE: {
        G7_VIDEO_MODE_INFORMATION *out = (G7_VIDEO_MODE_INFORMATION *)lpOutBuffer;
        uint32_t i;
        if (!mp->hasCurrentMode || nOutBufferSize < sizeof(*out)) {
            return G7_ERROR_INVALID_FUNCTION;
        }
        for (i = 0; i < mp->modeCount; ++i) {
            if (mp->modes[i].ModeIndex == mp->currentModeIdx) {
                *out = mp->modes[i];
                if (mp->overrideCurrentStride != 0) {
                    out->ScreenStride = mp->overrideCurrentStride;
                }
                *lpBytesReturned = (G7_DWORD)sizeof(*out);
                return G7_NO_ERROR;
            }
        }
        return G7_ERROR_INVALID_FUNCTION;
    }
    case G7_IOCTL_VIDEO_SET_CURRENT_MODE: {
        const G7_VIDEO_MODE *vm = (const G7_VIDEO_MODE *)lpInBuffer;
        uint32_t i;
        ++mp->modeSetCalls;
        if (mp->setModeReturnCode != G7_NO_ERROR) {
            return mp->setModeReturnCode;
        }
        if (nInBufferSize < sizeof(*vm)) {
            return 87u;
        }
        for (i = 0; i < mp->modeCount; ++i) {
            if (mp->modes[i].ModeIndex == vm->RequestedMode) {
                mp->currentModeIdx = vm->RequestedMode;
                mp->hasCurrentMode = 1;
                return G7_NO_ERROR;
            }
        }
        return 87u;
    }
    case G7_IOCTL_VIDEO_RESET_DEVICE: {
        ++mp->resetCalls;
        return mp->resetReturnCode;
    }
    case G7_IOCTL_VIDEO_MAP_VIDEO_MEMORY: {
        G7_VIDEO_MEMORY_INFORMATION *vmi = (G7_VIDEO_MEMORY_INFORMATION *)lpOutBuffer;
        ++mp->mapCalls;
        if (mp->mapReturnCode != G7_NO_ERROR) {
            return mp->mapReturnCode;
        }
        if (nOutBufferSize < sizeof(*vmi)) {
            return 122u;
        }
        vmi->VideoRamBase = mp->vramBuf;
        vmi->VideoRamLength = mp->vramSize;
        vmi->FrameBufferBase = mp->vramBuf + mp->fbOffset;
        vmi->FrameBufferLength = mp->overrideMapLength
                                     ? mp->overrideMapLength
                                     : (mp->vramSize - mp->fbOffset);
        mp->mapped = 1;
        *lpBytesReturned = (G7_DWORD)sizeof(*vmi);
        return G7_NO_ERROR;
    }
    case G7_IOCTL_VIDEO_UNMAP_VIDEO_MEMORY: {
        const G7_VIDEO_MEMORY *vm = (const G7_VIDEO_MEMORY *)lpInBuffer;
        ++mp->unmapCalls;
        CHECK(nInBufferSize >= sizeof(*vm), "UNMAP input too small");
        CHECK(vm->RequestedVirtualAddress == mp->vramBuf,
              "UNMAP must pass VideoRamBase, not FrameBufferBase");
        mp->mapped = 0;
        return G7_NO_ERROR;
    }
    default:
        return G7_ERROR_INVALID_FUNCTION;
    }
}

G7_BOOL G7_API
EngBitBlt(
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
    (void)psoTrg; (void)psoSrc; (void)psoMask; (void)pco; (void)pxlo;
    (void)prclTrg; (void)pptlSrc; (void)pptlMask; (void)pbo; (void)pptlBrush;
    ++g_engBitBltFallbacks;
    g_lastFallbackRop4 = rop4;
    return G7_TRUE;
}

G7_BOOL G7_API
EngCopyBits(
    G7_SURFOBJ  *psoDest,
    G7_SURFOBJ  *psoSrc,
    G7_CLIPOBJ  *pco,
    G7_XLATEOBJ *pxlo,
    G7_RECTL    *prclDest,
    G7_POINTL   *pptlSrc)
{
    (void)psoDest; (void)psoSrc; (void)pco; (void)pxlo; (void)prclDest; (void)pptlSrc;
    ++g_engCopyBitsFallbacks;
    return G7_TRUE;
}

G7_ULONG G7_API
CLIPOBJ_cEnumStart(
    G7_CLIPOBJ *pco,
    G7_BOOL     bAll,
    G7_ULONG    iType,
    G7_ULONG    iDirection,
    G7_ULONG    cLimit)
{
    SIM_CLIP *sc = (SIM_CLIP *)pco;
    (void)bAll; (void)cLimit;
    CHECK(iType == G7_CT_RECTANGLES, "expected CT_RECTANGLES");
    sc->lastDir = iDirection;
    sc->enumCursor = 0;
    ++sc->enumStartCalls;
    /* Return 0xFFFFFFFF to verify driver handles unknown count properly */
    return 0xFFFFFFFFu;
}

static int
sim_rect_cmp_order(const G7_RECTL *a, const G7_RECTL *b, G7_ULONG dir)
{
    /* Sort into exact y-x band order matching Windows GDI CD_* directions */
    int up = (dir == G7_CD_RIGHTUP || dir == G7_CD_LEFTUP);
    int left = (dir == G7_CD_LEFTDOWN || dir == G7_CD_LEFTUP);
    if (a->top != b->top) {
        return up ? (b->top - a->top) : (a->top - b->top);
    }
    return left ? (b->left - a->left) : (a->left - b->left);
}

G7_BOOL G7_API
CLIPOBJ_bEnum(G7_CLIPOBJ *pco, G7_ULONG cj, G7_ULONG *pv)
{
    SIM_CLIP *sc = (SIM_CLIP *)pco;
    G7_RECTL sorted[64];
    uint32_t i, j, cap, n = 0;
    G7_RECTL *outRects = (G7_RECTL *)(void *)(pv + 1);

    CHECK(cj >= sizeof(G7_ULONG) + sizeof(G7_RECTL), "clip buffer too small");
    cap = (cj - (G7_ULONG)sizeof(G7_ULONG)) / (G7_ULONG)sizeof(G7_RECTL);
    /* Deliver at most 2 rects per call to stress multi-batch CLIPOBJ_bEnum loops */
    if (cap > 2u) {
        cap = 2u;
    }

    for (i = 0; i < sc->rectCount; ++i) {
        sorted[i] = sc->rects[i];
    }
    for (i = 0; i < sc->rectCount; ++i) {
        for (j = i + 1; j < sc->rectCount; ++j) {
            if (sim_rect_cmp_order(&sorted[i], &sorted[j], sc->lastDir) > 0) {
                G7_RECTL tmp = sorted[i];
                sorted[i] = sorted[j];
                sorted[j] = tmp;
            }
        }
    }

    while (sc->enumCursor < sc->rectCount && n < cap) {
        outRects[n++] = sorted[sc->enumCursor++];
    }
    *pv = n;
    ++sc->enumBatchCalls;
    return (sc->enumCursor < sc->rectCount) ? G7_TRUE : G7_FALSE;
}

/* =========================================================================
 * Helper to look up DRVFN entry points from DrvEnableDriver
 * ========================================================================= */

static G7_PFN
find_fn(const G7_DRVENABLEDATA *ded, G7_ULONG idx)
{
    G7_ULONG i;
    for (i = 0; i < ded->c; ++i) {
        if (ded->pdrvfn[i].iFunc == idx) {
            return ded->pdrvfn[i].pfn;
        }
    }
    return NULL;
}

static G7_VIDEO_MODE_INFORMATION
make_mode(uint32_t idx, uint32_t w, uint32_t h, uint32_t bpp, uint32_t stride,
          uint32_t freq, uint32_t flags, uint32_t rm, uint32_t gm, uint32_t bm)
{
    G7_VIDEO_MODE_INFORMATION m;
    memset(&m, 0, sizeof(m));
    m.Length = (G7_ULONG)sizeof(m);
    m.ModeIndex = idx;
    m.VisScreenWidth = w;
    m.VisScreenHeight = h;
    m.ScreenStride = stride;
    m.NumberOfPlanes = 1u;
    m.BitsPerPlane = bpp;
    m.Frequency = freq;
    m.NumberRedBits = 8u;
    m.NumberGreenBits = 8u;
    m.NumberBlueBits = 8u;
    m.RedMask = rm;
    m.GreenMask = gm;
    m.BlueMask = bm;
    m.AttributeFlags = flags;
    m.VideoMemoryBitmapWidth = w;
    m.VideoMemoryBitmapHeight = h;
    return m;
}

static void
setup_standard_miniport(uint32_t fbOffset)
{
    memset(&g_mp, 0, sizeof(g_mp));
    /* Mix valid 32bpp linear modes and invalid modes that MUST be filtered out */
    g_mp.modes[0] = make_mode(0, 640, 480, 16, 640 * 2, 60,
                              G7_VIDEO_MODE_COLOR | G7_VIDEO_MODE_GRAPHICS | G7_VIDEO_MODE_LINEAR,
                              0xF800, 0x07E0, 0x001F); /* 16bpp -> reject */
    g_mp.modes[1] = make_mode(1, 800, 600, 32, 800 * 4, 60,
                              G7_VIDEO_MODE_COLOR | G7_VIDEO_MODE_GRAPHICS | G7_VIDEO_MODE_BANKED,
                              0x00FF0000, 0x0000FF00, 0x000000FF); /* banked only -> reject */
    g_mp.modes[2] = make_mode(2, 640, 480, 32, 640 * 4, 60,
                              G7_VIDEO_MODE_COLOR | G7_VIDEO_MODE_GRAPHICS | G7_VIDEO_MODE_PALETTE_DRIVEN,
                              0x00FF0000, 0x0000FF00, 0x000000FF); /* palettized -> reject */
    g_mp.modes[3] = make_mode(3, 800, 600, 32, 800 * 4, 60,
                              G7_VIDEO_MODE_COLOR | G7_VIDEO_MODE_GRAPHICS, /* no explicit LINEAR bit: valid! */
                              0x00FF0000, 0x0000FF00, 0x000000FF);
    g_mp.modes[4] = make_mode(4, 1024, 768, 32, 1024 * 4, 60,
                              G7_VIDEO_MODE_COLOR | G7_VIDEO_MODE_GRAPHICS | G7_VIDEO_MODE_LINEAR,
                              0x00FF0000, 0x0000FF00, 0x000000FF);
    g_mp.modes[5] = make_mode(5, 1728, 1117, 32, 1728 * 4, 60,
                              G7_VIDEO_MODE_COLOR | G7_VIDEO_MODE_GRAPHICS | G7_VIDEO_MODE_LINEAR,
                              0x00FF0000, 0x0000FF00, 0x000000FF);
    g_mp.modes[6] = make_mode(6, 640, 480, 32, 640 * 4, 60,
                              G7_VIDEO_MODE_COLOR | G7_VIDEO_MODE_GRAPHICS | G7_VIDEO_MODE_LINEAR |
                                  G7_VIDEO_MODE_NO_64_BIT_ACCESS,
                              0x00FF0000, 0x0000FF00, 0x000000FF);
    g_mp.modes[7] = make_mode(7, 1024, 768, 32, 1024 * 4, 60,
                              G7_VIDEO_MODE_COLOR | G7_VIDEO_MODE_GRAPHICS | G7_VIDEO_MODE_LINEAR,
                              0x000000FF, 0x0000FF00, 0x00FF0000); /* wrong mask order -> reject */
    g_mp.modeCount = 8;
    /* Deliberately larger ModeInformationLength than sizeof(VIDEO_MODE_INFORMATION) (FM-D05) */
    g_mp.modeInfoStride = (uint32_t)sizeof(G7_VIDEO_MODE_INFORMATION) + 16u;
    g_mp.vramSize = 16u * 1024u * 1024u;
    g_mp.fbOffset = fbOffset;
    g_mp.vramBuf = (uint8_t *)calloc(1, g_mp.vramSize);
    CHECK(g_mp.vramBuf != NULL, "host VRAM OOM");
}

static uint32_t
px_at(const G7_SURFOBJ *so, int32_t x, int32_t y)
{
    const uint8_t *row = (const uint8_t *)so->pvScan0 + (intptr_t)y * (intptr_t)so->lDelta;
    return ((const uint32_t *)(const void *)row)[x];
}

static void
set_px(G7_SURFOBJ *so, int32_t x, int32_t y, uint32_t c)
{
    uint8_t *row = (uint8_t *)so->pvScan0 + (intptr_t)y * (intptr_t)so->lDelta;
    ((uint32_t *)(void *)row)[x] = c;
}

typedef void (G7_API *PFN_DisableDriver)(void);
typedef G7_ULONG (G7_API *PFN_GetModes)(G7_HANDLE, G7_ULONG, G7_DEVMODEW *);
typedef G7_DHPDEV (G7_API *PFN_EnablePDEV)(G7_DEVMODEW *, G7_WCHAR *, G7_ULONG, G7_HSURF *, G7_ULONG,
                                           G7_ULONG *, G7_ULONG, G7_DEVINFO *, G7_HDEV, G7_WCHAR *, G7_HANDLE);
typedef void (G7_API *PFN_CompletePDEV)(G7_DHPDEV, G7_HDEV);
typedef void (G7_API *PFN_DisablePDEV)(G7_DHPDEV);
typedef G7_HSURF (G7_API *PFN_EnableSurface)(G7_DHPDEV);
typedef void (G7_API *PFN_DisableSurface)(G7_DHPDEV);
typedef G7_BOOL (G7_API *PFN_AssertMode)(G7_DHPDEV, G7_BOOL);
typedef G7_BOOL (G7_API *PFN_ResetPDEV)(G7_DHPDEV, G7_DHPDEV);
typedef G7_ULONG (G7_API *PFN_SetPointerShape)(G7_SURFOBJ *, G7_SURFOBJ *, G7_SURFOBJ *, G7_XLATEOBJ *,
                                               G7_LONG, G7_LONG, G7_LONG, G7_LONG, G7_RECTL *, G7_FLONG);
typedef void (G7_API *PFN_MovePointer)(G7_SURFOBJ *, G7_LONG, G7_LONG, G7_RECTL *);
typedef G7_BOOL (G7_API *PFN_BitBlt)(G7_SURFOBJ *, G7_SURFOBJ *, G7_SURFOBJ *, G7_CLIPOBJ *, G7_XLATEOBJ *,
                                     G7_RECTL *, G7_POINTL *, G7_POINTL *, G7_BRUSHOBJ *, G7_POINTL *, G7_ROP4);
typedef G7_BOOL (G7_API *PFN_CopyBits)(G7_SURFOBJ *, G7_SURFOBJ *, G7_CLIPOBJ *, G7_XLATEOBJ *,
                                       G7_RECTL *, G7_POINTL *);

int
main(int argc, char **argv)
{
    const char *reportPath = NULL;
    G7_DRVENABLEDATA ded;
    int i;
    int scenariosPassed = 0;

    for (i = 1; i + 1 < argc; ++i) {
        if (strcmp(argv[i], "--report") == 0) {
            reportPath = argv[i + 1];
        }
    }

    /* Scenario 1: DrvEnableDriver validation (FM-D04) */
    CHECK(!DrvEnableDriver(G7_DDI_DRIVER_VERSION_NT5_01_SP1, sizeof(ded), NULL), "NULL pded must fail");
    CHECK(!DrvEnableDriver(G7_DDI_DRIVER_VERSION_NT5_01_SP1, sizeof(ded) - 1, &ded), "short cj must fail");
    CHECK(!DrvEnableDriver(0x00010000u, sizeof(ded), &ded), "pre-NT4 engine must fail");
    CHECK(DrvEnableDriver(0x00030102u, sizeof(ded), &ded), "Vista/Win7 engine version must succeed");
    CHECK(ded.iDriverVersion == G7_DDI_DRIVER_VERSION_NT5_01_SP1, "driver version mismatch");
    CHECK(ded.c == 13u && ded.pdrvfn != NULL, "DRVFN table count mismatch");

    PFN_DisableDriver   pDisableDriver   = (PFN_DisableDriver)(uintptr_t)find_fn(&ded, G7_INDEX_DrvDisableDriver);
    PFN_GetModes        pGetModes        = (PFN_GetModes)(uintptr_t)find_fn(&ded, G7_INDEX_DrvGetModes);
    PFN_EnablePDEV      pEnablePDEV      = (PFN_EnablePDEV)(uintptr_t)find_fn(&ded, G7_INDEX_DrvEnablePDEV);
    PFN_CompletePDEV    pCompletePDEV    = (PFN_CompletePDEV)(uintptr_t)find_fn(&ded, G7_INDEX_DrvCompletePDEV);
    PFN_DisablePDEV     pDisablePDEV     = (PFN_DisablePDEV)(uintptr_t)find_fn(&ded, G7_INDEX_DrvDisablePDEV);
    PFN_EnableSurface   pEnableSurface   = (PFN_EnableSurface)(uintptr_t)find_fn(&ded, G7_INDEX_DrvEnableSurface);
    PFN_DisableSurface  pDisableSurface  = (PFN_DisableSurface)(uintptr_t)find_fn(&ded, G7_INDEX_DrvDisableSurface);
    PFN_AssertMode      pAssertMode      = (PFN_AssertMode)(uintptr_t)find_fn(&ded, G7_INDEX_DrvAssertMode);
    PFN_ResetPDEV       pResetPDEV       = (PFN_ResetPDEV)(uintptr_t)find_fn(&ded, G7_INDEX_DrvResetPDEV);
    PFN_SetPointerShape pSetPointerShape = (PFN_SetPointerShape)(uintptr_t)find_fn(&ded, G7_INDEX_DrvSetPointerShape);
    PFN_MovePointer     pMovePointer     = (PFN_MovePointer)(uintptr_t)find_fn(&ded, G7_INDEX_DrvMovePointer);
    PFN_BitBlt          pBitBlt          = (PFN_BitBlt)(uintptr_t)find_fn(&ded, G7_INDEX_DrvBitBlt);
    PFN_CopyBits        pCopyBits        = (PFN_CopyBits)(uintptr_t)find_fn(&ded, G7_INDEX_DrvCopyBits);
    CHECK(pDisableDriver && pGetModes && pEnablePDEV && pCompletePDEV && pDisablePDEV &&
          pEnableSurface && pDisableSurface && pAssertMode && pResetPDEV &&
          pSetPointerShape && pMovePointer && pBitBlt && pCopyBits,
          "all 13 DRVFN pointers must be non-NULL");
    ++scenariosPassed;

    /* Scenario 2: DrvGetModes filtering, byte counts, and stride handling (FM-D05, FM-D06, FM-D07) */
    setup_standard_miniport(4096u);
    {
        G7_ULONG needBytes = pGetModes((G7_HANDLE)&g_mp, 0, NULL);
        CHECK(needBytes == 4u * sizeof(G7_DEVMODEW), "must filter 8 modes down to 4 valid 32bpp modes");
        G7_DEVMODEW dms[4];
        memset(dms, 0xCC, sizeof(dms));
        /* Partial buffer size query: 2.5 DEVMODEWs -> must write exactly 2 */
        G7_ULONG partialBytes = pGetModes((G7_HANDLE)&g_mp, (G7_ULONG)(2u * sizeof(G7_DEVMODEW) + 50u), dms);
        CHECK(partialBytes == 2u * sizeof(G7_DEVMODEW), "partial DrvGetModes byte count wrong");
        CHECK(dms[0].dmPelsWidth == 800 && dms[0].dmPelsHeight == 600 && dms[0].dmBitsPerPel == 32, "mode 0 mismatch");
        CHECK(dms[1].dmPelsWidth == 1024 && dms[1].dmPelsHeight == 768 && dms[1].dmBitsPerPel == 32, "mode 1 mismatch");
        /* Full buffer query */
        G7_ULONG fullBytes = pGetModes((G7_HANDLE)&g_mp, (G7_ULONG)sizeof(dms), dms);
        CHECK(fullBytes == 4u * sizeof(G7_DEVMODEW), "full DrvGetModes byte count wrong");
        CHECK(dms[2].dmPelsWidth == 1728 && dms[2].dmPelsHeight == 1117 && dms[2].dmBitsPerPel == 32, "J516c half mode mismatch");
        CHECK(dms[2].dmSize == sizeof(G7_DEVMODEW) && dms[2].dmSpecVersion == G7_DM_SPECVERSION, "DEVMODEW header wrong");
        CHECK(g_liveAllocs == 0, "DrvGetModes leaked memory");
    }
    ++scenariosPassed;

    /* Scenario 3: DrvEnablePDEV CDS_TEST non-mutating, bad-mode rejection, default 0x0x0, GDIINFO/DEVINFO (FM-D08, FM-D13) */
    {
        G7_DEVMODEW req;
        G7_GDIINFO gdi;
        G7_DEVINFO di;
        G7_HSURF pats[4];
        memset(pats, 0xAA, sizeof(pats));

        /* Unsupported 16bpp must fail */
        memset(&req, 0, sizeof(req));
        req.dmPelsWidth = 640; req.dmPelsHeight = 480; req.dmBitsPerPel = 16;
        CHECK(pEnablePDEV(&req, NULL, 4, pats, sizeof(gdi), (G7_ULONG *)&gdi, sizeof(di), &di,
                          (G7_HDEV)0x1001, NULL, (G7_HANDLE)&g_mp) == NULL,
              "16bpp request must be rejected");
        CHECK(pats[0] == NULL && pats[3] == NULL, "phsurfPatterns must be zeroed");

        /* Unsupported dimensions must fail */
        req.dmPelsWidth = 9999; req.dmPelsHeight = 9999; req.dmBitsPerPel = 32;
        CHECK(pEnablePDEV(&req, NULL, 0, NULL, sizeof(gdi), (G7_ULONG *)&gdi, sizeof(di), &di,
                          (G7_HDEV)0x1001, NULL, (G7_HANDLE)&g_mp) == NULL,
              "unknown resolution must be rejected");

        /* Default 0x0x0 must pick 1024x768 without touching hardware */
        memset(&req, 0, sizeof(req));
        G7_DHPDEV pdevDef = pEnablePDEV(&req, NULL, 0, NULL, sizeof(gdi), (G7_ULONG *)&gdi, sizeof(di), &di,
                                        (G7_HDEV)0x1001, NULL, (G7_HANDLE)&g_mp);
        CHECK(pdevDef != NULL, "default 0x0x0 PDEV failed");
        CHECK(g_mp.modeSetCalls == 0 && g_mp.mapCalls == 0, "DrvEnablePDEV must NEVER touch hardware");
        CHECK(gdi.ulHorzRes == 1024 && gdi.ulVertRes == 768 && gdi.cBitsPixel == 32 && gdi.cPlanes == 1,
              "GDIINFO default mode mismatch");
        CHECK(gdi.ulVersion == G7_GDI_DRIVER_VERSION && gdi.ulTechnology == G7_DT_RASDISPLAY, "GDIINFO header");
        CHECK(gdi.ulHorzSize > 0 && gdi.ulVertSize > 0, "GDIINFO mm size must be positive");
        CHECK(di.flGraphicsCaps == 0 && di.flGraphicsCaps2 == 0, "zero fake AGX/DirectDraw/HW-cursor caps");
        CHECK(di.iDitherFormat == G7_BMF_32BPP && di.hpalDefault != NULL, "DEVINFO palette mismatch");
        pDisablePDEV(pdevDef);
        CHECK(g_liveAllocs == 0 && g_livePalettes == 0, "PDEV leak on CDS_TEST teardown");
    }
    ++scenariosPassed;

    /* Scenario 4: DrvEnableSurface full lifecycle, VideoRamBase unmap, DrvAssertMode, DrvResetPDEV, Software Cursor (FM-D09..FM-D12) */
    {
        G7_DEVMODEW req;
        G7_GDIINFO gdi;
        G7_DEVINFO di;
        memset(&req, 0, sizeof(req));
        req.dmPelsWidth = 1728; req.dmPelsHeight = 1117; req.dmBitsPerPel = 32; req.dmDisplayFrequency = 60;
        G7_DHPDEV dhpdev = pEnablePDEV(&req, NULL, 0, NULL, sizeof(gdi), (G7_ULONG *)&gdi, sizeof(di), &di,
                                       NULL, NULL, (G7_HANDLE)&g_mp);
        CHECK(dhpdev != NULL, "1728x1117 PDEV failed");
        pCompletePDEV(dhpdev, (G7_HDEV)0x2002);

        /* Pre-poison VRAM to confirm DrvEnableSurface clears visible framebuffer to black */
        memset(g_mp.vramBuf + g_mp.fbOffset, 0x5A, 1728u * 1117u * 4u);
        G7_HSURF hsurf = pEnableSurface(dhpdev);
        CHECK(hsurf != NULL, "DrvEnableSurface failed");
        SIM_SURFACE *ss = (SIM_SURFACE *)hsurf;
        CHECK(ss->flHooks == (G7_HOOK_BITBLT | G7_HOOK_COPYBITS), "unexpected hook mask");
        CHECK(ss->associatedHdev == (G7_HDEV)0x2002, "wrong HDEV associated");
        CHECK(px_at(&ss->so, 0, 0) == 0u && px_at(&ss->so, 1727, 1116) == 0u,
              "framebuffer must be cleared to black on enable");

        /* Software cursor delegation (FM-D12) */
        G7_RECTL excl = { 0, 0, 0, 0 };
        CHECK(pSetPointerShape(&ss->so, NULL, NULL, NULL, 0, 0, 100, 100, &excl, 1u) == G7_SPS_DECLINE,
              "DrvSetPointerShape must return SPS_DECLINE");
        pMovePointer(&ss->so, 120, 130, &excl);
        pMovePointer(&ss->so, -1, -1, NULL);

        /* DrvAssertMode disable (with ERROR_NOT_SUPPORTED tolerated) and re-enable (FM-D11) */
        g_mp.resetReturnCode = G7_ERROR_NOT_SUPPORTED;
        CHECK(pAssertMode(dhpdev, G7_FALSE), "DrvAssertMode(FALSE) must tolerate ERROR_NOT_SUPPORTED");
        CHECK(g_mp.resetCalls == 1, "IOCTL_VIDEO_RESET_DEVICE not called");
        CHECK(pAssertMode(dhpdev, G7_TRUE), "DrvAssertMode(TRUE) must restore mode");
        CHECK(g_mp.modeSetCalls == 2, "IOCTL_VIDEO_SET_CURRENT_MODE not re-issued");

        /* DrvResetPDEV */
        CHECK(pResetPDEV(dhpdev, dhpdev), "DrvResetPDEV failed");
        CHECK(!pResetPDEV(NULL, dhpdev), "DrvResetPDEV must reject NULL");

        /* Teardown checks VideoRamBase unmap + zero leaks (FM-D10) */
        pDisableSurface(dhpdev);
        CHECK(g_mp.unmapCalls == 1 && !g_mp.mapped && g_liveSurfaces == 0, "DrvDisableSurface leak");
        pDisablePDEV(dhpdev);
        CHECK(g_liveAllocs == 0 && g_livePalettes == 0, "DrvDisablePDEV leak");
    }
    ++scenariosPassed;

    /* Scenario 5: Partial-failure rollback in DrvEnableSurface & DrvEnablePDEV (FM-D09, FM-D10) */
    {
        G7_DEVMODEW req;
        memset(&req, 0, sizeof(req));
        req.dmPelsWidth = 800; req.dmPelsHeight = 600; req.dmBitsPerPel = 32;

        g_mp.failNextPalette = 1;
        CHECK(pEnablePDEV(&req, NULL, 0, NULL, 0, NULL, 0, NULL, NULL, NULL, (G7_HANDLE)&g_mp) == NULL,
              "palette failure must fail PDEV cleanly");
        CHECK(g_liveAllocs == 0 && g_livePalettes == 0, "palette failure leaked PDEV");

        G7_DHPDEV dhpdev = pEnablePDEV(&req, NULL, 0, NULL, 0, NULL, 0, NULL, (G7_HDEV)0x3003, NULL, (G7_HANDLE)&g_mp);
        CHECK(dhpdev != NULL, "800x600 PDEV failed");

        /* Undersized FrameBufferLength must fail and unmap */
        g_mp.overrideMapLength = 800u * 600u * 4u - 4u;
        CHECK(pEnableSurface(dhpdev) == NULL, "undersized LFB must fail");
        CHECK(!g_mp.mapped && g_liveSurfaces == 0, "undersized LFB must unmap cleanly");
        g_mp.overrideMapLength = 0;

        /* EngCreateBitmap failure must unmap */
        g_mp.failNextBitmap = 1;
        CHECK(pEnableSurface(dhpdev) == NULL, "EngCreateBitmap failure must fail");
        CHECK(!g_mp.mapped && g_liveSurfaces == 0, "EngCreateBitmap failure must unmap cleanly");

        /* EngAssociateSurface failure must delete bitmap and unmap */
        g_mp.failNextAssociate = 1;
        CHECK(pEnableSurface(dhpdev) == NULL, "EngAssociateSurface failure must fail");
        CHECK(!g_mp.mapped && g_liveSurfaces == 0, "EngAssociateSurface failure leaked surface/mapping");

        pDisablePDEV(dhpdev);
        CHECK(g_liveAllocs == 0 && g_livePalettes == 0, "rollback scenario leaked");
    }
    ++scenariosPassed;

    /* Scenario 6: DrvBitBlt solid fills (trivial, DC_RECT, DC_COMPLEX, BLACKNESS, WHITENESS, NOOP, fallback) (FM-D14) */
    {
        const int W = 64, H = 48;
        uint32_t fb[64 * 48];
        G7_SURFOBJ so;
        G7_BRUSHOBJ bo;
        G7_RECTL r;
        SIM_CLIP clip;
        int x, y;

        memset(fb, 0x11, sizeof(fb));
        memset(&so, 0, sizeof(so));
        so.sizlBitmap.cx = W; so.sizlBitmap.cy = H;
        so.pvBits = fb; so.pvScan0 = fb; so.lDelta = W * 4;
        so.iBitmapFormat = G7_BMF_32BPP; so.iType = G7_STYPE_BITMAP;

        /* Trivial PATCOPY with odd left/width to exercise 64-bit alignment prologue/epilogue */
        bo.iSolidColor = 0x00123456u; bo.pvRbrush = NULL; bo.flColorType = 0;
        r.left = 3; r.top = 2; r.right = 40; r.bottom = 20;
        g_engBitBltFallbacks = 0;
        CHECK(pBitBlt(&so, NULL, NULL, NULL, NULL, &r, NULL, NULL, &bo, NULL, G7_ROP4_PATCOPY), "PATCOPY");
        CHECK(g_engBitBltFallbacks == 0, "PATCOPY solid must use fast path");
        for (y = 0; y < H; ++y) {
            for (x = 0; x < W; ++x) {
                uint32_t exp = (x >= 3 && x < 40 && y >= 2 && y < 20) ? 0x00123456u : 0x11111111u;
                CHECK(px_at(&so, x, y) == exp, "PATCOPY pixel mismatch");
            }
        }

        /* DC_RECT clipping + negative/oversized prclTrg clamping */
        memset(&clip, 0, sizeof(clip));
        clip.co.iDComplexity = G7_DC_RECT;
        clip.co.rclBounds.left = 10; clip.co.rclBounds.top = 5;
        clip.co.rclBounds.right = 25; clip.co.rclBounds.bottom = 15;
        r.left = -20; r.top = -10; r.right = 200; r.bottom = 200;
        CHECK(pBitBlt(&so, NULL, NULL, &clip.co, NULL, &r, NULL, NULL, NULL, NULL, G7_ROP4_WHITENESS), "WHITENESS");
        CHECK(g_engBitBltFallbacks == 0, "WHITENESS DC_RECT must use fast path");
        CHECK(px_at(&so, 10, 5) == 0xFFFFFFFFu && px_at(&so, 24, 14) == 0xFFFFFFFFu, "WHITENESS inside clip");
        CHECK(px_at(&so, 9, 5) == 0x00123456u && px_at(&so, 25, 14) == 0x00123456u, "WHITENESS leaked outside clip");

        /* DC_COMPLEX clipping with 3 disjoint rects across multiple CLIPOBJ_bEnum batches */
        memset(&clip, 0, sizeof(clip));
        clip.co.iDComplexity = G7_DC_COMPLEX;
        clip.co.rclBounds.left = 0; clip.co.rclBounds.top = 0; clip.co.rclBounds.right = W; clip.co.rclBounds.bottom = H;
        clip.rectCount = 3;
        clip.rects[0] = (G7_RECTL){ 1, 1, 5, 5 };
        clip.rects[1] = (G7_RECTL){ 20, 10, 30, 12 };
        clip.rects[2] = (G7_RECTL){ 50, 40, 60, 45 };
        r = (G7_RECTL){ 0, 0, W, H };
        CHECK(pBitBlt(&so, NULL, NULL, &clip.co, NULL, &r, NULL, NULL, NULL, NULL, G7_ROP4_BLACKNESS), "BLACKNESS complex");
        CHECK(g_engBitBltFallbacks == 0 && clip.enumBatchCalls >= 2u, "DC_COMPLEX multi-batch fill");
        CHECK(px_at(&so, 2, 2) == 0u && px_at(&so, 25, 11) == 0u && px_at(&so, 55, 42) == 0u, "complex fill pixels");
        CHECK(px_at(&so, 0, 0) == 0x11111111u && px_at(&so, 19, 10) == 0xFFFFFFFFu, "complex fill preserved outside");

        /* Non-solid brush (iSolidColor == 0xFFFFFFFF) MUST fall back to EngBitBlt */
        bo.iSolidColor = 0xFFFFFFFFu;
        CHECK(pBitBlt(&so, NULL, NULL, NULL, NULL, &r, NULL, NULL, &bo, NULL, G7_ROP4_PATCOPY), "pattern fallback");
        CHECK(g_engBitBltFallbacks == 1 && g_lastFallbackRop4 == G7_ROP4_PATCOPY, "pattern brush did not fall back");

        /* Masked blt MUST fall back to EngBitBlt */
        bo.iSolidColor = 0x00FF0000u;
        CHECK(pBitBlt(&so, NULL, &so, NULL, NULL, &r, NULL, NULL, &bo, NULL, G7_ROP4_PATCOPY), "mask fallback");
        CHECK(g_engBitBltFallbacks == 2, "masked blt did not fall back");

        /* Non-trivial ROP4 (SRCINVERT 0x6666) MUST fall back */
        CHECK(pBitBlt(&so, &so, NULL, NULL, NULL, &r, &(G7_POINTL){0, 0}, NULL, NULL, NULL, 0x6666u), "XOR fallback");
        CHECK(g_engBitBltFallbacks == 3 && g_lastFallbackRop4 == 0x6666u, "XOR did not fall back");
    }
    ++scenariosPassed;

    /* Scenario 7: DrvCopyBits & DrvBitBlt(SRCCOPY) — 4-quadrant self-scroll (trivial + DC_COMPLEX) + bottom-up + fallbacks (FM-D15, FM-D16) */
    {
        const int W = 40, H = 32;
        uint32_t fb[40 * 32], ref[40 * 32], srcBuf[40 * 32];
        G7_SURFOBJ so, soSrc, so16;
        int x, y;
        const int dirs[5][2] = { { 5, 4 }, { -5, 4 }, { 5, -4 }, { -5, -4 }, { 7, 0 } };
        int d;

        memset(&so, 0, sizeof(so));
        so.sizlBitmap.cx = W; so.sizlBitmap.cy = H;
        so.pvBits = fb; so.pvScan0 = fb; so.lDelta = W * 4;
        so.iBitmapFormat = G7_BMF_32BPP; so.iType = G7_STYPE_BITMAP;

        for (d = 0; d < 5; ++d) {
            int dx = dirs[d][0], dy = dirs[d][1];
            /* Seed unique pixel value per (x, y) */
            for (y = 0; y < H; ++y) {
                for (x = 0; x < W; ++x) {
                    uint32_t val = (uint32_t)((y << 16) | x | 0x00800000u);
                    fb[y * W + x] = val;
                    ref[y * W + x] = val;
                }
            }
            /* Compute exact reference result on snapshot */
            G7_RECTL dstR = { 8, 6, 30, 24 };
            G7_POINTL srcP = { dstR.left - dx, dstR.top - dy };
            uint32_t snap[40 * 32];
            memcpy(snap, ref, sizeof(snap));

            /* Complex clip region with 4 disjoint rects in 2 bands */
            SIM_CLIP clip;
            memset(&clip, 0, sizeof(clip));
            clip.co.iDComplexity = G7_DC_COMPLEX;
            clip.co.rclBounds = dstR;
            clip.rectCount = 4;
            clip.rects[0] = (G7_RECTL){ 8, 6, 17, 14 };
            clip.rects[1] = (G7_RECTL){ 20, 6, 30, 14 };
            clip.rects[2] = (G7_RECTL){ 8, 16, 17, 24 };
            clip.rects[3] = (G7_RECTL){ 20, 16, 30, 24 };

            for (i = 0; i < (int)clip.rectCount; ++i) {
                for (y = clip.rects[i].top; y < clip.rects[i].bottom; ++y) {
                    for (x = clip.rects[i].left; x < clip.rects[i].right; ++x) {
                        ref[y * W + x] = snap[(y - dy) * W + (x - dx)];
                    }
                }
            }

            g_engCopyBitsFallbacks = 0;
            CHECK(pCopyBits(&so, &so, &clip.co, NULL, &dstR, &srcP), "self-blit complex");
            CHECK(g_engCopyBitsFallbacks == 0, "self-blit must use fast path");
            CHECK(memcmp(fb, ref, sizeof(fb)) == 0, "self-blit overlap corruption detected!");
        }

        /* Cross-surface copy from bottom-up bitmap (negative lDelta) to top-down framebuffer */
        memset(&soSrc, 0, sizeof(soSrc));
        soSrc.sizlBitmap.cx = W; soSrc.sizlBitmap.cy = H;
        soSrc.pvBits = srcBuf;
        soSrc.pvScan0 = &srcBuf[(H - 1) * W]; /* Bottom-up scan0 */
        soSrc.lDelta = -(W * 4);
        soSrc.iBitmapFormat = G7_BMF_32BPP; soSrc.iType = G7_STYPE_BITMAP;
        for (y = 0; y < H; ++y) {
            for (x = 0; x < W; ++x) {
                set_px(&soSrc, x, y, (uint32_t)(0x00AA0000u | (y << 8) | x));
            }
        }
        G7_RECTL rDst = { 2, 3, 20, 18 };
        G7_POINTL pSrc = { 1, 2 };
        g_engBitBltFallbacks = 0;
        CHECK(pBitBlt(&so, &soSrc, NULL, NULL, NULL, &rDst, &pSrc, NULL, NULL, NULL, G7_ROP4_SRCCOPY),
              "bottom-up SRCCOPY");
        CHECK(g_engBitBltFallbacks == 0, "bottom-up 32bpp SRCCOPY must use fast path");
        for (y = 3; y < 18; ++y) {
            for (x = 2; x < 20; ++x) {
                CHECK(px_at(&so, x, y) == px_at(&soSrc, 1 + (x - 2), 2 + (y - 3)), "bottom-up pixel mismatch");
            }
        }

        /* Non-trivial XLATEOBJ MUST fall back to EngCopyBits */
        G7_XLATEOBJ xlo;
        memset(&xlo, 0, sizeof(xlo));
        xlo.flXlate = 0x00000002u; /* XO_TABLE, NOT XO_TRIVIAL */
        g_engCopyBitsFallbacks = 0;
        CHECK(pCopyBits(&so, &soSrc, NULL, &xlo, &rDst, &pSrc), "non-trivial xlate fallback");
        CHECK(g_engCopyBitsFallbacks == 1, "non-trivial xlate did not fall back");

        /* Non-32bpp source MUST fall back */
        so16 = soSrc;
        so16.iBitmapFormat = G7_BMF_16BPP;
        CHECK(pCopyBits(&so, &so16, NULL, NULL, &rDst, &pSrc), "16bpp src fallback");
        CHECK(g_engCopyBitsFallbacks == 2, "16bpp src did not fall back");

        /* Out-of-bounds source rect MUST fall back untouched */
        G7_POINTL oobSrc = { W - 2, H - 2 };
        CHECK(pCopyBits(&so, &soSrc, NULL, NULL, &rDst, &oobSrc), "OOB src fallback");
        CHECK(g_engCopyBitsFallbacks == 3, "OOB src did not fall back");
    }
    ++scenariosPassed;

    /* Scenario 8: VIDEO_MODE_NO_64_BIT_ACCESS propagation & 32-bit fill/copy path (FM-D17) */
    {
        G7_DEVMODEW req;
        G7_GDIINFO gdi;
        G7_DEVINFO di;
        memset(&req, 0, sizeof(req));
        req.dmPelsWidth = 640; req.dmPelsHeight = 480; req.dmBitsPerPel = 32;
        G7_DHPDEV dhpdev = pEnablePDEV(&req, NULL, 0, NULL, sizeof(gdi), (G7_ULONG *)&gdi, sizeof(di), &di,
                                       (G7_HDEV)0x4004, NULL, (G7_HANDLE)&g_mp);
        CHECK(dhpdev != NULL, "640x480 NO_64_BIT_ACCESS PDEV failed");
        CHECK((di.flGraphicsCaps & G7_GCAPS_NO64BITMEMACCESS) != 0u, "GCAPS_NO64BITMEMACCESS missing");
        G7_HSURF hsurf = pEnableSurface(dhpdev);
        CHECK(hsurf != NULL, "NO_64_BIT_ACCESS surface failed");
        SIM_SURFACE *ss = (SIM_SURFACE *)hsurf;
        G7_BRUSHOBJ bo = { 0x00445566u, NULL, 0 };
        G7_RECTL r1 = { 0, 0, 64, 32 };
        G7_RECTL r2 = { 10, 10, 50, 30 };
        G7_POINTL p0 = { 0, 0 };
        CHECK(pBitBlt(&ss->so, NULL, NULL, NULL, NULL, &r1, NULL, NULL, &bo, NULL, G7_ROP4_PATCOPY), "no64 fill");
        CHECK(px_at(&ss->so, 0, 0) == 0x00445566u && px_at(&ss->so, 63, 31) == 0x00445566u, "no64 fill pixels");
        CHECK(pCopyBits(&ss->so, &ss->so, NULL, NULL, &r2, &p0), "no64 copy");
        CHECK(px_at(&ss->so, 49, 29) == 0x00445566u, "no64 copy pixels");
        pDisableSurface(dhpdev);
        pDisablePDEV(dhpdev);
        CHECK(g_liveAllocs == 0 && g_livePalettes == 0 && g_liveSurfaces == 0, "no64 teardown leak");
    }
    ++scenariosPassed;

    pDisableDriver();
    free(g_mp.vramBuf);
    g_mp.vramBuf = NULL;

    if (reportPath != NULL) {
        FILE *fp = fopen(reportPath, "w");
        CHECK(fp != NULL, "failed to open E2E report output");
        fprintf(fp,
                "{\n"
                "  \"component\": \"G7DISP.DLL\",\n"
                "  \"mode\": \"host-emulated-e2e-asan-ubsan\",\n"
                "  \"status\": \"PASS\",\n"
                "  \"scenarios_passed\": %d,\n"
                "  \"leaked_allocs\": %d,\n"
                "  \"leaked_palettes\": %d,\n"
                "  \"leaked_surfaces\": %d\n"
                "}\n",
                scenariosPassed,
                g_liveAllocs,
                g_livePalettes,
                g_liveSurfaces);
        fclose(fp);
    }

    printf("G7DISP HOST E2E PASS: %d scenarios passed, 0 leaks.\n", scenariosPassed);
    return 0;
}
