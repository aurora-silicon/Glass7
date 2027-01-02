/* Glass7 Windows 7 SP1 x64 WDDM 1.1 D3D9 / D3D9Ex user-mode display driver.
 *
 * Implements OpenAdapter, honest D3D9 caps, device/context creation, VidMm and
 * system-memory resources, Clear/ColorFill/Blt/TexBlt/BufBlt, a software
 * fixed-function rasterizer for pre-transformed (POSITIONT/XYZRHW) primitives,
 * and Present via pfnPresentCb -> G7Present.
 *
 * Freestanding PE32+ DLL linking only Win7-guaranteed ntdll.dll heap exports.
 */
#include "umd_kmd.h"

/* Floating-point marker required by MSVC x64 ABI when linking /nodefaultlib. */
int _fltused = 1;

/* Win7-guaranteed ntdll.dll heap imports (resolved from WDK ntdllp.lib). */
#ifndef HEAP_GROWABLE
#define HEAP_GROWABLE 0x00000002u
#endif
#ifndef HEAP_ZERO_MEMORY
#define HEAP_ZERO_MEMORY 0x00000008u
#endif

__declspec(dllimport) PVOID NTAPI RtlCreateHeap(ULONG Flags, PVOID HeapBase,
                                                SIZE_T ReserveSize, SIZE_T CommitSize,
                                                PVOID Lock, PVOID Parameters);
__declspec(dllimport) PVOID NTAPI RtlDestroyHeap(PVOID HeapHandle);
__declspec(dllimport) PVOID NTAPI RtlAllocateHeap(PVOID HeapHandle, ULONG Flags, SIZE_T Size);
__declspec(dllimport) BOOLEAN NTAPI RtlFreeHeap(PVOID HeapHandle, ULONG Flags, PVOID BaseAddress);

#ifdef G7_LAB_PS20
/* Win7 SP1 x64 ntdll.dll native thread-pool and system-info imports (ntdllp.lib).
 * Layout verified against Windows SDK um/winternl.h (x64: 64 bytes, NumberOfProcessors at +56). */
typedef struct {
    BYTE  Reserved1[24];
    PVOID Reserved2[4];
    CCHAR NumberOfProcessors;
} G7_SYSTEM_BASIC_INFORMATION;

_Static_assert(sizeof(G7_SYSTEM_BASIC_INFORMATION) == 64u,
               "Win7 x64 SYSTEM_BASIC_INFORMATION size");
_Static_assert(offsetof(G7_SYSTEM_BASIC_INFORMATION, NumberOfProcessors) == 56u,
               "Win7 x64 SYSTEM_BASIC_INFORMATION.NumberOfProcessors offset");

__declspec(dllimport) LONG NTAPI NtQuerySystemInformation(ULONG SystemInformationClass,
                                                          PVOID SystemInformation,
                                                          ULONG SystemInformationLength,
                                                          PULONG ReturnLength);
__declspec(dllimport) LONG NTAPI TpAllocWork(PTP_WORK *WorkReturn,
                                             PTP_WORK_CALLBACK Callback,
                                             PVOID Context,
                                             PTP_CALLBACK_ENVIRON CallbackEnviron);
__declspec(dllimport) VOID NTAPI TpPostWork(PTP_WORK Work);
__declspec(dllimport) VOID NTAPI TpWaitForWork(PTP_WORK Work, ULONG CancelPendingCallbacks);
__declspec(dllimport) VOID NTAPI TpReleaseWork(PTP_WORK Work);
#endif

static PVOID volatile g7_umd_heap = NULL;

static PVOID umd_get_heap(void) {
    PVOID h = g7_umd_heap;
    if (h)
        return h;
    PVOID created = RtlCreateHeap(HEAP_GROWABLE, NULL, 0u, 0u, NULL, NULL);
    if (!created)
        return NULL;
    PVOID prev = InterlockedCompareExchangePointer((PVOID volatile *)&g7_umd_heap, created, NULL);
    if (prev) {
        (void)RtlDestroyHeap(created);
        return prev;
    }
    return created;
}

static VOID *umd_alloc(SIZE_T bytes) {
    if (bytes == 0u)
        bytes = 1u;
    PVOID h = umd_get_heap();
    if (!h)
        return NULL;
    return RtlAllocateHeap(h, HEAP_ZERO_MEMORY, bytes);
}

static VOID umd_free(VOID *ptr) {
    if (!ptr)
        return;
    PVOID h = g7_umd_heap;
    if (h)
        (void)RtlFreeHeap(h, 0u, ptr);
}

typedef UINT64 __attribute__((aligned(1))) g7_u64_unaligned;

static VOID umd_zero(VOID *dst, SIZE_T bytes) {
    if (!bytes)
        return;
    UINT8 *d = (UINT8 *)dst;
    SIZE_T q = bytes >> 3;
    SIZE_T r = bytes & 7u;
    UINT64 z = 0ull;
    if (q)
        __asm__ volatile("rep stosq" : "+D"(d), "+c"(q) : "a"(z) : "memory");
    if (r)
        __asm__ volatile("rep stosb" : "+D"(d), "+c"(r) : "a"(z) : "memory");
}

static VOID umd_copy(VOID *dst, const VOID *src, SIZE_T bytes) {
    if (!bytes || dst == src)
        return;
    UINT8 *d = (UINT8 *)dst;
    const UINT8 *s = (const UINT8 *)src;
    SIZE_T q = bytes >> 3;
    SIZE_T r = bytes & 7u;
    if (q)
        __asm__ volatile("rep movsq" : "+D"(d), "+S"(s), "+c"(q) :: "memory");
    if (r)
        __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(r) :: "memory");
}

static VOID umd_move(VOID *dst, const VOID *src, SIZE_T bytes) {
    UINT8 *d = (UINT8 *)dst;
    const UINT8 *s = (const UINT8 *)src;
    if (d == s || bytes == 0u)
        return;
    if (d < s || d >= s + bytes) {
        umd_copy(dst, src, bytes);
    } else {
        d += bytes;
        s += bytes;
        while (bytes >= 8u) {
            d -= 8u;
            s -= 8u;
            *(g7_u64_unaligned *)d = *(const g7_u64_unaligned *)s;
            bytes -= 8u;
            __asm__ volatile("" ::: "memory");
        }
        while (bytes--) {
            *--d = *--s;
            __asm__ volatile("" ::: "memory");
        }
    }
}

/* Provide freestanding compiler-emitted memory intrinsics if referenced under -O2. */
void *memset(void *dst, int val, size_t n) {
    if (!n)
        return dst;
    UINT8 *d = (UINT8 *)dst;
    UINT64 fill = (UINT8)val;
    fill *= 0x0101010101010101ULL;
    SIZE_T q = n >> 3;
    SIZE_T r = n & 7u;
    if (q)
        __asm__ volatile("rep stosq" : "+D"(d), "+c"(q) : "a"(fill) : "memory");
    if (r)
        __asm__ volatile("rep stosb" : "+D"(d), "+c"(r) : "a"(fill) : "memory");
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    umd_copy(dst, src, n);
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    umd_move(dst, src, n);
    return dst;
}

#include "umd_caps.inc"
#ifdef G7_LAB_PS20
#include "umd_ps.inc"
#include "umd_sm2.inc"
#include "umd_depth.inc"
#endif
#include "umd_resource.inc"
#ifdef G7_LAB_PS20
#define G7_UMD_RENDER3D_CORE
#include "umd_render3d.inc"
#endif
#include "umd_raster.inc"

/* ---- Honest error-returning stubs for unsupported D3D9 / DXVA / Overlay / Crypto DDIs ---- */

static HRESULT APIENTRY G7UmdUnsupUpdateWInfo(HANDLE h, CONST D3DDDIARG_WINFO *a) {
    (void)h; (void)a;
#ifdef G7_LAB_PS20
    return S_OK;
#else
    return D3DDDIERR_NOTAVAILABLE;
#endif
}
#ifndef G7_LAB_PS20
static HRESULT APIENTRY G7UmdUnsupSetPixelShaderConstI(HANDLE h, CONST D3DDDIARG_SETPIXELSHADERCONSTI *a, CONST INT *b) {
    (void)h; (void)a; (void)b; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupSetPixelShaderConstB(HANDLE h, CONST D3DDDIARG_SETPIXELSHADERCONSTB *a, CONST BOOL *b) {
    (void)h; (void)a; (void)b; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupCreateVertexShaderFunc(HANDLE h, D3DDDIARG_CREATEVERTEXSHADERFUNC *a, CONST UINT *b) {
    (void)h; (void)a; (void)b; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDeleteVertexShaderFunc(HANDLE h, HANDLE a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupSetVertexShaderConst(HANDLE h, CONST D3DDDIARG_SETVERTEXSHADERCONST *a, CONST VOID *b) {
    (void)h; (void)a; (void)b; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupSetVertexShaderConstI(HANDLE h, CONST D3DDDIARG_SETVERTEXSHADERCONSTI *a, CONST INT *b) {
    (void)h; (void)a; (void)b; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupSetVertexShaderConstB(HANDLE h, CONST D3DDDIARG_SETVERTEXSHADERCONSTB *a, CONST BOOL *b) {
    (void)h; (void)a; (void)b; return D3DDDIERR_NOTAVAILABLE;
}
#endif
static HRESULT APIENTRY G7UmdUnsupDrawRectPatch(HANDLE h, CONST D3DDDIARG_DRAWRECTPATCH *a, CONST D3DDDIRECTPATCH_INFO *b, CONST FLOAT *c) {
    (void)h; (void)a; (void)b; (void)c; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDrawTriPatch(HANDLE h, CONST D3DDDIARG_DRAWTRIPATCH *a, CONST D3DDDITRIPATCH_INFO *b, CONST FLOAT *c) {
    (void)h; (void)a; (void)b; (void)c; return D3DDDIERR_NOTAVAILABLE;
}
#ifndef G7_LAB_PS20
static HRESULT APIENTRY G7UmdUnsupVolBlt(HANDLE h, CONST D3DDDIARG_VOLUMEBLT *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
#endif
static HRESULT APIENTRY G7UmdUnsupUpdatePalette(HANDLE h, CONST D3DDDIARG_UPDATEPALETTE *a, CONST PALETTEENTRY *b) {
    (void)h; (void)a; (void)b; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupSetPalette(HANDLE h, CONST D3DDDIARG_SETPALETTE *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
#ifndef G7_LAB_PS20
static HRESULT APIENTRY G7UmdUnsupMultiplyTransform(HANDLE h, CONST D3DDDIARG_MULTIPLYTRANSFORM *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupSetTransform(HANDLE h, CONST D3DDDIARG_SETTRANSFORM *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupSetMaterial(HANDLE h, CONST D3DDDIARG_SETMATERIAL *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
#endif
static HRESULT APIENTRY G7UmdUnsupSetLight(HANDLE h, CONST D3DDDIARG_SETLIGHT *a, CONST D3DDDI_LIGHT *b) {
    (void)h; (void)a; (void)b; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupCreateLight(HANDLE h, CONST D3DDDIARG_CREATELIGHT *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDestroyLight(HANDLE h, CONST D3DDDIARG_DESTROYLIGHT *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupSetClipPlane(HANDLE h, CONST D3DDDIARG_SETCLIPPLANE *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupGetInfo(HANDLE h, UINT id, VOID *buf, UINT sz) {
    (void)h; (void)id; (void)buf; (void)sz; return S_FALSE;
}
static HRESULT APIENTRY G7UmdUnsupSetConvolutionKernelMono(HANDLE h, CONST D3DDDIARG_SETCONVOLUTIONKERNELMONO *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupComposeRects(HANDLE h, CONST D3DDDIARG_COMPOSERECTS *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
#ifndef G7_LAB_PS20
static HRESULT APIENTRY G7UmdUnsupDepthFill(HANDLE h, CONST D3DDDIARG_DEPTHFILL *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
#endif
static HRESULT APIENTRY G7UmdUnsupGenerateMipSubLevels(HANDLE h, CONST D3DDDIARG_GENERATEMIPSUBLEVELS *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupCreateDecodeDevice(HANDLE h, D3DDDIARG_CREATEDECODEDEVICE *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDestroyDecodeDevice(HANDLE h, HANDLE a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupSetDecodeRenderTarget(HANDLE h, CONST D3DDDIARG_SETDECODERENDERTARGET *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDecodeBeginFrame(HANDLE h, D3DDDIARG_DECODEBEGINFRAME *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDecodeEndFrame(HANDLE h, D3DDDIARG_DECODEENDFRAME *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDecodeExecute(HANDLE h, CONST D3DDDIARG_DECODEEXECUTE *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDecodeExtensionExecute(HANDLE h, CONST D3DDDIARG_DECODEEXTENSIONEXECUTE *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupCreateVideoProcessDevice(HANDLE h, D3DDDIARG_CREATEVIDEOPROCESSDEVICE *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDestroyVideoProcessDevice(HANDLE h, HANDLE a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupVideoProcessBeginFrame(HANDLE h, HANDLE a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupVideoProcessEndFrame(HANDLE h, D3DDDIARG_VIDEOPROCESSENDFRAME *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupSetVideoProcessRenderTarget(HANDLE h, CONST D3DDDIARG_SETVIDEOPROCESSRENDERTARGET *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupVideoProcessBlt(HANDLE h, CONST D3DDDIARG_VIDEOPROCESSBLT *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupCreateExtensionDevice(HANDLE h, D3DDDIARG_CREATEEXTENSIONDEVICE *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDestroyExtensionDevice(HANDLE h, HANDLE a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupExtensionExecute(HANDLE h, CONST D3DDDIARG_EXTENSIONEXECUTE *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupCreateOverlay(HANDLE h, D3DDDIARG_CREATEOVERLAY *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDOVERLAY;
}
static HRESULT APIENTRY G7UmdUnsupUpdateOverlay(HANDLE h, CONST D3DDDIARG_UPDATEOVERLAY *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDOVERLAY;
}
static HRESULT APIENTRY G7UmdUnsupFlipOverlay(HANDLE h, CONST D3DDDIARG_FLIPOVERLAY *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDOVERLAY;
}
static HRESULT APIENTRY G7UmdUnsupGetOverlayColorControls(HANDLE h, D3DDDIARG_GETOVERLAYCOLORCONTROLS *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDOVERLAY;
}
static HRESULT APIENTRY G7UmdUnsupSetOverlayColorControls(HANDLE h, CONST D3DDDIARG_SETOVERLAYCOLORCONTROLS *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDOVERLAY;
}
static HRESULT APIENTRY G7UmdUnsupDestroyOverlay(HANDLE h, CONST D3DDDIARG_DESTROYOVERLAY *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDOVERLAY;
}
static HRESULT APIENTRY G7UmdUnsupGetCaptureAllocationHandle(HANDLE h, D3DDDIARG_GETCAPTUREALLOCATIONHANDLE *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupCaptureToSysMem(HANDLE h, CONST D3DDDIARG_CAPTURETOSYSMEM *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDxvaHdCreateVP(HANDLE h, D3DDDIARG_DXVAHD_CREATEVIDEOPROCESSOR *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDxvaHdSetBltState(HANDLE h, CONST D3DDDIARG_DXVAHD_SETVIDEOPROCESSBLTSTATE *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDxvaHdGetBltStatePriv(HANDLE h, D3DDDIARG_DXVAHD_GETVIDEOPROCESSBLTSTATEPRIVATE *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDxvaHdSetStreamState(HANDLE h, CONST D3DDDIARG_DXVAHD_SETVIDEOPROCESSSTREAMSTATE *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDxvaHdGetStreamStatePriv(HANDLE h, D3DDDIARG_DXVAHD_GETVIDEOPROCESSSTREAMSTATEPRIVATE *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDxvaHdBlt(HANDLE h, CONST D3DDDIARG_DXVAHD_VIDEOPROCESSBLTHD *a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupDxvaHdDestroyVP(HANDLE h, HANDLE a) {
    (void)h; (void)a; return D3DDDIERR_NOTAVAILABLE;
}
static HRESULT APIENTRY G7UmdUnsupCreateAuthChannel(HANDLE h, D3DDDIARG_CREATEAUTHENTICATEDCHANNEL *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDCRYPTO;
}
static HRESULT APIENTRY G7UmdUnsupAuthKeyExchange(HANDLE h, D3DDDIARG_AUTHENTICATEDCHANNELKEYEXCHANGE *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDCRYPTO;
}
static HRESULT APIENTRY G7UmdUnsupQueryAuthChannel(HANDLE h, CONST D3DDDIARG_QUERYAUTHENTICATEDCHANNEL *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDCRYPTO;
}
static HRESULT APIENTRY G7UmdUnsupConfigAuthChannel(HANDLE h, CONST D3DDDIARG_CONFIGUREAUTHENTICATEDCHANNEL *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDCRYPTO;
}
static HRESULT APIENTRY G7UmdUnsupDestroyAuthChannel(HANDLE h, CONST D3DDDIARG_DESTROYAUTHENTICATEDCHANNEL *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDCRYPTO;
}
static HRESULT APIENTRY G7UmdUnsupCreateCrypto(HANDLE h, D3DDDIARG_CREATECRYPTOSESSION *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDCRYPTO;
}
static HRESULT APIENTRY G7UmdUnsupCryptoKeyExchange(HANDLE h, D3DDDIARG_CRYPTOSESSIONKEYEXCHANGE *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDCRYPTO;
}
static HRESULT APIENTRY G7UmdUnsupDestroyCrypto(HANDLE h, CONST D3DDDIARG_DESTROYCRYPTOSESSION *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDCRYPTO;
}
static HRESULT APIENTRY G7UmdUnsupEncryptionBlt(HANDLE h, CONST D3DDDIARG_ENCRYPTIONBLT *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDCRYPTO;
}
static HRESULT APIENTRY G7UmdUnsupStartKeyRefresh(HANDLE h, CONST D3DDDIARG_STARTSESSIONKEYREFRESH *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDCRYPTO;
}
static HRESULT APIENTRY G7UmdUnsupFinishKeyRefresh(HANDLE h, CONST D3DDDIARG_FINISHSESSIONKEYREFRESH *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDCRYPTO;
}
static HRESULT APIENTRY G7UmdUnsupGetEncBltKey(HANDLE h, CONST D3DDDIARG_GETENCRYPTIONBLTKEY *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDCRYPTO;
}
static HRESULT APIENTRY G7UmdUnsupDecryptionBlt(HANDLE h, CONST D3DDDIARG_DECRYPTIONBLT *a) {
    (void)h; (void)a; return D3DDDIERR_UNSUPPORTEDCRYPTO;
}

/* ---- Device and Adapter Lifecycle ---- */

static HRESULT APIENTRY G7UmdDestroyDevice(HANDLE hDevice) {
    G7_DEVICE *dev = umd_get_device(hDevice);
    if (!dev)
        return E_INVALIDARG;

#ifdef G7_LAB_PS20
    if (dev->tp_work) {
        TpWaitForWork(dev->tp_work, TRUE);
        TpReleaseWork(dev->tp_work);
        dev->tp_work = NULL;
    }
    dev->active_affine_job = NULL;
#endif

    while (dev->resources)
        (void)G7UmdDestroyResource(hDevice, (HANDLE)dev->resources);
    while (dev->shaders)
        (void)G7UmdDeletePixelShader(hDevice, (HANDLE)dev->shaders);
#ifdef G7_LAB_PS20
    while (dev->vshaders)
        (void)G7UmdDeleteVertexShaderFunc(hDevice, (HANDLE)dev->vshaders);
#endif
    while (dev->vdecls)
        (void)G7UmdDeleteVertexShaderDecl(hDevice, (HANDLE)dev->vdecls);
    while (dev->queries)
        (void)G7UmdDestroyQuery(hDevice, (HANDLE)dev->queries);
    while (dev->stateblocks) {
        G7_STATEBLOCK *sb = dev->stateblocks;
        dev->stateblocks = sb->next;
        sb->magic = 0u;
        umd_free(sb);
    }

#ifdef G7_LAB_PS20
    (void)umd_flush_gpu(dev);
    umd_r3d_destroy_device(dev);
    if (dev->accel2d_work) {
        umd_free(dev->accel2d_work);
        dev->accel2d_work = NULL;
    }
#endif

    if (dev->hContext && dev->cb.pfnDestroyContextCb) {
        D3DDDICB_DESTROYCONTEXT dc;
        umd_zero(&dc, sizeof(dc));
        dc.hContext = dev->hContext;
        (void)dev->cb.pfnDestroyContextCb(dev->hRTDevice, &dc);
        dev->hContext = NULL;
    }

    dev->magic = 0u;
    umd_free(dev);
    return S_OK;
}

static HRESULT APIENTRY G7UmdCreateDevice(HANDLE hAdapter, D3DDDIARG_CREATEDEVICE *pCreateData) {
    G7_ADAPTER *ad = umd_get_adapter(hAdapter);
    if (!ad || !pCreateData || !pCreateData->pCallbacks || !pCreateData->pDeviceFuncs)
        return E_INVALIDARG;
    if (pCreateData->Interface != 9u)
        return D3DDDIERR_NOTAVAILABLE;

    G7_DEVICE *dev = (G7_DEVICE *)umd_alloc(sizeof(*dev));
    if (!dev)
        return E_OUTOFMEMORY;

    dev->magic = G7_MAGIC_DEVICE;
    dev->adapter = ad;
    dev->hRTDevice = pCreateData->hDevice;
    dev->cb = *pCreateData->pCallbacks;
    g7_umd_init_state(&dev->state);

    /* Create the single WDDM 1.1 node-0 kernel context required by G7CreateContext/pfnPresentCb. */
    if (!dev->cb.pfnCreateContextCb || !dev->cb.pfnDestroyContextCb ||
        !dev->cb.pfnAllocateCb || !dev->cb.pfnDeallocateCb ||
        !dev->cb.pfnLockCb || !dev->cb.pfnUnlockCb || !dev->cb.pfnPresentCb
#ifdef G7_LAB_PS20
        || !dev->cb.pfnRenderCb
#endif
    ) {
        dev->magic = 0u;
        umd_free(dev);
        return E_INVALIDARG;
    }

    D3DDDICB_CREATECONTEXT cc;
    umd_zero(&cc, sizeof(cc));
    cc.NodeOrdinal = 0u;
    cc.EngineAffinity = 1u;
    cc.Flags.Value = 0u;

    HRESULT hr = dev->cb.pfnCreateContextCb(dev->hRTDevice, &cc);
    if (FAILED(hr)) {
        dev->magic = 0u;
        umd_free(dev);
        return hr;
    }
    dev->hContext = cc.hContext;
#ifdef G7_LAB_PS20
    dev->cmd_buf = cc.pCommandBuffer;
    dev->cmd_buf_size = cc.CommandBufferSize;
    dev->alloc_list = cc.pAllocationList;
    dev->alloc_list_size = cc.AllocationListSize;
    dev->patch_list = cc.pPatchLocationList;
    dev->patch_list_size = cc.PatchLocationListSize;

    dev->cpu_count = 1u;
    {
        G7_SYSTEM_BASIC_INFORMATION sbi;
        umd_zero(&sbi, sizeof(sbi));
        if (NtQuerySystemInformation(0u, &sbi, (ULONG)sizeof(sbi), NULL) >= 0) {
            UINT ncpu = (UINT)(UCHAR)sbi.NumberOfProcessors;
            if (ncpu > 16u)
                ncpu = 16u;
            if (ncpu >= 1u)
                dev->cpu_count = ncpu;
        }
        if (dev->cpu_count > 1u) {
            PTP_WORK work = NULL;
            if (TpAllocWork(&work, umd_raster_tp_cb, dev, NULL) >= 0 && work != NULL)
                dev->tp_work = work;
        }
    }

    dev->accel2d_caps = 0u;
    umd_accel2d_query_caps(dev);
    if (dev->accel2d_caps != 0u) {
        dev->accel2d_work = umd_alloc(sizeof(G7_ACCEL2D_WORK));
        if (!dev->accel2d_work)
            dev->accel2d_caps = 0u;
    }
    umd_r3d_init_device(dev);
#endif

    BOOLEAN is_win7_rt = (ad->runtime_ver >= D3D_UMD_INTERFACE_VERSION_WIN7) ? TRUE : FALSE;
    D3DDDI_DEVICEFUNCS *f = pCreateData->pDeviceFuncs;
    umd_zero(f, is_win7_rt ? sizeof(*f) : G7_VISTA_DEVICEFUNCS_SIZE);

    f->pfnSetRenderState = G7UmdSetRenderState;
    f->pfnUpdateWInfo = G7UmdUnsupUpdateWInfo;
    f->pfnValidateDevice = G7UmdValidateDevice;
    f->pfnSetTextureStageState = G7UmdSetTextureStageState;
    f->pfnSetTexture = G7UmdSetTexture;
    f->pfnSetPixelShader = G7UmdSetPixelShader;
    f->pfnSetPixelShaderConst = G7UmdSetPixelShaderConst;
    f->pfnSetStreamSourceUm = G7UmdSetStreamSourceUm;
    f->pfnSetIndices = G7UmdSetIndices;
    f->pfnSetIndicesUm = G7UmdSetIndicesUm;
    f->pfnDrawPrimitive = G7UmdDrawPrimitive;
    f->pfnDrawIndexedPrimitive = G7UmdDrawIndexedPrimitive;
    f->pfnDrawRectPatch = G7UmdUnsupDrawRectPatch;
    f->pfnDrawTriPatch = G7UmdUnsupDrawTriPatch;
    f->pfnDrawPrimitive2 = G7UmdDrawPrimitive2;
    f->pfnDrawIndexedPrimitive2 = G7UmdDrawIndexedPrimitive2;
#ifdef G7_LAB_PS20
    f->pfnVolBlt = G7UmdVolBlt;
#else
    f->pfnVolBlt = G7UmdUnsupVolBlt;
#endif
    f->pfnBufBlt = G7UmdBufBlt;
    f->pfnTexBlt = G7UmdTexBlt;
    f->pfnStateSet = G7UmdStateSet;
    f->pfnSetPriority = G7UmdSetPriority;
    f->pfnClear = G7UmdClear;
    f->pfnUpdatePalette = G7UmdUnsupUpdatePalette;
    f->pfnSetPalette = G7UmdUnsupSetPalette;
#ifdef G7_LAB_PS20
    f->pfnSetVertexShaderConst = G7UmdSetVertexShaderConst;
    f->pfnMultiplyTransform = G7UmdMultiplyTransform;
    f->pfnSetTransform = G7UmdSetTransform;
    f->pfnSetViewport = G7UmdSetViewport;
    f->pfnSetZRange = G7UmdSetZRange;
    f->pfnSetMaterial = G7UmdSetMaterial;
#else
    f->pfnSetVertexShaderConst = G7UmdUnsupSetVertexShaderConst;
    f->pfnMultiplyTransform = G7UmdUnsupMultiplyTransform;
    f->pfnSetTransform = G7UmdUnsupSetTransform;
    f->pfnSetViewport = G7UmdSetViewport;
    f->pfnSetZRange = G7UmdSetZRange;
    f->pfnSetMaterial = G7UmdUnsupSetMaterial;
#endif
    f->pfnSetLight = G7UmdUnsupSetLight;
    f->pfnCreateLight = G7UmdUnsupCreateLight;
    f->pfnDestroyLight = G7UmdUnsupDestroyLight;
    f->pfnSetClipPlane = G7UmdUnsupSetClipPlane;
    f->pfnGetInfo = G7UmdUnsupGetInfo;
    f->pfnLock = G7UmdLock;
    f->pfnUnlock = G7UmdUnlock;
    f->pfnCreateResource = G7UmdCreateResource;
    f->pfnDestroyResource = G7UmdDestroyResource;
    f->pfnSetDisplayMode = G7UmdSetDisplayMode;
    f->pfnPresent = G7UmdPresent;
    f->pfnFlush = G7UmdFlush;
#ifdef G7_LAB_PS20
    f->pfnCreateVertexShaderFunc = G7UmdCreateVertexShaderFunc;
    f->pfnDeleteVertexShaderFunc = G7UmdDeleteVertexShaderFunc;
#else
    f->pfnCreateVertexShaderFunc = G7UmdUnsupCreateVertexShaderFunc;
    f->pfnDeleteVertexShaderFunc = G7UmdUnsupDeleteVertexShaderFunc;
#endif
    f->pfnSetVertexShaderFunc = G7UmdSetVertexShaderFunc;
    f->pfnCreateVertexShaderDecl = G7UmdCreateVertexShaderDecl;
    f->pfnDeleteVertexShaderDecl = G7UmdDeleteVertexShaderDecl;
    f->pfnSetVertexShaderDecl = G7UmdSetVertexShaderDecl;
#ifdef G7_LAB_PS20
    f->pfnSetVertexShaderConstI = G7UmdSetVertexShaderConstI;
    f->pfnSetVertexShaderConstB = G7UmdSetVertexShaderConstB;
#else
    f->pfnSetVertexShaderConstI = G7UmdUnsupSetVertexShaderConstI;
    f->pfnSetVertexShaderConstB = G7UmdUnsupSetVertexShaderConstB;
#endif
    f->pfnSetScissorRect = G7UmdSetScissorRect;
    f->pfnSetStreamSource = G7UmdSetStreamSource;
    f->pfnSetStreamSourceFreq = G7UmdSetStreamSourceFreq;
    f->pfnSetConvolutionKernelMono = G7UmdUnsupSetConvolutionKernelMono;
    f->pfnComposeRects = G7UmdUnsupComposeRects;
    f->pfnBlt = G7UmdBlt;
    f->pfnColorFill = G7UmdColorFill;
#ifdef G7_LAB_PS20
    f->pfnDepthFill = G7UmdDepthFill;
#else
    f->pfnDepthFill = G7UmdUnsupDepthFill;
#endif
    f->pfnCreateQuery = G7UmdCreateQuery;
    f->pfnDestroyQuery = G7UmdDestroyQuery;
    f->pfnIssueQuery = G7UmdIssueQuery;
    f->pfnGetQueryData = G7UmdGetQueryData;
    f->pfnSetRenderTarget = G7UmdSetRenderTarget;
    f->pfnSetDepthStencil = G7UmdSetDepthStencil;
    f->pfnGenerateMipSubLevels = G7UmdUnsupGenerateMipSubLevels;
#ifdef G7_LAB_PS20
    f->pfnSetPixelShaderConstI = G7UmdSetPixelShaderConstI;
    f->pfnSetPixelShaderConstB = G7UmdSetPixelShaderConstB;
#else
    f->pfnSetPixelShaderConstI = G7UmdUnsupSetPixelShaderConstI;
    f->pfnSetPixelShaderConstB = G7UmdUnsupSetPixelShaderConstB;
#endif
    f->pfnCreatePixelShader = G7UmdCreatePixelShader;
    f->pfnDeletePixelShader = G7UmdDeletePixelShader;
    f->pfnCreateDecodeDevice = G7UmdUnsupCreateDecodeDevice;
    f->pfnDestroyDecodeDevice = G7UmdUnsupDestroyDecodeDevice;
    f->pfnSetDecodeRenderTarget = G7UmdUnsupSetDecodeRenderTarget;
    f->pfnDecodeBeginFrame = G7UmdUnsupDecodeBeginFrame;
    f->pfnDecodeEndFrame = G7UmdUnsupDecodeEndFrame;
    f->pfnDecodeExecute = G7UmdUnsupDecodeExecute;
    f->pfnDecodeExtensionExecute = G7UmdUnsupDecodeExtensionExecute;
    f->pfnCreateVideoProcessDevice = G7UmdUnsupCreateVideoProcessDevice;
    f->pfnDestroyVideoProcessDevice = G7UmdUnsupDestroyVideoProcessDevice;
    f->pfnVideoProcessBeginFrame = G7UmdUnsupVideoProcessBeginFrame;
    f->pfnVideoProcessEndFrame = G7UmdUnsupVideoProcessEndFrame;
    f->pfnSetVideoProcessRenderTarget = G7UmdUnsupSetVideoProcessRenderTarget;
    f->pfnVideoProcessBlt = G7UmdUnsupVideoProcessBlt;
    f->pfnCreateExtensionDevice = G7UmdUnsupCreateExtensionDevice;
    f->pfnDestroyExtensionDevice = G7UmdUnsupDestroyExtensionDevice;
    f->pfnExtensionExecute = G7UmdUnsupExtensionExecute;
    f->pfnCreateOverlay = G7UmdUnsupCreateOverlay;
    f->pfnUpdateOverlay = G7UmdUnsupUpdateOverlay;
    f->pfnFlipOverlay = G7UmdUnsupFlipOverlay;
    f->pfnGetOverlayColorControls = G7UmdUnsupGetOverlayColorControls;
    f->pfnSetOverlayColorControls = G7UmdUnsupSetOverlayColorControls;
    f->pfnDestroyOverlay = G7UmdUnsupDestroyOverlay;
    f->pfnDestroyDevice = G7UmdDestroyDevice;
    f->pfnQueryResourceResidency = G7UmdQueryResourceResidency;
    f->pfnOpenResource = G7UmdOpenResource;
    f->pfnGetCaptureAllocationHandle = G7UmdUnsupGetCaptureAllocationHandle;
    f->pfnCaptureToSysMem = G7UmdUnsupCaptureToSysMem;

    /* Documented optional async-lock triplet: leave NULL so d3d9.dll uses synchronous Lock/Unlock. */
    f->pfnLockAsync = NULL;
    f->pfnUnlockAsync = NULL;
    f->pfnRename = NULL;

    /* Win7 WDDM 1.1 additions (must never be written on Vista 792-byte tables). */
    if (is_win7_rt) {
        f->pfnCreateVideoProcessor = G7UmdUnsupDxvaHdCreateVP;
        f->pfnSetVideoProcessBltState = G7UmdUnsupDxvaHdSetBltState;
        f->pfnGetVideoProcessBltStatePrivate = G7UmdUnsupDxvaHdGetBltStatePriv;
        f->pfnSetVideoProcessStreamState = G7UmdUnsupDxvaHdSetStreamState;
        f->pfnGetVideoProcessStreamStatePrivate = G7UmdUnsupDxvaHdGetStreamStatePriv;
        f->pfnVideoProcessBltHD = G7UmdUnsupDxvaHdBlt;
        f->pfnDestroyVideoProcessor = G7UmdUnsupDxvaHdDestroyVP;
        f->pfnCreateAuthenticatedChannel = G7UmdUnsupCreateAuthChannel;
        f->pfnAuthenticatedChannelKeyExchange = G7UmdUnsupAuthKeyExchange;
        f->pfnQueryAuthenticatedChannel = G7UmdUnsupQueryAuthChannel;
        f->pfnConfigureAuthenticatedChannel = G7UmdUnsupConfigAuthChannel;
        f->pfnDestroyAuthenticatedChannel = G7UmdUnsupDestroyAuthChannel;
        f->pfnCreateCryptoSession = G7UmdUnsupCreateCrypto;
        f->pfnCryptoSessionKeyExchange = G7UmdUnsupCryptoKeyExchange;
        f->pfnDestroyCryptoSession = G7UmdUnsupDestroyCrypto;
        f->pfnEncryptionBlt = G7UmdUnsupEncryptionBlt;
        f->pfnGetPitch = G7UmdGetPitch;
        f->pfnStartSessionKeyRefresh = G7UmdUnsupStartKeyRefresh;
        f->pfnFinishSessionKeyRefresh = G7UmdUnsupFinishKeyRefresh;
        f->pfnGetEncryptionBltKey = G7UmdUnsupGetEncBltKey;
        f->pfnDecryptionBlt = G7UmdUnsupDecryptionBlt;
        f->pfnResolveSharedResource = G7UmdResolveSharedResource;
    }

    pCreateData->hDevice = (HANDLE)dev;
    return S_OK;
}

static HRESULT APIENTRY G7UmdCloseAdapter(HANDLE hAdapter) {
    G7_ADAPTER *ad = umd_get_adapter(hAdapter);
    if (!ad)
        return E_INVALIDARG;
    ad->magic = 0u;
    umd_free(ad);
    return S_OK;
}

__declspec(dllexport) HRESULT APIENTRY OpenAdapter(D3DDDIARG_OPENADAPTER *pOpenData) {
    if (!pOpenData || !pOpenData->pAdapterCallbacks || !pOpenData->pAdapterFuncs)
        return E_INVALIDARG;
    if (pOpenData->Interface != 9u)
        return D3DDDIERR_NOTAVAILABLE;

    G7_ADAPTER *ad = (G7_ADAPTER *)umd_alloc(sizeof(*ad));
    if (!ad)
        return E_OUTOFMEMORY;

    ad->magic = G7_MAGIC_ADAPTER;
    ad->hRTAdapter = pOpenData->hAdapter;
    ad->interface_ver = pOpenData->Interface;
    ad->runtime_ver = pOpenData->Version;
    ad->cb = *pOpenData->pAdapterCallbacks;
#ifdef G7_LAB_PS20
    umd_r3d_query_adapter(ad);
#endif

    pOpenData->pAdapterFuncs->pfnGetCaps = G7UmdGetCaps;
    pOpenData->pAdapterFuncs->pfnCreateDevice = G7UmdCreateDevice;
    pOpenData->pAdapterFuncs->pfnCloseAdapter = G7UmdCloseAdapter;
    pOpenData->DriverVersion = (pOpenData->Version >= D3D_UMD_INTERFACE_VERSION_WIN7)
                                   ? D3D_UMD_INTERFACE_VERSION_WIN7
                                   : D3D_UMD_INTERFACE_VERSION_VISTA;
    pOpenData->hAdapter = (HANDLE)ad;
    return S_OK;
}

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID reserved) {
    (void)hInst;
    if (reason == DLL_PROCESS_ATTACH) {
        return umd_get_heap() != NULL ? TRUE : FALSE;
    }
    if (reason == DLL_PROCESS_DETACH && !reserved) {
        PVOID h = InterlockedExchangePointer((PVOID volatile *)&g7_umd_heap, NULL);
        if (h)
            (void)RtlDestroyHeap(h);
    }
    return TRUE;
}
