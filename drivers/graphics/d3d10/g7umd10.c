/* SPDX-License-Identifier: MIT
 * Glass7 Windows 7 SP1 x64 WDDM 1.1 Direct3D 10 / 10.1 / 11 & DXGI User-Mode Display Driver.
 *
 * Exports:
 *   - OpenAdapter10   (D3D10 / D3D10.1 adapter entrypoint)
 *   - OpenAdapter10_2 (Win7 D3D10 / D3D10.1 / D3D11 adapter entrypoint)
 *
 * Freestanding PE32+ DLL linking strictly against Win7-guaranteed ntdll.dll
 * (WDK ntdllp.lib), compatible with Glass7 g7w11.sys KMD and Render3D v2 / Accel2D.
 */
#include <stddef.h>
#include <stdint.h>
#include <windows.h>

typedef LONG NTSTATUS;
#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (((NTSTATUS)(Status)) >= 0)
#endif

#include <d3d10umddi.h>

#include "dxbc_decode.h"
#include "render_cmd.h"

/* ---- Strict Win7 SP1 x64 WDDM 1.1 ABI guards ---- */
#if !defined(D3D_UMD_INTERFACE_VERSION) || \
    (D3D_UMD_INTERFACE_VERSION != D3D_UMD_INTERFACE_VERSION_WIN7)
#error "g7umd10.dll must target D3D_UMD_INTERFACE_VERSION_WIN7"
#endif
#if !defined(D3D10DDI_MINOR_HEADER_VERSION) || (D3D10DDI_MINOR_HEADER_VERSION != 2)
#error "g7umd10.dll requires D3D10DDI_MINOR_HEADER_VERSION == 2"
#endif
#if !defined(D3D11DDI_MINOR_HEADER_VERSION) || (D3D11DDI_MINOR_HEADER_VERSION != 2)
#error "g7umd10.dll requires D3D11DDI_MINOR_HEADER_VERSION == 2 (Win7 SP1 WDDM 1.1)"
#endif

_Static_assert(sizeof(D3D10DDIARG_OPENADAPTER) == 40u, "Win7 x64 D3D10DDIARG_OPENADAPTER");
_Static_assert(sizeof(D3D10DDI_ADAPTERFUNCS) == 24u, "Win7 x64 D3D10DDI_ADAPTERFUNCS");
_Static_assert(sizeof(D3D10_2DDI_ADAPTERFUNCS) == 40u, "Win7 x64 D3D10_2DDI_ADAPTERFUNCS");
_Static_assert(sizeof(D3D10DDIARG_CREATEDEVICE) == 80u, "Win7 x64 D3D10DDIARG_CREATEDEVICE");
_Static_assert(sizeof(D3D10DDI_DEVICEFUNCS) == 808u, "Win7 x64 D3D10DDI_DEVICEFUNCS");
_Static_assert(sizeof(D3D10_1DDI_DEVICEFUNCS) == 824u, "Win7 x64 D3D10_1DDI_DEVICEFUNCS");
_Static_assert(sizeof(D3D11DDI_DEVICEFUNCS) == 1200u, "Win7 x64 D3D11DDI_DEVICEFUNCS");
_Static_assert(sizeof(DXGI_DDI_BASE_FUNCTIONS) == 56u, "Win7 x64 DXGI_DDI_BASE_FUNCTIONS");
_Static_assert(sizeof(DXGI1_1_DDI_BASE_FUNCTIONS) == 64u, "Win7 x64 DXGI1_1_DDI_BASE_FUNCTIONS");
_Static_assert(sizeof(DXGIDDICB_PRESENT) == 544u, "Win7 x64 DXGIDDICB_PRESENT");
_Static_assert(sizeof(D3D10DDIARG_CREATERESOURCE) == 64u, "Win7 x64 D3D10DDIARG_CREATERESOURCE");
_Static_assert(sizeof(D3D11DDIARG_CREATERESOURCE) == 72u, "Win7 x64 D3D11DDIARG_CREATERESOURCE");

/* Exact 32-byte mirror of SURFACE in drivers/graphics/wddm/memory.inc. */
#define G7_KMD_STDALLOC_SHAREDPRIMARY 1u
#define G7_KMD_STDALLOC_SHADOW        2u
#define G7_KMD_STDALLOC_STAGING       3u
#define G7_KMD_STDALLOC_GDI           4u
#define G7_KMD_MAX_DIM                4096u
#define G7_KMD_MAX_SURFACE_BYTES      (16u * 1024u * 1024u)

typedef struct G7_KMD_SURFACE {
    UINT            type;
    UINT            width;
    UINT            height;
    UINT            pitch;
    UINT            usage;
    D3DDDIFORMAT    format;
    D3DDDI_RATIONAL refresh;
} G7_KMD_SURFACE;

_Static_assert(sizeof(G7_KMD_SURFACE) == 32u, "G7_KMD_SURFACE must match memory.inc SURFACE");

/* ---- Freestanding MSVC x64 support & ntdll heap ---- */
int _fltused = 1;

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

static PVOID volatile g7_d10_heap = NULL;

static PVOID d10_get_heap(void) {
    PVOID h = g7_d10_heap;
    if (h)
        return h;
    PVOID created = RtlCreateHeap(HEAP_GROWABLE, NULL, 0u, 0u, NULL, NULL);
    if (!created)
        return NULL;
    PVOID prev = InterlockedCompareExchangePointer((PVOID volatile *)&g7_d10_heap, created, NULL);
    if (prev) {
        (void)RtlDestroyHeap(created);
        return prev;
    }
    return created;
}

static void *d10_alloc(SIZE_T bytes) {
    if (bytes == 0u)
        bytes = 1u;
    PVOID h = d10_get_heap();
    if (!h)
        return NULL;
    return RtlAllocateHeap(h, HEAP_ZERO_MEMORY, bytes);
}

static void d10_free(void *ptr) {
    if (!ptr)
        return;
    PVOID h = g7_d10_heap;
    if (h)
        (void)RtlFreeHeap(h, 0u, ptr);
}

static void d10_zero(void *dst, SIZE_T n) {
    volatile UINT8 *p = (volatile UINT8 *)dst;
    while (n--)
        *p++ = 0u;
}

static void d10_copy(void *dst, const void *src, SIZE_T n) {
    UINT8 *d = (UINT8 *)dst;
    const UINT8 *s = (const UINT8 *)src;
    while (n--)
        *d++ = *s++;
}

void *memset(void *dst, int val, size_t n) {
    volatile UINT8 *p = (volatile UINT8 *)dst;
    while (n--)
        *p++ = (UINT8)val;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    d10_copy(dst, src, n);
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    UINT8 *d = (UINT8 *)dst;
    const UINT8 *s = (const UINT8 *)src;
    if (d == s || n == 0u)
        return dst;
    if (d < s) {
        while (n--)
            *d++ = *s++;
    } else {
        d += n;
        s += n;
        while (n--)
            *--d = *--s;
    }
    return dst;
}

/* ---- Bounded object limits & magic constants ---- */
#define G7D10_MAGIC_ADAPTER    0x41303147u /* 'G10A' */
#define G7D10_MAGIC_DEVICE     0x44303147u /* 'G10D' */
#define G7D10_MAGIC_RESOURCE   0x52303147u /* 'G10R' */
#define G7D10_MAGIC_RTV        0x54303147u /* 'G10T' */
#define G7D10_MAGIC_DSV        0x56303147u /* 'G10V' */
#define G7D10_MAGIC_SRV        0x53303147u /* 'G10S' */
#define G7D10_MAGIC_UAV        0x55303147u /* 'G10U' */
#define G7D10_MAGIC_LAYOUT     0x4C303147u /* 'G10L' */
#define G7D10_MAGIC_SHADER     0x48303147u /* 'G10H' */
#define G7D10_MAGIC_BLEND      0x42303147u /* 'G10B' */
#define G7D10_MAGIC_DEPTH      0x5A303147u /* 'G10Z' */
#define G7D10_MAGIC_RAST       0x4B303147u /* 'G10K' */
#define G7D10_MAGIC_SAMPLER    0x4D303147u /* 'G10M' */
#define G7D10_MAGIC_QUERY      0x51303147u /* 'G10Q' */

#define G7D10_MAX_SUBRES       64u
#define G7D10_MAX_VBS          16u
#define G7D10_MAX_CBS          15u
#define G7D10_MAX_SRVS         32u
#define G7D10_MAX_SAMPLERS     16u
#define G7D10_MAX_RTVS         8u
#define G7D10_MAX_VIEWPORTS    16u
#define G7D10_MAX_SCISSORS     16u
#define G7D10_MAX_ELEMS        32u
#define G7D10_MAX_ALLOC_BYTES  (64u * 1024u * 1024u)

/* ---- Internal UMD structures ---- */

typedef struct G7D10_ADAPTER {
    UINT                    magic;
    D3D10DDI_HRTADAPTER     hRTAdapter;
    UINT                    interface_ver;
    UINT                    runtime_ver;
    D3DDDI_ADAPTERCALLBACKS cb;
} G7D10_ADAPTER;

typedef struct G7D10_SUBRES {
    UINT          width;
    UINT          height;
    UINT          depth;
    UINT          row_pitch;
    UINT          slice_pitch;
    UINT          byte_size;
    UINT8        *data;
    D3DKMT_HANDLE hAllocation;
    BOOLEAN       has_km_alloc;
    BOOLEAN       mapped;
} G7D10_SUBRES;

typedef struct G7D10_RESOURCE {
    UINT                  magic;
    D3D10DDI_HRTRESOURCE  hRTResource;
    D3DKMT_HANDLE         hKMResource;
    D3D10DDIRESOURCE_TYPE dim;
    DXGI_FORMAT           format;
    UINT                  usage;
    UINT                  bind_flags;
    UINT                  map_flags;
    UINT                  misc_flags;
    UINT                  mip_levels;
    UINT                  array_size;
    UINT                  sub_count;
    UINT                  byte_stride;
    UINT                  priority;
    BOOLEAN               opened_shared;
    BOOLEAN               has_km_resource;
    G7D10_SUBRES         *subs;
} G7D10_RESOURCE;

typedef struct G7D10_RTV {
    UINT                 magic;
    G7D10_RESOURCE      *res;
    DXGI_FORMAT          format;
    UINT                 subresource;
} G7D10_RTV;

typedef struct G7D10_DSV {
    UINT                 magic;
    G7D10_RESOURCE      *res;
    DXGI_FORMAT          format;
    UINT                 subresource;
    UINT                 flags;
} G7D10_DSV;

typedef struct G7D10_SRV {
    UINT                 magic;
    G7D10_RESOURCE      *res;
    DXGI_FORMAT          format;
    UINT                 most_detailed_mip;
    UINT                 mip_levels;
    UINT                 first_array_slice;
    UINT                 array_size;
} G7D10_SRV;

typedef struct G7D10_UAV {
    UINT                 magic;
    G7D10_RESOURCE      *res;
    DXGI_FORMAT          format;
    UINT                 subresource;
} G7D10_UAV;

typedef struct G7D10_LAYOUT {
    UINT                           magic;
    UINT                           count;
    D3D10DDIARG_INPUT_ELEMENT_DESC elems[G7D10_MAX_ELEMS];
} G7D10_LAYOUT;

typedef struct G7D10_SHADER {
    UINT         magic;
    DXBC_STAGE   stage;
    uint32_t    *tokens_copy;
    uint32_t     token_dwords;
    DXBC_PROGRAM prog;
    BOOLEAN      valid;
} G7D10_SHADER;

typedef struct G7D10_BLEND {
    UINT                 magic;
    D3D10_1_DDI_BLEND_DESC desc;
} G7D10_BLEND;

typedef struct G7D10_DEPTH {
    UINT                        magic;
    D3D10_DDI_DEPTH_STENCIL_DESC desc;
} G7D10_DEPTH;

typedef struct G7D10_RAST {
    UINT                      magic;
    D3D10_DDI_RASTERIZER_DESC desc;
} G7D10_RAST;

typedef struct G7D10_SAMPLER {
    UINT                   magic;
    D3D10_DDI_SAMPLER_DESC desc;
} G7D10_SAMPLER;

typedef struct G7D10_QUERY {
    UINT           magic;
    D3D10DDI_QUERY type;
    UINT           misc_flags;
    UINT64         value;
    BOOLEAN        active;
    BOOLEAN        signaled;
} G7D10_QUERY;

typedef struct G7D10_DEVICE {
    UINT                            magic;
    G7D10_ADAPTER                  *adapter;
    D3D10DDI_HRTDEVICE              hRTDevice;
    D3D10DDI_HRTCORELAYER           hRTCoreLayer;
    UINT                            interface_ver;
    UINT                            runtime_ver;
    D3DDDI_DEVICECALLBACKS          kt_cb;
    D3D10DDI_CORELAYER_DEVICECALLBACKS um_cb;
    DXGI_DDI_BASE_CALLBACKS         dxgi_cb;

    /* WDDM 1.1 node-0 kernel context */
    HANDLE                          hContext;
    VOID                           *cmd_buf;
    UINT                            cmd_buf_size;
    D3DDDI_ALLOCATIONLIST          *alloc_list;
    UINT                            alloc_list_size;
    D3DDDI_PATCHLOCATIONLIST       *patch_list;
    UINT                            patch_list_size;
    UINT32                          accel2d_caps;

    /* Pipeline state */
    D3D10_DDI_PRIMITIVE_TOPOLOGY    topology;
    G7D10_LAYOUT                   *input_layout;
    G7D10_RESOURCE                 *vbs[G7D10_MAX_VBS];
    UINT                            vb_strides[G7D10_MAX_VBS];
    UINT                            vb_offsets[G7D10_MAX_VBS];
    G7D10_RESOURCE                 *ib;
    DXGI_FORMAT                     ib_format;
    UINT                            ib_offset;

    G7D10_SHADER                   *vs;
    G7D10_SHADER                   *ps;
    G7D10_SHADER                   *gs;
    G7D10_SHADER                   *hs;
    G7D10_SHADER                   *ds;
    G7D10_SHADER                   *cs;

    G7D10_RESOURCE                 *vs_cbs[G7D10_MAX_CBS];
    G7D10_RESOURCE                 *ps_cbs[G7D10_MAX_CBS];
    G7D10_SRV                      *vs_srvs[G7D10_MAX_SRVS];
    G7D10_SRV                      *ps_srvs[G7D10_MAX_SRVS];
    G7D10_SAMPLER                  *vs_samps[G7D10_MAX_SAMPLERS];
    G7D10_SAMPLER                  *ps_samps[G7D10_MAX_SAMPLERS];

    G7D10_RTV                      *rtvs[G7D10_MAX_RTVS];
    UINT                            num_rtvs;
    G7D10_DSV                      *dsv;

    G7D10_BLEND                    *blend;
    FLOAT                           blend_factor[4];
    UINT                            sample_mask;
    G7D10_DEPTH                    *depth_state;
    UINT                            stencil_ref;
    G7D10_RAST                     *rast;

    D3D10_DDI_VIEWPORT              viewports[G7D10_MAX_VIEWPORTS];
    UINT                            num_viewports;
    D3D10_DDI_RECT                  scissors[G7D10_MAX_SCISSORS];
    UINT                            num_scissors;

    /* Predication & stats */
    G7D10_QUERY                    *pred_query;
    BOOL                            pred_value;
    UINT64                          stat_ia_verts;
    UINT64                          stat_ia_prims;
    UINT64                          stat_vs_inv;
    UINT64                          stat_ps_inv;
    UINT64                          stat_pixels_passed;

    /* Heap-allocated shader execution scratch (keeps stack < 4 KiB) */
    DXBC_EXEC_STATE                *vs_exec_buf;
    DXBC_EXEC_STATE                *ps_exec_buf;
} G7D10_DEVICE;

static void d10_set_error(G7D10_DEVICE *dev, HRESULT hr) {
    if (dev && dev->um_cb.pfnSetErrorCb)
        dev->um_cb.pfnSetErrorCb(dev->hRTCoreLayer, hr);
}

static G7D10_DEVICE *d10_dev(D3D10DDI_HDEVICE h) {
    G7D10_DEVICE *d = (G7D10_DEVICE *)h.pDrvPrivate;
    return (d && d->magic == G7D10_MAGIC_DEVICE) ? d : NULL;
}

static G7D10_ADAPTER *d10_adp(D3D10DDI_HADAPTER h) {
    G7D10_ADAPTER *a = (G7D10_ADAPTER *)h.pDrvPrivate;
    return (a && a->magic == G7D10_MAGIC_ADAPTER) ? a : NULL;
}

/* ---- Format helpers ---- */

static UINT d10_fmt_bpp(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return 16u;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        return 12u;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        return 8u;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return 4u;
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
        return 2u;
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_A8_UNORM:
        return 1u;
    default:
        return 4u;
    }
}

static BOOLEAN d10_fmt_is_bc(DXGI_FORMAT fmt, UINT *block_bytes) {
    switch (fmt) {
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
        if (block_bytes) *block_bytes = 8u;
        return TRUE;
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
        if (block_bytes) *block_bytes = 16u;
        return TRUE;
    default:
        if (block_bytes) *block_bytes = 0u;
        return FALSE;
    }
}

static BOOLEAN d10_fmt_is_bgra(DXGI_FORMAT fmt) {
    return (fmt == DXGI_FORMAT_B8G8R8A8_UNORM ||
            fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
            fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
            fmt == DXGI_FORMAT_B8G8R8X8_UNORM ||
            fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB ||
            fmt == DXGI_FORMAT_B8G8R8X8_TYPELESS) ? TRUE : FALSE;
}

static BOOLEAN d10_fmt_is_rgba8(DXGI_FORMAT fmt) {
    return (fmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
            fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
            fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS) ? TRUE : FALSE;
}

static BOOLEAN d10_fmt_is_kmd32_compat(DXGI_FORMAT fmt) {
    return (d10_fmt_is_bgra(fmt) || d10_fmt_is_rgba8(fmt)) ? TRUE : FALSE;
}

static UINT8 d10_f_to_u8(float v) {
    if (v <= 0.0f) return 0u;
    if (v >= 1.0f) return 255u;
    return (UINT8)(v * 255.0f + 0.5f);
}

static float d10_clamp01(float v) {
    if (v <= 0.0f) return 0.0f;
    if (v >= 1.0f) return 1.0f;
    return v;
}

static void d10_read_pixel(DXGI_FORMAT fmt, const UINT8 *p, float out[4]) {
    if (d10_fmt_is_rgba8(fmt)) {
        out[0] = (float)p[0] * (1.0f / 255.0f);
        out[1] = (float)p[1] * (1.0f / 255.0f);
        out[2] = (float)p[2] * (1.0f / 255.0f);
        out[3] = (float)p[3] * (1.0f / 255.0f);
    } else if (d10_fmt_is_bgra(fmt)) {
        out[0] = (float)p[2] * (1.0f / 255.0f);
        out[1] = (float)p[1] * (1.0f / 255.0f);
        out[2] = (float)p[0] * (1.0f / 255.0f);
        out[3] = (fmt == DXGI_FORMAT_B8G8R8X8_UNORM || fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB)
                     ? 1.0f
                     : (float)p[3] * (1.0f / 255.0f);
    } else if (fmt == DXGI_FORMAT_R32G32B32A32_FLOAT) {
        const float *fp = (const float *)p;
        out[0] = fp[0]; out[1] = fp[1]; out[2] = fp[2]; out[3] = fp[3];
    } else if (fmt == DXGI_FORMAT_R8_UNORM) {
        out[0] = (float)p[0] * (1.0f / 255.0f);
        out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
    } else if (fmt == DXGI_FORMAT_A8_UNORM) {
        out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f;
        out[3] = (float)p[0] * (1.0f / 255.0f);
    } else {
        out[0] = out[1] = out[2] = 0.0f; out[3] = 1.0f;
    }
}

static void d10_write_pixel(DXGI_FORMAT fmt, UINT8 *p, const float c[4], UINT8 mask) {
    if (d10_fmt_is_rgba8(fmt)) {
        if (mask & 1u) p[0] = d10_f_to_u8(c[0]);
        if (mask & 2u) p[1] = d10_f_to_u8(c[1]);
        if (mask & 4u) p[2] = d10_f_to_u8(c[2]);
        if (mask & 8u) p[3] = d10_f_to_u8(c[3]);
    } else if (d10_fmt_is_bgra(fmt)) {
        if (mask & 4u) p[0] = d10_f_to_u8(c[2]);
        if (mask & 2u) p[1] = d10_f_to_u8(c[1]);
        if (mask & 1u) p[2] = d10_f_to_u8(c[0]);
        if (mask & 8u) p[3] = (fmt == DXGI_FORMAT_B8G8R8X8_UNORM || fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB)
                                  ? 0xFFu
                                  : d10_f_to_u8(c[3]);
    } else if (fmt == DXGI_FORMAT_R32G32B32A32_FLOAT) {
        float *fp = (float *)p;
        if (mask & 1u) fp[0] = c[0];
        if (mask & 2u) fp[1] = c[1];
        if (mask & 4u) fp[2] = c[2];
        if (mask & 8u) fp[3] = c[3];
    } else if (fmt == DXGI_FORMAT_R8_UNORM) {
        if (mask & 1u) p[0] = d10_f_to_u8(c[0]);
    } else if (fmt == DXGI_FORMAT_A8_UNORM) {
        if (mask & 8u) p[0] = d10_f_to_u8(c[3]);
    }
}

/* ---- KMD VidMm synchronization (g7w11.sys integration) ---- */

static void d10_mark_kmd_cpu_dirty(G7D10_DEVICE *dev, D3DKMT_HANDLE hAlloc) {
    if (!dev || !dev->accel2d_caps || !hAlloc || !dev->kt_cb.pfnEscapeCb || !dev->adapter)
        return;
    G7_2D_SYNC_ESCAPE esc;
    d10_zero(&esc, sizeof(esc));
    esc.magic = G7_2D_SYNC_MAGIC;
    esc.op = G7_2D_ESC_MARK_CPU_DIRTY;
    esc.hAllocation = hAlloc;

    D3DDDICB_ESCAPE e;
    d10_zero(&e, sizeof(e));
    e.hDevice = dev->hRTDevice.handle;
    e.hContext = dev->hContext;
    e.Flags.HardwareAccess = 1u;
    e.pPrivateDriverData = &esc;
    e.PrivateDriverDataSize = sizeof(esc);
    (void)dev->kt_cb.pfnEscapeCb(dev->adapter->hRTAdapter.handle, &e);
}

static HRESULT d10_sync_shadow_to_km(G7D10_DEVICE *dev, G7D10_RESOURCE *res, UINT sub_idx) {
    if (!dev || !res || sub_idx >= res->sub_count || !res->subs)
        return E_INVALIDARG;
    G7D10_SUBRES *sr = &res->subs[sub_idx];
    if (!sr->has_km_alloc || !sr->data || !dev->kt_cb.pfnLockCb || !dev->kt_cb.pfnUnlockCb)
        return S_OK;

    D3DDDICB_LOCK lk;
    d10_zero(&lk, sizeof(lk));
    lk.hAllocation = sr->hAllocation;
    lk.Flags.LockEntire = 1u;
    HRESULT hr = dev->kt_cb.pfnLockCb(dev->hRTDevice.handle, &lk);
    if (FAILED(hr) || !lk.pData)
        return hr;

    UINT8 *dst = (UINT8 *)lk.pData;
    const UINT8 *src = sr->data;
    BOOLEAN swap_rb = d10_fmt_is_rgba8(res->format);
    BOOLEAN force_a = (res->format == DXGI_FORMAT_B8G8R8X8_UNORM ||
                       res->format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) ? TRUE : FALSE;

    for (UINT y = 0u; y < sr->height; ++y) {
        UINT8 *drow = dst + (SIZE_T)y * sr->row_pitch;
        const UINT8 *srow = src + (SIZE_T)y * sr->row_pitch;
        if (swap_rb) {
            for (UINT x = 0u; x < sr->width; ++x) {
                drow[x * 4u + 0u] = srow[x * 4u + 2u]; /* B */
                drow[x * 4u + 1u] = srow[x * 4u + 1u]; /* G */
                drow[x * 4u + 2u] = srow[x * 4u + 0u]; /* R */
                drow[x * 4u + 3u] = srow[x * 4u + 3u]; /* A */
            }
        } else if (force_a) {
            for (UINT x = 0u; x < sr->width; ++x) {
                drow[x * 4u + 0u] = srow[x * 4u + 0u];
                drow[x * 4u + 1u] = srow[x * 4u + 1u];
                drow[x * 4u + 2u] = srow[x * 4u + 2u];
                drow[x * 4u + 3u] = 0xFFu;
            }
        } else {
            d10_copy(drow, srow, sr->row_pitch);
        }
    }

    D3DDDICB_UNLOCK ulk;
    d10_zero(&ulk, sizeof(ulk));
    ulk.NumAllocations = 1u;
    ulk.phAllocations = &sr->hAllocation;
    (void)dev->kt_cb.pfnUnlockCb(dev->hRTDevice.handle, &ulk);
    d10_mark_kmd_cpu_dirty(dev, sr->hAllocation);
    return S_OK;
}

static HRESULT d10_sync_km_to_shadow(G7D10_DEVICE *dev, G7D10_RESOURCE *res, UINT sub_idx) {
    if (!dev || !res || sub_idx >= res->sub_count || !res->subs)
        return E_INVALIDARG;
    G7D10_SUBRES *sr = &res->subs[sub_idx];
    if (!sr->has_km_alloc || !sr->data || sr->width == 0u || sr->height == 0u ||
        !dev->kt_cb.pfnLockCb || !dev->kt_cb.pfnUnlockCb)
        return S_OK;

    D3DDDICB_LOCK lk;
    d10_zero(&lk, sizeof(lk));
    lk.hAllocation = sr->hAllocation;
    lk.Flags.LockEntire = 1u;
    lk.Flags.ReadOnly = 1u;
    HRESULT hr = dev->kt_cb.pfnLockCb(dev->hRTDevice.handle, &lk);
    if (FAILED(hr) || !lk.pData)
        return hr;

    const UINT8 *src = (const UINT8 *)lk.pData;
    UINT8 *dst = sr->data;
    BOOLEAN swap_rb = d10_fmt_is_rgba8(res->format);
    for (UINT y = 0u; y < sr->height; ++y) {
        const UINT8 *srow = src + (SIZE_T)y * sr->row_pitch;
        UINT8 *drow = dst + (SIZE_T)y * sr->row_pitch;
        if (swap_rb) {
            for (UINT x = 0u; x < sr->width; ++x) {
                drow[x * 4u + 0u] = srow[x * 4u + 2u]; /* R */
                drow[x * 4u + 1u] = srow[x * 4u + 1u]; /* G */
                drow[x * 4u + 2u] = srow[x * 4u + 0u]; /* B */
                drow[x * 4u + 3u] = srow[x * 4u + 3u]; /* A */
            }
        } else {
            d10_copy(drow, srow, sr->row_pitch);
        }
    }

    D3DDDICB_UNLOCK ulk;
    d10_zero(&ulk, sizeof(ulk));
    ulk.NumAllocations = 1u;
    ulk.phAllocations = &sr->hAllocation;
    (void)dev->kt_cb.pfnUnlockCb(dev->hRTDevice.handle, &ulk);
    return S_OK;
}

static BOOLEAN d10_alloc_km_subres(G7D10_DEVICE *dev, G7D10_RESOURCE *res,
                                   DXGI_DDI_PRIMARY_DESC *pPrimaryDesc) {
    if (!dev || !res || !res->subs || res->sub_count == 0u ||
        res->dim != D3D10DDIRESOURCE_TEXTURE2D ||
        !d10_fmt_is_kmd32_compat(res->format) ||
        !dev->kt_cb.pfnAllocateCb)
        return FALSE;

    G7D10_SUBRES *sr = &res->subs[0];
    if (sr->has_km_alloc && sr->hAllocation != 0u)
        return TRUE;
    if (sr->width < 1u || sr->width > G7_KMD_MAX_DIM ||
        sr->height < 1u || sr->height > G7_KMD_MAX_DIM ||
        sr->byte_size == 0u || sr->byte_size > G7_KMD_MAX_SURFACE_BYTES)
        return FALSE;

    BOOLEAN is_primary = (pPrimaryDesc != NULL &&
                          (pPrimaryDesc->DriverFlags & DXGI_DDI_PRIMARY_DRIVER_FLAG_NO_SCANOUT) == 0u)
                             ? TRUE
                             : FALSE;

    G7_KMD_SURFACE surf;
    d10_zero(&surf, sizeof(surf));
    surf.type = is_primary ? G7_KMD_STDALLOC_SHAREDPRIMARY : G7_KMD_STDALLOC_SHADOW;
    surf.width = sr->width;
    surf.height = sr->height;
    surf.pitch = sr->width * 4u;
    surf.format = (res->format == DXGI_FORMAT_B8G8R8X8_UNORM ||
                   res->format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB)
                      ? D3DDDIFMT_X8R8G8B8
                      : D3DDDIFMT_A8R8G8B8;
    if (pPrimaryDesc) {
        surf.refresh.Numerator = pPrimaryDesc->ModeDesc.RefreshRate.Numerator;
        surf.refresh.Denominator = pPrimaryDesc->ModeDesc.RefreshRate.Denominator;
    }

    D3DDDI_ALLOCATIONINFO ai;
    d10_zero(&ai, sizeof(ai));
    ai.pPrivateDriverData = &surf;
    ai.PrivateDriverDataSize = sizeof(surf);
    ai.Flags.Primary = is_primary ? 1u : 0u;
    ai.VidPnSourceId = is_primary ? pPrimaryDesc->VidPnSourceId : D3DDDI_ID_NOTAPPLICABLE;

    D3DDDICB_ALLOCATE alloc;
    d10_zero(&alloc, sizeof(alloc));
    alloc.hResource = res->hRTResource.handle;
    alloc.NumAllocations = 1u;
    alloc.pAllocationInfo = &ai;

    HRESULT hr = dev->kt_cb.pfnAllocateCb(dev->hRTDevice.handle, &alloc);
    if (FAILED(hr) && is_primary) {
        /* Fall back to blt-presented shadow surface if primary scanout allocation failed. */
        pPrimaryDesc->DriverFlags |= DXGI_DDI_PRIMARY_DRIVER_FLAG_NO_SCANOUT;
        surf.type = G7_KMD_STDALLOC_SHADOW;
        d10_zero(&ai, sizeof(ai));
        ai.pPrivateDriverData = &surf;
        ai.PrivateDriverDataSize = sizeof(surf);
        ai.Flags.Primary = 0u;
        ai.VidPnSourceId = D3DDDI_ID_NOTAPPLICABLE;
        d10_zero(&alloc, sizeof(alloc));
        alloc.hResource = res->hRTResource.handle;
        alloc.NumAllocations = 1u;
        alloc.pAllocationInfo = &ai;
        hr = dev->kt_cb.pfnAllocateCb(dev->hRTDevice.handle, &alloc);
    }
    if (SUCCEEDED(hr) && ai.hAllocation != 0u) {
        res->hKMResource = alloc.hKMResource;
        res->has_km_resource = TRUE;
        sr->hAllocation = ai.hAllocation;
        sr->has_km_alloc = TRUE;
        return TRUE;
    }
    return FALSE;
}

static void d10_probe_kmd_accel(G7D10_DEVICE *dev) {
    if (!dev || !dev->kt_cb.pfnEscapeCb || !dev->adapter)
        return;
    G7_2D_SYNC_ESCAPE esc;
    d10_zero(&esc, sizeof(esc));
    esc.magic = G7_2D_SYNC_MAGIC;
    esc.op = G7_2D_ESC_QUERY_CAPS;

    D3DDDICB_ESCAPE e;
    d10_zero(&e, sizeof(e));
    e.hDevice = dev->hRTDevice.handle;
    e.hContext = dev->hContext;
    e.Flags.HardwareAccess = 1u;
    e.pPrivateDriverData = &esc;
    e.PrivateDriverDataSize = sizeof(esc);
    if (SUCCEEDED(dev->kt_cb.pfnEscapeCb(dev->adapter->hRTAdapter.handle, &e)))
        dev->accel2d_caps = esc.caps_out;
}

/* ---- Texture sampling callback for DXBC pixel/vertex shaders ---- */

static float d10_apply_addr(float u, D3D10_DDI_TEXTURE_ADDRESS_MODE mode, BOOLEAN *is_border) {
    switch (mode) {
    case D3D10_DDI_TEXTURE_ADDRESS_WRAP:
        return u - dxbc_floorf(u);
    case D3D10_DDI_TEXTURE_ADDRESS_MIRROR: {
        float fl = dxbc_floorf(u);
        int iv = (int)fl;
        float f = u - fl;
        return (iv & 1) ? (1.0f - f) : f;
    }
    case D3D10_DDI_TEXTURE_ADDRESS_BORDER:
        if (u < 0.0f || u > 1.0f) {
            *is_border = TRUE;
            return 0.0f;
        }
        return u;
    case D3D10_DDI_TEXTURE_ADDRESS_CLAMP:
    default:
        return d10_clamp01(u);
    }
}

typedef struct D10_SAMPLE_CTX {
    G7D10_SRV     **srvs;
    G7D10_SAMPLER **samps;
} D10_SAMPLE_CTX;

static void d10_sample_cb(void *user_ctx, uint32_t tex_slot, uint32_t samp_slot,
                          const DXBC_VEC4 *coord, float lod_val, int is_ld,
                          int off_u, int off_v, int off_w, DXBC_VEC4 *out_color) {
    (void)lod_val; (void)off_w;
    out_color->f[0] = 0.0f; out_color->f[1] = 0.0f;
    out_color->f[2] = 0.0f; out_color->f[3] = 1.0f;

    D10_SAMPLE_CTX *sc = (D10_SAMPLE_CTX *)user_ctx;
    if (!sc || tex_slot >= G7D10_MAX_SRVS)
        return;
    G7D10_SRV *srv = sc->srvs[tex_slot];
    if (!srv || srv->magic != G7D10_MAGIC_SRV || !srv->res || !srv->res->subs)
        return;

    G7D10_RESOURCE *res = srv->res;
    UINT mip = srv->most_detailed_mip;
    if (is_ld)
        mip += coord->u[3];
    UINT sub_idx = mip + srv->first_array_slice * res->mip_levels;
    if (sub_idx >= res->sub_count)
        return;
    const G7D10_SUBRES *sr = &res->subs[sub_idx];
    if (!sr->data || sr->width == 0u || sr->height == 0u)
        return;
    UINT bpp = d10_fmt_bpp(srv->format);

    if (is_ld) {
        int tx = (int)coord->i[0] + off_u;
        int ty = (int)coord->i[1] + off_v;
        if (tx < 0 || ty < 0 || (UINT)tx >= sr->width || (UINT)ty >= sr->height) {
            out_color->f[3] = 0.0f;
            return;
        }
        const UINT8 *p = sr->data + (SIZE_T)ty * sr->row_pitch + (SIZE_T)tx * bpp;
        d10_read_pixel(srv->format, p, out_color->f);
        return;
    }

    D3D10_DDI_TEXTURE_ADDRESS_MODE addr_u = D3D10_DDI_TEXTURE_ADDRESS_CLAMP;
    D3D10_DDI_TEXTURE_ADDRESS_MODE addr_v = D3D10_DDI_TEXTURE_ADDRESS_CLAMP;
    BOOLEAN linear = FALSE;
    float border[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (samp_slot < G7D10_MAX_SAMPLERS && sc->samps[samp_slot] &&
        sc->samps[samp_slot]->magic == G7D10_MAGIC_SAMPLER) {
        const D3D10_DDI_SAMPLER_DESC *sd = &sc->samps[samp_slot]->desc;
        addr_u = sd->AddressU;
        addr_v = sd->AddressV;
        linear = (D3D10_DDI_DECODE_MAG_FILTER(sd->Filter) == D3D10_DDI_FILTER_TYPE_LINEAR) ? TRUE : FALSE;
        for (int i = 0; i < 4; ++i) border[i] = sd->BorderColor[i];
    }

    BOOLEAN is_border = FALSE;
    float u = d10_apply_addr(coord->f[0], addr_u, &is_border);
    float v = d10_apply_addr(coord->f[1], addr_v, &is_border);
    if (is_border) {
        for (int i = 0; i < 4; ++i) out_color->f[i] = border[i];
        return;
    }

    if (!linear) {
        int tx = (int)dxbc_floorf(u * (float)sr->width) + off_u;
        int ty = (int)dxbc_floorf(v * (float)sr->height) + off_v;
        if (tx < 0) tx = 0;
        if (ty < 0) ty = 0;
        if ((UINT)tx >= sr->width)  tx = (int)(sr->width - 1u);
        if ((UINT)ty >= sr->height) ty = (int)(sr->height - 1u);
        const UINT8 *p = sr->data + (SIZE_T)ty * sr->row_pitch + (SIZE_T)tx * bpp;
        d10_read_pixel(srv->format, p, out_color->f);
        return;
    }

    float fx = u * (float)sr->width - 0.5f + (float)off_u;
    float fy = v * (float)sr->height - 0.5f + (float)off_v;
    int x0 = (int)dxbc_floorf(fx);
    int y0 = (int)dxbc_floorf(fy);
    float wx = fx - (float)x0;
    float wy = fy - (float)y0;
    int x1 = x0 + 1;
    int y1 = y0 + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if ((UINT)x0 >= sr->width)  x0 = (int)(sr->width - 1u);
    if ((UINT)x1 >= sr->width)  x1 = (int)(sr->width - 1u);
    if ((UINT)y0 >= sr->height) y0 = (int)(sr->height - 1u);
    if ((UINT)y1 >= sr->height) y1 = (int)(sr->height - 1u);

    float c00[4], c10[4], c01[4], c11[4];
    d10_read_pixel(srv->format, sr->data + (SIZE_T)y0 * sr->row_pitch + (SIZE_T)x0 * bpp, c00);
    d10_read_pixel(srv->format, sr->data + (SIZE_T)y0 * sr->row_pitch + (SIZE_T)x1 * bpp, c10);
    d10_read_pixel(srv->format, sr->data + (SIZE_T)y1 * sr->row_pitch + (SIZE_T)x0 * bpp, c01);
    d10_read_pixel(srv->format, sr->data + (SIZE_T)y1 * sr->row_pitch + (SIZE_T)x1 * bpp, c11);
    for (int i = 0; i < 4; ++i) {
        float top = c00[i] + (c10[i] - c00[i]) * wx;
        float bot = c01[i] + (c11[i] - c01[i]) * wx;
        out_color->f[i] = top + (bot - top) * wy;
    }
}

/* ---- Depth test and blend evaluation ---- */

static BOOLEAN d10_compare_depth(D3D10_DDI_COMPARISON_FUNC fn, float incoming, float stored) {
    switch (fn) {
    case D3D10_DDI_COMPARISON_NEVER:         return FALSE;
    case D3D10_DDI_COMPARISON_LESS:          return incoming < stored;
    case D3D10_DDI_COMPARISON_EQUAL:         return incoming == stored;
    case D3D10_DDI_COMPARISON_LESS_EQUAL:    return incoming <= stored;
    case D3D10_DDI_COMPARISON_GREATER:       return incoming > stored;
    case D3D10_DDI_COMPARISON_NOT_EQUAL:     return incoming != stored;
    case D3D10_DDI_COMPARISON_GREATER_EQUAL: return incoming >= stored;
    case D3D10_DDI_COMPARISON_ALWAYS:
    default:                                 return TRUE;
    }
}

static float d10_read_depth(const G7D10_DSV *dsv, UINT x, UINT y) {
    if (!dsv || !dsv->res || !dsv->res->subs || dsv->subresource >= dsv->res->sub_count)
        return 1.0f;
    const G7D10_SUBRES *sr = &dsv->res->subs[dsv->subresource];
    if (!sr->data || x >= sr->width || y >= sr->height)
        return 1.0f;
    const UINT8 *p = sr->data + (SIZE_T)y * sr->row_pitch;
    if (dsv->format == DXGI_FORMAT_D32_FLOAT) {
        return ((const float *)p)[x];
    } else if (dsv->format == DXGI_FORMAT_D24_UNORM_S8_UINT) {
        UINT32 v = ((const UINT32 *)p)[x] & 0x00FFFFFFu;
        return (float)v * (1.0f / 16777215.0f);
    } else if (dsv->format == DXGI_FORMAT_D16_UNORM) {
        UINT16 v = ((const UINT16 *)p)[x];
        return (float)v * (1.0f / 65535.0f);
    }
    return 1.0f;
}

static void d10_write_depth(const G7D10_DSV *dsv, UINT x, UINT y, float z) {
    if (!dsv || !dsv->res || !dsv->res->subs || dsv->subresource >= dsv->res->sub_count)
        return;
    G7D10_SUBRES *sr = &dsv->res->subs[dsv->subresource];
    if (!sr->data || x >= sr->width || y >= sr->height)
        return;
    UINT8 *p = sr->data + (SIZE_T)y * sr->row_pitch;
    float cz = d10_clamp01(z);
    if (dsv->format == DXGI_FORMAT_D32_FLOAT) {
        ((float *)p)[x] = cz;
    } else if (dsv->format == DXGI_FORMAT_D24_UNORM_S8_UINT) {
        UINT32 *wp = &((UINT32 *)p)[x];
        UINT32 d24 = (UINT32)(cz * 16777215.0f + 0.5f) & 0x00FFFFFFu;
        *wp = (*wp & 0xFF000000u) | d24;
    } else if (dsv->format == DXGI_FORMAT_D16_UNORM) {
        ((UINT16 *)p)[x] = (UINT16)(cz * 65535.0f + 0.5f);
    }
}

static void d10_blend_factor_rgb(D3D10_DDI_BLEND bf, const float src[4], const float dst[4],
                                 const float cf[4], float out[3]) {
    switch (bf) {
    case D3D10_DDI_BLEND_ZERO:             out[0]=0; out[1]=0; out[2]=0; break;
    case D3D10_DDI_BLEND_ONE:              out[0]=1; out[1]=1; out[2]=1; break;
    case D3D10_DDI_BLEND_SRC_COLOR:        out[0]=src[0]; out[1]=src[1]; out[2]=src[2]; break;
    case D3D10_DDI_BLEND_INV_SRC_COLOR:    out[0]=1-src[0]; out[1]=1-src[1]; out[2]=1-src[2]; break;
    case D3D10_DDI_BLEND_SRC_ALPHA:        out[0]=out[1]=out[2]=src[3]; break;
    case D3D10_DDI_BLEND_INV_SRC_ALPHA:    out[0]=out[1]=out[2]=1-src[3]; break;
    case D3D10_DDI_BLEND_DEST_ALPHA:       out[0]=out[1]=out[2]=dst[3]; break;
    case D3D10_DDI_BLEND_INV_DEST_ALPHA:   out[0]=out[1]=out[2]=1-dst[3]; break;
    case D3D10_DDI_BLEND_DEST_COLOR:       out[0]=dst[0]; out[1]=dst[1]; out[2]=dst[2]; break;
    case D3D10_DDI_BLEND_INV_DEST_COLOR:   out[0]=1-dst[0]; out[1]=1-dst[1]; out[2]=1-dst[2]; break;
    case D3D10_DDI_BLEND_BLEND_FACTOR:     out[0]=cf[0]; out[1]=cf[1]; out[2]=cf[2]; break;
    case D3D10_DDI_BLEND_INVBLEND_FACTOR:  out[0]=1-cf[0]; out[1]=1-cf[1]; out[2]=1-cf[2]; break;
    default:                               out[0]=1; out[1]=1; out[2]=1; break;
    }
}

static float d10_blend_factor_a(D3D10_DDI_BLEND bf, const float src[4], const float dst[4],
                                const float cf[4]) {
    switch (bf) {
    case D3D10_DDI_BLEND_ZERO:             return 0.0f;
    case D3D10_DDI_BLEND_ONE:              return 1.0f;
    case D3D10_DDI_BLEND_SRC_ALPHA:
    case D3D10_DDI_BLEND_SRC_COLOR:        return src[3];
    case D3D10_DDI_BLEND_INV_SRC_ALPHA:
    case D3D10_DDI_BLEND_INV_SRC_COLOR:    return 1.0f - src[3];
    case D3D10_DDI_BLEND_DEST_ALPHA:
    case D3D10_DDI_BLEND_DEST_COLOR:       return dst[3];
    case D3D10_DDI_BLEND_INV_DEST_ALPHA:
    case D3D10_DDI_BLEND_INV_DEST_COLOR:   return 1.0f - dst[3];
    case D3D10_DDI_BLEND_BLEND_FACTOR:     return cf[3];
    case D3D10_DDI_BLEND_INVBLEND_FACTOR:  return 1.0f - cf[3];
    default:                               return 1.0f;
    }
}

static float d10_blend_op(D3D10_DDI_BLEND_OP op, float a, float b) {
    switch (op) {
    case D3D10_DDI_BLEND_OP_SUBTRACT:     return a - b;
    case D3D10_DDI_BLEND_OP_REV_SUBTRACT: return b - a;
    case D3D10_DDI_BLEND_OP_MIN:          return (a < b) ? a : b;
    case D3D10_DDI_BLEND_OP_MAX:          return (a > b) ? a : b;
    case D3D10_DDI_BLEND_OP_ADD:
    default:                              return a + b;
    }
}

/* ---- Input Assembler vertex fetch + VS + Clip + Rasterizer + PS + OM ---- */

typedef struct D10_CLIP_VERT {
    DXBC_VEC4 attrs[16]; /* attrs[0] = SV_POSITION, attrs[1..15] = VS outputs */
    UINT      num_attrs;
} D10_CLIP_VERT;

static void d10_fetch_vertex(G7D10_DEVICE *dev, UINT vertex_id, UINT instance_id,
                             DXBC_EXEC_STATE *vst) {
    d10_zero(vst->inputs, sizeof(vst->inputs));
    if (!dev->input_layout || dev->input_layout->magic != G7D10_MAGIC_LAYOUT)
        return;

    for (UINT i = 0u; i < dev->input_layout->count; ++i) {
        const D3D10DDIARG_INPUT_ELEMENT_DESC *el = &dev->input_layout->elems[i];
        if (el->InputSlot >= G7D10_MAX_VBS || el->InputRegister >= DXBC_MAX_INPUTS)
            continue;
        G7D10_RESOURCE *vb = dev->vbs[el->InputSlot];
        if (!vb || vb->magic != G7D10_MAGIC_RESOURCE || !vb->subs || !vb->subs[0].data)
            continue;
        UINT stride = dev->vb_strides[el->InputSlot];
        UINT idx = (el->InputSlotClass == D3D10_DDI_INPUT_PER_INSTANCE_DATA)
                       ? ((el->InstanceDataStepRate > 0u) ? (instance_id / el->InstanceDataStepRate) : 0u)
                       : vertex_id;
        UINT64 off = (UINT64)dev->vb_offsets[el->InputSlot] + (UINT64)idx * stride + el->AlignedByteOffset;
        UINT bpp = d10_fmt_bpp(el->Format);
        if (off + bpp > vb->subs[0].byte_size)
            continue;

        const UINT8 *p = vb->subs[0].data + off;
        DXBC_VEC4 *dst = &vst->inputs[el->InputRegister];
        dst->f[0] = 0.0f; dst->f[1] = 0.0f; dst->f[2] = 0.0f; dst->f[3] = 1.0f;

        switch (el->Format) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
            d10_copy(dst->f, p, 16u);
            break;
        case DXGI_FORMAT_R32G32B32_FLOAT:
            d10_copy(dst->f, p, 12u);
            break;
        case DXGI_FORMAT_R32G32_FLOAT:
            d10_copy(dst->f, p, 8u);
            break;
        case DXGI_FORMAT_R32_FLOAT:
            d10_copy(dst->f, p, 4u);
            break;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
            dst->f[0] = (float)p[0] * (1.0f / 255.0f);
            dst->f[1] = (float)p[1] * (1.0f / 255.0f);
            dst->f[2] = (float)p[2] * (1.0f / 255.0f);
            dst->f[3] = (float)p[3] * (1.0f / 255.0f);
            break;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
            dst->f[0] = (float)p[2] * (1.0f / 255.0f);
            dst->f[1] = (float)p[1] * (1.0f / 255.0f);
            dst->f[2] = (float)p[0] * (1.0f / 255.0f);
            dst->f[3] = (float)p[3] * (1.0f / 255.0f);
            break;
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
            d10_copy(dst->u, p, 16u);
            break;
        case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R32_SINT:
            d10_copy(dst->u, p, 4u);
            break;
        default:
            break;
        }
    }
}

static void d10_run_vs(G7D10_DEVICE *dev, UINT vertex_id, UINT instance_id, D10_CLIP_VERT *out_v) {
    DXBC_EXEC_STATE *vst = dev->vs_exec_buf;
    d10_zero(vst->outputs, sizeof(vst->outputs));
    d10_zero(vst->temps, sizeof(vst->temps));
    d10_fetch_vertex(dev, vertex_id, instance_id, vst);

    for (UINT i = 0u; i < G7D10_MAX_CBS; ++i) {
        G7D10_RESOURCE *cb = dev->vs_cbs[i];
        if (cb && cb->magic == G7D10_MAGIC_RESOURCE && cb->subs && cb->subs[0].data) {
            vst->cbs[i].data = cb->subs[0].data;
            vst->cbs[i].size_bytes = cb->subs[0].byte_size;
        } else {
            vst->cbs[i].data = NULL;
            vst->cbs[i].size_bytes = 0u;
        }
    }
    D10_SAMPLE_CTX sc = { dev->vs_srvs, dev->vs_samps };
    vst->sample_fn = d10_sample_cb;
    vst->sample_ctx = &sc;

    if (dev->vs && dev->vs->valid) {
        (void)dxbc_exec(&dev->vs->prog, vst);
        dev->stat_vs_inv++;
    } else {
        vst->outputs[0] = vst->inputs[0];
        vst->outputs[1] = vst->inputs[1];
    }

    UINT max_out = 2u;
    if (dev->vs && dev->vs->valid) {
        for (UINT r = 0u; r < 16u; ++r) {
            if (dev->vs->prog.outputs[r].declared && r + 1u > max_out)
                max_out = r + 1u;
        }
    }
    out_v->num_attrs = max_out;
    for (UINT r = 0u; r < max_out; ++r)
        out_v->attrs[r] = vst->outputs[r];
}

static D10_CLIP_VERT d10_lerp_vert(const D10_CLIP_VERT *a, const D10_CLIP_VERT *b, float t) {
    D10_CLIP_VERT r;
    r.num_attrs = a->num_attrs;
    for (UINT i = 0u; i < r.num_attrs; ++i) {
        for (UINT c = 0u; c < 4u; ++c)
            r.attrs[i].f[c] = a->attrs[i].f[c] + (b->attrs[i].f[c] - a->attrs[i].f[c]) * t;
    }
    return r;
}

/* Clip triangle against near plane z >= 0 and w >= eps; outputs 0..4 polygon vertices. */
static UINT d10_clip_near(const D10_CLIP_VERT in_tri[3], D10_CLIP_VERT out_poly[4]) {
    UINT count = 0u;
    for (UINT i = 0u; i < 3u; ++i) {
        const D10_CLIP_VERT *a = &in_tri[i];
        const D10_CLIP_VERT *b = &in_tri[(i + 1u) % 3u];
        float da = a->attrs[0].f[2]; /* z_clip >= 0 */
        float db = b->attrs[0].f[2];
        int ina = (da >= 0.0f && a->attrs[0].f[3] > 1e-6f);
        int inb = (db >= 0.0f && b->attrs[0].f[3] > 1e-6f);
        if (ina && count < 4u)
            out_poly[count++] = *a;
        if (ina != inb && count < 4u) {
            float denom = da - db;
            float t = (denom != 0.0f) ? (da / denom) : 0.0f;
            out_poly[count++] = d10_lerp_vert(a, b, d10_clamp01(t));
        }
    }
    return count;
}

static BOOLEAN d10_top_left_edge(float ax, float ay, float bx, float by) {
    float dy = by - ay;
    float dx = bx - ax;
    return (dy < 0.0f || (dy == 0.0f && dx > 0.0f)) ? TRUE : FALSE;
}

static void d10_raster_tri(G7D10_DEVICE *dev, const D10_CLIP_VERT *v0,
                           const D10_CLIP_VERT *v1, const D10_CLIP_VERT *v2) {
    if (dev->num_rtvs == 0u && !dev->dsv)
        return;

    G7D10_RTV *rtv0 = (dev->num_rtvs > 0u) ? dev->rtvs[0] : NULL;
    G7D10_SUBRES *rt_sr = NULL;
    if (rtv0 && rtv0->magic == G7D10_MAGIC_RTV && rtv0->res && rtv0->res->subs &&
        rtv0->subresource < rtv0->res->sub_count) {
        rt_sr = &rtv0->res->subs[rtv0->subresource];
    }
    G7D10_SUBRES *ds_sr = NULL;
    if (dev->dsv && dev->dsv->magic == G7D10_MAGIC_DSV && dev->dsv->res && dev->dsv->res->subs &&
        dev->dsv->subresource < dev->dsv->res->sub_count) {
        ds_sr = &dev->dsv->res->subs[dev->dsv->subresource];
    }
    UINT rt_w = rt_sr ? rt_sr->width : (ds_sr ? ds_sr->width : 0u);
    UINT rt_h = rt_sr ? rt_sr->height : (ds_sr ? ds_sr->height : 0u);
    if (rt_w == 0u || rt_h == 0u)
        return;

    D3D10_DDI_VIEWPORT vp;
    if (dev->num_viewports > 0u) {
        vp = dev->viewports[0];
    } else {
        vp.TopLeftX = 0.0f; vp.TopLeftY = 0.0f;
        vp.Width = (FLOAT)rt_w; vp.Height = (FLOAT)rt_h;
        vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    }

    float w0 = v0->attrs[0].f[3], w1 = v1->attrs[0].f[3], w2 = v2->attrs[0].f[3];
    if (w0 <= 1e-6f || w1 <= 1e-6f || w2 <= 1e-6f)
        return;
    float iw0 = 1.0f / w0, iw1 = 1.0f / w1, iw2 = 1.0f / w2;

    float sx0 = vp.TopLeftX + (v0->attrs[0].f[0] * iw0 + 1.0f) * 0.5f * vp.Width;
    float sy0 = vp.TopLeftY + (1.0f - v0->attrs[0].f[1] * iw0) * 0.5f * vp.Height;
    float sz0 = vp.MinDepth + (v0->attrs[0].f[2] * iw0) * (vp.MaxDepth - vp.MinDepth);

    float sx1 = vp.TopLeftX + (v1->attrs[0].f[0] * iw1 + 1.0f) * 0.5f * vp.Width;
    float sy1 = vp.TopLeftY + (1.0f - v1->attrs[0].f[1] * iw1) * 0.5f * vp.Height;
    float sz1 = vp.MinDepth + (v1->attrs[0].f[2] * iw1) * (vp.MaxDepth - vp.MinDepth);

    float sx2 = vp.TopLeftX + (v2->attrs[0].f[0] * iw2 + 1.0f) * 0.5f * vp.Width;
    float sy2 = vp.TopLeftY + (1.0f - v2->attrs[0].f[1] * iw2) * 0.5f * vp.Height;
    float sz2 = vp.MinDepth + (v2->attrs[0].f[2] * iw2) * (vp.MaxDepth - vp.MinDepth);

    /* Signed area in Y-down screen space: >0 is CW, <0 is CCW. */
    float area = (sx1 - sx0) * (sy2 - sy0) - (sy1 - sy0) * (sx2 - sx0);
    if (area == 0.0f)
        return;

    D3D10_DDI_CULL_MODE cull = D3D10_DDI_CULL_BACK;
    BOOL front_ccw = FALSE;
    BOOL scissor_en = FALSE;
    if (dev->rast && dev->rast->magic == G7D10_MAGIC_RAST) {
        cull = dev->rast->desc.CullMode;
        front_ccw = dev->rast->desc.FrontCounterClockwise;
        scissor_en = dev->rast->desc.ScissorEnable;
    }

    BOOLEAN is_cw = (area > 0.0f) ? TRUE : FALSE;
    BOOLEAN is_front = front_ccw ? (!is_cw) : is_cw;
    if (cull == D3D10_DDI_CULL_BACK && !is_front)
        return;
    if (cull == D3D10_DDI_CULL_FRONT && is_front)
        return;

    /* Flip orientation if CCW (area < 0) so all edge functions are >= 0 inside. */
    const D10_CLIP_VERT *pv0 = v0, *pv1 = v1, *pv2 = v2;
    if (area < 0.0f) {
        float t;
        t = sx1; sx1 = sx2; sx2 = t;
        t = sy1; sy1 = sy2; sy2 = t;
        t = sz1; sz1 = sz2; sz2 = t;
        t = iw1; iw1 = iw2; iw2 = t;
        pv1 = v2; pv2 = v1;
        area = -area;
    }
    float inv_area = 1.0f / area;

    /* Compute screen-space bounding box clamped to RT + viewport + scissor. */
    float fminx = sx0; if (sx1 < fminx) fminx = sx1; if (sx2 < fminx) fminx = sx2;
    float fmaxx = sx0; if (sx1 > fmaxx) fmaxx = sx1; if (sx2 > fmaxx) fmaxx = sx2;
    float fminy = sy0; if (sy1 < fminy) fminy = sy1; if (sy2 < fminy) fminy = sy2;
    float fmaxy = sy0; if (sy1 > fmaxy) fmaxy = sy1; if (sy2 > fmaxy) fmaxy = sy2;

    int min_x = (int)dxbc_floorf(fminx);
    int max_x = (int)dxbc_ceilf(fmaxx);
    int min_y = (int)dxbc_floorf(fminy);
    int max_y = (int)dxbc_ceilf(fmaxy);

    int vp_x0 = (int)dxbc_floorf(vp.TopLeftX);
    int vp_y0 = (int)dxbc_floorf(vp.TopLeftY);
    int vp_x1 = (int)dxbc_ceilf(vp.TopLeftX + vp.Width);
    int vp_y1 = (int)dxbc_ceilf(vp.TopLeftY + vp.Height);
    if (vp_x0 < 0) vp_x0 = 0;
    if (vp_y0 < 0) vp_y0 = 0;
    if (vp_x1 > (int)rt_w) vp_x1 = (int)rt_w;
    if (vp_y1 > (int)rt_h) vp_y1 = (int)rt_h;

    if (scissor_en && dev->num_scissors > 0u) {
        if (dev->scissors[0].left   > vp_x0) vp_x0 = (int)dev->scissors[0].left;
        if (dev->scissors[0].top    > vp_y0) vp_y0 = (int)dev->scissors[0].top;
        if (dev->scissors[0].right  < vp_x1) vp_x1 = (int)dev->scissors[0].right;
        if (dev->scissors[0].bottom < vp_y1) vp_y1 = (int)dev->scissors[0].bottom;
    }

    if (min_x < vp_x0) min_x = vp_x0;
    if (min_y < vp_y0) min_y = vp_y0;
    if (max_x > vp_x1) max_x = vp_x1;
    if (max_y > vp_y1) max_y = vp_y1;
    if (min_x >= max_x || min_y >= max_y)
        return;

    /* Top-left fill rule flags for edges (0->1), (1->2), (2->0). */
    BOOLEAN tl01 = d10_top_left_edge(sx0, sy0, sx1, sy1);
    BOOLEAN tl12 = d10_top_left_edge(sx1, sy1, sx2, sy2);
    BOOLEAN tl20 = d10_top_left_edge(sx2, sy2, sx0, sy0);

    /* Depth/blend state snapshot */
    BOOLEAN depth_en = (dev->depth_state && dev->depth_state->magic == G7D10_MAGIC_DEPTH)
                           ? (dev->depth_state->desc.DepthEnable ? TRUE : FALSE)
                           : FALSE;
    BOOLEAN depth_wr = (dev->depth_state && dev->depth_state->magic == G7D10_MAGIC_DEPTH)
                           ? (dev->depth_state->desc.DepthWriteMask == D3D10_DDI_DEPTH_WRITE_MASK_ALL)
                           : TRUE;
    D3D10_DDI_COMPARISON_FUNC depth_fn = (dev->depth_state && dev->depth_state->magic == G7D10_MAGIC_DEPTH)
                                             ? dev->depth_state->desc.DepthFunc
                                             : D3D10_DDI_COMPARISON_LESS;

    /* Setup PS constant buffers & sampler context once per triangle */
    DXBC_EXEC_STATE *pst = dev->ps_exec_buf;
    for (UINT i = 0u; i < G7D10_MAX_CBS; ++i) {
        G7D10_RESOURCE *cb = dev->ps_cbs[i];
        if (cb && cb->magic == G7D10_MAGIC_RESOURCE && cb->subs && cb->subs[0].data) {
            pst->cbs[i].data = cb->subs[0].data;
            pst->cbs[i].size_bytes = cb->subs[0].byte_size;
        } else {
            pst->cbs[i].data = NULL;
            pst->cbs[i].size_bytes = 0u;
        }
    }
    D10_SAMPLE_CTX sc = { dev->ps_srvs, dev->ps_samps };
    pst->sample_fn = d10_sample_cb;
    pst->sample_ctx = &sc;

    UINT nattrs = pv0->num_attrs;
    if (nattrs > 16u) nattrs = 16u;

    for (int py = min_y; py < max_y; ++py) {
        float y = (float)py + 0.5f;
        for (int px = min_x; px < max_x; ++px) {
            float x = (float)px + 0.5f;
            float e01 = (sx1 - sx0) * (y - sy0) - (sy1 - sy0) * (x - sx0);
            float e12 = (sx2 - sx1) * (y - sy1) - (sy2 - sy1) * (x - sx1);
            float e20 = (sx0 - sx2) * (y - sy2) - (sy0 - sy2) * (x - sx2);

            if (e01 < 0.0f || (e01 == 0.0f && !tl01)) continue;
            if (e12 < 0.0f || (e12 == 0.0f && !tl12)) continue;
            if (e20 < 0.0f || (e20 == 0.0f && !tl20)) continue;

            float b0 = e12 * inv_area;
            float b1 = e20 * inv_area;
            float b2 = e01 * inv_area;
            float z = b0 * sz0 + b1 * sz1 + b2 * sz2;

            if (depth_en && dev->dsv && !d10_compare_depth(depth_fn, z, d10_read_depth(dev->dsv, (UINT)px, (UINT)py)))
                continue;

            float inv_w_interp = b0 * iw0 + b1 * iw1 + b2 * iw2;
            float w_corr = (inv_w_interp > 1e-12f) ? (1.0f / inv_w_interp) : 1.0f;

            /* Populate PS inputs (v0 = SV_POSITION, v1.. = interpolated attributes) */
            pst->inputs[0].f[0] = x;
            pst->inputs[0].f[1] = y;
            pst->inputs[0].f[2] = z;
            pst->inputs[0].f[3] = inv_w_interp;

            for (UINT a = 1u; a < nattrs; ++a) {
                UINT mode = (dev->ps && dev->ps->valid) ? dev->ps->prog.inputs[a].interp_mode
                                                        : DXBC_INTERP_LINEAR;
                if (mode == DXBC_INTERP_CONSTANT) {
                    pst->inputs[a] = v0->attrs[a];
                } else if (mode == DXBC_INTERP_LINEAR_NOPERSPECTIVE ||
                           mode == DXBC_INTERP_LINEAR_NOPERSPECTIVE_CENTROID ||
                           mode == DXBC_INTERP_LINEAR_NOPERSPECTIVE_SAMPLE) {
                    for (UINT c = 0u; c < 4u; ++c) {
                        pst->inputs[a].f[c] = b0 * pv0->attrs[a].f[c] +
                                              b1 * pv1->attrs[a].f[c] +
                                              b2 * pv2->attrs[a].f[c];
                    }
                } else {
                    for (UINT c = 0u; c < 4u; ++c) {
                        pst->inputs[a].f[c] = (b0 * pv0->attrs[a].f[c] * iw0 +
                                               b1 * pv1->attrs[a].f[c] * iw1 +
                                               b2 * pv2->attrs[a].f[c] * iw2) * w_corr;
                    }
                }
            }

            if (dev->ps && dev->ps->valid) {
                (void)dxbc_exec(&dev->ps->prog, pst);
                dev->stat_ps_inv++;
                if (pst->discarded)
                    continue;
                if (pst->wrote_depth) {
                    z = pst->out_depth;
                    if (depth_en && dev->dsv && !d10_compare_depth(depth_fn, z, d10_read_depth(dev->dsv, (UINT)px, (UINT)py)))
                        continue;
                }
            } else {
                pst->outputs[0] = pst->inputs[1];
            }

            if (depth_en && depth_wr && dev->dsv)
                d10_write_depth(dev->dsv, (UINT)px, (UINT)py, z);
            dev->stat_pixels_passed++;

            /* Output Merger: write all bound RTVs */
            for (UINT r = 0u; r < dev->num_rtvs && r < G7D10_MAX_RTVS; ++r) {
                G7D10_RTV *rtv = dev->rtvs[r];
                if (!rtv || rtv->magic != G7D10_MAGIC_RTV || !rtv->res || !rtv->res->subs ||
                    rtv->subresource >= rtv->res->sub_count)
                    continue;
                G7D10_SUBRES *sr = &rtv->res->subs[rtv->subresource];
                if (!sr->data || (UINT)px >= sr->width || (UINT)py >= sr->height)
                    continue;

                UINT bpp = d10_fmt_bpp(rtv->format);
                UINT8 *dst_px = sr->data + (SIZE_T)py * sr->row_pitch + (SIZE_T)px * bpp;
                float src_col[4] = {
                    pst->outputs[r].f[0], pst->outputs[r].f[1],
                    pst->outputs[r].f[2], pst->outputs[r].f[3]
                };
                UINT8 wmask = D3D10_DDI_COLOR_WRITE_ENABLE_ALL;

                if (dev->blend && dev->blend->magic == G7D10_MAGIC_BLEND) {
                    UINT bi = dev->blend->desc.IndependentBlendEnable ? r : 0u;
                    const D3D10_DDI_RENDER_TARGET_BLEND_DESC1 *bd = &dev->blend->desc.RenderTarget[bi];
                    wmask = bd->RenderTargetWriteMask;
                    if (bd->BlendEnable) {
                        float dst_col[4], sf[3], df[3];
                        d10_read_pixel(rtv->format, dst_px, dst_col);
                        d10_blend_factor_rgb(bd->SrcBlend, src_col, dst_col, dev->blend_factor, sf);
                        d10_blend_factor_rgb(bd->DestBlend, src_col, dst_col, dev->blend_factor, df);
                        float sfa = d10_blend_factor_a(bd->SrcBlendAlpha, src_col, dst_col, dev->blend_factor);
                        float dfa = d10_blend_factor_a(bd->DestBlendAlpha, src_col, dst_col, dev->blend_factor);
                        for (int c = 0; c < 3; ++c)
                            src_col[c] = d10_clamp01(d10_blend_op(bd->BlendOp, src_col[c] * sf[c], dst_col[c] * df[c]));
                        src_col[3] = d10_clamp01(d10_blend_op(bd->BlendOpAlpha, src_col[3] * sfa, dst_col[3] * dfa));
                    }
                }
                d10_write_pixel(rtv->format, dst_px, src_col, wmask);
            }
        }
    }
}

static void d10_emit_clipped_tri(G7D10_DEVICE *dev, const D10_CLIP_VERT tri[3]) {
    D10_CLIP_VERT poly[4];
    UINT n = d10_clip_near(tri, poly);
    if (n < 3u)
        return;
    dev->stat_ia_prims++;
    d10_raster_tri(dev, &poly[0], &poly[1], &poly[2]);
    if (n == 4u)
        d10_raster_tri(dev, &poly[0], &poly[2], &poly[3]);
}

static void d10_draw_common(G7D10_DEVICE *dev, BOOLEAN indexed, UINT count,
                            UINT start_loc, INT base_vertex, UINT inst_count, UINT start_inst) {
    if (!dev || count == 0u || inst_count == 0u || !dev->vs_exec_buf || !dev->ps_exec_buf)
        return;
    if (dev->pred_query && dev->pred_query->magic == G7D10_MAGIC_QUERY) {
        BOOL qval = (dev->pred_query->value == 0u) ? FALSE : TRUE;
        if (qval == dev->pred_value)
            return;
    }

    const UINT8 *ib_data = NULL;
    UINT ib_bytes = 0u;
    UINT ib_stride = 2u;
    UINT32 cut_val = 0xFFFFu;
    if (indexed) {
        if (!dev->ib || dev->ib->magic != G7D10_MAGIC_RESOURCE || !dev->ib->subs || !dev->ib->subs[0].data)
            return;
        ib_data = dev->ib->subs[0].data;
        ib_bytes = dev->ib->subs[0].byte_size;
        if (dev->ib_format == DXGI_FORMAT_R32_UINT) {
            ib_stride = 4u;
            cut_val = 0xFFFFFFFFu;
        }
    }

    for (UINT inst = 0u; inst < inst_count; ++inst) {
        UINT cur_inst = start_inst + inst;
        if (dev->topology == D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
            for (UINT i = 0u; i + 2u < count; i += 3u) {
                D10_CLIP_VERT tri[3];
                BOOLEAN ok = TRUE;
                for (UINT k = 0u; k < 3u; ++k) {
                    UINT v_idx = start_loc + i + k;
                    if (indexed) {
                        UINT64 off = (UINT64)dev->ib_offset + (UINT64)v_idx * ib_stride;
                        if (off + ib_stride > ib_bytes) { ok = FALSE; break; }
                        UINT32 raw = (ib_stride == 4u)
                                         ? *(const UINT32 *)(ib_data + off)
                                         : (UINT32)(*(const UINT16 *)(ib_data + off));
                        if (raw == cut_val) { ok = FALSE; break; }
                        INT64 adj = (INT64)raw + (INT64)base_vertex;
                        if (adj < 0) { ok = FALSE; break; }
                        v_idx = (UINT)adj;
                    }
                    d10_run_vs(dev, v_idx, cur_inst, &tri[k]);
                    dev->stat_ia_verts++;
                }
                if (ok)
                    d10_emit_clipped_tri(dev, tri);
            }
        } else if (dev->topology == D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) {
            D10_CLIP_VERT ring[2];
            UINT have = 0u;
            for (UINT i = 0u; i < count; ++i) {
                UINT v_idx = start_loc + i;
                if (indexed) {
                    UINT64 off = (UINT64)dev->ib_offset + (UINT64)v_idx * ib_stride;
                    if (off + ib_stride > ib_bytes) break;
                    UINT32 raw = (ib_stride == 4u)
                                     ? *(const UINT32 *)(ib_data + off)
                                     : (UINT32)(*(const UINT16 *)(ib_data + off));
                    if (raw == cut_val) { have = 0u; continue; }
                    INT64 adj = (INT64)raw + (INT64)base_vertex;
                    if (adj < 0) { have = 0u; continue; }
                    v_idx = (UINT)adj;
                }
                D10_CLIP_VERT v;
                d10_run_vs(dev, v_idx, cur_inst, &v);
                dev->stat_ia_verts++;
                if (have < 2u) {
                    ring[have++] = v;
                } else {
                    D10_CLIP_VERT tri[3];
                    if ((have & 1u) == 0u) {
                        tri[0] = ring[0]; tri[1] = ring[1]; tri[2] = v;
                    } else {
                        tri[0] = ring[1]; tri[1] = ring[0]; tri[2] = v;
                    }
                    d10_emit_clipped_tri(dev, tri);
                    ring[0] = ring[1];
                    ring[1] = v;
                    have++;
                }
            }
        }
    }
}

/* ============================================================================
 * DXGI Base DDI Entry Points
 * ============================================================================ */

static HRESULT APIENTRY G7DxgiPresent(DXGI_DDI_ARG_PRESENT *p) {
    if (!p)
        return E_INVALIDARG;
    G7D10_DEVICE *dev = (G7D10_DEVICE *)p->hDevice;
    if (!dev || dev->magic != G7D10_MAGIC_DEVICE)
        return E_INVALIDARG;

    G7D10_RESOURCE *src = (G7D10_RESOURCE *)p->hSurfaceToPresent;
    G7D10_RESOURCE *dst = (G7D10_RESOURCE *)p->hDstResource;
    if (!src || src->magic != G7D10_MAGIC_RESOURCE || !src->subs ||
        p->SrcSubResourceIndex >= src->sub_count)
        return E_INVALIDARG;

    /* Ensure the presented surface has a real KMD VidMm allocation before PresentCb. */
    if (!src->subs[p->SrcSubResourceIndex].has_km_alloc && p->SrcSubResourceIndex == 0u)
        (void)d10_alloc_km_subres(dev, src, NULL);

    /* Sync CPU-rendered shadow surface into its KMD VidMm allocation (RGBA->BGRA). */
    HRESULT sync_hr = d10_sync_shadow_to_km(dev, src, p->SrcSubResourceIndex);
    if (FAILED(sync_hr))
        return sync_hr;

    D3DKMT_HANDLE h_src = src->subs[p->SrcSubResourceIndex].hAllocation;
    D3DKMT_HANDLE h_dst = 0u;
    if (dst && dst->magic == G7D10_MAGIC_RESOURCE && dst->subs &&
        p->DstSubResourceIndex < dst->sub_count) {
        h_dst = dst->subs[p->DstSubResourceIndex].hAllocation;
    }

    if (!dev->dxgi_cb.pfnPresentCb || !h_src)
        return E_INVALIDARG;

    DXGIDDICB_PRESENT cb;
    d10_zero(&cb, sizeof(cb));
    cb.hSrcAllocation = h_src;
    cb.hDstAllocation = h_dst;
    cb.pDXGIContext = p->pDXGIContext;
    cb.hContext = dev->hContext;
    cb.BroadcastContextCount = 0u;
    return dev->dxgi_cb.pfnPresentCb(dev->hRTDevice.handle, &cb);
}

static HRESULT APIENTRY G7DxgiGetGammaCaps(DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *p) {
    if (!p || !p->pGammaCapabilities)
        return E_INVALIDARG;
    d10_zero(p->pGammaCapabilities, sizeof(*p->pGammaCapabilities));
    p->pGammaCapabilities->ScaleAndOffsetSupported = FALSE;
    p->pGammaCapabilities->MaxConvertedValue = 1.0f;
    p->pGammaCapabilities->MinConvertedValue = 0.0f;
    p->pGammaCapabilities->NumGammaControlPoints = 256u;
    for (UINT i = 0u; i < 256u; ++i)
        p->pGammaCapabilities->ControlPointPositions[i] = (i == 255u) ? 1.0f : ((float)i / 255.0f);
    return S_OK;
}

static HRESULT APIENTRY G7DxgiSetDisplayMode(DXGI_DDI_ARG_SETDISPLAYMODE *p) {
    if (!p)
        return E_INVALIDARG;
    return S_OK;
}

static HRESULT APIENTRY G7DxgiSetResourcePriority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *p) {
    if (!p)
        return E_INVALIDARG;
    G7D10_RESOURCE *r = (G7D10_RESOURCE *)p->hResource;
    if (r && r->magic == G7D10_MAGIC_RESOURCE)
        r->priority = p->Priority;
    return S_OK;
}

static HRESULT APIENTRY G7DxgiQueryResourceResidency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *p) {
    if (!p || !p->pResources || !p->pStatus)
        return E_INVALIDARG;
    for (SIZE_T i = 0u; i < p->Resources; ++i)
        p->pStatus[i] = DXGI_DDI_RESIDENCY_FULLY_RESIDENT;
    return S_OK;
}

static HRESULT APIENTRY G7DxgiRotateResourceIdentities(DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *p) {
    if (!p || !p->pResources || p->Resources < 2u)
        return S_OK;
    G7D10_RESOURCE *first = (G7D10_RESOURCE *)p->pResources[0];
    if (!first || first->magic != G7D10_MAGIC_RESOURCE)
        return E_INVALIDARG;

    /* Cyclically rotate backing storage & KM handles in place: r[0] <- r[1] <- ... <- r[0]. */
    G7D10_SUBRES *saved_subs = first->subs;
    D3DKMT_HANDLE saved_km = first->hKMResource;
    BOOLEAN saved_has_km = first->has_km_resource;

    for (UINT i = 0u; i + 1u < p->Resources; ++i) {
        G7D10_RESOURCE *cur = (G7D10_RESOURCE *)p->pResources[i];
        G7D10_RESOURCE *nxt = (G7D10_RESOURCE *)p->pResources[i + 1u];
        if (!cur || !nxt || cur->magic != G7D10_MAGIC_RESOURCE || nxt->magic != G7D10_MAGIC_RESOURCE)
            return E_INVALIDARG;
        cur->subs = nxt->subs;
        cur->hKMResource = nxt->hKMResource;
        cur->has_km_resource = nxt->has_km_resource;
    }
    G7D10_RESOURCE *last = (G7D10_RESOURCE *)p->pResources[p->Resources - 1u];
    last->subs = saved_subs;
    last->hKMResource = saved_km;
    last->has_km_resource = saved_has_km;
    return S_OK;
}

static HRESULT APIENTRY G7DxgiBlt(DXGI_DDI_ARG_BLT *p) {
    if (!p)
        return E_INVALIDARG;
    G7D10_DEVICE *dev = (G7D10_DEVICE *)p->hDevice;
    G7D10_RESOURCE *dst = (G7D10_RESOURCE *)p->hDstResource;
    G7D10_RESOURCE *src = (G7D10_RESOURCE *)p->hSrcResource;
    if (!dev || dev->magic != G7D10_MAGIC_DEVICE ||
        !dst || dst->magic != G7D10_MAGIC_RESOURCE || !dst->subs ||
        !src || src->magic != G7D10_MAGIC_RESOURCE || !src->subs)
        return E_INVALIDARG;
    if (p->DstSubresource >= dst->sub_count || p->SrcSubresource >= src->sub_count)
        return E_INVALIDARG;

    G7D10_SUBRES *dsr = &dst->subs[p->DstSubresource];
    G7D10_SUBRES *ssr = &src->subs[p->SrcSubresource];
    if (src->opened_shared && ssr->has_km_alloc && ssr->data)
        (void)d10_sync_km_to_shadow(dev, src, p->SrcSubresource);
    if (!ssr->data || ssr->width == 0u || ssr->height == 0u)
        return S_OK;

    UINT dx0 = p->DstLeft, dy0 = p->DstTop, dx1 = p->DstRight, dy1 = p->DstBottom;
    if (dsr->width > 0u && dx1 > dsr->width)  dx1 = dsr->width;
    if (dsr->height > 0u && dy1 > dsr->height) dy1 = dsr->height;
    if (dx0 >= dx1 || dy0 >= dy1)
        return S_OK;

    UINT dw = dx1 - dx0;
    UINT dh = dy1 - dy0;
    UINT sbpp = d10_fmt_bpp(src->format);
    UINT dbpp = d10_fmt_bpp(dst->format);

    /* For KMD-backed destinations (including opened shared DWM redirection surfaces),
     * lock the KMD allocation and update ONLY [dx0..dx1, dy0..dy1] directly so pixels
     * outside the blt rect (e.g. window chrome) are preserved intact. */
    if (dsr->has_km_alloc && dsr->hAllocation != 0u && dsr->row_pitch > 0u &&
        dev->kt_cb.pfnLockCb && dev->kt_cb.pfnUnlockCb) {
        D3DDDICB_LOCK lk;
        d10_zero(&lk, sizeof(lk));
        lk.hAllocation = dsr->hAllocation;
        lk.Flags.LockEntire = 1u;
        if (SUCCEEDED(dev->kt_cb.pfnLockCb(dev->hRTDevice.handle, &lk)) && lk.pData) {
            UINT8 *km_dst = (UINT8 *)lk.pData;
            DXGI_FORMAT km_fmt = (dst->format == DXGI_FORMAT_B8G8R8X8_UNORM ||
                                  dst->format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB)
                                     ? DXGI_FORMAT_B8G8R8X8_UNORM
                                     : DXGI_FORMAT_B8G8R8A8_UNORM;
            for (UINT y = 0u; y < dh; ++y) {
                for (UINT x = 0u; x < dw; ++x) {
                    UINT sx, sy;
                    switch (p->Rotate) {
                    case DXGI_DDI_MODE_ROTATION_ROTATE90:
                        sx = (y * ssr->width) / dh;
                        sy = ((dw - 1u - x) * ssr->height) / dw;
                        break;
                    case DXGI_DDI_MODE_ROTATION_ROTATE180:
                        sx = ((dw - 1u - x) * ssr->width) / dw;
                        sy = ((dh - 1u - y) * ssr->height) / dh;
                        break;
                    case DXGI_DDI_MODE_ROTATION_ROTATE270:
                        sx = ((dh - 1u - y) * ssr->width) / dh;
                        sy = (x * ssr->height) / dw;
                        break;
                    default:
                        sx = (x * ssr->width) / dw;
                        sy = (y * ssr->height) / dh;
                        break;
                    }
                    if (sx >= ssr->width)  sx = ssr->width - 1u;
                    if (sy >= ssr->height) sy = ssr->height - 1u;
                    float col[4];
                    d10_read_pixel(src->format,
                                   ssr->data + (SIZE_T)sy * ssr->row_pitch + (SIZE_T)sx * sbpp,
                                   col);
                    d10_write_pixel(km_fmt,
                                    km_dst + (SIZE_T)(dy0 + y) * dsr->row_pitch +
                                    (SIZE_T)(dx0 + x) * 4u,
                                    col, D3D10_DDI_COLOR_WRITE_ENABLE_ALL);
                    if (dsr->data) {
                        d10_write_pixel(dst->format,
                                        dsr->data + (SIZE_T)(dy0 + y) * dsr->row_pitch +
                                        (SIZE_T)(dx0 + x) * dbpp,
                                        col, D3D10_DDI_COLOR_WRITE_ENABLE_ALL);
                    }
                }
            }
            D3DDDICB_UNLOCK ulk;
            d10_zero(&ulk, sizeof(ulk));
            ulk.NumAllocations = 1u;
            ulk.phAllocations = &dsr->hAllocation;
            (void)dev->kt_cb.pfnUnlockCb(dev->hRTDevice.handle, &ulk);
            d10_mark_kmd_cpu_dirty(dev, dsr->hAllocation);
            return S_OK;
        }
    }

    if (!dsr->data)
        return S_OK;

    for (UINT y = 0u; y < dh; ++y) {
        for (UINT x = 0u; x < dw; ++x) {
            UINT sx, sy;
            switch (p->Rotate) {
            case DXGI_DDI_MODE_ROTATION_ROTATE90:
                sx = (y * ssr->width) / dh;
                sy = ((dw - 1u - x) * ssr->height) / dw;
                break;
            case DXGI_DDI_MODE_ROTATION_ROTATE180:
                sx = ((dw - 1u - x) * ssr->width) / dw;
                sy = ((dh - 1u - y) * ssr->height) / dh;
                break;
            case DXGI_DDI_MODE_ROTATION_ROTATE270:
                sx = ((dh - 1u - y) * ssr->width) / dh;
                sy = (x * ssr->height) / dw;
                break;
            default:
                sx = (x * ssr->width) / dw;
                sy = (y * ssr->height) / dh;
                break;
            }
            if (sx >= ssr->width)  sx = ssr->width - 1u;
            if (sy >= ssr->height) sy = ssr->height - 1u;
            float col[4];
            d10_read_pixel(src->format, ssr->data + (SIZE_T)sy * ssr->row_pitch + (SIZE_T)sx * sbpp, col);
            d10_write_pixel(dst->format,
                            dsr->data + (SIZE_T)(dy0 + y) * dsr->row_pitch + (SIZE_T)(dx0 + x) * dbpp,
                            col, D3D10_DDI_COLOR_WRITE_ENABLE_ALL);
        }
    }
    if (dsr->has_km_alloc)
        (void)d10_sync_shadow_to_km(dev, dst, p->DstSubresource);
    return S_OK;
}

static HRESULT APIENTRY G7DxgiResolveSharedResource(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE *p) {
    if (!p)
        return E_INVALIDARG;
    G7D10_DEVICE *dev = (G7D10_DEVICE *)p->hDevice;
    G7D10_RESOURCE *res = (G7D10_RESOURCE *)p->hResource;
    if (!dev || dev->magic != G7D10_MAGIC_DEVICE || !res || res->magic != G7D10_MAGIC_RESOURCE)
        return E_INVALIDARG;
    if (res->sub_count > 0u)
        (void)d10_sync_shadow_to_km(dev, res, 0u);
    return S_OK;
}

/* ============================================================================
 * D3D10 / D3D10.1 / D3D11 Device DDI Entry Points
 * ============================================================================ */

static VOID APIENTRY G7D10Draw(D3D10DDI_HDEVICE hDev, UINT VertexCount, UINT StartVertexLocation) {
    d10_draw_common(d10_dev(hDev), FALSE, VertexCount, StartVertexLocation, 0, 1u, 0u);
}

static VOID APIENTRY G7D10DrawIndexed(D3D10DDI_HDEVICE hDev, UINT IndexCount,
                                      UINT StartIndexLocation, INT BaseVertexLocation) {
    d10_draw_common(d10_dev(hDev), TRUE, IndexCount, StartIndexLocation, BaseVertexLocation, 1u, 0u);
}

static VOID APIENTRY G7D10DrawInstanced(D3D10DDI_HDEVICE hDev, UINT VertexCountPerInstance,
                                        UINT InstanceCount, UINT StartVertexLocation,
                                        UINT StartInstanceLocation) {
    d10_draw_common(d10_dev(hDev), FALSE, VertexCountPerInstance, StartVertexLocation,
                    0, InstanceCount, StartInstanceLocation);
}

static VOID APIENTRY G7D10DrawIndexedInstanced(D3D10DDI_HDEVICE hDev, UINT IndexCountPerInstance,
                                               UINT InstanceCount, UINT StartIndexLocation,
                                               INT BaseVertexLocation, UINT StartInstanceLocation) {
    d10_draw_common(d10_dev(hDev), TRUE, IndexCountPerInstance, StartIndexLocation,
                    BaseVertexLocation, InstanceCount, StartInstanceLocation);
}

static VOID APIENTRY G7D10DrawAuto(D3D10DDI_HDEVICE hDev) { (void)hDev; }
static VOID APIENTRY G7D11DrawInstancedIndirect(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hBuf, UINT Off) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    G7D10_RESOURCE *r = (G7D10_RESOURCE *)hBuf.pDrvPrivate;
    if (!dev || !r || r->magic != G7D10_MAGIC_RESOURCE || !r->subs || !r->subs[0].data)
        return;
    if ((UINT64)Off + 16u > r->subs[0].byte_size)
        return;
    const UINT *a = (const UINT *)(r->subs[0].data + Off);
    d10_draw_common(dev, FALSE, a[0], a[2], 0, a[1], a[3]);
}
static VOID APIENTRY G7D11DrawIndexedInstancedIndirect(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hBuf, UINT Off) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    G7D10_RESOURCE *r = (G7D10_RESOURCE *)hBuf.pDrvPrivate;
    if (!dev || !r || r->magic != G7D10_MAGIC_RESOURCE || !r->subs || !r->subs[0].data)
        return;
    if ((UINT64)Off + 20u > r->subs[0].byte_size)
        return;
    const UINT *a = (const UINT *)(r->subs[0].data + Off);
    d10_draw_common(dev, TRUE, a[0], a[2], (INT)a[3], a[1], a[4]);
}

static VOID APIENTRY G7D10IaSetTopology(D3D10DDI_HDEVICE hDev, D3D10_DDI_PRIMITIVE_TOPOLOGY topo) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (dev) dev->topology = topo;
}

static VOID APIENTRY G7D10IaSetInputLayout(D3D10DDI_HDEVICE hDev, D3D10DDI_HELEMENTLAYOUT hLayout) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (dev) dev->input_layout = (G7D10_LAYOUT *)hLayout.pDrvPrivate;
}

static VOID APIENTRY G7D10IaSetVertexBuffers(D3D10DDI_HDEVICE hDev, UINT StartSlot, UINT NumBuffers,
                                             CONST D3D10DDI_HRESOURCE *phBuffers,
                                             CONST UINT *pStrides, CONST UINT *pOffsets) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;
    for (UINT i = 0u; i < NumBuffers && (StartSlot + i) < G7D10_MAX_VBS; ++i) {
        dev->vbs[StartSlot + i] = phBuffers ? (G7D10_RESOURCE *)phBuffers[i].pDrvPrivate : NULL;
        dev->vb_strides[StartSlot + i] = pStrides ? pStrides[i] : 0u;
        dev->vb_offsets[StartSlot + i] = pOffsets ? pOffsets[i] : 0u;
    }
}

static VOID APIENTRY G7D10IaSetIndexBuffer(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hBuf,
                                           DXGI_FORMAT fmt, UINT Offset) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;
    dev->ib = (G7D10_RESOURCE *)hBuf.pDrvPrivate;
    dev->ib_format = fmt;
    dev->ib_offset = Offset;
}

static VOID APIENTRY G7D10VsSetShader(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (dev) dev->vs = (G7D10_SHADER *)hSh.pDrvPrivate;
}
static VOID APIENTRY G7D10PsSetShader(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (dev) dev->ps = (G7D10_SHADER *)hSh.pDrvPrivate;
}
static VOID APIENTRY G7D10GsSetShader(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (dev) dev->gs = (G7D10_SHADER *)hSh.pDrvPrivate;
}
static VOID APIENTRY G7D11HsSetShader(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (dev) dev->hs = (G7D10_SHADER *)hSh.pDrvPrivate;
}
static VOID APIENTRY G7D11DsSetShader(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (dev) dev->ds = (G7D10_SHADER *)hSh.pDrvPrivate;
}
static VOID APIENTRY G7D11CsSetShader(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (dev) dev->cs = (G7D10_SHADER *)hSh.pDrvPrivate;
}
static VOID APIENTRY G7D11VsSetShaderWithIfaces(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh,
                                                UINT n, CONST UINT *a, CONST D3D11DDIARG_POINTERDATA *b) {
    (void)n; (void)a; (void)b; G7D10VsSetShader(hDev, hSh);
}
static VOID APIENTRY G7D11PsSetShaderWithIfaces(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh,
                                                UINT n, CONST UINT *a, CONST D3D11DDIARG_POINTERDATA *b) {
    (void)n; (void)a; (void)b; G7D10PsSetShader(hDev, hSh);
}
static VOID APIENTRY G7D11GsSetShaderWithIfaces(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh,
                                                UINT n, CONST UINT *a, CONST D3D11DDIARG_POINTERDATA *b) {
    (void)n; (void)a; (void)b; G7D10GsSetShader(hDev, hSh);
}
static VOID APIENTRY G7D11HsSetShaderWithIfaces(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh,
                                                UINT n, CONST UINT *a, CONST D3D11DDIARG_POINTERDATA *b) {
    (void)n; (void)a; (void)b; G7D11HsSetShader(hDev, hSh);
}
static VOID APIENTRY G7D11DsSetShaderWithIfaces(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh,
                                                UINT n, CONST UINT *a, CONST D3D11DDIARG_POINTERDATA *b) {
    (void)n; (void)a; (void)b; G7D11DsSetShader(hDev, hSh);
}
static VOID APIENTRY G7D11CsSetShaderWithIfaces(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh,
                                                UINT n, CONST UINT *a, CONST D3D11DDIARG_POINTERDATA *b) {
    (void)n; (void)a; (void)b; G7D11CsSetShader(hDev, hSh);
}

static VOID APIENTRY G7D10VsSetConstantBuffers(D3D10DDI_HDEVICE hDev, UINT Start, UINT Num,
                                               CONST D3D10DDI_HRESOURCE *phBufs) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;
    for (UINT i = 0u; i < Num && (Start + i) < G7D10_MAX_CBS; ++i)
        dev->vs_cbs[Start + i] = phBufs ? (G7D10_RESOURCE *)phBufs[i].pDrvPrivate : NULL;
}
static VOID APIENTRY G7D10PsSetConstantBuffers(D3D10DDI_HDEVICE hDev, UINT Start, UINT Num,
                                               CONST D3D10DDI_HRESOURCE *phBufs) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;
    for (UINT i = 0u; i < Num && (Start + i) < G7D10_MAX_CBS; ++i)
        dev->ps_cbs[Start + i] = phBufs ? (G7D10_RESOURCE *)phBufs[i].pDrvPrivate : NULL;
}
static VOID APIENTRY G7D10NopSetConstantBuffers(D3D10DDI_HDEVICE hDev, UINT Start, UINT Num,
                                                CONST D3D10DDI_HRESOURCE *phBufs) {
    (void)hDev; (void)Start; (void)Num; (void)phBufs;
}

static VOID APIENTRY G7D10VsSetShaderResources(D3D10DDI_HDEVICE hDev, UINT Start, UINT Num,
                                               CONST D3D10DDI_HSHADERRESOURCEVIEW *phViews) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;
    for (UINT i = 0u; i < Num && (Start + i) < G7D10_MAX_SRVS; ++i)
        dev->vs_srvs[Start + i] = phViews ? (G7D10_SRV *)phViews[i].pDrvPrivate : NULL;
}
static VOID APIENTRY G7D10PsSetShaderResources(D3D10DDI_HDEVICE hDev, UINT Start, UINT Num,
                                               CONST D3D10DDI_HSHADERRESOURCEVIEW *phViews) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;
    for (UINT i = 0u; i < Num && (Start + i) < G7D10_MAX_SRVS; ++i)
        dev->ps_srvs[Start + i] = phViews ? (G7D10_SRV *)phViews[i].pDrvPrivate : NULL;
}
static VOID APIENTRY G7D10NopSetShaderResources(D3D10DDI_HDEVICE hDev, UINT Start, UINT Num,
                                                CONST D3D10DDI_HSHADERRESOURCEVIEW *phViews) {
    (void)hDev; (void)Start; (void)Num; (void)phViews;
}

static VOID APIENTRY G7D10VsSetSamplers(D3D10DDI_HDEVICE hDev, UINT Start, UINT Num,
                                        CONST D3D10DDI_HSAMPLER *phSamps) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;
    for (UINT i = 0u; i < Num && (Start + i) < G7D10_MAX_SAMPLERS; ++i)
        dev->vs_samps[Start + i] = phSamps ? (G7D10_SAMPLER *)phSamps[i].pDrvPrivate : NULL;
}
static VOID APIENTRY G7D10PsSetSamplers(D3D10DDI_HDEVICE hDev, UINT Start, UINT Num,
                                        CONST D3D10DDI_HSAMPLER *phSamps) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;
    for (UINT i = 0u; i < Num && (Start + i) < G7D10_MAX_SAMPLERS; ++i)
        dev->ps_samps[Start + i] = phSamps ? (G7D10_SAMPLER *)phSamps[i].pDrvPrivate : NULL;
}
static VOID APIENTRY G7D10NopSetSamplers(D3D10DDI_HDEVICE hDev, UINT Start, UINT Num,
                                         CONST D3D10DDI_HSAMPLER *phSamps) {
    (void)hDev; (void)Start; (void)Num; (void)phSamps;
}

static VOID APIENTRY G7D10SetRenderTargets(D3D10DDI_HDEVICE hDev,
                                           CONST D3D10DDI_HRENDERTARGETVIEW *phRTVs,
                                           UINT NumViews, UINT ClearSlots,
                                           D3D10DDI_HDEPTHSTENCILVIEW hDSV) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;
    for (UINT i = 0u; i < NumViews && i < G7D10_MAX_RTVS; ++i)
        dev->rtvs[i] = phRTVs ? (G7D10_RTV *)phRTVs[i].pDrvPrivate : NULL;
    for (UINT i = NumViews; i < NumViews + ClearSlots && i < G7D10_MAX_RTVS; ++i)
        dev->rtvs[i] = NULL;
    dev->num_rtvs = (NumViews <= G7D10_MAX_RTVS) ? NumViews : G7D10_MAX_RTVS;
    dev->dsv = (G7D10_DSV *)hDSV.pDrvPrivate;
}

static VOID APIENTRY G7D11SetRenderTargets(D3D10DDI_HDEVICE hDev,
                                           CONST D3D10DDI_HRENDERTARGETVIEW *phRTVs,
                                           UINT NumRTVs, UINT ClearSlots,
                                           D3D10DDI_HDEPTHSTENCILVIEW hDSV,
                                           CONST D3D11DDI_HUNORDEREDACCESSVIEW *phUAVs,
                                           CONST UINT *pUAVInitialCounts,
                                           UINT UAVStartSlot, UINT NumUAVs,
                                           UINT UAVRangeStart, UINT UAVRangeSize) {
    (void)phUAVs; (void)pUAVInitialCounts; (void)UAVStartSlot;
    (void)NumUAVs; (void)UAVRangeStart; (void)UAVRangeSize;
    G7D10SetRenderTargets(hDev, phRTVs, NumRTVs, ClearSlots, hDSV);
}

static VOID APIENTRY G7D10SetBlendState(D3D10DDI_HDEVICE hDev, D3D10DDI_HBLENDSTATE hState,
                                        CONST FLOAT BlendFactor[4], UINT SampleMask) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;
    dev->blend = (G7D10_BLEND *)hState.pDrvPrivate;
    if (BlendFactor) {
        for (int i = 0; i < 4; ++i) dev->blend_factor[i] = BlendFactor[i];
    }
    dev->sample_mask = SampleMask;
}

static VOID APIENTRY G7D10SetDepthStencilState(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILSTATE hState,
                                               UINT StencilRef) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;
    dev->depth_state = (G7D10_DEPTH *)hState.pDrvPrivate;
    dev->stencil_ref = StencilRef;
}

static VOID APIENTRY G7D10SetRasterizerState(D3D10DDI_HDEVICE hDev, D3D10DDI_HRASTERIZERSTATE hState) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (dev) dev->rast = (G7D10_RAST *)hState.pDrvPrivate;
}

static VOID APIENTRY G7D10SetViewports(D3D10DDI_HDEVICE hDev, UINT NumVPs, UINT ClearVPs,
                                       CONST D3D10_DDI_VIEWPORT *pVPs) {
    (void)ClearVPs;
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;
    UINT n = (NumVPs <= G7D10_MAX_VIEWPORTS) ? NumVPs : G7D10_MAX_VIEWPORTS;
    if (pVPs && n > 0u)
        d10_copy(dev->viewports, pVPs, n * sizeof(D3D10_DDI_VIEWPORT));
    dev->num_viewports = n;
}

static VOID APIENTRY G7D10SetScissorRects(D3D10DDI_HDEVICE hDev, UINT NumRects, UINT ClearRects,
                                          CONST D3D10_DDI_RECT *pRects) {
    (void)ClearRects;
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;
    UINT n = (NumRects <= G7D10_MAX_SCISSORS) ? NumRects : G7D10_MAX_SCISSORS;
    if (pRects && n > 0u)
        d10_copy(dev->scissors, pRects, n * sizeof(D3D10_DDI_RECT));
    dev->num_scissors = n;
}

static VOID APIENTRY G7D10ClearRenderTargetView(D3D10DDI_HDEVICE hDev, D3D10DDI_HRENDERTARGETVIEW hRTV,
                                                FLOAT ColorRGBA[4]) {
    (void)hDev;
    G7D10_RTV *rtv = (G7D10_RTV *)hRTV.pDrvPrivate;
    if (!rtv || rtv->magic != G7D10_MAGIC_RTV || !rtv->res || !rtv->res->subs ||
        rtv->subresource >= rtv->res->sub_count || !ColorRGBA)
        return;
    G7D10_SUBRES *sr = &rtv->res->subs[rtv->subresource];
    if (!sr->data)
        return;
    UINT bpp = d10_fmt_bpp(rtv->format);
    for (UINT y = 0u; y < sr->height; ++y) {
        UINT8 *row = sr->data + (SIZE_T)y * sr->row_pitch;
        for (UINT x = 0u; x < sr->width; ++x)
            d10_write_pixel(rtv->format, row + (SIZE_T)x * bpp, ColorRGBA, D3D10_DDI_COLOR_WRITE_ENABLE_ALL);
    }
}

static VOID APIENTRY G7D10ClearDepthStencilView(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILVIEW hDSV,
                                                UINT Flags, FLOAT Depth, UINT8 Stencil) {
    (void)hDev;
    G7D10_DSV *dsv = (G7D10_DSV *)hDSV.pDrvPrivate;
    if (!dsv || dsv->magic != G7D10_MAGIC_DSV || !dsv->res || !dsv->res->subs ||
        dsv->subresource >= dsv->res->sub_count)
        return;
    G7D10_SUBRES *sr = &dsv->res->subs[dsv->subresource];
    if (!sr->data)
        return;

    float cz = d10_clamp01(Depth);
    for (UINT y = 0u; y < sr->height; ++y) {
        UINT8 *row = sr->data + (SIZE_T)y * sr->row_pitch;
        for (UINT x = 0u; x < sr->width; ++x) {
            if (dsv->format == DXGI_FORMAT_D32_FLOAT) {
                if (Flags & D3D10_DDI_CLEAR_DEPTH)
                    ((float *)row)[x] = cz;
            } else if (dsv->format == DXGI_FORMAT_D24_UNORM_S8_UINT) {
                UINT32 *wp = &((UINT32 *)row)[x];
                UINT32 v = *wp;
                if (Flags & D3D10_DDI_CLEAR_DEPTH)
                    v = (v & 0xFF000000u) | ((UINT32)(cz * 16777215.0f + 0.5f) & 0x00FFFFFFu);
                if (Flags & D3D10_DDI_CLEAR_STENCIL)
                    v = (v & 0x00FFFFFFu) | ((UINT32)Stencil << 24);
                *wp = v;
            } else if (dsv->format == DXGI_FORMAT_D16_UNORM) {
                if (Flags & D3D10_DDI_CLEAR_DEPTH)
                    ((UINT16 *)row)[x] = (UINT16)(cz * 65535.0f + 0.5f);
            }
        }
    }
}

/* ---- Resource creation, mapping, copying, and destruction ---- */

static SIZE_T APIENTRY G7D10CalcPrivateResourceSize(D3D10DDI_HDEVICE hDev,
                                                    CONST D3D10DDIARG_CREATERESOURCE *pDesc) {
    (void)hDev; (void)pDesc;
    return sizeof(G7D10_RESOURCE);
}

static SIZE_T APIENTRY G7D11CalcPrivateResourceSize(D3D10DDI_HDEVICE hDev,
                                                    CONST D3D11DDIARG_CREATERESOURCE *pDesc) {
    (void)hDev; (void)pDesc;
    return sizeof(G7D10_RESOURCE);
}

static SIZE_T APIENTRY G7D10CalcPrivateOpenedResourceSize(D3D10DDI_HDEVICE hDev,
                                                          CONST D3D10DDIARG_OPENRESOURCE *pDesc) {
    (void)hDev; (void)pDesc;
    return sizeof(G7D10_RESOURCE);
}

static void d10_create_resource_common(G7D10_DEVICE *dev,
                                       CONST D3D10DDI_MIPINFO *pMipInfoList,
                                       CONST D3D10_DDIARG_SUBRESOURCE_UP *pInitialDataUP,
                                       D3D10DDIRESOURCE_TYPE dim, UINT usage, UINT bind_flags,
                                       UINT map_flags, UINT misc_flags, DXGI_FORMAT format,
                                       UINT mip_levels, UINT array_size,
                                       DXGI_DDI_PRIMARY_DESC *pPrimaryDesc, UINT byte_stride,
                                       D3D10DDI_HRESOURCE hResource, D3D10DDI_HRTRESOURCE hRTResource) {
    G7D10_RESOURCE *res = (G7D10_RESOURCE *)hResource.pDrvPrivate;
    if (!dev || !res || !pMipInfoList) {
        d10_set_error(dev, E_INVALIDARG);
        return;
    }

    d10_zero(res, sizeof(*res));
    res->magic = G7D10_MAGIC_RESOURCE;
    res->hRTResource = hRTResource;
    res->dim = dim;
    res->format = format;
    res->usage = usage;
    res->bind_flags = bind_flags;
    res->map_flags = map_flags;
    res->misc_flags = misc_flags;
    res->mip_levels = (mip_levels > 0u) ? mip_levels : 1u;
    res->array_size = (array_size > 0u) ? array_size : 1u;
    res->byte_stride = byte_stride;

    UINT sub_count = res->mip_levels * res->array_size;
    if (sub_count == 0u || sub_count > G7D10_MAX_SUBRES) {
        d10_set_error(dev, E_INVALIDARG);
        return;
    }

    res->subs = (G7D10_SUBRES *)d10_alloc(sub_count * sizeof(G7D10_SUBRES));
    if (!res->subs) {
        d10_set_error(dev, E_OUTOFMEMORY);
        return;
    }
    res->sub_count = sub_count;

    UINT block_bytes = 0u;
    BOOLEAN is_bc = d10_fmt_is_bc(format, &block_bytes);
    UINT bpp = d10_fmt_bpp(format);

    for (UINT a = 0u; a < res->array_size; ++a) {
        for (UINT m = 0u; m < res->mip_levels; ++m) {
            UINT idx = m + a * res->mip_levels;
            G7D10_SUBRES *sr = &res->subs[idx];
            const D3D10DDI_MIPINFO *mi = &pMipInfoList[m];
            UINT w = mi->TexelWidth ? mi->TexelWidth : 1u;
            UINT h = (dim == D3D10DDIRESOURCE_BUFFER || dim == D3D11DDIRESOURCE_BUFFEREX ||
                      dim == D3D10DDIRESOURCE_TEXTURE1D) ? 1u : (mi->TexelHeight ? mi->TexelHeight : 1u);
            UINT d = (dim == D3D10DDIRESOURCE_TEXTURE3D) ? (mi->TexelDepth ? mi->TexelDepth : 1u) : 1u;

            UINT row_pitch, rows;
            if (dim == D3D10DDIRESOURCE_BUFFER || dim == D3D11DDIRESOURCE_BUFFEREX) {
                row_pitch = w;
                rows = 1u;
            } else if (is_bc) {
                row_pitch = ((w + 3u) / 4u) * block_bytes;
                rows = (h + 3u) / 4u;
            } else {
                row_pitch = w * bpp;
                rows = h;
            }

            UINT64 slice_sz = (UINT64)row_pitch * rows;
            UINT64 total_sz = slice_sz * d;
            if (total_sz == 0u || total_sz > G7D10_MAX_ALLOC_BYTES) {
                d10_set_error(dev, E_OUTOFMEMORY);
                return;
            }

            sr->width = w;
            sr->height = h;
            sr->depth = d;
            sr->row_pitch = row_pitch;
            sr->slice_pitch = (UINT)slice_sz;
            sr->byte_size = (UINT)total_sz;
            sr->data = (UINT8 *)d10_alloc((SIZE_T)total_sz);
            if (!sr->data) {
                d10_set_error(dev, E_OUTOFMEMORY);
                return;
            }

            if (pInitialDataUP && pInitialDataUP[idx].pSysMem) {
                const UINT8 *src_base = (const UINT8 *)pInitialDataUP[idx].pSysMem;
                UINT src_rp = pInitialDataUP[idx].SysMemPitch ? pInitialDataUP[idx].SysMemPitch : row_pitch;
                UINT src_sp = pInitialDataUP[idx].SysMemSlicePitch ? pInitialDataUP[idx].SysMemSlicePitch : (src_rp * rows);
                UINT copy_row = (src_rp < row_pitch) ? src_rp : row_pitch;
                for (UINT z = 0u; z < d; ++z) {
                    const UINT8 *sz_ptr = src_base + (SIZE_T)z * src_sp;
                    UINT8 *dz_ptr = sr->data + (SIZE_T)z * sr->slice_pitch;
                    for (UINT r = 0u; r < rows; ++r)
                        d10_copy(dz_ptr + (SIZE_T)r * row_pitch, sz_ptr + (SIZE_T)r * src_rp, copy_row);
                }
            }
        }
    }

    /* For presentable or shared 32bpp 2D surfaces, create a real KMD VidMm allocation
     * matching g7w11.sys memory.inc G7_KMD_SURFACE (32 bytes) so PresentDXGI works! */
    if (pPrimaryDesc && d10_fmt_is_rgba8(format)) {
        /* Force DXGI blt-present for RGBA8 primaries so RGBA->BGRA conversion runs. */
        pPrimaryDesc->DriverFlags |= DXGI_DDI_PRIMARY_DRIVER_FLAG_NO_SCANOUT;
    }

    if (dim == D3D10DDIRESOURCE_TEXTURE2D &&
        ((bind_flags & D3D10_DDI_BIND_PRESENT) ||
         (misc_flags & D3D10_DDI_RESOURCE_MISC_SHARED) ||
         pPrimaryDesc != NULL)) {
        (void)d10_alloc_km_subres(dev, res, pPrimaryDesc);
    }
}

static VOID APIENTRY G7D10CreateResource(D3D10DDI_HDEVICE hDev,
                                         CONST D3D10DDIARG_CREATERESOURCE *pDesc,
                                         D3D10DDI_HRESOURCE hRes, D3D10DDI_HRTRESOURCE hRTRes) {
    if (!pDesc) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    d10_create_resource_common(d10_dev(hDev), pDesc->pMipInfoList, pDesc->pInitialDataUP,
                               pDesc->ResourceDimension, pDesc->Usage, pDesc->BindFlags,
                               pDesc->MapFlags, pDesc->MiscFlags, pDesc->Format,
                               pDesc->MipLevels, pDesc->ArraySize, pDesc->pPrimaryDesc, 0u,
                               hRes, hRTRes);
}

static VOID APIENTRY G7D11CreateResource(D3D10DDI_HDEVICE hDev,
                                         CONST D3D11DDIARG_CREATERESOURCE *pDesc,
                                         D3D10DDI_HRESOURCE hRes, D3D10DDI_HRTRESOURCE hRTRes) {
    if (!pDesc) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    d10_create_resource_common(d10_dev(hDev), pDesc->pMipInfoList, pDesc->pInitialDataUP,
                               pDesc->ResourceDimension, pDesc->Usage, pDesc->BindFlags,
                               pDesc->MapFlags, pDesc->MiscFlags, pDesc->Format,
                               pDesc->MipLevels, pDesc->ArraySize, pDesc->pPrimaryDesc,
                               pDesc->ByteStride, hRes, hRTRes);
}

static VOID APIENTRY G7D10OpenResource(D3D10DDI_HDEVICE hDev,
                                       CONST D3D10DDIARG_OPENRESOURCE *pOpen,
                                       D3D10DDI_HRESOURCE hRes, D3D10DDI_HRTRESOURCE hRTRes) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    G7D10_RESOURCE *res = (G7D10_RESOURCE *)hRes.pDrvPrivate;
    if (!dev || !res || !pOpen || pOpen->NumAllocations == 0u ||
        pOpen->NumAllocations > G7D10_MAX_SUBRES || !pOpen->pOpenAllocationInfo) {
        d10_set_error(dev, E_INVALIDARG);
        return;
    }
    d10_zero(res, sizeof(*res));
    res->magic = G7D10_MAGIC_RESOURCE;
    res->hRTResource = hRTRes;
    res->hKMResource = pOpen->hKMResource.handle;
    res->opened_shared = TRUE;
    res->has_km_resource = TRUE;
    res->dim = D3D10DDIRESOURCE_TEXTURE2D;
    res->format = DXGI_FORMAT_B8G8R8A8_UNORM;
    res->mip_levels = 1u;
    res->array_size = pOpen->NumAllocations;
    res->sub_count = pOpen->NumAllocations;
    res->subs = (G7D10_SUBRES *)d10_alloc(pOpen->NumAllocations * sizeof(G7D10_SUBRES));
    if (!res->subs) {
        d10_set_error(dev, E_OUTOFMEMORY);
        return;
    }

    const G7_KMD_SURFACE *res_surf = NULL;
    if (pOpen->pPrivateDriverData && pOpen->PrivateDriverDataSize == sizeof(G7_KMD_SURFACE))
        res_surf = (const G7_KMD_SURFACE *)pOpen->pPrivateDriverData;

    for (UINT k = 0u; k < pOpen->NumAllocations; ++k) {
        const D3DDDI_OPENALLOCATIONINFO *oi = &pOpen->pOpenAllocationInfo[k];
        G7D10_SUBRES *sr = &res->subs[k];
        sr->hAllocation = oi->hAllocation;
        sr->has_km_alloc = (oi->hAllocation != 0u) ? TRUE : FALSE;
        sr->depth = 1u;

        /* Inspect KMD surface metadata when present; gracefully accept Win32k standard
         * GDI / shared KMD allocations whose PrivateDriverDataSize != sizeof(G7_KMD_SURFACE)
         * by preserving hAllocation without failing OpenResource. */
        const G7_KMD_SURFACE *s = NULL;
        if (oi->pPrivateDriverData && oi->PrivateDriverDataSize == sizeof(G7_KMD_SURFACE))
            s = (const G7_KMD_SURFACE *)oi->pPrivateDriverData;
        else if (res_surf != NULL)
            s = res_surf;

        if (s && s->width >= 1u && s->width <= G7_KMD_MAX_DIM &&
            s->height >= 1u && s->height <= G7_KMD_MAX_DIM) {
            UINT pitch = (s->pitch >= s->width * 4u) ? s->pitch : (s->width * 4u);
            UINT64 bytes = (UINT64)pitch * (UINT64)s->height;
            if (bytes > 0ull && bytes <= G7D10_MAX_ALLOC_BYTES) {
                sr->width = s->width;
                sr->height = s->height;
                sr->row_pitch = pitch;
                sr->slice_pitch = (UINT)bytes;
                sr->byte_size = (UINT)bytes;
                if (k == 0u) {
                    res->format = (s->format == D3DDDIFMT_X8R8G8B8)
                                      ? DXGI_FORMAT_B8G8R8X8_UNORM
                                      : DXGI_FORMAT_B8G8R8A8_UNORM;
                }
                sr->data = (UINT8 *)d10_alloc((SIZE_T)bytes);
            }
        }
    }
}

static VOID APIENTRY G7D10DestroyResource(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    G7D10_RESOURCE *res = (G7D10_RESOURCE *)hRes.pDrvPrivate;
    if (!res || res->magic != G7D10_MAGIC_RESOURCE)
        return;

    if (dev && res->has_km_resource && dev->kt_cb.pfnDeallocateCb) {
        D3DDDICB_DEALLOCATE da;
        d10_zero(&da, sizeof(da));
        da.hResource = res->hRTResource.handle;
        (void)dev->kt_cb.pfnDeallocateCb(dev->hRTDevice.handle, &da);
    }
    if (res->subs) {
        for (UINT i = 0u; i < res->sub_count; ++i) {
            if (res->subs[i].data)
                d10_free(res->subs[i].data);
        }
        d10_free(res->subs);
        res->subs = NULL;
    }
    res->magic = 0u;
}

static VOID APIENTRY G7D10ResourceMap(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes,
                                      UINT Subresource, D3D10_DDI_MAP MapType, UINT MapFlags,
                                      D3D10DDI_MAPPED_SUBRESOURCE *pMapped) {
    (void)MapType; (void)MapFlags;
    G7D10_DEVICE *dev = d10_dev(hDev);
    G7D10_RESOURCE *res = (G7D10_RESOURCE *)hRes.pDrvPrivate;
    if (!res || res->magic != G7D10_MAGIC_RESOURCE || !res->subs ||
        Subresource >= res->sub_count || !pMapped) {
        d10_set_error(dev, E_INVALIDARG);
        return;
    }
    G7D10_SUBRES *sr = &res->subs[Subresource];
    if (res->opened_shared && sr->has_km_alloc && sr->data)
        (void)d10_sync_km_to_shadow(dev, res, Subresource);
    sr->mapped = TRUE;
    pMapped->pData = sr->data;
    pMapped->RowPitch = sr->row_pitch;
    pMapped->DepthPitch = sr->slice_pitch;
}

static VOID APIENTRY G7D10ResourceUnmap(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes,
                                        UINT Subresource) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    G7D10_RESOURCE *res = (G7D10_RESOURCE *)hRes.pDrvPrivate;
    if (!res || res->magic != G7D10_MAGIC_RESOURCE || !res->subs || Subresource >= res->sub_count)
        return;
    res->subs[Subresource].mapped = FALSE;
    if (res->subs[Subresource].has_km_alloc)
        (void)d10_sync_shadow_to_km(dev, res, Subresource);
}

static BOOL APIENTRY G7D10ResourceIsStagingBusy(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes) {
    (void)hDev; (void)hRes;
    return FALSE;
}

static VOID APIENTRY G7D10ResourceCopy(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hDst,
                                       D3D10DDI_HRESOURCE hSrc) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    G7D10_RESOURCE *dst = (G7D10_RESOURCE *)hDst.pDrvPrivate;
    G7D10_RESOURCE *src = (G7D10_RESOURCE *)hSrc.pDrvPrivate;
    if (!dst || !src || dst == src || dst->magic != G7D10_MAGIC_RESOURCE ||
        src->magic != G7D10_MAGIC_RESOURCE || !dst->subs || !src->subs)
        return;

    UINT n = (dst->sub_count < src->sub_count) ? dst->sub_count : src->sub_count;
    for (UINT i = 0u; i < n; ++i) {
        G7D10_SUBRES *d = &dst->subs[i];
        const G7D10_SUBRES *s = &src->subs[i];
        if (!d->data || !s->data) continue;
        UINT sz = (d->byte_size < s->byte_size) ? d->byte_size : s->byte_size;
        d10_copy(d->data, s->data, sz);
        if (d->has_km_alloc)
            (void)d10_sync_shadow_to_km(dev, dst, i);
    }
}

static VOID APIENTRY G7D10ResourceCopyRegion(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hDst,
                                             UINT DstSub, UINT DstX, UINT DstY, UINT DstZ,
                                             D3D10DDI_HRESOURCE hSrc, UINT SrcSub,
                                             CONST D3D10_DDI_BOX *pSrcBox) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    G7D10_RESOURCE *dst = (G7D10_RESOURCE *)hDst.pDrvPrivate;
    G7D10_RESOURCE *src = (G7D10_RESOURCE *)hSrc.pDrvPrivate;
    if (!dst || !src || dst->magic != G7D10_MAGIC_RESOURCE || src->magic != G7D10_MAGIC_RESOURCE ||
        !dst->subs || !src->subs || DstSub >= dst->sub_count || SrcSub >= src->sub_count)
        return;

    G7D10_SUBRES *d = &dst->subs[DstSub];
    const G7D10_SUBRES *s = &src->subs[SrcSub];
    if (!d->data || !s->data)
        return;

    UINT sx0 = 0u, sy0 = 0u, sz0 = 0u;
    UINT sx1 = s->width, sy1 = s->height, sz1 = s->depth;
    if (pSrcBox) {
        if (pSrcBox->left < 0 || pSrcBox->top < 0 || pSrcBox->front < 0 ||
            pSrcBox->right <= pSrcBox->left || pSrcBox->bottom <= pSrcBox->top ||
            pSrcBox->back <= pSrcBox->front)
            return;
        sx0 = (UINT)pSrcBox->left;  sy0 = (UINT)pSrcBox->top;    sz0 = (UINT)pSrcBox->front;
        sx1 = (UINT)pSrcBox->right; sy1 = (UINT)pSrcBox->bottom; sz1 = (UINT)pSrcBox->back;
    }
    if (sx1 > s->width)  sx1 = s->width;
    if (sy1 > s->height) sy1 = s->height;
    if (sz1 > s->depth)  sz1 = s->depth;
    if (sx0 >= sx1 || sy0 >= sy1 || sz0 >= sz1)
        return;

    UINT cw = sx1 - sx0, ch = sy1 - sy0, cd = sz1 - sz0;
    if (DstX >= d->width || DstY >= d->height || DstZ >= d->depth)
        return;
    if (DstX + cw > d->width)  cw = d->width - DstX;
    if (DstY + ch > d->height) ch = d->height - DstY;
    if (DstZ + cd > d->depth)  cd = d->depth - DstZ;

    UINT bpp = (dst->dim == D3D10DDIRESOURCE_BUFFER || dst->dim == D3D11DDIRESOURCE_BUFFEREX)
                   ? 1u
                   : d10_fmt_bpp(dst->format);
    for (UINT z = 0u; z < cd; ++z) {
        for (UINT y = 0u; y < ch; ++y) {
            UINT8 *dp = d->data + (SIZE_T)(DstZ + z) * d->slice_pitch +
                        (SIZE_T)(DstY + y) * d->row_pitch + (SIZE_T)DstX * bpp;
            const UINT8 *sp = s->data + (SIZE_T)(sz0 + z) * s->slice_pitch +
                              (SIZE_T)(sy0 + y) * s->row_pitch + (SIZE_T)sx0 * bpp;
            d10_copy(dp, sp, (SIZE_T)cw * bpp);
        }
    }
    if (d->has_km_alloc)
        (void)d10_sync_shadow_to_km(dev, dst, DstSub);
}

static VOID APIENTRY G7D10ResourceUpdateSubresourceUP(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hDst,
                                                      UINT DstSub, CONST D3D10_DDI_BOX *pDstBox,
                                                      CONST VOID *pSysMemUP, UINT RowPitch,
                                                      UINT DepthPitch) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    G7D10_RESOURCE *dst = (G7D10_RESOURCE *)hDst.pDrvPrivate;
    if (!dst || dst->magic != G7D10_MAGIC_RESOURCE || !dst->subs ||
        DstSub >= dst->sub_count || !pSysMemUP)
        return;
    G7D10_SUBRES *d = &dst->subs[DstSub];
    if (!d->data)
        return;

    UINT dx0 = 0u, dy0 = 0u, dz0 = 0u;
    UINT dx1 = d->width, dy1 = d->height, dz1 = d->depth;
    if (pDstBox) {
        if (pDstBox->left < 0 || pDstBox->top < 0 || pDstBox->front < 0 ||
            pDstBox->right <= pDstBox->left || pDstBox->bottom <= pDstBox->top ||
            pDstBox->back <= pDstBox->front)
            return;
        dx0 = (UINT)pDstBox->left;  dy0 = (UINT)pDstBox->top;    dz0 = (UINT)pDstBox->front;
        dx1 = (UINT)pDstBox->right; dy1 = (UINT)pDstBox->bottom; dz1 = (UINT)pDstBox->back;
    }
    if (dx1 > d->width)  dx1 = d->width;
    if (dy1 > d->height) dy1 = d->height;
    if (dz1 > d->depth)  dz1 = d->depth;
    if (dx0 >= dx1 || dy0 >= dy1 || dz0 >= dz1)
        return;

    UINT cw = dx1 - dx0, ch = dy1 - dy0, cd = dz1 - dz0;
    UINT bpp = (dst->dim == D3D10DDIRESOURCE_BUFFER || dst->dim == D3D11DDIRESOURCE_BUFFEREX)
                   ? 1u
                   : d10_fmt_bpp(dst->format);
    UINT row_bytes = cw * bpp;
    UINT srp = RowPitch ? RowPitch : row_bytes;
    UINT ssp = DepthPitch ? DepthPitch : (srp * ch);
    const UINT8 *src = (const UINT8 *)pSysMemUP;

    for (UINT z = 0u; z < cd; ++z) {
        for (UINT y = 0u; y < ch; ++y) {
            UINT8 *dp = d->data + (SIZE_T)(dz0 + z) * d->slice_pitch +
                        (SIZE_T)(dy0 + y) * d->row_pitch + (SIZE_T)dx0 * bpp;
            const UINT8 *sp = src + (SIZE_T)z * ssp + (SIZE_T)y * srp;
            d10_copy(dp, sp, row_bytes);
        }
    }
    if (d->has_km_alloc)
        (void)d10_sync_shadow_to_km(dev, dst, DstSub);
}

static VOID APIENTRY G7D10ResourceResolveSubresource(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hDst,
                                                     UINT DstSub, D3D10DDI_HRESOURCE hSrc,
                                                     UINT SrcSub, DXGI_FORMAT fmt) {
    (void)fmt;
    G7D10ResourceCopyRegion(hDev, hDst, DstSub, 0u, 0u, 0u, hSrc, SrcSub, NULL);
}

/* ---- Views, Input Layouts, States, Shaders, Queries ---- */

static SIZE_T APIENTRY G7D10CalcPrivateRtvSize(D3D10DDI_HDEVICE h, CONST D3D10DDIARG_CREATERENDERTARGETVIEW *p) {
    (void)h; (void)p; return sizeof(G7D10_RTV);
}
static VOID APIENTRY G7D10CreateRtv(D3D10DDI_HDEVICE hDev, CONST D3D10DDIARG_CREATERENDERTARGETVIEW *p,
                                    D3D10DDI_HRENDERTARGETVIEW hView, D3D10DDI_HRTRENDERTARGETVIEW hRT) {
    (void)hRT;
    G7D10_RTV *v = (G7D10_RTV *)hView.pDrvPrivate;
    if (!v || !p) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    d10_zero(v, sizeof(*v));
    v->magic = G7D10_MAGIC_RTV;
    v->res = (G7D10_RESOURCE *)p->hDrvResource.pDrvPrivate;
    v->format = (p->Format != DXGI_FORMAT_UNKNOWN) ? p->Format : (v->res ? v->res->format : DXGI_FORMAT_R8G8B8A8_UNORM);
    UINT mip = 0u, slice = 0u;
    if (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) {
        mip = p->Tex2D.MipSlice;
        slice = p->Tex2D.FirstArraySlice;
    } else if (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE1D) {
        mip = p->Tex1D.MipSlice;
        slice = p->Tex1D.FirstArraySlice;
    }
    v->subresource = (v->res && v->res->mip_levels) ? (mip + slice * v->res->mip_levels) : 0u;
}
static VOID APIENTRY G7D10DestroyRtv(D3D10DDI_HDEVICE hDev, D3D10DDI_HRENDERTARGETVIEW hView) {
    (void)hDev;
    G7D10_RTV *v = (G7D10_RTV *)hView.pDrvPrivate;
    if (v) v->magic = 0u;
}

static SIZE_T APIENTRY G7D10CalcPrivateDsvSize(D3D10DDI_HDEVICE h, CONST D3D10DDIARG_CREATEDEPTHSTENCILVIEW *p) {
    (void)h; (void)p; return sizeof(G7D10_DSV);
}
static SIZE_T APIENTRY G7D11CalcPrivateDsvSize(D3D10DDI_HDEVICE h, CONST D3D11DDIARG_CREATEDEPTHSTENCILVIEW *p) {
    (void)h; (void)p; return sizeof(G7D10_DSV);
}
static VOID APIENTRY G7D10CreateDsv(D3D10DDI_HDEVICE hDev, CONST D3D10DDIARG_CREATEDEPTHSTENCILVIEW *p,
                                    D3D10DDI_HDEPTHSTENCILVIEW hView, D3D10DDI_HRTDEPTHSTENCILVIEW hRT) {
    (void)hRT;
    G7D10_DSV *v = (G7D10_DSV *)hView.pDrvPrivate;
    if (!v || !p) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    d10_zero(v, sizeof(*v));
    v->magic = G7D10_MAGIC_DSV;
    v->res = (G7D10_RESOURCE *)p->hDrvResource.pDrvPrivate;
    v->format = (p->Format != DXGI_FORMAT_UNKNOWN) ? p->Format : (v->res ? v->res->format : DXGI_FORMAT_D24_UNORM_S8_UINT);
    UINT mip = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.MipSlice : 0u;
    UINT slice = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.FirstArraySlice : 0u;
    v->subresource = (v->res && v->res->mip_levels) ? (mip + slice * v->res->mip_levels) : 0u;
}
static VOID APIENTRY G7D11CreateDsv(D3D10DDI_HDEVICE hDev, CONST D3D11DDIARG_CREATEDEPTHSTENCILVIEW *p,
                                    D3D10DDI_HDEPTHSTENCILVIEW hView, D3D10DDI_HRTDEPTHSTENCILVIEW hRT) {
    (void)hRT;
    G7D10_DSV *v = (G7D10_DSV *)hView.pDrvPrivate;
    if (!v || !p) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    d10_zero(v, sizeof(*v));
    v->magic = G7D10_MAGIC_DSV;
    v->res = (G7D10_RESOURCE *)p->hDrvResource.pDrvPrivate;
    v->format = (p->Format != DXGI_FORMAT_UNKNOWN) ? p->Format : (v->res ? v->res->format : DXGI_FORMAT_D24_UNORM_S8_UINT);
    v->flags = p->Flags;
    UINT mip = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.MipSlice : 0u;
    UINT slice = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.FirstArraySlice : 0u;
    v->subresource = (v->res && v->res->mip_levels) ? (mip + slice * v->res->mip_levels) : 0u;
}
static VOID APIENTRY G7D10DestroyDsv(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILVIEW hView) {
    (void)hDev;
    G7D10_DSV *v = (G7D10_DSV *)hView.pDrvPrivate;
    if (v) v->magic = 0u;
}

static SIZE_T APIENTRY G7D10CalcPrivateSrvSize(D3D10DDI_HDEVICE h, CONST D3D10DDIARG_CREATESHADERRESOURCEVIEW *p) {
    (void)h; (void)p; return sizeof(G7D10_SRV);
}
static SIZE_T APIENTRY G7D10_1CalcPrivateSrvSize(D3D10DDI_HDEVICE h, CONST D3D10_1DDIARG_CREATESHADERRESOURCEVIEW *p) {
    (void)h; (void)p; return sizeof(G7D10_SRV);
}
static SIZE_T APIENTRY G7D11CalcPrivateSrvSize(D3D10DDI_HDEVICE h, CONST D3D11DDIARG_CREATESHADERRESOURCEVIEW *p) {
    (void)h; (void)p; return sizeof(G7D10_SRV);
}
static void d10_init_srv(G7D10_SRV *v, D3D10DDI_HRESOURCE hRes, DXGI_FORMAT fmt,
                         D3D10DDIRESOURCE_TYPE dim, UINT mip, UINT mips, UINT slice, UINT slices) {
    d10_zero(v, sizeof(*v));
    v->magic = G7D10_MAGIC_SRV;
    v->res = (G7D10_RESOURCE *)hRes.pDrvPrivate;
    v->format = (fmt != DXGI_FORMAT_UNKNOWN) ? fmt : (v->res ? v->res->format : DXGI_FORMAT_R8G8B8A8_UNORM);
    (void)dim;
    v->most_detailed_mip = mip;
    v->mip_levels = mips ? mips : 1u;
    v->first_array_slice = slice;
    v->array_size = slices ? slices : 1u;
}
static VOID APIENTRY G7D10CreateSrv(D3D10DDI_HDEVICE hDev, CONST D3D10DDIARG_CREATESHADERRESOURCEVIEW *p,
                                    D3D10DDI_HSHADERRESOURCEVIEW hView, D3D10DDI_HRTSHADERRESOURCEVIEW hRT) {
    (void)hRT;
    G7D10_SRV *v = (G7D10_SRV *)hView.pDrvPrivate;
    if (!v || !p) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    UINT mip = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.MostDetailedMip : 0u;
    UINT mips = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.MipLevels : 1u;
    UINT sl = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.FirstArraySlice : 0u;
    UINT sln = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.ArraySize : 1u;
    d10_init_srv(v, p->hDrvResource, p->Format, p->ResourceDimension, mip, mips, sl, sln);
}
static VOID APIENTRY G7D10_1CreateSrv(D3D10DDI_HDEVICE hDev, CONST D3D10_1DDIARG_CREATESHADERRESOURCEVIEW *p,
                                      D3D10DDI_HSHADERRESOURCEVIEW hView, D3D10DDI_HRTSHADERRESOURCEVIEW hRT) {
    (void)hRT;
    G7D10_SRV *v = (G7D10_SRV *)hView.pDrvPrivate;
    if (!v || !p) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    UINT mip = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.MostDetailedMip : 0u;
    UINT mips = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.MipLevels : 1u;
    UINT sl = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.FirstArraySlice : 0u;
    UINT sln = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.ArraySize : 1u;
    d10_init_srv(v, p->hDrvResource, p->Format, p->ResourceDimension, mip, mips, sl, sln);
}
static VOID APIENTRY G7D11CreateSrv(D3D10DDI_HDEVICE hDev, CONST D3D11DDIARG_CREATESHADERRESOURCEVIEW *p,
                                    D3D10DDI_HSHADERRESOURCEVIEW hView, D3D10DDI_HRTSHADERRESOURCEVIEW hRT) {
    (void)hRT;
    G7D10_SRV *v = (G7D10_SRV *)hView.pDrvPrivate;
    if (!v || !p) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    UINT mip = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.MostDetailedMip : 0u;
    UINT mips = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.MipLevels : 1u;
    UINT sl = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.FirstArraySlice : 0u;
    UINT sln = (p->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) ? p->Tex2D.ArraySize : 1u;
    d10_init_srv(v, p->hDrvResource, p->Format, p->ResourceDimension, mip, mips, sl, sln);
}
static VOID APIENTRY G7D10DestroySrv(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADERRESOURCEVIEW hView) {
    (void)hDev;
    G7D10_SRV *v = (G7D10_SRV *)hView.pDrvPrivate;
    if (v) v->magic = 0u;
}

static SIZE_T APIENTRY G7D11CalcPrivateUavSize(D3D10DDI_HDEVICE h, CONST D3D11DDIARG_CREATEUNORDEREDACCESSVIEW *p) {
    (void)h; (void)p; return sizeof(G7D10_UAV);
}
static VOID APIENTRY G7D11CreateUav(D3D10DDI_HDEVICE hDev, CONST D3D11DDIARG_CREATEUNORDEREDACCESSVIEW *p,
                                    D3D11DDI_HUNORDEREDACCESSVIEW hView, D3D11DDI_HRTUNORDEREDACCESSVIEW hRT) {
    (void)hDev; (void)hRT;
    G7D10_UAV *v = (G7D10_UAV *)hView.pDrvPrivate;
    if (!v || !p) return;
    d10_zero(v, sizeof(*v));
    v->magic = G7D10_MAGIC_UAV;
    v->res = (G7D10_RESOURCE *)p->hDrvResource.pDrvPrivate;
    v->format = p->Format;
}
static VOID APIENTRY G7D11DestroyUav(D3D10DDI_HDEVICE hDev, D3D11DDI_HUNORDEREDACCESSVIEW hView) {
    (void)hDev;
    G7D10_UAV *v = (G7D10_UAV *)hView.pDrvPrivate;
    if (v) v->magic = 0u;
}

static SIZE_T APIENTRY G7D10CalcPrivateElementLayoutSize(D3D10DDI_HDEVICE h, CONST D3D10DDIARG_CREATEELEMENTLAYOUT *p) {
    (void)h; (void)p; return sizeof(G7D10_LAYOUT);
}
static VOID APIENTRY G7D10CreateElementLayout(D3D10DDI_HDEVICE hDev,
                                              CONST D3D10DDIARG_CREATEELEMENTLAYOUT *p,
                                              D3D10DDI_HELEMENTLAYOUT hLayout,
                                              D3D10DDI_HRTELEMENTLAYOUT hRT) {
    (void)hRT;
    G7D10_LAYOUT *l = (G7D10_LAYOUT *)hLayout.pDrvPrivate;
    if (!l || !p) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    d10_zero(l, sizeof(*l));
    l->magic = G7D10_MAGIC_LAYOUT;
    UINT n = (p->NumElements <= G7D10_MAX_ELEMS) ? p->NumElements : G7D10_MAX_ELEMS;
    l->count = n;
    if (p->pVertexElements && n > 0u)
        d10_copy(l->elems, p->pVertexElements, n * sizeof(D3D10DDIARG_INPUT_ELEMENT_DESC));
}
static VOID APIENTRY G7D10DestroyElementLayout(D3D10DDI_HDEVICE hDev, D3D10DDI_HELEMENTLAYOUT hLayout) {
    (void)hDev;
    G7D10_LAYOUT *l = (G7D10_LAYOUT *)hLayout.pDrvPrivate;
    if (l) l->magic = 0u;
}

static SIZE_T APIENTRY G7D10CalcPrivateBlendStateSize(D3D10DDI_HDEVICE h, CONST D3D10_DDI_BLEND_DESC *p) {
    (void)h; (void)p; return sizeof(G7D10_BLEND);
}
static SIZE_T APIENTRY G7D10_1CalcPrivateBlendStateSize(D3D10DDI_HDEVICE h, CONST D3D10_1_DDI_BLEND_DESC *p) {
    (void)h; (void)p; return sizeof(G7D10_BLEND);
}
static VOID APIENTRY G7D10CreateBlendState(D3D10DDI_HDEVICE hDev, CONST D3D10_DDI_BLEND_DESC *p,
                                           D3D10DDI_HBLENDSTATE hState, D3D10DDI_HRTBLENDSTATE hRT) {
    (void)hRT;
    G7D10_BLEND *b = (G7D10_BLEND *)hState.pDrvPrivate;
    if (!b || !p) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    d10_zero(b, sizeof(*b));
    b->magic = G7D10_MAGIC_BLEND;
    b->desc.AlphaToCoverageEnable = p->AlphaToCoverageEnable;
    b->desc.IndependentBlendEnable = TRUE;
    for (UINT i = 0u; i < D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        b->desc.RenderTarget[i].BlendEnable = p->BlendEnable[i];
        b->desc.RenderTarget[i].SrcBlend = p->SrcBlend;
        b->desc.RenderTarget[i].DestBlend = p->DestBlend;
        b->desc.RenderTarget[i].BlendOp = p->BlendOp;
        b->desc.RenderTarget[i].SrcBlendAlpha = p->SrcBlendAlpha;
        b->desc.RenderTarget[i].DestBlendAlpha = p->DestBlendAlpha;
        b->desc.RenderTarget[i].BlendOpAlpha = p->BlendOpAlpha;
        b->desc.RenderTarget[i].RenderTargetWriteMask = p->RenderTargetWriteMask[i];
    }
}
static VOID APIENTRY G7D10_1CreateBlendState(D3D10DDI_HDEVICE hDev, CONST D3D10_1_DDI_BLEND_DESC *p,
                                             D3D10DDI_HBLENDSTATE hState, D3D10DDI_HRTBLENDSTATE hRT) {
    (void)hRT;
    G7D10_BLEND *b = (G7D10_BLEND *)hState.pDrvPrivate;
    if (!b || !p) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    d10_zero(b, sizeof(*b));
    b->magic = G7D10_MAGIC_BLEND;
    b->desc = *p;
}
static VOID APIENTRY G7D10DestroyBlendState(D3D10DDI_HDEVICE hDev, D3D10DDI_HBLENDSTATE hState) {
    (void)hDev;
    G7D10_BLEND *b = (G7D10_BLEND *)hState.pDrvPrivate;
    if (b) b->magic = 0u;
}

static SIZE_T APIENTRY G7D10CalcPrivateDepthStencilStateSize(D3D10DDI_HDEVICE h, CONST D3D10_DDI_DEPTH_STENCIL_DESC *p) {
    (void)h; (void)p; return sizeof(G7D10_DEPTH);
}
static VOID APIENTRY G7D10CreateDepthStencilState(D3D10DDI_HDEVICE hDev, CONST D3D10_DDI_DEPTH_STENCIL_DESC *p,
                                                  D3D10DDI_HDEPTHSTENCILSTATE hState, D3D10DDI_HRTDEPTHSTENCILSTATE hRT) {
    (void)hRT;
    G7D10_DEPTH *d = (G7D10_DEPTH *)hState.pDrvPrivate;
    if (!d || !p) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    d->magic = G7D10_MAGIC_DEPTH;
    d->desc = *p;
}
static VOID APIENTRY G7D10DestroyDepthStencilState(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILSTATE hState) {
    (void)hDev;
    G7D10_DEPTH *d = (G7D10_DEPTH *)hState.pDrvPrivate;
    if (d) d->magic = 0u;
}

static SIZE_T APIENTRY G7D10CalcPrivateRasterizerStateSize(D3D10DDI_HDEVICE h, CONST D3D10_DDI_RASTERIZER_DESC *p) {
    (void)h; (void)p; return sizeof(G7D10_RAST);
}
static VOID APIENTRY G7D10CreateRasterizerState(D3D10DDI_HDEVICE hDev, CONST D3D10_DDI_RASTERIZER_DESC *p,
                                                D3D10DDI_HRASTERIZERSTATE hState, D3D10DDI_HRTRASTERIZERSTATE hRT) {
    (void)hRT;
    G7D10_RAST *r = (G7D10_RAST *)hState.pDrvPrivate;
    if (!r || !p) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    r->magic = G7D10_MAGIC_RAST;
    r->desc = *p;
}
static VOID APIENTRY G7D10DestroyRasterizerState(D3D10DDI_HDEVICE hDev, D3D10DDI_HRASTERIZERSTATE hState) {
    (void)hDev;
    G7D10_RAST *r = (G7D10_RAST *)hState.pDrvPrivate;
    if (r) r->magic = 0u;
}

static SIZE_T APIENTRY G7D10CalcPrivateSamplerSize(D3D10DDI_HDEVICE h, CONST D3D10_DDI_SAMPLER_DESC *p) {
    (void)h; (void)p; return sizeof(G7D10_SAMPLER);
}
static VOID APIENTRY G7D10CreateSampler(D3D10DDI_HDEVICE hDev, CONST D3D10_DDI_SAMPLER_DESC *p,
                                        D3D10DDI_HSAMPLER hSamp, D3D10DDI_HRTSAMPLER hRT) {
    (void)hRT;
    G7D10_SAMPLER *s = (G7D10_SAMPLER *)hSamp.pDrvPrivate;
    if (!s || !p) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    s->magic = G7D10_MAGIC_SAMPLER;
    s->desc = *p;
}
static VOID APIENTRY G7D10DestroySampler(D3D10DDI_HDEVICE hDev, D3D10DDI_HSAMPLER hSamp) {
    (void)hDev;
    G7D10_SAMPLER *s = (G7D10_SAMPLER *)hSamp.pDrvPrivate;
    if (s) s->magic = 0u;
}

/* ---- Shader creation & destruction (DXBC SM 4.0 / 4.1 tokenized stream) ---- */

static SIZE_T APIENTRY G7D10CalcPrivateShaderSize(D3D10DDI_HDEVICE hDev, CONST UINT *pCode,
                                                  CONST D3D10DDIARG_STAGE_IO_SIGNATURES *pSigs) {
    (void)hDev; (void)pCode; (void)pSigs;
    return sizeof(G7D10_SHADER);
}
static SIZE_T APIENTRY G7D11CalcPrivateTessShaderSize(D3D10DDI_HDEVICE hDev, CONST UINT *pCode,
                                                      CONST D3D11DDIARG_TESSELLATION_IO_SIGNATURES *pSigs) {
    (void)hDev; (void)pCode; (void)pSigs;
    return sizeof(G7D10_SHADER);
}
static SIZE_T APIENTRY G7D10CalcPrivateGsWithSoSize(D3D10DDI_HDEVICE hDev,
                                                    CONST D3D10DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *p,
                                                    CONST D3D10DDIARG_STAGE_IO_SIGNATURES *pSigs) {
    (void)hDev; (void)p; (void)pSigs; return sizeof(G7D10_SHADER);
}
static SIZE_T APIENTRY G7D11CalcPrivateGsWithSoSize(D3D10DDI_HDEVICE hDev,
                                                    CONST D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *p,
                                                    CONST D3D10DDIARG_STAGE_IO_SIGNATURES *pSigs) {
    (void)hDev; (void)p; (void)pSigs; return sizeof(G7D10_SHADER);
}

static void d10_create_shader_common(G7D10_DEVICE *dev, DXBC_STAGE stage, CONST UINT *pCode,
                                     D3D10DDI_HSHADER hShader) {
    G7D10_SHADER *sh = (G7D10_SHADER *)hShader.pDrvPrivate;
    if (!sh) { d10_set_error(dev, E_INVALIDARG); return; }
    d10_zero(sh, sizeof(*sh));
    sh->magic = G7D10_MAGIC_SHADER;
    sh->stage = stage;
    if (!pCode)
        return;

    uint32_t dwords = pCode[1];
    if (dwords < 2u || dwords > 65536u) {
        d10_set_error(dev, E_INVALIDARG);
        return;
    }
    sh->tokens_copy = (uint32_t *)d10_alloc((SIZE_T)dwords * sizeof(uint32_t));
    if (!sh->tokens_copy) {
        d10_set_error(dev, E_OUTOFMEMORY);
        return;
    }
    d10_copy(sh->tokens_copy, pCode, (SIZE_T)dwords * sizeof(uint32_t));
    sh->token_dwords = dwords;
    if (dxbc_parse_tokens(sh->tokens_copy, dwords, &sh->prog) == DXBC_OK) {
        sh->valid = TRUE;
    } else {
        d10_free(sh->tokens_copy);
        sh->tokens_copy = NULL;
        d10_set_error(dev, E_INVALIDARG);
    }
}

static VOID APIENTRY G7D10CreateVertexShader(D3D10DDI_HDEVICE hDev, CONST UINT *pCode,
                                             D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT,
                                             CONST D3D10DDIARG_STAGE_IO_SIGNATURES *pSigs) {
    (void)hRT; (void)pSigs;
    d10_create_shader_common(d10_dev(hDev), DXBC_STAGE_VS, pCode, hSh);
}
static VOID APIENTRY G7D10CreatePixelShader(D3D10DDI_HDEVICE hDev, CONST UINT *pCode,
                                            D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT,
                                            CONST D3D10DDIARG_STAGE_IO_SIGNATURES *pSigs) {
    (void)hRT; (void)pSigs;
    d10_create_shader_common(d10_dev(hDev), DXBC_STAGE_PS, pCode, hSh);
}
static VOID APIENTRY G7D10CreateGeometryShader(D3D10DDI_HDEVICE hDev, CONST UINT *pCode,
                                               D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT,
                                               CONST D3D10DDIARG_STAGE_IO_SIGNATURES *pSigs) {
    (void)hRT; (void)pSigs;
    d10_create_shader_common(d10_dev(hDev), DXBC_STAGE_GS, pCode, hSh);
}
static VOID APIENTRY G7D10CreateGsWithSo(D3D10DDI_HDEVICE hDev,
                                         CONST D3D10DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *p,
                                         D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT,
                                         CONST D3D10DDIARG_STAGE_IO_SIGNATURES *pSigs) {
    (void)hRT; (void)pSigs;
    d10_create_shader_common(d10_dev(hDev), DXBC_STAGE_GS, p ? p->pShaderCode : NULL, hSh);
}
static VOID APIENTRY G7D11CreateGsWithSo(D3D10DDI_HDEVICE hDev,
                                         CONST D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *p,
                                         D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT,
                                         CONST D3D10DDIARG_STAGE_IO_SIGNATURES *pSigs) {
    (void)hRT; (void)pSigs;
    d10_create_shader_common(d10_dev(hDev), DXBC_STAGE_GS, p ? p->pShaderCode : NULL, hSh);
}
static VOID APIENTRY G7D11CreateHullShader(D3D10DDI_HDEVICE hDev, CONST UINT *pCode,
                                           D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT,
                                           CONST D3D11DDIARG_TESSELLATION_IO_SIGNATURES *pSigs) {
    (void)hRT; (void)pSigs;
    d10_create_shader_common(d10_dev(hDev), DXBC_STAGE_HS, pCode, hSh);
}
static VOID APIENTRY G7D11CreateDomainShader(D3D10DDI_HDEVICE hDev, CONST UINT *pCode,
                                             D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT,
                                             CONST D3D11DDIARG_TESSELLATION_IO_SIGNATURES *pSigs) {
    (void)hRT; (void)pSigs;
    d10_create_shader_common(d10_dev(hDev), DXBC_STAGE_DS, pCode, hSh);
}
static VOID APIENTRY G7D11CreateComputeShader(D3D10DDI_HDEVICE hDev, CONST UINT *pCode,
                                              D3D10DDI_HSHADER hSh, D3D10DDI_HRTSHADER hRT) {
    (void)hRT;
    d10_create_shader_common(d10_dev(hDev), DXBC_STAGE_CS, pCode, hSh);
}
static VOID APIENTRY G7D10DestroyShader(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hSh) {
    (void)hDev;
    G7D10_SHADER *sh = (G7D10_SHADER *)hSh.pDrvPrivate;
    if (!sh || sh->magic != G7D10_MAGIC_SHADER)
        return;
    if (sh->tokens_copy) {
        d10_free(sh->tokens_copy);
        sh->tokens_copy = NULL;
    }
    sh->valid = FALSE;
    sh->magic = 0u;
}

/* ---- Queries, Capabilities, Format Support, and Misc Device DDIs ---- */

static SIZE_T APIENTRY G7D10CalcPrivateQuerySize(D3D10DDI_HDEVICE h, CONST D3D10DDIARG_CREATEQUERY *p) {
    (void)h; (void)p; return sizeof(G7D10_QUERY);
}
static VOID APIENTRY G7D10CreateQuery(D3D10DDI_HDEVICE hDev, CONST D3D10DDIARG_CREATEQUERY *p,
                                      D3D10DDI_HQUERY hQ, D3D10DDI_HRTQUERY hRT) {
    (void)hRT;
    G7D10_QUERY *q = (G7D10_QUERY *)hQ.pDrvPrivate;
    if (!q || !p) { d10_set_error(d10_dev(hDev), E_INVALIDARG); return; }
    d10_zero(q, sizeof(*q));
    q->magic = G7D10_MAGIC_QUERY;
    q->type = p->Query;
    q->misc_flags = p->MiscFlags;
}
static VOID APIENTRY G7D10DestroyQuery(D3D10DDI_HDEVICE hDev, D3D10DDI_HQUERY hQ) {
    (void)hDev;
    G7D10_QUERY *q = (G7D10_QUERY *)hQ.pDrvPrivate;
    if (q) q->magic = 0u;
}
static VOID APIENTRY G7D10QueryBegin(D3D10DDI_HDEVICE hDev, D3D10DDI_HQUERY hQ) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    G7D10_QUERY *q = (G7D10_QUERY *)hQ.pDrvPrivate;
    if (!dev || !q || q->magic != G7D10_MAGIC_QUERY) return;
    q->active = TRUE;
    q->signaled = FALSE;
    if (q->type == D3D10DDI_QUERY_OCCLUSION || q->type == D3D10DDI_QUERY_OCCLUSIONPREDICATE)
        q->value = dev->stat_pixels_passed;
}
static VOID APIENTRY G7D10QueryEnd(D3D10DDI_HDEVICE hDev, D3D10DDI_HQUERY hQ) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    G7D10_QUERY *q = (G7D10_QUERY *)hQ.pDrvPrivate;
    if (!dev || !q || q->magic != G7D10_MAGIC_QUERY) return;
    q->active = FALSE;
    q->signaled = TRUE;
    if (q->type == D3D10DDI_QUERY_OCCLUSION || q->type == D3D10DDI_QUERY_OCCLUSIONPREDICATE)
        q->value = dev->stat_pixels_passed - q->value;
    else if (q->type == D3D10DDI_QUERY_EVENT)
        q->value = 1u;
}
static VOID APIENTRY G7D10QueryGetData(D3D10DDI_HDEVICE hDev, D3D10DDI_HQUERY hQ,
                                       VOID *pData, UINT DataSize, UINT Flags) {
    (void)Flags;
    G7D10_DEVICE *dev = d10_dev(hDev);
    G7D10_QUERY *q = (G7D10_QUERY *)hQ.pDrvPrivate;
    if (!dev || !q || q->magic != G7D10_MAGIC_QUERY || !pData || DataSize == 0u) return;
    d10_zero(pData, DataSize);
    if (q->type == D3D10DDI_QUERY_EVENT || q->type == D3D10DDI_QUERY_OCCLUSIONPREDICATE) {
        if (DataSize >= sizeof(BOOL))
            *(BOOL *)pData = (q->value != 0u) ? TRUE : FALSE;
    } else if (q->type == D3D10DDI_QUERY_OCCLUSION || q->type == D3D10DDI_QUERY_TIMESTAMP) {
        if (DataSize >= sizeof(UINT64))
            *(UINT64 *)pData = q->value;
    } else if (q->type == D3D10DDI_QUERY_TIMESTAMPDISJOINT) {
        if (DataSize >= sizeof(D3D10_DDI_QUERY_DATA_TIMESTAMP_DISJOINT)) {
            D3D10_DDI_QUERY_DATA_TIMESTAMP_DISJOINT *td = (D3D10_DDI_QUERY_DATA_TIMESTAMP_DISJOINT *)pData;
            td->Frequency = 10000000ull;
            td->Disjoint = FALSE;
        }
    } else if (q->type == D3D10DDI_QUERY_PIPELINESTATS || q->type == D3D11DDI_QUERY_PIPELINESTATS) {
        if (DataSize >= sizeof(D3D10_DDI_QUERY_DATA_PIPELINE_STATISTICS)) {
            D3D10_DDI_QUERY_DATA_PIPELINE_STATISTICS *ps = (D3D10_DDI_QUERY_DATA_PIPELINE_STATISTICS *)pData;
            ps->IAVertices = dev->stat_ia_verts;
            ps->IAPrimitives = dev->stat_ia_prims;
            ps->VSInvocations = dev->stat_vs_inv;
            ps->PSInvocations = dev->stat_ps_inv;
        }
    }
}

static VOID APIENTRY G7D10CheckFormatSupport(D3D10DDI_HDEVICE hDev, DXGI_FORMAT Format,
                                             UINT *pFormatCaps) {
    (void)hDev;
    if (!pFormatCaps) return;
    UINT caps = 0u;
    switch (Format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_A8_UNORM:
        caps = D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE |
               D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET |
               D3D10_DDI_FORMAT_SUPPORT_BLENDABLE;
        break;
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
        caps = D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE;
        break;
    case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
        caps = D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED;
        break;
    default:
        caps = 0u;
        break;
    }
    *pFormatCaps = caps;
}

static VOID APIENTRY G7D10CheckMultisampleQualityLevels(D3D10DDI_HDEVICE hDev, DXGI_FORMAT Format,
                                                        UINT SampleCount, UINT *pNumQualityLevels) {
    (void)hDev; (void)Format;
    if (!pNumQualityLevels) return;
    *pNumQualityLevels = (SampleCount == 1u) ? 1u : 0u;
}

static VOID APIENTRY G7D10CheckCounterInfo(D3D10DDI_HDEVICE hDev, D3D10DDI_COUNTER_INFO *pInfo) {
    (void)hDev;
    if (!pInfo) return;
    d10_zero(pInfo, sizeof(*pInfo));
}
static VOID APIENTRY G7D10CheckCounter(D3D10DDI_HDEVICE hDev, D3D10DDI_QUERY q,
                                       D3D10DDI_COUNTER_TYPE *t, UINT *ac,
                                       LPSTR n, UINT *nl, LPSTR u, UINT *ul, LPSTR d, UINT *dl) {
    (void)q; (void)t; (void)ac; (void)n; (void)nl; (void)u; (void)ul; (void)d; (void)dl;
    d10_set_error(d10_dev(hDev), E_INVALIDARG);
}

static VOID APIENTRY G7D10SetPredication(D3D10DDI_HDEVICE hDev, D3D10DDI_HQUERY hQ, BOOL PredVal) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;
    dev->pred_query = (G7D10_QUERY *)hQ.pDrvPrivate;
    dev->pred_value = PredVal;
}
static VOID APIENTRY G7D10Flush(D3D10DDI_HDEVICE hDev) { (void)hDev; }
static VOID APIENTRY G7D10GenMips(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADERRESOURCEVIEW hSrv) { (void)hDev; (void)hSrv; }
static VOID APIENTRY G7D10SoSetTargets(D3D10DDI_HDEVICE hDev, UINT a, UINT b, CONST D3D10DDI_HRESOURCE *c, CONST UINT *d) {
    (void)hDev; (void)a; (void)b; (void)c; (void)d;
}
static VOID APIENTRY G7D10SrvHazard(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADERRESOURCEVIEW a, D3D10DDI_HRESOURCE b) {
    (void)hDev; (void)a; (void)b;
}
static VOID APIENTRY G7D10ResHazard(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE a) { (void)hDev; (void)a; }
static VOID APIENTRY G7D10SetTextFilterSize(D3D10DDI_HDEVICE hDev, UINT w, UINT h) { (void)hDev; (void)w; (void)h; }
static VOID APIENTRY G7D10RelocateDeviceFuncs(D3D10DDI_HDEVICE hDev, D3D10DDI_DEVICEFUNCS *f) { (void)hDev; (void)f; }
static VOID APIENTRY G7D10_1RelocateDeviceFuncs(D3D10DDI_HDEVICE hDev, D3D10_1DDI_DEVICEFUNCS *f) { (void)hDev; (void)f; }
static VOID APIENTRY G7D11RelocateDeviceFuncs(D3D10DDI_HDEVICE hDev, D3D11DDI_DEVICEFUNCS *f) { (void)hDev; (void)f; }

/* D3D11-only stubs (not used when THREADING/SHADER caps report 0, provided for non-NULL table safety). */
static VOID APIENTRY G7D11CommandListExecute(D3D10DDI_HDEVICE h, D3D11DDI_HCOMMANDLIST cl) { (void)h; (void)cl; }
static VOID APIENTRY G7D11CheckDcHandleSizes(D3D10DDI_HDEVICE h, UINT *n, D3D11DDI_HANDLESIZE *s) { (void)h; (void)s; if (n) *n = 0u; }
static SIZE_T APIENTRY G7D11CalcDcHandleSize(D3D10DDI_HDEVICE h, D3D11DDI_HANDLETYPE t, VOID *p) { (void)h; (void)t; (void)p; return 16u; }
static SIZE_T APIENTRY G7D11CalcPrivateDcSize(D3D10DDI_HDEVICE h, CONST D3D11DDIARG_CALCPRIVATEDEFERREDCONTEXTSIZE *p) { (void)h; (void)p; return sizeof(G7D10_DEVICE); }
static VOID APIENTRY G7D11CreateDc(D3D10DDI_HDEVICE h, CONST D3D11DDIARG_CREATEDEFERREDCONTEXT *p) { (void)p; d10_set_error(d10_dev(h), E_NOTIMPL); }
static HRESULT APIENTRY G7D11RecycleCreateDc(D3D10DDI_HDEVICE h, CONST D3D11DDIARG_CREATEDEFERREDCONTEXT *p) { (void)h; (void)p; return E_NOTIMPL; }
static VOID APIENTRY G7D11AbandonCl(D3D10DDI_HDEVICE h) { (void)h; }
static SIZE_T APIENTRY G7D11CalcPrivateClSize(D3D10DDI_HDEVICE h, CONST D3D11DDIARG_CREATECOMMANDLIST *p) { (void)h; (void)p; return 16u; }
static VOID APIENTRY G7D11CreateCl(D3D10DDI_HDEVICE h, CONST D3D11DDIARG_CREATECOMMANDLIST *p, D3D11DDI_HCOMMANDLIST c, D3D11DDI_HRTCOMMANDLIST r) { (void)h; (void)p; (void)c; (void)r; }
static HRESULT APIENTRY G7D11RecycleCreateCl(D3D10DDI_HDEVICE h, CONST D3D11DDIARG_CREATECOMMANDLIST *p, D3D11DDI_HCOMMANDLIST c, D3D11DDI_HRTCOMMANDLIST r) { (void)h; (void)p; (void)c; (void)r; return E_NOTIMPL; }
static VOID APIENTRY G7D11RecycleCl(D3D10DDI_HDEVICE h, D3D11DDI_HCOMMANDLIST c) { (void)h; (void)c; }
static VOID APIENTRY G7D11DestroyCl(D3D10DDI_HDEVICE h, D3D11DDI_HCOMMANDLIST c) { (void)h; (void)c; }
static VOID APIENTRY G7D11ClearUavUint(D3D10DDI_HDEVICE h, D3D11DDI_HUNORDEREDACCESSVIEW u, CONST UINT v[4]) { (void)h; (void)u; (void)v; }
static VOID APIENTRY G7D11ClearUavFloat(D3D10DDI_HDEVICE h, D3D11DDI_HUNORDEREDACCESSVIEW u, CONST FLOAT v[4]) { (void)h; (void)u; (void)v; }
static VOID APIENTRY G7D11CsSetUavs(D3D10DDI_HDEVICE h, UINT s, UINT n, CONST D3D11DDI_HUNORDEREDACCESSVIEW *u, CONST UINT *c) { (void)h; (void)s; (void)n; (void)u; (void)c; }
static VOID APIENTRY G7D11Dispatch(D3D10DDI_HDEVICE h, UINT x, UINT y, UINT z) { (void)h; (void)x; (void)y; (void)z; }
static VOID APIENTRY G7D11DispatchIndirect(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT o) { (void)h; (void)r; (void)o; }
static VOID APIENTRY G7D11SetResourceMinLod(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, FLOAT lod) { (void)h; (void)r; (void)lod; }
static VOID APIENTRY G7D11CopyStructureCount(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE d, UINT o, D3D11DDI_HUNORDEREDACCESSVIEW u) { (void)h; (void)d; (void)o; (void)u; }

/* ---- Device lifecycle ---- */

static VOID APIENTRY G7D10DestroyDevice(D3D10DDI_HDEVICE hDev) {
    G7D10_DEVICE *dev = d10_dev(hDev);
    if (!dev) return;

    if (dev->hContext && dev->kt_cb.pfnDestroyContextCb) {
        D3DDDICB_DESTROYCONTEXT dc;
        d10_zero(&dc, sizeof(dc));
        dc.hContext = dev->hContext;
        (void)dev->kt_cb.pfnDestroyContextCb(dev->hRTDevice.handle, &dc);
        dev->hContext = NULL;
    }
    if (dev->vs_exec_buf) { d10_free(dev->vs_exec_buf); dev->vs_exec_buf = NULL; }
    if (dev->ps_exec_buf) { d10_free(dev->ps_exec_buf); dev->ps_exec_buf = NULL; }
    dev->magic = 0u;
}

static SIZE_T APIENTRY G7D10CalcPrivateDeviceSize(D3D10DDI_HADAPTER hAdp,
                                                  CONST D3D10DDIARG_CALCPRIVATEDEVICESIZE *pArgs) {
    (void)hAdp; (void)pArgs;
    return sizeof(G7D10_DEVICE);
}

static void d10_fill_common_funcs(D3D10DDI_DEVICEFUNCS *f) {
    f->pfnDefaultConstantBufferUpdateSubresourceUP = G7D10ResourceUpdateSubresourceUP;
    f->pfnVsSetConstantBuffers                     = G7D10VsSetConstantBuffers;
    f->pfnPsSetShaderResources                     = G7D10PsSetShaderResources;
    f->pfnPsSetShader                              = G7D10PsSetShader;
    f->pfnPsSetSamplers                            = G7D10PsSetSamplers;
    f->pfnVsSetShader                              = G7D10VsSetShader;
    f->pfnDrawIndexed                              = G7D10DrawIndexed;
    f->pfnDraw                                     = G7D10Draw;
    f->pfnDynamicIABufferMapNoOverwrite            = G7D10ResourceMap;
    f->pfnDynamicIABufferUnmap                     = G7D10ResourceUnmap;
    f->pfnDynamicConstantBufferMapDiscard          = G7D10ResourceMap;
    f->pfnDynamicIABufferMapDiscard                = G7D10ResourceMap;
    f->pfnDynamicConstantBufferUnmap               = G7D10ResourceUnmap;
    f->pfnPsSetConstantBuffers                     = G7D10PsSetConstantBuffers;
    f->pfnIaSetInputLayout                         = G7D10IaSetInputLayout;
    f->pfnIaSetVertexBuffers                       = G7D10IaSetVertexBuffers;
    f->pfnIaSetIndexBuffer                         = G7D10IaSetIndexBuffer;
    f->pfnDrawIndexedInstanced                     = G7D10DrawIndexedInstanced;
    f->pfnDrawInstanced                            = G7D10DrawInstanced;
    f->pfnDynamicResourceMapDiscard                = G7D10ResourceMap;
    f->pfnDynamicResourceUnmap                     = G7D10ResourceUnmap;
    f->pfnGsSetConstantBuffers                     = G7D10NopSetConstantBuffers;
    f->pfnGsSetShader                              = G7D10GsSetShader;
    f->pfnIaSetTopology                            = G7D10IaSetTopology;
    f->pfnStagingResourceMap                       = G7D10ResourceMap;
    f->pfnStagingResourceUnmap                     = G7D10ResourceUnmap;
    f->pfnVsSetShaderResources                     = G7D10VsSetShaderResources;
    f->pfnVsSetSamplers                            = G7D10VsSetSamplers;
    f->pfnGsSetShaderResources                     = G7D10NopSetShaderResources;
    f->pfnGsSetSamplers                            = G7D10NopSetSamplers;
    f->pfnSetRenderTargets                         = G7D10SetRenderTargets;
    f->pfnShaderResourceViewReadAfterWriteHazard   = G7D10SrvHazard;
    f->pfnResourceReadAfterWriteHazard             = G7D10ResHazard;
    f->pfnSetBlendState                            = G7D10SetBlendState;
    f->pfnSetDepthStencilState                     = G7D10SetDepthStencilState;
    f->pfnSetRasterizerState                       = G7D10SetRasterizerState;
    f->pfnQueryEnd                                 = G7D10QueryEnd;
    f->pfnQueryBegin                               = G7D10QueryBegin;
    f->pfnResourceCopyRegion                       = G7D10ResourceCopyRegion;
    f->pfnResourceUpdateSubresourceUP              = G7D10ResourceUpdateSubresourceUP;
    f->pfnSoSetTargets                             = G7D10SoSetTargets;
    f->pfnDrawAuto                                 = G7D10DrawAuto;
    f->pfnSetViewports                             = G7D10SetViewports;
    f->pfnSetScissorRects                          = G7D10SetScissorRects;
    f->pfnClearRenderTargetView                    = G7D10ClearRenderTargetView;
    f->pfnClearDepthStencilView                    = G7D10ClearDepthStencilView;
    f->pfnSetPredication                           = G7D10SetPredication;
    f->pfnQueryGetData                             = G7D10QueryGetData;
    f->pfnFlush                                    = G7D10Flush;
    f->pfnGenMips                                  = G7D10GenMips;
    f->pfnResourceCopy                             = G7D10ResourceCopy;
    f->pfnResourceResolveSubresource               = G7D10ResourceResolveSubresource;
    f->pfnResourceMap                              = G7D10ResourceMap;
    f->pfnResourceUnmap                            = G7D10ResourceUnmap;
    f->pfnResourceIsStagingBusy                    = G7D10ResourceIsStagingBusy;
    f->pfnRelocateDeviceFuncs                      = G7D10RelocateDeviceFuncs;
    f->pfnCalcPrivateResourceSize                  = G7D10CalcPrivateResourceSize;
    f->pfnCalcPrivateOpenedResourceSize            = G7D10CalcPrivateOpenedResourceSize;
    f->pfnCreateResource                           = G7D10CreateResource;
    f->pfnOpenResource                             = G7D10OpenResource;
    f->pfnDestroyResource                          = G7D10DestroyResource;
    f->pfnCalcPrivateShaderResourceViewSize        = G7D10CalcPrivateSrvSize;
    f->pfnCreateShaderResourceView                 = G7D10CreateSrv;
    f->pfnDestroyShaderResourceView                = G7D10DestroySrv;
    f->pfnCalcPrivateRenderTargetViewSize          = G7D10CalcPrivateRtvSize;
    f->pfnCreateRenderTargetView                   = G7D10CreateRtv;
    f->pfnDestroyRenderTargetView                  = G7D10DestroyRtv;
    f->pfnCalcPrivateDepthStencilViewSize          = G7D10CalcPrivateDsvSize;
    f->pfnCreateDepthStencilView                   = G7D10CreateDsv;
    f->pfnDestroyDepthStencilView                  = G7D10DestroyDsv;
    f->pfnCalcPrivateElementLayoutSize             = G7D10CalcPrivateElementLayoutSize;
    f->pfnCreateElementLayout                      = G7D10CreateElementLayout;
    f->pfnDestroyElementLayout                     = G7D10DestroyElementLayout;
    f->pfnCalcPrivateBlendStateSize                = G7D10CalcPrivateBlendStateSize;
    f->pfnCreateBlendState                         = G7D10CreateBlendState;
    f->pfnDestroyBlendState                        = G7D10DestroyBlendState;
    f->pfnCalcPrivateDepthStencilStateSize         = G7D10CalcPrivateDepthStencilStateSize;
    f->pfnCreateDepthStencilState                  = G7D10CreateDepthStencilState;
    f->pfnDestroyDepthStencilState                 = G7D10DestroyDepthStencilState;
    f->pfnCalcPrivateRasterizerStateSize           = G7D10CalcPrivateRasterizerStateSize;
    f->pfnCreateRasterizerState                    = G7D10CreateRasterizerState;
    f->pfnDestroyRasterizerState                   = G7D10DestroyRasterizerState;
    f->pfnCalcPrivateShaderSize                    = G7D10CalcPrivateShaderSize;
    f->pfnCreateVertexShader                       = G7D10CreateVertexShader;
    f->pfnCreateGeometryShader                     = G7D10CreateGeometryShader;
    f->pfnCreatePixelShader                        = G7D10CreatePixelShader;
    f->pfnCalcPrivateGeometryShaderWithStreamOutput = G7D10CalcPrivateGsWithSoSize;
    f->pfnCreateGeometryShaderWithStreamOutput     = G7D10CreateGsWithSo;
    f->pfnDestroyShader                            = G7D10DestroyShader;
    f->pfnCalcPrivateSamplerSize                   = G7D10CalcPrivateSamplerSize;
    f->pfnCreateSampler                            = G7D10CreateSampler;
    f->pfnDestroySampler                           = G7D10DestroySampler;
    f->pfnCalcPrivateQuerySize                     = G7D10CalcPrivateQuerySize;
    f->pfnCreateQuery                              = G7D10CreateQuery;
    f->pfnDestroyQuery                             = G7D10DestroyQuery;
    f->pfnCheckFormatSupport                       = G7D10CheckFormatSupport;
    f->pfnCheckMultisampleQualityLevels            = G7D10CheckMultisampleQualityLevels;
    f->pfnCheckCounterInfo                         = G7D10CheckCounterInfo;
    f->pfnCheckCounter                             = G7D10CheckCounter;
    f->pfnDestroyDevice                            = G7D10DestroyDevice;
    f->pfnSetTextFilterSize                        = G7D10SetTextFilterSize;
}

static HRESULT APIENTRY G7D10CreateDevice(D3D10DDI_HADAPTER hAdp, D3D10DDIARG_CREATEDEVICE *pCreate) {
    G7D10_ADAPTER *ad = d10_adp(hAdp);
    if (!ad || !pCreate || !pCreate->pKTCallbacks || !pCreate->pDeviceFuncs ||
        !pCreate->hDrvDevice.pDrvPrivate || !pCreate->pUMCallbacks ||
        !pCreate->DXGIBaseDDI.pDXGIBaseCallbacks || !pCreate->DXGIBaseDDI.pDXGIDDIBaseFunctions)
        return E_INVALIDARG;

    UINT iface_major = pCreate->Interface >> 16;
    if (iface_major != D3D10_DDI_MAJOR_VERSION && iface_major != D3D11_DDI_MAJOR_VERSION)
        return DXGI_ERROR_UNSUPPORTED;

    G7D10_DEVICE *dev = (G7D10_DEVICE *)pCreate->hDrvDevice.pDrvPrivate;
    d10_zero(dev, sizeof(*dev));
    dev->magic = G7D10_MAGIC_DEVICE;
    dev->adapter = ad;
    dev->hRTDevice = pCreate->hRTDevice;
    dev->hRTCoreLayer = pCreate->hRTCoreLayer;
    dev->interface_ver = pCreate->Interface;
    dev->runtime_ver = pCreate->Version;
    dev->kt_cb = *pCreate->pKTCallbacks;
    dev->um_cb = *pCreate->pUMCallbacks;
    dev->dxgi_cb = *pCreate->DXGIBaseDDI.pDXGIBaseCallbacks;
    dev->sample_mask = 0xFFFFFFFFu;
    dev->blend_factor[0] = dev->blend_factor[1] = dev->blend_factor[2] = dev->blend_factor[3] = 1.0f;

    dev->vs_exec_buf = (DXBC_EXEC_STATE *)d10_alloc(sizeof(DXBC_EXEC_STATE));
    dev->ps_exec_buf = (DXBC_EXEC_STATE *)d10_alloc(sizeof(DXBC_EXEC_STATE));
    if (!dev->vs_exec_buf || !dev->ps_exec_buf) {
        if (dev->vs_exec_buf) d10_free(dev->vs_exec_buf);
        if (dev->ps_exec_buf) d10_free(dev->ps_exec_buf);
        dev->magic = 0u;
        return E_OUTOFMEMORY;
    }

    /* Create WDDM 1.1 node-0 kernel context for PresentDXGI and pfnRenderCb. */
    if (dev->kt_cb.pfnCreateContextCb) {
        D3DDDICB_CREATECONTEXT cc;
        d10_zero(&cc, sizeof(cc));
        cc.NodeOrdinal = 0u;
        cc.EngineAffinity = 1u;
        HRESULT hr = dev->kt_cb.pfnCreateContextCb(dev->hRTDevice.handle, &cc);
        if (FAILED(hr)) {
            d10_free(dev->vs_exec_buf);
            d10_free(dev->ps_exec_buf);
            dev->magic = 0u;
            return hr;
        }
        dev->hContext = cc.hContext;
        dev->cmd_buf = cc.pCommandBuffer;
        dev->cmd_buf_size = cc.CommandBufferSize;
        dev->alloc_list = cc.pAllocationList;
        dev->alloc_list_size = cc.AllocationListSize;
        dev->patch_list = cc.pPatchLocationList;
        dev->patch_list_size = cc.PatchLocationListSize;
    }
    d10_probe_kmd_accel(dev);

    /* Populate the exact D3D10 / D3D10.1 / D3D11 device function table. */
    if (iface_major == D3D11_DDI_MAJOR_VERSION) {
        D3D11DDI_DEVICEFUNCS *f11 = pCreate->p11DeviceFuncs;
        d10_fill_common_funcs((D3D10DDI_DEVICEFUNCS *)f11);
        f11->pfnSetRenderTargets                         = G7D11SetRenderTargets;
        f11->pfnRelocateDeviceFuncs                      = G7D11RelocateDeviceFuncs;
        f11->pfnCalcPrivateResourceSize                  = G7D11CalcPrivateResourceSize;
        f11->pfnCreateResource                           = G7D11CreateResource;
        f11->pfnCalcPrivateShaderResourceViewSize        = G7D11CalcPrivateSrvSize;
        f11->pfnCreateShaderResourceView                 = G7D11CreateSrv;
        f11->pfnCalcPrivateDepthStencilViewSize          = G7D11CalcPrivateDsvSize;
        f11->pfnCreateDepthStencilView                   = G7D11CreateDsv;
        f11->pfnCalcPrivateBlendStateSize                = G7D10_1CalcPrivateBlendStateSize;
        f11->pfnCreateBlendState                         = G7D10_1CreateBlendState;
        f11->pfnCalcPrivateGeometryShaderWithStreamOutput = G7D11CalcPrivateGsWithSoSize;
        f11->pfnCreateGeometryShaderWithStreamOutput     = G7D11CreateGsWithSo;
        f11->pfnResourceConvert                          = G7D10ResourceCopy;
        f11->pfnResourceConvertRegion                    = G7D10ResourceCopyRegion;
        f11->pfnDrawIndexedInstancedIndirect             = G7D11DrawIndexedInstancedIndirect;
        f11->pfnDrawInstancedIndirect                    = G7D11DrawInstancedIndirect;
        f11->pfnCommandListExecute                       = G7D11CommandListExecute;
        f11->pfnHsSetShaderResources                     = G7D10NopSetShaderResources;
        f11->pfnHsSetShader                              = G7D11HsSetShader;
        f11->pfnHsSetSamplers                            = G7D10NopSetSamplers;
        f11->pfnHsSetConstantBuffers                     = G7D10NopSetConstantBuffers;
        f11->pfnDsSetShaderResources                     = G7D10NopSetShaderResources;
        f11->pfnDsSetShader                              = G7D11DsSetShader;
        f11->pfnDsSetSamplers                            = G7D10NopSetSamplers;
        f11->pfnDsSetConstantBuffers                     = G7D10NopSetConstantBuffers;
        f11->pfnCreateHullShader                         = G7D11CreateHullShader;
        f11->pfnCreateDomainShader                       = G7D11CreateDomainShader;
        f11->pfnCheckDeferredContextHandleSizes          = G7D11CheckDcHandleSizes;
        f11->pfnCalcDeferredContextHandleSize            = G7D11CalcDcHandleSize;
        f11->pfnCalcPrivateDeferredContextSize           = G7D11CalcPrivateDcSize;
        f11->pfnCreateDeferredContext                    = G7D11CreateDc;
        f11->pfnAbandonCommandList                       = G7D11AbandonCl;
        f11->pfnCalcPrivateCommandListSize               = G7D11CalcPrivateClSize;
        f11->pfnCreateCommandList                        = G7D11CreateCl;
        f11->pfnDestroyCommandList                       = G7D11DestroyCl;
        f11->pfnCalcPrivateTessellationShaderSize        = G7D11CalcPrivateTessShaderSize;
        f11->pfnPsSetShaderWithIfaces                    = G7D11PsSetShaderWithIfaces;
        f11->pfnVsSetShaderWithIfaces                    = G7D11VsSetShaderWithIfaces;
        f11->pfnGsSetShaderWithIfaces                    = G7D11GsSetShaderWithIfaces;
        f11->pfnHsSetShaderWithIfaces                    = G7D11HsSetShaderWithIfaces;
        f11->pfnDsSetShaderWithIfaces                    = G7D11DsSetShaderWithIfaces;
        f11->pfnCsSetShaderWithIfaces                    = G7D11CsSetShaderWithIfaces;
        f11->pfnCreateComputeShader                      = G7D11CreateComputeShader;
        f11->pfnCsSetShader                              = G7D11CsSetShader;
        f11->pfnCsSetShaderResources                     = G7D10NopSetShaderResources;
        f11->pfnCsSetSamplers                            = G7D10NopSetSamplers;
        f11->pfnCsSetConstantBuffers                     = G7D10NopSetConstantBuffers;
        f11->pfnCalcPrivateUnorderedAccessViewSize       = G7D11CalcPrivateUavSize;
        f11->pfnCreateUnorderedAccessView                = G7D11CreateUav;
        f11->pfnDestroyUnorderedAccessView               = G7D11DestroyUav;
        f11->pfnClearUnorderedAccessViewUint             = G7D11ClearUavUint;
        f11->pfnClearUnorderedAccessViewFloat            = G7D11ClearUavFloat;
        f11->pfnCsSetUnorderedAccessViews                = G7D11CsSetUavs;
        f11->pfnDispatch                                 = G7D11Dispatch;
        f11->pfnDispatchIndirect                         = G7D11DispatchIndirect;
        f11->pfnSetResourceMinLOD                        = G7D11SetResourceMinLod;
        f11->pfnCopyStructureCount                       = G7D11CopyStructureCount;
        /* Only populate build-2 recycle slots when runtime BuildVersion >= 2. */
        if (((pCreate->Version >> 16) & 0xFFFFu) >= 2u) {
            f11->pfnRecycleCommandList                   = G7D11RecycleCl;
            f11->pfnRecycleCreateCommandList             = G7D11RecycleCreateCl;
            f11->pfnRecycleCreateDeferredContext         = G7D11RecycleCreateDc;
            f11->pfnRecycleDestroyCommandList            = G7D11DestroyCl;
        }
    } else if (pCreate->Interface == D3D10_1_DDI_INTERFACE_VERSION ||
               pCreate->Interface == D3D10_1_x_DDI_INTERFACE_VERSION ||
               pCreate->Interface == D3D10_1_x_vista_DDI_INTERFACE_VERSION ||
               pCreate->Interface == D3D10_1_7_DDI_INTERFACE_VERSION) {
        D3D10_1DDI_DEVICEFUNCS *f10_1 = pCreate->p10_1DeviceFuncs;
        d10_fill_common_funcs((D3D10DDI_DEVICEFUNCS *)f10_1);
        f10_1->pfnRelocateDeviceFuncs                    = G7D10_1RelocateDeviceFuncs;
        f10_1->pfnCalcPrivateShaderResourceViewSize      = G7D10_1CalcPrivateSrvSize;
        f10_1->pfnCreateShaderResourceView               = G7D10_1CreateSrv;
        f10_1->pfnCalcPrivateBlendStateSize              = G7D10_1CalcPrivateBlendStateSize;
        f10_1->pfnCreateBlendState                       = G7D10_1CreateBlendState;
        f10_1->pfnResourceConvert                        = G7D10ResourceCopy;
        f10_1->pfnResourceConvertRegion                  = G7D10ResourceCopyRegion;
    } else {
        d10_fill_common_funcs(pCreate->pDeviceFuncs);
    }

    /* Populate DXGI_DDI_BASE_FUNCTIONS (and DXGI1_1 pfnResolveSharedResource when supported). */
    DXGI_DDI_BASE_FUNCTIONS *dx = pCreate->DXGIBaseDDI.pDXGIDDIBaseFunctions;
    dx->pfnPresent                 = G7DxgiPresent;
    dx->pfnGetGammaCaps            = G7DxgiGetGammaCaps;
    dx->pfnSetDisplayMode          = G7DxgiSetDisplayMode;
    dx->pfnSetResourcePriority     = G7DxgiSetResourcePriority;
    dx->pfnQueryResourceResidency  = G7DxgiQueryResourceResidency;
    dx->pfnRotateResourceIdentities = G7DxgiRotateResourceIdentities;
    dx->pfnBlt                     = G7DxgiBlt;
    if (IS_DXGI1_1_BASE_FUNCTIONS(pCreate->Interface, pCreate->Version)) {
        pCreate->DXGIBaseDDI.pDXGIDDIBaseFunctions2->pfnResolveSharedResource = G7DxgiResolveSharedResource;
    }
    return S_OK;
}

/* ============================================================================
 * Adapter Lifecycle & Exported Entry Points (OpenAdapter10 / OpenAdapter10_2)
 * ============================================================================ */

static const UINT64 g7_d10_supported_versions[] = {
    D3D11_0_7_DDI_SUPPORTED,
    D3D11_0_DDI_SUPPORTED,
    D3D10_1_7_DDI_SUPPORTED,
    D3D10_1_x_DDI_SUPPORTED,
    D3D10_1_DDI_SUPPORTED,
    D3D10_0_7_DDI_SUPPORTED,
    D3D10_0_x_DDI_SUPPORTED,
    D3D10_0_DDI_SUPPORTED
};

static HRESULT APIENTRY G7D10GetSupportedVersions(D3D10DDI_HADAPTER hAdp, UINT32 *puEntries,
                                                  UINT64 *pSupportedDDIInterfaceVersions) {
    if (!d10_adp(hAdp) || !puEntries)
        return E_INVALIDARG;
    const UINT32 count = (UINT32)(sizeof(g7_d10_supported_versions) / sizeof(g7_d10_supported_versions[0]));
    if (!pSupportedDDIInterfaceVersions) {
        *puEntries = count;
        return S_OK;
    }
    if (*puEntries < count) {
        *puEntries = count;
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    d10_copy(pSupportedDDIInterfaceVersions, g7_d10_supported_versions, sizeof(g7_d10_supported_versions));
    *puEntries = count;
    return S_OK;
}

static HRESULT APIENTRY G7D10GetCaps(D3D10DDI_HADAPTER hAdp, CONST D3D10_2DDIARG_GETCAPS *pCaps) {
    if (!d10_adp(hAdp) || !pCaps || !pCaps->pData)
        return E_INVALIDARG;

    switch (pCaps->Type) {
    case D3D11DDICAPS_THREADING: {
        if (pCaps->DataSize < sizeof(D3D11DDI_THREADING_CAPS))
            return E_INVALIDARG;
        D3D11DDI_THREADING_CAPS *tc = (D3D11DDI_THREADING_CAPS *)pCaps->pData;
        tc->Caps = 0u;
        return S_OK;
    }
    case D3D11DDICAPS_SHADER: {
        if (pCaps->DataSize < sizeof(D3D11DDI_SHADER_CAPS))
            return E_INVALIDARG;
        D3D11DDI_SHADER_CAPS *sc = (D3D11DDI_SHADER_CAPS *)pCaps->pData;
        sc->Caps = 0u;
        return S_OK;
    }
    case D3D11DDICAPS_3DPIPELINESUPPORT: {
        if (pCaps->DataSize < sizeof(D3D11DDI_3DPIPELINESUPPORT_CAPS))
            return E_INVALIDARG;
        D3D11DDI_3DPIPELINESUPPORT_CAPS *pc = (D3D11DDI_3DPIPELINESUPPORT_CAPS *)pCaps->pData;
        pc->Caps = D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0) |
                   D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_1);
        return S_OK;
    }
    default:
        return E_NOTIMPL;
    }
}

static HRESULT APIENTRY G7D10CloseAdapter(D3D10DDI_HADAPTER hAdp) {
    G7D10_ADAPTER *ad = d10_adp(hAdp);
    if (!ad)
        return E_INVALIDARG;
    ad->magic = 0u;
    d10_free(ad);
    return S_OK;
}

static HRESULT d10_open_adapter_common(D3D10DDIARG_OPENADAPTER *pOpen, BOOLEAN is_10_2) {
    if (!pOpen || !pOpen->pAdapterCallbacks || !pOpen->pAdapterFuncs)
        return E_INVALIDARG;
    if (!is_10_2) {
        UINT maj = pOpen->Interface >> 16;
        if (maj != D3D10_DDI_MAJOR_VERSION)
            return DXGI_ERROR_UNSUPPORTED;
    }

    G7D10_ADAPTER *ad = (G7D10_ADAPTER *)d10_alloc(sizeof(*ad));
    if (!ad)
        return E_OUTOFMEMORY;

    ad->magic = G7D10_MAGIC_ADAPTER;
    ad->hRTAdapter = pOpen->hRTAdapter;
    ad->interface_ver = pOpen->Interface;
    ad->runtime_ver = pOpen->Version;
    ad->cb = *pOpen->pAdapterCallbacks;

    pOpen->hAdapter.pDrvPrivate = ad;
    if (is_10_2) {
        pOpen->pAdapterFuncs_2->pfnCalcPrivateDeviceSize = G7D10CalcPrivateDeviceSize;
        pOpen->pAdapterFuncs_2->pfnCreateDevice          = G7D10CreateDevice;
        pOpen->pAdapterFuncs_2->pfnCloseAdapter          = G7D10CloseAdapter;
        pOpen->pAdapterFuncs_2->pfnGetSupportedVersions  = G7D10GetSupportedVersions;
        pOpen->pAdapterFuncs_2->pfnGetCaps               = G7D10GetCaps;
    } else {
        pOpen->pAdapterFuncs->pfnCalcPrivateDeviceSize   = G7D10CalcPrivateDeviceSize;
        pOpen->pAdapterFuncs->pfnCreateDevice            = G7D10CreateDevice;
        pOpen->pAdapterFuncs->pfnCloseAdapter            = G7D10CloseAdapter;
    }
    return S_OK;
}

__declspec(dllexport) HRESULT APIENTRY OpenAdapter10(D3D10DDIARG_OPENADAPTER *pOpenData) {
    return d10_open_adapter_common(pOpenData, FALSE);
}

__declspec(dllexport) HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *pOpenData) {
    return d10_open_adapter_common(pOpenData, TRUE);
}

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID reserved) {
    (void)hInst;
    if (reason == DLL_PROCESS_ATTACH)
        return d10_get_heap() != NULL ? TRUE : FALSE;
    if (reason == DLL_PROCESS_DETACH && !reserved) {
        PVOID h = InterlockedExchangePointer((PVOID volatile *)&g7_d10_heap, NULL);
        if (h)
            (void)RtlDestroyHeap(h);
    }
    return TRUE;
}
