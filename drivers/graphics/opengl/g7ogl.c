/* SPDX-License-Identifier: MIT
 * Glass7 Windows 7 SP1 x64 OpenGL Installable Client Driver (g7ogl.dll).
 *
 * Implements the full Windows OpenGL ICD DDI (DrvValidateVersion, DrvDescribePixelFormat,
 * DrvSetPixelFormat, DrvCreateContext, DrvCreateLayerContext, DrvDeleteContext,
 * DrvSetContext returning 336-entry GLCLTPROCTABLE, DrvReleaseContext, DrvSwapBuffers,
 * DrvGetProcAddress, DrvCopyContext, DrvShareLists, DrvDescribeLayerPlane,
 * DrvSetLayerPaletteEntries, DrvGetLayerPaletteEntries, DrvRealizeLayerPalette,
 * DrvSwapLayerBuffers, DrvPresentBuffers, DrvSetCallbackProcs, DrvSwapMultipleBuffers).
 *
 * Freestanding PE32+ DLL linking strictly against Win7-guaranteed ntdll.dll (ntdllp.lib).
 * Also supports -DG7OGL_HOST_TEST=1 for direct host E2E render-to-buffer verification.
 */
#include <stddef.h>
#include <stdint.h>

#ifdef G7OGL_HOST_TEST
#include <stdlib.h>

#define APIENTRY
#define WINAPI
#define CONST const
#define TRUE  1
#define FALSE 0
#define G7OGL_EXPORT

typedef int                 BOOL;
typedef unsigned char       BYTE;
typedef unsigned short      WORD;
typedef unsigned int        UINT;
typedef int                 INT;
typedef int32_t             LONG;
typedef uint32_t            ULONG;
typedef uint32_t            DWORD;
typedef uint32_t            COLORREF;
typedef void                VOID;
typedef void               *HDC;
typedef void               *HWND;
typedef void               *HINSTANCE;
typedef void               *LPVOID;
typedef void               *HANDLE;
typedef const char         *LPCSTR;
typedef void              (*PROC)(void);
typedef ULONG               DHGLRC;

typedef uint32_t            GLenum;
typedef uint8_t             GLboolean;
typedef uint32_t            GLbitfield;
typedef int8_t              GLbyte;
typedef int16_t             GLshort;
typedef int32_t             GLint;
typedef int32_t             GLsizei;
typedef uint8_t             GLubyte;
typedef uint16_t            GLushort;
typedef uint32_t            GLuint;
typedef float               GLfloat;
typedef float               GLclampf;
typedef double              GLdouble;
typedef double              GLclampd;
typedef void                GLvoid;

typedef struct { LONG left, top, right, bottom; } RECT;
typedef struct { DWORD LowPart; LONG HighPart; } LUID;

typedef struct tagPIXELFORMATDESCRIPTOR {
    WORD  nSize, nVersion;
    DWORD dwFlags;
    BYTE  iPixelType, cColorBits, cRedBits, cRedShift, cGreenBits, cGreenShift;
    BYTE  cBlueBits, cBlueShift, cAlphaBits, cAlphaShift, cAccumBits;
    BYTE  cAccumRedBits, cAccumGreenBits, cAccumBlueBits, cAccumAlphaBits;
    BYTE  cDepthBits, cStencilBits, cAuxBuffers, iLayerType, bReserved;
    DWORD dwLayerMask, dwVisibleMask, dwDamageMask;
} PIXELFORMATDESCRIPTOR, *LPPIXELFORMATDESCRIPTOR;

typedef struct tagLAYERPLANEDESCRIPTOR {
    WORD  nSize, nVersion;
    DWORD dwFlags;
    BYTE  iPixelType, cColorBits, cRedBits, cRedShift, cGreenBits, cGreenShift;
    BYTE  cBlueBits, cBlueShift, cAlphaBits, cAlphaShift, cAccumBits;
    BYTE  cAccumRedBits, cAccumGreenBits, cAccumBlueBits, cAccumAlphaBits;
    BYTE  cDepthBits, cStencilBits, cAuxBuffers, iLayerPlane, bReserved;
    COLORREF crTransparent;
} LAYERPLANEDESCRIPTOR, *LPLAYERPLANEDESCRIPTOR;

typedef struct _WGLSWAP { HDC hdc; UINT uiFlags; } WGLSWAP;
typedef struct _PRESENTBUFFERS {
    HANDLE hSurface; LUID luidAdapter; uint64_t ullPresentToken; LPVOID pPrivData;
} PRESENTBUFFERS, *LPPRESENTBUFFERS;
typedef struct _PRESENTBUFFERSCB {
    UINT nVersion, syncType; LUID luidAdapter; LPVOID pPrivData; RECT updateRect;
} PRESENTBUFFERSCB, *LPPRESENTBUFFERSCB;

#define PFD_TYPE_RGBA        0
#define PFD_MAIN_PLANE       0
#define PFD_DOUBLEBUFFER     0x00000001u
#define PFD_DRAW_TO_WINDOW   0x00000004u
#define PFD_SUPPORT_OPENGL   0x00000020u
#define PFD_SWAP_COPY        0x00000400u
#define WGL_SWAP_MAIN_PLANE  0x00000001u
#define OPENGL_VERSION_110_ENTRIES 336

/* Core GL 1.1 constants needed in host mode */
#define GL_FALSE 0
#define GL_TRUE  1
#define GL_NO_ERROR 0
#define GL_INVALID_ENUM 0x0500
#define GL_INVALID_VALUE 0x0501
#define GL_INVALID_OPERATION 0x0502
#define GL_STACK_OVERFLOW 0x0503
#define GL_STACK_UNDERFLOW 0x0504
#define GL_OUT_OF_MEMORY 0x0505
#define GL_POINTS 0x0000
#define GL_LINES 0x0001
#define GL_LINE_LOOP 0x0002
#define GL_LINE_STRIP 0x0003
#define GL_TRIANGLES 0x0004
#define GL_TRIANGLE_STRIP 0x0005
#define GL_TRIANGLE_FAN 0x0006
#define GL_QUADS 0x0007
#define GL_QUAD_STRIP 0x0008
#define GL_POLYGON 0x0009
#define GL_NEVER 0x0200
#define GL_LESS 0x0201
#define GL_EQUAL 0x0202
#define GL_LEQUAL 0x0203
#define GL_GREATER 0x0204
#define GL_NOTEQUAL 0x0205
#define GL_GEQUAL 0x0206
#define GL_ALWAYS 0x0207
#define GL_ZERO 0
#define GL_ONE 1
#define GL_SRC_COLOR 0x0300
#define GL_ONE_MINUS_SRC_COLOR 0x0301
#define GL_SRC_ALPHA 0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_DST_ALPHA 0x0304
#define GL_ONE_MINUS_DST_ALPHA 0x0305
#define GL_DST_COLOR 0x0306
#define GL_ONE_MINUS_DST_COLOR 0x0307
#define GL_FRONT 0x0404
#define GL_BACK 0x0405
#define GL_FRONT_AND_BACK 0x0408
#define GL_CW 0x0900
#define GL_CCW 0x0901
#define GL_CULL_FACE 0x0B44
#define GL_LIGHTING 0x0B50
#define GL_DEPTH_TEST 0x0B71
#define GL_ALPHA_TEST 0x0BC0
#define GL_BLEND 0x0BE2
#define GL_SCISSOR_TEST 0x0C11
#define GL_TEXTURE_2D 0x0DE1
#define GL_NORMALIZE 0x0BA1
#define GL_COLOR_MATERIAL 0x0B57
#define GL_LIGHT0 0x4000
#define GL_AMBIENT 0x1200
#define GL_DIFFUSE 0x1201
#define GL_SPECULAR 0x1202
#define GL_POSITION 0x1203
#define GL_AMBIENT_AND_DIFFUSE 0x1602
#define GL_LIGHT_MODEL_AMBIENT 0x0B53
#define GL_MODELVIEW 0x1700
#define GL_PROJECTION 0x1701
#define GL_TEXTURE 0x1702
#define GL_MODELVIEW_MATRIX 0x0BA6
#define GL_PROJECTION_MATRIX 0x0BA7
#define GL_TEXTURE_MATRIX 0x0BA8
#define GL_VIEWPORT 0x0BA2
#define GL_MATRIX_MODE 0x0BA0
#define GL_MAX_TEXTURE_SIZE 0x0D33
#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_PACK_ALIGNMENT 0x0D05
#define GL_DEPTH_BUFFER_BIT 0x00000100
#define GL_STENCIL_BUFFER_BIT 0x00000400
#define GL_COLOR_BUFFER_BIT 0x00004000
#define GL_BYTE 0x1400
#define GL_UNSIGNED_BYTE 0x1401
#define GL_SHORT 0x1402
#define GL_UNSIGNED_SHORT 0x1403
#define GL_INT 0x1404
#define GL_UNSIGNED_INT 0x1405
#define GL_FLOAT 0x1406
#define GL_DOUBLE 0x140A
#define GL_DEPTH_COMPONENT 0x1902
#define GL_ALPHA 0x1906
#define GL_RGB 0x1907
#define GL_RGBA 0x1908
#define GL_LUMINANCE 0x1909
#define GL_LUMINANCE_ALPHA 0x190A
#define GL_NEAREST 0x2600
#define GL_LINEAR 0x2601
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_CLAMP 0x2900
#define GL_REPEAT 0x2901
#define GL_TEXTURE_ENV 0x2300
#define GL_TEXTURE_ENV_MODE 0x2200
#define GL_MODULATE 0x2100
#define GL_DECAL 0x2101
#define GL_REPLACE 0x1E01
#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_EXTENSIONS 0x1F03
#define GL_VERTEX_ARRAY 0x8074
#define GL_NORMAL_ARRAY 0x8075
#define GL_COLOR_ARRAY 0x8076
#define GL_TEXTURE_COORD_ARRAY 0x8078

typedef struct _GLDISPATCHTABLE {
    void (*entries[OPENGL_VERSION_110_ENTRIES])(void);
} GLDISPATCHTABLE, *PGLDISPATCHTABLE;

typedef struct _GLCLTPROCTABLE {
    int cEntries;
    GLDISPATCHTABLE glDispatchTable;
} GLCLTPROCTABLE, *PGLCLTPROCTABLE;

typedef void (*PFN_SETPROCTABLE)(PGLCLTPROCTABLE);
typedef void (*PFN_SETCURRENTVALUE)(void *);
typedef void *(*PFN_GETCURRENTVALUE)(void);
typedef BOOL (*PFN_PRESENTBUFFERS)(HDC, LPPRESENTBUFFERSCB);

#else /* Windows x64 WDDM ICD build */

#include <windows.h>
typedef LONG NTSTATUS;
#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (((NTSTATUS)(Status)) >= 0)
#endif
#include <gl/GL.h>
#include <gldrv.h>
#include <d3dkmthk.h>
#include "render_cmd.h"

#define G7OGL_EXPORT

_Static_assert(sizeof(GLDISPATCHTABLE) == OPENGL_VERSION_110_ENTRIES * sizeof(void *),
               "Win64 GLDISPATCHTABLE must have 336 entries");

int _fltused = 1;

/* Win7 ntdll.dll imports (resolved from WDK ntdllp.lib — zero CRT, zero gdi32.lib). */
#ifndef HEAP_GROWABLE
#define HEAP_GROWABLE 0x00000002u
#endif
#ifndef HEAP_ZERO_MEMORY
#define HEAP_ZERO_MEMORY 0x00000008u
#endif

typedef struct _G7_UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR  Buffer;
} G7_UNICODE_STRING;

typedef struct _G7_ANSI_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PCHAR  Buffer;
} G7_ANSI_STRING;

__declspec(dllimport) PVOID   NTAPI RtlCreateHeap(ULONG, PVOID, SIZE_T, SIZE_T, PVOID, PVOID);
__declspec(dllimport) PVOID   NTAPI RtlDestroyHeap(PVOID);
__declspec(dllimport) PVOID   NTAPI RtlAllocateHeap(PVOID, ULONG, SIZE_T);
__declspec(dllimport) BOOLEAN NTAPI RtlFreeHeap(PVOID, ULONG, PVOID);
__declspec(dllimport) VOID    NTAPI RtlInitializeSRWLock(PVOID);
__declspec(dllimport) VOID    NTAPI RtlAcquireSRWLockExclusive(PVOID);
__declspec(dllimport) VOID    NTAPI RtlReleaseSRWLockExclusive(PVOID);
__declspec(dllimport) VOID    NTAPI RtlInitUnicodeString(G7_UNICODE_STRING *, PCWSTR);
__declspec(dllimport) VOID    NTAPI RtlInitAnsiString(G7_ANSI_STRING *, LPCSTR);
__declspec(dllimport) NTSTATUS NTAPI LdrGetDllHandle(PWSTR, PULONG, G7_UNICODE_STRING *, PVOID *);
__declspec(dllimport) NTSTATUS NTAPI LdrLoadDll(PWSTR, PULONG, G7_UNICODE_STRING *, PVOID *);
__declspec(dllimport) NTSTATUS NTAPI LdrGetProcedureAddress(PVOID, G7_ANSI_STRING *, ULONG, PVOID *);

/* Lazy-resolved Win32 GDI/User/D3DKMT functions (resolved OUTSIDE DllMain to avoid loader lock). */
typedef int  (WINAPI *PFN_SetDIBitsToDevice)(HDC, int, int, DWORD, DWORD, int, int, UINT, UINT,
                                             CONST VOID *, CONST BITMAPINFO *, UINT);
typedef int  (WINAPI *PFN_GetClipBox)(HDC, LPRECT);
typedef HWND (WINAPI *PFN_WindowFromDC)(HDC);
typedef BOOL (WINAPI *PFN_GetClientRect)(HWND, LPRECT);
typedef NTSTATUS (APIENTRY *PFN_D3DKMTOpenAdapterFromHdc)(D3DKMT_OPENADAPTERFROMHDC *);
typedef NTSTATUS (APIENTRY *PFN_D3DKMTCloseAdapter)(CONST D3DKMT_CLOSEADAPTER *);
typedef NTSTATUS (APIENTRY *PFN_D3DKMTEscape)(CONST D3DKMT_ESCAPE *);
typedef HANDLE   (WINAPI *PFN_CreateFileA)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES,
                                           DWORD, DWORD, HANDLE);
typedef BOOL     (WINAPI *PFN_DeviceIoControl)(HANDLE, DWORD, LPVOID, DWORD,
                                               LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
typedef BOOL     (WINAPI *PFN_CloseHandle)(HANDLE);

static struct {
    volatile LONG               initialized;
    PFN_SetDIBitsToDevice       pfnSetDIBitsToDevice;
    PFN_GetClipBox              pfnGetClipBox;
    PFN_WindowFromDC            pfnWindowFromDC;
    PFN_GetClientRect           pfnGetClientRect;
    PFN_D3DKMTOpenAdapterFromHdc pfnOpenAdapterFromHdc;
    PFN_D3DKMTCloseAdapter      pfnCloseAdapter;
    PFN_D3DKMTEscape            pfnEscape;
    PFN_CreateFileA             pfnCreateFileA;
    PFN_DeviceIoControl         pfnDeviceIoControl;
    PFN_CloseHandle             pfnCloseHandle;
} g7_win32;

static PVOID g7_find_dll(PCWSTR name) {
    G7_UNICODE_STRING us;
    PVOID mod = NULL;
    RtlInitUnicodeString(&us, name);
    if (NT_SUCCESS(LdrGetDllHandle(NULL, NULL, &us, &mod)) && mod)
        return mod;
    if (NT_SUCCESS(LdrLoadDll(NULL, NULL, &us, &mod)) && mod)
        return mod;
    return NULL;
}

static PVOID g7_find_proc(PVOID mod, const char *name) {
    if (!mod || !name) return NULL;
    G7_ANSI_STRING as;
    PVOID fn = NULL;
    RtlInitAnsiString(&as, name);
    if (NT_SUCCESS(LdrGetProcedureAddress(mod, &as, 0u, &fn)))
        return fn;
    return NULL;
}

static void g7_ensure_win32(void) {
    if (g7_win32.initialized)
        return;
    PVOID gdi = g7_find_dll(L"gdi32.dll");
    PVOID usr = g7_find_dll(L"user32.dll");
    if (gdi) {
        g7_win32.pfnSetDIBitsToDevice  = (PFN_SetDIBitsToDevice)g7_find_proc(gdi, "SetDIBitsToDevice");
        g7_win32.pfnGetClipBox         = (PFN_GetClipBox)g7_find_proc(gdi, "GetClipBox");
        g7_win32.pfnOpenAdapterFromHdc = (PFN_D3DKMTOpenAdapterFromHdc)g7_find_proc(gdi, "D3DKMTOpenAdapterFromHdc");
        g7_win32.pfnCloseAdapter       = (PFN_D3DKMTCloseAdapter)g7_find_proc(gdi, "D3DKMTCloseAdapter");
        g7_win32.pfnEscape             = (PFN_D3DKMTEscape)g7_find_proc(gdi, "D3DKMTEscape");
    }
    if (usr) {
        g7_win32.pfnWindowFromDC       = (PFN_WindowFromDC)g7_find_proc(usr, "WindowFromDC");
        g7_win32.pfnGetClientRect      = (PFN_GetClientRect)g7_find_proc(usr, "GetClientRect");
    }
    {
        PVOID k32 = g7_find_dll(L"kernel32.dll");
        if (k32) {
            g7_win32.pfnCreateFileA     = (PFN_CreateFileA)g7_find_proc(k32, "CreateFileA");
            g7_win32.pfnDeviceIoControl = (PFN_DeviceIoControl)g7_find_proc(k32, "DeviceIoControl");
            g7_win32.pfnCloseHandle     = (PFN_CloseHandle)g7_find_proc(k32, "CloseHandle");
        }
    }
    InterlockedExchange(&g7_win32.initialized, 1);
}

#endif /* G7OGL_HOST_TEST */

#include "../../../include/gxp.h"

/* Additional GL 1.2 - 2.1 / WGL constants */
#ifndef GL_BGRA_EXT
#define GL_BGRA_EXT                  0x80E1u
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE             0x812Fu
#endif
#ifndef GL_TEXTURE0
#define GL_TEXTURE0                  0x84C0u
#endif
#ifndef GL_ARRAY_BUFFER
#define GL_ARRAY_BUFFER              0x8892u
#endif
#ifndef GL_ELEMENT_ARRAY_BUFFER
#define GL_ELEMENT_ARRAY_BUFFER      0x8893u
#endif
#ifndef GL_FUNC_ADD
#define GL_FUNC_ADD                  0x8006u
#endif
#ifndef GL_MIN
#define GL_MIN                       0x8007u
#endif
#ifndef GL_MAX
#define GL_MAX                       0x8008u
#endif
#ifndef GL_FUNC_SUBTRACT
#define GL_FUNC_SUBTRACT             0x800Au
#endif
#ifndef GL_FUNC_REVERSE_SUBTRACT
#define GL_FUNC_REVERSE_SUBTRACT     0x800Bu
#endif
#ifndef GL_CONSTANT_COLOR
#define GL_CONSTANT_COLOR            0x8001u
#endif
#ifndef GL_ONE_MINUS_CONSTANT_COLOR
#define GL_ONE_MINUS_CONSTANT_COLOR  0x8002u
#endif
#ifndef GL_CONSTANT_ALPHA
#define GL_CONSTANT_ALPHA            0x8003u
#endif
#ifndef GL_ONE_MINUS_CONSTANT_ALPHA
#define GL_ONE_MINUS_CONSTANT_ALPHA  0x8004u
#endif
#ifndef GL_SHADING_LANGUAGE_VERSION
#define GL_SHADING_LANGUAGE_VERSION  0x8B8Cu
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE      0x8CD5u
#endif

/* ---- Freestanding memory, lock, and math primitives ---- */

#ifndef G7OGL_HOST_TEST
static PVOID volatile g7_ogl_heap = NULL;
static PVOID g7_ogl_lock = NULL;

static PVOID ogl_get_heap(void) {
    PVOID h = g7_ogl_heap;
    if (h) return h;
    PVOID created = RtlCreateHeap(HEAP_GROWABLE, NULL, 0u, 0u, NULL, NULL);
    if (!created) return NULL;
    PVOID prev = InterlockedCompareExchangePointer((PVOID volatile *)&g7_ogl_heap, created, NULL);
    if (prev) { (void)RtlDestroyHeap(created); return prev; }
    return created;
}

static void *ogl_alloc(size_t bytes) {
    if (bytes == 0u) bytes = 1u;
    PVOID h = ogl_get_heap();
    return h ? RtlAllocateHeap(h, HEAP_ZERO_MEMORY, bytes) : NULL;
}

static void ogl_free(void *ptr) {
    if (ptr && g7_ogl_heap) (void)RtlFreeHeap(g7_ogl_heap, 0u, ptr);
}

static void ogl_lock(void)   { RtlAcquireSRWLockExclusive(&g7_ogl_lock); }
static void ogl_unlock(void) { RtlReleaseSRWLockExclusive(&g7_ogl_lock); }

void *memset(void *dst, int val, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    while (n--) *p++ = (uint8_t)val;
    return dst;
}
void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}
void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d == s || n == 0u) return dst;
    if (d < s) { while (n--) *d++ = *s++; }
    else { d += n; s += n; while (n--) *--d = *--s; }
    return dst;
}
#else
static void *ogl_alloc(size_t bytes) { return calloc(1u, bytes ? bytes : 1u); }
static void ogl_free(void *ptr)      { free(ptr); }
static void ogl_lock(void)           {}
static void ogl_unlock(void)         {}
#endif

static void ogl_zero(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    while (n--) *p++ = 0u;
}
static void ogl_copy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}
static int ogl_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        ++a; ++b;
    }
    return (*a == '\0' && *b == '\0');
}

/* Freestanding IEEE-754 float helpers (zero libm). */
static uint32_t ogl_f2u(float f) { union { float f; uint32_t u; } v; v.f = f; return v.u; }
static float    ogl_u2f(uint32_t u) { union { float f; uint32_t u; } v; v.u = u; return v.f; }
static float    ogl_clamp01(float x) { return (x <= 0.0f) ? 0.0f : ((x >= 1.0f) ? 1.0f : x); }
static uint8_t  ogl_f2u8(float x) { return (uint8_t)(ogl_clamp01(x) * 255.0f + 0.5f); }

static float ogl_floorf(float x) {
    uint32_t u = ogl_f2u(x);
    uint32_t exp = (u >> 23) & 0xFFu;
    if (exp == 0xFFu) return x;
    if (exp < 127u) return ((u & 0x7FFFFFFFu) == 0u) ? x : ((u & 0x80000000u) ? -1.0f : 0.0f);
    if (exp >= 150u) return x;
    uint32_t mask = (1u << (150u - exp)) - 1u;
    float t = ogl_u2f(u & ~mask);
    return ((u & 0x80000000u) && (u & mask)) ? (t - 1.0f) : t;
}
static float ogl_ceilf(float x) { return -ogl_floorf(-x); }

static float ogl_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
    uint32_t u = ogl_f2u(x);
    float y = ogl_u2f((u >> 1) + 0x1FC00000u);
    for (int i = 0; i < 5; ++i) y = 0.5f * (y + x / y);
    return y;
}

static void ogl_sincosf(float rad, float *s, float *c) {
    const float two_pi = 6.28318530718f;
    const float pi = 3.14159265359f;
    const float half_pi = 1.57079632679f;
    float k = ogl_floorf(rad * 0.15915494309f + 0.5f);
    float r = rad - k * two_pi;
    float sc = 1.0f;
    if (r > half_pi)       { r = pi - r; sc = -1.0f; }
    else if (r < -half_pi) { r = -pi - r; sc = -1.0f; }
    float r2 = r * r;
    *s = r * (1.0f + r2 * (-0.16666667f + r2 * (0.008333331f - r2 * 0.000198409f)));
    *c = sc * (1.0f + r2 * (-0.5f + r2 * (0.04166664f - r2 * 0.00138884f)));
}

/* ---- ICD Context, Shared Textures/VBOs, and State Machine ---- */

#define G7OGL_MAX_CONTEXTS     64u
#define G7OGL_MAX_PF_BINDINGS  128u
#define G7OGL_MAX_TEXTURES     256u
#define G7OGL_MAX_BUFFERS      256u
#define G7OGL_MAX_TEX_DIM      2048u
#define G7OGL_MAX_FB_DIM       4096u
#define G7OGL_MAX_MV_STACK     32u
#define G7OGL_MAX_PROJ_STACK   8u
#define G7OGL_MAX_TEX_STACK    8u
#define G7OGL_MAX_LIGHTS       8u
#define G7OGL_MAX_IMM_VERTS    65536u
#define G7OGL_NUM_PIXEL_FORMATS 4

typedef struct G7OGL_TEX {
    uint8_t  used;
    uint32_t width;
    uint32_t height;
    GLenum   min_filter;
    GLenum   mag_filter;
    GLenum   wrap_s;
    GLenum   wrap_t;
    uint8_t *rgba; /* width * height * 4 */
} G7OGL_TEX;

typedef struct G7OGL_VBO {
    uint8_t  used;
    uint32_t size;
    uint8_t *data;
} G7OGL_VBO;

typedef struct G7OGL_SHARED {
    uint32_t  ref_count;
    G7OGL_TEX textures[G7OGL_MAX_TEXTURES];
    G7OGL_VBO buffers[G7OGL_MAX_BUFFERS];
} G7OGL_SHARED;

typedef struct G7OGL_VERTEX {
    float pos[4];
    float col[4];
    float tex[4];
    float norm[3];
} G7OGL_VERTEX;

typedef struct G7OGL_LIGHT {
    uint8_t enabled;
    float   ambient[4];
    float   diffuse[4];
    float   specular[4];
    float   position[4];
} G7OGL_LIGHT;

typedef struct G7OGL_PTR_STATE {
    uint8_t     enabled;
    GLint       size;
    GLenum      type;
    GLsizei     stride;
    const void *ptr;
    GLuint      vbo;
} G7OGL_PTR_STATE;

typedef struct G7OGL_CTX {
    uint32_t      magic;
    DHGLRC        handle;
    HDC           hdc;
    HWND          hwnd;
    int           pixel_format;
    G7OGL_SHARED *shared;
    uint32_t      render3d_caps;
    int           swap_interval;

    /* Backing framebuffer (OpenGL bottom-left origin: row 0 = bottom) */
    uint32_t      fb_w;
    uint32_t      fb_h;
    uint8_t      *color_rgba;
    float        *depth_buf;
    uint8_t      *stencil_buf;
    uint8_t      *present_bgra;

    /* Error & enable flags */
    GLenum        last_error;
    uint8_t       depth_test;
    uint8_t       depth_mask;
    GLenum        depth_func;
    uint8_t       blend_enable;
    GLenum        blend_src_rgb, blend_dst_rgb, blend_src_a, blend_dst_a;
    GLenum        blend_eq_rgb, blend_eq_a;
    float         blend_color[4];
    uint8_t       alpha_test;
    GLenum        alpha_func;
    float         alpha_ref;
    uint8_t       cull_enable;
    GLenum        cull_mode;
    GLenum        front_face;
    uint8_t       scissor_enable;
    uint8_t       tex2d_enable;
    uint8_t       lighting_enable;
    uint8_t       color_material;
    uint8_t       normalize_enable;
    uint8_t       color_mask[4];

    /* Viewport, scissor, clear */
    int32_t       vp_x, vp_y;
    int32_t       vp_w, vp_h;
    float         depth_near, depth_far;
    int32_t       sc_x, sc_y, sc_w, sc_h;
    float         clear_color[4];
    float         clear_depth;
    int32_t       clear_stencil;

    /* Matrix stacks (column-major 4x4) */
    GLenum        matrix_mode;
    float         mv_stack[G7OGL_MAX_MV_STACK][16];
    uint32_t      mv_top;
    float         proj_stack[G7OGL_MAX_PROJ_STACK][16];
    uint32_t      proj_top;
    float         tex_stack[G7OGL_MAX_TEX_STACK][16];
    uint32_t      tex_top;

    /* Current immediate-mode attributes */
    float         cur_color[4];
    float         cur_tex[4];
    float         cur_norm[3];
    uint8_t       in_begin;
    GLenum        begin_mode;
    G7OGL_VERTEX *imm_verts;
    uint32_t      imm_count;
    uint32_t      imm_cap;

    /* Lighting & material */
    G7OGL_LIGHT   lights[G7OGL_MAX_LIGHTS];
    float         light_model_ambient[4];
    float         mat_ambient[4];
    float         mat_diffuse[4];
    float         mat_specular[4];
    float         mat_emission[4];
    float         mat_shininess;

    /* Texture & pixel store & VBO bindings */
    GLuint        bound_tex2d;
    GLenum        tex_env_mode;
    GLuint        bound_array_buf;
    GLuint        bound_elem_buf;
    int32_t       unpack_align;
    int32_t       pack_align;

    /* Vertex array pointers */
    G7OGL_PTR_STATE va_pos;
    G7OGL_PTR_STATE va_col;
    G7OGL_PTR_STATE va_tex;
    G7OGL_PTR_STATE va_norm;
} G7OGL_CTX;

#define G7OGL_CTX_MAGIC 0x4C473747u /* 'G7GL' */

static G7OGL_CTX *g_ctx_table[G7OGL_MAX_CONTEXTS];

/* Pixel-format per-HWND / HDC bindings */
typedef struct G7OGL_PF_BIND {
    HWND hwnd;
    HDC  hdc;
    int  pf;
} G7OGL_PF_BIND;
static G7OGL_PF_BIND g_pf_binds[G7OGL_MAX_PF_BINDINGS];

/* Callbacks supplied by opengl32.dll via DrvSetCallbackProcs */
static PFN_SETCURRENTVALUE g_cb_set_cur = NULL;
static PFN_GETCURRENTVALUE g_cb_get_cur = NULL;
static PFN_PRESENTBUFFERS  g_cb_present = NULL;

/* Thread-local context fallback (used when opengl32.dll TEB callbacks are absent) */
#ifdef G7OGL_HOST_TEST
static _Thread_local G7OGL_CTX *g_tls_ctx = NULL;
static G7OGL_CTX *ogl_cur_ctx(void) {
    if (g_cb_get_cur) {
        G7OGL_CTX *c = (G7OGL_CTX *)g_cb_get_cur();
        if (c && c->magic == G7OGL_CTX_MAGIC) return c;
    }
    return (g_tls_ctx && g_tls_ctx->magic == G7OGL_CTX_MAGIC) ? g_tls_ctx : NULL;
}
static void ogl_set_cur_ctx(G7OGL_CTX *c) {
    g_tls_ctx = c;
    if (g_cb_set_cur) g_cb_set_cur(c);
}
#else
#define G7OGL_MAX_THREADS 128u
typedef struct G7OGL_TID_BIND {
    uint64_t   tid;
    G7OGL_CTX *ctx;
} G7OGL_TID_BIND;
static G7OGL_TID_BIND g_tid_binds[G7OGL_MAX_THREADS];

static uint64_t ogl_cur_tid(void) {
    /* On x64 Windows, TEB->ClientId.UniqueThread is at GS:[0x48]. */
    return __readgsqword(0x48u);
}

static G7OGL_CTX *ogl_cur_ctx(void) {
    if (g_cb_get_cur) {
        G7OGL_CTX *c = (G7OGL_CTX *)g_cb_get_cur();
        if (c && c->magic == G7OGL_CTX_MAGIC) return c;
    }
    uint64_t tid = ogl_cur_tid();
    G7OGL_CTX *found = NULL;
    ogl_lock();
    for (uint32_t i = 0u; i < G7OGL_MAX_THREADS; ++i) {
        if (g_tid_binds[i].tid == tid) {
            found = g_tid_binds[i].ctx;
            break;
        }
    }
    ogl_unlock();
    return (found && found->magic == G7OGL_CTX_MAGIC) ? found : NULL;
}

static void ogl_set_cur_ctx(G7OGL_CTX *c) {
    if (g_cb_set_cur) g_cb_set_cur(c);
    uint64_t tid = ogl_cur_tid();
    ogl_lock();
    uint32_t free_slot = G7OGL_MAX_THREADS;
    for (uint32_t i = 0u; i < G7OGL_MAX_THREADS; ++i) {
        if (g_tid_binds[i].tid == tid) {
            g_tid_binds[i].ctx = c;
            if (!c) g_tid_binds[i].tid = 0u;
            ogl_unlock();
            return;
        }
        if (free_slot == G7OGL_MAX_THREADS && g_tid_binds[i].tid == 0u)
            free_slot = i;
    }
    if (c && free_slot < G7OGL_MAX_THREADS) {
        g_tid_binds[free_slot].tid = tid;
        g_tid_binds[free_slot].ctx = c;
    }
    ogl_unlock();
}
#endif

static void ogl_set_err(G7OGL_CTX *c, GLenum err) {
    if (c && c->last_error == GL_NO_ERROR)
        c->last_error = err;
}

static G7OGL_CTX *ogl_lookup_handle(DHGLRC dh) {
    if (dh == 0u || dh > G7OGL_MAX_CONTEXTS)
        return NULL;
    G7OGL_CTX *c = g_ctx_table[dh - 1u];
    return (c && c->magic == G7OGL_CTX_MAGIC) ? c : NULL;
}

/* ---- Backing framebuffer resize ---- */

static int ogl_resize_fb(G7OGL_CTX *c, uint32_t w, uint32_t h) {
    if (!c) return 0;
    if (w < 1u) w = 1u;
    if (h < 1u) h = 1u;
    if (w > G7OGL_MAX_FB_DIM) w = G7OGL_MAX_FB_DIM;
    if (h > G7OGL_MAX_FB_DIM) h = G7OGL_MAX_FB_DIM;
    if (c->fb_w == w && c->fb_h == h && c->color_rgba && c->depth_buf && c->present_bgra)
        return 1;

    uint64_t npix = (uint64_t)w * (uint64_t)h;
    uint8_t *col = (uint8_t *)ogl_alloc((size_t)(npix * 4u));
    float   *dep = (float *)ogl_alloc((size_t)(npix * sizeof(float)));
    uint8_t *stn = (uint8_t *)ogl_alloc((size_t)npix);
    uint8_t *bgr = (uint8_t *)ogl_alloc((size_t)(npix * 4u));
    if (!col || !dep || !stn || !bgr) {
        ogl_free(col); ogl_free(dep); ogl_free(stn); ogl_free(bgr);
        return 0;
    }
    for (uint64_t i = 0u; i < npix; ++i) dep[i] = 1.0f;

    ogl_free(c->color_rgba);
    ogl_free(c->depth_buf);
    ogl_free(c->stencil_buf);
    ogl_free(c->present_bgra);
    c->color_rgba = col;
    c->depth_buf = dep;
    c->stencil_buf = stn;
    c->present_bgra = bgr;
    c->fb_w = w;
    c->fb_h = h;
    return 1;
}

static void ogl_query_dc_size(HDC hdc, uint32_t *out_w, uint32_t *out_h) {
    *out_w = 256u;
    *out_h = 256u;
#ifndef G7OGL_HOST_TEST
    g7_ensure_win32();
    if (!hdc) return;
    RECT rc;
    ogl_zero(&rc, sizeof(rc));
    HWND hwnd = g7_win32.pfnWindowFromDC ? g7_win32.pfnWindowFromDC(hdc) : NULL;
    if (hwnd && g7_win32.pfnGetClientRect && g7_win32.pfnGetClientRect(hwnd, &rc)) {
        if (rc.right > rc.left && rc.bottom > rc.top) {
            *out_w = (uint32_t)(rc.right - rc.left);
            *out_h = (uint32_t)(rc.bottom - rc.top);
            return;
        }
    }
    if (g7_win32.pfnGetClipBox && g7_win32.pfnGetClipBox(hdc, &rc) > 0) {
        if (rc.right > rc.left && rc.bottom > rc.top) {
            *out_w = (uint32_t)(rc.right - rc.left);
            *out_h = (uint32_t)(rc.bottom - rc.top);
        }
    }
#else
    (void)hdc;
#endif
}

/* ---- Matrix math (OpenGL column-major 4x4) ---- */

static void mat_ident(float m[16]) {
    ogl_zero(m, 16u * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void mat_mul(float out[16], const float a[16], const float b[16]) {
    float r[16];
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            r[col * 4 + row] = a[0 * 4 + row] * b[col * 4 + 0]
                             + a[1 * 4 + row] * b[col * 4 + 1]
                             + a[2 * 4 + row] * b[col * 4 + 2]
                             + a[3 * 4 + row] * b[col * 4 + 3];
        }
    }
    ogl_copy(out, r, sizeof(r));
}

static void mat_vec4(float out[4], const float m[16], const float v[4]) {
    float r[4];
    for (int row = 0; row < 4; ++row) {
        r[row] = m[0 * 4 + row] * v[0]
               + m[1 * 4 + row] * v[1]
               + m[2 * 4 + row] * v[2]
               + m[3 * 4 + row] * v[3];
    }
    out[0] = r[0]; out[1] = r[1]; out[2] = r[2]; out[3] = r[3];
}

static float *cur_matrix(G7OGL_CTX *c) {
    if (c->matrix_mode == GL_PROJECTION) return c->proj_stack[c->proj_top];
    if (c->matrix_mode == GL_TEXTURE)    return c->tex_stack[c->tex_top];
    return c->mv_stack[c->mv_top];
}

/* ---- Fixed-function vertex transform + lighting + rasterizer ---- */

static void ogl_eval_lighting(G7OGL_CTX *c, const float eye_pos[4], const float eye_n[3],
                              const float vcol[4], float out_col[4]) {
    if (!c->lighting_enable) {
        out_col[0] = vcol[0]; out_col[1] = vcol[1]; out_col[2] = vcol[2]; out_col[3] = vcol[3];
        return;
    }
    float amb_mat[4], diff_mat[4];
    for (int i = 0; i < 4; ++i) {
        amb_mat[i]  = c->color_material ? vcol[i] : c->mat_ambient[i];
        diff_mat[i] = c->color_material ? vcol[i] : c->mat_diffuse[i];
    }
    float nx = eye_n[0], ny = eye_n[1], nz = eye_n[2];
    float nlen = ogl_sqrtf(nx * nx + ny * ny + nz * nz);
    if (nlen > 1e-6f) { nx /= nlen; ny /= nlen; nz /= nlen; }

    for (int ch = 0; ch < 3; ++ch)
        out_col[ch] = c->mat_emission[ch] + c->light_model_ambient[ch] * amb_mat[ch];
    out_col[3] = diff_mat[3];

    for (uint32_t li = 0u; li < G7OGL_MAX_LIGHTS; ++li) {
        const G7OGL_LIGHT *lt = &c->lights[li];
        if (!lt->enabled) continue;
        float lx, ly, lz;
        if (lt->position[3] == 0.0f) {
            lx = lt->position[0]; ly = lt->position[1]; lz = lt->position[2];
        } else {
            lx = lt->position[0] - eye_pos[0];
            ly = lt->position[1] - eye_pos[1];
            lz = lt->position[2] - eye_pos[2];
        }
        float llen = ogl_sqrtf(lx * lx + ly * ly + lz * lz);
        if (llen > 1e-6f) { lx /= llen; ly /= llen; lz /= llen; }
        float ndl = nx * lx + ny * ly + nz * lz;
        if (ndl < 0.0f) ndl = 0.0f;
        for (int ch = 0; ch < 3; ++ch)
            out_col[ch] += lt->ambient[ch] * amb_mat[ch] + lt->diffuse[ch] * diff_mat[ch] * ndl;
    }
    for (int ch = 0; ch < 4; ++ch)
        out_col[ch] = ogl_clamp01(out_col[ch]);
}

static G7OGL_VERTEX ogl_transform_vertex(G7OGL_CTX *c, const G7OGL_VERTEX *in) {
    G7OGL_VERTEX out;
    const float *mv = c->mv_stack[c->mv_top];
    const float *pr = c->proj_stack[c->proj_top];
    const float *tm = c->tex_stack[c->tex_top];

    float eye[4];
    mat_vec4(eye, mv, in->pos);
    mat_vec4(out.pos, pr, eye);
    mat_vec4(out.tex, tm, in->tex);

    float en[3];
    en[0] = mv[0] * in->norm[0] + mv[4] * in->norm[1] + mv[8]  * in->norm[2];
    en[1] = mv[1] * in->norm[0] + mv[5] * in->norm[1] + mv[9]  * in->norm[2];
    en[2] = mv[2] * in->norm[0] + mv[6] * in->norm[1] + mv[10] * in->norm[2];
    out.norm[0] = en[0]; out.norm[1] = en[1]; out.norm[2] = en[2];

    ogl_eval_lighting(c, eye, en, in->col, out.col);
    return out;
}

static G7OGL_VERTEX ogl_lerp_v(const G7OGL_VERTEX *a, const G7OGL_VERTEX *b, float t) {
    G7OGL_VERTEX r;
    for (int i = 0; i < 4; ++i) {
        r.pos[i] = a->pos[i] + (b->pos[i] - a->pos[i]) * t;
        r.col[i] = a->col[i] + (b->col[i] - a->col[i]) * t;
        r.tex[i] = a->tex[i] + (b->tex[i] - a->tex[i]) * t;
    }
    for (int i = 0; i < 3; ++i)
        r.norm[i] = a->norm[i] + (b->norm[i] - a->norm[i]) * t;
    return r;
}

/* Clip triangle against OpenGL near plane (z_clip + w_clip >= 0, w > 1e-6). */
static uint32_t ogl_clip_near(const G7OGL_VERTEX in_tri[3], G7OGL_VERTEX out_poly[4]) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < 3u; ++i) {
        const G7OGL_VERTEX *a = &in_tri[i];
        const G7OGL_VERTEX *b = &in_tri[(i + 1u) % 3u];
        float da = a->pos[2] + a->pos[3];
        float db = b->pos[2] + b->pos[3];
        int ina = (da >= 0.0f && a->pos[3] > 1e-6f);
        int inb = (db >= 0.0f && b->pos[3] > 1e-6f);
        if (ina && n < 4u) out_poly[n++] = *a;
        if (ina != inb && n < 4u) {
            float denom = da - db;
            float t = (denom != 0.0f) ? ogl_clamp01(da / denom) : 0.0f;
            out_poly[n++] = ogl_lerp_v(a, b, t);
        }
    }
    return n;
}

static float ogl_wrap_coord(float u, GLenum wrap) {
    if (wrap == GL_REPEAT) {
        float f = u - ogl_floorf(u);
        return (f < 0.0f) ? (f + 1.0f) : f;
    }
    return ogl_clamp01(u);
}

static void ogl_sample_tex2d(const G7OGL_CTX *c, float u, float v, float out[4]) {
    out[0] = out[1] = out[2] = out[3] = 1.0f;
    if (!c || !c->shared || c->bound_tex2d >= G7OGL_MAX_TEXTURES) return;
    const G7OGL_TEX *t = &c->shared->textures[c->bound_tex2d];
    if (!t->used || !t->rgba || t->width == 0u || t->height == 0u) return;

    float wu = ogl_wrap_coord(u, t->wrap_s);
    float wv = ogl_wrap_coord(v, t->wrap_t);

    if (t->mag_filter == GL_LINEAR) {
        float fx = wu * (float)t->width - 0.5f;
        float fy = wv * (float)t->height - 0.5f;
        int x0 = (int)ogl_floorf(fx), y0 = (int)ogl_floorf(fy);
        float wx = fx - (float)x0, wy = fy - (float)y0;
        int x1 = x0 + 1, y1 = y0 + 1;
        if (t->wrap_s == GL_REPEAT) {
            x0 = ((x0 % (int)t->width) + (int)t->width) % (int)t->width;
            x1 = ((x1 % (int)t->width) + (int)t->width) % (int)t->width;
        } else {
            if (x0 < 0) x0 = 0;
            if (x1 < 0) x1 = 0;
            if (x0 >= (int)t->width) x0 = (int)t->width - 1;
            if (x1 >= (int)t->width) x1 = (int)t->width - 1;
        }
        if (t->wrap_t == GL_REPEAT) {
            y0 = ((y0 % (int)t->height) + (int)t->height) % (int)t->height;
            y1 = ((y1 % (int)t->height) + (int)t->height) % (int)t->height;
        } else {
            if (y0 < 0) y0 = 0;
            if (y1 < 0) y1 = 0;
            if (y0 >= (int)t->height) y0 = (int)t->height - 1;
            if (y1 >= (int)t->height) y1 = (int)t->height - 1;
        }
        const uint8_t *p00 = &t->rgba[((size_t)y0 * t->width + (size_t)x0) * 4u];
        const uint8_t *p10 = &t->rgba[((size_t)y0 * t->width + (size_t)x1) * 4u];
        const uint8_t *p01 = &t->rgba[((size_t)y1 * t->width + (size_t)x0) * 4u];
        const uint8_t *p11 = &t->rgba[((size_t)y1 * t->width + (size_t)x1) * 4u];
        for (int ch = 0; ch < 4; ++ch) {
            float top = (float)p00[ch] + ((float)p10[ch] - (float)p00[ch]) * wx;
            float bot = (float)p01[ch] + ((float)p11[ch] - (float)p01[ch]) * wx;
            out[ch] = (top + (bot - top) * wy) * (1.0f / 255.0f);
        }
        return;
    }

    int tx = (int)ogl_floorf(wu * (float)t->width);
    int ty = (int)ogl_floorf(wv * (float)t->height);
    if (tx < 0) tx = 0;
    if (ty < 0) ty = 0;
    if ((uint32_t)tx >= t->width)  tx = (int)t->width - 1;
    if ((uint32_t)ty >= t->height) ty = (int)t->height - 1;
    const uint8_t *p = &t->rgba[((size_t)ty * t->width + (size_t)tx) * 4u];
    for (int ch = 0; ch < 4; ++ch) out[ch] = (float)p[ch] * (1.0f / 255.0f);
}

static int ogl_compare(GLenum fn, float a, float b) {
    switch (fn) {
    case GL_NEVER:    return 0;
    case GL_LESS:     return a < b;
    case GL_EQUAL:    return a == b;
    case GL_LEQUAL:   return a <= b;
    case GL_GREATER:  return a > b;
    case GL_NOTEQUAL: return a != b;
    case GL_GEQUAL:   return a >= b;
    case GL_ALWAYS:
    default:          return 1;
    }
}

static void ogl_blend_factor(GLenum f, const float src[4], const float dst[4],
                             const float cc[4], float out[4]) {
    switch (f) {
    case GL_ZERO:                     out[0]=0; out[1]=0; out[2]=0; out[3]=0; break;
    case GL_ONE:                      out[0]=1; out[1]=1; out[2]=1; out[3]=1; break;
    case GL_SRC_COLOR:                for (int i=0;i<4;++i) out[i]=src[i]; break;
    case GL_ONE_MINUS_SRC_COLOR:      for (int i=0;i<4;++i) out[i]=1.0f-src[i]; break;
    case GL_DST_COLOR:                for (int i=0;i<4;++i) out[i]=dst[i]; break;
    case GL_ONE_MINUS_DST_COLOR:      for (int i=0;i<4;++i) out[i]=1.0f-dst[i]; break;
    case GL_SRC_ALPHA:                for (int i=0;i<4;++i) out[i]=src[3]; break;
    case GL_ONE_MINUS_SRC_ALPHA:      for (int i=0;i<4;++i) out[i]=1.0f-src[3]; break;
    case GL_DST_ALPHA:                for (int i=0;i<4;++i) out[i]=dst[3]; break;
    case GL_ONE_MINUS_DST_ALPHA:      for (int i=0;i<4;++i) out[i]=1.0f-dst[3]; break;
    case GL_CONSTANT_COLOR:           for (int i=0;i<4;++i) out[i]=cc[i]; break;
    case GL_ONE_MINUS_CONSTANT_COLOR: for (int i=0;i<4;++i) out[i]=1.0f-cc[i]; break;
    case GL_CONSTANT_ALPHA:           for (int i=0;i<4;++i) out[i]=cc[3]; break;
    case GL_ONE_MINUS_CONSTANT_ALPHA: for (int i=0;i<4;++i) out[i]=1.0f-cc[3]; break;
    default:                          out[0]=1; out[1]=1; out[2]=1; out[3]=1; break;
    }
}

static float ogl_blend_eq(GLenum eq, float s, float d) {
    if (eq == GL_FUNC_SUBTRACT)         return s - d;
    if (eq == GL_FUNC_REVERSE_SUBTRACT) return d - s;
    if (eq == GL_MIN)                   return (s < d) ? s : d;
    if (eq == GL_MAX)                   return (s > d) ? s : d;
    return s + d;
}

static void ogl_raster_tri(G7OGL_CTX *c, const G7OGL_VERTEX *v0,
                           const G7OGL_VERTEX *v1, const G7OGL_VERTEX *v2) {
    if (!c->color_rgba || !c->depth_buf || c->vp_w <= 0 || c->vp_h <= 0)
        return;

    float w0 = v0->pos[3], w1 = v1->pos[3], w2 = v2->pos[3];
    if (w0 <= 1e-6f || w1 <= 1e-6f || w2 <= 1e-6f)
        return;
    float iw0 = 1.0f / w0, iw1 = 1.0f / w1, iw2 = 1.0f / w2;

    float sx0 = (float)c->vp_x + (v0->pos[0] * iw0 + 1.0f) * 0.5f * (float)c->vp_w;
    float sy0 = (float)c->vp_y + (v0->pos[1] * iw0 + 1.0f) * 0.5f * (float)c->vp_h;
    float sz0 = c->depth_near + (v0->pos[2] * iw0 + 1.0f) * 0.5f * (c->depth_far - c->depth_near);

    float sx1 = (float)c->vp_x + (v1->pos[0] * iw1 + 1.0f) * 0.5f * (float)c->vp_w;
    float sy1 = (float)c->vp_y + (v1->pos[1] * iw1 + 1.0f) * 0.5f * (float)c->vp_h;
    float sz1 = c->depth_near + (v1->pos[2] * iw1 + 1.0f) * 0.5f * (c->depth_far - c->depth_near);

    float sx2 = (float)c->vp_x + (v2->pos[0] * iw2 + 1.0f) * 0.5f * (float)c->vp_w;
    float sy2 = (float)c->vp_y + (v2->pos[1] * iw2 + 1.0f) * 0.5f * (float)c->vp_h;
    float sz2 = c->depth_near + (v2->pos[2] * iw2 + 1.0f) * 0.5f * (c->depth_far - c->depth_near);

    /* In Y-up OpenGL window coordinates, area > 0 is CCW, area < 0 is CW. */
    float area = (sx1 - sx0) * (sy2 - sy0) - (sy1 - sy0) * (sx2 - sx0);
    if (area == 0.0f)
        return;

    if (c->cull_enable) {
        int is_ccw = (area > 0.0f);
        int is_front = (c->front_face == GL_CCW) ? is_ccw : !is_ccw;
        if (c->cull_mode == GL_FRONT_AND_BACK) return;
        if (c->cull_mode == GL_BACK  && !is_front) return;
        if (c->cull_mode == GL_FRONT &&  is_front) return;
    }

    const G7OGL_VERTEX *pv0 = v0, *pv1 = v1, *pv2 = v2;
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

    float fminx = sx0; if (sx1 < fminx) fminx = sx1; if (sx2 < fminx) fminx = sx2;
    float fmaxx = sx0; if (sx1 > fmaxx) fmaxx = sx1; if (sx2 > fmaxx) fmaxx = sx2;
    float fminy = sy0; if (sy1 < fminy) fminy = sy1; if (sy2 < fminy) fminy = sy2;
    float fmaxy = sy0; if (sy1 > fmaxy) fmaxy = sy1; if (sy2 > fmaxy) fmaxy = sy2;

    int min_x = (int)ogl_floorf(fminx);
    int max_x = (int)ogl_ceilf(fmaxx);
    int min_y = (int)ogl_floorf(fminy);
    int max_y = (int)ogl_ceilf(fmaxy);

    int cx0 = c->vp_x, cy0 = c->vp_y, cx1 = c->vp_x + c->vp_w, cy1 = c->vp_y + c->vp_h;
    if (cx0 < 0) cx0 = 0;
    if (cy0 < 0) cy0 = 0;
    if (cx1 > (int)c->fb_w) cx1 = (int)c->fb_w;
    if (cy1 > (int)c->fb_h) cy1 = (int)c->fb_h;
    if (c->scissor_enable) {
        if (c->sc_x > cx0) cx0 = c->sc_x;
        if (c->sc_y > cy0) cy0 = c->sc_y;
        if (c->sc_x + c->sc_w < cx1) cx1 = c->sc_x + c->sc_w;
        if (c->sc_y + c->sc_h < cy1) cy1 = c->sc_y + c->sc_h;
    }
    if (min_x < cx0) min_x = cx0;
    if (min_y < cy0) min_y = cy0;
    if (max_x > cx1) max_x = cx1;
    if (max_y > cy1) max_y = cy1;
    if (min_x >= max_x || min_y >= max_y)
        return;

    /* Tie-breaker for Y-up CCW edges */
    int tl01 = ((sy1 - sy0) > 0.0f || ((sy1 - sy0) == 0.0f && (sx1 - sx0) < 0.0f));
    int tl12 = ((sy2 - sy1) > 0.0f || ((sy2 - sy1) == 0.0f && (sx2 - sx1) < 0.0f));
    int tl20 = ((sy0 - sy2) > 0.0f || ((sy0 - sy2) == 0.0f && (sx0 - sx2) < 0.0f));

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
            float z = ogl_clamp01(b0 * sz0 + b1 * sz1 + b2 * sz2);

            size_t pidx = (size_t)py * c->fb_w + (size_t)px;
            if (c->depth_test && !ogl_compare(c->depth_func, z, c->depth_buf[pidx]))
                continue;

            float iw = b0 * iw0 + b1 * iw1 + b2 * iw2;
            float w = (iw > 1e-12f) ? (1.0f / iw) : 1.0f;

            float frag[4];
            for (int ch = 0; ch < 4; ++ch) {
                frag[ch] = (b0 * pv0->col[ch] * iw0 +
                            b1 * pv1->col[ch] * iw1 +
                            b2 * pv2->col[ch] * iw2) * w;
            }

            if (c->tex2d_enable && c->bound_tex2d > 0u) {
                float u = (b0 * pv0->tex[0] * iw0 + b1 * pv1->tex[0] * iw1 + b2 * pv2->tex[0] * iw2) * w;
                float v = (b0 * pv0->tex[1] * iw0 + b1 * pv1->tex[1] * iw1 + b2 * pv2->tex[1] * iw2) * w;
                float tc[4];
                ogl_sample_tex2d(c, u, v, tc);
                if (c->tex_env_mode == GL_REPLACE) {
                    for (int ch = 0; ch < 4; ++ch) frag[ch] = tc[ch];
                } else if (c->tex_env_mode == GL_DECAL) {
                    for (int ch = 0; ch < 3; ++ch)
                        frag[ch] = frag[ch] * (1.0f - tc[3]) + tc[ch] * tc[3];
                } else { /* GL_MODULATE */
                    for (int ch = 0; ch < 4; ++ch) frag[ch] *= tc[ch];
                }
            }

            if (c->alpha_test && !ogl_compare(c->alpha_func, frag[3], c->alpha_ref))
                continue;

            if (c->depth_test && c->depth_mask)
                c->depth_buf[pidx] = z;

            uint8_t *dst_p = &c->color_rgba[pidx * 4u];
            if (c->blend_enable) {
                float dst[4] = {
                    (float)dst_p[0] * (1.0f / 255.0f),
                    (float)dst_p[1] * (1.0f / 255.0f),
                    (float)dst_p[2] * (1.0f / 255.0f),
                    (float)dst_p[3] * (1.0f / 255.0f)
                };
                float srgb[4], drgb[4], sa[4], da[4];
                ogl_blend_factor(c->blend_src_rgb, frag, dst, c->blend_color, srgb);
                ogl_blend_factor(c->blend_dst_rgb, frag, dst, c->blend_color, drgb);
                ogl_blend_factor(c->blend_src_a,   frag, dst, c->blend_color, sa);
                ogl_blend_factor(c->blend_dst_a,   frag, dst, c->blend_color, da);
                for (int ch = 0; ch < 3; ++ch)
                    frag[ch] = ogl_clamp01(ogl_blend_eq(c->blend_eq_rgb, frag[ch] * srgb[ch], dst[ch] * drgb[ch]));
                frag[3] = ogl_clamp01(ogl_blend_eq(c->blend_eq_a, frag[3] * sa[3], dst[3] * da[3]));
            }

            if (c->color_mask[0]) dst_p[0] = ogl_f2u8(frag[0]);
            if (c->color_mask[1]) dst_p[1] = ogl_f2u8(frag[1]);
            if (c->color_mask[2]) dst_p[2] = ogl_f2u8(frag[2]);
            if (c->color_mask[3]) dst_p[3] = ogl_f2u8(frag[3]);
        }
    }
}

static void ogl_emit_tri(G7OGL_CTX *c, const G7OGL_VERTEX *a,
                         const G7OGL_VERTEX *b, const G7OGL_VERTEX *d) {
    G7OGL_VERTEX tri[3] = {
        ogl_transform_vertex(c, a),
        ogl_transform_vertex(c, b),
        ogl_transform_vertex(c, d)
    };
    G7OGL_VERTEX poly[4];
    uint32_t n = ogl_clip_near(tri, poly);
    if (n < 3u) return;
    ogl_raster_tri(c, &poly[0], &poly[1], &poly[2]);
    if (n == 4u)
        ogl_raster_tri(c, &poly[0], &poly[2], &poly[3]);
}

static void ogl_flush_primitives(G7OGL_CTX *c, GLenum mode,
                                 const G7OGL_VERTEX *verts, uint32_t count) {
    if (!c || !verts || count == 0u) return;
    switch (mode) {
    case GL_TRIANGLES:
        for (uint32_t i = 0u; i + 2u < count; i += 3u)
            ogl_emit_tri(c, &verts[i], &verts[i + 1u], &verts[i + 2u]);
        break;
    case GL_TRIANGLE_STRIP:
        for (uint32_t i = 0u; i + 2u < count; ++i) {
            if ((i & 1u) == 0u) ogl_emit_tri(c, &verts[i], &verts[i + 1u], &verts[i + 2u]);
            else                ogl_emit_tri(c, &verts[i + 1u], &verts[i], &verts[i + 2u]);
        }
        break;
    case GL_TRIANGLE_FAN:
    case GL_POLYGON:
        for (uint32_t i = 1u; i + 1u < count; ++i)
            ogl_emit_tri(c, &verts[0], &verts[i], &verts[i + 1u]);
        break;
    case GL_QUADS:
        for (uint32_t i = 0u; i + 3u < count; i += 4u) {
            ogl_emit_tri(c, &verts[i], &verts[i + 1u], &verts[i + 2u]);
            ogl_emit_tri(c, &verts[i], &verts[i + 2u], &verts[i + 3u]);
        }
        break;
    case GL_QUAD_STRIP:
        for (uint32_t i = 0u; i + 3u < count; i += 2u) {
            ogl_emit_tri(c, &verts[i], &verts[i + 1u], &verts[i + 3u]);
            ogl_emit_tri(c, &verts[i], &verts[i + 3u], &verts[i + 2u]);
        }
        break;
    default:
        break;
    }
}

static void ogl_push_imm_vertex(G7OGL_CTX *c, float x, float y, float z, float w) {
    if (!c || !c->in_begin) return;
    if (c->imm_count >= G7OGL_MAX_IMM_VERTS) return;
    if (c->imm_count >= c->imm_cap) {
        uint32_t ncap = c->imm_cap ? (c->imm_cap * 2u) : 256u;
        if (ncap > G7OGL_MAX_IMM_VERTS) ncap = G7OGL_MAX_IMM_VERTS;
        G7OGL_VERTEX *nb = (G7OGL_VERTEX *)ogl_alloc(ncap * sizeof(G7OGL_VERTEX));
        if (!nb) { ogl_set_err(c, GL_OUT_OF_MEMORY); return; }
        if (c->imm_verts) {
            ogl_copy(nb, c->imm_verts, c->imm_count * sizeof(G7OGL_VERTEX));
            ogl_free(c->imm_verts);
        }
        c->imm_verts = nb;
        c->imm_cap = ncap;
    }
    G7OGL_VERTEX *v = &c->imm_verts[c->imm_count++];
    v->pos[0] = x; v->pos[1] = y; v->pos[2] = z; v->pos[3] = w;
    for (int i = 0; i < 4; ++i) {
        v->col[i] = c->cur_color[i];
        v->tex[i] = c->cur_tex[i];
    }
    for (int i = 0; i < 3; ++i) v->norm[i] = c->cur_norm[i];
}

/* ---- Vertex Array / VBO element fetch ---- */

static size_t ogl_gltype_bytes(GLenum t) {
    switch (t) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE:  return 1u;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT: return 2u;
    case GL_INT:
    case GL_UNSIGNED_INT:
    case GL_FLOAT:          return 4u;
    case GL_DOUBLE:         return 8u;
    default:                return 4u;
    }
}

static float ogl_read_comp(const uint8_t *p, GLenum type, int normalize) {
    switch (type) {
    case GL_FLOAT:          return *(const float *)p;
    case GL_DOUBLE:         return (float)(*(const double *)p);
    case GL_UNSIGNED_BYTE:  return normalize ? ((float)(*p) * (1.0f / 255.0f)) : (float)(*p);
    case GL_BYTE:           return normalize ? ((float)(*(const int8_t *)p) * (1.0f / 127.0f)) : (float)(*(const int8_t *)p);
    case GL_SHORT:          return normalize ? ((float)(*(const int16_t *)p) * (1.0f / 32767.0f)) : (float)(*(const int16_t *)p);
    case GL_UNSIGNED_SHORT: return normalize ? ((float)(*(const uint16_t *)p) * (1.0f / 65535.0f)) : (float)(*(const uint16_t *)p);
    case GL_INT:            return (float)(*(const int32_t *)p);
    case GL_UNSIGNED_INT:   return (float)(*(const uint32_t *)p);
    default:                return 0.0f;
    }
}

static int ogl_fetch_array_attr(const G7OGL_CTX *c, const G7OGL_PTR_STATE *ps,
                                uint32_t index, int normalize, float out[4]) {
    if (!ps->enabled) return 0;
    size_t csz = ogl_gltype_bytes(ps->type);
    size_t stride = ps->stride ? (size_t)ps->stride : ((size_t)ps->size * csz);
    const uint8_t *base = NULL;
    size_t limit = (size_t)-1;
    if (ps->vbo != 0u) {
        if (!c->shared || ps->vbo >= G7OGL_MAX_BUFFERS) return 0;
        const G7OGL_VBO *bo = &c->shared->buffers[ps->vbo];
        if (!bo->used || !bo->data) return 0;
        size_t off = (size_t)(uintptr_t)ps->ptr + (size_t)index * stride;
        if (off + (size_t)ps->size * csz > bo->size) return 0;
        base = bo->data + off;
        limit = bo->size - off;
    } else {
        if (!ps->ptr) return 0;
        base = ((const uint8_t *)ps->ptr) + (size_t)index * stride;
    }
    (void)limit;
    for (int i = 0; i < ps->size && i < 4; ++i)
        out[i] = ogl_read_comp(base + (size_t)i * csz, ps->type, normalize);
    return 1;
}

static G7OGL_VERTEX ogl_fetch_va_vertex(const G7OGL_CTX *c, uint32_t idx) {
    G7OGL_VERTEX v;
    v.pos[0] = 0.0f; v.pos[1] = 0.0f; v.pos[2] = 0.0f; v.pos[3] = 1.0f;
    for (int i = 0; i < 4; ++i) { v.col[i] = c->cur_color[i]; v.tex[i] = c->cur_tex[i]; }
    for (int i = 0; i < 3; ++i) v.norm[i] = c->cur_norm[i];
    (void)ogl_fetch_array_attr(c, &c->va_pos, idx, 0, v.pos);
    (void)ogl_fetch_array_attr(c, &c->va_col, idx, 1, v.col);
    (void)ogl_fetch_array_attr(c, &c->va_tex, idx, 0, v.tex);
    float tmpn[4] = { v.norm[0], v.norm[1], v.norm[2], 0.0f };
    if (ogl_fetch_array_attr(c, &c->va_norm, idx, 1, tmpn)) {
        v.norm[0] = tmpn[0]; v.norm[1] = tmpn[1]; v.norm[2] = tmpn[2];
    }
    return v;
}

/* ============================================================================
 * OpenGL 1.1 Dispatch Implementations (ALL 336 GLDISPATCHTABLE entries)
 * ============================================================================ */

static void APIENTRY g7_glNewList(GLuint l, GLenum m) { (void)l; (void)m; }
static void APIENTRY g7_glEndList(void) {}
static void APIENTRY g7_glCallList(GLuint l) { (void)l; }
static void APIENTRY g7_glCallLists(GLsizei n, GLenum t, const GLvoid *l) { (void)n; (void)t; (void)l; }
static void APIENTRY g7_glDeleteLists(GLuint l, GLsizei r) { (void)l; (void)r; }
static GLuint APIENTRY g7_glGenLists(GLsizei r) { (void)r; return 1u; }
static void APIENTRY g7_glListBase(GLuint b) { (void)b; }

static void APIENTRY g7_glBegin(GLenum mode) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    if (c->in_begin) { ogl_set_err(c, GL_INVALID_OPERATION); return; }
    c->in_begin = 1u;
    c->begin_mode = mode;
    c->imm_count = 0u;
}

static void APIENTRY g7_glEnd(void) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    if (!c->in_begin) { ogl_set_err(c, GL_INVALID_OPERATION); return; }
    c->in_begin = 0u;
    ogl_flush_primitives(c, c->begin_mode, c->imm_verts, c->imm_count);
    c->imm_count = 0u;
}

static void APIENTRY g7_glBitmap(GLsizei w, GLsizei h, GLfloat xo, GLfloat yo,
                                 GLfloat xm, GLfloat ym, const GLubyte *bm) {
    (void)w; (void)h; (void)xo; (void)yo; (void)xm; (void)ym; (void)bm;
}

static void ogl_set_col(float r, float g, float b, float a) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->cur_color[0] = r; c->cur_color[1] = g; c->cur_color[2] = b; c->cur_color[3] = a;
}
static void APIENTRY g7_glColor3b(GLbyte r, GLbyte g, GLbyte b)   { ogl_set_col(r/127.0f, g/127.0f, b/127.0f, 1.0f); }
static void APIENTRY g7_glColor3bv(const GLbyte *v)                { if (v) g7_glColor3b(v[0], v[1], v[2]); }
static void APIENTRY g7_glColor3d(GLdouble r, GLdouble g, GLdouble b) { ogl_set_col((float)r, (float)g, (float)b, 1.0f); }
static void APIENTRY g7_glColor3dv(const GLdouble *v)              { if (v) g7_glColor3d(v[0], v[1], v[2]); }
static void APIENTRY g7_glColor3f(GLfloat r, GLfloat g, GLfloat b) { ogl_set_col(r, g, b, 1.0f); }
static void APIENTRY g7_glColor3fv(const GLfloat *v)               { if (v) ogl_set_col(v[0], v[1], v[2], 1.0f); }
static void APIENTRY g7_glColor3i(GLint r, GLint g, GLint b)       { ogl_set_col((float)r/2147483647.0f, (float)g/2147483647.0f, (float)b/2147483647.0f, 1.0f); }
static void APIENTRY g7_glColor3iv(const GLint *v)                 { if (v) g7_glColor3i(v[0], v[1], v[2]); }
static void APIENTRY g7_glColor3s(GLshort r, GLshort g, GLshort b) { ogl_set_col(r/32767.0f, g/32767.0f, b/32767.0f, 1.0f); }
static void APIENTRY g7_glColor3sv(const GLshort *v)               { if (v) g7_glColor3s(v[0], v[1], v[2]); }
static void APIENTRY g7_glColor3ub(GLubyte r, GLubyte g, GLubyte b) { ogl_set_col(r/255.0f, g/255.0f, b/255.0f, 1.0f); }
static void APIENTRY g7_glColor3ubv(const GLubyte *v)              { if (v) g7_glColor3ub(v[0], v[1], v[2]); }
static void APIENTRY g7_glColor3ui(GLuint r, GLuint g, GLuint b)   { ogl_set_col((float)r/4294967295.0f, (float)g/4294967295.0f, (float)b/4294967295.0f, 1.0f); }
static void APIENTRY g7_glColor3uiv(const GLuint *v)               { if (v) g7_glColor3ui(v[0], v[1], v[2]); }
static void APIENTRY g7_glColor3us(GLushort r, GLushort g, GLushort b) { ogl_set_col(r/65535.0f, g/65535.0f, b/65535.0f, 1.0f); }
static void APIENTRY g7_glColor3usv(const GLushort *v)             { if (v) g7_glColor3us(v[0], v[1], v[2]); }
static void APIENTRY g7_glColor4b(GLbyte r, GLbyte g, GLbyte b, GLbyte a) { ogl_set_col(r/127.0f, g/127.0f, b/127.0f, a/127.0f); }
static void APIENTRY g7_glColor4bv(const GLbyte *v)                { if (v) g7_glColor4b(v[0], v[1], v[2], v[3]); }
static void APIENTRY g7_glColor4d(GLdouble r, GLdouble g, GLdouble b, GLdouble a) { ogl_set_col((float)r, (float)g, (float)b, (float)a); }
static void APIENTRY g7_glColor4dv(const GLdouble *v)              { if (v) g7_glColor4d(v[0], v[1], v[2], v[3]); }
static void APIENTRY g7_glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { ogl_set_col(r, g, b, a); }
static void APIENTRY g7_glColor4fv(const GLfloat *v)               { if (v) ogl_set_col(v[0], v[1], v[2], v[3]); }
static void APIENTRY g7_glColor4i(GLint r, GLint g, GLint b, GLint a) { ogl_set_col((float)r/2147483647.0f, (float)g/2147483647.0f, (float)b/2147483647.0f, (float)a/2147483647.0f); }
static void APIENTRY g7_glColor4iv(const GLint *v)                 { if (v) g7_glColor4i(v[0], v[1], v[2], v[3]); }
static void APIENTRY g7_glColor4s(GLshort r, GLshort g, GLshort b, GLshort a) { ogl_set_col(r/32767.0f, g/32767.0f, b/32767.0f, a/32767.0f); }
static void APIENTRY g7_glColor4sv(const GLshort *v)               { if (v) g7_glColor4s(v[0], v[1], v[2], v[3]); }
static void APIENTRY g7_glColor4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a) { ogl_set_col(r/255.0f, g/255.0f, b/255.0f, a/255.0f); }
static void APIENTRY g7_glColor4ubv(const GLubyte *v)              { if (v) g7_glColor4ub(v[0], v[1], v[2], v[3]); }
static void APIENTRY g7_glColor4ui(GLuint r, GLuint g, GLuint b, GLuint a) { ogl_set_col((float)r/4294967295.0f, (float)g/4294967295.0f, (float)b/4294967295.0f, (float)a/4294967295.0f); }
static void APIENTRY g7_glColor4uiv(const GLuint *v)               { if (v) g7_glColor4ui(v[0], v[1], v[2], v[3]); }
static void APIENTRY g7_glColor4us(GLushort r, GLushort g, GLushort b, GLushort a) { ogl_set_col(r/65535.0f, g/65535.0f, b/65535.0f, a/65535.0f); }
static void APIENTRY g7_glColor4usv(const GLushort *v)             { if (v) g7_glColor4us(v[0], v[1], v[2], v[3]); }

static void APIENTRY g7_glEdgeFlag(GLboolean f) { (void)f; }
static void APIENTRY g7_glEdgeFlagv(const GLboolean *f) { (void)f; }
static void APIENTRY g7_glIndexd(GLdouble c) { (void)c; }
static void APIENTRY g7_glIndexdv(const GLdouble *c) { (void)c; }
static void APIENTRY g7_glIndexf(GLfloat c) { (void)c; }
static void APIENTRY g7_glIndexfv(const GLfloat *c) { (void)c; }
static void APIENTRY g7_glIndexi(GLint c) { (void)c; }
static void APIENTRY g7_glIndexiv(const GLint *c) { (void)c; }
static void APIENTRY g7_glIndexs(GLshort c) { (void)c; }
static void APIENTRY g7_glIndexsv(const GLshort *c) { (void)c; }

static void ogl_set_norm(float x, float y, float z) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->cur_norm[0] = x; c->cur_norm[1] = y; c->cur_norm[2] = z;
}
static void APIENTRY g7_glNormal3b(GLbyte x, GLbyte y, GLbyte z)    { ogl_set_norm(x/127.0f, y/127.0f, z/127.0f); }
static void APIENTRY g7_glNormal3bv(const GLbyte *v)                { if (v) g7_glNormal3b(v[0], v[1], v[2]); }
static void APIENTRY g7_glNormal3d(GLdouble x, GLdouble y, GLdouble z) { ogl_set_norm((float)x, (float)y, (float)z); }
static void APIENTRY g7_glNormal3dv(const GLdouble *v)              { if (v) g7_glNormal3d(v[0], v[1], v[2]); }
static void APIENTRY g7_glNormal3f(GLfloat x, GLfloat y, GLfloat z) { ogl_set_norm(x, y, z); }
static void APIENTRY g7_glNormal3fv(const GLfloat *v)               { if (v) ogl_set_norm(v[0], v[1], v[2]); }
static void APIENTRY g7_glNormal3i(GLint x, GLint y, GLint z)       { ogl_set_norm((float)x/2147483647.0f, (float)y/2147483647.0f, (float)z/2147483647.0f); }
static void APIENTRY g7_glNormal3iv(const GLint *v)                 { if (v) g7_glNormal3i(v[0], v[1], v[2]); }
static void APIENTRY g7_glNormal3s(GLshort x, GLshort y, GLshort z) { ogl_set_norm(x/32767.0f, y/32767.0f, z/32767.0f); }
static void APIENTRY g7_glNormal3sv(const GLshort *v)               { if (v) g7_glNormal3s(v[0], v[1], v[2]); }

static void APIENTRY g7_glRasterPos2d(GLdouble x, GLdouble y) { (void)x; (void)y; }
static void APIENTRY g7_glRasterPos2dv(const GLdouble *v) { (void)v; }
static void APIENTRY g7_glRasterPos2f(GLfloat x, GLfloat y) { (void)x; (void)y; }
static void APIENTRY g7_glRasterPos2fv(const GLfloat *v) { (void)v; }
static void APIENTRY g7_glRasterPos2i(GLint x, GLint y) { (void)x; (void)y; }
static void APIENTRY g7_glRasterPos2iv(const GLint *v) { (void)v; }
static void APIENTRY g7_glRasterPos2s(GLshort x, GLshort y) { (void)x; (void)y; }
static void APIENTRY g7_glRasterPos2sv(const GLshort *v) { (void)v; }
static void APIENTRY g7_glRasterPos3d(GLdouble x, GLdouble y, GLdouble z) { (void)x; (void)y; (void)z; }
static void APIENTRY g7_glRasterPos3dv(const GLdouble *v) { (void)v; }
static void APIENTRY g7_glRasterPos3f(GLfloat x, GLfloat y, GLfloat z) { (void)x; (void)y; (void)z; }
static void APIENTRY g7_glRasterPos3fv(const GLfloat *v) { (void)v; }
static void APIENTRY g7_glRasterPos3i(GLint x, GLint y, GLint z) { (void)x; (void)y; (void)z; }
static void APIENTRY g7_glRasterPos3iv(const GLint *v) { (void)v; }
static void APIENTRY g7_glRasterPos3s(GLshort x, GLshort y, GLshort z) { (void)x; (void)y; (void)z; }
static void APIENTRY g7_glRasterPos3sv(const GLshort *v) { (void)v; }
static void APIENTRY g7_glRasterPos4d(GLdouble x, GLdouble y, GLdouble z, GLdouble w) { (void)x; (void)y; (void)z; (void)w; }
static void APIENTRY g7_glRasterPos4dv(const GLdouble *v) { (void)v; }
static void APIENTRY g7_glRasterPos4f(GLfloat x, GLfloat y, GLfloat z, GLfloat w) { (void)x; (void)y; (void)z; (void)w; }
static void APIENTRY g7_glRasterPos4fv(const GLfloat *v) { (void)v; }
static void APIENTRY g7_glRasterPos4i(GLint x, GLint y, GLint z, GLint w) { (void)x; (void)y; (void)z; (void)w; }
static void APIENTRY g7_glRasterPos4iv(const GLint *v) { (void)v; }
static void APIENTRY g7_glRasterPos4s(GLshort x, GLshort y, GLshort z, GLshort w) { (void)x; (void)y; (void)z; (void)w; }
static void APIENTRY g7_glRasterPos4sv(const GLshort *v) { (void)v; }

static void APIENTRY g7_glRectf(GLfloat x1, GLfloat y1, GLfloat x2, GLfloat y2) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    g7_glBegin(GL_QUADS);
    ogl_push_imm_vertex(c, x1, y1, 0.0f, 1.0f);
    ogl_push_imm_vertex(c, x2, y1, 0.0f, 1.0f);
    ogl_push_imm_vertex(c, x2, y2, 0.0f, 1.0f);
    ogl_push_imm_vertex(c, x1, y2, 0.0f, 1.0f);
    g7_glEnd();
}
static void APIENTRY g7_glRectd(GLdouble x1, GLdouble y1, GLdouble x2, GLdouble y2) { g7_glRectf((float)x1, (float)y1, (float)x2, (float)y2); }
static void APIENTRY g7_glRectdv(const GLdouble *v1, const GLdouble *v2) { if (v1 && v2) g7_glRectd(v1[0], v1[1], v2[0], v2[1]); }
static void APIENTRY g7_glRectfv(const GLfloat *v1, const GLfloat *v2)   { if (v1 && v2) g7_glRectf(v1[0], v1[1], v2[0], v2[1]); }
static void APIENTRY g7_glRecti(GLint x1, GLint y1, GLint x2, GLint y2)  { g7_glRectf((float)x1, (float)y1, (float)x2, (float)y2); }
static void APIENTRY g7_glRectiv(const GLint *v1, const GLint *v2)       { if (v1 && v2) g7_glRecti(v1[0], v1[1], v2[0], v2[1]); }
static void APIENTRY g7_glRects(GLshort x1, GLshort y1, GLshort x2, GLshort y2) { g7_glRectf((float)x1, (float)y1, (float)x2, (float)y2); }
static void APIENTRY g7_glRectsv(const GLshort *v1, const GLshort *v2)   { if (v1 && v2) g7_glRects(v1[0], v1[1], v2[0], v2[1]); }

static void ogl_set_tc(float s, float t, float r, float q) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->cur_tex[0] = s; c->cur_tex[1] = t; c->cur_tex[2] = r; c->cur_tex[3] = q;
}
static void APIENTRY g7_glTexCoord1d(GLdouble s) { ogl_set_tc((float)s, 0.0f, 0.0f, 1.0f); }
static void APIENTRY g7_glTexCoord1dv(const GLdouble *v) { if (v) g7_glTexCoord1d(v[0]); }
static void APIENTRY g7_glTexCoord1f(GLfloat s) { ogl_set_tc(s, 0.0f, 0.0f, 1.0f); }
static void APIENTRY g7_glTexCoord1fv(const GLfloat *v) { if (v) g7_glTexCoord1f(v[0]); }
static void APIENTRY g7_glTexCoord1i(GLint s) { ogl_set_tc((float)s, 0.0f, 0.0f, 1.0f); }
static void APIENTRY g7_glTexCoord1iv(const GLint *v) { if (v) g7_glTexCoord1i(v[0]); }
static void APIENTRY g7_glTexCoord1s(GLshort s) { ogl_set_tc((float)s, 0.0f, 0.0f, 1.0f); }
static void APIENTRY g7_glTexCoord1sv(const GLshort *v) { if (v) g7_glTexCoord1s(v[0]); }
static void APIENTRY g7_glTexCoord2d(GLdouble s, GLdouble t) { ogl_set_tc((float)s, (float)t, 0.0f, 1.0f); }
static void APIENTRY g7_glTexCoord2dv(const GLdouble *v) { if (v) g7_glTexCoord2d(v[0], v[1]); }
static void APIENTRY g7_glTexCoord2f(GLfloat s, GLfloat t) { ogl_set_tc(s, t, 0.0f, 1.0f); }
static void APIENTRY g7_glTexCoord2fv(const GLfloat *v) { if (v) g7_glTexCoord2f(v[0], v[1]); }
static void APIENTRY g7_glTexCoord2i(GLint s, GLint t) { ogl_set_tc((float)s, (float)t, 0.0f, 1.0f); }
static void APIENTRY g7_glTexCoord2iv(const GLint *v) { if (v) g7_glTexCoord2i(v[0], v[1]); }
static void APIENTRY g7_glTexCoord2s(GLshort s, GLshort t) { ogl_set_tc((float)s, (float)t, 0.0f, 1.0f); }
static void APIENTRY g7_glTexCoord2sv(const GLshort *v) { if (v) g7_glTexCoord2s(v[0], v[1]); }
static void APIENTRY g7_glTexCoord3d(GLdouble s, GLdouble t, GLdouble r) { ogl_set_tc((float)s, (float)t, (float)r, 1.0f); }
static void APIENTRY g7_glTexCoord3dv(const GLdouble *v) { if (v) g7_glTexCoord3d(v[0], v[1], v[2]); }
static void APIENTRY g7_glTexCoord3f(GLfloat s, GLfloat t, GLfloat r) { ogl_set_tc(s, t, r, 1.0f); }
static void APIENTRY g7_glTexCoord3fv(const GLfloat *v) { if (v) g7_glTexCoord3f(v[0], v[1], v[2]); }
static void APIENTRY g7_glTexCoord3i(GLint s, GLint t, GLint r) { ogl_set_tc((float)s, (float)t, (float)r, 1.0f); }
static void APIENTRY g7_glTexCoord3iv(const GLint *v) { if (v) g7_glTexCoord3i(v[0], v[1], v[2]); }
static void APIENTRY g7_glTexCoord3s(GLshort s, GLshort t, GLshort r) { ogl_set_tc((float)s, (float)t, (float)r, 1.0f); }
static void APIENTRY g7_glTexCoord3sv(const GLshort *v) { if (v) g7_glTexCoord3s(v[0], v[1], v[2]); }
static void APIENTRY g7_glTexCoord4d(GLdouble s, GLdouble t, GLdouble r, GLdouble q) { ogl_set_tc((float)s, (float)t, (float)r, (float)q); }
static void APIENTRY g7_glTexCoord4dv(const GLdouble *v) { if (v) g7_glTexCoord4d(v[0], v[1], v[2], v[3]); }
static void APIENTRY g7_glTexCoord4f(GLfloat s, GLfloat t, GLfloat r, GLfloat q) { ogl_set_tc(s, t, r, q); }
static void APIENTRY g7_glTexCoord4fv(const GLfloat *v) { if (v) g7_glTexCoord4f(v[0], v[1], v[2], v[3]); }
static void APIENTRY g7_glTexCoord4i(GLint s, GLint t, GLint r, GLint q) { ogl_set_tc((float)s, (float)t, (float)r, (float)q); }
static void APIENTRY g7_glTexCoord4iv(const GLint *v) { if (v) g7_glTexCoord4i(v[0], v[1], v[2], v[3]); }
static void APIENTRY g7_glTexCoord4s(GLshort s, GLshort t, GLshort r, GLshort q) { ogl_set_tc((float)s, (float)t, (float)r, (float)q); }
static void APIENTRY g7_glTexCoord4sv(const GLshort *v) { if (v) g7_glTexCoord4s(v[0], v[1], v[2], v[3]); }

static void APIENTRY g7_glVertex2d(GLdouble x, GLdouble y) { ogl_push_imm_vertex(ogl_cur_ctx(), (float)x, (float)y, 0.0f, 1.0f); }
static void APIENTRY g7_glVertex2dv(const GLdouble *v) { if (v) g7_glVertex2d(v[0], v[1]); }
static void APIENTRY g7_glVertex2f(GLfloat x, GLfloat y) { ogl_push_imm_vertex(ogl_cur_ctx(), x, y, 0.0f, 1.0f); }
static void APIENTRY g7_glVertex2fv(const GLfloat *v) { if (v) g7_glVertex2f(v[0], v[1]); }
static void APIENTRY g7_glVertex2i(GLint x, GLint y) { ogl_push_imm_vertex(ogl_cur_ctx(), (float)x, (float)y, 0.0f, 1.0f); }
static void APIENTRY g7_glVertex2iv(const GLint *v) { if (v) g7_glVertex2i(v[0], v[1]); }
static void APIENTRY g7_glVertex2s(GLshort x, GLshort y) { ogl_push_imm_vertex(ogl_cur_ctx(), (float)x, (float)y, 0.0f, 1.0f); }
static void APIENTRY g7_glVertex2sv(const GLshort *v) { if (v) g7_glVertex2s(v[0], v[1]); }
static void APIENTRY g7_glVertex3d(GLdouble x, GLdouble y, GLdouble z) { ogl_push_imm_vertex(ogl_cur_ctx(), (float)x, (float)y, (float)z, 1.0f); }
static void APIENTRY g7_glVertex3dv(const GLdouble *v) { if (v) g7_glVertex3d(v[0], v[1], v[2]); }
static void APIENTRY g7_glVertex3f(GLfloat x, GLfloat y, GLfloat z) { ogl_push_imm_vertex(ogl_cur_ctx(), x, y, z, 1.0f); }
static void APIENTRY g7_glVertex3fv(const GLfloat *v) { if (v) g7_glVertex3f(v[0], v[1], v[2]); }
static void APIENTRY g7_glVertex3i(GLint x, GLint y, GLint z) { ogl_push_imm_vertex(ogl_cur_ctx(), (float)x, (float)y, (float)z, 1.0f); }
static void APIENTRY g7_glVertex3iv(const GLint *v) { if (v) g7_glVertex3i(v[0], v[1], v[2]); }
static void APIENTRY g7_glVertex3s(GLshort x, GLshort y, GLshort z) { ogl_push_imm_vertex(ogl_cur_ctx(), (float)x, (float)y, (float)z, 1.0f); }
static void APIENTRY g7_glVertex3sv(const GLshort *v) { if (v) g7_glVertex3s(v[0], v[1], v[2]); }
static void APIENTRY g7_glVertex4d(GLdouble x, GLdouble y, GLdouble z, GLdouble w) { ogl_push_imm_vertex(ogl_cur_ctx(), (float)x, (float)y, (float)z, (float)w); }
static void APIENTRY g7_glVertex4dv(const GLdouble *v) { if (v) g7_glVertex4d(v[0], v[1], v[2], v[3]); }
static void APIENTRY g7_glVertex4f(GLfloat x, GLfloat y, GLfloat z, GLfloat w) { ogl_push_imm_vertex(ogl_cur_ctx(), x, y, z, w); }
static void APIENTRY g7_glVertex4fv(const GLfloat *v) { if (v) g7_glVertex4f(v[0], v[1], v[2], v[3]); }
static void APIENTRY g7_glVertex4i(GLint x, GLint y, GLint z, GLint w) { ogl_push_imm_vertex(ogl_cur_ctx(), (float)x, (float)y, (float)z, (float)w); }
static void APIENTRY g7_glVertex4iv(const GLint *v) { if (v) g7_glVertex4i(v[0], v[1], v[2], v[3]); }
static void APIENTRY g7_glVertex4s(GLshort x, GLshort y, GLshort z, GLshort w) { ogl_push_imm_vertex(ogl_cur_ctx(), (float)x, (float)y, (float)z, (float)w); }
static void APIENTRY g7_glVertex4sv(const GLshort *v) { if (v) g7_glVertex4s(v[0], v[1], v[2], v[3]); }

static void APIENTRY g7_glClipPlane(GLenum p, const GLdouble *eq) { (void)p; (void)eq; }
static void APIENTRY g7_glColorMaterial(GLenum f, GLenum m) { (void)f; (void)m; }
static void APIENTRY g7_glCullFace(GLenum m) { G7OGL_CTX *c = ogl_cur_ctx(); if (c) c->cull_mode = m; }
static void APIENTRY g7_glFogf(GLenum p, GLfloat v) { (void)p; (void)v; }
static void APIENTRY g7_glFogfv(GLenum p, const GLfloat *v) { (void)p; (void)v; }
static void APIENTRY g7_glFogi(GLenum p, GLint v) { (void)p; (void)v; }
static void APIENTRY g7_glFogiv(GLenum p, const GLint *v) { (void)p; (void)v; }
static void APIENTRY g7_glFrontFace(GLenum m) { G7OGL_CTX *c = ogl_cur_ctx(); if (c) c->front_face = m; }
static void APIENTRY g7_glHint(GLenum t, GLenum m) { (void)t; (void)m; }

static void APIENTRY g7_glLightfv(GLenum light, GLenum pname, const GLfloat *p) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !p || light < GL_LIGHT0 || light >= GL_LIGHT0 + G7OGL_MAX_LIGHTS) return;
    G7OGL_LIGHT *lt = &c->lights[light - GL_LIGHT0];
    if (pname == GL_AMBIENT)      ogl_copy(lt->ambient, p, 16u);
    else if (pname == GL_DIFFUSE) ogl_copy(lt->diffuse, p, 16u);
    else if (pname == GL_SPECULAR) ogl_copy(lt->specular, p, 16u);
    else if (pname == GL_POSITION) mat_vec4(lt->position, c->mv_stack[c->mv_top], p);
}
static void APIENTRY g7_glLightf(GLenum l, GLenum p, GLfloat v) { (void)l; (void)p; (void)v; }
static void APIENTRY g7_glLighti(GLenum l, GLenum p, GLint v) { (void)l; (void)p; (void)v; }
static void APIENTRY g7_glLightiv(GLenum l, GLenum p, const GLint *v) {
    if (!v) return;
    float f[4] = { (float)v[0], (float)v[1], (float)v[2], (float)v[3] };
    g7_glLightfv(l, p, f);
}
static void APIENTRY g7_glLightModelfv(GLenum pname, const GLfloat *p) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (c && p && pname == GL_LIGHT_MODEL_AMBIENT) ogl_copy(c->light_model_ambient, p, 16u);
}
static void APIENTRY g7_glLightModelf(GLenum p, GLfloat v) { (void)p; (void)v; }
static void APIENTRY g7_glLightModeli(GLenum p, GLint v) { (void)p; (void)v; }
static void APIENTRY g7_glLightModeliv(GLenum p, const GLint *v) { (void)p; (void)v; }
static void APIENTRY g7_glLineStipple(GLint f, GLushort p) { (void)f; (void)p; }
static void APIENTRY g7_glLineWidth(GLfloat w) { (void)w; }

static void APIENTRY g7_glMaterialfv(GLenum face, GLenum pname, const GLfloat *p) {
    (void)face;
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !p) return;
    if (pname == GL_AMBIENT)              ogl_copy(c->mat_ambient, p, 16u);
    else if (pname == GL_DIFFUSE)         ogl_copy(c->mat_diffuse, p, 16u);
    else if (pname == GL_AMBIENT_AND_DIFFUSE) { ogl_copy(c->mat_ambient, p, 16u); ogl_copy(c->mat_diffuse, p, 16u); }
    else if (pname == GL_SPECULAR)        ogl_copy(c->mat_specular, p, 16u);
}
static void APIENTRY g7_glMaterialf(GLenum f, GLenum p, GLfloat v) { (void)f; (void)p; (void)v; }
static void APIENTRY g7_glMateriali(GLenum f, GLenum p, GLint v) { (void)f; (void)p; (void)v; }
static void APIENTRY g7_glMaterialiv(GLenum f, GLenum p, const GLint *v) { (void)f; (void)p; (void)v; }
static void APIENTRY g7_glPointSize(GLfloat s) { (void)s; }
static void APIENTRY g7_glPolygonMode(GLenum f, GLenum m) { (void)f; (void)m; }
static void APIENTRY g7_glPolygonStipple(const GLubyte *m) { (void)m; }
static void APIENTRY g7_glScissor(GLint x, GLint y, GLsizei w, GLsizei h) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->sc_x = x; c->sc_y = y; c->sc_w = w; c->sc_h = h;
}
static void APIENTRY g7_glShadeModel(GLenum m) { (void)m; }

static void APIENTRY g7_glTexParameteri(GLenum target, GLenum pname, GLint param) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !c->shared || target != GL_TEXTURE_2D || c->bound_tex2d >= G7OGL_MAX_TEXTURES) return;
    G7OGL_TEX *t = &c->shared->textures[c->bound_tex2d];
    t->used = 1u;
    if (pname == GL_TEXTURE_MIN_FILTER) t->min_filter = (GLenum)param;
    else if (pname == GL_TEXTURE_MAG_FILTER) t->mag_filter = (GLenum)param;
    else if (pname == GL_TEXTURE_WRAP_S) t->wrap_s = (GLenum)param;
    else if (pname == GL_TEXTURE_WRAP_T) t->wrap_t = (GLenum)param;
}
static void APIENTRY g7_glTexParameterf(GLenum t, GLenum p, GLfloat v) { g7_glTexParameteri(t, p, (GLint)v); }
static void APIENTRY g7_glTexParameterfv(GLenum t, GLenum p, const GLfloat *v) { if (v) g7_glTexParameteri(t, p, (GLint)v[0]); }
static void APIENTRY g7_glTexParameteriv(GLenum t, GLenum p, const GLint *v) { if (v) g7_glTexParameteri(t, p, v[0]); }

static void APIENTRY g7_glTexImage1D(GLenum t, GLint lv, GLint comp, GLsizei w, GLint b,
                                     GLenum fmt, GLenum type, const GLvoid *px) {
    (void)t; (void)lv; (void)comp; (void)w; (void)b; (void)fmt; (void)type; (void)px;
}

static void ogl_upload_tex_rows(uint8_t *dst, uint32_t tex_w, int32_t xoff, int32_t yoff,
                                uint32_t w, uint32_t h, GLenum format, GLenum type,
                                int32_t align, const uint8_t *src) {
    if (!dst || !src || type != GL_UNSIGNED_BYTE) return;
    uint32_t src_bpp = 4u;
    if (format == GL_RGB) src_bpp = 3u;
    else if (format == GL_LUMINANCE_ALPHA) src_bpp = 2u;
    else if (format == GL_ALPHA || format == GL_LUMINANCE) src_bpp = 1u;

    uint32_t raw_row = w * src_bpp;
    uint32_t a = (align == 1 || align == 2 || align == 4 || align == 8) ? (uint32_t)align : 4u;
    uint32_t src_pitch = (raw_row + a - 1u) & ~(a - 1u);

    for (uint32_t y = 0u; y < h; ++y) {
        const uint8_t *sr = src + (size_t)y * src_pitch;
        uint8_t *dr = dst + ((size_t)(yoff + (int32_t)y) * tex_w + (size_t)xoff) * 4u;
        for (uint32_t x = 0u; x < w; ++x) {
            uint8_t *dp = dr + x * 4u;
            const uint8_t *sp = sr + x * src_bpp;
            if (format == GL_RGBA) {
                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = sp[3];
            } else if (format == GL_BGRA_EXT) {
                dp[0] = sp[2]; dp[1] = sp[1]; dp[2] = sp[0]; dp[3] = sp[3];
            } else if (format == GL_RGB) {
                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255u;
            } else if (format == GL_LUMINANCE_ALPHA) {
                dp[0] = sp[0]; dp[1] = sp[0]; dp[2] = sp[0]; dp[3] = sp[1];
            } else if (format == GL_LUMINANCE) {
                dp[0] = sp[0]; dp[1] = sp[0]; dp[2] = sp[0]; dp[3] = 255u;
            } else if (format == GL_ALPHA) {
                dp[0] = 255u; dp[1] = 255u; dp[2] = 255u; dp[3] = sp[0];
            }
        }
    }
}

static void APIENTRY g7_glTexImage2D(GLenum target, GLint level, GLint internalformat,
                                     GLsizei width, GLsizei height, GLint border,
                                     GLenum format, GLenum type, const GLvoid *pixels) {
    (void)internalformat; (void)border;
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !c->shared || target != GL_TEXTURE_2D || level != 0) return;
    if (width <= 0 || height <= 0 || (uint32_t)width > G7OGL_MAX_TEX_DIM ||
        (uint32_t)height > G7OGL_MAX_TEX_DIM || c->bound_tex2d >= G7OGL_MAX_TEXTURES) {
        ogl_set_err(c, GL_INVALID_VALUE);
        return;
    }
    G7OGL_TEX *t = &c->shared->textures[c->bound_tex2d];
    uint8_t *buf = (uint8_t *)ogl_alloc((size_t)width * (size_t)height * 4u);
    if (!buf) { ogl_set_err(c, GL_OUT_OF_MEMORY); return; }
    ogl_free(t->rgba);
    t->used = 1u;
    t->width = (uint32_t)width;
    t->height = (uint32_t)height;
    t->rgba = buf;
    if (t->min_filter == 0u) t->min_filter = GL_NEAREST;
    if (t->mag_filter == 0u) t->mag_filter = GL_LINEAR;
    if (t->wrap_s == 0u) t->wrap_s = GL_REPEAT;
    if (t->wrap_t == 0u) t->wrap_t = GL_REPEAT;
    if (pixels)
        ogl_upload_tex_rows(t->rgba, t->width, 0, 0, t->width, t->height, format, type,
                            c->unpack_align, (const uint8_t *)pixels);
}

static void APIENTRY g7_glTexEnvi(GLenum target, GLenum pname, GLint param) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (c && target == GL_TEXTURE_ENV && pname == GL_TEXTURE_ENV_MODE)
        c->tex_env_mode = (GLenum)param;
}
static void APIENTRY g7_glTexEnvf(GLenum t, GLenum p, GLfloat v) { g7_glTexEnvi(t, p, (GLint)v); }
static void APIENTRY g7_glTexEnvfv(GLenum t, GLenum p, const GLfloat *v) { if (v) g7_glTexEnvi(t, p, (GLint)v[0]); }
static void APIENTRY g7_glTexEnviv(GLenum t, GLenum p, const GLint *v) { if (v) g7_glTexEnvi(t, p, v[0]); }
static void APIENTRY g7_glTexGend(GLenum c, GLenum p, GLdouble v) { (void)c; (void)p; (void)v; }
static void APIENTRY g7_glTexGendv(GLenum c, GLenum p, const GLdouble *v) { (void)c; (void)p; (void)v; }
static void APIENTRY g7_glTexGenf(GLenum c, GLenum p, GLfloat v) { (void)c; (void)p; (void)v; }
static void APIENTRY g7_glTexGenfv(GLenum c, GLenum p, const GLfloat *v) { (void)c; (void)p; (void)v; }
static void APIENTRY g7_glTexGeni(GLenum c, GLenum p, GLint v) { (void)c; (void)p; (void)v; }
static void APIENTRY g7_glTexGeniv(GLenum c, GLenum p, const GLint *v) { (void)c; (void)p; (void)v; }
static void APIENTRY g7_glFeedbackBuffer(GLsizei s, GLenum t, GLfloat *b) { (void)s; (void)t; (void)b; }
static void APIENTRY g7_glSelectBuffer(GLsizei s, GLuint *b) { (void)s; (void)b; }
static GLint APIENTRY g7_glRenderMode(GLenum m) { (void)m; return 0; }
static void APIENTRY g7_glInitNames(void) {}
static void APIENTRY g7_glLoadName(GLuint n) { (void)n; }
static void APIENTRY g7_glPassThrough(GLfloat t) { (void)t; }
static void APIENTRY g7_glPopName(void) {}
static void APIENTRY g7_glPushName(GLuint n) { (void)n; }
static void APIENTRY g7_glDrawBuffer(GLenum m) { (void)m; }

static void APIENTRY g7_glClear(GLbitfield mask) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !c->color_rgba || !c->depth_buf) return;
    int x0 = 0, y0 = 0, x1 = (int)c->fb_w, y1 = (int)c->fb_h;
    if (c->scissor_enable) {
        if (c->sc_x > x0) x0 = c->sc_x;
        if (c->sc_y > y0) y0 = c->sc_y;
        if (c->sc_x + c->sc_w < x1) x1 = c->sc_x + c->sc_w;
        if (c->sc_y + c->sc_h < y1) y1 = c->sc_y + c->sc_h;
    }
    if (x0 >= x1 || y0 >= y1) return;
    uint8_t cr = ogl_f2u8(c->clear_color[0]);
    uint8_t cg = ogl_f2u8(c->clear_color[1]);
    uint8_t cb = ogl_f2u8(c->clear_color[2]);
    uint8_t ca = ogl_f2u8(c->clear_color[3]);
    float cd = ogl_clamp01(c->clear_depth);
    uint8_t cs = (uint8_t)(c->clear_stencil & 0xFF);

    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            size_t idx = (size_t)y * c->fb_w + (size_t)x;
            if (mask & GL_COLOR_BUFFER_BIT) {
                uint8_t *p = &c->color_rgba[idx * 4u];
                if (c->color_mask[0]) p[0] = cr;
                if (c->color_mask[1]) p[1] = cg;
                if (c->color_mask[2]) p[2] = cb;
                if (c->color_mask[3]) p[3] = ca;
            }
            if ((mask & GL_DEPTH_BUFFER_BIT) && c->depth_mask)
                c->depth_buf[idx] = cd;
            if ((mask & GL_STENCIL_BUFFER_BIT) && c->stencil_buf)
                c->stencil_buf[idx] = cs;
        }
    }
}

static void APIENTRY g7_glClearAccum(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { (void)r; (void)g; (void)b; (void)a; }
static void APIENTRY g7_glClearIndex(GLfloat v) { (void)v; }
static void APIENTRY g7_glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->clear_color[0] = r; c->clear_color[1] = g; c->clear_color[2] = b; c->clear_color[3] = a;
}
static void APIENTRY g7_glClearStencil(GLint s) { G7OGL_CTX *c = ogl_cur_ctx(); if (c) c->clear_stencil = s; }
static void APIENTRY g7_glClearDepth(GLclampd d) { G7OGL_CTX *c = ogl_cur_ctx(); if (c) c->clear_depth = (float)d; }
static void APIENTRY g7_glStencilMask(GLuint m) { (void)m; }
static void APIENTRY g7_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->color_mask[0] = r ? 1u : 0u; c->color_mask[1] = g ? 1u : 0u;
    c->color_mask[2] = b ? 1u : 0u; c->color_mask[3] = a ? 1u : 0u;
}
static void APIENTRY g7_glDepthMask(GLboolean flag) { G7OGL_CTX *c = ogl_cur_ctx(); if (c) c->depth_mask = flag ? 1u : 0u; }
static void APIENTRY g7_glIndexMask(GLuint m) { (void)m; }
static void APIENTRY g7_glAccum(GLenum o, GLfloat v) { (void)o; (void)v; }

static void ogl_set_cap(GLenum cap, uint8_t on) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    if (cap == GL_DEPTH_TEST)          c->depth_test = on;
    else if (cap == GL_BLEND)          c->blend_enable = on;
    else if (cap == GL_ALPHA_TEST)     c->alpha_test = on;
    else if (cap == GL_CULL_FACE)      c->cull_enable = on;
    else if (cap == GL_SCISSOR_TEST)   c->scissor_enable = on;
    else if (cap == GL_TEXTURE_2D)     c->tex2d_enable = on;
    else if (cap == GL_LIGHTING)       c->lighting_enable = on;
    else if (cap == GL_COLOR_MATERIAL) c->color_material = on;
    else if (cap == GL_NORMALIZE)      c->normalize_enable = on;
    else if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + G7OGL_MAX_LIGHTS)
        c->lights[cap - GL_LIGHT0].enabled = on;
}
static void APIENTRY g7_glDisable(GLenum cap) { ogl_set_cap(cap, 0u); }
static void APIENTRY g7_glEnable(GLenum cap)  { ogl_set_cap(cap, 1u); }
static void APIENTRY g7_glFinish(void) {}
static void APIENTRY g7_glFlush(void)  {}
static void APIENTRY g7_glPopAttrib(void) {}
static void APIENTRY g7_glPushAttrib(GLbitfield m) { (void)m; }

static void APIENTRY g7_glMap1d(GLenum t, GLdouble u1, GLdouble u2, GLint s, GLint o, const GLdouble *p) { (void)t;(void)u1;(void)u2;(void)s;(void)o;(void)p; }
static void APIENTRY g7_glMap1f(GLenum t, GLfloat u1, GLfloat u2, GLint s, GLint o, const GLfloat *p) { (void)t;(void)u1;(void)u2;(void)s;(void)o;(void)p; }
static void APIENTRY g7_glMap2d(GLenum t, GLdouble u1, GLdouble u2, GLint us, GLint uo, GLdouble v1, GLdouble v2, GLint vs, GLint vo, const GLdouble *p) { (void)t;(void)u1;(void)u2;(void)us;(void)uo;(void)v1;(void)v2;(void)vs;(void)vo;(void)p; }
static void APIENTRY g7_glMap2f(GLenum t, GLfloat u1, GLfloat u2, GLint us, GLint uo, GLfloat v1, GLfloat v2, GLint vs, GLint vo, const GLfloat *p) { (void)t;(void)u1;(void)u2;(void)us;(void)uo;(void)v1;(void)v2;(void)vs;(void)vo;(void)p; }
static void APIENTRY g7_glMapGrid1d(GLint u, GLdouble a, GLdouble b) { (void)u;(void)a;(void)b; }
static void APIENTRY g7_glMapGrid1f(GLint u, GLfloat a, GLfloat b) { (void)u;(void)a;(void)b; }
static void APIENTRY g7_glMapGrid2d(GLint u, GLdouble a, GLdouble b, GLint v, GLdouble c, GLdouble d) { (void)u;(void)a;(void)b;(void)v;(void)c;(void)d; }
static void APIENTRY g7_glMapGrid2f(GLint u, GLfloat a, GLfloat b, GLint v, GLfloat c, GLfloat d) { (void)u;(void)a;(void)b;(void)v;(void)c;(void)d; }
static void APIENTRY g7_glEvalCoord1d(GLdouble u) { (void)u; }
static void APIENTRY g7_glEvalCoord1dv(const GLdouble *u) { (void)u; }
static void APIENTRY g7_glEvalCoord1f(GLfloat u) { (void)u; }
static void APIENTRY g7_glEvalCoord1fv(const GLfloat *u) { (void)u; }
static void APIENTRY g7_glEvalCoord2d(GLdouble u, GLdouble v) { (void)u;(void)v; }
static void APIENTRY g7_glEvalCoord2dv(const GLdouble *u) { (void)u; }
static void APIENTRY g7_glEvalCoord2f(GLfloat u, GLfloat v) { (void)u;(void)v; }
static void APIENTRY g7_glEvalCoord2fv(const GLfloat *u) { (void)u; }
static void APIENTRY g7_glEvalMesh1(GLenum m, GLint a, GLint b) { (void)m;(void)a;(void)b; }
static void APIENTRY g7_glEvalPoint1(GLint i) { (void)i; }
static void APIENTRY g7_glEvalMesh2(GLenum m, GLint a, GLint b, GLint c, GLint d) { (void)m;(void)a;(void)b;(void)c;(void)d; }
static void APIENTRY g7_glEvalPoint2(GLint i, GLint j) { (void)i;(void)j; }

static void APIENTRY g7_glAlphaFunc(GLenum fn, GLclampf ref) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->alpha_func = fn; c->alpha_ref = ref;
}
static void APIENTRY g7_glBlendFunc(GLenum sf, GLenum df) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->blend_src_rgb = c->blend_src_a = sf;
    c->blend_dst_rgb = c->blend_dst_a = df;
}
static void APIENTRY g7_glLogicOp(GLenum op) { (void)op; }
static void APIENTRY g7_glStencilFunc(GLenum fn, GLint r, GLuint m) { (void)fn; (void)r; (void)m; }
static void APIENTRY g7_glStencilOp(GLenum f, GLenum zf, GLenum zp) { (void)f; (void)zf; (void)zp; }
static void APIENTRY g7_glDepthFunc(GLenum fn) { G7OGL_CTX *c = ogl_cur_ctx(); if (c) c->depth_func = fn; }
static void APIENTRY g7_glPixelZoom(GLfloat x, GLfloat y) { (void)x; (void)y; }
static void APIENTRY g7_glPixelTransferf(GLenum p, GLfloat v) { (void)p; (void)v; }
static void APIENTRY g7_glPixelTransferi(GLenum p, GLint v) { (void)p; (void)v; }
static void APIENTRY g7_glPixelStorei(GLenum pname, GLint param) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    if (pname == GL_UNPACK_ALIGNMENT && (param == 1 || param == 2 || param == 4 || param == 8))
        c->unpack_align = param;
    else if (pname == GL_PACK_ALIGNMENT && (param == 1 || param == 2 || param == 4 || param == 8))
        c->pack_align = param;
}
static void APIENTRY g7_glPixelStoref(GLenum p, GLfloat v) { g7_glPixelStorei(p, (GLint)v); }
static void APIENTRY g7_glPixelMapfv(GLenum m, GLint s, const GLfloat *v) { (void)m; (void)s; (void)v; }
static void APIENTRY g7_glPixelMapuiv(GLenum m, GLint s, const GLuint *v) { (void)m; (void)s; (void)v; }
static void APIENTRY g7_glPixelMapusv(GLenum m, GLint s, const GLushort *v) { (void)m; (void)s; (void)v; }
static void APIENTRY g7_glReadBuffer(GLenum m) { (void)m; }
static void APIENTRY g7_glCopyPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum t) { (void)x; (void)y; (void)w; (void)h; (void)t; }

static void APIENTRY g7_glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                                     GLenum format, GLenum type, GLvoid *pixels) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !pixels || width <= 0 || height <= 0 || !c->color_rgba) return;
    uint32_t bpp = (format == GL_RGB) ? 3u : ((format == GL_DEPTH_COMPONENT && type == GL_FLOAT) ? 4u : 4u);
    uint32_t a = (uint32_t)c->pack_align;
    uint32_t row_pitch = ((uint32_t)width * bpp + a - 1u) & ~(a - 1u);
    uint8_t *dst = (uint8_t *)pixels;

    for (GLsizei ry = 0; ry < height; ++ry) {
        int32_t sy = y + ry;
        if (sy < 0 || (uint32_t)sy >= c->fb_h) continue;
        uint8_t *dr = dst + (size_t)ry * row_pitch;
        for (GLsizei rx = 0; rx < width; ++rx) {
            int32_t sx = x + rx;
            if (sx < 0 || (uint32_t)sx >= c->fb_w) continue;
            size_t pidx = (size_t)sy * c->fb_w + (size_t)sx;
            const uint8_t *sp = &c->color_rgba[pidx * 4u];
            uint8_t *dp = dr + (size_t)rx * bpp;
            if (format == GL_RGBA && type == GL_UNSIGNED_BYTE) {
                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = sp[3];
            } else if (format == GL_BGRA_EXT && type == GL_UNSIGNED_BYTE) {
                dp[0] = sp[2]; dp[1] = sp[1]; dp[2] = sp[0]; dp[3] = sp[3];
            } else if (format == GL_RGB && type == GL_UNSIGNED_BYTE) {
                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
            } else if (format == GL_DEPTH_COMPONENT && type == GL_FLOAT && c->depth_buf) {
                *(float *)dp = c->depth_buf[pidx];
            }
        }
    }
}

static void APIENTRY g7_glDrawPixels(GLsizei w, GLsizei h, GLenum f, GLenum t, const GLvoid *p) { (void)w; (void)h; (void)f; (void)t; (void)p; }

static GLenum APIENTRY g7_glGetError(void) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return GL_NO_ERROR;
    GLenum e = c->last_error;
    c->last_error = GL_NO_ERROR;
    return e;
}

static void APIENTRY g7_glGetIntegerv(GLenum pname, GLint *p) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !p) return;
    if (pname == GL_VIEWPORT) {
        p[0] = c->vp_x; p[1] = c->vp_y; p[2] = c->vp_w; p[3] = c->vp_h;
    } else if (pname == GL_MATRIX_MODE) {
        p[0] = (GLint)c->matrix_mode;
    } else if (pname == GL_MAX_TEXTURE_SIZE) {
        p[0] = (GLint)G7OGL_MAX_TEX_DIM;
    } else if (pname == GL_UNPACK_ALIGNMENT) {
        p[0] = c->unpack_align;
    } else if (pname == GL_PACK_ALIGNMENT) {
        p[0] = c->pack_align;
    } else {
        p[0] = 0;
    }
}
static void APIENTRY g7_glGetFloatv(GLenum pname, GLfloat *p) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !p) return;
    if (pname == GL_MODELVIEW_MATRIX)       ogl_copy(p, c->mv_stack[c->mv_top], 64u);
    else if (pname == GL_PROJECTION_MATRIX) ogl_copy(p, c->proj_stack[c->proj_top], 64u);
    else if (pname == GL_TEXTURE_MATRIX)    ogl_copy(p, c->tex_stack[c->tex_top], 64u);
    else if (pname == GL_VIEWPORT) {
        p[0] = (float)c->vp_x; p[1] = (float)c->vp_y; p[2] = (float)c->vp_w; p[3] = (float)c->vp_h;
    } else {
        p[0] = 0.0f;
    }
}
static void APIENTRY g7_glGetDoublev(GLenum pname, GLdouble *p) {
    if (!p) return;
    float f[16];
    ogl_zero(f, sizeof(f));
    g7_glGetFloatv(pname, f);
    int n = (pname == GL_MODELVIEW_MATRIX || pname == GL_PROJECTION_MATRIX || pname == GL_TEXTURE_MATRIX)
                ? 16 : ((pname == GL_VIEWPORT) ? 4 : 1);
    for (int i = 0; i < n; ++i) p[i] = (GLdouble)f[i];
}
static void APIENTRY g7_glGetBooleanv(GLenum pname, GLboolean *p) {
    if (!p) return;
    GLint v[4] = {0, 0, 0, 0};
    g7_glGetIntegerv(pname, v);
    p[0] = v[0] ? GL_TRUE : GL_FALSE;
}
static void APIENTRY g7_glGetClipPlane(GLenum p, GLdouble *eq) { (void)p; (void)eq; }
static void APIENTRY g7_glGetLightfv(GLenum l, GLenum p, GLfloat *v) { (void)l; (void)p; (void)v; }
static void APIENTRY g7_glGetLightiv(GLenum l, GLenum p, GLint *v) { (void)l; (void)p; (void)v; }
static void APIENTRY g7_glGetMapdv(GLenum t, GLenum q, GLdouble *v) { (void)t; (void)q; (void)v; }
static void APIENTRY g7_glGetMapfv(GLenum t, GLenum q, GLfloat *v) { (void)t; (void)q; (void)v; }
static void APIENTRY g7_glGetMapiv(GLenum t, GLenum q, GLint *v) { (void)t; (void)q; (void)v; }
static void APIENTRY g7_glGetMaterialfv(GLenum f, GLenum p, GLfloat *v) { (void)f; (void)p; (void)v; }
static void APIENTRY g7_glGetMaterialiv(GLenum f, GLenum p, GLint *v) { (void)f; (void)p; (void)v; }
static void APIENTRY g7_glGetPixelMapfv(GLenum m, GLfloat *v) { (void)m; (void)v; }
static void APIENTRY g7_glGetPixelMapuiv(GLenum m, GLuint *v) { (void)m; (void)v; }
static void APIENTRY g7_glGetPixelMapusv(GLenum m, GLushort *v) { (void)m; (void)v; }
static void APIENTRY g7_glGetPolygonStipple(GLubyte *m) { (void)m; }

#ifndef G7OGL_HOST_TEST
static const char *volatile g7_ogl_renderer_cached = NULL;

static const char *g7_ogl_renderer_for_chip(uint32_t chip) {
    switch (chip) {
    case 0x8103u: return "Glass7 Apple M1 G13G";
    case 0x6000u: return "Glass7 Apple M1 Pro G13S";
    case 0x6001u: return "Glass7 Apple M1 Max G13C";
    case 0x6002u: return "Glass7 Apple M1 Ultra G13D";
    case 0x8112u: return "Glass7 Apple M2 G14G";
    case 0x6020u: return "Glass7 Apple M2 Pro G14S";
    case 0x6021u: return "Glass7 Apple M2 Max G14C";
    case 0x6022u: return "Glass7 Apple M2 Ultra G14D";
    case 0x8122u: return "Glass7 Apple M3 G15G";
    case 0x6030u: return "Glass7 Apple M3 Pro G15S";
    case 0x6031u:
    case 0x6034u: return "Glass7 Apple M3 Max G15C";
    case 0x6032u: return "Glass7 Apple M3 Ultra G15D";
    case 0x8132u: return "Glass7 Apple M4 G16G";
    case 0x6040u: return "Glass7 Apple M4 Pro G16S";
    case 0x6041u: return "Glass7 Apple M4 Max G16C";
    case 0x8142u: return "Glass7 Apple M5 G17G";
    case 0x6050u: return "Glass7 Apple M5 Pro/Max G17";
    case 0x8152u: return "Glass7 Apple M6 G18G";
    default:      return "Glass7 Apple Silicon AGX";
    }
}

static const char *g7_ogl_get_renderer_string(void) {
    const char *cached = g7_ogl_renderer_cached;
    if (cached)
        return cached;

    const char *resolved = "Glass7 Apple Silicon AGX";
    g7_ensure_win32();
    if (g7_win32.pfnCreateFileA && g7_win32.pfnDeviceIoControl && g7_win32.pfnCloseHandle) {
        HANDLE h = g7_win32.pfnCreateFileA(
            GXP_PATH,
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            NULL,
            OPEN_EXISTING,
            0u,
            NULL);
        if (h && h != INVALID_HANDLE_VALUE) {
            GXP_INFO info;
            DWORD got = 0u;
            ogl_zero(&info, sizeof(info));
            if (g7_win32.pfnDeviceIoControl(h, GXP_IOCTL_INFO, NULL, 0u,
                                            &info, (DWORD)sizeof(info), &got, NULL) &&
                got >= (DWORD)sizeof(info) &&
                info.version == GXP_VERSION &&
                info.size >= (ULONG)sizeof(info)) {
                resolved = g7_ogl_renderer_for_chip(info.chip);
            }
            g7_win32.pfnCloseHandle(h);
        }
    }
    InterlockedCompareExchangePointer((PVOID volatile *)&g7_ogl_renderer_cached,
                                      (PVOID)resolved, NULL);
    return g7_ogl_renderer_cached ? g7_ogl_renderer_cached : resolved;
}
#else
static const char *g7_ogl_get_renderer_string(void) {
    return "Glass7 Apple Silicon AGX";
}
#endif

static const GLubyte *APIENTRY g7_glGetString(GLenum name) {
    switch (name) {
    case GL_VENDOR:   return (const GLubyte *)"Aurora Silicon";
    case GL_RENDERER: return (const GLubyte *)g7_ogl_get_renderer_string();
    case GL_VERSION:  return (const GLubyte *)"2.1 Glass7 ICD";
    case GL_SHADING_LANGUAGE_VERSION: return (const GLubyte *)"1.20";
    case GL_EXTENSIONS:
        return (const GLubyte *)
            "GL_ARB_vertex_buffer_object GL_ARB_multitexture GL_EXT_bgra "
            "GL_EXT_blend_func_separate GL_EXT_blend_minmax GL_EXT_blend_subtract "
            "GL_EXT_texture_edge_clamp GL_ARB_framebuffer_object GL_ARB_shader_objects "
            "WGL_EXT_swap_control WGL_ARB_extensions_string WGL_EXT_extensions_string "
            "WGL_ARB_pixel_format WGL_ARB_create_context";
    default: return NULL;
    }
}

static void APIENTRY g7_glGetTexEnvfv(GLenum t, GLenum p, GLfloat *v) { (void)t; (void)p; if (v) *v = 0.0f; }
static void APIENTRY g7_glGetTexEnviv(GLenum t, GLenum p, GLint *v) {
    G7OGL_CTX *c = ogl_cur_ctx();
    (void)t; (void)p;
    if (c && v) *v = (GLint)c->tex_env_mode;
}
static void APIENTRY g7_glGetTexGendv(GLenum c, GLenum p, GLdouble *v) { (void)c; (void)p; (void)v; }
static void APIENTRY g7_glGetTexGenfv(GLenum c, GLenum p, GLfloat *v) { (void)c; (void)p; (void)v; }
static void APIENTRY g7_glGetTexGeniv(GLenum c, GLenum p, GLint *v) { (void)c; (void)p; (void)v; }
static void APIENTRY g7_glGetTexImage(GLenum t, GLint l, GLenum f, GLenum ty, GLvoid *p) { (void)t;(void)l;(void)f;(void)ty;(void)p; }
static void APIENTRY g7_glGetTexParameterfv(GLenum t, GLenum p, GLfloat *v) { (void)t; (void)p; (void)v; }
static void APIENTRY g7_glGetTexParameteriv(GLenum t, GLenum p, GLint *v) { (void)t; (void)p; (void)v; }
static void APIENTRY g7_glGetTexLevelParameterfv(GLenum t, GLint l, GLenum p, GLfloat *v) { (void)t;(void)l;(void)p;(void)v; }
static void APIENTRY g7_glGetTexLevelParameteriv(GLenum t, GLint l, GLenum p, GLint *v) { (void)t;(void)l;(void)p;(void)v; }

static GLboolean APIENTRY g7_glIsEnabled(GLenum cap) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return GL_FALSE;
    if (cap == GL_DEPTH_TEST)          return c->depth_test ? GL_TRUE : GL_FALSE;
    if (cap == GL_BLEND)               return c->blend_enable ? GL_TRUE : GL_FALSE;
    if (cap == GL_ALPHA_TEST)          return c->alpha_test ? GL_TRUE : GL_FALSE;
    if (cap == GL_CULL_FACE)           return c->cull_enable ? GL_TRUE : GL_FALSE;
    if (cap == GL_SCISSOR_TEST)        return c->scissor_enable ? GL_TRUE : GL_FALSE;
    if (cap == GL_TEXTURE_2D)          return c->tex2d_enable ? GL_TRUE : GL_FALSE;
    if (cap == GL_LIGHTING)            return c->lighting_enable ? GL_TRUE : GL_FALSE;
    if (cap == GL_COLOR_MATERIAL)      return c->color_material ? GL_TRUE : GL_FALSE;
    if (cap == GL_NORMALIZE)           return c->normalize_enable ? GL_TRUE : GL_FALSE;
    return GL_FALSE;
}
static GLboolean APIENTRY g7_glIsList(GLuint l) { (void)l; return GL_FALSE; }

static void APIENTRY g7_glDepthRange(GLclampd zNear, GLclampd zFar) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->depth_near = ogl_clamp01((float)zNear);
    c->depth_far  = ogl_clamp01((float)zFar);
}
static void APIENTRY g7_glFrustum(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || n <= 0.0 || f <= 0.0 || l == r || b == t || n == f) { ogl_set_err(c, GL_INVALID_VALUE); return; }
    float m[16];
    ogl_zero(m, sizeof(m));
    m[0]  = (float)((2.0 * n) / (r - l));
    m[5]  = (float)((2.0 * n) / (t - b));
    m[8]  = (float)((r + l) / (r - l));
    m[9]  = (float)((t + b) / (t - b));
    m[10] = (float)(-(f + n) / (f - n));
    m[11] = -1.0f;
    m[14] = (float)(-(2.0 * f * n) / (f - n));
    float *cur = cur_matrix(c);
    mat_mul(cur, cur, m);
}
static void APIENTRY g7_glLoadIdentity(void) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (c) mat_ident(cur_matrix(c));
}
static void APIENTRY g7_glLoadMatrixf(const GLfloat *m) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (c && m) ogl_copy(cur_matrix(c), m, 64u);
}
static void APIENTRY g7_glLoadMatrixd(const GLdouble *m) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !m) return;
    float *cur = cur_matrix(c);
    for (int i = 0; i < 16; ++i) cur[i] = (float)m[i];
}
static void APIENTRY g7_glMatrixMode(GLenum mode) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (c && (mode == GL_MODELVIEW || mode == GL_PROJECTION || mode == GL_TEXTURE))
        c->matrix_mode = mode;
}
static void APIENTRY g7_glMultMatrixf(const GLfloat *m) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !m) return;
    float *cur = cur_matrix(c);
    mat_mul(cur, cur, m);
}
static void APIENTRY g7_glMultMatrixd(const GLdouble *m) {
    if (!m) return;
    float mf[16];
    for (int i = 0; i < 16; ++i) mf[i] = (float)m[i];
    g7_glMultMatrixf(mf);
}
static void APIENTRY g7_glOrtho(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || l == r || b == t || n == f) { ogl_set_err(c, GL_INVALID_VALUE); return; }
    float m[16];
    mat_ident(m);
    m[0]  = (float)(2.0 / (r - l));
    m[5]  = (float)(2.0 / (t - b));
    m[10] = (float)(-2.0 / (f - n));
    m[12] = (float)(-(r + l) / (r - l));
    m[13] = (float)(-(t + b) / (t - b));
    m[14] = (float)(-(f + n) / (f - n));
    float *cur = cur_matrix(c);
    mat_mul(cur, cur, m);
}
static void APIENTRY g7_glPopMatrix(void) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    if (c->matrix_mode == GL_PROJECTION) {
        if (c->proj_top > 0u) c->proj_top--; else ogl_set_err(c, GL_STACK_UNDERFLOW);
    } else if (c->matrix_mode == GL_TEXTURE) {
        if (c->tex_top > 0u) c->tex_top--; else ogl_set_err(c, GL_STACK_UNDERFLOW);
    } else {
        if (c->mv_top > 0u) c->mv_top--; else ogl_set_err(c, GL_STACK_UNDERFLOW);
    }
}
static void APIENTRY g7_glPushMatrix(void) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    if (c->matrix_mode == GL_PROJECTION) {
        if (c->proj_top + 1u < G7OGL_MAX_PROJ_STACK) {
            ogl_copy(c->proj_stack[c->proj_top + 1u], c->proj_stack[c->proj_top], 64u);
            c->proj_top++;
        } else ogl_set_err(c, GL_STACK_OVERFLOW);
    } else if (c->matrix_mode == GL_TEXTURE) {
        if (c->tex_top + 1u < G7OGL_MAX_TEX_STACK) {
            ogl_copy(c->tex_stack[c->tex_top + 1u], c->tex_stack[c->tex_top], 64u);
            c->tex_top++;
        } else ogl_set_err(c, GL_STACK_OVERFLOW);
    } else {
        if (c->mv_top + 1u < G7OGL_MAX_MV_STACK) {
            ogl_copy(c->mv_stack[c->mv_top + 1u], c->mv_stack[c->mv_top], 64u);
            c->mv_top++;
        } else ogl_set_err(c, GL_STACK_OVERFLOW);
    }
}
static void APIENTRY g7_glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    float len = ogl_sqrtf(x * x + y * y + z * z);
    if (len < 1e-6f) return;
    x /= len; y /= len; z /= len;
    float s, cs;
    ogl_sincosf(angle * 0.01745329252f, &s, &cs);
    float omc = 1.0f - cs;
    float m[16];
    mat_ident(m);
    m[0] = x*x*omc + cs;   m[4] = x*y*omc - z*s; m[8]  = x*z*omc + y*s;
    m[1] = y*x*omc + z*s;  m[5] = y*y*omc + cs;  m[9]  = y*z*omc - x*s;
    m[2] = x*z*omc - y*s;  m[6] = y*z*omc + x*s; m[10] = z*z*omc + cs;
    float *cur = cur_matrix(c);
    mat_mul(cur, cur, m);
}
static void APIENTRY g7_glRotated(GLdouble a, GLdouble x, GLdouble y, GLdouble z) { g7_glRotatef((float)a, (float)x, (float)y, (float)z); }
static void APIENTRY g7_glScalef(GLfloat x, GLfloat y, GLfloat z) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    float m[16];
    mat_ident(m);
    m[0] = x; m[5] = y; m[10] = z;
    float *cur = cur_matrix(c);
    mat_mul(cur, cur, m);
}
static void APIENTRY g7_glScaled(GLdouble x, GLdouble y, GLdouble z) { g7_glScalef((float)x, (float)y, (float)z); }
static void APIENTRY g7_glTranslatef(GLfloat x, GLfloat y, GLfloat z) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    float m[16];
    mat_ident(m);
    m[12] = x; m[13] = y; m[14] = z;
    float *cur = cur_matrix(c);
    mat_mul(cur, cur, m);
}
static void APIENTRY g7_glTranslated(GLdouble x, GLdouble y, GLdouble z) { g7_glTranslatef((float)x, (float)y, (float)z); }
static void APIENTRY g7_glViewport(GLint x, GLint y, GLsizei w, GLsizei h) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    if (w < 0 || h < 0) { ogl_set_err(c, GL_INVALID_VALUE); return; }
    c->vp_x = x; c->vp_y = y; c->vp_w = w; c->vp_h = h;
    if ((uint32_t)(x + w) > c->fb_w || (uint32_t)(y + h) > c->fb_h) {
        uint32_t nw = ((uint32_t)(x + w) > c->fb_w) ? (uint32_t)(x + w) : c->fb_w;
        uint32_t nh = ((uint32_t)(y + h) > c->fb_h) ? (uint32_t)(y + h) : c->fb_h;
        (void)ogl_resize_fb(c, nw, nh);
    }
}

/* ---- OpenGL 1.1 Vertex Array & Texture Object Entries ---- */

static void APIENTRY g7_glArrayElement(GLint i) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !c->in_begin || i < 0) return;
    G7OGL_VERTEX v = ogl_fetch_va_vertex(c, (uint32_t)i);
    ogl_copy(c->cur_color, v.col, sizeof(v.col));
    ogl_copy(c->cur_tex, v.tex, sizeof(v.tex));
    ogl_copy(c->cur_norm, v.norm, sizeof(v.norm));
    ogl_push_imm_vertex(c, v.pos[0], v.pos[1], v.pos[2], v.pos[3]);
}
static void APIENTRY g7_glBindTexture(GLenum target, GLuint texture) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !c->shared || target != GL_TEXTURE_2D || texture >= G7OGL_MAX_TEXTURES) return;
    c->bound_tex2d = texture;
    if (texture > 0u) c->shared->textures[texture].used = 1u;
}
static void APIENTRY g7_glColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->va_col.size = size; c->va_col.type = type; c->va_col.stride = stride;
    c->va_col.ptr = ptr; c->va_col.vbo = c->bound_array_buf;
}
static void APIENTRY g7_glVertexPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->va_pos.size = size; c->va_pos.type = type; c->va_pos.stride = stride;
    c->va_pos.ptr = ptr; c->va_pos.vbo = c->bound_array_buf;
}
static void APIENTRY g7_glNormalPointer(GLenum type, GLsizei stride, const GLvoid *ptr) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->va_norm.size = 3; c->va_norm.type = type; c->va_norm.stride = stride;
    c->va_norm.ptr = ptr; c->va_norm.vbo = c->bound_array_buf;
}
static void APIENTRY g7_glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->va_tex.size = size; c->va_tex.type = type; c->va_tex.stride = stride;
    c->va_tex.ptr = ptr; c->va_tex.vbo = c->bound_array_buf;
}
static void ogl_set_client_state(GLenum arr, uint8_t on) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    if (arr == GL_VERTEX_ARRAY)        c->va_pos.enabled = on;
    else if (arr == GL_COLOR_ARRAY)    c->va_col.enabled = on;
    else if (arr == GL_TEXTURE_COORD_ARRAY) c->va_tex.enabled = on;
    else if (arr == GL_NORMAL_ARRAY)   c->va_norm.enabled = on;
}
static void APIENTRY g7_glDisableClientState(GLenum arr) { ogl_set_client_state(arr, 0u); }
static void APIENTRY g7_glEnableClientState(GLenum arr)  { ogl_set_client_state(arr, 1u); }

static void APIENTRY g7_glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || first < 0 || count <= 0 || !c->va_pos.enabled) return;
    uint32_t n = ((uint32_t)count <= G7OGL_MAX_IMM_VERTS) ? (uint32_t)count : G7OGL_MAX_IMM_VERTS;
    G7OGL_VERTEX *tmp = (G7OGL_VERTEX *)ogl_alloc(n * sizeof(G7OGL_VERTEX));
    if (!tmp) { ogl_set_err(c, GL_OUT_OF_MEMORY); return; }
    for (uint32_t i = 0u; i < n; ++i)
        tmp[i] = ogl_fetch_va_vertex(c, (uint32_t)first + i);
    ogl_flush_primitives(c, mode, tmp, n);
    ogl_free(tmp);
}

static void APIENTRY g7_glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || count <= 0 || !c->va_pos.enabled) return;
    const uint8_t *ib = NULL;
    size_t ib_limit = (size_t)-1;
    if (c->bound_elem_buf != 0u) {
        if (!c->shared || c->bound_elem_buf >= G7OGL_MAX_BUFFERS) return;
        const G7OGL_VBO *eb = &c->shared->buffers[c->bound_elem_buf];
        if (!eb->used || !eb->data) return;
        size_t off = (size_t)(uintptr_t)indices;
        if (off >= eb->size) return;
        ib = eb->data + off;
        ib_limit = eb->size - off;
    } else {
        if (!indices) return;
        ib = (const uint8_t *)indices;
    }
    size_t isz = (type == GL_UNSIGNED_BYTE) ? 1u : ((type == GL_UNSIGNED_INT) ? 4u : 2u);
    uint32_t n = ((uint32_t)count <= G7OGL_MAX_IMM_VERTS) ? (uint32_t)count : G7OGL_MAX_IMM_VERTS;
    if ((size_t)n * isz > ib_limit) n = (uint32_t)(ib_limit / isz);
    if (n == 0u) return;

    G7OGL_VERTEX *tmp = (G7OGL_VERTEX *)ogl_alloc(n * sizeof(G7OGL_VERTEX));
    if (!tmp) { ogl_set_err(c, GL_OUT_OF_MEMORY); return; }
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t idx = (isz == 1u) ? (uint32_t)ib[i]
                     : ((isz == 2u) ? (uint32_t)(*(const uint16_t *)(ib + i * 2u))
                                    : (*(const uint32_t *)(ib + i * 4u)));
        tmp[i] = ogl_fetch_va_vertex(c, idx);
    }
    ogl_flush_primitives(c, mode, tmp, n);
    ogl_free(tmp);
}

static void APIENTRY g7_glEdgeFlagPointer(GLsizei s, const GLvoid *p) { (void)s; (void)p; }
static void APIENTRY g7_glIndexPointer(GLenum t, GLsizei s, const GLvoid *p) { (void)t; (void)s; (void)p; }
static void APIENTRY g7_glIndexub(GLubyte c) { (void)c; }
static void APIENTRY g7_glIndexubv(const GLubyte *c) { (void)c; }
static void APIENTRY g7_glInterleavedArrays(GLenum f, GLsizei s, const GLvoid *p) { (void)f; (void)s; (void)p; }
static void APIENTRY g7_glPolygonOffset(GLfloat f, GLfloat u) { (void)f; (void)u; }
static GLboolean APIENTRY g7_glAreTexturesResident(GLsizei n, const GLuint *t, GLboolean *r) {
    (void)t;
    for (GLsizei i = 0; i < n && r; ++i) r[i] = GL_TRUE;
    return GL_TRUE;
}
static void APIENTRY g7_glCopyTexImage1D(GLenum t, GLint l, GLenum i, GLint x, GLint y, GLsizei w, GLint b) { (void)t;(void)l;(void)i;(void)x;(void)y;(void)w;(void)b; }
static void APIENTRY g7_glCopyTexImage2D(GLenum t, GLint l, GLenum i, GLint x, GLint y, GLsizei w, GLsizei h, GLint b) { (void)t;(void)l;(void)i;(void)x;(void)y;(void)w;(void)h;(void)b; }
static void APIENTRY g7_glCopyTexSubImage1D(GLenum t, GLint l, GLint xo, GLint x, GLint y, GLsizei w) { (void)t;(void)l;(void)xo;(void)x;(void)y;(void)w; }
static void APIENTRY g7_glCopyTexSubImage2D(GLenum t, GLint l, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h) { (void)t;(void)l;(void)xo;(void)yo;(void)x;(void)y;(void)w;(void)h; }

static void APIENTRY g7_glGenTextures(GLsizei n, GLuint *textures) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !c->shared || !textures || n <= 0) return;
    GLsizei out = 0;
    for (uint32_t id = 1u; id < G7OGL_MAX_TEXTURES && out < n; ++id) {
        if (!c->shared->textures[id].used) {
            ogl_zero(&c->shared->textures[id], sizeof(G7OGL_TEX));
            c->shared->textures[id].used = 1u;
            c->shared->textures[id].min_filter = GL_NEAREST;
            c->shared->textures[id].mag_filter = GL_LINEAR;
            c->shared->textures[id].wrap_s = GL_REPEAT;
            c->shared->textures[id].wrap_t = GL_REPEAT;
            textures[out++] = id;
        }
    }
}
static void APIENTRY g7_glDeleteTextures(GLsizei n, const GLuint *textures) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !c->shared || !textures || n <= 0) return;
    for (GLsizei i = 0; i < n; ++i) {
        GLuint id = textures[i];
        if (id > 0u && id < G7OGL_MAX_TEXTURES) {
            ogl_free(c->shared->textures[id].rgba);
            ogl_zero(&c->shared->textures[id], sizeof(G7OGL_TEX));
            if (c->bound_tex2d == id) c->bound_tex2d = 0u;
        }
    }
}
static void APIENTRY g7_glGetPointerv(GLenum p, GLvoid **params) { (void)p; if (params) *params = NULL; }
static GLboolean APIENTRY g7_glIsTexture(GLuint id) {
    G7OGL_CTX *c = ogl_cur_ctx();
    return (c && c->shared && id > 0u && id < G7OGL_MAX_TEXTURES && c->shared->textures[id].used)
               ? GL_TRUE : GL_FALSE;
}
static void APIENTRY g7_glPrioritizeTextures(GLsizei n, const GLuint *t, const GLclampf *p) { (void)n; (void)t; (void)p; }
static void APIENTRY g7_glTexSubImage1D(GLenum t, GLint l, GLint xo, GLsizei w, GLenum f, GLenum ty, const GLvoid *p) { (void)t;(void)l;(void)xo;(void)w;(void)f;(void)ty;(void)p; }
static void APIENTRY g7_glTexSubImage2D(GLenum target, GLint level, GLint xoff, GLint yoff,
                                        GLsizei width, GLsizei height, GLenum format,
                                        GLenum type, const GLvoid *pixels) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !c->shared || target != GL_TEXTURE_2D || level != 0 || !pixels) return;
    if (c->bound_tex2d >= G7OGL_MAX_TEXTURES) return;
    G7OGL_TEX *t = &c->shared->textures[c->bound_tex2d];
    if (!t->used || !t->rgba || xoff < 0 || yoff < 0 || width <= 0 || height <= 0 ||
        (uint32_t)(xoff + width) > t->width || (uint32_t)(yoff + height) > t->height)
        return;
    ogl_upload_tex_rows(t->rgba, t->width, xoff, yoff, (uint32_t)width, (uint32_t)height,
                        format, type, c->unpack_align, (const uint8_t *)pixels);
}
static void APIENTRY g7_glPopClientAttrib(void) {}
static void APIENTRY g7_glPushClientAttrib(GLbitfield m) { (void)m; }

/* ---- GL 1.2 - 2.1 / 3.0 & WGL Extension Functions (DrvGetProcAddress) ---- */

static void APIENTRY g7_glGenBuffers(GLsizei n, GLuint *buffers) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !c->shared || !buffers || n <= 0) return;
    GLsizei out = 0;
    for (uint32_t id = 1u; id < G7OGL_MAX_BUFFERS && out < n; ++id) {
        if (!c->shared->buffers[id].used) {
            ogl_zero(&c->shared->buffers[id], sizeof(G7OGL_VBO));
            c->shared->buffers[id].used = 1u;
            buffers[out++] = id;
        }
    }
}
static void APIENTRY g7_glDeleteBuffers(GLsizei n, const GLuint *buffers) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !c->shared || !buffers || n <= 0) return;
    for (GLsizei i = 0; i < n; ++i) {
        GLuint id = buffers[i];
        if (id > 0u && id < G7OGL_MAX_BUFFERS) {
            ogl_free(c->shared->buffers[id].data);
            ogl_zero(&c->shared->buffers[id], sizeof(G7OGL_VBO));
            if (c->bound_array_buf == id) c->bound_array_buf = 0u;
            if (c->bound_elem_buf == id)  c->bound_elem_buf = 0u;
        }
    }
}
static void APIENTRY g7_glBindBuffer(GLenum target, GLuint buffer) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !c->shared || buffer >= G7OGL_MAX_BUFFERS) return;
    if (buffer > 0u) c->shared->buffers[buffer].used = 1u;
    if (target == GL_ARRAY_BUFFER)              c->bound_array_buf = buffer;
    else if (target == GL_ELEMENT_ARRAY_BUFFER) c->bound_elem_buf = buffer;
}
static void APIENTRY g7_glBufferData(GLenum target, ptrdiff_t size, const void *data, GLenum usage) {
    (void)usage;
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !c->shared || size < 0 || size > (ptrdiff_t)(64u * 1024u * 1024u)) return;
    GLuint id = (target == GL_ARRAY_BUFFER) ? c->bound_array_buf : c->bound_elem_buf;
    if (id == 0u || id >= G7OGL_MAX_BUFFERS) return;
    G7OGL_VBO *bo = &c->shared->buffers[id];
    uint8_t *nb = (uint8_t *)ogl_alloc((size_t)size);
    if (!nb) { ogl_set_err(c, GL_OUT_OF_MEMORY); return; }
    if (data && size > 0) ogl_copy(nb, data, (size_t)size);
    ogl_free(bo->data);
    bo->used = 1u; bo->data = nb; bo->size = (uint32_t)size;
}
static void APIENTRY g7_glBufferSubData(GLenum target, ptrdiff_t offset, ptrdiff_t size, const void *data) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !c->shared || !data || offset < 0 || size <= 0) return;
    GLuint id = (target == GL_ARRAY_BUFFER) ? c->bound_array_buf : c->bound_elem_buf;
    if (id == 0u || id >= G7OGL_MAX_BUFFERS) return;
    G7OGL_VBO *bo = &c->shared->buffers[id];
    if (!bo->used || !bo->data || (uint64_t)offset + (uint64_t)size > bo->size) return;
    ogl_copy(bo->data + offset, data, (size_t)size);
}
static GLboolean APIENTRY g7_glIsBuffer(GLuint id) {
    G7OGL_CTX *c = ogl_cur_ctx();
    return (c && c->shared && id > 0u && id < G7OGL_MAX_BUFFERS && c->shared->buffers[id].used)
               ? GL_TRUE : GL_FALSE;
}
static void APIENTRY g7_glActiveTexture(GLenum tex) { (void)tex; }
static void APIENTRY g7_glClientActiveTexture(GLenum tex) { (void)tex; }
static void APIENTRY g7_glMultiTexCoord2f(GLenum target, GLfloat s, GLfloat t) { (void)target; ogl_set_tc(s, t, 0.0f, 1.0f); }
static void APIENTRY g7_glBlendFuncSeparate(GLenum srgb, GLenum drgb, GLenum sa, GLenum da) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->blend_src_rgb = srgb; c->blend_dst_rgb = drgb;
    c->blend_src_a = sa;     c->blend_dst_a = da;
}
static void APIENTRY g7_glBlendEquation(GLenum mode) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->blend_eq_rgb = c->blend_eq_a = mode;
}
static void APIENTRY g7_glBlendColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c) return;
    c->blend_color[0] = r; c->blend_color[1] = g; c->blend_color[2] = b; c->blend_color[3] = a;
}
static void APIENTRY g7_glGenFramebuffers(GLsizei n, GLuint *ids) { for (GLsizei i=0;i<n&&ids;++i) ids[i]=(GLuint)(i+1); }
static void APIENTRY g7_glBindFramebuffer(GLenum t, GLuint fb) { (void)t; (void)fb; }
static void APIENTRY g7_glDeleteFramebuffers(GLsizei n, const GLuint *ids) { (void)n; (void)ids; }
static GLenum APIENTRY g7_glCheckFramebufferStatus(GLenum t) { (void)t; return GL_FRAMEBUFFER_COMPLETE; }
static GLuint APIENTRY g7_glCreateShader(GLenum t) { (void)t; return 1u; }
static void APIENTRY g7_glShaderSource(GLuint s, GLsizei c, const char *const *str, const GLint *len) { (void)s;(void)c;(void)str;(void)len; }
static void APIENTRY g7_glCompileShader(GLuint s) { (void)s; }
static void APIENTRY g7_glDeleteShader(GLuint s) { (void)s; }
static GLuint APIENTRY g7_glCreateProgram(void) { return 1u; }
static void APIENTRY g7_glAttachShader(GLuint p, GLuint s) { (void)p; (void)s; }
static void APIENTRY g7_glLinkProgram(GLuint p) { (void)p; }
static void APIENTRY g7_glUseProgram(GLuint p) { (void)p; }
static void APIENTRY g7_glDeleteProgram(GLuint p) { (void)p; }
static void APIENTRY g7_glGetShaderiv(GLuint s, GLenum p, GLint *v) { (void)s; (void)p; if (v) *v = 1; }
static void APIENTRY g7_glGetProgramiv(GLuint pr, GLenum p, GLint *v) { (void)pr; (void)p; if (v) *v = 1; }

static BOOL APIENTRY g7_wglSwapIntervalEXT(int interval) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (c) c->swap_interval = interval;
    return TRUE;
}
static int APIENTRY g7_wglGetSwapIntervalEXT(void) {
    G7OGL_CTX *c = ogl_cur_ctx();
    return c ? c->swap_interval : 1;
}
static const char *APIENTRY g7_wglGetExtensionsStringARB(HDC hdc) {
    (void)hdc;
    return "WGL_EXT_swap_control WGL_ARB_extensions_string WGL_EXT_extensions_string "
           "WGL_ARB_pixel_format WGL_ARB_create_context";
}
static const char *APIENTRY g7_wglGetExtensionsStringEXT(void) {
    return g7_wglGetExtensionsStringARB(NULL);
}

/* ============================================================================
 * 336-Entry OpenGL 1.1 Client Procedure Table (GLCLTPROCTABLE)
 * ============================================================================ */

static GLCLTPROCTABLE g_gl_proc_table = {
    OPENGL_VERSION_110_ENTRIES,
#ifndef G7OGL_HOST_TEST
    {
        .glNewList = g7_glNewList, .glEndList = g7_glEndList, .glCallList = g7_glCallList,
        .glCallLists = g7_glCallLists, .glDeleteLists = g7_glDeleteLists, .glGenLists = g7_glGenLists,
        .glListBase = g7_glListBase, .glBegin = g7_glBegin, .glBitmap = g7_glBitmap,
        .glColor3b = g7_glColor3b, .glColor3bv = g7_glColor3bv, .glColor3d = g7_glColor3d,
        .glColor3dv = g7_glColor3dv, .glColor3f = g7_glColor3f, .glColor3fv = g7_glColor3fv,
        .glColor3i = g7_glColor3i, .glColor3iv = g7_glColor3iv, .glColor3s = g7_glColor3s,
        .glColor3sv = g7_glColor3sv, .glColor3ub = g7_glColor3ub, .glColor3ubv = g7_glColor3ubv,
        .glColor3ui = g7_glColor3ui, .glColor3uiv = g7_glColor3uiv, .glColor3us = g7_glColor3us,
        .glColor3usv = g7_glColor3usv, .glColor4b = g7_glColor4b, .glColor4bv = g7_glColor4bv,
        .glColor4d = g7_glColor4d, .glColor4dv = g7_glColor4dv, .glColor4f = g7_glColor4f,
        .glColor4fv = g7_glColor4fv, .glColor4i = g7_glColor4i, .glColor4iv = g7_glColor4iv,
        .glColor4s = g7_glColor4s, .glColor4sv = g7_glColor4sv, .glColor4ub = g7_glColor4ub,
        .glColor4ubv = g7_glColor4ubv, .glColor4ui = g7_glColor4ui, .glColor4uiv = g7_glColor4uiv,
        .glColor4us = g7_glColor4us, .glColor4usv = g7_glColor4usv, .glEdgeFlag = g7_glEdgeFlag,
        .glEdgeFlagv = g7_glEdgeFlagv, .glEnd = g7_glEnd, .glIndexd = g7_glIndexd,
        .glIndexdv = g7_glIndexdv, .glIndexf = g7_glIndexf, .glIndexfv = g7_glIndexfv,
        .glIndexi = g7_glIndexi, .glIndexiv = g7_glIndexiv, .glIndexs = g7_glIndexs,
        .glIndexsv = g7_glIndexsv, .glNormal3b = g7_glNormal3b, .glNormal3bv = g7_glNormal3bv,
        .glNormal3d = g7_glNormal3d, .glNormal3dv = g7_glNormal3dv, .glNormal3f = g7_glNormal3f,
        .glNormal3fv = g7_glNormal3fv, .glNormal3i = g7_glNormal3i, .glNormal3iv = g7_glNormal3iv,
        .glNormal3s = g7_glNormal3s, .glNormal3sv = g7_glNormal3sv, .glRasterPos2d = g7_glRasterPos2d,
        .glRasterPos2dv = g7_glRasterPos2dv, .glRasterPos2f = g7_glRasterPos2f, .glRasterPos2fv = g7_glRasterPos2fv,
        .glRasterPos2i = g7_glRasterPos2i, .glRasterPos2iv = g7_glRasterPos2iv, .glRasterPos2s = g7_glRasterPos2s,
        .glRasterPos2sv = g7_glRasterPos2sv, .glRasterPos3d = g7_glRasterPos3d, .glRasterPos3dv = g7_glRasterPos3dv,
        .glRasterPos3f = g7_glRasterPos3f, .glRasterPos3fv = g7_glRasterPos3fv, .glRasterPos3i = g7_glRasterPos3i,
        .glRasterPos3iv = g7_glRasterPos3iv, .glRasterPos3s = g7_glRasterPos3s, .glRasterPos3sv = g7_glRasterPos3sv,
        .glRasterPos4d = g7_glRasterPos4d, .glRasterPos4dv = g7_glRasterPos4dv, .glRasterPos4f = g7_glRasterPos4f,
        .glRasterPos4fv = g7_glRasterPos4fv, .glRasterPos4i = g7_glRasterPos4i, .glRasterPos4iv = g7_glRasterPos4iv,
        .glRasterPos4s = g7_glRasterPos4s, .glRasterPos4sv = g7_glRasterPos4sv, .glRectd = g7_glRectd,
        .glRectdv = g7_glRectdv, .glRectf = g7_glRectf, .glRectfv = g7_glRectfv,
        .glRecti = g7_glRecti, .glRectiv = g7_glRectiv, .glRects = g7_glRects, .glRectsv = g7_glRectsv,
        .glTexCoord1d = g7_glTexCoord1d, .glTexCoord1dv = g7_glTexCoord1dv, .glTexCoord1f = g7_glTexCoord1f,
        .glTexCoord1fv = g7_glTexCoord1fv, .glTexCoord1i = g7_glTexCoord1i, .glTexCoord1iv = g7_glTexCoord1iv,
        .glTexCoord1s = g7_glTexCoord1s, .glTexCoord1sv = g7_glTexCoord1sv, .glTexCoord2d = g7_glTexCoord2d,
        .glTexCoord2dv = g7_glTexCoord2dv, .glTexCoord2f = g7_glTexCoord2f, .glTexCoord2fv = g7_glTexCoord2fv,
        .glTexCoord2i = g7_glTexCoord2i, .glTexCoord2iv = g7_glTexCoord2iv, .glTexCoord2s = g7_glTexCoord2s,
        .glTexCoord2sv = g7_glTexCoord2sv, .glTexCoord3d = g7_glTexCoord3d, .glTexCoord3dv = g7_glTexCoord3dv,
        .glTexCoord3f = g7_glTexCoord3f, .glTexCoord3fv = g7_glTexCoord3fv, .glTexCoord3i = g7_glTexCoord3i,
        .glTexCoord3iv = g7_glTexCoord3iv, .glTexCoord3s = g7_glTexCoord3s, .glTexCoord3sv = g7_glTexCoord3sv,
        .glTexCoord4d = g7_glTexCoord4d, .glTexCoord4dv = g7_glTexCoord4dv, .glTexCoord4f = g7_glTexCoord4f,
        .glTexCoord4fv = g7_glTexCoord4fv, .glTexCoord4i = g7_glTexCoord4i, .glTexCoord4iv = g7_glTexCoord4iv,
        .glTexCoord4s = g7_glTexCoord4s, .glTexCoord4sv = g7_glTexCoord4sv, .glVertex2d = g7_glVertex2d,
        .glVertex2dv = g7_glVertex2dv, .glVertex2f = g7_glVertex2f, .glVertex2fv = g7_glVertex2fv,
        .glVertex2i = g7_glVertex2i, .glVertex2iv = g7_glVertex2iv, .glVertex2s = g7_glVertex2s,
        .glVertex2sv = g7_glVertex2sv, .glVertex3d = g7_glVertex3d, .glVertex3dv = g7_glVertex3dv,
        .glVertex3f = g7_glVertex3f, .glVertex3fv = g7_glVertex3fv, .glVertex3i = g7_glVertex3i,
        .glVertex3iv = g7_glVertex3iv, .glVertex3s = g7_glVertex3s, .glVertex3sv = g7_glVertex3sv,
        .glVertex4d = g7_glVertex4d, .glVertex4dv = g7_glVertex4dv, .glVertex4f = g7_glVertex4f,
        .glVertex4fv = g7_glVertex4fv, .glVertex4i = g7_glVertex4i, .glVertex4iv = g7_glVertex4iv,
        .glVertex4s = g7_glVertex4s, .glVertex4sv = g7_glVertex4sv, .glClipPlane = g7_glClipPlane,
        .glColorMaterial = g7_glColorMaterial, .glCullFace = g7_glCullFace, .glFogf = g7_glFogf,
        .glFogfv = g7_glFogfv, .glFogi = g7_glFogi, .glFogiv = g7_glFogiv,
        .glFrontFace = g7_glFrontFace, .glHint = g7_glHint, .glLightf = g7_glLightf,
        .glLightfv = g7_glLightfv, .glLighti = g7_glLighti, .glLightiv = g7_glLightiv,
        .glLightModelf = g7_glLightModelf, .glLightModelfv = g7_glLightModelfv,
        .glLightModeli = g7_glLightModeli, .glLightModeliv = g7_glLightModeliv,
        .glLineStipple = g7_glLineStipple, .glLineWidth = g7_glLineWidth, .glMaterialf = g7_glMaterialf,
        .glMaterialfv = g7_glMaterialfv, .glMateriali = g7_glMateriali, .glMaterialiv = g7_glMaterialiv,
        .glPointSize = g7_glPointSize, .glPolygonMode = g7_glPolygonMode,
        .glPolygonStipple = g7_glPolygonStipple, .glScissor = g7_glScissor,
        .glShadeModel = g7_glShadeModel, .glTexParameterf = g7_glTexParameterf,
        .glTexParameterfv = g7_glTexParameterfv, .glTexParameteri = g7_glTexParameteri,
        .glTexParameteriv = g7_glTexParameteriv, .glTexImage1D = g7_glTexImage1D,
        .glTexImage2D = g7_glTexImage2D, .glTexEnvf = g7_glTexEnvf, .glTexEnvfv = g7_glTexEnvfv,
        .glTexEnvi = g7_glTexEnvi, .glTexEnviv = g7_glTexEnviv, .glTexGend = g7_glTexGend,
        .glTexGendv = g7_glTexGendv, .glTexGenf = g7_glTexGenf, .glTexGenfv = g7_glTexGenfv,
        .glTexGeni = g7_glTexGeni, .glTexGeniv = g7_glTexGeniv, .glFeedbackBuffer = g7_glFeedbackBuffer,
        .glSelectBuffer = g7_glSelectBuffer, .glRenderMode = g7_glRenderMode, .glInitNames = g7_glInitNames,
        .glLoadName = g7_glLoadName, .glPassThrough = g7_glPassThrough, .glPopName = g7_glPopName,
        .glPushName = g7_glPushName, .glDrawBuffer = g7_glDrawBuffer, .glClear = g7_glClear,
        .glClearAccum = g7_glClearAccum, .glClearIndex = g7_glClearIndex, .glClearColor = g7_glClearColor,
        .glClearStencil = g7_glClearStencil, .glClearDepth = g7_glClearDepth,
        .glStencilMask = g7_glStencilMask, .glColorMask = g7_glColorMask, .glDepthMask = g7_glDepthMask,
        .glIndexMask = g7_glIndexMask, .glAccum = g7_glAccum, .glDisable = g7_glDisable,
        .glEnable = g7_glEnable, .glFinish = g7_glFinish, .glFlush = g7_glFlush,
        .glPopAttrib = g7_glPopAttrib, .glPushAttrib = g7_glPushAttrib, .glMap1d = g7_glMap1d,
        .glMap1f = g7_glMap1f, .glMap2d = g7_glMap2d, .glMap2f = g7_glMap2f,
        .glMapGrid1d = g7_glMapGrid1d, .glMapGrid1f = g7_glMapGrid1f, .glMapGrid2d = g7_glMapGrid2d,
        .glMapGrid2f = g7_glMapGrid2f, .glEvalCoord1d = g7_glEvalCoord1d, .glEvalCoord1dv = g7_glEvalCoord1dv,
        .glEvalCoord1f = g7_glEvalCoord1f, .glEvalCoord1fv = g7_glEvalCoord1fv,
        .glEvalCoord2d = g7_glEvalCoord2d, .glEvalCoord2dv = g7_glEvalCoord2dv,
        .glEvalCoord2f = g7_glEvalCoord2f, .glEvalCoord2fv = g7_glEvalCoord2fv,
        .glEvalMesh1 = g7_glEvalMesh1, .glEvalPoint1 = g7_glEvalPoint1, .glEvalMesh2 = g7_glEvalMesh2,
        .glEvalPoint2 = g7_glEvalPoint2, .glAlphaFunc = g7_glAlphaFunc, .glBlendFunc = g7_glBlendFunc,
        .glLogicOp = g7_glLogicOp, .glStencilFunc = g7_glStencilFunc, .glStencilOp = g7_glStencilOp,
        .glDepthFunc = g7_glDepthFunc, .glPixelZoom = g7_glPixelZoom, .glPixelTransferf = g7_glPixelTransferf,
        .glPixelTransferi = g7_glPixelTransferi, .glPixelStoref = g7_glPixelStoref,
        .glPixelStorei = g7_glPixelStorei, .glPixelMapfv = g7_glPixelMapfv,
        .glPixelMapuiv = g7_glPixelMapuiv, .glPixelMapusv = g7_glPixelMapusv,
        .glReadBuffer = g7_glReadBuffer, .glCopyPixels = g7_glCopyPixels, .glReadPixels = g7_glReadPixels,
        .glDrawPixels = g7_glDrawPixels, .glGetBooleanv = g7_glGetBooleanv,
        .glGetClipPlane = g7_glGetClipPlane, .glGetDoublev = g7_glGetDoublev, .glGetError = g7_glGetError,
        .glGetFloatv = g7_glGetFloatv, .glGetIntegerv = g7_glGetIntegerv, .glGetLightfv = g7_glGetLightfv,
        .glGetLightiv = g7_glGetLightiv, .glGetMapdv = g7_glGetMapdv, .glGetMapfv = g7_glGetMapfv,
        .glGetMapiv = g7_glGetMapiv, .glGetMaterialfv = g7_glGetMaterialfv,
        .glGetMaterialiv = g7_glGetMaterialiv, .glGetPixelMapfv = g7_glGetPixelMapfv,
        .glGetPixelMapuiv = g7_glGetPixelMapuiv, .glGetPixelMapusv = g7_glGetPixelMapusv,
        .glGetPolygonStipple = g7_glGetPolygonStipple, .glGetString = g7_glGetString,
        .glGetTexEnvfv = g7_glGetTexEnvfv, .glGetTexEnviv = g7_glGetTexEnviv,
        .glGetTexGendv = g7_glGetTexGendv, .glGetTexGenfv = g7_glGetTexGenfv,
        .glGetTexGeniv = g7_glGetTexGeniv, .glGetTexImage = g7_glGetTexImage,
        .glGetTexParameterfv = g7_glGetTexParameterfv, .glGetTexParameteriv = g7_glGetTexParameteriv,
        .glGetTexLevelParameterfv = g7_glGetTexLevelParameterfv,
        .glGetTexLevelParameteriv = g7_glGetTexLevelParameteriv, .glIsEnabled = g7_glIsEnabled,
        .glIsList = g7_glIsList, .glDepthRange = g7_glDepthRange, .glFrustum = g7_glFrustum,
        .glLoadIdentity = g7_glLoadIdentity, .glLoadMatrixf = g7_glLoadMatrixf,
        .glLoadMatrixd = g7_glLoadMatrixd, .glMatrixMode = g7_glMatrixMode,
        .glMultMatrixf = g7_glMultMatrixf, .glMultMatrixd = g7_glMultMatrixd,
        .glOrtho = g7_glOrtho, .glPopMatrix = g7_glPopMatrix, .glPushMatrix = g7_glPushMatrix,
        .glRotated = g7_glRotated, .glRotatef = g7_glRotatef, .glScaled = g7_glScaled,
        .glScalef = g7_glScalef, .glTranslated = g7_glTranslated, .glTranslatef = g7_glTranslatef,
        .glViewport = g7_glViewport,
        /* OpenGL 1.1 additions (30 entries) */
        .glArrayElement = g7_glArrayElement, .glBindTexture = g7_glBindTexture,
        .glColorPointer = g7_glColorPointer, .glDisableClientState = g7_glDisableClientState,
        .glDrawArrays = g7_glDrawArrays, .glDrawElements = g7_glDrawElements,
        .glEdgeFlagPointer = g7_glEdgeFlagPointer, .glEnableClientState = g7_glEnableClientState,
        .glIndexPointer = g7_glIndexPointer, .glIndexub = g7_glIndexub, .glIndexubv = g7_glIndexubv,
        .glInterleavedArrays = g7_glInterleavedArrays, .glNormalPointer = g7_glNormalPointer,
        .glPolygonOffset = g7_glPolygonOffset, .glTexCoordPointer = g7_glTexCoordPointer,
        .glVertexPointer = g7_glVertexPointer, .glAreTexturesResident = g7_glAreTexturesResident,
        .glCopyTexImage1D = g7_glCopyTexImage1D, .glCopyTexImage2D = g7_glCopyTexImage2D,
        .glCopyTexSubImage1D = g7_glCopyTexSubImage1D, .glCopyTexSubImage2D = g7_glCopyTexSubImage2D,
        .glDeleteTextures = g7_glDeleteTextures, .glGenTextures = g7_glGenTextures,
        .glGetPointerv = g7_glGetPointerv, .glIsTexture = g7_glIsTexture,
        .glPrioritizeTextures = g7_glPrioritizeTextures, .glTexSubImage1D = g7_glTexSubImage1D,
        .glTexSubImage2D = g7_glTexSubImage2D, .glPopClientAttrib = g7_glPopClientAttrib,
        .glPushClientAttrib = g7_glPushClientAttrib
    }
#else
    { {
        (PROC)g7_glNewList, (PROC)g7_glEndList, (PROC)g7_glCallList, (PROC)g7_glCallLists,
        (PROC)g7_glDeleteLists, (PROC)g7_glGenLists, (PROC)g7_glListBase, (PROC)g7_glBegin,
        (PROC)g7_glBitmap, (PROC)g7_glColor3b, (PROC)g7_glColor3bv, (PROC)g7_glColor3d,
        (PROC)g7_glColor3dv, (PROC)g7_glColor3f, (PROC)g7_glColor3fv, (PROC)g7_glColor3i,
        (PROC)g7_glColor3iv, (PROC)g7_glColor3s, (PROC)g7_glColor3sv, (PROC)g7_glColor3ub,
        (PROC)g7_glColor3ubv, (PROC)g7_glColor3ui, (PROC)g7_glColor3uiv, (PROC)g7_glColor3us,
        (PROC)g7_glColor3usv, (PROC)g7_glColor4b, (PROC)g7_glColor4bv, (PROC)g7_glColor4d,
        (PROC)g7_glColor4dv, (PROC)g7_glColor4f, (PROC)g7_glColor4fv, (PROC)g7_glColor4i,
        (PROC)g7_glColor4iv, (PROC)g7_glColor4s, (PROC)g7_glColor4sv, (PROC)g7_glColor4ub,
        (PROC)g7_glColor4ubv, (PROC)g7_glColor4ui, (PROC)g7_glColor4uiv, (PROC)g7_glColor4us,
        (PROC)g7_glColor4usv, (PROC)g7_glEdgeFlag, (PROC)g7_glEdgeFlagv, (PROC)g7_glEnd,
        (PROC)g7_glIndexd, (PROC)g7_glIndexdv, (PROC)g7_glIndexf, (PROC)g7_glIndexfv,
        (PROC)g7_glIndexi, (PROC)g7_glIndexiv, (PROC)g7_glIndexs, (PROC)g7_glIndexsv,
        (PROC)g7_glNormal3b, (PROC)g7_glNormal3bv, (PROC)g7_glNormal3d, (PROC)g7_glNormal3dv,
        (PROC)g7_glNormal3f, (PROC)g7_glNormal3fv, (PROC)g7_glNormal3i, (PROC)g7_glNormal3iv,
        (PROC)g7_glNormal3s, (PROC)g7_glNormal3sv, (PROC)g7_glRasterPos2d, (PROC)g7_glRasterPos2dv,
        (PROC)g7_glRasterPos2f, (PROC)g7_glRasterPos2fv, (PROC)g7_glRasterPos2i, (PROC)g7_glRasterPos2iv,
        (PROC)g7_glRasterPos2s, (PROC)g7_glRasterPos2sv, (PROC)g7_glRasterPos3d, (PROC)g7_glRasterPos3dv,
        (PROC)g7_glRasterPos3f, (PROC)g7_glRasterPos3fv, (PROC)g7_glRasterPos3i, (PROC)g7_glRasterPos3iv,
        (PROC)g7_glRasterPos3s, (PROC)g7_glRasterPos3sv, (PROC)g7_glRasterPos4d, (PROC)g7_glRasterPos4dv,
        (PROC)g7_glRasterPos4f, (PROC)g7_glRasterPos4fv, (PROC)g7_glRasterPos4i, (PROC)g7_glRasterPos4iv,
        (PROC)g7_glRasterPos4s, (PROC)g7_glRasterPos4sv, (PROC)g7_glRectd, (PROC)g7_glRectdv,
        (PROC)g7_glRectf, (PROC)g7_glRectfv, (PROC)g7_glRecti, (PROC)g7_glRectiv,
        (PROC)g7_glRects, (PROC)g7_glRectsv, (PROC)g7_glTexCoord1d, (PROC)g7_glTexCoord1dv,
        (PROC)g7_glTexCoord1f, (PROC)g7_glTexCoord1fv, (PROC)g7_glTexCoord1i, (PROC)g7_glTexCoord1iv,
        (PROC)g7_glTexCoord1s, (PROC)g7_glTexCoord1sv, (PROC)g7_glTexCoord2d, (PROC)g7_glTexCoord2dv,
        (PROC)g7_glTexCoord2f, (PROC)g7_glTexCoord2fv, (PROC)g7_glTexCoord2i, (PROC)g7_glTexCoord2iv,
        (PROC)g7_glTexCoord2s, (PROC)g7_glTexCoord2sv, (PROC)g7_glTexCoord3d, (PROC)g7_glTexCoord3dv,
        (PROC)g7_glTexCoord3f, (PROC)g7_glTexCoord3fv, (PROC)g7_glTexCoord3i, (PROC)g7_glTexCoord3iv,
        (PROC)g7_glTexCoord3s, (PROC)g7_glTexCoord3sv, (PROC)g7_glTexCoord4d, (PROC)g7_glTexCoord4dv,
        (PROC)g7_glTexCoord4f, (PROC)g7_glTexCoord4fv, (PROC)g7_glTexCoord4i, (PROC)g7_glTexCoord4iv,
        (PROC)g7_glTexCoord4s, (PROC)g7_glTexCoord4sv, (PROC)g7_glVertex2d, (PROC)g7_glVertex2dv,
        (PROC)g7_glVertex2f, (PROC)g7_glVertex2fv, (PROC)g7_glVertex2i, (PROC)g7_glVertex2iv,
        (PROC)g7_glVertex2s, (PROC)g7_glVertex2sv, (PROC)g7_glVertex3d, (PROC)g7_glVertex3dv,
        (PROC)g7_glVertex3f, (PROC)g7_glVertex3fv, (PROC)g7_glVertex3i, (PROC)g7_glVertex3iv,
        (PROC)g7_glVertex3s, (PROC)g7_glVertex3sv, (PROC)g7_glVertex4d, (PROC)g7_glVertex4dv,
        (PROC)g7_glVertex4f, (PROC)g7_glVertex4fv, (PROC)g7_glVertex4i, (PROC)g7_glVertex4iv,
        (PROC)g7_glVertex4s, (PROC)g7_glVertex4sv, (PROC)g7_glClipPlane, (PROC)g7_glColorMaterial,
        (PROC)g7_glCullFace, (PROC)g7_glFogf, (PROC)g7_glFogfv, (PROC)g7_glFogi,
        (PROC)g7_glFogiv, (PROC)g7_glFrontFace, (PROC)g7_glHint, (PROC)g7_glLightf,
        (PROC)g7_glLightfv, (PROC)g7_glLighti, (PROC)g7_glLightiv, (PROC)g7_glLightModelf,
        (PROC)g7_glLightModelfv, (PROC)g7_glLightModeli, (PROC)g7_glLightModeliv, (PROC)g7_glLineStipple,
        (PROC)g7_glLineWidth, (PROC)g7_glMaterialf, (PROC)g7_glMaterialfv, (PROC)g7_glMateriali,
        (PROC)g7_glMaterialiv, (PROC)g7_glPointSize, (PROC)g7_glPolygonMode, (PROC)g7_glPolygonStipple,
        (PROC)g7_glScissor, (PROC)g7_glShadeModel, (PROC)g7_glTexParameterf, (PROC)g7_glTexParameterfv,
        (PROC)g7_glTexParameteri, (PROC)g7_glTexParameteriv, (PROC)g7_glTexImage1D, (PROC)g7_glTexImage2D,
        (PROC)g7_glTexEnvf, (PROC)g7_glTexEnvfv, (PROC)g7_glTexEnvi, (PROC)g7_glTexEnviv,
        (PROC)g7_glTexGend, (PROC)g7_glTexGendv, (PROC)g7_glTexGenf, (PROC)g7_glTexGenfv,
        (PROC)g7_glTexGeni, (PROC)g7_glTexGeniv, (PROC)g7_glFeedbackBuffer, (PROC)g7_glSelectBuffer,
        (PROC)g7_glRenderMode, (PROC)g7_glInitNames, (PROC)g7_glLoadName, (PROC)g7_glPassThrough,
        (PROC)g7_glPopName, (PROC)g7_glPushName, (PROC)g7_glDrawBuffer, (PROC)g7_glClear,
        (PROC)g7_glClearAccum, (PROC)g7_glClearIndex, (PROC)g7_glClearColor, (PROC)g7_glClearStencil,
        (PROC)g7_glClearDepth, (PROC)g7_glStencilMask, (PROC)g7_glColorMask, (PROC)g7_glDepthMask,
        (PROC)g7_glIndexMask, (PROC)g7_glAccum, (PROC)g7_glDisable, (PROC)g7_glEnable,
        (PROC)g7_glFinish, (PROC)g7_glFlush, (PROC)g7_glPopAttrib, (PROC)g7_glPushAttrib,
        (PROC)g7_glMap1d, (PROC)g7_glMap1f, (PROC)g7_glMap2d, (PROC)g7_glMap2f,
        (PROC)g7_glMapGrid1d, (PROC)g7_glMapGrid1f, (PROC)g7_glMapGrid2d, (PROC)g7_glMapGrid2f,
        (PROC)g7_glEvalCoord1d, (PROC)g7_glEvalCoord1dv, (PROC)g7_glEvalCoord1f, (PROC)g7_glEvalCoord1fv,
        (PROC)g7_glEvalCoord2d, (PROC)g7_glEvalCoord2dv, (PROC)g7_glEvalCoord2f, (PROC)g7_glEvalCoord2fv,
        (PROC)g7_glEvalMesh1, (PROC)g7_glEvalPoint1, (PROC)g7_glEvalMesh2, (PROC)g7_glEvalPoint2,
        (PROC)g7_glAlphaFunc, (PROC)g7_glBlendFunc, (PROC)g7_glLogicOp, (PROC)g7_glStencilFunc,
        (PROC)g7_glStencilOp, (PROC)g7_glDepthFunc, (PROC)g7_glPixelZoom, (PROC)g7_glPixelTransferf,
        (PROC)g7_glPixelTransferi, (PROC)g7_glPixelStoref, (PROC)g7_glPixelStorei, (PROC)g7_glPixelMapfv,
        (PROC)g7_glPixelMapuiv, (PROC)g7_glPixelMapusv, (PROC)g7_glReadBuffer, (PROC)g7_glCopyPixels,
        (PROC)g7_glReadPixels, (PROC)g7_glDrawPixels, (PROC)g7_glGetBooleanv, (PROC)g7_glGetClipPlane,
        (PROC)g7_glGetDoublev, (PROC)g7_glGetError, (PROC)g7_glGetFloatv, (PROC)g7_glGetIntegerv,
        (PROC)g7_glGetLightfv, (PROC)g7_glGetLightiv, (PROC)g7_glGetMapdv, (PROC)g7_glGetMapfv,
        (PROC)g7_glGetMapiv, (PROC)g7_glGetMaterialfv, (PROC)g7_glGetMaterialiv, (PROC)g7_glGetPixelMapfv,
        (PROC)g7_glGetPixelMapuiv, (PROC)g7_glGetPixelMapusv, (PROC)g7_glGetPolygonStipple, (PROC)g7_glGetString,
        (PROC)g7_glGetTexEnvfv, (PROC)g7_glGetTexEnviv, (PROC)g7_glGetTexGendv, (PROC)g7_glGetTexGenfv,
        (PROC)g7_glGetTexGeniv, (PROC)g7_glGetTexImage, (PROC)g7_glGetTexParameterfv, (PROC)g7_glGetTexParameteriv,
        (PROC)g7_glGetTexLevelParameterfv, (PROC)g7_glGetTexLevelParameteriv, (PROC)g7_glIsEnabled, (PROC)g7_glIsList,
        (PROC)g7_glDepthRange, (PROC)g7_glFrustum, (PROC)g7_glLoadIdentity, (PROC)g7_glLoadMatrixf,
        (PROC)g7_glLoadMatrixd, (PROC)g7_glMatrixMode, (PROC)g7_glMultMatrixf, (PROC)g7_glMultMatrixd,
        (PROC)g7_glOrtho, (PROC)g7_glPopMatrix, (PROC)g7_glPushMatrix, (PROC)g7_glRotated,
        (PROC)g7_glRotatef, (PROC)g7_glScaled, (PROC)g7_glScalef, (PROC)g7_glTranslated,
        (PROC)g7_glTranslatef, (PROC)g7_glViewport,
        (PROC)g7_glArrayElement, (PROC)g7_glBindTexture, (PROC)g7_glColorPointer, (PROC)g7_glDisableClientState,
        (PROC)g7_glDrawArrays, (PROC)g7_glDrawElements, (PROC)g7_glEdgeFlagPointer, (PROC)g7_glEnableClientState,
        (PROC)g7_glIndexPointer, (PROC)g7_glIndexub, (PROC)g7_glIndexubv, (PROC)g7_glInterleavedArrays,
        (PROC)g7_glNormalPointer, (PROC)g7_glPolygonOffset, (PROC)g7_glTexCoordPointer, (PROC)g7_glVertexPointer,
        (PROC)g7_glAreTexturesResident, (PROC)g7_glCopyTexImage1D, (PROC)g7_glCopyTexImage2D, (PROC)g7_glCopyTexSubImage1D,
        (PROC)g7_glCopyTexSubImage2D, (PROC)g7_glDeleteTextures, (PROC)g7_glGenTextures, (PROC)g7_glGetPointerv,
        (PROC)g7_glIsTexture, (PROC)g7_glPrioritizeTextures, (PROC)g7_glTexSubImage1D, (PROC)g7_glTexSubImage2D,
        (PROC)g7_glPopClientAttrib, (PROC)g7_glPushClientAttrib
    } }
#endif
};

/* ============================================================================
 * Windows OpenGL ICD Exported Entry Points (Drv*)
 * ============================================================================ */

static void ogl_release_shared(G7OGL_SHARED *sh) {
    if (!sh) return;
    if (sh->ref_count > 1u) {
        sh->ref_count--;
        return;
    }
    for (uint32_t i = 0u; i < G7OGL_MAX_TEXTURES; ++i)
        ogl_free(sh->textures[i].rgba);
    for (uint32_t i = 0u; i < G7OGL_MAX_BUFFERS; ++i)
        ogl_free(sh->buffers[i].data);
    ogl_free(sh);
}

static uint32_t ogl_probe_render3d(HDC hdc) {
#ifndef G7OGL_HOST_TEST
    g7_ensure_win32();
    if (!hdc || !g7_win32.pfnOpenAdapterFromHdc || !g7_win32.pfnEscape || !g7_win32.pfnCloseAdapter)
        return 0u;
    D3DKMT_OPENADAPTERFROMHDC oa;
    ogl_zero(&oa, sizeof(oa));
    oa.hDc = hdc;
    if (!NT_SUCCESS(g7_win32.pfnOpenAdapterFromHdc(&oa)))
        return 0u;

    G7_2D_SYNC_ESCAPE esc;
    ogl_zero(&esc, sizeof(esc));
    esc.magic = G7_2D_SYNC_MAGIC;
    esc.op = G7_2D_ESC_QUERY_CAPS;

    D3DKMT_ESCAPE ke;
    ogl_zero(&ke, sizeof(ke));
    ke.hAdapter = oa.hAdapter;
    ke.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    ke.pPrivateDriverData = &esc;
    ke.PrivateDriverDataSize = sizeof(esc);
    uint32_t caps = 0u;
    if (NT_SUCCESS(g7_win32.pfnEscape(&ke)))
        caps = esc.caps_out;

    D3DKMT_CLOSEADAPTER ca;
    ca.hAdapter = oa.hAdapter;
    (void)g7_win32.pfnCloseAdapter(&ca);
    return caps;
#else
    (void)hdc;
    return 0u;
#endif
}

G7OGL_EXPORT BOOL APIENTRY DrvValidateVersion(ULONG ulVersion) {
    return (ulVersion >= 1u) ? TRUE : FALSE;
}

G7OGL_EXPORT LONG APIENTRY DrvDescribePixelFormat(HDC hdc, LONG iPixelFormat,
                                                  ULONG cjpfd, PIXELFORMATDESCRIPTOR *ppfd) {
    (void)hdc;
    if (!ppfd)
        return G7OGL_NUM_PIXEL_FORMATS;
    if (iPixelFormat < 1 || iPixelFormat > G7OGL_NUM_PIXEL_FORMATS ||
        cjpfd < sizeof(PIXELFORMATDESCRIPTOR))
        return 0;

    ogl_zero(ppfd, sizeof(*ppfd));
    ppfd->nSize      = (WORD)sizeof(PIXELFORMATDESCRIPTOR);
    ppfd->nVersion   = 1u;
    ppfd->dwFlags    = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_SWAP_COPY;
    if (iPixelFormat == 1 || iPixelFormat == 2)
        ppfd->dwFlags |= PFD_DOUBLEBUFFER;
    ppfd->iPixelType = PFD_TYPE_RGBA;
    ppfd->cColorBits = 32u;
    ppfd->cRedBits   = 8u; ppfd->cRedShift   = 16u;
    ppfd->cGreenBits = 8u; ppfd->cGreenShift = 8u;
    ppfd->cBlueBits  = 8u; ppfd->cBlueShift  = 0u;
    ppfd->cAlphaBits = 8u; ppfd->cAlphaShift = 24u;
    ppfd->cDepthBits = (iPixelFormat == 1 || iPixelFormat == 3) ? 24u : 16u;
    ppfd->cStencilBits = (iPixelFormat == 1 || iPixelFormat == 3) ? 8u : 0u;
    ppfd->iLayerType = PFD_MAIN_PLANE;
    return G7OGL_NUM_PIXEL_FORMATS;
}

G7OGL_EXPORT BOOL APIENTRY DrvSetPixelFormat(HDC hdc, LONG iPixelFormat) {
    if (iPixelFormat < 1 || iPixelFormat > G7OGL_NUM_PIXEL_FORMATS)
        return FALSE;
    HWND hwnd = NULL;
#ifndef G7OGL_HOST_TEST
    g7_ensure_win32();
    if (hdc && g7_win32.pfnWindowFromDC)
        hwnd = g7_win32.pfnWindowFromDC(hdc);
#endif
    ogl_lock();
    uint32_t free_i = G7OGL_MAX_PF_BINDINGS;
    for (uint32_t i = 0u; i < G7OGL_MAX_PF_BINDINGS; ++i) {
        if ((hwnd && g_pf_binds[i].hwnd == hwnd) || (!hwnd && g_pf_binds[i].hdc == hdc)) {
            g_pf_binds[i].pf = (int)iPixelFormat;
            ogl_unlock();
            return TRUE;
        }
        if (free_i == G7OGL_MAX_PF_BINDINGS && g_pf_binds[i].pf == 0)
            free_i = i;
    }
    if (free_i < G7OGL_MAX_PF_BINDINGS) {
        g_pf_binds[free_i].hwnd = hwnd;
        g_pf_binds[free_i].hdc  = hdc;
        g_pf_binds[free_i].pf   = (int)iPixelFormat;
    }
    ogl_unlock();
    return TRUE;
}

G7OGL_EXPORT DHGLRC APIENTRY DrvCreateLayerContext(HDC hdc, int iLayerPlane) {
    if (iLayerPlane != 0)
        return 0u;

    G7OGL_CTX *c = (G7OGL_CTX *)ogl_alloc(sizeof(G7OGL_CTX));
    G7OGL_SHARED *sh = (G7OGL_SHARED *)ogl_alloc(sizeof(G7OGL_SHARED));
    if (!c || !sh) {
        ogl_free(c); ogl_free(sh);
        return 0u;
    }
    sh->ref_count = 1u;
    c->magic = G7OGL_CTX_MAGIC;
    c->hdc = hdc;
#ifndef G7OGL_HOST_TEST
    g7_ensure_win32();
    if (hdc && g7_win32.pfnWindowFromDC)
        c->hwnd = g7_win32.pfnWindowFromDC(hdc);
#endif
    c->shared = sh;
    c->pixel_format = 1;
    c->swap_interval = 1;
    c->render3d_caps = ogl_probe_render3d(hdc);

    /* Default GL 1.1 / 2.1 state */
    c->depth_mask = 1u;
    c->depth_func = GL_LESS;
    c->blend_src_rgb = c->blend_src_a = GL_ONE;
    c->blend_dst_rgb = c->blend_dst_a = GL_ZERO;
    c->blend_eq_rgb = c->blend_eq_a = GL_FUNC_ADD;
    c->alpha_func = GL_ALWAYS;
    c->cull_mode = GL_BACK;
    c->front_face = GL_CCW;
    c->color_mask[0] = c->color_mask[1] = c->color_mask[2] = c->color_mask[3] = 1u;
    c->depth_near = 0.0f; c->depth_far = 1.0f;
    c->clear_depth = 1.0f;
    c->matrix_mode = GL_MODELVIEW;
    mat_ident(c->mv_stack[0]);
    mat_ident(c->proj_stack[0]);
    mat_ident(c->tex_stack[0]);
    c->cur_color[0] = c->cur_color[1] = c->cur_color[2] = c->cur_color[3] = 1.0f;
    c->cur_tex[3] = 1.0f;
    c->cur_norm[2] = 1.0f;
    c->tex_env_mode = GL_MODULATE;
    c->unpack_align = 4;
    c->pack_align = 4;
    c->light_model_ambient[0] = c->light_model_ambient[1] = c->light_model_ambient[2] = 0.2f;
    c->light_model_ambient[3] = 1.0f;
    c->mat_ambient[0] = c->mat_ambient[1] = c->mat_ambient[2] = 0.2f; c->mat_ambient[3] = 1.0f;
    c->mat_diffuse[0] = c->mat_diffuse[1] = c->mat_diffuse[2] = 0.8f; c->mat_diffuse[3] = 1.0f;
    c->lights[0].diffuse[0] = c->lights[0].diffuse[1] = c->lights[0].diffuse[2] = c->lights[0].diffuse[3] = 1.0f;
    c->lights[0].position[2] = 1.0f;

    uint32_t w, h;
    ogl_query_dc_size(hdc, &w, &h);
    if (!ogl_resize_fb(c, w, h)) {
        ogl_release_shared(sh);
        ogl_free(c);
        return 0u;
    }
    c->vp_x = 0; c->vp_y = 0; c->vp_w = (int32_t)w; c->vp_h = (int32_t)h;
    c->sc_x = 0; c->sc_y = 0; c->sc_w = (int32_t)w; c->sc_h = (int32_t)h;

    ogl_lock();
    DHGLRC handle = 0u;
    for (uint32_t i = 0u; i < G7OGL_MAX_CONTEXTS; ++i) {
        if (g_ctx_table[i] == NULL) {
            g_ctx_table[i] = c;
            handle = (DHGLRC)(i + 1u);
            c->handle = handle;
            break;
        }
    }
    ogl_unlock();
    if (handle == 0u) {
        ogl_free(c->color_rgba); ogl_free(c->depth_buf);
        ogl_free(c->stencil_buf); ogl_free(c->present_bgra);
        ogl_release_shared(sh);
        ogl_free(c);
        return 0u;
    }
    return handle;
}

G7OGL_EXPORT DHGLRC APIENTRY DrvCreateContext(HDC hdc) {
    return DrvCreateLayerContext(hdc, 0);
}

G7OGL_EXPORT BOOL APIENTRY DrvDeleteContext(DHGLRC dhglrc) {
    ogl_lock();
    G7OGL_CTX *c = ogl_lookup_handle(dhglrc);
    if (!c) { ogl_unlock(); return FALSE; }
    g_ctx_table[dhglrc - 1u] = NULL;
    ogl_unlock();

    if (ogl_cur_ctx() == c)
        ogl_set_cur_ctx(NULL);

    ogl_free(c->color_rgba);
    ogl_free(c->depth_buf);
    ogl_free(c->stencil_buf);
    ogl_free(c->present_bgra);
    ogl_free(c->imm_verts);
    ogl_release_shared(c->shared);
    c->magic = 0u;
    ogl_free(c);
    return TRUE;
}

G7OGL_EXPORT PGLCLTPROCTABLE APIENTRY DrvSetContext(HDC hdc, DHGLRC dhglrc,
                                                    PFN_SETPROCTABLE pfnSetProcTable) {
    if (dhglrc == 0u) {
        ogl_set_cur_ctx(NULL);
        return NULL;
    }
    ogl_lock();
    G7OGL_CTX *c = ogl_lookup_handle(dhglrc);
    ogl_unlock();
    if (!c)
        return NULL;

    c->hdc = hdc;
#ifndef G7OGL_HOST_TEST
    g7_ensure_win32();
    if (hdc && g7_win32.pfnWindowFromDC) {
        c->hwnd = g7_win32.pfnWindowFromDC(hdc);
        uint32_t w, h;
        ogl_query_dc_size(hdc, &w, &h);
        if (w != c->fb_w || h != c->fb_h)
            (void)ogl_resize_fb(c, w, h);
    }
#endif
    ogl_set_cur_ctx(c);
    if (pfnSetProcTable)
        pfnSetProcTable(&g_gl_proc_table);
    return &g_gl_proc_table;
}

G7OGL_EXPORT BOOL APIENTRY DrvReleaseContext(DHGLRC dhglrc) {
    G7OGL_CTX *cur = ogl_cur_ctx();
    if (!cur || (dhglrc != 0u && cur->handle != dhglrc))
        return TRUE;
    ogl_set_cur_ctx(NULL);
    return TRUE;
}

G7OGL_EXPORT BOOL APIENTRY DrvSwapBuffers(HDC hdc) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (!c || !c->color_rgba || !c->present_bgra)
        return TRUE;

    /* Convert OpenGL RGBA8 backing buffer into 32bpp BGRA8 (still bottom-up!). */
    uint64_t npix = (uint64_t)c->fb_w * (uint64_t)c->fb_h;
    for (uint64_t i = 0u; i < npix; ++i) {
        c->present_bgra[i * 4u + 0u] = c->color_rgba[i * 4u + 2u];
        c->present_bgra[i * 4u + 1u] = c->color_rgba[i * 4u + 1u];
        c->present_bgra[i * 4u + 2u] = c->color_rgba[i * 4u + 0u];
        c->present_bgra[i * 4u + 3u] = 0xFFu;
    }

#ifndef G7OGL_HOST_TEST
    g7_ensure_win32();
    HDC target_dc = hdc ? hdc : c->hdc;
    if (target_dc && g7_win32.pfnSetDIBitsToDevice) {
        BITMAPINFO bmi;
        ogl_zero(&bmi, sizeof(bmi));
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = (LONG)c->fb_w;
        bmi.bmiHeader.biHeight      = (LONG)c->fb_h; /* positive = bottom-up, matches GL origin */
        bmi.bmiHeader.biPlanes      = 1u;
        bmi.bmiHeader.biBitCount    = 32u;
        bmi.bmiHeader.biCompression = BI_RGB;
        (void)g7_win32.pfnSetDIBitsToDevice(target_dc, 0, 0, c->fb_w, c->fb_h,
                                            0, 0, 0u, c->fb_h,
                                            c->present_bgra, &bmi, DIB_RGB_COLORS);
    }
#else
    (void)hdc;
#endif
    return TRUE;
}

G7OGL_EXPORT PROC APIENTRY DrvGetProcAddress(LPCSTR lpszProc) {
    if (!lpszProc || lpszProc[0] == '\0')
        return NULL;
    static const struct { const char *name; PROC fn; } table[] = {
        { "glGenBuffers",              (PROC)g7_glGenBuffers },
        { "glGenBuffersARB",           (PROC)g7_glGenBuffers },
        { "glDeleteBuffers",           (PROC)g7_glDeleteBuffers },
        { "glDeleteBuffersARB",        (PROC)g7_glDeleteBuffers },
        { "glBindBuffer",              (PROC)g7_glBindBuffer },
        { "glBindBufferARB",           (PROC)g7_glBindBuffer },
        { "glBufferData",              (PROC)g7_glBufferData },
        { "glBufferDataARB",           (PROC)g7_glBufferData },
        { "glBufferSubData",           (PROC)g7_glBufferSubData },
        { "glBufferSubDataARB",        (PROC)g7_glBufferSubData },
        { "glIsBuffer",                (PROC)g7_glIsBuffer },
        { "glIsBufferARB",             (PROC)g7_glIsBuffer },
        { "glActiveTexture",           (PROC)g7_glActiveTexture },
        { "glActiveTextureARB",        (PROC)g7_glActiveTexture },
        { "glClientActiveTexture",     (PROC)g7_glClientActiveTexture },
        { "glClientActiveTextureARB",  (PROC)g7_glClientActiveTexture },
        { "glMultiTexCoord2f",         (PROC)g7_glMultiTexCoord2f },
        { "glMultiTexCoord2fARB",      (PROC)g7_glMultiTexCoord2f },
        { "glBlendFuncSeparate",       (PROC)g7_glBlendFuncSeparate },
        { "glBlendFuncSeparateEXT",    (PROC)g7_glBlendFuncSeparate },
        { "glBlendEquation",           (PROC)g7_glBlendEquation },
        { "glBlendEquationEXT",        (PROC)g7_glBlendEquation },
        { "glBlendColor",              (PROC)g7_glBlendColor },
        { "glBlendColorEXT",           (PROC)g7_glBlendColor },
        { "glGenFramebuffers",         (PROC)g7_glGenFramebuffers },
        { "glGenFramebuffersEXT",      (PROC)g7_glGenFramebuffers },
        { "glBindFramebuffer",         (PROC)g7_glBindFramebuffer },
        { "glBindFramebufferEXT",      (PROC)g7_glBindFramebuffer },
        { "glDeleteFramebuffers",      (PROC)g7_glDeleteFramebuffers },
        { "glDeleteFramebuffersEXT",   (PROC)g7_glDeleteFramebuffers },
        { "glCheckFramebufferStatus",  (PROC)g7_glCheckFramebufferStatus },
        { "glCheckFramebufferStatusEXT",(PROC)g7_glCheckFramebufferStatus },
        { "glCreateShader",            (PROC)g7_glCreateShader },
        { "glShaderSource",            (PROC)g7_glShaderSource },
        { "glCompileShader",           (PROC)g7_glCompileShader },
        { "glDeleteShader",            (PROC)g7_glDeleteShader },
        { "glCreateProgram",           (PROC)g7_glCreateProgram },
        { "glAttachShader",            (PROC)g7_glAttachShader },
        { "glLinkProgram",             (PROC)g7_glLinkProgram },
        { "glUseProgram",              (PROC)g7_glUseProgram },
        { "glDeleteProgram",           (PROC)g7_glDeleteProgram },
        { "glGetShaderiv",             (PROC)g7_glGetShaderiv },
        { "glGetProgramiv",            (PROC)g7_glGetProgramiv },
        { "wglSwapIntervalEXT",        (PROC)g7_wglSwapIntervalEXT },
        { "wglGetSwapIntervalEXT",     (PROC)g7_wglGetSwapIntervalEXT },
        { "wglGetExtensionsStringARB", (PROC)g7_wglGetExtensionsStringARB },
        { "wglGetExtensionsStringEXT", (PROC)g7_wglGetExtensionsStringEXT },
        /* Also allow dynamic lookup of core 1.1 entries */
        { "glGetString",               (PROC)g7_glGetString },
        { "glClear",                   (PROC)g7_glClear },
        { "glClearColor",              (PROC)g7_glClearColor },
        { "glViewport",                (PROC)g7_glViewport },
        { "glReadPixels",              (PROC)g7_glReadPixels },
        { "glDrawArrays",              (PROC)g7_glDrawArrays },
        { "glDrawElements",            (PROC)g7_glDrawElements }
    };
    for (size_t i = 0u; i < sizeof(table) / sizeof(table[0]); ++i) {
        if (ogl_streq(lpszProc, table[i].name))
            return table[i].fn;
    }
    return NULL;
}

G7OGL_EXPORT BOOL APIENTRY DrvCopyContext(DHGLRC src, DHGLRC dst, UINT mask) {
    (void)mask;
    ogl_lock();
    G7OGL_CTX *s = ogl_lookup_handle(src);
    G7OGL_CTX *d = ogl_lookup_handle(dst);
    if (!s || !d) { ogl_unlock(); return FALSE; }
    d->depth_test = s->depth_test; d->depth_mask = s->depth_mask; d->depth_func = s->depth_func;
    d->blend_enable = s->blend_enable;
    d->blend_src_rgb = s->blend_src_rgb; d->blend_dst_rgb = s->blend_dst_rgb;
    d->blend_src_a = s->blend_src_a;     d->blend_dst_a = s->blend_dst_a;
    d->cull_enable = s->cull_enable; d->cull_mode = s->cull_mode; d->front_face = s->front_face;
    d->tex2d_enable = s->tex2d_enable; d->bound_tex2d = s->bound_tex2d;
    ogl_copy(d->clear_color, s->clear_color, sizeof(d->clear_color));
    ogl_unlock();
    return TRUE;
}

G7OGL_EXPORT BOOL APIENTRY DrvShareLists(DHGLRC dh1, DHGLRC dh2) {
    ogl_lock();
    G7OGL_CTX *c1 = ogl_lookup_handle(dh1);
    G7OGL_CTX *c2 = ogl_lookup_handle(dh2);
    if (!c1 || !c2 || !c1->shared) { ogl_unlock(); return FALSE; }
    if (c1->shared != c2->shared) {
        G7OGL_SHARED *old = c2->shared;
        c2->shared = c1->shared;
        c1->shared->ref_count++;
        ogl_release_shared(old);
    }
    ogl_unlock();
    return TRUE;
}

G7OGL_EXPORT BOOL APIENTRY DrvDescribeLayerPlane(HDC hdc, INT iPixelFormat, INT iLayerPlane,
                                                 UINT nBytes, LPLAYERPLANEDESCRIPTOR plpd) {
    (void)hdc; (void)iPixelFormat; (void)iLayerPlane; (void)nBytes; (void)plpd;
    return FALSE;
}

G7OGL_EXPORT INT APIENTRY DrvSetLayerPaletteEntries(HDC hdc, INT iLayerPlane, INT iStart,
                                                    INT cEntries, CONST COLORREF *pcr) {
    (void)hdc; (void)iLayerPlane; (void)iStart; (void)cEntries; (void)pcr;
    return 0;
}

G7OGL_EXPORT INT APIENTRY DrvGetLayerPaletteEntries(HDC hdc, INT iLayerPlane, INT iStart,
                                                    INT cEntries, COLORREF *pcr) {
    (void)hdc; (void)iLayerPlane; (void)iStart; (void)cEntries; (void)pcr;
    return 0;
}

G7OGL_EXPORT BOOL APIENTRY DrvRealizeLayerPalette(HDC hdc, INT iLayerPlane, BOOL bRealize) {
    (void)hdc; (void)iLayerPlane; (void)bRealize;
    return FALSE;
}

G7OGL_EXPORT BOOL APIENTRY DrvSwapLayerBuffers(HDC hdc, UINT fuPlanes) {
    if (fuPlanes & WGL_SWAP_MAIN_PLANE)
        return DrvSwapBuffers(hdc);
    return TRUE;
}

G7OGL_EXPORT DWORD APIENTRY DrvSwapMultipleBuffers(UINT cBuffers, CONST WGLSWAP *pgswap) {
    DWORD mask = 0u;
    if (!pgswap) return 0u;
    for (UINT i = 0u; i < cBuffers && i < 32u; ++i) {
        if (DrvSwapLayerBuffers(pgswap[i].hdc, pgswap[i].uiFlags))
            mask |= (1u << i);
    }
    return mask;
}

G7OGL_EXPORT BOOL APIENTRY DrvPresentBuffers(HDC hdc, LPPRESENTBUFFERS pprsbData) {
    G7OGL_CTX *c = ogl_cur_ctx();
    if (c && pprsbData && g_cb_present && c->render3d_caps != 0u) {
        PRESENTBUFFERSCB cb;
        ogl_zero(&cb, sizeof(cb));
        cb.nVersion = 1u;
        cb.syncType = c->swap_interval ? 1u : 0u;
        cb.luidAdapter = pprsbData->luidAdapter;
        cb.pPrivData = pprsbData->pPrivData;
        cb.updateRect.right = (LONG)c->fb_w;
        cb.updateRect.bottom = (LONG)c->fb_h;
        if (g_cb_present(hdc, &cb))
            return TRUE;
    }
    return DrvSwapBuffers(hdc);
}

G7OGL_EXPORT VOID APIENTRY DrvSetCallbackProcs(INT nProcs, PROC *pProcs) {
    if (!pProcs || nProcs <= 0) return;
    if (nProcs >= 1) g_cb_set_cur = (PFN_SETCURRENTVALUE)pProcs[0];
    if (nProcs >= 2) g_cb_get_cur = (PFN_GETCURRENTVALUE)pProcs[1];
    if (nProcs >= 5) g_cb_present = (PFN_PRESENTBUFFERS)pProcs[4];
}

#ifndef G7OGL_HOST_TEST
BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID reserved) {
    (void)hInst;
    if (reason == DLL_PROCESS_ATTACH) {
        RtlInitializeSRWLock(&g7_ogl_lock);
        return ogl_get_heap() != NULL ? TRUE : FALSE;
    }
    if (reason == DLL_PROCESS_DETACH && !reserved) {
        PVOID h = InterlockedExchangePointer((PVOID volatile *)&g7_ogl_heap, NULL);
        if (h) (void)RtlDestroyHeap(h);
    }
    return TRUE;
}
#endif
