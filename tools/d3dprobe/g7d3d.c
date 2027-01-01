/* SPDX-License-Identifier: MIT
 * Glass7 Windows 7 SP1 x64 Direct3D / Aero E2E Probe (G7D3D.EXE).
 *
 * Freestanding PE32+ AMD64 console utility (zero CRT/UCRT, custom entry point,
 * Win7 inbox static imports only, dynamic D3D9/DWM/UxTheme/DXGI/D3DKMT).
 *
 * Strictly read-only with respect to OS settings and system files.
 * Emits concise ASCII numeric key=value lines on stdout (redirectable to file)
 * with zero private data, paths, hostnames, usernames, or desktop captures.
 */
#ifndef WINVER
#define WINVER 0x0600
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <dxgi.h>

#include <stdint.h>
#include <stddef.h>
#include "g7d3d_abi.h"

/* Enforce Win7 x64 packed DWM_TIMING_INFO ABI size (pshpack1.h => 292 bytes). */
G7D3D_STATIC_ASSERT(dwm_timing_info_size, sizeof(DWM_TIMING_INFO) == 292);

/* Local GUID definitions (avoids linking -luuid / -ldxgi). */
static const GUID g_iid_dxgi_factory = {
    0x7b7166ecu, 0x21c7u, 0x44aeu,
    { 0xb2u, 0x1au, 0xc9u, 0xaeu, 0x32u, 0x1au, 0xe3u, 0x69u }
};
static const GUID g_iid_dxgi_factory1 = {
    0x770aae78u, 0xf26fu, 0x4dbau,
    { 0xa8u, 0x29u, 0x25u, 0x3cu, 0x83u, 0xd1u, 0xb3u, 0x87u }
};

/* Dynamic function pointer types */
typedef LONG (NTAPI *PFN_RtlGetVersion)(OSVERSIONINFOEXW *);
typedef LONG (NTAPI *PFN_D3DKMTOpenAdapterFromHdc)(G7_D3DKMT_OPENADAPTERFROMHDC *);
typedef LONG (NTAPI *PFN_D3DKMTQueryAdapterInfo)(G7_D3DKMT_QUERYADAPTERINFO *);
typedef LONG (NTAPI *PFN_D3DKMTCloseAdapter)(const G7_D3DKMT_CLOSEADAPTER *);
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory)(REFIID, void **);
typedef HRESULT (WINAPI *PFN_DwmIsCompositionEnabled)(BOOL *);
typedef HRESULT (WINAPI *PFN_DwmGetWindowAttribute)(HWND, DWORD, PVOID, DWORD);
typedef HRESULT (WINAPI *PFN_DwmGetColorizationColor)(DWORD *, BOOL *);
typedef HRESULT (WINAPI *PFN_DwmGetCompositionTimingInfo)(HWND, DWM_TIMING_INFO *);
typedef HRESULT (WINAPI *PFN_DwmFlush)(void);
typedef BOOL (WINAPI *PFN_IsThemeActive)(void);
typedef BOOL (WINAPI *PFN_IsAppThemed)(void);
typedef HRESULT (WINAPI *PFN_GetCurrentThemeName)(LPWSTR, int, LPWSTR, int, LPWSTR, int);
typedef HTHEME (WINAPI *PFN_OpenThemeData)(HWND, LPCWSTR);
typedef HRESULT (WINAPI *PFN_CloseThemeData)(HTHEME);
typedef HRESULT (WINAPI *PFN_DrawThemeBackground)(HTHEME, HDC, int, int, const RECT *, const RECT *);
typedef IDirect3D9 * (WINAPI *PFN_Direct3DCreate9)(UINT);
typedef HRESULT (WINAPI *PFN_Direct3DCreate9Ex)(UINT, IDirect3D9Ex **);

/* Vertex formats */
typedef struct {
    float x, y, z, rhw;
    DWORD color;
} G7_FF_VERTEX;

typedef struct {
    float x, y, z, w;
    float r, g, b, a;
} G7_SH_VERTEX;

typedef struct {
    uint32_t x;
    uint32_t y;
    uint8_t  r;
    uint8_t  g;
    uint8_t  b;
} G7_PX_EXPECT;

/* Constant vertex geometry in .rodata (avoids stack memcpy in freestanding build). */
static const G7_FF_VERTEX g_ff_verts[15] = {
    /* Quad 1: [16..56, 16..56], red-orange 0xFFE03020 */
    {  16.0f,  16.0f, 0.5f, 1.0f, G7D3D_FF_Q1_ARGB },
    {  56.0f,  16.0f, 0.5f, 1.0f, G7D3D_FF_Q1_ARGB },
    {  56.0f,  56.0f, 0.5f, 1.0f, G7D3D_FF_Q1_ARGB },
    {  16.0f,  16.0f, 0.5f, 1.0f, G7D3D_FF_Q1_ARGB },
    {  56.0f,  56.0f, 0.5f, 1.0f, G7D3D_FF_Q1_ARGB },
    {  16.0f,  56.0f, 0.5f, 1.0f, G7D3D_FF_Q1_ARGB },
    /* Quad 2: [72..112, 72..112], bright green 0xFF20E040 */
    {  72.0f,  72.0f, 0.5f, 1.0f, G7D3D_FF_Q2_ARGB },
    { 112.0f,  72.0f, 0.5f, 1.0f, G7D3D_FF_Q2_ARGB },
    { 112.0f, 112.0f, 0.5f, 1.0f, G7D3D_FF_Q2_ARGB },
    {  72.0f,  72.0f, 0.5f, 1.0f, G7D3D_FF_Q2_ARGB },
    { 112.0f, 112.0f, 0.5f, 1.0f, G7D3D_FF_Q2_ARGB },
    {  72.0f, 112.0f, 0.5f, 1.0f, G7D3D_FF_Q2_ARGB },
    /* Triangle 3: (76,16)-(116,16)-(116,56), bright blue 0xFF3050F0 */
    {  76.0f,  16.0f, 0.5f, 1.0f, G7D3D_FF_TRI_ARGB },
    { 116.0f,  16.0f, 0.5f, 1.0f, G7D3D_FF_TRI_ARGB },
    { 116.0f,  56.0f, 0.5f, 1.0f, G7D3D_FF_TRI_ARGB }
};

static const G7_PX_EXPECT g_ff_expect[G7D3D_FF_SAMPLES] = {
    {   8u,  8u, 0x10u, 0x20u, 0x30u }, /* background */
    {  36u, 36u, 0xE0u, 0x30u, 0x20u }, /* quad 1 */
    {  92u, 92u, 0x20u, 0xE0u, 0x40u }, /* quad 2 */
    { 104u, 24u, 0x30u, 0x50u, 0xF0u }, /* right triangle interior */
    {  84u, 48u, 0x10u, 0x20u, 0x30u }  /* right triangle exterior in same bbox */
};

/* Clip-space centered quad [-1, +1] scaled by VS c0 -> pixels [32..96, 32..96] */
static const G7_SH_VERTEX g_sh_verts[6] = {
    { -1.0f,  1.0f, 0.0f, 1.0f, 0.125f, 0.25f, 0.50f, 1.0f },
    {  1.0f,  1.0f, 0.0f, 1.0f, 0.125f, 0.25f, 0.50f, 1.0f },
    {  1.0f, -1.0f, 0.0f, 1.0f, 0.125f, 0.25f, 0.50f, 1.0f },
    { -1.0f,  1.0f, 0.0f, 1.0f, 0.125f, 0.25f, 0.50f, 1.0f },
    {  1.0f, -1.0f, 0.0f, 1.0f, 0.125f, 0.25f, 0.50f, 1.0f },
    { -1.0f, -1.0f, 0.0f, 1.0f, 0.125f, 0.25f, 0.50f, 1.0f }
};

static const float g_sh_vs_c0[4] = { 0.5f, 0.5f, 1.0f, 1.0f };
static const float g_sh_ps_c0[4] = { 0.75f, 0.25f, 0.0f, 0.0f };

static const G7_PX_EXPECT g_sh_expect[G7D3D_SH_SAMPLES] = {
    { 64u, 64u, G7D3D_SH_EXP_R, G7D3D_SH_EXP_G, G7D3D_SH_EXP_B },
    {  8u,  8u, 0x10u,          0x20u,          0x30u          }
};

static const D3DVERTEXELEMENT9 g_sh_vdecl[3] = {
    { 0,  0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
    { 0, 16, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR,    0 },
    D3DDECL_END()
};

/* D3D9Ex test triangle: (24,24)-(104,24)-(104,104), amber 0xFFE0A020 */
static const G7_FF_VERTEX g_ex_verts[3] = {
    {  24.0f,  24.0f, 0.5f, 1.0f, G7D3D_EX_TRI_ARGB },
    { 104.0f,  24.0f, 0.5f, 1.0f, G7D3D_EX_TRI_ARGB },
    { 104.0f, 104.0f, 0.5f, 1.0f, G7D3D_EX_TRI_ARGB }
};

static const G7_PX_EXPECT g_ex_expect[G7D3D_EX_SAMPLES] = {
    { 80u, 40u, 0xE0u, 0xA0u, 0x20u }, /* triangle interior */
    { 40u, 88u, 0x18u, 0x24u, 0x36u }  /* triangle exterior */
};

/* Depth + stencil E2E geometry in .rodata (all XYZRHW + DIFFUSE quads). */
static const G7_FF_VERTEX g_ds_q1_near[6] = {
    {  8.0f,  8.0f, 0.25f, 1.0f, G7D3D_DS_NEAR_ARGB },
    { 40.0f,  8.0f, 0.25f, 1.0f, G7D3D_DS_NEAR_ARGB },
    { 40.0f, 40.0f, 0.25f, 1.0f, G7D3D_DS_NEAR_ARGB },
    {  8.0f,  8.0f, 0.25f, 1.0f, G7D3D_DS_NEAR_ARGB },
    { 40.0f, 40.0f, 0.25f, 1.0f, G7D3D_DS_NEAR_ARGB },
    {  8.0f, 40.0f, 0.25f, 1.0f, G7D3D_DS_NEAR_ARGB }
};

static const G7_FF_VERTEX g_ds_q1_far[6] = {
    { 24.0f, 24.0f, 0.75f, 1.0f, G7D3D_DS_FAR_ARGB },
    { 56.0f, 24.0f, 0.75f, 1.0f, G7D3D_DS_FAR_ARGB },
    { 56.0f, 56.0f, 0.75f, 1.0f, G7D3D_DS_FAR_ARGB },
    { 24.0f, 24.0f, 0.75f, 1.0f, G7D3D_DS_FAR_ARGB },
    { 56.0f, 56.0f, 0.75f, 1.0f, G7D3D_DS_FAR_ARGB },
    { 24.0f, 56.0f, 0.75f, 1.0f, G7D3D_DS_FAR_ARGB }
};

static const G7_FF_VERTEX g_ds_q2_nozw[6] = {
    {  72.0f,  8.0f, 0.50f, 1.0f, G7D3D_DS_NOZW_ARGB },
    { 104.0f,  8.0f, 0.50f, 1.0f, G7D3D_DS_NOZW_ARGB },
    { 104.0f, 40.0f, 0.50f, 1.0f, G7D3D_DS_NOZW_ARGB },
    {  72.0f,  8.0f, 0.50f, 1.0f, G7D3D_DS_NOZW_ARGB },
    { 104.0f, 40.0f, 0.50f, 1.0f, G7D3D_DS_NOZW_ARGB },
    {  72.0f, 40.0f, 0.50f, 1.0f, G7D3D_DS_NOZW_ARGB }
};

static const G7_FF_VERTEX g_ds_q2_deep[6] = {
    {  88.0f, 24.0f, 0.75f, 1.0f, G7D3D_DS_DEEP_ARGB },
    { 120.0f, 24.0f, 0.75f, 1.0f, G7D3D_DS_DEEP_ARGB },
    { 120.0f, 56.0f, 0.75f, 1.0f, G7D3D_DS_DEEP_ARGB },
    {  88.0f, 24.0f, 0.75f, 1.0f, G7D3D_DS_DEEP_ARGB },
    { 120.0f, 56.0f, 0.75f, 1.0f, G7D3D_DS_DEEP_ARGB },
    {  88.0f, 56.0f, 0.75f, 1.0f, G7D3D_DS_DEEP_ARGB }
};

static const G7_FF_VERTEX g_ds_q3_block[6] = {
    {  8.0f,  72.0f, 0.25f, 1.0f, 0xFFFFFFFFu },
    { 24.0f,  72.0f, 0.25f, 1.0f, 0xFFFFFFFFu },
    { 24.0f, 104.0f, 0.25f, 1.0f, 0xFFFFFFFFu },
    {  8.0f,  72.0f, 0.25f, 1.0f, 0xFFFFFFFFu },
    { 24.0f, 104.0f, 0.25f, 1.0f, 0xFFFFFFFFu },
    {  8.0f, 104.0f, 0.25f, 1.0f, 0xFFFFFFFFu }
};

/* Explicitly CW in screen space (+x right, +y down): triggers front STENCILPASS=INCRSAT. */
static const G7_FF_VERTEX g_ds_q3_cw[6] = {
    {  8.0f,  72.0f, 0.50f, 1.0f, 0xFFFFFFFFu },
    { 40.0f,  72.0f, 0.50f, 1.0f, 0xFFFFFFFFu },
    { 40.0f, 104.0f, 0.50f, 1.0f, 0xFFFFFFFFu },
    {  8.0f,  72.0f, 0.50f, 1.0f, 0xFFFFFFFFu },
    { 40.0f, 104.0f, 0.50f, 1.0f, 0xFFFFFFFFu },
    {  8.0f, 104.0f, 0.50f, 1.0f, 0xFFFFFFFFu }
};

/* Explicitly CCW in screen space: triggers back CCW_STENCILPASS=ZERO. */
static const G7_FF_VERTEX g_ds_q3_ccw[6] = {
    { 40.0f,  72.0f, 0.50f, 1.0f, 0xFFFFFFFFu },
    { 56.0f, 104.0f, 0.50f, 1.0f, 0xFFFFFFFFu },
    { 56.0f,  72.0f, 0.50f, 1.0f, 0xFFFFFFFFu },
    { 40.0f,  72.0f, 0.50f, 1.0f, 0xFFFFFFFFu },
    { 40.0f, 104.0f, 0.50f, 1.0f, 0xFFFFFFFFu },
    { 56.0f, 104.0f, 0.50f, 1.0f, 0xFFFFFFFFu }
};

static const G7_FF_VERTEX g_ds_q3_fill[6] = {
    {  4.0f,  68.0f, 0.50f, 1.0f, G7D3D_DS_STENCIL_ARGB },
    { 60.0f,  68.0f, 0.50f, 1.0f, G7D3D_DS_STENCIL_ARGB },
    { 60.0f, 124.0f, 0.50f, 1.0f, G7D3D_DS_STENCIL_ARGB },
    {  4.0f,  68.0f, 0.50f, 1.0f, G7D3D_DS_STENCIL_ARGB },
    { 60.0f, 124.0f, 0.50f, 1.0f, G7D3D_DS_STENCIL_ARGB },
    {  4.0f, 124.0f, 0.50f, 1.0f, G7D3D_DS_STENCIL_ARGB }
};

static const G7_FF_VERTEX g_ds_q4_near[6] = {
    {  72.0f,  72.0f, 0.30f, 1.0f, G7D3D_DS_D16N_ARGB },
    { 104.0f,  72.0f, 0.30f, 1.0f, G7D3D_DS_D16N_ARGB },
    { 104.0f, 104.0f, 0.30f, 1.0f, G7D3D_DS_D16N_ARGB },
    {  72.0f,  72.0f, 0.30f, 1.0f, G7D3D_DS_D16N_ARGB },
    { 104.0f, 104.0f, 0.30f, 1.0f, G7D3D_DS_D16N_ARGB },
    {  72.0f, 104.0f, 0.30f, 1.0f, G7D3D_DS_D16N_ARGB }
};

static const G7_FF_VERTEX g_ds_q4_far[6] = {
    {  88.0f,  88.0f, 0.70f, 1.0f, G7D3D_DS_D16F_ARGB },
    { 120.0f,  88.0f, 0.70f, 1.0f, G7D3D_DS_D16F_ARGB },
    { 120.0f, 120.0f, 0.70f, 1.0f, G7D3D_DS_D16F_ARGB },
    {  88.0f,  88.0f, 0.70f, 1.0f, G7D3D_DS_D16F_ARGB },
    { 120.0f, 120.0f, 0.70f, 1.0f, G7D3D_DS_D16F_ARGB },
    {  88.0f, 120.0f, 0.70f, 1.0f, G7D3D_DS_D16F_ARGB }
};

static const G7_PX_EXPECT g_ds_expect[G7D3D_DEPTH_SAMPLES] = {
    {  30u,  34u, 0xE0u, 0x20u, 0x20u }, /* Q1 overlap: D24S8 near Red rejects later far Green */
    {  46u,  50u, 0x20u, 0xE0u, 0x20u }, /* Q1 far-only: D24S8 clear Z=1.0 passes far Green */
    {  78u,  20u, 0x20u, 0x40u, 0xE0u }, /* Q2 no-ZWrite only: Blue rendered */
    {  94u,  34u, 0xE0u, 0xE0u, 0x20u }, /* Q2 overlap: ZWRITE=FALSE left Z=1.0 so deeper Yellow won */
    {  32u,  88u, 0xE0u, 0x20u, 0xE0u }, /* Q3 CW Z-pass: Z-clear kept S=1, INCRSAT->2, (1<2) Magenta */
    {  16u,  88u, 0x10u, 0x20u, 0x30u }, /* Q3 CW Z-fail: COLORWRITE=0 + STENCILZFAIL=KEEP->1, (1<1) bg */
    {  45u,  92u, 0x10u, 0x20u, 0x30u }, /* Q3 CCW back: TWOSIDED CCW ZERO->0, (1<0) bg */
    {  94u,  98u, 0x20u, 0xE0u, 0xE0u }, /* Q4 overlap: D16 near Cyan rejects later far Orange */
    { 110u, 114u, 0xE0u, 0x80u, 0x20u }  /* Q4 far-only: D16 clear Z=1.0 passes far Orange */
};

/* CLI options */
typedef struct {
    uint32_t hold_ms;
    int      has_out_file;
    int      require_aero;
    int      require_wddm;
    int      require_shader;
    int      require_linear;
    int      require_depth;
    int      require_system_d3d9;
    int      require_hw_vp;
} G7D3D_OPTS;

/* Complete probe telemetry (strictly numeric / hex, zero private strings) */
typedef struct {
    /* OS & display */
    uint32_t os_major;
    uint32_t os_minor;
    uint32_t os_build;
    uint32_t os_sp_major;
    uint32_t os_arch;
    uint32_t safe_mode;
    uint32_t rdp_session;
    uint32_t disp_w;
    uint32_t disp_h;
    uint32_t disp_bpp;
    uint32_t disp_hz;
    uint32_t disp_monitors;
    uint32_t disp_primary_ok;
    uint32_t disp_vga_compat;
    uint32_t reg_key_ok;
    uint32_t reg_has_umd;
    uint32_t reg_has_xddm_drv;
    int32_t  reg_accel_level;

    /* WDDM kernel & DXGI */
    uint32_t d3dkmt_api_ok;
    uint32_t d3dkmt_open_nt;
    uint32_t d3dkmt_open_ok;
    LUID     kmt_luid;
    uint32_t d3dkmt_drvver_nt;
    uint32_t wddm_ver;
    uint32_t d3dkmt_seg_nt;
    uint32_t wddm_vram_mb;
    uint32_t wddm_sysmem_mb;
    uint32_t wddm_shared_mb;
    uint32_t d3dkmt_umd_dx9;
    uint32_t dxgi_dll_ok;
    uint32_t dxgi_factory_hr;
    uint32_t dxgi_adapters;
    uint32_t dxgi_vendor;
    uint32_t dxgi_device;
    uint32_t dxgi_vram_mb;
    uint32_t dxgi_shared_mb;
    uint32_t wddm_detected;

    /* Window, UxTheme & DWM / Aero */
    uint32_t wnd_ok;
    uint32_t wnd_w;
    uint32_t wnd_h;
    uint32_t wnd_client_w;
    uint32_t wnd_client_h;
    uint32_t uxtheme_dll;
    uint32_t theme_active;
    uint32_t theme_app;
    uint32_t theme_name_hr;
    uint32_t theme_is_aero;
    uint32_t theme_draw_ok;
    uint32_t theme_draw_changed;
    uint32_t theme_draw_shades;
    uint32_t win_nc_draw_ok;
    uint32_t win_nc_changed;
    uint32_t win_nc_shades;
    uint32_t dwm_dll;
    uint32_t dwm_enabled_hr;
    uint32_t dwm_enabled;
    uint32_t dwm_nc_hr;
    uint32_t dwm_nc_enabled;
    uint32_t dwm_ext_hr;
    uint32_t dwm_ext_w;
    uint32_t dwm_ext_h;
    uint32_t dwm_capbtn_hr;
    uint32_t dwm_capbtn_w;
    uint32_t dwm_capbtn_h;
    uint32_t dwm_color_hr;
    uint32_t dwm_color_argb;
    uint32_t dwm_opaque;
    uint32_t dwm_timing_hr;
    uint32_t dwm_timing_ok;
    uint32_t dwm_refresh_hz;
    uint32_t dwm_compose_hz;
    uint64_t dwm_refresh_cnt;
    uint64_t dwm_refresh_delta;
    uint32_t dwm_pixels_drawn;
    uint32_t dwm_composed;
    uint32_t aero_basic_ok;
    uint32_t aero_glass_ok;

    /* Direct3D 9 */
    uint32_t d3d9_dll;
    uint32_t d3d9_dll_err;
    uint32_t d3d9_system;
    uint32_t d3d9_applocal;
    uint32_t d3d9_has_create;
    uint32_t d3d9_has_ex;
    uint32_t d3d9_obj_ok;
    uint32_t d3d9_adapters;
    uint32_t d3d9_mode_hr;
    uint32_t d3d9_mode_w;
    uint32_t d3d9_mode_h;
    uint32_t d3d9_mode_fmt;
    uint32_t d3d9_ident_hr;
    uint32_t d3d9_vendor;
    uint32_t d3d9_device;
    uint32_t d3d9_subsys;
    uint32_t d3d9_rev;
    uint32_t d3d9_drv_ver_hi;
    uint32_t d3d9_drv_ver_lo;
    uint32_t d3d9_ms_basic_render;
    uint32_t d3d9_sw_ident;
    uint32_t d3d9_check_hal_hr;
    uint32_t d3d9_caps_hr;
    uint32_t d3d9_devcaps;
    uint32_t d3d9_caps_hwrast;
    uint32_t d3d9_caps_hwtnl;
    uint32_t d3d9_caps_pure;
    uint32_t d3d9_vs_major;
    uint32_t d3d9_vs_minor;
    uint32_t d3d9_ps_major;
    uint32_t d3d9_ps_minor;
    uint32_t d3d9_max_tex_w;
    uint32_t d3d9_max_tex_h;
    uint32_t d3d9_rt_cnt;
    uint32_t d3d9_ref_caps_hr;
    uint32_t d3d9_dev_hw_hr;
    uint32_t d3d9_dev_sw_hr;
    uint32_t d3d9_hal_dev_ok;
    uint32_t d3d9_vp_mode;
    uint32_t d3d9_ff_draw_hr;
    uint32_t d3d9_ff_readback_hr;
    uint32_t d3d9_ff_bb_fmt;
    uint32_t d3d9_ff_px_match;
    uint32_t d3d9_ff_px_ok;
    uint32_t d3d9_ff_present_hr;
    uint32_t d3d9_ff_ok;
    uint32_t d3d9_shader_supported;
    uint32_t d3d9_vdecl_hr;
    uint32_t d3d9_vs_hr;
    uint32_t d3d9_ps_hr;
    uint32_t d3d9_shader_draw_hr;
    uint32_t d3d9_shader_readback_hr;
    uint32_t d3d9_shader_px_match;
    uint32_t d3d9_shader_px_ok;
    uint32_t d3d9_shader_present_hr;
    uint32_t d3d9_shader_ok;
    uint32_t d3d9_shader_fence;
    uint32_t d3d9_shader_mask;
    uint32_t d3d9_shader_branches;
    uint32_t translated, translated_fence[2], translated_mask[2], translated_hr;
    uint32_t linear_hr, linear_match, aniso_match;
    uint32_t d3d9_depth_zcmp_caps;
    uint32_t d3d9_depth_stencil_caps;
    uint32_t d3d9_depth_d24s8_hr;
    uint32_t d3d9_depth_d16_hr;
    uint32_t d3d9_depth_hr;
    uint32_t d3d9_depth_px_match;
    uint32_t d3d9_depth_ok;
    uint32_t d3d9_hal_ok;

    /* Direct3D 9Ex */
    uint32_t d3d9ex_obj_hr;
    uint32_t d3d9ex_obj_ok;
    uint32_t d3d9ex_adapters;
    uint32_t d3d9ex_luid_hr;
    uint32_t d3d9ex_luid_ok;
    uint32_t d3d9ex_luid_match_kmt;
    uint32_t d3d9ex_mode_hr;
    uint32_t d3d9ex_dev_hw_hr;
    uint32_t d3d9ex_dev_sw_hr;
    uint32_t d3d9ex_dev_ok;
    uint32_t d3d9ex_vp_mode;
    uint32_t d3d9ex_state_hr;
    uint32_t d3d9ex_draw_hr;
    uint32_t d3d9ex_readback_hr;
    uint32_t d3d9ex_px_match;
    uint32_t d3d9ex_px_ok;
    uint32_t d3d9ex_present_hr;
    uint32_t d3d9ex_ok;

    /* Honest summary & classification */
    uint32_t d3d9_hw_capable;
    uint32_t d3d9_sw_fallback;
    uint32_t probe_tier;
    uint32_t probe_ms;
    uint32_t probe_pass;
    uint32_t probe_complete;
} G7D3D_REPORT;

/* Large buffers live in static .bss to avoid stack probes (___chkstk_ms). */
typedef struct {
    G7D3D_OPTS              opts;
    G7D3D_REPORT            rep;
    char                    out_buf[12288];
    size_t                  out_len;
    int                     out_overflow;
    WCHAR                   out_path[520];
    WCHAR                   path_a[520];
    WCHAR                   path_b[520];
    WCHAR                   path_c[520];
    WCHAR                   primary_dev[64];
    WCHAR                   primary_key[260];
    OSVERSIONINFOEXW        os_ver;
    DISPLAY_DEVICEW         disp_dev;
    DEVMODEW                disp_mode;
    G7_D3DKMT_UMDFILENAMEINFO kmt_umd;
    DXGI_ADAPTER_DESC       dxgi_desc;
    DWM_TIMING_INFO         dwm_ti1;
    DWM_TIMING_INFO         dwm_ti2;
    D3DADAPTER_IDENTIFIER9  d3d_ident;
    D3DCAPS9                d3d_caps;
    D3DCAPS9                d3d_ref_caps;
} G7D3D_CTX;

static G7D3D_CTX g_ctx;

/* ---- Freestanding byte/string helpers (volatile loops defeat memset/memcpy synth) ---- */

static void copy_bytes(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    while (n--) *d++ = *s++;
}

static void load_proc(HMODULE mod, const char *name, void *fn_out) {
    FARPROC fp = mod ? GetProcAddress(mod, name) : NULL;
    copy_bytes(fn_out, &fp, sizeof(fp));
}

static void zero_bytes(void *ptr, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (n--) *p++ = 0u;
}

static size_t wlen(const WCHAR *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n]) ++n;
    return n;
}

static WCHAR w_tolower(WCHAR c) {
    if (c >= (WCHAR)'A' && c <= (WCHAR)'Z') return (WCHAR)(c + ('a' - 'A'));
    return c;
}

static char a_tolower(char c) {
    if (c >= 'A' && c <= 'Z') return (char)(c + ('a' - 'A'));
    return c;
}

static int w_is_sep(WCHAR c) {
    return (c == (WCHAR)'\\' || c == (WCHAR)'/') ? 1 : 0;
}

static int wstr_ieq_n(const WCHAR *a, size_t alen, const WCHAR *b, size_t blen) {
    size_t i;
    if (alen != blen) return 0;
    for (i = 0; i < alen; ++i) {
        WCHAR ca = w_tolower(a[i]);
        WCHAR cb = w_tolower(b[i]);
        if (w_is_sep(ca) && w_is_sep(cb)) continue;
        if (ca != cb) return 0;
    }
    return 1;
}

static int wstr_ieq_lit(const WCHAR *s, size_t len, const char *lit) {
    size_t i = 0;
    while (i < len && lit[i]) {
        WCHAR c = w_tolower(s[i]);
        if (c != (WCHAR)(unsigned char)a_tolower(lit[i])) return 0;
        ++i;
    }
    return (i == len && lit[i] == '\0') ? 1 : 0;
}

static int wstr_istarts_lit(const WCHAR *s, size_t len, const char *lit, size_t *out_lit_len) {
    size_t i = 0;
    while (lit[i]) {
        if (i >= len) return 0;
        if (w_tolower(s[i]) != (WCHAR)(unsigned char)a_tolower(lit[i])) return 0;
        ++i;
    }
    if (out_lit_len) *out_lit_len = i;
    return 1;
}

static const WCHAR *strip_ext_prefix(const WCHAR *p) {
    if (p[0] == (WCHAR)'\\' && p[1] == (WCHAR)'\\' &&
        p[2] == (WCHAR)'?' && p[3] == (WCHAR)'\\') {
        return p + 4;
    }
    return p;
}

static size_t trim_trailing_sep(const WCHAR *s, size_t n) {
    while (n > 1u && w_is_sep(s[n - 1u])) {
        if (n == 3u && s[1] == (WCHAR)':') break;
        --n;
    }
    return n;
}

static size_t path_dir_len(const WCHAR *s, size_t n) {
    size_t i = n;
    while (i > 0u) {
        --i;
        if (w_is_sep(s[i])) return trim_trailing_sep(s, i);
    }
    return 0u;
}

static const WCHAR *path_basename(const WCHAR *s, size_t n, size_t *out_len) {
    size_t i = n;
    while (i > 0u) {
        --i;
        if (w_is_sep(s[i])) {
            *out_len = n - (i + 1u);
            return s + i + 1u;
        }
    }
    *out_len = n;
    return s;
}

static int ascii_contains_ci(const char *hay, size_t hay_cap, const char *needle) {
    size_t nlen = 0, i, j;
    while (needle[nlen]) ++nlen;
    if (nlen == 0u) return 0;
    for (i = 0; i < hay_cap && hay[i]; ++i) {
        for (j = 0; j < nlen; ++j) {
            if (i + j >= hay_cap || !hay[i + j]) return 0;
            if (a_tolower(hay[i + j]) != a_tolower(needle[j])) break;
        }
        if (j == nlen) return 1;
    }
    return 0;
}

static int parse_u32_w(const WCHAR *s, size_t len, uint32_t *out) {
    uint64_t acc = 0;
    size_t i;
    if (len == 0u || len > 10u) return 0;
    for (i = 0; i < len; ++i) {
        if (s[i] < (WCHAR)'0' || s[i] > (WCHAR)'9') return 0;
        acc = acc * 10u + (uint64_t)(s[i] - (WCHAR)'0');
        if (acc > 0xFFFFFFFFu) return 0;
    }
    *out = (uint32_t)acc;
    return 1;
}

/* ---- Bounded ASCII key=value output builder ---- */

static void out_putc(char c) {
    if (g_ctx.out_len + 1u >= sizeof(g_ctx.out_buf)) {
        g_ctx.out_overflow = 1;
        return;
    }
    g_ctx.out_buf[g_ctx.out_len++] = c;
}

static void out_puts(const char *s) {
    while (*s) out_putc(*s++);
}

static void out_u64(uint64_t v) {
    char tmp[24];
    size_t n = 0;
    if (v == 0u) {
        out_putc('0');
        return;
    }
    while (v > 0u) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u) out_putc(tmp[--n]);
}

static void out_i32(int32_t v) {
    if (v < 0) {
        out_putc('-');
        out_u64((uint64_t)(-(int64_t)v));
    } else {
        out_u64((uint64_t)v);
    }
}

static void out_hex32(uint32_t v) {
    static const char hex[17] = "0123456789ABCDEF";
    int shift;
    out_puts("0x");
    for (shift = 28; shift >= 0; shift -= 4) {
        out_putc(hex[(v >> shift) & 0xFu]);
    }
}

static void kv_u32(const char *k, uint32_t v) {
    out_puts(k);
    out_putc('=');
    out_u64((uint64_t)v);
    out_puts("\r\n");
}

static void kv_u64(const char *k, uint64_t v) {
    out_puts(k);
    out_putc('=');
    out_u64(v);
    out_puts("\r\n");
}

static void kv_i32(const char *k, int32_t v) {
    out_puts(k);
    out_putc('=');
    out_i32(v);
    out_puts("\r\n");
}

static void kv_hex(const char *k, uint32_t v) {
    out_puts(k);
    out_putc('=');
    out_hex32(v);
    out_puts("\r\n");
}

static int write_all_handle(HANDLE h, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        DWORD chunk = (len - off > 4096u) ? 4096u : (DWORD)(len - off);
        DWORD done = 0;
        if (!WriteFile(h, buf + off, chunk, &done, NULL) || done == 0u)
            return 0;
        off += (size_t)done;
    }
    return 1;
}

static int flush_report_outputs(void) {
    HANDLE h_out;
    int ok = 1;

    if (g_ctx.out_overflow) return 0;

    h_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h_out != NULL && h_out != INVALID_HANDLE_VALUE) {
        DWORD ft = GetFileType(h_out);
        if (ft == FILE_TYPE_CHAR || ft == FILE_TYPE_DISK || ft == FILE_TYPE_PIPE) {
            if (!write_all_handle(h_out, g_ctx.out_buf, g_ctx.out_len)) {
                ok = 0;
            } else if (ft == FILE_TYPE_DISK) {
                if (!FlushFileBuffers(h_out)) ok = 0;
            }
        }
    }

    if (g_ctx.opts.has_out_file) {
        HANDLE hf = CreateFileW(g_ctx.out_path, GENERIC_WRITE, FILE_SHARE_READ,
                                NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hf == INVALID_HANDLE_VALUE) {
            ok = 0;
        } else {
            if (!write_all_handle(hf, g_ctx.out_buf, g_ctx.out_len) ||
                !FlushFileBuffers(hf)) {
                ok = 0;
            }
            CloseHandle(hf);
        }
    }
    return ok;
}

/* ---- CLI parser (zero CRT/shell32 dependencies) ---- */

static int next_cli_token(const WCHAR **pp, WCHAR *buf, size_t cap, size_t *out_len) {
    const WCHAR *p = *pp;
    size_t n = 0;
    int in_quote = 0;

    while (*p == (WCHAR)' ' || *p == (WCHAR)'\t') ++p;
    if (!*p) {
        *pp = p;
        return 0;
    }
    while (*p) {
        if (*p == (WCHAR)'"') {
            in_quote = !in_quote;
            ++p;
            continue;
        }
        if (!in_quote && (*p == (WCHAR)' ' || *p == (WCHAR)'\t')) break;
        if (n + 1u >= cap) return -1;
        buf[n++] = *p++;
    }
    if (in_quote) return -1;
    buf[n] = 0;
    *pp = p;
    *out_len = n;
    return 1;
}

static int parse_cli(void) {
    const WCHAR *p = GetCommandLineW();
    size_t tok_len = 0;
    int rc;

    if (!p) return 1;
    /* Skip argv[0] */
    rc = next_cli_token(&p, g_ctx.path_a, 520u, &tok_len);
    if (rc < 0) return 0;
    if (rc == 0) return 1;

    for (;;) {
        const WCHAR *arg;
        size_t alen, plen = 0;

        rc = next_cli_token(&p, g_ctx.path_a, 520u, &tok_len);
        if (rc < 0) return 0;
        if (rc == 0) break;

        arg = g_ctx.path_a;
        alen = tok_len;
        if (alen >= 2u && arg[0] == (WCHAR)'-' && arg[1] == (WCHAR)'-') {
            arg += 2;
            alen -= 2u;
        } else if (alen >= 1u && (arg[0] == (WCHAR)'/' || arg[0] == (WCHAR)'-')) {
            arg += 1;
            alen -= 1u;
        } else {
            return 0;
        }

        if (wstr_ieq_lit(arg, alen, "require-aero")) {
            g_ctx.opts.require_aero = 1;
        } else if (wstr_ieq_lit(arg, alen, "require-wddm")) {
            g_ctx.opts.require_wddm = 1;
        } else if (wstr_ieq_lit(arg, alen, "require-shader")) {
            g_ctx.opts.require_shader = 1;
        } else if (wstr_ieq_lit(arg, alen, "require-linear")) {
            g_ctx.opts.require_linear = 1;
        } else if (wstr_ieq_lit(arg, alen, "require-depth")) {
            g_ctx.opts.require_depth = 1;
        } else if (wstr_ieq_lit(arg, alen, "require-system-d3d9")) {
            g_ctx.opts.require_system_d3d9 = 1;
        } else if (wstr_ieq_lit(arg, alen, "require-hw-vp")) {
            g_ctx.opts.require_hw_vp = 1;
        } else if (wstr_istarts_lit(arg, alen, "hold:", &plen) ||
                   wstr_istarts_lit(arg, alen, "hold=", &plen)) {
            uint32_t ms = 0;
            if (!parse_u32_w(arg + plen, alen - plen, &ms) || ms > G7D3D_MAX_HOLD_MS)
                return 0;
            g_ctx.opts.hold_ms = ms;
        } else if (wstr_ieq_lit(arg, alen, "hold")) {
            uint32_t ms = 0;
            rc = next_cli_token(&p, g_ctx.path_b, 520u, &tok_len);
            if (rc <= 0 || !parse_u32_w(g_ctx.path_b, tok_len, &ms) || ms > G7D3D_MAX_HOLD_MS)
                return 0;
            g_ctx.opts.hold_ms = ms;
        } else if (wstr_istarts_lit(arg, alen, "out:", &plen) ||
                   wstr_istarts_lit(arg, alen, "out=", &plen)) {
            size_t vlen = alen - plen, i;
            if (vlen == 0u || vlen >= 518u) return 0;
            for (i = 0; i < vlen; ++i) g_ctx.out_path[i] = arg[plen + i];
            g_ctx.out_path[vlen] = 0;
            g_ctx.opts.has_out_file = 1;
        } else if (wstr_ieq_lit(arg, alen, "out")) {
            size_t i;
            rc = next_cli_token(&p, g_ctx.path_b, 520u, &tok_len);
            if (rc <= 0 || tok_len == 0u || tok_len >= 518u) return 0;
            for (i = 0; i < tok_len; ++i) g_ctx.out_path[i] = g_ctx.path_b[i];
            g_ctx.out_path[tok_len] = 0;
            g_ctx.opts.has_out_file = 1;
        } else {
            return 0;
        }
    }
    return 1;
}

/* ---- Subsystem 1: OS, Display & Read-Only Registry Driver-Model Hint ---- */

static int probe_os_gate(void) {
    HMODULE h_nt;
    PFN_RtlGetVersion p_rtl;
    SYSTEM_INFO si;

    zero_bytes(&g_ctx.os_ver, sizeof(g_ctx.os_ver));
    g_ctx.os_ver.dwOSVersionInfoSize = sizeof(g_ctx.os_ver);

    h_nt = GetModuleHandleW(L"ntdll.dll");
    load_proc(h_nt, "RtlGetVersion", &p_rtl);
    if (!p_rtl) return 0;

    if (p_rtl(&g_ctx.os_ver) != 0) {
        zero_bytes(&g_ctx.os_ver, sizeof(g_ctx.os_ver));
        g_ctx.os_ver.dwOSVersionInfoSize = sizeof(OSVERSIONINFOW);
        if (p_rtl(&g_ctx.os_ver) != 0) return 0;
    }

    zero_bytes(&si, sizeof(si));
    GetNativeSystemInfo(&si);

    g_ctx.rep.os_major = g_ctx.os_ver.dwMajorVersion;
    g_ctx.rep.os_minor = g_ctx.os_ver.dwMinorVersion;
    g_ctx.rep.os_build = g_ctx.os_ver.dwBuildNumber;
    g_ctx.rep.os_sp_major = g_ctx.os_ver.wServicePackMajor;
    g_ctx.rep.os_arch = (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64) ? 64u : 0u;

    if (si.wProcessorArchitecture != PROCESSOR_ARCHITECTURE_AMD64) return 0;
    if (g_ctx.os_ver.dwMajorVersion != 6u || g_ctx.os_ver.dwMinorVersion > 3u) return 0;
    return 1;
}

static void probe_display_and_registry(void) {
    DWORD idx;
    int found_primary = 0;

    g_ctx.rep.safe_mode = (uint32_t)GetSystemMetrics(SM_CLEANBOOT);
    g_ctx.rep.rdp_session = GetSystemMetrics(SM_REMOTESESSION) ? 1u : 0u;
    g_ctx.rep.disp_w = (uint32_t)(GetSystemMetrics(SM_CXSCREEN) > 0 ? GetSystemMetrics(SM_CXSCREEN) : 0);
    g_ctx.rep.disp_h = (uint32_t)(GetSystemMetrics(SM_CYSCREEN) > 0 ? GetSystemMetrics(SM_CYSCREEN) : 0);
    g_ctx.rep.disp_monitors = (uint32_t)(GetSystemMetrics(SM_CMONITORS) > 0 ? GetSystemMetrics(SM_CMONITORS) : 0);
    g_ctx.rep.reg_accel_level = -1;

    zero_bytes(&g_ctx.disp_mode, sizeof(g_ctx.disp_mode));
    g_ctx.disp_mode.dmSize = sizeof(g_ctx.disp_mode);
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &g_ctx.disp_mode)) {
        g_ctx.rep.disp_bpp = g_ctx.disp_mode.dmBitsPerPel;
        g_ctx.rep.disp_hz = g_ctx.disp_mode.dmDisplayFrequency;
        if (g_ctx.rep.disp_w == 0u) g_ctx.rep.disp_w = g_ctx.disp_mode.dmPelsWidth;
        if (g_ctx.rep.disp_h == 0u) g_ctx.rep.disp_h = g_ctx.disp_mode.dmPelsHeight;
    }

    for (idx = 0; idx < 16u; ++idx) {
        zero_bytes(&g_ctx.disp_dev, sizeof(g_ctx.disp_dev));
        g_ctx.disp_dev.cb = sizeof(g_ctx.disp_dev);
        if (!EnumDisplayDevicesW(NULL, idx, &g_ctx.disp_dev, 0)) break;
        if ((g_ctx.disp_dev.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) &&
            (g_ctx.disp_dev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) {
            found_primary = 1;
            break;
        }
    }
    if (!found_primary) {
        zero_bytes(&g_ctx.disp_dev, sizeof(g_ctx.disp_dev));
        g_ctx.disp_dev.cb = sizeof(g_ctx.disp_dev);
        if (EnumDisplayDevicesW(NULL, 0, &g_ctx.disp_dev, 0) &&
            (g_ctx.disp_dev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) {
            found_primary = 1;
        }
    }

    if (found_primary) {
        size_t i;
        g_ctx.rep.disp_primary_ok = 1u;
        g_ctx.rep.disp_vga_compat = (g_ctx.disp_dev.StateFlags & DISPLAY_DEVICE_VGA_COMPATIBLE) ? 1u : 0u;
        for (i = 0; i < 63u && g_ctx.disp_dev.DeviceName[i]; ++i)
            g_ctx.primary_dev[i] = g_ctx.disp_dev.DeviceName[i];
        g_ctx.primary_dev[i] = 0;
        for (i = 0; i < 259u && g_ctx.disp_dev.DeviceKey[i]; ++i)
            g_ctx.primary_key[i] = g_ctx.disp_dev.DeviceKey[i];
        g_ctx.primary_key[i] = 0;
    }

    /* Read-only registry hint from primary video DeviceKey (never emit strings). */
    if (g_ctx.primary_key[0]) {
        const WCHAR *sub = NULL;
        size_t klen = wlen(g_ctx.primary_key);
        size_t plen = 0;
        if (wstr_istarts_lit(g_ctx.primary_key, klen, "\\Registry\\Machine\\", &plen)) {
            sub = g_ctx.primary_key + plen;
        }
        if (sub && *sub) {
            HKEY hk = NULL;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, sub, 0, KEY_QUERY_VALUE, &hk) == ERROR_SUCCESS) {
                DWORD type = 0, cb = 0, val = 0;
                g_ctx.rep.reg_key_ok = 1u;

                cb = 0;
                if (RegQueryValueExW(hk, L"UserModeDriverName", NULL, &type, NULL, &cb) == ERROR_SUCCESS && cb > 2u)
                    g_ctx.rep.reg_has_umd = 1u;
                cb = 0;
                if (!g_ctx.rep.reg_has_umd &&
                    RegQueryValueExW(hk, L"UserModeDriverNameWow", NULL, &type, NULL, &cb) == ERROR_SUCCESS && cb > 2u)
                    g_ctx.rep.reg_has_umd = 1u;

                cb = 0;
                if (RegQueryValueExW(hk, L"InstalledDisplayDrivers", NULL, &type, NULL, &cb) == ERROR_SUCCESS && cb > 2u)
                    g_ctx.rep.reg_has_xddm_drv = 1u;

                cb = sizeof(val);
                if (RegQueryValueExW(hk, L"Acceleration.Level", NULL, &type, (BYTE *)&val, &cb) == ERROR_SUCCESS &&
                    type == REG_DWORD && cb == sizeof(val)) {
                    g_ctx.rep.reg_accel_level = (int32_t)val;
                }
                RegCloseKey(hk);
            }
        }
    }
}

/* ---- Subsystem 2: Kernel WDDM Detection (D3DKMT + System32 DXGI) ---- */

static void probe_wddm(void) {
    HMODULE h_gdi;
    PFN_D3DKMTOpenAdapterFromHdc p_open;
    PFN_D3DKMTQueryAdapterInfo p_query;
    PFN_D3DKMTCloseAdapter p_close;
    HDC hdc = NULL;

    /* 1. Inbox gdi32.dll D3DKMT kernel-mode thunk */
    h_gdi = GetModuleHandleW(L"gdi32.dll");
    load_proc(h_gdi, "D3DKMTOpenAdapterFromHdc", &p_open);
    load_proc(h_gdi, "D3DKMTQueryAdapterInfo", &p_query);
    load_proc(h_gdi, "D3DKMTCloseAdapter", &p_close);
    g_ctx.rep.d3dkmt_api_ok = (p_open && p_query && p_close) ? 1u : 0u;

    if (g_ctx.rep.d3dkmt_api_ok) {
        if (g_ctx.primary_dev[0])
            hdc = CreateDCW(L"DISPLAY", g_ctx.primary_dev, NULL, NULL);
        if (!hdc)
            hdc = CreateDCW(L"DISPLAY", NULL, NULL, NULL);
        if (hdc) {
            G7_D3DKMT_OPENADAPTERFROMHDC oa;
            LONG st;
            zero_bytes(&oa, sizeof(oa));
            oa.hDc = hdc;
            st = p_open(&oa);
            g_ctx.rep.d3dkmt_open_nt = (uint32_t)st;
            if (st >= 0 && oa.hAdapter != 0u) {
                G7_D3DKMT_QUERYADAPTERINFO qa;
                G7_D3DKMT_SEGMENTSIZEINFO seg;
                G7_D3DKMT_CLOSEADAPTER ca;
                uint32_t drv_ver = 0;

                g_ctx.rep.d3dkmt_open_ok = 1u;
                g_ctx.rep.kmt_luid = oa.AdapterLuid;

                zero_bytes(&qa, sizeof(qa));
                qa.hAdapter = oa.hAdapter;
                qa.Type = G7_KMTQAITYPE_DRIVERVERSION;
                qa.pPrivateDriverData = &drv_ver;
                qa.PrivateDriverDataSize = (uint32_t)sizeof(drv_ver);
                st = p_query(&qa);
                g_ctx.rep.d3dkmt_drvver_nt = (uint32_t)st;
                if (st >= 0) g_ctx.rep.wddm_ver = drv_ver;

                zero_bytes(&seg, sizeof(seg));
                zero_bytes(&qa, sizeof(qa));
                qa.hAdapter = oa.hAdapter;
                qa.Type = G7_KMTQAITYPE_GETSEGMENTSIZE;
                qa.pPrivateDriverData = &seg;
                qa.PrivateDriverDataSize = (uint32_t)sizeof(seg);
                st = p_query(&qa);
                g_ctx.rep.d3dkmt_seg_nt = (uint32_t)st;
                if (st >= 0) {
                    g_ctx.rep.wddm_vram_mb   = (uint32_t)(seg.DedicatedVideoMemorySize >> 20);
                    g_ctx.rep.wddm_sysmem_mb = (uint32_t)(seg.DedicatedSystemMemorySize >> 20);
                    g_ctx.rep.wddm_shared_mb = (uint32_t)(seg.SharedSystemMemorySize >> 20);
                }

                zero_bytes(&g_ctx.kmt_umd, sizeof(g_ctx.kmt_umd));
                g_ctx.kmt_umd.Version = G7_KMTUMDVERSION_DX9;
                zero_bytes(&qa, sizeof(qa));
                qa.hAdapter = oa.hAdapter;
                qa.Type = G7_KMTQAITYPE_UMDRIVERNAME;
                qa.pPrivateDriverData = &g_ctx.kmt_umd;
                qa.PrivateDriverDataSize = (uint32_t)sizeof(g_ctx.kmt_umd);
                st = p_query(&qa);
                if (st >= 0 && g_ctx.kmt_umd.UmdFileName[0] != 0)
                    g_ctx.rep.d3dkmt_umd_dx9 = 1u;
                zero_bytes(&g_ctx.kmt_umd, sizeof(g_ctx.kmt_umd));

                ca.hAdapter = oa.hAdapter;
                p_close(&ca);
            }
            DeleteDC(hdc);
        }
    }

    /* 2. System32 dxgi.dll enumeration (explicit System32 path so app-local shims don't spoof WDDM) */
    {
        UINT slen = GetSystemDirectoryW(g_ctx.path_a, 480u);
        if (slen > 0u && slen < 480u) {
            static const WCHAR suffix[] = L"\\dxgi.dll";
            size_t pos = trim_trailing_sep(g_ctx.path_a, (size_t)slen);
            size_t i;
            HMODULE h_dxgi;
            for (i = 0; suffix[i] && pos + 1u < 520u; ++i)
                g_ctx.path_a[pos++] = suffix[i];
            g_ctx.path_a[pos] = 0;

            h_dxgi = LoadLibraryW(g_ctx.path_a);
            if (h_dxgi) {
                PFN_CreateDXGIFactory p_fac1 = NULL;
                PFN_CreateDXGIFactory p_fac0 = NULL;
                IDXGIFactory *fac = NULL;
                HRESULT hr = E_FAIL;

                load_proc(h_dxgi, "CreateDXGIFactory1", &p_fac1);
                load_proc(h_dxgi, "CreateDXGIFactory", &p_fac0);

                g_ctx.rep.dxgi_dll_ok = 1u;
                if (p_fac1) hr = p_fac1(&g_iid_dxgi_factory1, (void **)&fac);
                if (FAILED(hr) && p_fac0) hr = p_fac0(&g_iid_dxgi_factory, (void **)&fac);
                g_ctx.rep.dxgi_factory_hr = (uint32_t)hr;

                if (SUCCEEDED(hr) && fac) {
                    UINT a;
                    for (a = 0; a < 16u; ++a) {
                        IDXGIAdapter *ad = NULL;
                        HRESULT ahr = IDXGIFactory_EnumAdapters(fac, a, &ad);
                        if (FAILED(ahr) || !ad) break;
                        if (a == 0u) {
                            zero_bytes(&g_ctx.dxgi_desc, sizeof(g_ctx.dxgi_desc));
                            if (SUCCEEDED(IDXGIAdapter_GetDesc(ad, &g_ctx.dxgi_desc))) {
                                g_ctx.rep.dxgi_vendor    = g_ctx.dxgi_desc.VendorId;
                                g_ctx.rep.dxgi_device    = g_ctx.dxgi_desc.DeviceId;
                                g_ctx.rep.dxgi_vram_mb   = (uint32_t)((uint64_t)g_ctx.dxgi_desc.DedicatedVideoMemory >> 20);
                                g_ctx.rep.dxgi_shared_mb = (uint32_t)((uint64_t)g_ctx.dxgi_desc.SharedSystemMemory >> 20);
                            }
                            zero_bytes(&g_ctx.dxgi_desc, sizeof(g_ctx.dxgi_desc));
                        }
                        IDXGIAdapter_Release(ad);
                        ++g_ctx.rep.dxgi_adapters;
                    }
                    IDXGIFactory_Release(fac);
                }
                FreeLibrary(h_dxgi);
            }
            zero_bytes(g_ctx.path_a, sizeof(g_ctx.path_a));
        }
    }

    g_ctx.rep.wddm_detected = g_ctx.rep.d3dkmt_open_ok ? 1u : 0u;
}

/* ---- Subsystem 3: Normal Visible Probe Window ---- */

static LRESULT CALLBACK probe_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) {
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void pump_messages(void) {
    MSG msg;
    int budget = 64;
    while (budget-- > 0 && PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static HWND create_probe_window(ATOM *out_atom) {
    WNDCLASSEXW wc;
    RECT rc;
    DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    int x = 64, y = 64;
    HWND hwnd;

    zero_bytes(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_OWNDC | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = probe_wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hbrBackground = (HBRUSH)(uintptr_t)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"G7D3DProbeWnd";

    *out_atom = RegisterClassExW(&wc);
    if (!*out_atom) return NULL;

    rc.left = 0;
    rc.top = 0;
    rc.right = (LONG)G7D3D_RT_W;
    rc.bottom = (LONG)G7D3D_RT_H;
    AdjustWindowRectEx(&rc, style, FALSE, 0);

    if (g_ctx.rep.disp_w < 320u || g_ctx.rep.disp_h < 320u) {
        x = 0;
        y = 0;
    }

    hwnd = CreateWindowExW(WS_EX_TOPMOST, L"G7D3DProbeWnd", L"G7D3D",
                           style, x, y,
                           rc.right - rc.left, rc.bottom - rc.top,
                           NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) {
        UnregisterClassW(L"G7D3DProbeWnd", wc.hInstance);
        *out_atom = 0;
        return NULL;
    }

    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);
    pump_messages();

    {
        RECT wr, cr;
        if (GetWindowRect(hwnd, &wr)) {
            g_ctx.rep.wnd_w = (wr.right > wr.left) ? (uint32_t)(wr.right - wr.left) : 0u;
            g_ctx.rep.wnd_h = (wr.bottom > wr.top) ? (uint32_t)(wr.bottom - wr.top) : 0u;
        }
        if (GetClientRect(hwnd, &cr)) {
            g_ctx.rep.wnd_client_w = (cr.right > cr.left) ? (uint32_t)(cr.right - cr.left) : 0u;
            g_ctx.rep.wnd_client_h = (cr.bottom > cr.top) ? (uint32_t)(cr.bottom - cr.top) : 0u;
        }
        g_ctx.rep.wnd_ok = (g_ctx.rep.wnd_client_w == G7D3D_RT_W &&
                            g_ctx.rep.wnd_client_h == G7D3D_RT_H) ? 1u : 0u;
    }
    return hwnd;
}

/* ---- Subsystem 4: UxTheme, Visible Non-Client Frame & DWM Aero Probe ---- */

static void count_dib_region(const uint32_t *px, uint32_t stride_px,
                             uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                             uint32_t *out_changed, uint32_t *out_shades) {
    uint8_t luma_seen[32];
    uint32_t y, x, changed = 0, shades = 0;

    zero_bytes(luma_seen, sizeof(luma_seen));
    for (y = y0; y < y1; ++y) {
        for (x = x0; x < x1; ++x) {
            uint32_t rgb = px[y * stride_px + x] & 0x00FFFFFFu;
            if (rgb != G7D3D_DIB_SENTINEL) {
                uint32_t r = (rgb >> 16) & 0xFFu;
                uint32_t g = (rgb >> 8) & 0xFFu;
                uint32_t b = rgb & 0xFFu;
                uint32_t luma = (r * 77u + g * 150u + b * 29u) >> 8;
                ++changed;
                if (!(luma_seen[luma >> 3] & (uint8_t)(1u << (luma & 7u)))) {
                    luma_seen[luma >> 3] |= (uint8_t)(1u << (luma & 7u));
                    ++shades;
                }
            }
        }
    }
    *out_changed = changed;
    *out_shades = shades;
}

static void probe_uxtheme_and_nc_frame(HWND hwnd) {
    HMODULE h_ux;

    /* 1. UxTheme visual style status + offscreen WP_CAPTION draw evidence */
    h_ux = LoadLibraryW(L"uxtheme.dll");
    if (h_ux) {
        PFN_IsThemeActive p_active = NULL;
        PFN_IsAppThemed p_app = NULL;
        PFN_GetCurrentThemeName p_name = NULL;
        PFN_OpenThemeData p_open = NULL;
        PFN_CloseThemeData p_close = NULL;
        PFN_DrawThemeBackground p_draw = NULL;

        load_proc(h_ux, "IsThemeActive", &p_active);
        load_proc(h_ux, "IsAppThemed", &p_app);
        load_proc(h_ux, "GetCurrentThemeName", &p_name);
        load_proc(h_ux, "OpenThemeData", &p_open);
        load_proc(h_ux, "CloseThemeData", &p_close);
        load_proc(h_ux, "DrawThemeBackground", &p_draw);

        g_ctx.rep.uxtheme_dll = 1u;
        if (p_active) g_ctx.rep.theme_active = p_active() ? 1u : 0u;
        if (p_app) g_ctx.rep.theme_app = p_app() ? 1u : 0u;

        if (p_name) {
            HRESULT hr;
            zero_bytes(g_ctx.path_a, sizeof(g_ctx.path_a));
            zero_bytes(g_ctx.path_b, sizeof(g_ctx.path_b));
            zero_bytes(g_ctx.path_c, sizeof(g_ctx.path_c));
            hr = p_name(g_ctx.path_a, 512, g_ctx.path_b, 256, g_ctx.path_c, 256);
            g_ctx.rep.theme_name_hr = (uint32_t)hr;
            if (SUCCEEDED(hr) && g_ctx.path_a[0]) {
                size_t blen = 0;
                const WCHAR *bn = path_basename(g_ctx.path_a, wlen(g_ctx.path_a), &blen);
                if (wstr_ieq_lit(bn, blen, "aero.msstyles"))
                    g_ctx.rep.theme_is_aero = 1u;
            }
            zero_bytes(g_ctx.path_a, sizeof(g_ctx.path_a));
            zero_bytes(g_ctx.path_b, sizeof(g_ctx.path_b));
            zero_bytes(g_ctx.path_c, sizeof(g_ctx.path_c));
        }

        if (p_open && p_close && p_draw) {
            HTHEME ht = p_open(hwnd, L"WINDOW");
            if (ht) {
                HDC dc = CreateCompatibleDC(NULL);
                if (dc) {
                    BITMAPINFO bmi;
                    void *bits = NULL;
                    HBITMAP bmp;
                    zero_bytes(&bmi, sizeof(bmi));
                    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bmi.bmiHeader.biWidth = 64;
                    bmi.bmiHeader.biHeight = -32;
                    bmi.bmiHeader.biPlanes = 1;
                    bmi.bmiHeader.biBitCount = 32;
                    bmi.bmiHeader.biCompression = BI_RGB;
                    bmp = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
                    if (bmp && bits) {
                        HGDIOBJ old = SelectObject(dc, bmp);
                        if (old && old != HGDI_ERROR) {
                            uint32_t *px = (uint32_t *)bits;
                            uint32_t i;
                            RECT rc;
                            HRESULT dhr;
                            for (i = 0; i < 64u * 32u; ++i) px[i] = G7D3D_DIB_SENTINEL;
                            rc.left = 0; rc.top = 0; rc.right = 64; rc.bottom = 32;
                            dhr = p_draw(ht, dc, G7D3D_WP_CAPTION, G7D3D_CS_ACTIVE, &rc, NULL);
                            GdiFlush();
                            if (SUCCEEDED(dhr)) {
                                count_dib_region(px, 64u, 0u, 0u, 64u, 32u,
                                                 &g_ctx.rep.theme_draw_changed,
                                                 &g_ctx.rep.theme_draw_shades);
                                if (g_ctx.rep.theme_draw_changed >= 256u &&
                                    g_ctx.rep.theme_draw_shades >= 1u) {
                                    g_ctx.rep.theme_draw_ok = 1u;
                                }
                            }
                            SelectObject(dc, old);
                        }
                        DeleteObject(bmp);
                    }
                    DeleteDC(dc);
                }
                p_close(ht);
            }
        }
        FreeLibrary(h_ux);
    }

    /* 2. PrintWindow non-client frame draw check strictly on our own probe window */
    {
        RECT wr;
        POINT cl_origin;
        cl_origin.x = 0;
        cl_origin.y = 0;
        if (GetWindowRect(hwnd, &wr) && ClientToScreen(hwnd, &cl_origin)) {
            int ww = wr.right - wr.left;
            int wh = wr.bottom - wr.top;
            int cap_h = cl_origin.y - wr.top;
            int border_x = cl_origin.x - wr.left;
            if (ww >= 64 && ww <= 512 && wh >= 64 && wh <= 512 && cap_h >= 8) {
                HDC dc = CreateCompatibleDC(NULL);
                if (dc) {
                    BITMAPINFO bmi;
                    void *bits = NULL;
                    HBITMAP bmp;
                    zero_bytes(&bmi, sizeof(bmi));
                    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bmi.bmiHeader.biWidth = ww;
                    bmi.bmiHeader.biHeight = -wh;
                    bmi.bmiHeader.biPlanes = 1;
                    bmi.bmiHeader.biBitCount = 32;
                    bmi.bmiHeader.biCompression = BI_RGB;
                    bmp = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
                    if (bmp && bits) {
                        HGDIOBJ old = SelectObject(dc, bmp);
                        if (old && old != HGDI_ERROR) {
                            uint32_t *px = (uint32_t *)bits;
                            uint32_t total = (uint32_t)ww * (uint32_t)wh;
                            uint32_t i;
                            BOOL pw;
                            for (i = 0; i < total; ++i) px[i] = G7D3D_DIB_SENTINEL;
                            pw = PrintWindow(hwnd, dc, 0);
                            GdiFlush();
                            if (pw) {
                                uint32_t x0 = (border_x > 0 && border_x < ww / 2) ? (uint32_t)border_x : 4u;
                                uint32_t x1 = ((uint32_t)ww > x0 + 4u) ? ((uint32_t)ww - x0) : (uint32_t)ww;
                                uint32_t y0 = 4u;
                                uint32_t y1 = (cap_h > 6) ? (uint32_t)(cap_h - 2) : (uint32_t)cap_h;
                                if (y1 > (uint32_t)wh) y1 = (uint32_t)wh;
                                if (y1 > y0 && x1 > x0) {
                                    count_dib_region(px, (uint32_t)ww, x0, y0, x1, y1,
                                                     &g_ctx.rep.win_nc_changed,
                                                     &g_ctx.rep.win_nc_shades);
                                    if (g_ctx.rep.win_nc_changed >= 64u &&
                                        g_ctx.rep.win_nc_shades >= 1u) {
                                        g_ctx.rep.win_nc_draw_ok = 1u;
                                    }
                                }
                            }
                            SelectObject(dc, old);
                        }
                        DeleteObject(bmp);
                    }
                    DeleteDC(dc);
                }
            }
        }
    }
}

static HRESULT query_dwm_timing(PFN_DwmGetCompositionTimingInfo p_timing, HWND hwnd, DWM_TIMING_INFO *ti) {
    HRESULT hr;
    zero_bytes(ti, sizeof(*ti));
    ti->cbSize = (UINT32)sizeof(*ti);
    hr = p_timing(NULL, ti);
    if (FAILED(hr) && hwnd) {
        zero_bytes(ti, sizeof(*ti));
        ti->cbSize = (UINT32)sizeof(*ti);
        hr = p_timing(hwnd, ti);
    }
    return hr;
}

static void probe_dwm(HWND hwnd) {
    HMODULE h_dwm = LoadLibraryW(L"dwmapi.dll");
    if (h_dwm) {
        PFN_DwmIsCompositionEnabled p_enabled = NULL;
        PFN_DwmGetWindowAttribute p_attr = NULL;
        PFN_DwmGetColorizationColor p_color = NULL;
        PFN_DwmGetCompositionTimingInfo p_timing = NULL;
        PFN_DwmFlush p_flush = NULL;

        load_proc(h_dwm, "DwmIsCompositionEnabled", &p_enabled);
        load_proc(h_dwm, "DwmGetWindowAttribute", &p_attr);
        load_proc(h_dwm, "DwmGetColorizationColor", &p_color);
        load_proc(h_dwm, "DwmGetCompositionTimingInfo", &p_timing);
        load_proc(h_dwm, "DwmFlush", &p_flush);

        g_ctx.rep.dwm_dll = 1u;

        if (p_enabled) {
            BOOL en = FALSE;
            HRESULT hr = p_enabled(&en);
            g_ctx.rep.dwm_enabled_hr = (uint32_t)hr;
            if (SUCCEEDED(hr) && en) g_ctx.rep.dwm_enabled = 1u;
        }

        if (p_attr) {
            BOOL nc = FALSE;
            RECT ext, cap;
            HRESULT hr;

            hr = p_attr(hwnd, DWMWA_NCRENDERING_ENABLED, &nc, (DWORD)sizeof(nc));
            g_ctx.rep.dwm_nc_hr = (uint32_t)hr;
            if (SUCCEEDED(hr) && nc) g_ctx.rep.dwm_nc_enabled = 1u;

            zero_bytes(&ext, sizeof(ext));
            hr = p_attr(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext, (DWORD)sizeof(ext));
            g_ctx.rep.dwm_ext_hr = (uint32_t)hr;
            if (SUCCEEDED(hr)) {
                g_ctx.rep.dwm_ext_w = (ext.right > ext.left) ? (uint32_t)(ext.right - ext.left) : 0u;
                g_ctx.rep.dwm_ext_h = (ext.bottom > ext.top) ? (uint32_t)(ext.bottom - ext.top) : 0u;
            }

            zero_bytes(&cap, sizeof(cap));
            hr = p_attr(hwnd, DWMWA_CAPTION_BUTTON_BOUNDS, &cap, (DWORD)sizeof(cap));
            g_ctx.rep.dwm_capbtn_hr = (uint32_t)hr;
            if (SUCCEEDED(hr)) {
                g_ctx.rep.dwm_capbtn_w = (cap.right > cap.left) ? (uint32_t)(cap.right - cap.left) : 0u;
                g_ctx.rep.dwm_capbtn_h = (cap.bottom > cap.top) ? (uint32_t)(cap.bottom - cap.top) : 0u;
            }
        }

        if (p_color) {
            DWORD argb = 0;
            BOOL opaque = FALSE;
            HRESULT hr = p_color(&argb, &opaque);
            g_ctx.rep.dwm_color_hr = (uint32_t)hr;
            if (SUCCEEDED(hr)) {
                g_ctx.rep.dwm_color_argb = argb;
                g_ctx.rep.dwm_opaque = opaque ? 1u : 0u;
            }
        }

        if (p_timing && g_ctx.rep.dwm_enabled) {
            HRESULT hr1 = query_dwm_timing(p_timing, hwnd, &g_ctx.dwm_ti1);
            HRESULT hr2 = hr1;
            if (SUCCEEDED(hr1)) {
                InvalidateRect(hwnd, NULL, TRUE);
                UpdateWindow(hwnd);
                pump_messages();
                if (p_flush) {
                    p_flush();
                    p_flush();
                } else {
                    Sleep(40);
                }
                hr2 = query_dwm_timing(p_timing, hwnd, &g_ctx.dwm_ti2);
            }
            g_ctx.rep.dwm_timing_hr = (uint32_t)hr2;
            if (SUCCEEDED(hr1) && SUCCEEDED(hr2)) {
                g_ctx.rep.dwm_timing_ok = 1u;
                if (g_ctx.dwm_ti2.rateRefresh.uiDenominator > 0u) {
                    g_ctx.rep.dwm_refresh_hz =
                        (g_ctx.dwm_ti2.rateRefresh.uiNumerator +
                         g_ctx.dwm_ti2.rateRefresh.uiDenominator / 2u) /
                        g_ctx.dwm_ti2.rateRefresh.uiDenominator;
                }
                if (g_ctx.dwm_ti2.rateCompose.uiDenominator > 0u) {
                    g_ctx.rep.dwm_compose_hz =
                        (g_ctx.dwm_ti2.rateCompose.uiNumerator +
                         g_ctx.dwm_ti2.rateCompose.uiDenominator / 2u) /
                        g_ctx.dwm_ti2.rateCompose.uiDenominator;
                }
                g_ctx.rep.dwm_refresh_cnt = g_ctx.dwm_ti2.cRefresh;
                if (g_ctx.dwm_ti2.cRefresh >= g_ctx.dwm_ti1.cRefresh) {
                    g_ctx.rep.dwm_refresh_delta = g_ctx.dwm_ti2.cRefresh - g_ctx.dwm_ti1.cRefresh;
                }
                g_ctx.rep.dwm_pixels_drawn = (g_ctx.dwm_ti2.cPixelsDrawn > 0u) ? 1u : 0u;
            }
        } else if (p_timing) {
            HRESULT hr = query_dwm_timing(p_timing, hwnd, &g_ctx.dwm_ti1);
            g_ctx.rep.dwm_timing_hr = (uint32_t)hr;
        }

        FreeLibrary(h_dwm);
    }

    {
        uint32_t frame_ok = (g_ctx.rep.dwm_ext_w >= G7D3D_RT_W &&
                             g_ctx.rep.dwm_ext_h >= G7D3D_RT_H &&
                             g_ctx.rep.dwm_capbtn_w > 0u &&
                             g_ctx.rep.dwm_capbtn_h > 0u) ? 1u : 0u;
        g_ctx.rep.dwm_composed = (g_ctx.rep.dwm_enabled &&
                                  g_ctx.rep.dwm_nc_enabled &&
                                  frame_ok) ? 1u : 0u;
        g_ctx.rep.aero_basic_ok = (g_ctx.rep.theme_active &&
                                   g_ctx.rep.theme_is_aero &&
                                   g_ctx.rep.theme_draw_ok &&
                                   g_ctx.rep.win_nc_draw_ok) ? 1u : 0u;
        g_ctx.rep.aero_glass_ok = (g_ctx.rep.dwm_composed &&
                                   g_ctx.rep.theme_active &&
                                   g_ctx.rep.theme_is_aero &&
                                   g_ctx.rep.theme_draw_ok) ? 1u : 0u;
    }
}

/* ---- Direct3D pixel decode & readback verification helpers ---- */

static int decode_d3d_pixel(D3DFORMAT fmt, const uint8_t *row, uint32_t x,
                            uint8_t *r, uint8_t *g, uint8_t *b, uint32_t *tol) {
    if (fmt == D3DFMT_X8R8G8B8 || fmt == D3DFMT_A8R8G8B8) {
        uint32_t px = ((const uint32_t *)row)[x];
        *r = (uint8_t)((px >> 16) & 0xFFu);
        *g = (uint8_t)((px >> 8) & 0xFFu);
        *b = (uint8_t)(px & 0xFFu);
        *tol = 4u;
        return 1;
    }
    if (fmt == D3DFMT_A8B8G8R8 || fmt == D3DFMT_X8B8G8R8) {
        uint32_t px = ((const uint32_t *)row)[x];
        *r = (uint8_t)(px & 0xFFu);
        *g = (uint8_t)((px >> 8) & 0xFFu);
        *b = (uint8_t)((px >> 16) & 0xFFu);
        *tol = 4u;
        return 1;
    }
    if (fmt == D3DFMT_A2R10G10B10) {
        uint32_t px = ((const uint32_t *)row)[x];
        *r = (uint8_t)((px >> 22) & 0xFFu);
        *g = (uint8_t)((px >> 12) & 0xFFu);
        *b = (uint8_t)((px >> 2) & 0xFFu);
        *tol = 4u;
        return 1;
    }
    if (fmt == D3DFMT_R5G6B5) {
        uint16_t px = ((const uint16_t *)row)[x];
        uint32_t r5 = (px >> 11) & 0x1Fu;
        uint32_t g6 = (px >> 5) & 0x3Fu;
        uint32_t b5 = px & 0x1Fu;
        *r = (uint8_t)((r5 << 3) | (r5 >> 2));
        *g = (uint8_t)((g6 << 2) | (g6 >> 4));
        *b = (uint8_t)((b5 << 3) | (b5 >> 2));
        *tol = 12u;
        return 1;
    }
    if (fmt == D3DFMT_X1R5G5B5 || fmt == D3DFMT_A1R5G5B5) {
        uint16_t px = ((const uint16_t *)row)[x];
        uint32_t r5 = (px >> 10) & 0x1Fu;
        uint32_t g5 = (px >> 5) & 0x1Fu;
        uint32_t b5 = px & 0x1Fu;
        *r = (uint8_t)((r5 << 3) | (r5 >> 2));
        *g = (uint8_t)((g5 << 3) | (g5 >> 2));
        *b = (uint8_t)((b5 << 3) | (b5 >> 2));
        *tol = 12u;
        return 1;
    }
    return 0;
}

static uint32_t u8_abs_diff(uint8_t a, uint8_t b) {
    return (a >= b) ? (uint32_t)(a - b) : (uint32_t)(b - a);
}

static HRESULT verify_backbuffer_pixels(IDirect3DDevice9 *dev,
                                        const G7_PX_EXPECT *pts, uint32_t npts,
                                        uint32_t *out_fmt, uint32_t *out_match) {
    IDirect3DSurface9 *bb = NULL;
    IDirect3DSurface9 *sys = NULL;
    D3DSURFACE_DESC desc;
    D3DLOCKED_RECT lr;
    HRESULT hr;
    uint32_t i, matched = 0;

    *out_match = 0u;
    if (out_fmt) *out_fmt = 0u;

    hr = IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    if (FAILED(hr) || !bb) return FAILED(hr) ? hr : E_FAIL;

    zero_bytes(&desc, sizeof(desc));
    hr = IDirect3DSurface9_GetDesc(bb, &desc);
    if (FAILED(hr)) goto done;
    if (out_fmt) *out_fmt = (uint32_t)desc.Format;
    if (desc.Width < G7D3D_RT_W || desc.Height < G7D3D_RT_H) {
        hr = E_FAIL;
        goto done;
    }

    hr = IDirect3DDevice9_CreateOffscreenPlainSurface(
        dev, desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &sys, NULL);
    if (FAILED(hr) || !sys) {
        if (SUCCEEDED(hr)) hr = E_FAIL;
        goto done;
    }

    hr = IDirect3DDevice9_GetRenderTargetData(dev, bb, sys);
    if (FAILED(hr)) goto done;

    zero_bytes(&lr, sizeof(lr));
    hr = IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY);
    if (FAILED(hr) || !lr.pBits || lr.Pitch <= 0) {
        if (SUCCEEDED(hr)) hr = E_FAIL;
        goto done;
    }

    for (i = 0; i < npts; ++i) {
        const uint8_t *row;
        uint8_t r = 0, g = 0, b = 0;
        uint32_t tol = 0;
        if (pts[i].x >= desc.Width || pts[i].y >= desc.Height) continue;
        row = ((const uint8_t *)lr.pBits) + (size_t)pts[i].y * (size_t)lr.Pitch;
        if (!decode_d3d_pixel(desc.Format, row, pts[i].x, &r, &g, &b, &tol))
            continue;
        if (u8_abs_diff(r, pts[i].r) <= tol &&
            u8_abs_diff(g, pts[i].g) <= tol &&
            u8_abs_diff(b, pts[i].b) <= tol) {
            ++matched;
        }
    }

    IDirect3DSurface9_UnlockRect(sys);
    *out_match = matched;

done:
    if (sys) IDirect3DSurface9_Release(sys);
    if (bb) IDirect3DSurface9_Release(bb);
    return hr;
}

static void setup_common_d3d_states(IDirect3DDevice9 *dev) {
    D3DVIEWPORT9 vp;
    vp.X = 0;
    vp.Y = 0;
    vp.Width = G7D3D_RT_W;
    vp.Height = G7D3D_RT_H;
    vp.MinZ = 0.0f;
    vp.MaxZ = 1.0f;
    IDirect3DDevice9_SetViewport(dev, &vp);

    IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, D3DZB_FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_TWOSIDEDSTENCILMODE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_SCISSORTESTENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0x0Fu);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_SRGBWRITEENABLE, FALSE);
    IDirect3DDevice9_SetTexture(dev, 0, NULL);
    IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
}

static void classify_d3d9_origin(HMODULE h_d3d9) {
    DWORD mlen, elen;
    UINT slen;
    const WCHAR *mp, *ep, *sp, *mbn;
    size_t mp_len, mp_dir, mbn_len, sp_len, ep_dir;

    zero_bytes(g_ctx.path_a, sizeof(g_ctx.path_a));
    zero_bytes(g_ctx.path_b, sizeof(g_ctx.path_b));
    zero_bytes(g_ctx.path_c, sizeof(g_ctx.path_c));

    mlen = GetModuleFileNameW(h_d3d9, g_ctx.path_a, 512u);
    if (mlen == 0u || mlen >= 512u) goto clear;

    mp = strip_ext_prefix(g_ctx.path_a);
    mp_len = wlen(mp);
    mp_dir = path_dir_len(mp, mp_len);
    mbn = path_basename(mp, mp_len, &mbn_len);

    slen = GetSystemDirectoryW(g_ctx.path_b, 512u);
    if (slen > 0u && slen < 512u) {
        sp = strip_ext_prefix(g_ctx.path_b);
        sp_len = trim_trailing_sep(sp, wlen(sp));
        if (wstr_ieq_n(mp, mp_dir, sp, sp_len) &&
            wstr_ieq_lit(mbn, mbn_len, "d3d9.dll")) {
            g_ctx.rep.d3d9_system = 1u;
        }
    }

    if (!g_ctx.rep.d3d9_system) {
        elen = GetModuleFileNameW(NULL, g_ctx.path_c, 512u);
        if (elen > 0u && elen < 512u) {
            ep = strip_ext_prefix(g_ctx.path_c);
            ep_dir = path_dir_len(ep, wlen(ep));
            if (ep_dir > 0u && wstr_ieq_n(mp, mp_dir, ep, ep_dir)) {
                g_ctx.rep.d3d9_applocal = 1u;
            }
        }
    }

clear:
    zero_bytes(g_ctx.path_a, sizeof(g_ctx.path_a));
    zero_bytes(g_ctx.path_b, sizeof(g_ctx.path_b));
    zero_bytes(g_ctx.path_c, sizeof(g_ctx.path_c));
}

static uint32_t detect_sw_renderer_ident(const D3DADAPTER_IDENTIFIER9 *id) {
    static const char *const sw_tokens[] = {
        "g7umd", "swiftshader", "llvmpipe", "lavapipe", "softpipe",
        "microsoft basic render", "warp", "gdi generic", "reference rasterizer"
    };
    size_t i;
    if (id->VendorId == G7D3D_MS_VENDOR_ID && id->DeviceId == G7D3D_MS_WARP_DEV_ID)
        return 1u;
    for (i = 0; i < sizeof(sw_tokens) / sizeof(sw_tokens[0]); ++i) {
        if (ascii_contains_ci(id->Driver, sizeof(id->Driver), sw_tokens[i]) ||
            ascii_contains_ci(id->Description, sizeof(id->Description), sw_tokens[i])) {
            return 1u;
        }
    }
    return 0u;
}

/* ---- Subsystems 5 & 6: Direct3D 9 HAL & Direct3D 9Ex Probe ---- */

/* Full-screen XYZRHW quad. At Win7 D3D9 integer pixel centers the two
 * texels on each axis are centered at 32 and 96, with a 50/50 mix at 64. */
static HRESULT probe_linear_filter(IDirect3DDevice9 *dev, uint32_t *match) {
    struct tex_vertex { float x, y, z, rhw, u, v; };
    static const struct tex_vertex quad[] = {
        {0, 0, 0.5f, 1, 0, 0}, {128, 0, 0.5f, 1, 1, 0},
        {0, 128, 0.5f, 1, 0, 1}, {128, 128, 0.5f, 1, 1, 1}
    };
    static const G7_PX_EXPECT samples[] = {
        {32, 32, 255, 0, 0}, {96, 32, 0, 255, 0},
        {32, 96, 0, 0, 255}, {96, 96, 255, 255, 255},
        {64, 32, 128, 128, 0}, {32, 64, 128, 0, 128},
        {64, 64, 128, 128, 128}
    };
    IDirect3DTexture9 *tex = NULL;
    D3DLOCKED_RECT lr;
    HRESULT hr = IDirect3DDevice9_CreateTexture(dev, 2, 2, 1, 0, D3DFMT_A8R8G8B8,
                                                 D3DPOOL_MANAGED, &tex, NULL);
    if (FAILED(hr) || !tex) return FAILED(hr) ? hr : E_FAIL;
#define G7_FILTER_STEP(call) do { hr = (call); if (FAILED(hr)) goto done; } while (0)
    G7_FILTER_STEP(IDirect3DTexture9_LockRect(tex, 0, &lr, NULL, 0));
    if (!lr.pBits || lr.Pitch < 8) {
        IDirect3DTexture9_UnlockRect(tex, 0);
        hr = E_FAIL;
        goto done;
    }
    DWORD *row = (DWORD *)lr.pBits;
    row[0] = 0xffff0000u; row[1] = 0xff00ff00u;
    row = (DWORD *)((BYTE *)lr.pBits + lr.Pitch);
    row[0] = 0xff0000ffu; row[1] = 0xffffffffu;
    G7_FILTER_STEP(IDirect3DTexture9_UnlockRect(tex, 0));
    setup_common_d3d_states(dev);
    G7_FILTER_STEP(IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX1));
    G7_FILTER_STEP(IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)tex));
    G7_FILTER_STEP(IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE));
    G7_FILTER_STEP(IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR));
    G7_FILTER_STEP(IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR));
    G7_FILTER_STEP(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff102030u, 1, 0));
    G7_FILTER_STEP(IDirect3DDevice9_BeginScene(dev));
    hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, quad, sizeof(quad[0]));
    HRESULT end = IDirect3DDevice9_EndScene(dev);
    if (FAILED(hr)) goto done;
    if (FAILED(end)) { hr = end; goto done; }
    G7_FILTER_STEP(verify_backbuffer_pixels(dev, samples, 7, NULL, match));
    D3DCAPS9 caps;
    if (SUCCEEDED(IDirect3DDevice9_GetDeviceCaps(dev, &caps)) && caps.MaxAnisotropy >= 2 &&
        (caps.TextureFilterCaps & D3DPTFILTERCAPS_MINFANISOTROPIC) &&
        GetModuleHandleW(L"g7umd.dll")) {
        /* At pixel (1,1) the long axis covers two texels, centered on
         * red. Only the second footprint sample includes green or blue. */
        static const G7_PX_EXPECT ref[] = {
            {1, 1, 191, 64, 0}, {1, 1, 191, 0, 64}, {1, 1, 255, 0, 0}
        };
        G7_FILTER_STEP(IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP));
        G7_FILTER_STEP(IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP));
        G7_FILTER_STEP(IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_ANISOTROPIC));
        for (unsigned i = 0; i < 3; ++i) {
            struct tex_vertex stretch[4];
            for (unsigned j = 0; j < 4; ++j) {
                stretch[j] = quad[j];
                stretch[j].u = i == 1 ? .25f : quad[j].x - .75f;
                stretch[j].v = i == 1 ? quad[j].y - .75f : .25f;
            }
            G7_FILTER_STEP(IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAXANISOTROPY, i == 2 ? 1u : 2u));
            G7_FILTER_STEP(IDirect3DDevice9_BeginScene(dev));
            hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, stretch, sizeof(stretch[0]));
            end = IDirect3DDevice9_EndScene(dev);
            if (FAILED(hr)) goto done;
            if (FAILED(end)) { hr = end; goto done; }
            uint32_t hits = 0;
            G7_FILTER_STEP(verify_backbuffer_pixels(dev, ref+i, 1, NULL, &hits));
            g_ctx.rep.aniso_match += hits;
        }
        G7_FILTER_STEP(IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR));
    }
    hr = IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
done:
    IDirect3DDevice9_SetTexture(dev, 0, NULL);
    IDirect3DTexture9_Release(tex);
    return hr;
#undef G7_FILTER_STEP
}

static void probe_depth_stencil(IDirect3D9 *d3d, IDirect3DDevice9 *dev, D3DFORMAT disp_fmt) {
    IDirect3DSurface9 *bb = NULL;
    IDirect3DSurface9 *orig_ds = NULL;
    IDirect3DSurface9 *ds24s8 = NULL;
    IDirect3DSurface9 *ds16 = NULL;
    D3DSURFACE_DESC bb_desc;
    HRESULT hr;
    int in_scene = 0;

    zero_bytes(&bb_desc, sizeof(bb_desc));
    hr = IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    if (FAILED(hr) || !bb) {
        g_ctx.rep.d3d9_depth_hr = (uint32_t)(FAILED(hr) ? hr : E_FAIL);
        return;
    }
    hr = IDirect3DSurface9_GetDesc(bb, &bb_desc);
    IDirect3DSurface9_Release(bb);
    bb = NULL;
    if (FAILED(hr) || bb_desc.Width < G7D3D_RT_W || bb_desc.Height < G7D3D_RT_H) {
        g_ctx.rep.d3d9_depth_hr = (uint32_t)(FAILED(hr) ? hr : E_FAIL);
        return;
    }

    hr = IDirect3D9_CheckDeviceFormat(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, disp_fmt,
                                      D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_SURFACE, D3DFMT_D24S8);
    if (SUCCEEDED(hr)) {
        hr = IDirect3D9_CheckDepthStencilMatch(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
                                               disp_fmt, bb_desc.Format, D3DFMT_D24S8);
    }
    g_ctx.rep.d3d9_depth_d24s8_hr = (uint32_t)hr;

    hr = IDirect3D9_CheckDeviceFormat(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, disp_fmt,
                                      D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_SURFACE, D3DFMT_D16);
    if (SUCCEEDED(hr)) {
        hr = IDirect3D9_CheckDepthStencilMatch(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
                                               disp_fmt, bb_desc.Format, D3DFMT_D16);
    }
    g_ctx.rep.d3d9_depth_d16_hr = (uint32_t)hr;

    if (g_ctx.rep.d3d9_depth_d24s8_hr != (uint32_t)S_OK) {
        g_ctx.rep.d3d9_depth_hr = g_ctx.rep.d3d9_depth_d24s8_hr;
        return;
    }
    if (g_ctx.rep.d3d9_depth_d16_hr != (uint32_t)S_OK) {
        g_ctx.rep.d3d9_depth_hr = g_ctx.rep.d3d9_depth_d16_hr;
        return;
    }

    if (FAILED(IDirect3DDevice9_GetDepthStencilSurface(dev, &orig_ds)))
        orig_ds = NULL;

#define G7_DS_STEP(call) do { hr = (call); if (FAILED(hr)) goto done; } while (0)
    G7_DS_STEP(IDirect3DDevice9_CreateDepthStencilSurface(
        dev, bb_desc.Width, bb_desc.Height, D3DFMT_D24S8,
        D3DMULTISAMPLE_NONE, 0, TRUE, &ds24s8, NULL));
    G7_DS_STEP(IDirect3DDevice9_CreateDepthStencilSurface(
        dev, bb_desc.Width, bb_desc.Height, D3DFMT_D16,
        D3DMULTISAMPLE_NONE, 0, TRUE, &ds16, NULL));

    G7_DS_STEP(IDirect3DDevice9_SetDepthStencilSurface(dev, ds24s8));
    setup_common_d3d_states(dev);
    G7_DS_STEP(IDirect3DDevice9_SetVertexShader(dev, NULL));
    G7_DS_STEP(IDirect3DDevice9_SetPixelShader(dev, NULL));
    G7_DS_STEP(IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE));

    /* Clear color, depth=1.0, stencil=1 across full 128x128 surface. */
    G7_DS_STEP(IDirect3DDevice9_Clear(
        dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL,
        G7D3D_DS_BG_ARGB, 1.0f, 1u));

    /* Scene 1: Q1 (D24S8 near-before-far) + Q2 (D24S8 ZWRITEENABLE=FALSE). */
    G7_DS_STEP(IDirect3DDevice9_BeginScene(dev));
    in_scene = 1;
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, D3DZB_TRUE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZFUNC, D3DCMP_LESS));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILENABLE, FALSE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0x0Fu));

    G7_DS_STEP(IDirect3DDevice9_DrawPrimitiveUP(
        dev, D3DPT_TRIANGLELIST, 2u, g_ds_q1_near, (UINT)sizeof(G7_FF_VERTEX)));
    G7_DS_STEP(IDirect3DDevice9_DrawPrimitiveUP(
        dev, D3DPT_TRIANGLELIST, 2u, g_ds_q1_far, (UINT)sizeof(G7_FF_VERTEX)));

    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE));
    G7_DS_STEP(IDirect3DDevice9_DrawPrimitiveUP(
        dev, D3DPT_TRIANGLELIST, 2u, g_ds_q2_nozw, (UINT)sizeof(G7_FF_VERTEX)));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE));
    G7_DS_STEP(IDirect3DDevice9_DrawPrimitiveUP(
        dev, D3DPT_TRIANGLELIST, 2u, g_ds_q2_deep, (UINT)sizeof(G7_FF_VERTEX)));

    G7_DS_STEP(IDirect3DDevice9_EndScene(dev));
    in_scene = 0;

    /* Depth-only clear must preserve stencil=1 and Q1/Q2 colors. */
    G7_DS_STEP(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_ZBUFFER, 0u, 1.0f, 0u));

    /* Scene 2: Q3 (COLORWRITEENABLE=0 Z blocker + two-sided stencil + asymmetric LESS test). */
    G7_DS_STEP(IDirect3DDevice9_BeginScene(dev));
    in_scene = 1;
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0u));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, D3DZB_TRUE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZFUNC, D3DCMP_LESS));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILENABLE, FALSE));
    G7_DS_STEP(IDirect3DDevice9_DrawPrimitiveUP(
        dev, D3DPT_TRIANGLELIST, 2u, g_ds_q3_block, (UINT)sizeof(G7_FF_VERTEX)));

    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILENABLE, TRUE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_TWOSIDEDSTENCILMODE, TRUE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILREF, 1u));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILMASK, 0xFFu));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILWRITEMASK, 0xFFu));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILFUNC, D3DCMP_ALWAYS));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILPASS, D3DSTENCILOP_INCRSAT));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_CCW_STENCILFUNC, D3DCMP_ALWAYS));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_CCW_STENCILFAIL, D3DSTENCILOP_KEEP));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_CCW_STENCILZFAIL, D3DSTENCILOP_KEEP));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_CCW_STENCILPASS, D3DSTENCILOP_ZERO));

    G7_DS_STEP(IDirect3DDevice9_DrawPrimitiveUP(
        dev, D3DPT_TRIANGLELIST, 2u, g_ds_q3_cw, (UINT)sizeof(G7_FF_VERTEX)));
    G7_DS_STEP(IDirect3DDevice9_DrawPrimitiveUP(
        dev, D3DPT_TRIANGLELIST, 2u, g_ds_q3_ccw, (UINT)sizeof(G7_FF_VERTEX)));

    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0x0Fu));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, D3DZB_FALSE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_TWOSIDEDSTENCILMODE, FALSE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILFUNC, D3DCMP_LESS));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILREF, 1u));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILWRITEMASK, 0u));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILPASS, D3DSTENCILOP_KEEP));
    G7_DS_STEP(IDirect3DDevice9_DrawPrimitiveUP(
        dev, D3DPT_TRIANGLELIST, 2u, g_ds_q3_fill, (UINT)sizeof(G7_FF_VERTEX)));

    G7_DS_STEP(IDirect3DDevice9_EndScene(dev));
    in_scene = 0;

    /* Scene 3: Q4 (switch to D16, clear Z only, near-before-far). */
    G7_DS_STEP(IDirect3DDevice9_SetDepthStencilSurface(dev, ds16));
    G7_DS_STEP(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_ZBUFFER, 0u, 1.0f, 0u));

    G7_DS_STEP(IDirect3DDevice9_BeginScene(dev));
    in_scene = 1;
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILENABLE, FALSE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_TWOSIDEDSTENCILMODE, FALSE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, D3DZB_TRUE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZFUNC, D3DCMP_LESS));
    G7_DS_STEP(IDirect3DDevice9_SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0x0Fu));

    G7_DS_STEP(IDirect3DDevice9_DrawPrimitiveUP(
        dev, D3DPT_TRIANGLELIST, 2u, g_ds_q4_near, (UINT)sizeof(G7_FF_VERTEX)));
    G7_DS_STEP(IDirect3DDevice9_DrawPrimitiveUP(
        dev, D3DPT_TRIANGLELIST, 2u, g_ds_q4_far, (UINT)sizeof(G7_FF_VERTEX)));

    G7_DS_STEP(IDirect3DDevice9_EndScene(dev));
    in_scene = 0;

    G7_DS_STEP(verify_backbuffer_pixels(
        dev, g_ds_expect, G7D3D_DEPTH_SAMPLES, NULL, &g_ctx.rep.d3d9_depth_px_match));
    hr = IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
    pump_messages();

done:
    if (in_scene)
        IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_SetDepthStencilSurface(dev, orig_ds);
    setup_common_d3d_states(dev);
    if (ds16) IDirect3DSurface9_Release(ds16);
    if (ds24s8) IDirect3DSurface9_Release(ds24s8);
    if (orig_ds) IDirect3DSurface9_Release(orig_ds);

    g_ctx.rep.d3d9_depth_hr = (uint32_t)hr;
    g_ctx.rep.d3d9_depth_ok = (hr == S_OK &&
                               g_ctx.rep.d3d9_depth_d24s8_hr == (uint32_t)S_OK &&
                               g_ctx.rep.d3d9_depth_d16_hr == (uint32_t)S_OK &&
                               g_ctx.rep.d3d9_depth_px_match == G7D3D_DEPTH_SAMPLES) ? 1u : 0u;
#undef G7_DS_STEP
}

/* vs_2_0 requires one static branch level. Run both sides with the
 * same PS, declaration and constants as the pinned program. This distinct
 * VS must use the driver fallback without submitting a native batch. */
static uint32_t check_vertex_branches(IDirect3DDevice9 *dev) {
    static const DWORD code[] = {
        0xFFFE0200u,
        0x0200001Fu, 0x80000000u, 0x900F0000u, /* dcl_position v0 */
        0x0200001Fu, 0x8000000Au, 0x900F0001u, /* dcl_color v1 */
        0x01000028u, 0xE0E40800u,              /* if b0 */
        0x03000005u, 0xC00F0000u, 0x90E40000u, 0xA0E40000u, /* mul oPos,v0,c0 */
        0x0000002Au,                           /* else */
        0x02000001u, 0xC00F0000u, 0x90E40000u, /* mov oPos,v0 */
        0x0000002Bu,                           /* endif */
        0x02000001u, 0xD00F0000u, 0x90E40001u, /* mov oD0,v1 */
        0x0000FFFFu
    };
    IDirect3DVertexShader9 *vs = NULL;
    uint32_t passes = 0;
    HRESULT hr = IDirect3DDevice9_CreateVertexShader(dev, code, &vs);
    if (FAILED(hr) || !vs) return 0;
    hr = IDirect3DDevice9_SetVertexShader(dev, vs);
    for (BOOL scale = FALSE; scale <= TRUE && SUCCEEDED(hr); ++scale) {
        G7_PX_EXPECT expected[] = {g_sh_expect[0], g_sh_expect[1]};
        uint32_t match = 0;
        if (!scale) {
            expected[1] = expected[0];
            expected[1].x = expected[1].y = 8u;
        }
        hr = IDirect3DDevice9_SetVertexShaderConstantB(dev, 0, &scale, 1);
        if (SUCCEEDED(hr)) hr = IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET,
                                                       G7D3D_SH_BG_ARGB, 1.0f, 0);
        if (SUCCEEDED(hr)) hr = IDirect3DDevice9_BeginScene(dev);
        if (SUCCEEDED(hr)) {
            HRESULT draw = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 2,
                                                            g_sh_verts, sizeof(G7_SH_VERTEX));
            hr = IDirect3DDevice9_EndScene(dev);
            if (FAILED(draw)) hr = draw;
        }
        if (SUCCEEDED(hr)) hr = verify_backbuffer_pixels(dev, expected, 2, NULL, &match);
        if (SUCCEEDED(hr) && match == 2) ++passes;
    }
    IDirect3DVertexShader9_Release(vs);
    return passes;
}

/* Exercise bytecode lowering independently of the baseline shader.
 * Change both constants between draws without recreating either shader.
 * The thin and wide rectangles have equal area but different masks. */
static void check_translation(IDirect3DDevice9 *dev) {
    static const DWORD vertex[] = {
        0xFFFE0200u,
        0x0200001Fu, 0x80000000u, 0x900F0000u, /* dcl_position v0 */
        0x0200001Fu, 0x8000000Au, 0x900F0001u, /* dcl_color v1 */
        0x03000005u, 0x800F0001u, 0x90E40000u, 0xA0E10003u, /* mul r1,v0,c3.yxzw */
        0x02000001u, 0xC0030000u, 0x80E40001u, /* mov oPos.xy,r1 */
        0x02000001u, 0xC00C0000u, 0x90E40000u, /* mov oPos.zw,v0 */
        0x02000001u, 0xD00F0000u, 0x90E40001u, /* mov oD0,v1 */
        0x0000FFFFu
    };
    static const DWORD pixel[] = {
        0xFFFF0200u,
        0x0200001Fu, 0x80000000u, 0x900F0000u, /* dcl v0 */
        0x03000005u, 0x800F0001u, 0xA0E40002u, 0xA0FF0002u, /* mul r1,c2,c2.wwww */
        0x03000002u, 0x80070000u, 0x90E40000u, 0x80E40001u, /* add r0.rgb,v0,r1 */
        0x02000001u, 0x80080000u, 0x90E40000u, /* mov r0.a,v0 */
        0x02000001u, 0x800F0800u, 0x80E40000u, /* mov oC0,r0 */
        0x0000FFFFu
    };
    static const float scale[2][4] = {{.75f,.25f,1,1}, {.25f,.75f,1,1}};
    static const float tint[2][4] = {{.25f,.5f,.5f,.5f}, {1,0,.25f,.5f}};
    static const G7_PX_EXPECT inside[2] = {
        {64,64,0x40,0x80,0xBF}, {64,64,0x9F,0x40,0x9F}
    };
    typedef void (WINAPI *ReadTriangle)(UINT *);
    ReadTriangle read_triangle = NULL;
    load_proc(GetModuleHandleW(L"g7umd.dll"), "G7ReadTriangle", &read_triangle);
    IDirect3DVertexShader9 *vs = NULL;
    IDirect3DPixelShader9 *ps = NULL;
    HRESULT hr = IDirect3DDevice9_CreateVertexShader(dev, vertex, &vs);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_CreatePixelShader(dev, pixel, &ps);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetVertexShader(dev, vs);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetPixelShader(dev, ps);
    for (UINT i = 0; i < 2 && SUCCEEDED(hr); i++) {
        G7_PX_EXPECT expected[] = {inside[i], inside[i], g_sh_expect[1], g_sh_expect[1]};
        expected[1].x = i ? 24u : 64u;
        expected[1].y = i ? 64u : 24u;
        expected[2].x = i ? 64u : 24u;
        expected[2].y = i ? 24u : 64u;
        uint32_t matches = 0;
        hr = IDirect3DDevice9_SetVertexShaderConstantF(dev, 3, scale[i], 1);
        if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetPixelShaderConstantF(dev, 2, tint[i], 1);
        if (SUCCEEDED(hr)) hr = IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET,
                                                       G7D3D_SH_BG_ARGB, 1.0f, 0);
        if (SUCCEEDED(hr)) hr = IDirect3DDevice9_BeginScene(dev);
        if (SUCCEEDED(hr)) {
            HRESULT draw = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 2,
                                                            g_sh_verts, sizeof(G7_SH_VERTEX));
            hr = IDirect3DDevice9_EndScene(dev);
            if (FAILED(draw)) hr = draw;
        }
        if (SUCCEEDED(hr)) hr = verify_backbuffer_pixels(dev, expected, 4, NULL, &matches);
        if (SUCCEEDED(hr) && matches == 4) {
            g_ctx.rep.translated++;
            if (read_triangle) {
                UINT info[5] = {0xFFFFFFFFu,0,0,0,0};
                read_triangle(info);
                if (info[0] == S_OK && info[3] == 3072u) {
                    g_ctx.rep.translated_fence[i] = info[1];
                    g_ctx.rep.translated_mask[i] = info[4];
                }
            }
        }
    }
    g_ctx.rep.translated_hr = (uint32_t)hr;
    if (ps) IDirect3DPixelShader9_Release(ps);
    if (vs) IDirect3DVertexShader9_Release(vs);
}

static void run_d3d9_device_tests(IDirect3DDevice9 *dev) {
    HRESULT hr;

    /* 5A. Fixed-function known geometry + 5-point backbuffer readback BEFORE Present */
    setup_common_d3d_states(dev);
    IDirect3DDevice9_SetVertexShader(dev, NULL);
    IDirect3DDevice9_SetPixelShader(dev, NULL);
    IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE);

    hr = IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, G7D3D_FF_BG_ARGB, 1.0f, 0);
    if (SUCCEEDED(hr)) {
        hr = IDirect3DDevice9_BeginScene(dev);
        if (SUCCEEDED(hr)) {
            HRESULT dhr = IDirect3DDevice9_DrawPrimitiveUP(
                dev, D3DPT_TRIANGLELIST, 5u, g_ff_verts, (UINT)sizeof(G7_FF_VERTEX));
            HRESULT ehr = IDirect3DDevice9_EndScene(dev);
            hr = FAILED(dhr) ? dhr : ehr;
        }
    }
    g_ctx.rep.d3d9_ff_draw_hr = (uint32_t)hr;

    if (SUCCEEDED(hr)) {
        HRESULT rhr = verify_backbuffer_pixels(
            dev, g_ff_expect, G7D3D_FF_SAMPLES,
            &g_ctx.rep.d3d9_ff_bb_fmt, &g_ctx.rep.d3d9_ff_px_match);
        g_ctx.rep.d3d9_ff_readback_hr = (uint32_t)rhr;
        g_ctx.rep.d3d9_ff_px_ok = (SUCCEEDED(rhr) &&
                                   g_ctx.rep.d3d9_ff_px_match == G7D3D_FF_SAMPLES) ? 1u : 0u;

        hr = IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
        g_ctx.rep.d3d9_ff_present_hr = (uint32_t)hr;
        pump_messages();

        g_ctx.rep.d3d9_ff_ok = (g_ctx.rep.d3d9_ff_px_ok && hr == S_OK) ? 1u : 0u;
    }

    /* 5B. Programmable SM 2.0 vertex + pixel shader test (when PS >= 2.0 or caps unknown) */
    {
        int try_shader = 0;
        if (g_ctx.rep.d3d9_caps_hr == 0u) {
            if (g_ctx.rep.d3d9_ps_major >= 2u &&
                (g_ctx.rep.d3d9_vs_major >= 2u || g_ctx.rep.d3d9_vp_mode == G7D3D_VP_SW)) {
                g_ctx.rep.d3d9_shader_supported = 1u;
                try_shader = 1;
            }
        } else {
            /* Caps failed yet CreateDevice succeeded (quirky shim): still probe shaders honestly. */
            try_shader = 1;
        }

        if (try_shader) {
            IDirect3DVertexDeclaration9 *vdecl = NULL;
            IDirect3DVertexShader9 *vs = NULL;
            IDirect3DPixelShader9 *ps = NULL;
            HRESULT vd_hr, vs_hr = (HRESULT)D3DERR_NOTAVAILABLE, ps_hr = (HRESULT)D3DERR_NOTAVAILABLE;

            vd_hr = IDirect3DDevice9_CreateVertexDeclaration(dev, g_sh_vdecl, &vdecl);
            g_ctx.rep.d3d9_vdecl_hr = (uint32_t)vd_hr;

            vs_hr = IDirect3DDevice9_CreateVertexShader(dev, (const DWORD *)g7d3d_vs20_bytecode, &vs);
            g_ctx.rep.d3d9_vs_hr = (uint32_t)vs_hr;

            ps_hr = IDirect3DDevice9_CreatePixelShader(dev, (const DWORD *)g7d3d_ps20_bytecode, &ps);
            g_ctx.rep.d3d9_ps_hr = (uint32_t)ps_hr;

            if (SUCCEEDED(vd_hr) && SUCCEEDED(vs_hr) && SUCCEEDED(ps_hr) && vdecl && vs && ps) {
                g_ctx.rep.d3d9_shader_supported = 1u;
                setup_common_d3d_states(dev);
                hr = IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, G7D3D_SH_BG_ARGB, 1.0f, 0);
                if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetVertexDeclaration(dev, vdecl);
                if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetVertexShader(dev, vs);
                if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetPixelShader(dev, ps);
                if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetVertexShaderConstantF(dev, 0, g_sh_vs_c0, 1);
                if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, g_sh_ps_c0, 1);
                if (SUCCEEDED(hr)) {
                    hr = IDirect3DDevice9_BeginScene(dev);
                    if (SUCCEEDED(hr)) {
                        HRESULT dhr = IDirect3DDevice9_DrawPrimitiveUP(
                            dev, D3DPT_TRIANGLELIST, 2u, g_sh_verts, (UINT)sizeof(G7_SH_VERTEX));
                        HRESULT ehr = IDirect3DDevice9_EndScene(dev);
                        hr = FAILED(dhr) ? dhr : ehr;
                    }
                }
                g_ctx.rep.d3d9_shader_draw_hr = (uint32_t)hr;

                if (SUCCEEDED(hr)) {
                    HRESULT rhr = verify_backbuffer_pixels(
                        dev, g_sh_expect, G7D3D_SH_SAMPLES,
                        NULL, &g_ctx.rep.d3d9_shader_px_match);
                    g_ctx.rep.d3d9_shader_readback_hr = (uint32_t)rhr;
                    g_ctx.rep.d3d9_shader_px_ok = (SUCCEEDED(rhr) &&
                                                   g_ctx.rep.d3d9_shader_px_match == G7D3D_SH_SAMPLES) ? 1u : 0u;

                    hr = IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
                    g_ctx.rep.d3d9_shader_present_hr = (uint32_t)hr;
                    /* Match the exact shader batch observed by this process
                     * to the firmware retirement, even if the CPU fallback
                     * happened to produce identical pixels. */
                    typedef void (WINAPI *ReadTriangle)(UINT *);
                    ReadTriangle read_triangle = NULL;
                    load_proc(GetModuleHandleW(L"g7umd.dll"), "G7ReadTriangle", &read_triangle);
                    if (read_triangle) {
                        UINT info[5] = { 0xFFFFFFFFu, 0, 0, 0, 0 };
                        read_triangle(info);
                        if (info[0] == S_OK && info[3] == 4096u) {
                            g_ctx.rep.d3d9_shader_fence = info[1];
                            g_ctx.rep.d3d9_shader_mask = info[4];
                        }
                    }
                    pump_messages();

                    g_ctx.rep.d3d9_shader_ok = (g_ctx.rep.d3d9_shader_px_ok && hr == S_OK) ? 1u : 0u;
                    if (g_ctx.rep.d3d9_shader_ok && g_ctx.rep.d3d9_vp_mode == G7D3D_VP_HW)
                        g_ctx.rep.d3d9_shader_branches = check_vertex_branches(dev);
                    if (g_ctx.rep.d3d9_shader_branches == 2) check_translation(dev);
                }

                IDirect3DDevice9_SetVertexShader(dev, NULL);
                IDirect3DDevice9_SetPixelShader(dev, NULL);
            }

            if (ps) IDirect3DPixelShader9_Release(ps);
            if (vs) IDirect3DVertexShader9_Release(vs);
            if (vdecl) IDirect3DVertexDeclaration9_Release(vdecl);
        } else {
            g_ctx.rep.d3d9_vdecl_hr = (uint32_t)D3DERR_NOTAVAILABLE;
            g_ctx.rep.d3d9_vs_hr = (uint32_t)D3DERR_NOTAVAILABLE;
            g_ctx.rep.d3d9_ps_hr = (uint32_t)D3DERR_NOTAVAILABLE;
        }
    }
}

static void probe_d3d9_and_ex(HWND hwnd) {
    HMODULE h_d3d9;
    PFN_Direct3DCreate9 p_create9;
    PFN_Direct3DCreate9Ex p_create9ex;
    D3DPRESENT_PARAMETERS pp;

    /* MUST use unrestricted LoadLibraryW(L"d3d9.dll") to support app-local candidates. */
    SetLastError(0);
    h_d3d9 = LoadLibraryW(L"d3d9.dll");
    if (!h_d3d9) {
        g_ctx.rep.d3d9_dll_err = GetLastError();
        return;
    }

    g_ctx.rep.d3d9_dll = 1u;
    classify_d3d9_origin(h_d3d9);

    load_proc(h_d3d9, "Direct3DCreate9", &p_create9);
    load_proc(h_d3d9, "Direct3DCreate9Ex", &p_create9ex);
    g_ctx.rep.d3d9_has_create = p_create9 ? 1u : 0u;
    g_ctx.rep.d3d9_has_ex     = p_create9ex ? 1u : 0u;

    /* ---- Phase 5: IDirect3D9 HAL probe ---- */
    if (p_create9) {
        IDirect3D9 *d3d = p_create9(D3D_SDK_VERSION);
        if (d3d) {
            D3DDISPLAYMODE dm;
            D3DFORMAT check_fmt = D3DFMT_X8R8G8B8;
            IDirect3DDevice9 *dev = NULL;
            HRESULT hr;

            g_ctx.rep.d3d9_obj_ok = 1u;
            g_ctx.rep.d3d9_adapters = IDirect3D9_GetAdapterCount(d3d);

            zero_bytes(&dm, sizeof(dm));
            hr = IDirect3D9_GetAdapterDisplayMode(d3d, D3DADAPTER_DEFAULT, &dm);
            g_ctx.rep.d3d9_mode_hr = (uint32_t)hr;
            if (SUCCEEDED(hr)) {
                g_ctx.rep.d3d9_mode_w = dm.Width;
                g_ctx.rep.d3d9_mode_h = dm.Height;
                g_ctx.rep.d3d9_mode_fmt = (uint32_t)dm.Format;
                if (dm.Format != D3DFMT_UNKNOWN) check_fmt = dm.Format;
            }

            zero_bytes(&g_ctx.d3d_ident, sizeof(g_ctx.d3d_ident));
            hr = IDirect3D9_GetAdapterIdentifier(d3d, D3DADAPTER_DEFAULT, 0, &g_ctx.d3d_ident);
            g_ctx.rep.d3d9_ident_hr = (uint32_t)hr;
            if (SUCCEEDED(hr)) {
                g_ctx.rep.d3d9_vendor     = g_ctx.d3d_ident.VendorId;
                g_ctx.rep.d3d9_device     = g_ctx.d3d_ident.DeviceId;
                g_ctx.rep.d3d9_subsys     = g_ctx.d3d_ident.SubSysId;
                g_ctx.rep.d3d9_rev        = g_ctx.d3d_ident.Revision;
                g_ctx.rep.d3d9_drv_ver_hi = (uint32_t)g_ctx.d3d_ident.DriverVersion.HighPart;
                g_ctx.rep.d3d9_drv_ver_lo = g_ctx.d3d_ident.DriverVersion.LowPart;
                if (g_ctx.d3d_ident.VendorId == G7D3D_MS_VENDOR_ID &&
                    g_ctx.d3d_ident.DeviceId == G7D3D_MS_WARP_DEV_ID) {
                    g_ctx.rep.d3d9_ms_basic_render = 1u;
                }
                g_ctx.rep.d3d9_sw_ident = detect_sw_renderer_ident(&g_ctx.d3d_ident);
            }
            zero_bytes(&g_ctx.d3d_ident, sizeof(g_ctx.d3d_ident));

            hr = IDirect3D9_CheckDeviceType(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
                                            check_fmt, check_fmt, TRUE);
            g_ctx.rep.d3d9_check_hal_hr = (uint32_t)hr;

            zero_bytes(&g_ctx.d3d_caps, sizeof(g_ctx.d3d_caps));
            hr = IDirect3D9_GetDeviceCaps(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, &g_ctx.d3d_caps);
            g_ctx.rep.d3d9_caps_hr = (uint32_t)hr;
            if (SUCCEEDED(hr)) {
                g_ctx.rep.d3d9_devcaps     = g_ctx.d3d_caps.DevCaps;
                g_ctx.rep.d3d9_caps_hwrast = (g_ctx.d3d_caps.DevCaps & D3DDEVCAPS_HWRASTERIZATION) ? 1u : 0u;
                g_ctx.rep.d3d9_caps_hwtnl  = (g_ctx.d3d_caps.DevCaps & D3DDEVCAPS_HWTRANSFORMANDLIGHT) ? 1u : 0u;
                g_ctx.rep.d3d9_caps_pure   = (g_ctx.d3d_caps.DevCaps & D3DDEVCAPS_PUREDEVICE) ? 1u : 0u;
                g_ctx.rep.d3d9_vs_major    = D3DSHADER_VERSION_MAJOR(g_ctx.d3d_caps.VertexShaderVersion);
                g_ctx.rep.d3d9_vs_minor    = D3DSHADER_VERSION_MINOR(g_ctx.d3d_caps.VertexShaderVersion);
                g_ctx.rep.d3d9_ps_major    = D3DSHADER_VERSION_MAJOR(g_ctx.d3d_caps.PixelShaderVersion);
                g_ctx.rep.d3d9_ps_minor    = D3DSHADER_VERSION_MINOR(g_ctx.d3d_caps.PixelShaderVersion);
                g_ctx.rep.d3d9_max_tex_w   = g_ctx.d3d_caps.MaxTextureWidth;
                g_ctx.rep.d3d9_max_tex_h   = g_ctx.d3d_caps.MaxTextureHeight;
                g_ctx.rep.d3d9_rt_cnt      = g_ctx.d3d_caps.NumSimultaneousRTs;
                g_ctx.rep.d3d9_depth_zcmp_caps    = g_ctx.d3d_caps.ZCmpCaps;
                g_ctx.rep.d3d9_depth_stencil_caps = g_ctx.d3d_caps.StencilCaps;
            }

            /* Diagnostic REF caps query only (never counted as HAL pass). */
            zero_bytes(&g_ctx.d3d_ref_caps, sizeof(g_ctx.d3d_ref_caps));
            g_ctx.rep.d3d9_ref_caps_hr = (uint32_t)IDirect3D9_GetDeviceCaps(
                d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_REF, &g_ctx.d3d_ref_caps);

            /* Normal windowed HAL CreateDevice: try HW VP first, then SW VP fallback. */
            zero_bytes(&pp, sizeof(pp));
            pp.BackBufferWidth = G7D3D_RT_W;
            pp.BackBufferHeight = G7D3D_RT_H;
            pp.BackBufferFormat = D3DFMT_UNKNOWN;
            pp.BackBufferCount = 1u;
            pp.MultiSampleType = D3DMULTISAMPLE_NONE;
            pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
            pp.hDeviceWindow = hwnd;
            pp.Windowed = TRUE;
            pp.EnableAutoDepthStencil = FALSE;
            pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

            hr = IDirect3D9_CreateDevice(
                d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &pp, &dev);
            g_ctx.rep.d3d9_dev_hw_hr = (uint32_t)hr;
            if (SUCCEEDED(hr) && dev) {
                g_ctx.rep.d3d9_hal_dev_ok = 1u;
                g_ctx.rep.d3d9_vp_mode = G7D3D_VP_HW;
            } else {
                zero_bytes(&pp, sizeof(pp));
                pp.BackBufferWidth = G7D3D_RT_W;
                pp.BackBufferHeight = G7D3D_RT_H;
                pp.BackBufferFormat = D3DFMT_UNKNOWN;
                pp.BackBufferCount = 1u;
                pp.MultiSampleType = D3DMULTISAMPLE_NONE;
                pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
                pp.hDeviceWindow = hwnd;
                pp.Windowed = TRUE;
                pp.EnableAutoDepthStencil = FALSE;
                pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

                hr = IDirect3D9_CreateDevice(
                    d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                    D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &pp, &dev);
                g_ctx.rep.d3d9_dev_sw_hr = (uint32_t)hr;
                if (SUCCEEDED(hr) && dev) {
                    g_ctx.rep.d3d9_hal_dev_ok = 1u;
                    g_ctx.rep.d3d9_vp_mode = G7D3D_VP_SW;
                }
            }

            if (dev) {
                run_d3d9_device_tests(dev);
                if (g_ctx.opts.require_linear)
                    g_ctx.rep.linear_hr = (uint32_t)probe_linear_filter(dev, &g_ctx.rep.linear_match);
                if (g_ctx.opts.require_depth)
                    probe_depth_stencil(d3d, dev, check_fmt);
                IDirect3DDevice9_Release(dev);
                dev = NULL;
            }

            g_ctx.rep.d3d9_hal_ok = (g_ctx.rep.d3d9_hal_dev_ok && g_ctx.rep.d3d9_ff_ok) ? 1u : 0u;
            IDirect3D9_Release(d3d);
        }
    }

    /* ---- Phase 6: IDirect3D9Ex probe (after IDirect3D9 device is fully released) ---- */
    if (p_create9ex) {
        IDirect3D9Ex *d3dex = NULL;
        HRESULT hr = p_create9ex(D3D_SDK_VERSION, &d3dex);
        g_ctx.rep.d3d9ex_obj_hr = (uint32_t)hr;

        if (SUCCEEDED(hr) && d3dex) {
            LUID luid;
            D3DDISPLAYMODEEX dmex;
            IDirect3DDevice9Ex *devex = NULL;

            g_ctx.rep.d3d9ex_obj_ok = 1u;
            g_ctx.rep.d3d9ex_adapters = IDirect3D9Ex_GetAdapterCount(d3dex);

            zero_bytes(&luid, sizeof(luid));
            hr = IDirect3D9Ex_GetAdapterLUID(d3dex, D3DADAPTER_DEFAULT, &luid);
            g_ctx.rep.d3d9ex_luid_hr = (uint32_t)hr;
            if (SUCCEEDED(hr)) {
                g_ctx.rep.d3d9ex_luid_ok = (luid.LowPart != 0u || luid.HighPart != 0) ? 1u : 0u;
                if (g_ctx.rep.d3dkmt_open_ok &&
                    luid.LowPart == g_ctx.rep.kmt_luid.LowPart &&
                    luid.HighPart == g_ctx.rep.kmt_luid.HighPart) {
                    g_ctx.rep.d3d9ex_luid_match_kmt = 1u;
                }
            }

            zero_bytes(&dmex, sizeof(dmex));
            dmex.Size = (UINT)sizeof(dmex);
            g_ctx.rep.d3d9ex_mode_hr = (uint32_t)IDirect3D9Ex_GetAdapterDisplayModeEx(
                d3dex, D3DADAPTER_DEFAULT, &dmex, NULL);

            zero_bytes(&pp, sizeof(pp));
            pp.BackBufferWidth = G7D3D_RT_W;
            pp.BackBufferHeight = G7D3D_RT_H;
            pp.BackBufferFormat = D3DFMT_UNKNOWN;
            pp.BackBufferCount = 1u;
            pp.MultiSampleType = D3DMULTISAMPLE_NONE;
            pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
            pp.hDeviceWindow = hwnd;
            pp.Windowed = TRUE;
            pp.EnableAutoDepthStencil = FALSE;
            pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

            hr = IDirect3D9Ex_CreateDeviceEx(
                d3dex, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE,
                &pp, NULL, &devex);
            g_ctx.rep.d3d9ex_dev_hw_hr = (uint32_t)hr;
            if (SUCCEEDED(hr) && devex) {
                g_ctx.rep.d3d9ex_dev_ok = 1u;
                g_ctx.rep.d3d9ex_vp_mode = G7D3D_VP_HW;
            } else {
                zero_bytes(&pp, sizeof(pp));
                pp.BackBufferWidth = G7D3D_RT_W;
                pp.BackBufferHeight = G7D3D_RT_H;
                pp.BackBufferFormat = D3DFMT_UNKNOWN;
                pp.BackBufferCount = 1u;
                pp.MultiSampleType = D3DMULTISAMPLE_NONE;
                pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
                pp.hDeviceWindow = hwnd;
                pp.Windowed = TRUE;
                pp.EnableAutoDepthStencil = FALSE;
                pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

                hr = IDirect3D9Ex_CreateDeviceEx(
                    d3dex, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                    D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE,
                    &pp, NULL, &devex);
                g_ctx.rep.d3d9ex_dev_sw_hr = (uint32_t)hr;
                if (SUCCEEDED(hr) && devex) {
                    g_ctx.rep.d3d9ex_dev_ok = 1u;
                    g_ctx.rep.d3d9ex_vp_mode = G7D3D_VP_SW;
                }
            }

            if (devex) {
                IDirect3DDevice9 *base_dev = (IDirect3DDevice9 *)devex;

                g_ctx.rep.d3d9ex_state_hr = (uint32_t)IDirect3DDevice9Ex_CheckDeviceState(devex, hwnd);

                setup_common_d3d_states(base_dev);
                IDirect3DDevice9_SetVertexShader(base_dev, NULL);
                IDirect3DDevice9_SetPixelShader(base_dev, NULL);
                IDirect3DDevice9_SetFVF(base_dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE);

                hr = IDirect3DDevice9_Clear(base_dev, 0, NULL, D3DCLEAR_TARGET, G7D3D_EX_BG_ARGB, 1.0f, 0);
                if (SUCCEEDED(hr)) {
                    hr = IDirect3DDevice9_BeginScene(base_dev);
                    if (SUCCEEDED(hr)) {
                        HRESULT dhr = IDirect3DDevice9_DrawPrimitiveUP(
                            base_dev, D3DPT_TRIANGLELIST, 1u, g_ex_verts, (UINT)sizeof(G7_FF_VERTEX));
                        HRESULT ehr = IDirect3DDevice9_EndScene(base_dev);
                        hr = FAILED(dhr) ? dhr : ehr;
                    }
                }
                g_ctx.rep.d3d9ex_draw_hr = (uint32_t)hr;

                if (SUCCEEDED(hr)) {
                    HRESULT rhr = verify_backbuffer_pixels(
                        base_dev, g_ex_expect, G7D3D_EX_SAMPLES,
                        NULL, &g_ctx.rep.d3d9ex_px_match);
                    g_ctx.rep.d3d9ex_readback_hr = (uint32_t)rhr;
                    g_ctx.rep.d3d9ex_px_ok = (SUCCEEDED(rhr) &&
                                              g_ctx.rep.d3d9ex_px_match == G7D3D_EX_SAMPLES) ? 1u : 0u;

                    hr = IDirect3DDevice9Ex_PresentEx(devex, NULL, NULL, NULL, NULL, 0);
                    g_ctx.rep.d3d9ex_present_hr = (uint32_t)hr;
                    pump_messages();

                    g_ctx.rep.d3d9ex_ok = (g_ctx.rep.d3d9ex_px_ok && hr == S_OK) ? 1u : 0u;
                }

                IDirect3DDevice9Ex_Release(devex);
                devex = NULL;
            }

            IDirect3D9Ex_Release(d3dex);
        }
    }

    FreeLibrary(h_d3d9);
}

/* ---- Classification & Report Emission ---- */

static void compute_summary(ULONGLONG start_tick) {
    G7D3D_REPORT *r = &g_ctx.rep;
    ULONGLONG now = GetTickCount64();
    ULONGLONG elapsed = (now >= start_tick) ? (now - start_tick) : 0u;
    int pass = 1;

    r->probe_ms = (elapsed > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)elapsed;

    r->d3d9_hw_capable = (r->d3d9_hal_dev_ok &&
                          r->d3d9_vp_mode == G7D3D_VP_HW &&
                          r->d3d9_caps_hwrast &&
                          r->d3d9_caps_hwtnl &&
                          !r->d3d9_ms_basic_render &&
                          !r->d3d9_sw_ident) ? 1u : 0u;

    r->d3d9_sw_fallback = (r->d3d9_hal_dev_ok &&
                           (r->d3d9_vp_mode == G7D3D_VP_SW ||
                            !r->d3d9_caps_hwrast ||
                            r->d3d9_ms_basic_render ||
                            r->d3d9_sw_ident)) ? 1u : 0u;

    if (!r->wnd_ok) {
        r->probe_tier = G7D3D_TIER_FAIL;
    } else if (!r->d3d9_hal_ok) {
        r->probe_tier = G7D3D_TIER_GDI_ONLY;
    } else if (!r->wddm_detected || !r->d3d9_system || !r->d3d9ex_ok) {
        r->probe_tier = G7D3D_TIER_D3D9_NONWDDM;
    } else if (!r->aero_glass_ok || !r->d3d9_shader_ok) {
        r->probe_tier = G7D3D_TIER_WDDM_NO_AERO;
    } else {
        r->probe_tier = G7D3D_TIER_FULL_AERO;
    }

    if (!r->wnd_ok || !r->d3d9_hal_ok) pass = 0;
    if (g_ctx.opts.require_aero && !r->aero_glass_ok) pass = 0;
    if (g_ctx.opts.require_wddm && !(r->wddm_detected && r->d3d9ex_ok)) pass = 0;
    if (g_ctx.opts.require_shader && !r->d3d9_shader_ok) pass = 0;
    if (g_ctx.opts.require_linear && (r->linear_hr != S_OK || r->linear_match != 7u)) pass = 0;
    if (g_ctx.opts.require_depth && !r->d3d9_depth_ok) pass = 0;
    if (g_ctx.opts.require_system_d3d9 && !r->d3d9_system) pass = 0;
    if (g_ctx.opts.require_hw_vp && !(r->d3d9_vp_mode == G7D3D_VP_HW && r->d3d9_hw_capable)) pass = 0;

    r->probe_pass = pass ? 1u : 0u;
    r->probe_complete = 1u;
}

static void format_report(void) {
    const G7D3D_REPORT *r = &g_ctx.rep;

    /* OS & display */
    kv_u32("os_major", r->os_major);
    kv_u32("os_minor", r->os_minor);
    kv_u32("os_build", r->os_build);
    kv_u32("os_sp_major", r->os_sp_major);
    kv_u32("os_arch", r->os_arch);
    kv_u32("safe_mode", r->safe_mode);
    kv_u32("rdp_session", r->rdp_session);
    kv_u32("disp_w", r->disp_w);
    kv_u32("disp_h", r->disp_h);
    kv_u32("disp_bpp", r->disp_bpp);
    kv_u32("disp_hz", r->disp_hz);
    kv_u32("disp_monitors", r->disp_monitors);
    kv_u32("disp_primary_ok", r->disp_primary_ok);
    kv_u32("disp_vga_compat", r->disp_vga_compat);
    kv_u32("reg_key_ok", r->reg_key_ok);
    kv_u32("reg_has_umd", r->reg_has_umd);
    kv_u32("reg_has_xddm_drv", r->reg_has_xddm_drv);
    kv_i32("reg_accel_level", r->reg_accel_level);

    /* WDDM / D3DKMT / DXGI */
    kv_u32("d3dkmt_api_ok", r->d3dkmt_api_ok);
    kv_hex("d3dkmt_open_nt", r->d3dkmt_open_nt);
    kv_u32("d3dkmt_open_ok", r->d3dkmt_open_ok);
    kv_hex("d3dkmt_drvver_nt", r->d3dkmt_drvver_nt);
    kv_u32("wddm_ver", r->wddm_ver);
    kv_hex("d3dkmt_seg_nt", r->d3dkmt_seg_nt);
    kv_u32("wddm_vram_mb", r->wddm_vram_mb);
    kv_u32("wddm_sysmem_mb", r->wddm_sysmem_mb);
    kv_u32("wddm_shared_mb", r->wddm_shared_mb);
    kv_u32("d3dkmt_umd_dx9", r->d3dkmt_umd_dx9);
    kv_u32("dxgi_dll_ok", r->dxgi_dll_ok);
    kv_hex("dxgi_factory_hr", r->dxgi_factory_hr);
    kv_u32("dxgi_adapters", r->dxgi_adapters);
    kv_hex("dxgi_vendor", r->dxgi_vendor);
    kv_hex("dxgi_device", r->dxgi_device);
    kv_u32("dxgi_vram_mb", r->dxgi_vram_mb);
    kv_u32("dxgi_shared_mb", r->dxgi_shared_mb);
    kv_u32("wddm_detected", r->wddm_detected);

    /* Probe window, UxTheme & DWM Aero */
    kv_u32("wnd_ok", r->wnd_ok);
    kv_u32("wnd_w", r->wnd_w);
    kv_u32("wnd_h", r->wnd_h);
    kv_u32("wnd_client_w", r->wnd_client_w);
    kv_u32("wnd_client_h", r->wnd_client_h);
    kv_u32("uxtheme_dll", r->uxtheme_dll);
    kv_u32("theme_active", r->theme_active);
    kv_u32("theme_app", r->theme_app);
    kv_hex("theme_name_hr", r->theme_name_hr);
    kv_u32("theme_is_aero", r->theme_is_aero);
    kv_u32("theme_draw_ok", r->theme_draw_ok);
    kv_u32("theme_draw_changed", r->theme_draw_changed);
    kv_u32("theme_draw_shades", r->theme_draw_shades);
    kv_u32("win_nc_draw_ok", r->win_nc_draw_ok);
    kv_u32("win_nc_changed", r->win_nc_changed);
    kv_u32("win_nc_shades", r->win_nc_shades);
    kv_u32("dwm_dll", r->dwm_dll);
    kv_hex("dwm_enabled_hr", r->dwm_enabled_hr);
    kv_u32("dwm_enabled", r->dwm_enabled);
    kv_hex("dwm_nc_hr", r->dwm_nc_hr);
    kv_u32("dwm_nc_enabled", r->dwm_nc_enabled);
    kv_hex("dwm_ext_hr", r->dwm_ext_hr);
    kv_u32("dwm_ext_w", r->dwm_ext_w);
    kv_u32("dwm_ext_h", r->dwm_ext_h);
    kv_hex("dwm_capbtn_hr", r->dwm_capbtn_hr);
    kv_u32("dwm_capbtn_w", r->dwm_capbtn_w);
    kv_u32("dwm_capbtn_h", r->dwm_capbtn_h);
    kv_hex("dwm_color_hr", r->dwm_color_hr);
    kv_hex("dwm_color_argb", r->dwm_color_argb);
    kv_u32("dwm_opaque", r->dwm_opaque);
    kv_hex("dwm_timing_hr", r->dwm_timing_hr);
    kv_u32("dwm_timing_ok", r->dwm_timing_ok);
    kv_u32("dwm_refresh_hz", r->dwm_refresh_hz);
    kv_u32("dwm_compose_hz", r->dwm_compose_hz);
    kv_u64("dwm_refresh_cnt", r->dwm_refresh_cnt);
    kv_u64("dwm_refresh_delta", r->dwm_refresh_delta);
    kv_u32("dwm_pixels_drawn", r->dwm_pixels_drawn);
    kv_u32("dwm_composed", r->dwm_composed);
    kv_u32("aero_basic_ok", r->aero_basic_ok);
    kv_u32("aero_glass_ok", r->aero_glass_ok);

    /* Direct3D 9 */
    kv_u32("d3d9_dll", r->d3d9_dll);
    kv_u32("d3d9_dll_err", r->d3d9_dll_err);
    kv_u32("d3d9_system", r->d3d9_system);
    kv_u32("d3d9_applocal", r->d3d9_applocal);
    kv_u32("d3d9_has_create", r->d3d9_has_create);
    kv_u32("d3d9_has_ex", r->d3d9_has_ex);
    kv_u32("d3d9_obj_ok", r->d3d9_obj_ok);
    kv_u32("d3d9_adapters", r->d3d9_adapters);
    kv_hex("d3d9_mode_hr", r->d3d9_mode_hr);
    kv_u32("d3d9_mode_w", r->d3d9_mode_w);
    kv_u32("d3d9_mode_h", r->d3d9_mode_h);
    kv_u32("d3d9_mode_fmt", r->d3d9_mode_fmt);
    kv_hex("d3d9_ident_hr", r->d3d9_ident_hr);
    kv_hex("d3d9_vendor", r->d3d9_vendor);
    kv_hex("d3d9_device", r->d3d9_device);
    kv_hex("d3d9_subsys", r->d3d9_subsys);
    kv_hex("d3d9_rev", r->d3d9_rev);
    kv_hex("d3d9_drv_ver_hi", r->d3d9_drv_ver_hi);
    kv_hex("d3d9_drv_ver_lo", r->d3d9_drv_ver_lo);
    kv_u32("d3d9_ms_basic_render", r->d3d9_ms_basic_render);
    kv_u32("d3d9_sw_ident", r->d3d9_sw_ident);
    kv_hex("d3d9_check_hal_hr", r->d3d9_check_hal_hr);
    kv_hex("d3d9_caps_hr", r->d3d9_caps_hr);
    kv_hex("d3d9_devcaps", r->d3d9_devcaps);
    kv_u32("d3d9_caps_hwrast", r->d3d9_caps_hwrast);
    kv_u32("d3d9_caps_hwtnl", r->d3d9_caps_hwtnl);
    kv_u32("d3d9_caps_pure", r->d3d9_caps_pure);
    kv_u32("d3d9_vs_major", r->d3d9_vs_major);
    kv_u32("d3d9_vs_minor", r->d3d9_vs_minor);
    kv_u32("d3d9_ps_major", r->d3d9_ps_major);
    kv_u32("d3d9_ps_minor", r->d3d9_ps_minor);
    kv_u32("d3d9_max_tex_w", r->d3d9_max_tex_w);
    kv_u32("d3d9_max_tex_h", r->d3d9_max_tex_h);
    kv_u32("d3d9_rt_cnt", r->d3d9_rt_cnt);
    kv_hex("d3d9_ref_caps_hr", r->d3d9_ref_caps_hr);
    kv_hex("d3d9_dev_hw_hr", r->d3d9_dev_hw_hr);
    kv_hex("d3d9_dev_sw_hr", r->d3d9_dev_sw_hr);
    kv_u32("d3d9_hal_dev_ok", r->d3d9_hal_dev_ok);
    kv_u32("d3d9_vp_mode", r->d3d9_vp_mode);
    kv_hex("d3d9_ff_draw_hr", r->d3d9_ff_draw_hr);
    kv_hex("d3d9_ff_readback_hr", r->d3d9_ff_readback_hr);
    kv_u32("d3d9_ff_bb_fmt", r->d3d9_ff_bb_fmt);
    kv_u32("d3d9_ff_px_match", r->d3d9_ff_px_match);
    kv_u32("d3d9_ff_px_ok", r->d3d9_ff_px_ok);
    kv_hex("d3d9_ff_present_hr", r->d3d9_ff_present_hr);
    kv_u32("d3d9_ff_ok", r->d3d9_ff_ok);
    kv_u32("d3d9_shader_supported", r->d3d9_shader_supported);
    kv_hex("d3d9_vdecl_hr", r->d3d9_vdecl_hr);
    kv_hex("d3d9_vs_hr", r->d3d9_vs_hr);
    kv_hex("d3d9_ps_hr", r->d3d9_ps_hr);
    kv_hex("d3d9_shader_draw_hr", r->d3d9_shader_draw_hr);
    kv_hex("d3d9_shader_readback_hr", r->d3d9_shader_readback_hr);
    kv_u32("d3d9_shader_px_match", r->d3d9_shader_px_match);
    kv_u32("d3d9_shader_px_ok", r->d3d9_shader_px_ok);
    kv_hex("d3d9_shader_present_hr", r->d3d9_shader_present_hr);
    kv_u32("d3d9_shader_ok", r->d3d9_shader_ok);
    kv_u32("d3d9_shader_fence", r->d3d9_shader_fence);
    kv_hex("d3d9_shader_mask", r->d3d9_shader_mask);
    kv_u32("d3d9_shader_branches", r->d3d9_shader_branches);
    kv_hex("d3d9_shader_translated_hr", r->translated_hr);
    kv_u32("d3d9_shader_translated", r->translated);
    kv_u32("d3d9_shader_fence_a", r->translated_fence[0]);
    kv_hex("d3d9_shader_mask_a", r->translated_mask[0]);
    kv_u32("d3d9_shader_fence_b", r->translated_fence[1]);
    kv_hex("d3d9_shader_mask_b", r->translated_mask[1]);
    if (g_ctx.opts.require_linear) {
        kv_hex("d3d9_linear_hr", r->linear_hr);
        kv_u32("d3d9_linear_px_match", r->linear_match);
        kv_u32("d3d9_linear_aniso_match", r->aniso_match);
    }
    if (g_ctx.opts.require_depth) {
        kv_hex("d3d9_depth_zcmp_caps", r->d3d9_depth_zcmp_caps);
        kv_hex("d3d9_depth_stencil_caps", r->d3d9_depth_stencil_caps);
        kv_hex("d3d9_depth_d24s8_hr", r->d3d9_depth_d24s8_hr);
        kv_hex("d3d9_depth_d16_hr", r->d3d9_depth_d16_hr);
        kv_hex("d3d9_depth_hr", r->d3d9_depth_hr);
        kv_u32("d3d9_depth_px_match", r->d3d9_depth_px_match);
        kv_u32("d3d9_depth_ok", r->d3d9_depth_ok);
    }
    kv_u32("d3d9_hal_ok", r->d3d9_hal_ok);

    /* Direct3D 9Ex */
    kv_hex("d3d9ex_obj_hr", r->d3d9ex_obj_hr);
    kv_u32("d3d9ex_obj_ok", r->d3d9ex_obj_ok);
    kv_u32("d3d9ex_adapters", r->d3d9ex_adapters);
    kv_hex("d3d9ex_luid_hr", r->d3d9ex_luid_hr);
    kv_u32("d3d9ex_luid_ok", r->d3d9ex_luid_ok);
    kv_u32("d3d9ex_luid_match_kmt", r->d3d9ex_luid_match_kmt);
    kv_hex("d3d9ex_mode_hr", r->d3d9ex_mode_hr);
    kv_hex("d3d9ex_dev_hw_hr", r->d3d9ex_dev_hw_hr);
    kv_hex("d3d9ex_dev_sw_hr", r->d3d9ex_dev_sw_hr);
    kv_u32("d3d9ex_dev_ok", r->d3d9ex_dev_ok);
    kv_u32("d3d9ex_vp_mode", r->d3d9ex_vp_mode);
    kv_hex("d3d9ex_state_hr", r->d3d9ex_state_hr);
    kv_hex("d3d9ex_draw_hr", r->d3d9ex_draw_hr);
    kv_hex("d3d9ex_readback_hr", r->d3d9ex_readback_hr);
    kv_u32("d3d9ex_px_match", r->d3d9ex_px_match);
    kv_u32("d3d9ex_px_ok", r->d3d9ex_px_ok);
    kv_hex("d3d9ex_present_hr", r->d3d9ex_present_hr);
    kv_u32("d3d9ex_ok", r->d3d9ex_ok);

    /* Summary */
    kv_u32("d3d9_hw_capable", r->d3d9_hw_capable);
    kv_u32("d3d9_sw_fallback", r->d3d9_sw_fallback);
    kv_u32("probe_tier", r->probe_tier);
    kv_u32("probe_ms", r->probe_ms);
    kv_u32("probe_pass", r->probe_pass);
    kv_u32("probe_complete", r->probe_complete);
}

static void init_unattempted_statuses(void) {
    G7D3D_REPORT *r = &g_ctx.rep;
    r->reg_accel_level       = -1;
    r->d3dkmt_open_nt        = 0xFFFFFFFFu;
    r->d3dkmt_drvver_nt      = 0xFFFFFFFFu;
    r->d3dkmt_seg_nt         = 0xFFFFFFFFu;
    r->dxgi_factory_hr       = 0xFFFFFFFFu;
    r->theme_name_hr         = 0xFFFFFFFFu;
    r->dwm_enabled_hr        = 0xFFFFFFFFu;
    r->dwm_nc_hr             = 0xFFFFFFFFu;
    r->dwm_ext_hr            = 0xFFFFFFFFu;
    r->dwm_capbtn_hr         = 0xFFFFFFFFu;
    r->dwm_color_hr          = 0xFFFFFFFFu;
    r->dwm_timing_hr         = 0xFFFFFFFFu;
    r->d3d9_mode_hr          = 0xFFFFFFFFu;
    r->d3d9_ident_hr         = 0xFFFFFFFFu;
    r->d3d9_check_hal_hr     = 0xFFFFFFFFu;
    r->d3d9_caps_hr          = 0xFFFFFFFFu;
    r->d3d9_ref_caps_hr      = 0xFFFFFFFFu;
    r->d3d9_dev_hw_hr        = 0xFFFFFFFFu;
    r->d3d9_dev_sw_hr        = 0xFFFFFFFFu;
    r->d3d9_ff_draw_hr       = 0xFFFFFFFFu;
    r->d3d9_ff_readback_hr   = 0xFFFFFFFFu;
    r->d3d9_ff_present_hr    = 0xFFFFFFFFu;
    r->d3d9_vdecl_hr         = 0xFFFFFFFFu;
    r->d3d9_vs_hr            = 0xFFFFFFFFu;
    r->d3d9_ps_hr            = 0xFFFFFFFFu;
    r->linear_hr = 0xFFFFFFFFu;
    r->d3d9_depth_d24s8_hr   = 0xFFFFFFFFu;
    r->d3d9_depth_d16_hr     = 0xFFFFFFFFu;
    r->d3d9_depth_hr         = 0xFFFFFFFFu;
    r->d3d9_shader_draw_hr   = 0xFFFFFFFFu;
    r->d3d9_shader_readback_hr = 0xFFFFFFFFu;
    r->d3d9_shader_present_hr  = 0xFFFFFFFFu;
    r->d3d9ex_obj_hr         = 0xFFFFFFFFu;
    r->d3d9ex_luid_hr        = 0xFFFFFFFFu;
    r->d3d9ex_mode_hr        = 0xFFFFFFFFu;
    r->d3d9ex_dev_hw_hr      = 0xFFFFFFFFu;
    r->d3d9ex_dev_sw_hr      = 0xFFFFFFFFu;
    r->d3d9ex_state_hr       = 0xFFFFFFFFu;
    r->d3d9ex_draw_hr        = 0xFFFFFFFFu;
    r->d3d9ex_readback_hr    = 0xFFFFFFFFu;
    r->d3d9ex_present_hr     = 0xFFFFFFFFu;
}

static UINT g7d3d_run(void) {
    ULONGLONG start_tick;
    ATOM cls_atom = 0;
    HWND hwnd = NULL;
    UINT exit_code;

    zero_bytes(&g_ctx, sizeof(g_ctx));
    init_unattempted_statuses();

    if (!probe_os_gate()) return G7D3D_EXIT_UNSUP_OS;
    if (!parse_cli()) return G7D3D_EXIT_USAGE_OR_IO;

    start_tick = GetTickCount64();

    probe_display_and_registry();
    probe_wddm();

    hwnd = create_probe_window(&cls_atom);
    if (hwnd) {
        probe_uxtheme_and_nc_frame(hwnd);
        probe_dwm(hwnd);
        probe_d3d9_and_ex(hwnd);

        if (g_ctx.opts.hold_ms > 0u) {
            ULONGLONG hold_start = GetTickCount64();
            for (;;) {
                ULONGLONG now = GetTickCount64();
                pump_messages();
                if (now >= hold_start && (now - hold_start) >= g_ctx.opts.hold_ms) break;
                Sleep(20);
            }
        }

        DestroyWindow(hwnd);
        hwnd = NULL;
        pump_messages();
    }
    if (cls_atom) {
        UnregisterClassW(L"G7D3DProbeWnd", GetModuleHandleW(NULL));
    }

    compute_summary(start_tick);
    format_report();

    if (!flush_report_outputs()) return G7D3D_EXIT_USAGE_OR_IO;
    if (!g_ctx.rep.wnd_ok) return G7D3D_EXIT_WND_FAIL;
    exit_code = g_ctx.rep.probe_pass ? G7D3D_EXIT_PASS : G7D3D_EXIT_FAIL;
    return exit_code;
}

void entry(void) {
    /* A failing lab driver must not leave a modal crash report on a timed boot. */
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    ExitProcess(g7d3d_run());
}
