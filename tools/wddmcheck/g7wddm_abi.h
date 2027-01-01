/* SPDX-License-Identifier: MIT
 * WDDM D3DKMT kernel thunk ABI definitions and exit codes for the Glass7
 * Windows 7 SP1 x64 WDDM 1.1 active-display diagnostic (G7WDDM.EXE).
 */
#ifndef G7WDDM_ABI_H
#define G7WDDM_ABI_H

#include <stddef.h>
#include <stdint.h>

/* Exit codes */
#define G7WDDM_EXIT_WDDM_1_1     0u /* Physical active display is WDDM 1.1+ (>= 1105) */
#define G7WDDM_EXIT_NOT_WDDM_1_1 1u /* Completed cleanly; XDDM, WDDM 1.0, or prerelease 1.1 */
#define G7WDDM_EXIT_IO_FAIL      2u /* Stdout write or output-budget error */
#define G7WDDM_EXIT_UNSUP_OS     3u /* Unsupported OS (< NT 6.0) or non-AMD64 */

/* Hard ASCII output limit suitable for COM1 capture */
#define G7WDDM_MAX_OUT_BYTES     499u

/* D3DKMT adapter open path codes (open_via) */
#define G7WDDM_OPEN_NONE         0u
#define G7WDDM_OPEN_GDINAME      1u /* D3DKMTOpenAdapterFromGdiDisplayName(primary_dev) */
#define G7WDDM_OPEN_HDC          2u /* D3DKMTOpenAdapterFromHdc(CreateDCW single display) */

/* KMTQUERYADAPTERINFOTYPE values from WDK d3dkmthk.h */
#define G7_KMTQAITYPE_UMDRIVERNAME       1u
#define G7_KMTQAITYPE_GETSEGMENTSIZE     3u
#define G7_KMTQAITYPE_FLIPQUEUEINFO      5u
#define G7_KMTQAITYPE_ADAPTERADDRESS     6u
#define G7_KMTQAITYPE_VIRTUALADDRESSINFO 12u
#define G7_KMTQAITYPE_DRIVERVERSION      13u
#define G7_KMTQAITYPE_ADAPTERTYPE        15u /* Win8+ / WDDM 1.2+ dxgkrnl */
#define G7_KMTQAITYPE_WDDM_1_2_CAPS      17u /* Win8+ / WDDM 1.2+ dxgkrnl */

/* KMTUMDVERSION values from WDK d3dkmthk.h */
#define G7_KMTUMDVERSION_DX9             0u
#define G7_KMTUMDVERSION_DX10            1u
#define G7_KMTUMDVERSION_DX11            2u

/* D3DKMT_DRIVERVERSION (_QAI_DRIVERVERSION) values from WDK d3dkmthk.h */
#define G7_WDDM_1_0                      1000u
#define G7_WDDM_1_1_PRERELEASE           1102u
#define G7_WDDM_1_1                      1105u
#define G7_WDDM_1_2                      1200u
#define G7_WDDM_1_3                      1300u

/* D3DKMT_WDDM_1_2_CAPS.Value bit masks from WDK d3dkmdt.h */
#define G7_C12_SUPPORT_NON_VGA           (1u << 0)
#define G7_C12_SUPPORT_SMOOTH_ROTATION   (1u << 1)
#define G7_C12_SUPPORT_PER_ENGINE_TDR    (1u << 2)
#define G7_C12_SUPPORT_KM_CMD_BUF        (1u << 3) /* Win7/WDDM 1.1+ GDI HW accel (DxgkDdiRenderKm) */
#define G7_C12_SUPPORT_CCD               (1u << 4)
#define G7_C12_SUPPORT_SW_DEV_BITMAPS    (1u << 5)

/* D3DKMT_VIRTUALADDRESSFLAGS bit masks */
#define G7_VA_SUPPORTED                  (1u << 0)

/* Unattempted NTSTATUS sentinel (never 0x00000000) */
#define G7_NT_UNATTEMPTED                0xFFFFFFFFu

typedef uint32_t G7_D3DKMT_HANDLE;

typedef struct {
    WCHAR            DeviceName[32];
    G7_D3DKMT_HANDLE hAdapter;
    LUID             AdapterLuid;
    uint32_t         VidPnSourceId;
} G7_D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME;

typedef struct {
    HDC              hDc;
    G7_D3DKMT_HANDLE hAdapter;
    LUID             AdapterLuid;
    uint32_t         VidPnSourceId;
} G7_D3DKMT_OPENADAPTERFROMHDC;

typedef struct {
    G7_D3DKMT_HANDLE hAdapter;
} G7_D3DKMT_CLOSEADAPTER;

typedef struct {
    G7_D3DKMT_HANDLE hAdapter;
    uint32_t         Type;
    void            *pPrivateDriverData;
    uint32_t         PrivateDriverDataSize;
} G7_D3DKMT_QUERYADAPTERINFO;

typedef struct {
    uint32_t Version;
    WCHAR    UmdFileName[260];
} G7_D3DKMT_UMDFILENAMEINFO;

typedef struct {
    uint64_t DedicatedVideoMemorySize;
    uint64_t DedicatedSystemMemorySize;
    uint64_t SharedSystemMemorySize;
} G7_D3DKMT_SEGMENTSIZEINFO;

typedef struct {
    uint32_t MaxHardwareFlipQueueLength;
    uint32_t MaxSoftwareFlipQueueLength;
    uint32_t FlipFlags;
} G7_D3DKMT_FLIPQUEUEINFO;

typedef struct {
    uint32_t BusNumber;
    uint32_t DeviceNumber;
    uint32_t FunctionNumber;
} G7_D3DKMT_ADAPTERADDRESS;

typedef struct {
    uint32_t VirtualAddressFlags;
} G7_D3DKMT_VIRTUALADDRESSINFO;

typedef struct {
    uint32_t Value;
} G7_D3DKMT_ADAPTERTYPE;

typedef struct {
    uint32_t GraphicsPreemptionGranularity;
    uint32_t ComputePreemptionGranularity;
    uint32_t Value;
} G7_D3DKMT_WDDM_1_2_CAPS;

/* C99 compile-time ABI size and layout assertions for x64 Win7 structs */
#define G7WDDM_STATIC_ASSERT(name, cond) \
    typedef char g7wddm_assert_##name[(cond) ? 1 : -1]

G7WDDM_STATIC_ASSERT(open_gdiname_size,
    sizeof(G7_D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME) == 80);
G7WDDM_STATIC_ASSERT(open_gdiname_off_adapter,
    offsetof(G7_D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME, hAdapter) == 64);
G7WDDM_STATIC_ASSERT(open_gdiname_off_luid,
    offsetof(G7_D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME, AdapterLuid) == 68);
G7WDDM_STATIC_ASSERT(open_gdiname_off_vidpn,
    offsetof(G7_D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME, VidPnSourceId) == 76);

G7WDDM_STATIC_ASSERT(open_hdc_size,
    sizeof(G7_D3DKMT_OPENADAPTERFROMHDC) == (sizeof(void *) == 8 ? 24 : 16));
G7WDDM_STATIC_ASSERT(open_hdc_off_luid,
    offsetof(G7_D3DKMT_OPENADAPTERFROMHDC, AdapterLuid) == (sizeof(void *) == 8 ? 12 : 8));
G7WDDM_STATIC_ASSERT(open_hdc_off_vidpn,
    offsetof(G7_D3DKMT_OPENADAPTERFROMHDC, VidPnSourceId) == (sizeof(void *) == 8 ? 20 : 12));

G7WDDM_STATIC_ASSERT(close_size,
    sizeof(G7_D3DKMT_CLOSEADAPTER) == 4);
G7WDDM_STATIC_ASSERT(query_size,
    sizeof(G7_D3DKMT_QUERYADAPTERINFO) == (sizeof(void *) == 8 ? 24 : 16));
G7WDDM_STATIC_ASSERT(query_off_ptr,
    offsetof(G7_D3DKMT_QUERYADAPTERINFO, pPrivateDriverData) == 8);
G7WDDM_STATIC_ASSERT(query_off_sz,
    offsetof(G7_D3DKMT_QUERYADAPTERINFO, PrivateDriverDataSize) == (sizeof(void *) == 8 ? 16 : 12));

G7WDDM_STATIC_ASSERT(umd_size,
    sizeof(G7_D3DKMT_UMDFILENAMEINFO) == 524);
G7WDDM_STATIC_ASSERT(seg_size,
    sizeof(G7_D3DKMT_SEGMENTSIZEINFO) == 24);
G7WDDM_STATIC_ASSERT(flip_size,
    sizeof(G7_D3DKMT_FLIPQUEUEINFO) == 12);
G7WDDM_STATIC_ASSERT(addr_size,
    sizeof(G7_D3DKMT_ADAPTERADDRESS) == 12);
G7WDDM_STATIC_ASSERT(va_size,
    sizeof(G7_D3DKMT_VIRTUALADDRESSINFO) == 4);
G7WDDM_STATIC_ASSERT(atype_size,
    sizeof(G7_D3DKMT_ADAPTERTYPE) == 4);
G7WDDM_STATIC_ASSERT(caps12_size,
    sizeof(G7_D3DKMT_WDDM_1_2_CAPS) == 12);

#endif /* G7WDDM_ABI_H */
