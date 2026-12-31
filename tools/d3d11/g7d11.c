/* SPDX-License-Identifier: MIT
 * Freestanding Windows 7+ Direct3D 11 E2E pipeline & presentation probe.
 *
 * - Dynamic imports only for inbox d3d11.dll / dxgi.dll (from System32).
 * - Static imports limited to KERNEL32, USER32, GDI32 (zero CRT, zero DX SDK).
 * - Probes hardware D3D11 first, then falls back to WARP (distinguished clearly).
 * - Executes a real VS/PS SM 4.0 pipeline (embedded checked DXBC bytecode)
 *   into an R8G8B8A8_UNORM render target, reads back via a staging texture,
 *   and verifies clear, solid quadrants, RGB interpolation, and backface cull.
 * - Presents the verified result in a visible Win32 window via DXGI swap chain
 *   when supported or via GDI CreateDIBSection + BitBlt on XDDM.
 * - Finishes unattended in bounded time, emits concise ASCII key=value lines
 *   and HRESULTs on stdout, saves no private data, and changes no settings.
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

#include <stddef.h>
#include <stdint.h>
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include "g7d11_shaders.h"

#define G7_RT_W 256u
#define G7_RT_H 256u
#define G7_DEFAULT_HOLD_MS 1500u
#define G7_MAX_HOLD_MS     15000u

/* Expected cleared background RGBA (16, 32, 64, 255). */
#define G7_BG_R 0x10u
#define G7_BG_G 0x20u
#define G7_BG_B 0x40u
#define G7_BG_A 0xFFu

/* Exit codes */
#define G7_RC_OK       0u
#define G7_RC_FAIL     1u
#define G7_RC_BAD_ARG  2u
#define G7_RC_NO_D3D11 3u

/* Local GUID copies avoid linking external uuid/dxguid libraries. */
static const GUID G7_IID_IDXGIFactory = {
    0x7b7166ecU, 0x21c7U, 0x44aeU,
    { 0xb2, 0x1a, 0xc9, 0xae, 0x32, 0x1a, 0xe3, 0x69 }
};
static const GUID G7_IID_IDXGIFactory1 = {
    0x770aae78U, 0xf26fU, 0x4dbaU,
    { 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87 }
};
static const GUID G7_IID_IDXGIDevice = {
    0x54ec77faU, 0x1377U, 0x44e6U,
    { 0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c }
};
static const GUID G7_IID_ID3D11Texture2D = {
    0x6f15aaf2U, 0xd208U, 0x4e89U,
    { 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c }
};

typedef LONG (NTAPI *PFN_RtlGetVersion)(OSVERSIONINFOW *);
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1)(REFIID, void **);
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory)(REFIID, void **);
typedef HRESULT (WINAPI *PFN_D3D11CreateDevice)(
    IDXGIAdapter *,
    D3D_DRIVER_TYPE,
    HMODULE,
    UINT,
    const D3D_FEATURE_LEVEL *,
    UINT,
    UINT,
    ID3D11Device **,
    D3D_FEATURE_LEVEL *,
    ID3D11DeviceContext **
);

typedef struct {
    float x, y, z, w;
    float r, g, b, a;
} G7Vertex;

typedef struct {
    int force_warp;
    int hw_only;
    int force_gdi;
    int headless;
    int show_help;
    DWORD hold_ms;
} G7Config;

/* Static .bss pixel buffer avoids large stack frames / __chkstk_ms. */
static BYTE g_rgba[G7_RT_W * G7_RT_H * 4u];

static HANDLE g_stdout = INVALID_HANDLE_VALUE;
static HDC g_present_mem_dc = NULL;
static int g_use_gdi_paint = 0;
static volatile int g_window_closed = 0;

/* Freestanding memory primitives (also satisfy compiler-emitted calls). */
void *memset(void *dst, int val, size_t n) {
    volatile unsigned char *p = (volatile unsigned char *)dst;
    while (n--) *p++ = (unsigned char)val;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static void zero_mem(void *ptr, size_t n) {
    memset(ptr, 0, n);
}

/* --- Minimal ASCII stdout line builder (zero CRT, zero 64-bit div) --- */

typedef struct {
    char buf[512];
    DWORD len;
} OutBuf;

static void ob_init(OutBuf *o) {
    o->len = 0;
}

static void ob_ch(OutBuf *o, char c) {
    if (o->len + 1u < sizeof(o->buf)) {
        o->buf[o->len++] = c;
    }
}

static void ob_str(OutBuf *o, const char *s) {
    while (*s) ob_ch(o, *s++);
}

static void ob_u32(OutBuf *o, uint32_t v) {
    char tmp[12];
    int i = 0;
    if (v == 0u) {
        ob_ch(o, '0');
        return;
    }
    while (v > 0u && i < 12) {
        tmp[i++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (i > 0) ob_ch(o, tmp[--i]);
}

static void ob_hex(OutBuf *o, uint64_t v, int digits) {
    static const char hex[] = "0123456789ABCDEF";
    for (int i = digits - 1; i >= 0; --i) {
        ob_ch(o, hex[(v >> (unsigned)(i * 4)) & 0xFu]);
    }
}

static void ob_hr(OutBuf *o, HRESULT hr) {
    ob_str(o, "0x");
    ob_hex(o, (uint32_t)hr, 8);
}

static void ob_rgba(OutBuf *o, const BYTE *px) {
    uint32_t packed = ((uint32_t)px[0] << 24)
                    | ((uint32_t)px[1] << 16)
                    | ((uint32_t)px[2] << 8)
                    | ((uint32_t)px[3]);
    ob_hex(o, packed, 8);
}

static void ob_flush_line(OutBuf *o) {
    DWORD written = 0;
    ob_ch(o, '\r');
    ob_ch(o, '\n');
    if (g_stdout != INVALID_HANDLE_VALUE && g_stdout != NULL) {
        WriteFile(g_stdout, o->buf, o->len, &written, NULL);
    }
    o->len = 0;
}

static void emit_lit(const char *s) {
    OutBuf o;
    ob_init(&o);
    ob_str(&o, s);
    ob_flush_line(&o);
}

/* --- Command-line parser (ASCII, freestanding) --- */

static int tok_eq(const char *a, const char *end, const char *lit) {
    while (a < end && *lit) {
        if (*a != *lit) return 0;
        ++a;
        ++lit;
    }
    return a == end && *lit == '\0';
}

static int parse_u32_tok(const char *a, const char *end, DWORD *out) {
    DWORD v = 0;
    if (a >= end) return 0;
    while (a < end) {
        char c = *a++;
        if (c < '0' || c > '9') return 0;
        if (v > (0xFFFFFFFFu - (DWORD)(c - '0')) / 10u) return 0;
        v = v * 10u + (DWORD)(c - '0');
    }
    *out = v;
    return 1;
}

static int parse_args(G7Config *cfg) {
    const char *p = GetCommandLineA();
    cfg->force_warp = 0;
    cfg->hw_only = 0;
    cfg->force_gdi = 0;
    cfg->headless = 0;
    cfg->show_help = 0;
    cfg->hold_ms = G7_DEFAULT_HOLD_MS;

    if (!p) return 1;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '"') {
        ++p;
        while (*p && *p != '"') ++p;
        if (*p == '"') ++p;
    } else {
        while (*p && *p != ' ' && *p != '\t') ++p;
    }

    for (;;) {
        const char *tok, *end;
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        tok = p;
        while (*p && *p != ' ' && *p != '\t') ++p;
        end = p;

        if (tok_eq(tok, end, "--warp")) {
            cfg->force_warp = 1;
        } else if (tok_eq(tok, end, "--hardware") || tok_eq(tok, end, "--hw-only")) {
            cfg->hw_only = 1;
        } else if (tok_eq(tok, end, "--gdi")) {
            cfg->force_gdi = 1;
        } else if (tok_eq(tok, end, "--headless")) {
            cfg->headless = 1;
        } else if (tok_eq(tok, end, "--help") || tok_eq(tok, end, "-h") || tok_eq(tok, end, "/?")) {
            cfg->show_help = 1;
            return 1;
        } else if (tok_eq(tok, end, "--hold-ms")) {
            DWORD ms = 0;
            while (*p == ' ' || *p == '\t') ++p;
            tok = p;
            while (*p && *p != ' ' && *p != '\t') ++p;
            end = p;
            if (!parse_u32_tok(tok, end, &ms) || ms > G7_MAX_HOLD_MS) return 0;
            cfg->hold_ms = ms;
        } else {
            return 0;
        }
    }

    if (cfg->force_warp && cfg->hw_only) return 0;
    return 1;
}

static void emit_usage(void) {
    emit_lit("usage=G7D11.EXE [--warp|--hardware] [--gdi|--headless] [--hold-ms 0..15000]");
}

/* --- Load inbox DLL strictly from System32 --- */

static HMODULE load_system_dll(const char *dll_name) {
    char path[MAX_PATH + 32];
    UINT n = GetSystemDirectoryA(path, MAX_PATH);
    size_t i = 0;
    if (n == 0u || n >= MAX_PATH - 1u) return NULL;
    if (path[n - 1u] != '\\') path[n++] = '\\';
    while (dll_name[i] && n + 1u < sizeof(path)) {
        path[n++] = dll_name[i++];
    }
    path[n] = '\0';
    return LoadLibraryA(path);
}

static const char *fl_name(D3D_FEATURE_LEVEL fl) {
    switch (fl) {
        case D3D_FEATURE_LEVEL_11_0: return "11_0";
        case D3D_FEATURE_LEVEL_10_1: return "10_1";
        case D3D_FEATURE_LEVEL_10_0: return "10_0";
        case D3D_FEATURE_LEVEL_9_3:  return "9_3";
        case D3D_FEATURE_LEVEL_9_2:  return "9_2";
        case D3D_FEATURE_LEVEL_9_1:  return "9_1";
        default:                     return "unknown";
    }
}

/* --- Pixel validation helpers --- */

static const BYTE *px_at(UINT x, UINT y) {
    return &g_rgba[(y * G7_RT_W + x) * 4u];
}

static int abs_diff_u8(BYTE a, BYTE b) {
    return (a >= b) ? (int)(a - b) : (int)(b - a);
}

static int px_near(const BYTE *p, BYTE r, BYTE g, BYTE b, BYTE a, int tol) {
    return abs_diff_u8(p[0], r) <= tol
        && abs_diff_u8(p[1], g) <= tol
        && abs_diff_u8(p[2], b) <= tol
        && abs_diff_u8(p[3], a) <= tol;
}

/* --- Visible Win32 window --- */

static LRESULT CALLBACK g7_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            if (g_use_gdi_paint) return 1;
            break;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            if (hdc && g_use_gdi_paint && g_present_mem_dc) {
                BitBlt(hdc, 0, 0, (int)G7_RT_W, (int)G7_RT_H,
                       g_present_mem_dc, 0, 0, SRCCOPY);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CLOSE:
            g_window_closed = 1;
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            g_window_closed = 1;
            return 0;
        default:
            break;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static void pump_messages(DWORD hold_ms) {
    DWORD start = GetTickCount();
    MSG msg;
    for (;;) {
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (g_window_closed) break;
        if (hold_ms == 0u || (DWORD)(GetTickCount() - start) >= hold_ms) break;
        Sleep(15);
    }
}

/* A successful render-target readback can still leave a blank desktop.
 * Sample three interior points, only when our own window covers them. */
static int visible_frame(HWND hwnd) {
    POINT points[] = {{64, 64}, {192, 64}, {64, 192}};
    for (unsigned i = 0; i < 3; i++)
        if (!ClientToScreen(hwnd, &points[i])) return 0;
    for (unsigned attempt = 0; attempt < 6; attempt++) {
        pump_messages(80);
        if (g_window_closed) return 0;
        HDC dc = GetDC(NULL);
        if (!dc) return 0;
        int match = 1;
        for (unsigned i = 0; i < 3; i++) {
            POINT pt = points[i];
            if (WindowFromPoint(pt) != hwnd) { match = 0; break; }
            COLORREF c = GetPixel(dc, pt.x, pt.y);
            if (c == CLR_INVALID ||
                abs_diff_u8(GetRValue(c), i == 0 ? 255 : 0) > 32 ||
                abs_diff_u8(GetGValue(c), i == 1 ? 255 : 0) > 32 ||
                abs_diff_u8(GetBValue(c), i == 2 ? 255 : 0) > 32) {
                match = 0;
                break;
            }
        }
        ReleaseDC(NULL, dc);
        if (match) return 1;
    }
    return 0;
}

/* --- Main entry point --- */

void entry(void) {
    G7Config cfg;
    OutBuf o;
    OSVERSIONINFOW osvi;
    HMODULE h_ntdll, h_d3d11 = NULL, h_dxgi = NULL;
    PFN_RtlGetVersion pRtlGetVersion = NULL;
    PFN_D3D11CreateDevice pD3D11CreateDevice = NULL;
    PFN_CreateDXGIFactory1 pCreateDXGIFactory1 = NULL;
    PFN_CreateDXGIFactory pCreateDXGIFactory = NULL;

    IDXGIFactory *dxgi_factory = NULL;
    IDXGIAdapter *enum_adapter = NULL;
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    IDXGIDevice *dxgi_dev = NULL;
    IDXGIAdapter *dev_adapter = NULL;
    IDXGIFactory *dev_factory = NULL;
    IDXGISwapChain *swapchain = NULL;

    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    ID3D11InputLayout *il = NULL;
    ID3D11Texture2D *rt_tex = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    ID3D11Texture2D *staging_tex = NULL;
    ID3D11Buffer *vb = NULL;
    ID3D11RasterizerState *rs = NULL;
    ID3D11BlendState *bs = NULL;

    HWND hwnd = NULL;
    ATOM wnd_atom = 0;
    HINSTANCE hinst = GetModuleHandleA(NULL);
    HBITMAP dib_bmp = NULL;
    HGDIOBJ old_bmp = NULL;
    void *dib_bits = NULL;

    HRESULT dxgi_factory_hr = E_NOTIMPL;
    HRESULT dxgi_enum0_hr = E_NOTIMPL;
    HRESULT hw_hr = E_NOTIMPL;
    HRESULT warp_hr = E_NOTIMPL;
    HRESULT dev_adapter_hr = E_NOTIMPL;
    HRESULT vs_hr = E_NOTIMPL, ps_hr = E_NOTIMPL, il_hr = E_NOTIMPL;
    HRESULT rt_hr = E_NOTIMPL, rtv_hr = E_NOTIMPL, staging_hr = E_NOTIMPL;
    HRESULT vb_hr = E_NOTIMPL, rs_hr = E_NOTIMPL, bs_hr = E_NOTIMPL;
    HRESULT map_hr = E_NOTIMPL;
    HRESULT swapchain_hr = E_NOTIMPL;
    HRESULT dxgi_present_hr = E_NOTIMPL;

    D3D_FEATURE_LEVEL obtained_fl = (D3D_FEATURE_LEVEL)0;
    const char *driver_str = "none";
    const char *present_str = "none";
    int hw_attempted = 0, hw_ok = 0;
    int warp_attempted = 0, warp_ok = 0;
    int readback_ok = 0;
    int window_ok = 0;
    int swapchain_ok = 0, dxgi_present_ok = 0;
    int gdi_present_ok = 0, screen_match = 0;
    UINT adapter_vendor = 0, adapter_device = 0;
    UINT readback_pitch = 0;
    UINT nonbg_px = 0;
    uint64_t frame_hash = 14695981039346656037ULL;
    UINT exit_code = G7_RC_FAIL;

    /* Suppress modal system popups for strictly unattended execution. */
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    g_stdout = GetStdHandle(STD_OUTPUT_HANDLE);

    if (!parse_args(&cfg)) {
        emit_lit("error=bad_arg");
        emit_usage();
        ExitProcess(G7_RC_BAD_ARG);
    }
    if (cfg.show_help) {
        emit_usage();
        ExitProcess(G7_RC_OK);
    }

    /* Report OS version via dynamic ntdll!RtlGetVersion and desktop metrics. */
    zero_mem(&osvi, sizeof(osvi));
    osvi.dwOSVersionInfoSize = sizeof(osvi);
    h_ntdll = GetModuleHandleA("ntdll.dll");
    if (h_ntdll) {
        pRtlGetVersion = (PFN_RtlGetVersion)(void *)GetProcAddress(h_ntdll, "RtlGetVersion");
        if (pRtlGetVersion) pRtlGetVersion(&osvi);
    }

    ob_init(&o);
    ob_str(&o, "tool=G7D11 arch=");
#if defined(_WIN64)
    ob_str(&o, "x64");
#else
    ob_str(&o, "x86");
#endif
    ob_str(&o, " os=");
    ob_u32(&o, osvi.dwMajorVersion);
    ob_ch(&o, '.');
    ob_u32(&o, osvi.dwMinorVersion);
    ob_ch(&o, '.');
    ob_u32(&o, osvi.dwBuildNumber);
    ob_str(&o, " display=");
    ob_u32(&o, (uint32_t)GetSystemMetrics(SM_CXSCREEN));
    ob_ch(&o, 'x');
    ob_u32(&o, (uint32_t)GetSystemMetrics(SM_CYSCREEN));
    ob_flush_line(&o);

    /* Load inbox d3d11.dll and dxgi.dll from System32. */
    h_d3d11 = load_system_dll("d3d11.dll");
    h_dxgi = load_system_dll("dxgi.dll");
    if (h_d3d11) {
        pD3D11CreateDevice = (PFN_D3D11CreateDevice)(void *)GetProcAddress(
            h_d3d11, "D3D11CreateDevice");
    }
    if (h_dxgi) {
        pCreateDXGIFactory1 = (PFN_CreateDXGIFactory1)(void *)GetProcAddress(
            h_dxgi, "CreateDXGIFactory1");
        pCreateDXGIFactory = (PFN_CreateDXGIFactory)(void *)GetProcAddress(
            h_dxgi, "CreateDXGIFactory");
    }

    ob_init(&o);
    ob_str(&o, "dll_d3d11_ok=");
    ob_u32(&o, (pD3D11CreateDevice != NULL) ? 1u : 0u);
    ob_str(&o, " dll_dxgi_ok=");
    ob_u32(&o, (pCreateDXGIFactory1 != NULL || pCreateDXGIFactory != NULL) ? 1u : 0u);
    ob_flush_line(&o);

    if (!pD3D11CreateDevice) {
        exit_code = G7_RC_NO_D3D11;
        goto done;
    }

    /* Probe DXGI factory & adapter 0 (non-fatal on XDDM). */
    if (pCreateDXGIFactory1) {
        dxgi_factory_hr = pCreateDXGIFactory1(&G7_IID_IDXGIFactory1, (void **)&dxgi_factory);
    }
    if ((!dxgi_factory || FAILED(dxgi_factory_hr)) && pCreateDXGIFactory) {
        dxgi_factory_hr = pCreateDXGIFactory(&G7_IID_IDXGIFactory, (void **)&dxgi_factory);
    }
    if (SUCCEEDED(dxgi_factory_hr) && dxgi_factory) {
        dxgi_enum0_hr = IDXGIFactory_EnumAdapters(dxgi_factory, 0, &enum_adapter);
        if (SUCCEEDED(dxgi_enum0_hr) && enum_adapter) {
            DXGI_ADAPTER_DESC desc;
            zero_mem(&desc, sizeof(desc));
            if (SUCCEEDED(IDXGIAdapter_GetDesc(enum_adapter, &desc))) {
                adapter_vendor = desc.VendorId;
                adapter_device = desc.DeviceId;
            }
        }
    }

    ob_init(&o);
    ob_str(&o, "dxgi_factory_hr=");
    ob_hr(&o, dxgi_factory_hr);
    ob_str(&o, " dxgi_enum0_hr=");
    ob_hr(&o, dxgi_enum0_hr);
    ob_flush_line(&o);

    /* Feature levels supporting Shader Model 4.0 (Win7 SP1 WARP supports 10_1). */
    static const D3D_FEATURE_LEVEL fl_list[3] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };

    /* 1. Try native hardware device first unless --warp was specified. */
    if (!cfg.force_warp) {
        hw_attempted = 1;
        hw_hr = pD3D11CreateDevice(
            NULL,
            D3D_DRIVER_TYPE_HARDWARE,
            NULL,
            0,
            fl_list,
            3,
            D3D11_SDK_VERSION,
            &dev,
            &obtained_fl,
            &ctx
        );
        if (SUCCEEDED(hw_hr) && dev && ctx) {
            hw_ok = 1;
            driver_str = "hardware";
        }
    }

    /* 2. Fall back to WARP unless hardware succeeded or --hardware was specified. */
    if (!hw_ok && !cfg.hw_only) {
        warp_attempted = 1;
        warp_hr = pD3D11CreateDevice(
            NULL,
            D3D_DRIVER_TYPE_WARP,
            NULL,
            0,
            fl_list,
            3,
            D3D11_SDK_VERSION,
            &dev,
            &obtained_fl,
            &ctx
        );
        if (SUCCEEDED(warp_hr) && dev && ctx) {
            warp_ok = 1;
            driver_str = "warp";
        }
    }

    ob_init(&o);
    ob_str(&o, "hw_attempted=");
    ob_u32(&o, (uint32_t)hw_attempted);
    ob_str(&o, " hw_hr=");
    ob_hr(&o, hw_hr);
    ob_str(&o, " hw_ok=");
    ob_u32(&o, (uint32_t)hw_ok);
    ob_flush_line(&o);

    ob_init(&o);
    ob_str(&o, "warp_attempted=");
    ob_u32(&o, (uint32_t)warp_attempted);
    ob_str(&o, " warp_hr=");
    ob_hr(&o, warp_hr);
    ob_str(&o, " warp_ok=");
    ob_u32(&o, (uint32_t)warp_ok);
    ob_flush_line(&o);

    ob_init(&o);
    ob_str(&o, "driver=");
    ob_str(&o, driver_str);
    ob_str(&o, " feature_level=");
    ob_str(&o, obtained_fl ? fl_name(obtained_fl) : "none");
    ob_str(&o, " feature_level_hex=0x");
    ob_hex(&o, (uint32_t)obtained_fl, 4);
    ob_flush_line(&o);

    if (!dev || !ctx) {
        goto done;
    }

    /* Query active device's DXGI adapter (non-fatal on XDDM WARP). */
    dev_adapter_hr = ID3D11Device_QueryInterface(dev, &G7_IID_IDXGIDevice, (void **)&dxgi_dev);
    if (SUCCEEDED(dev_adapter_hr) && dxgi_dev) {
        dev_adapter_hr = IDXGIDevice_GetAdapter(dxgi_dev, &dev_adapter);
        if (SUCCEEDED(dev_adapter_hr) && dev_adapter) {
            DXGI_ADAPTER_DESC desc;
            zero_mem(&desc, sizeof(desc));
            if (SUCCEEDED(IDXGIAdapter_GetDesc(dev_adapter, &desc))) {
                adapter_vendor = desc.VendorId;
                adapter_device = desc.DeviceId;
            }
            IDXGIAdapter_GetParent(dev_adapter, &G7_IID_IDXGIFactory, (void **)&dev_factory);
        }
    }

    ob_init(&o);
    ob_str(&o, "device_adapter_hr=");
    ob_hr(&o, dev_adapter_hr);
    ob_str(&o, " adapter_vendor=0x");
    ob_hex(&o, adapter_vendor, 4);
    ob_str(&o, " adapter_device=0x");
    ob_hex(&o, adapter_device, 4);
    ob_flush_line(&o);

    /* --- Build real D3D11 rendering pipeline with embedded SM 4.0 DXBC --- */
    vs_hr = ID3D11Device_CreateVertexShader(
        dev, g7d11_vs_4_0, sizeof(g7d11_vs_4_0), NULL, &vs);
    ps_hr = ID3D11Device_CreatePixelShader(
        dev, g7d11_ps_4_0, sizeof(g7d11_ps_4_0), NULL, &ps);

    static const D3D11_INPUT_ELEMENT_DESC il_desc[2] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,  0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 }
    };
    il_hr = ID3D11Device_CreateInputLayout(
        dev, il_desc, 2, g7d11_vs_4_0, sizeof(g7d11_vs_4_0), &il);

    ob_init(&o);
    ob_str(&o, "pipeline_vs_hr=");
    ob_hr(&o, vs_hr);
    ob_str(&o, " pipeline_ps_hr=");
    ob_hr(&o, ps_hr);
    ob_str(&o, " pipeline_il_hr=");
    ob_hr(&o, il_hr);
    ob_flush_line(&o);

    if (FAILED(vs_hr) || FAILED(ps_hr) || FAILED(il_hr) || !vs || !ps || !il) {
        goto done;
    }

    D3D11_TEXTURE2D_DESC td;
    zero_mem(&td, sizeof(td));
    td.Width = G7_RT_W;
    td.Height = G7_RT_H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    rt_hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt_tex);
    if (SUCCEEDED(rt_hr) && rt_tex) {
        rtv_hr = ID3D11Device_CreateRenderTargetView(
            dev, (ID3D11Resource *)rt_tex, NULL, &rtv);
    }

    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging_hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &staging_tex);

    /* Geometry (CW screen-space front-facing quads/triangle + 1 CCW backface cull test). */
    static const G7Vertex verts[24] = {
        /* Top-Left Red quad: NDC x[-0.875,-0.125], y[+0.125,+0.875] -> px [16..111, 16..111] */
        { -0.875f,  0.875f, 0.5f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
        { -0.125f,  0.875f, 0.5f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
        { -0.125f,  0.125f, 0.5f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
        { -0.875f,  0.875f, 0.5f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
        { -0.125f,  0.125f, 0.5f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
        { -0.875f,  0.125f, 0.5f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },

        /* Top-Right Green quad: NDC x[+0.125,+0.875], y[+0.125,+0.875] -> px [144..239, 16..111] */
        {  0.125f,  0.875f, 0.5f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f },
        {  0.875f,  0.875f, 0.5f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f },
        {  0.875f,  0.125f, 0.5f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f },
        {  0.125f,  0.875f, 0.5f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f },
        {  0.875f,  0.125f, 0.5f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f },
        {  0.125f,  0.125f, 0.5f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f },

        /* Bottom-Left Blue quad: NDC x[-0.875,-0.125], y[-0.875,-0.125] -> px [16..111, 144..239] */
        { -0.875f, -0.125f, 0.5f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f },
        { -0.125f, -0.125f, 0.5f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f },
        { -0.125f, -0.875f, 0.5f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f },
        { -0.875f, -0.125f, 0.5f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f },
        { -0.125f, -0.875f, 0.5f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f },
        { -0.875f, -0.875f, 0.5f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f },

        /* Bottom-Right interpolated RGB triangle (CW front-facing) */
        {  0.500f, -0.125f, 0.5f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
        {  0.875f, -0.875f, 0.5f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f },
        {  0.125f, -0.875f, 0.5f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f },

        /* Center CCW back-facing Magenta triangle: must be culled under D3D11_CULL_BACK */
        {  0.000f,  0.0625f, 0.5f, 1.0f, 1.0f, 0.0f, 1.0f, 1.0f },
        { -0.0625f,-0.0625f, 0.5f, 1.0f, 1.0f, 0.0f, 1.0f, 1.0f },
        {  0.0625f,-0.0625f, 0.5f, 1.0f, 1.0f, 0.0f, 1.0f, 1.0f }
    };

    D3D11_BUFFER_DESC bd;
    D3D11_SUBRESOURCE_DATA init_data;
    zero_mem(&bd, sizeof(bd));
    zero_mem(&init_data, sizeof(init_data));
    bd.ByteWidth = (UINT)sizeof(verts);
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    init_data.pSysMem = verts;
    vb_hr = ID3D11Device_CreateBuffer(dev, &bd, &init_data, &vb);

    D3D11_RASTERIZER_DESC rsd;
    zero_mem(&rsd, sizeof(rsd));
    rsd.FillMode = D3D11_FILL_SOLID;
    rsd.CullMode = D3D11_CULL_BACK;
    rsd.FrontCounterClockwise = FALSE;
    rsd.DepthClipEnable = TRUE;
    rs_hr = ID3D11Device_CreateRasterizerState(dev, &rsd, &rs);

    D3D11_BLEND_DESC bsd;
    zero_mem(&bsd, sizeof(bsd));
    bsd.RenderTarget[0].BlendEnable = FALSE;
    bsd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    bs_hr = ID3D11Device_CreateBlendState(dev, &bsd, &bs);

    ob_init(&o);
    ob_str(&o, "pipeline_rt_hr=");
    ob_hr(&o, rt_hr);
    ob_str(&o, " pipeline_rtv_hr=");
    ob_hr(&o, rtv_hr);
    ob_str(&o, " pipeline_staging_hr=");
    ob_hr(&o, staging_hr);
    ob_str(&o, " pipeline_vb_hr=");
    ob_hr(&o, vb_hr);
    ob_flush_line(&o);

    ob_init(&o);
    ob_str(&o, "pipeline_rs_hr=");
    ob_hr(&o, rs_hr);
    ob_str(&o, " pipeline_bs_hr=");
    ob_hr(&o, bs_hr);
    ob_flush_line(&o);

    if (FAILED(rt_hr) || FAILED(rtv_hr) || FAILED(staging_hr) || FAILED(vb_hr)
        || FAILED(rs_hr) || FAILED(bs_hr) || !rt_tex || !rtv || !staging_tex
        || !vb || !rs || !bs) {
        goto done;
    }

    /* Bind pipeline, clear, draw, copy to staging, map and read back pixels. */
    {
        static const FLOAT clear_col[4] = {
            (FLOAT)G7_BG_R / 255.0f,
            (FLOAT)G7_BG_G / 255.0f,
            (FLOAT)G7_BG_B / 255.0f,
            1.0f
        };
        static const FLOAT blend_factor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        UINT stride = (UINT)sizeof(G7Vertex);
        UINT offset = 0;
        D3D11_VIEWPORT vp;
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = 0.0f;
        vp.Width = (FLOAT)G7_RT_W;
        vp.Height = (FLOAT)G7_RT_H;
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;

        ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
        ID3D11DeviceContext_OMSetBlendState(ctx, bs, blend_factor, 0xFFFFFFFFu);
        ID3D11DeviceContext_RSSetState(ctx, rs);
        ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
        ID3D11DeviceContext_IASetInputLayout(ctx, il);
        ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &vb, &stride, &offset);
        ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
        ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);

        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clear_col);
        ID3D11DeviceContext_Draw(ctx, 24, 0);
        ID3D11DeviceContext_CopyResource(
            ctx, (ID3D11Resource *)staging_tex, (ID3D11Resource *)rt_tex);
    }

    {
        D3D11_MAPPED_SUBRESOURCE mapped;
        zero_mem(&mapped, sizeof(mapped));
        map_hr = ID3D11DeviceContext_Map(
            ctx, (ID3D11Resource *)staging_tex, 0, D3D11_MAP_READ, 0, &mapped);
        if (SUCCEEDED(map_hr) && mapped.pData && mapped.RowPitch >= G7_RT_W * 4u) {
            readback_pitch = mapped.RowPitch;
            for (UINT y = 0; y < G7_RT_H; ++y) {
                const BYTE *src_row = ((const BYTE *)mapped.pData) + (size_t)y * mapped.RowPitch;
                BYTE *dst_row = &g_rgba[y * G7_RT_W * 4u];
                memcpy(dst_row, src_row, G7_RT_W * 4u);
                for (UINT x = 0; x < G7_RT_W; ++x) {
                    const BYTE *p = &dst_row[x * 4u];
                    for (UINT c = 0; c < 4u; ++c) {
                        frame_hash ^= (uint64_t)p[c];
                        frame_hash *= 1099511628211ULL;
                    }
                    if (!px_near(p, G7_BG_R, G7_BG_G, G7_BG_B, G7_BG_A, 1)) {
                        ++nonbg_px;
                    }
                }
            }
        }
        if (SUCCEEDED(map_hr)) {
            ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)staging_tex, 0);
        }
    }

    /* Validate pixel readback across clear, solid quads, interpolation, and backface cull. */
    if (SUCCEEDED(map_hr) && readback_pitch >= G7_RT_W * 4u) {
        const BYTE *p_bg    = px_at(8, 8);
        const BYTE *p_cull  = px_at(128, 128);
        const BYTE *p_red   = px_at(64, 64);
        const BYTE *p_green = px_at(192, 64);
        const BYTE *p_blue  = px_at(64, 192);
        const BYTE *p_grad  = px_at(192, 208);
        const BYTE *p_gr    = px_at(192, 160);
        const BYTE *p_gg    = px_at(224, 232);
        const BYTE *p_gb    = px_at(160, 232);

        int ok_bg    = px_near(p_bg,    G7_BG_R, G7_BG_G, G7_BG_B, G7_BG_A, 1);
        int ok_cull  = px_near(p_cull,  G7_BG_R, G7_BG_G, G7_BG_B, G7_BG_A, 1);
        int ok_red   = px_near(p_red,   255, 0, 0, 255, 1);
        int ok_green = px_near(p_green, 0, 255, 0, 255, 1);
        int ok_blue  = px_near(p_blue,  0, 0, 255, 255, 1);
        int ok_grad  = (p_grad[0] >= 74 && p_grad[0] <= 96)
                    && (p_grad[1] >= 74 && p_grad[1] <= 96)
                    && (p_grad[2] >= 74 && p_grad[2] <= 96)
                    && (p_grad[3] >= 254);
        int ok_gr    = (p_gr[0] > (int)p_gr[1] + 80) && (p_gr[0] > (int)p_gr[2] + 80) && (p_gr[3] >= 254);
        int ok_gg    = (p_gg[1] > (int)p_gg[0] + 80) && (p_gg[1] > (int)p_gg[2] + 80) && (p_gg[3] >= 254);
        int ok_gb    = (p_gb[2] > (int)p_gb[0] + 80) && (p_gb[2] > (int)p_gb[1] + 80) && (p_gb[3] >= 254);
        int ok_count = (nonbg_px >= 31800u && nonbg_px <= 32700u);

        readback_ok = ok_bg && ok_cull && ok_red && ok_green && ok_blue
                   && ok_grad && ok_gr && ok_gg && ok_gb && ok_count;

        ob_init(&o);
        ob_str(&o, "pipeline_map_hr=");
        ob_hr(&o, map_hr);
        ob_str(&o, " readback_ok=");
        ob_u32(&o, (uint32_t)readback_ok);
        ob_str(&o, " readback_pitch=");
        ob_u32(&o, readback_pitch);
        ob_str(&o, " nonbg_px=");
        ob_u32(&o, nonbg_px);
        ob_str(&o, " frame_hash=0x");
        ob_hex(&o, frame_hash, 16);
        ob_flush_line(&o);

        ob_init(&o);
        ob_str(&o, "px_bg=");    ob_rgba(&o, p_bg);
        ob_str(&o, " px_cull="); ob_rgba(&o, p_cull);
        ob_str(&o, " px_red=");  ob_rgba(&o, p_red);
        ob_str(&o, " px_green=");ob_rgba(&o, p_green);
        ob_str(&o, " px_blue="); ob_rgba(&o, p_blue);
        ob_str(&o, " px_grad="); ob_rgba(&o, p_grad);
        ob_flush_line(&o);
    } else {
        ob_init(&o);
        ob_str(&o, "pipeline_map_hr=");
        ob_hr(&o, map_hr);
        ob_str(&o, " readback_ok=0");
        ob_flush_line(&o);
        goto done;
    }

    /* --- Visible presentation path: try DXGI swap chain, fall back to GDI DIB --- */
    if (!cfg.headless) {
        WNDCLASSEXA wc;
        RECT rc;
        DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE;
        zero_mem(&wc, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.style = CS_OWNDC;
        wc.lpfnWndProc = g7_wndproc;
        wc.hInstance = hinst;
        wc.lpszClassName = "Glass7D3D11ProbeWnd";
        wnd_atom = RegisterClassExA(&wc);

        rc.left = 0;
        rc.top = 0;
        rc.right = (LONG)G7_RT_W;
        rc.bottom = (LONG)G7_RT_H;
        AdjustWindowRectEx(&rc, style, FALSE, 0);

        if (wnd_atom) {
            hwnd = CreateWindowExA(
                WS_EX_TOPMOST,
                wc.lpszClassName,
                "Glass7 D3D11 E2E",
                style,
                64,
                64,
                rc.right - rc.left,
                rc.bottom - rc.top,
                NULL,
                NULL,
                hinst,
                NULL
            );
        }
        window_ok = (hwnd != NULL) ? 1 : 0;

        if (hwnd) {
            ShowWindow(hwnd, SW_SHOWNORMAL);
            ShowWindow(hwnd, SW_RESTORE);
            UpdateWindow(hwnd);
            pump_messages(150);

            /* Probe DXGI swap chain unless --gdi forces GDI presentation. */
            if (!cfg.force_gdi) {
                IDXGIFactory *sc_factory = dev_factory ? dev_factory : dxgi_factory;
                if (sc_factory) {
                    DXGI_SWAP_CHAIN_DESC scd;
                    zero_mem(&scd, sizeof(scd));
                    scd.BufferCount = 1;
                    scd.BufferDesc.Width = G7_RT_W;
                    scd.BufferDesc.Height = G7_RT_H;
                    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                    scd.OutputWindow = hwnd;
                    scd.SampleDesc.Count = 1;
                    scd.SampleDesc.Quality = 0;
                    scd.Windowed = TRUE;
                    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

                    swapchain_hr = IDXGIFactory_CreateSwapChain(
                        sc_factory, (IUnknown *)dev, &scd, &swapchain);
                    if (SUCCEEDED(swapchain_hr) && swapchain) {
                        ID3D11Texture2D *bb = NULL;
                        swapchain_ok = 1;
                        IDXGIFactory_MakeWindowAssociation(
                            sc_factory, hwnd, DXGI_MWA_NO_ALT_ENTER);
                        dxgi_present_hr = IDXGISwapChain_GetBuffer(
                            swapchain, 0, &G7_IID_ID3D11Texture2D, (void **)&bb);
                        if (SUCCEEDED(dxgi_present_hr) && bb) {
                            for (int attempt = 0; attempt < 4; attempt++) {
                                ID3D11DeviceContext_CopyResource(
                                    ctx, (ID3D11Resource *)bb, (ID3D11Resource *)rt_tex);
                                dxgi_present_hr = IDXGISwapChain_Present(swapchain, 0, 0);
                                if (dxgi_present_hr != DXGI_STATUS_OCCLUDED) break;
                                pump_messages(150);
                            }
                            ID3D11Texture2D_Release(bb);
                            if (dxgi_present_hr == S_OK && visible_frame(hwnd)) {
                                dxgi_present_ok = 1;
                                screen_match = 1;
                                present_str = "dxgi";
                            }
                        }
                    }
                }
            }

            /* XDDM-safe visible GDI presentation from verified D3D11 readback buffer. */
            if (!dxgi_present_ok && !g_window_closed) {
                if (swapchain) {
                    IDXGISwapChain_Release(swapchain);
                    swapchain = NULL;
                }
                BITMAPINFO bmi;
                zero_mem(&bmi, sizeof(bmi));
                bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bmi.bmiHeader.biWidth = (LONG)G7_RT_W;
                bmi.bmiHeader.biHeight = -(LONG)G7_RT_H; /* top-down 32bpp BGRA */
                bmi.bmiHeader.biPlanes = 1;
                bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;

                g_present_mem_dc = CreateCompatibleDC(NULL);
                if (g_present_mem_dc) {
                    dib_bmp = CreateDIBSection(
                        g_present_mem_dc, &bmi, DIB_RGB_COLORS, &dib_bits, NULL, 0);
                    if (dib_bmp && dib_bits) {
                        BYTE *dst = (BYTE *)dib_bits;
                        for (UINT i = 0; i < G7_RT_W * G7_RT_H; ++i) {
                            dst[i * 4u + 0u] = g_rgba[i * 4u + 2u]; /* B */
                            dst[i * 4u + 1u] = g_rgba[i * 4u + 1u]; /* G */
                            dst[i * 4u + 2u] = g_rgba[i * 4u + 0u]; /* R */
                            dst[i * 4u + 3u] = 0xFFu;               /* X */
                        }
                        old_bmp = SelectObject(g_present_mem_dc, dib_bmp);
                        g_use_gdi_paint = 1;
                        InvalidateRect(hwnd, NULL, FALSE);
                        UpdateWindow(hwnd);

                        HDC wdc = GetDC(hwnd);
                        if (wdc) {
                            if (BitBlt(wdc, 0, 0, (int)G7_RT_W, (int)G7_RT_H,
                                       g_present_mem_dc, 0, 0, SRCCOPY)) {
                                GdiFlush();
                                gdi_present_ok = 1;
                                present_str = "gdi";

                            }
                            ReleaseDC(hwnd, wdc);
                            if (gdi_present_ok) screen_match = visible_frame(hwnd);
                        }
                    }
                }
            }

            pump_messages(cfg.hold_ms);
        }
    }

    ob_init(&o);
    ob_str(&o, "window_ok=");
    ob_u32(&o, (uint32_t)window_ok);
    ob_str(&o, " swapchain_hr=");
    ob_hr(&o, swapchain_hr);
    ob_str(&o, " swapchain_ok=");
    ob_u32(&o, (uint32_t)swapchain_ok);
    ob_str(&o, " dxgi_present_hr=");
    ob_hr(&o, dxgi_present_hr);
    ob_flush_line(&o);

    ob_init(&o);
    ob_str(&o, "present_path=");
    ob_str(&o, present_str);
    ob_str(&o, " gdi_present_ok=");
    ob_u32(&o, (uint32_t)gdi_present_ok);
    ob_str(&o, " screen_match=");
    ob_u32(&o, (uint32_t)screen_match);
    ob_str(&o, " hold_ms=");
    ob_u32(&o, cfg.headless ? 0u : cfg.hold_ms);
    ob_flush_line(&o);

    if (readback_ok && (cfg.headless || (screen_match && (dxgi_present_ok || gdi_present_ok)))) {
        exit_code = G7_RC_OK;
    }

done:
    g_use_gdi_paint = 0;
    if (hwnd) DestroyWindow(hwnd);
    if (wnd_atom) UnregisterClassA("Glass7D3D11ProbeWnd", hinst);
    if (g_present_mem_dc) {
        if (old_bmp) SelectObject(g_present_mem_dc, old_bmp);
        DeleteDC(g_present_mem_dc);
        g_present_mem_dc = NULL;
    }
    if (dib_bmp) DeleteObject(dib_bmp);

    if (swapchain) IDXGISwapChain_Release(swapchain);
    if (bs) ID3D11BlendState_Release(bs);
    if (rs) ID3D11RasterizerState_Release(rs);
    if (vb) ID3D11Buffer_Release(vb);
    if (staging_tex) ID3D11Texture2D_Release(staging_tex);
    if (rtv) ID3D11RenderTargetView_Release(rtv);
    if (rt_tex) ID3D11Texture2D_Release(rt_tex);
    if (il) ID3D11InputLayout_Release(il);
    if (ps) ID3D11PixelShader_Release(ps);
    if (vs) ID3D11VertexShader_Release(vs);
    if (dev_factory) IDXGIFactory_Release(dev_factory);
    if (dev_adapter) IDXGIAdapter_Release(dev_adapter);
    if (dxgi_dev) IDXGIDevice_Release(dxgi_dev);
    if (ctx) ID3D11DeviceContext_Release(ctx);
    if (dev) ID3D11Device_Release(dev);
    if (enum_adapter) IDXGIAdapter_Release(enum_adapter);
    if (dxgi_factory) IDXGIFactory_Release(dxgi_factory);

    if (h_dxgi) FreeLibrary(h_dxgi);
    if (h_d3d11) FreeLibrary(h_d3d11);

    ob_init(&o);
    ob_str(&o, "status=");
    ob_str(&o, exit_code == G7_RC_OK ? "PASS" : "FAIL");
    ob_str(&o, " driver=");
    ob_str(&o, driver_str);
    ob_str(&o, " present=");
    ob_str(&o, present_str);
    ob_str(&o, " exit_code=");
    ob_u32(&o, exit_code);
    ob_flush_line(&o);

    ExitProcess(exit_code);
}
