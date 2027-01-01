/* SPDX-License-Identifier: MIT
 * Shared ABI constants, D3D9 SM 2.0 shader bytecode, and WDDM D3DKMT thunk
 * definitions for the Glass7 Windows 7 SP1 x64 Direct3D / Aero E2E probe.
 */
#ifndef G7D3D_ABI_H
#define G7D3D_ABI_H

#include <stdint.h>

#ifndef G7D3D_PROGRAMS_ONLY
/* Exit codes */
#define G7D3D_EXIT_PASS         0
#define G7D3D_EXIT_FAIL         1
#define G7D3D_EXIT_USAGE_OR_IO  2
#define G7D3D_EXIT_UNSUP_OS     3
#define G7D3D_EXIT_WND_FAIL     4

/* Render target dimensions (normal windowed client area) */
#define G7D3D_RT_W              128u
#define G7D3D_RT_H              128u
#define G7D3D_MAX_HOLD_MS       5000u

/* Probe tiers (strictly honest capability progression) */
#define G7D3D_TIER_FAIL         0u /* Probe window or basic setup failed */
#define G7D3D_TIER_GDI_ONLY     1u /* Display/window OK, no D3D9 HAL (e.g. XDDM) */
#define G7D3D_TIER_D3D9_NONWDDM 2u /* D3D9 HAL OK without kernel WDDM or via non-system DLL */
#define G7D3D_TIER_WDDM_NO_AERO 3u /* Kernel WDDM + system D3D9 HAL + D3D9Ex, DWM Aero Glass off */
#define G7D3D_TIER_FULL_AERO    4u /* Kernel WDDM + system D3D9 HAL + shaders + D3D9Ex + Aero Glass */

/* Vertex processing modes reported in d3d9_vp_mode / d3d9ex_vp_mode */
#define G7D3D_VP_NONE           0u
#define G7D3D_VP_SW             1u
#define G7D3D_VP_HW             2u

/* Fixed-function test colors (D3DCOLOR ARGB, RGB565-safe saturated tones) */
#define G7D3D_FF_BG_ARGB        0xFF102030u
#define G7D3D_FF_Q1_ARGB        0xFFE03020u
#define G7D3D_FF_Q2_ARGB        0xFF20E040u
#define G7D3D_FF_TRI_ARGB       0xFF3050F0u

/* Fixed-function 5 sample points (x, y) on 128x128 backbuffer:
 *   P0 (8, 8):    background (0x10, 0x20, 0x30)
 *   P1 (36, 36):  quad 1 [16..56, 16..56] (0xE0, 0x30, 0x20)
 *   P2 (92, 92):  quad 2 [72..112, 72..112] (0x20, 0xE0, 0x40)
 *   P3 (104, 24): right triangle (76,16)-(116,16)-(116,56) interior (0x30, 0x50, 0xF0)
 *   P4 (84, 48):  inside same bbox but OUTSIDE right triangle -> background (0x10, 0x20, 0x30)
 */
#define G7D3D_FF_SAMPLES        5u

/* Shader test colors:
 *   Clear background: (0x10, 0x20, 0x30)
 *   VS input v1 color: (0.125, 0.25, 0.50, 1.0) -> (32, 64, 128)
 *   PS constant c0:    (0.75,  0.25, 0.00, 0.0) -> (+191, +64, +0)
 *   PS output oC0 = v0 + c0 = (0.875, 0.50, 0.50, 1.0) -> (223, 128, 128) = (0xDF, 0x80, 0x80)
 *   Quad covers clip [-0.5, +0.5] -> pixels [32..96, 32..96].
 *   Sample P0 (64, 64) == (0xDF, 0x80, 0x80), P1 (8, 8) == (0x10, 0x20, 0x30).
 */
#define G7D3D_SH_BG_ARGB        0xFF102030u
#define G7D3D_SH_EXP_R          0xDFu
#define G7D3D_SH_EXP_G          0x80u
#define G7D3D_SH_EXP_B          0x80u
#define G7D3D_SH_SAMPLES        2u

/* D3D9Ex test colors:
 *   Clear background: (0x18, 0x24, 0x36)
 *   Triangle (24,24)-(104,24)-(104,104) amber: (0xE0, 0xA0, 0x20)
 *   P0 (80, 40) inside -> (0xE0, 0xA0, 0x20)
 *   P1 (40, 88) outside -> (0x18, 0x24, 0x36)
 */
#define G7D3D_EX_BG_ARGB        0xFF182436u
#define G7D3D_EX_TRI_ARGB       0xFFE0A020u
#define G7D3D_EX_SAMPLES        2u

/* Optional depth+stencil test colors (--require-depth, 4 quadrants on 128x128):
 *   Q1 (D24S8 near-before-far): Near Red (z=0.25) rejects later Far Green (z=0.75)
 *   Q2 (D24S8 ZWRITE=FALSE):    Blue (z=0.50, no Z-write) overwritten by Yellow (z=0.75)
 *   Q3 (D24S8 two-sided stencil + Z-only clear preservation + COLORWRITEENABLE=0
 *       + STENCILZFAIL=KEEP + asymmetric D3DCMP_LESS ref=1): Magenta where buf==2
 *   Q4 (D16 near-before-far):   Near Cyan (z=0.30) rejects later Far Orange (z=0.70)
 */
#define G7D3D_DS_BG_ARGB        0xFF102030u
#define G7D3D_DS_NEAR_ARGB      0xFFE02020u
#define G7D3D_DS_FAR_ARGB       0xFF20E020u
#define G7D3D_DS_NOZW_ARGB      0xFF2040E0u
#define G7D3D_DS_DEEP_ARGB      0xFFE0E020u
#define G7D3D_DS_STENCIL_ARGB   0xFFE020E0u
#define G7D3D_DS_D16N_ARGB      0xFF20E0E0u
#define G7D3D_DS_D16F_ARGB      0xFFE08020u
#define G7D3D_DEPTH_SAMPLES     9u

/* Sentinel color used to detect actual pixel writes in UxTheme / PrintWindow DIBs */
#define G7D3D_DIB_SENTINEL      0x00FF00FFu

/* Microsoft Basic Render / WARP PCI ID */
#define G7D3D_MS_VENDOR_ID      0x1414u
#define G7D3D_MS_WARP_DEV_ID    0x008Cu

/* UxTheme WINDOW part/state constants (from vsstyle.h) */
#define G7D3D_WP_CAPTION        1
#define G7D3D_CS_ACTIVE         1

#endif /* !G7D3D_PROGRAMS_ONLY */

/* Pre-assembled D3D9 SM 2.0 vertex shader bytecode (vs_2_0):
 *   vs_2_0
 *   dcl_position v0
 *   dcl_color v1
 *   mul oPos, v0, c0
 *   mov oD0, v1
 *   end
 */
static const uint32_t g7d3d_vs20_bytecode[15] = {
    0xFFFE0200u, /* vs_2_0 */
    0x0200001Fu, /* dcl (len=2) */
    0x80000000u, /*   usage=D3DDECLUSAGE_POSITION(0), index=0 */
    0x900F0000u, /*   v0.xyzw */
    0x0200001Fu, /* dcl (len=2) */
    0x8000000Au, /*   usage=D3DDECLUSAGE_COLOR(10), index=0 */
    0x900F0001u, /*   v1.xyzw */
    0x03000005u, /* mul (len=3) */
    0xC00F0000u, /*   oPos.xyzw */
    0x90E40000u, /*   v0.xyzw */
    0xA0E40000u, /*   c0.xyzw */
    0x02000001u, /* mov (len=2) */
    0xD00F0000u, /*   oD0.xyzw (D3DSPR_ATTROUT=5, reg=0) */
    0x90E40001u, /*   v1.xyzw (noswizzle) */
    0x0000FFFFu  /* end */
};

/* Pre-assembled D3D9 SM 2.0 pixel shader bytecode (ps_2_0):
 *   ps_2_0
 *   dcl v0
 *   add r0, v0, c0
 *   mov oC0, r0
 *   end
 * Note: ps_2_0 forbids writing arithmetic results directly to oC0; routing via
 * r0 followed by mov oC0, r0 satisfies the strict Win7 d3d9.dll validator.
 */
static const uint32_t g7d3d_ps20_bytecode[12] = {
    0xFFFF0200u, /* ps_2_0 */
    0x0200001Fu, /* dcl (len=2) */
    0x80000000u, /*   color input semantics */
    0x900F0000u, /*   v0.xyzw */
    0x03000002u, /* add (len=3) */
    0x800F0000u, /*   r0.xyzw (D3DSPR_TEMP=0, reg=0) */
    0x90E40000u, /*   v0.xyzw (D3DSPR_INPUT=1, noswizzle) */
    0xA0E40000u, /*   c0.xyzw (D3DSPR_CONST=2, noswizzle) */
    0x02000001u, /* mov (len=2) */
    0x800F0800u, /*   oC0.xyzw (D3DSPR_COLOROUT=8, split regtype bit 11) */
    0x80E40000u, /*   r0.xyzw (noswizzle) */
    0x0000FFFFu  /* end */
};

#ifndef G7D3D_PROGRAMS_ONLY
/* WDDM D3DKMT kernel thunk ABI definitions (Windows Vista / 7 / 8.1 x64) */
#define G7_KMTQAITYPE_UMDRIVERNAME   1u
#define G7_KMTQAITYPE_GETSEGMENTSIZE 3u
#define G7_KMTQAITYPE_DRIVERVERSION  13u

#define G7_KMTUMDVERSION_DX9         0u

#define G7_WDDM_1_0                  1000u
#define G7_WDDM_1_1_PRERELEASE       1102u
#define G7_WDDM_1_1                  1105u
#define G7_WDDM_1_2                  1200u

typedef uint32_t G7_D3DKMT_HANDLE;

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
    uint64_t DedicatedVideoMemorySize;
    uint64_t DedicatedSystemMemorySize;
    uint64_t SharedSystemMemorySize;
} G7_D3DKMT_SEGMENTSIZEINFO;

typedef struct {
    uint32_t Version;
    WCHAR    UmdFileName[260];
} G7_D3DKMT_UMDFILENAMEINFO;

/* C99 compile-time ABI size assertions for x64 Win7 structs */
#define G7D3D_STATIC_ASSERT(name, cond) \
    typedef char g7d3d_assert_##name[(cond) ? 1 : -1]

G7D3D_STATIC_ASSERT(d3dkmt_open_size,
    sizeof(G7_D3DKMT_OPENADAPTERFROMHDC) == (sizeof(void *) == 8 ? 24 : 16));
G7D3D_STATIC_ASSERT(d3dkmt_close_size,
    sizeof(G7_D3DKMT_CLOSEADAPTER) == 4);
G7D3D_STATIC_ASSERT(d3dkmt_query_size,
    sizeof(G7_D3DKMT_QUERYADAPTERINFO) == (sizeof(void *) == 8 ? 24 : 16));
G7D3D_STATIC_ASSERT(d3dkmt_seg_size,
    sizeof(G7_D3DKMT_SEGMENTSIZEINFO) == 24);
G7D3D_STATIC_ASSERT(d3dkmt_umd_size,
    sizeof(G7_D3DKMT_UMDFILENAMEINFO) == 524);

#endif /* !G7D3D_PROGRAMS_ONLY */
#endif /* G7D3D_ABI_H */
