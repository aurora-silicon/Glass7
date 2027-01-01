/* SPDX-License-Identifier: MIT
 * Glass7 Windows 7 x64 WDDM Direct3D 9 / 9Ex / DWM / Aero Glass E2E Check.
 *
 * Single-file, freestanding PE32+ AMD64 console executable (zero CRT/UCRT,
 * Win7 inbox static imports KERNEL32/USER32/GDI32 only). Runs non-intrusively
 * on a disposable local desktop, optionally requests composition and emits
 * immediately-flushed, bounded machine-readable evidence on stdout for COM1
 * capture. See D3DCHECK.md for failure modes, build command, and protocol.
 */
#ifndef WINVER
#define WINVER 0x0601
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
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
#include <d3d10_1.h>

#include <stddef.h>
#include <stdint.h>

/* ---- Constants & compile-time ABI assertions ---- */

#define CHK_PROTO_VER           1u
#define CHK_RT_W                128u
#define CHK_RT_H                128u
#define CHK_DEFAULT_BUDGET_MS   8000u
#define CHK_MIN_BUDGET_MS       1000u
#define CHK_MAX_BUDGET_MS       15000u
#define CHK_STRESS_BUDGET_MS    90000u
#define CHK_MAX_LINE_BYTES      180u
#define CHK_MAX_TOTAL_BYTES     5120u
#define CHK_UNATTEMPTED         0xFFFFFFFFu

#define CHK_EXIT_PASS           0u
#define CHK_EXIT_FAIL           1u
#define CHK_EXIT_USAGE_OR_IO    2u
#define CHK_EXIT_UNSUP_OS       3u
#define CHK_EXIT_WND_FAIL       4u
#define CHK_EXIT_CRASH          5u
#define CHK_EXIT_TIMEOUT        6u

#define CHK_ORIGIN_MISSING      0u
#define CHK_ORIGIN_SYSTEM       1u
#define CHK_ORIGIN_APPLOCAL     2u
#define CHK_ORIGIN_OTHER        3u

#define CHK_VP_NONE             0u
#define CHK_VP_SW               1u
#define CHK_VP_HW               2u

#define CHK_MS_VENDOR_ID        0x1414u
#define CHK_MS_WARP_DEV_ID      0x008Cu

/* WDDM D3DKMT kernel thunk ABI definitions (Windows Vista / 7 / 8.1 x64) */
#define KMT_QAI_UMDRIVERNAME    1u
#define KMT_QAI_GETSEGMENTSIZE  3u
#define KMT_QAI_ADAPTERADDRESS  6u
#define KMT_QAI_DRIVERVERSION   13u

#define KMT_UMD_DX9             0u
#define KMT_UMD_DX11            2u

typedef uint32_t KMT_HANDLE;

typedef struct {
    WCHAR      DeviceName[32];
    KMT_HANDLE hAdapter;
    LUID       AdapterLuid;
    uint32_t   VidPnSourceId;
} KMT_OPEN_GDINAME;

typedef struct {
    HDC        hDc;
    KMT_HANDLE hAdapter;
    LUID       AdapterLuid;
    uint32_t   VidPnSourceId;
} KMT_OPEN_HDC;

typedef struct {
    KMT_HANDLE hAdapter;
} KMT_CLOSE_ADAPTER;

typedef struct {
    KMT_HANDLE hAdapter;
    uint32_t   Type;
    void      *pPrivateDriverData;
    uint32_t   PrivateDriverDataSize;
} KMT_QUERY_ADAPTER;

typedef struct {
    uint32_t Version;
    WCHAR    UmdFileName[260];
} KMT_UMD_FILENAME;

typedef struct {
    uint64_t DedicatedVideoMemorySize;
    uint64_t DedicatedSystemMemorySize;
    uint64_t SharedSystemMemorySize;
} KMT_SEGMENT_SIZE;

typedef struct {
    uint32_t BusNumber;
    uint32_t DeviceNumber;
    uint32_t FunctionNumber;
} KMT_ADAPTER_ADDR;

typedef struct {
    float x, y, z, rhw;
    DWORD color;
} CHECK_VERT;

typedef struct {
    uint32_t x;
    uint32_t y;
    uint8_t  r;
    uint8_t  g;
    uint8_t  b;
} PX_SAMPLE;

#define CHK_STATIC_ASSERT(name, cond) \
    typedef char chk_assert_##name[(cond) ? 1 : -1]

CHK_STATIC_ASSERT(ptr_is_x64, sizeof(void *) == 8);
CHK_STATIC_ASSERT(d3d_sdk_ver, D3D_SDK_VERSION == 32);
CHK_STATIC_ASSERT(dwm_timing_size, sizeof(DWM_TIMING_INFO) == 292);
CHK_STATIC_ASSERT(vert_size, sizeof(CHECK_VERT) == 20);
CHK_STATIC_ASSERT(kmt_open_gdiname_sz, sizeof(KMT_OPEN_GDINAME) == 80);
CHK_STATIC_ASSERT(kmt_open_gdiname_luid, offsetof(KMT_OPEN_GDINAME, AdapterLuid) == 68);
CHK_STATIC_ASSERT(kmt_open_hdc_sz, sizeof(KMT_OPEN_HDC) == 24);
CHK_STATIC_ASSERT(kmt_close_sz, sizeof(KMT_CLOSE_ADAPTER) == 4);
CHK_STATIC_ASSERT(kmt_query_sz, sizeof(KMT_QUERY_ADAPTER) == 24);
CHK_STATIC_ASSERT(kmt_umd_sz, sizeof(KMT_UMD_FILENAME) == 524);
CHK_STATIC_ASSERT(kmt_seg_sz, sizeof(KMT_SEGMENT_SIZE) == 24);
CHK_STATIC_ASSERT(kmt_addr_sz, sizeof(KMT_ADAPTER_ADDR) == 12);

/* Local DXGI GUIDs (avoids linking -luuid / -ldxgi) */
static const GUID g_iid_dxgi_factory = {
    0x7b7166ecu, 0x21c7u, 0x44aeu,
    { 0xb2u, 0x1au, 0xc9u, 0xaeu, 0x32u, 0x1au, 0xe3u, 0x69u }
};
static const GUID g_iid_dxgi_factory1 = {
    0x770aae78u, 0xf26fu, 0x4dbau,
    { 0xa8u, 0x29u, 0x25u, 0x3cu, 0x83u, 0xd1u, 0xb3u, 0x87u }
};

/* Dynamic function pointer types */
typedef LONG    (NTAPI  *PFN_RtlGetVersion)(OSVERSIONINFOEXW *);
typedef BOOL    (WINAPI *PFN_SetProcessDPIAware)(void);
typedef LONG    (NTAPI  *PFN_D3DKMTOpenAdapterFromGdiDisplayName)(KMT_OPEN_GDINAME *);
typedef LONG    (NTAPI  *PFN_D3DKMTOpenAdapterFromHdc)(KMT_OPEN_HDC *);
typedef LONG    (NTAPI  *PFN_D3DKMTQueryAdapterInfo)(KMT_QUERY_ADAPTER *);
typedef LONG    (NTAPI  *PFN_D3DKMTCloseAdapter)(const KMT_CLOSE_ADAPTER *);
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory)(REFIID, void **);
typedef BOOL    (WINAPI *PFN_IsThemeActive)(void);
typedef BOOL    (WINAPI *PFN_IsAppThemed)(void);
typedef HRESULT (WINAPI *PFN_GetCurrentThemeName)(LPWSTR, int, LPWSTR, int, LPWSTR, int);
typedef HRESULT (WINAPI *PFN_DwmEnableComposition)(UINT);
typedef HRESULT (WINAPI *PFN_DwmIsCompositionEnabled)(BOOL *);
typedef HRESULT (WINAPI *PFN_DwmGetWindowAttribute)(HWND, DWORD, PVOID, DWORD);
typedef HRESULT (WINAPI *PFN_DwmGetColorizationColor)(DWORD *, BOOL *);
typedef HRESULT (WINAPI *PFN_DwmGetCompositionTimingInfo)(HWND, DWM_TIMING_INFO *);
typedef HRESULT (WINAPI *PFN_DwmExtendFrameIntoClientArea)(HWND, const MARGINS *);
typedef HRESULT (WINAPI *PFN_DwmFlush)(void);
typedef IDirect3D9 * (WINAPI *PFN_Direct3DCreate9)(UINT);
typedef HRESULT (WINAPI *PFN_Direct3DCreate9Ex)(UINT, IDirect3D9Ex **);

/* ---- Synthetic geometry & expected pixels (.rodata) ---- */

/* D3D9: clear 0x102030, clockwise upper-right triangle (y < x) in 0xE03020 */
#define D9_BG_ARGB   0xFF102030u
#define D9_TRI_ARGB  0xFFE03020u

static const CHECK_VERT g_d9_verts[3] = {
    {  24.0f,  24.0f, 0.5f, 1.0f, D9_TRI_ARGB },
    { 104.0f,  24.0f, 0.5f, 1.0f, D9_TRI_ARGB },
    { 104.0f, 104.0f, 0.5f, 1.0f, D9_TRI_ARGB }
};

static const PX_SAMPLE g_d9_pts[4] = {
    {  8u,  8u, 0x10u, 0x20u, 0x30u }, /* P0: outside bbox -> clear */
    { 80u, 40u, 0xE0u, 0x30u, 0x20u }, /* P1: interior 1   -> tri */
    { 92u, 60u, 0xE0u, 0x30u, 0x20u }, /* P2: interior 2   -> tri */
    { 40u, 88u, 0x10u, 0x20u, 0x30u }  /* P3: inside bbox, outside tri -> clear */
};

/* D3D9Ex: clear 0x182838, clockwise lower-left triangle (y > x) in 0xE0A020 */
#define EX_BG_ARGB   0xFF182838u
#define EX_TRI_ARGB  0xFFE0A020u

static const CHECK_VERT g_ex_verts[3] = {
    {  24.0f,  24.0f, 0.5f, 1.0f, EX_TRI_ARGB },
    { 104.0f, 104.0f, 0.5f, 1.0f, EX_TRI_ARGB },
    {  24.0f, 104.0f, 0.5f, 1.0f, EX_TRI_ARGB }
};

static const PX_SAMPLE g_ex_pts[4] = {
    {  8u,  8u, 0x18u, 0x28u, 0x38u }, /* P0: outside bbox -> clear */
    { 40u, 80u, 0xE0u, 0xA0u, 0x20u }, /* P1: interior 1   -> tri */
    { 56u, 92u, 0xE0u, 0xA0u, 0x20u }, /* P2: interior 2   -> tri */
    { 88u, 40u, 0x18u, 0x28u, 0x38u }  /* P3: inside bbox, outside tri -> clear */
};

/* ---- Per-pass render result & global context (.bss, zero large stack frames) ---- */

typedef struct {
    uint32_t clr_hr;
    uint32_t beg_hr;
    uint32_t fvf_hr;
    uint32_t draw_hr;
    uint32_t end_hr;
    uint32_t bb_hr;
    uint32_t surf_hr;
    uint32_t rtd_hr;
    uint32_t lock_hr;
    uint32_t bb_fmt;
    uint32_t px_rgb[4];
    uint32_t clr_ok;
    uint32_t tri_ok;
    uint32_t match;
    uint32_t pres_hr;
    uint32_t ok;
} RENDER_RES;

typedef struct {
    /* CLI options */
    uint32_t budget_ms;
    int      require_aero;
    int      request_composition;
    int      queue_stress;
    int      require_hw_vp;
    int      allow_sw;
    int      no_glass;

    /* Output tracking & runtime handles */
    HANDLE    h_out;
    DWORD     out_type;
    uint32_t  total_bytes;
    int       io_fail;
    int       out_trunc;
    ULONGLONG start_tick;
    HANDLE    done_ev;
    HANDLE    wd_thread;

    /* Live glass paint color */
    COLORREF  glass_bg;

    /* Line formatting scratch */
    char      line[192];
    size_t    line_len;

    /* Summary state accumulated across steps */
    uint32_t  os_ok;
    uint32_t  rdp;
    uint32_t  safe;
    uint32_t  desk_ok;
    uint32_t  disp_ok;
    uint32_t  disp_w;
    uint32_t  disp_h;
    uint32_t  kmt_open_ok;
    LUID      kmt_luid;
    uint32_t  wnd_ok;
    uint32_t  theme_active;
    uint32_t  theme_aero;
    uint32_t  dwm_en;
    uint32_t  dwm_opq;
    uint32_t  dwm_comp;
    uint32_t  dwm_post_en;
    uint32_t  dwm_stable;
    uint32_t  glass_cfg;
    uint32_t  glass_live;
    uint32_t  d3d9_origin;
    uint32_t  d3d9_sw_ident;
    uint32_t  d3d9_caps_hwrast;
    uint32_t  d3d9_vp;
    uint32_t  d3d9_ok;
    uint32_t  d3d9ex_luid_match;
    uint32_t  d3d9ex_vp;
    uint32_t  d3d9ex_ok;

    /* Large Win32 / D3D structs in .bss */
    WCHAR                  primary_dev[32];
    WCHAR                  path_a[520];
    WCHAR                  path_b[520];
    WCHAR                  path_c[520];
    char                   tok_a[48];
    char                   tok_b[48];
    OSVERSIONINFOEXW       os_ver;
    DISPLAY_DEVICEW        disp_dev;
    DEVMODEW               disp_mode;
    KMT_UMD_FILENAME       kmt_umd;
    DXGI_ADAPTER_DESC      dxgi_desc;
    DWM_TIMING_INFO        dwm_ti1;
    DWM_TIMING_INFO        dwm_ti2;
    D3DADAPTER_IDENTIFIER9 d3d_ident;
    D3DCAPS9               d3d_caps;
} CHECK_CTX;

static CHECK_CTX g_ctx;
static volatile LONG g_exit_claim = 0;
static const char *volatile g_step = "init";

/* ---- Freestanding memory & character helpers ---- */

static void zero_bytes(void *ptr, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (n--) *p++ = 0u;
}

static void copy_bytes(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    while (n--) *d++ = *s++;
}

static void load_proc(HMODULE mod, const char *name, void *fn_out) {
    FARPROC fp = mod ? GetProcAddress(mod, name) : NULL;
    copy_bytes(fn_out, &fp, sizeof(fp));
}

static size_t wlen(const WCHAR *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n]) ++n;
    return n;
}

static WCHAR w_lower(WCHAR c) {
    return (c >= (WCHAR)'A' && c <= (WCHAR)'Z') ? (WCHAR)(c + ('a' - 'A')) : c;
}

static char a_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static int w_sep(WCHAR c) {
    return (c == (WCHAR)'\\' || c == (WCHAR)'/') ? 1 : 0;
}

static int wstr_ieq_n(const WCHAR *a, size_t alen, const WCHAR *b, size_t blen) {
    size_t i;
    if (alen != blen) return 0;
    for (i = 0; i < alen; ++i) {
        WCHAR ca = w_lower(a[i]);
        WCHAR cb = w_lower(b[i]);
        if (w_sep(ca) && w_sep(cb)) continue;
        if (ca != cb) return 0;
    }
    return 1;
}

static int wstr_ieq_lit(const WCHAR *s, size_t len, const char *lit) {
    size_t i = 0;
    while (i < len && lit[i]) {
        if (w_lower(s[i]) != (WCHAR)(unsigned char)a_lower(lit[i])) return 0;
        ++i;
    }
    return (i == len && lit[i] == '\0') ? 1 : 0;
}

static int wstr_istarts_lit(const WCHAR *s, size_t len, const char *lit, size_t *out_len) {
    size_t i = 0;
    while (lit[i]) {
        if (i >= len) return 0;
        if (w_lower(s[i]) != (WCHAR)(unsigned char)a_lower(lit[i])) return 0;
        ++i;
    }
    if (out_len) *out_len = i;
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
    while (n > 1u && w_sep(s[n - 1u])) {
        if (n == 3u && s[1] == (WCHAR)':') break;
        --n;
    }
    return n;
}

static size_t path_dir_len(const WCHAR *s, size_t n) {
    size_t i = n;
    while (i > 0u) {
        --i;
        if (w_sep(s[i])) return trim_trailing_sep(s, i);
    }
    return 0u;
}

static const WCHAR *path_basename_w(const WCHAR *s, size_t n, size_t *out_len) {
    size_t i = n;
    while (i > 0u) {
        --i;
        if (w_sep(s[i])) {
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
            if (a_lower(hay[i + j]) != a_lower(needle[j])) break;
        }
        if (j == nlen) return 1;
    }
    return 0;
}

static int is_safe_tok_char(char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
        return 1;
    if (c == '.' || c == '_' || c == '-')
        return 1;
    return 0;
}

/* Strip any directory path and sanitize to lowercase [a-z0-9._-] (max cap-1) */
static void sanitize_basename_w(const WCHAR *src, size_t src_cap, char *dst, size_t dst_cap) {
    size_t len = 0, blen = 0, i, out = 0;
    const WCHAR *base;

    while (len < src_cap && src[len]) ++len;
    base = path_basename_w(src, len, &blen);
    for (i = 0; i < blen && out + 1u < dst_cap; ++i) {
        WCHAR wc = base[i];
        char c = (wc >= 0x20u && wc <= 0x7Eu) ? a_lower((char)wc) : '_';
        if (!is_safe_tok_char(c)) c = '_';
        dst[out++] = c;
    }
    if (out == 0u && dst_cap >= 5u) {
        dst[0] = 'n'; dst[1] = 'o'; dst[2] = 'n'; dst[3] = 'e'; out = 4u;
    }
    dst[out] = '\0';
}

static void sanitize_basename_a(const char *src, size_t src_cap, char *dst, size_t dst_cap) {
    size_t len = 0, start = 0, i, out = 0;

    while (len < src_cap && src[len]) ++len;
    for (i = len; i > 0u; --i) {
        if (src[i - 1u] == '\\' || src[i - 1u] == '/') {
            start = i;
            break;
        }
    }
    for (i = start; i < len && out + 1u < dst_cap; ++i) {
        char c = a_lower(src[i]);
        if (!is_safe_tok_char(c)) c = '_';
        dst[out++] = c;
    }
    if (out == 0u && dst_cap >= 5u) {
        dst[0] = 'n'; dst[1] = 'o'; dst[2] = 'n'; dst[3] = 'e'; out = 4u;
    }
    dst[out] = '\0';
}

static void sanitize_desc_a(const char *src, size_t src_cap, char *dst, size_t dst_cap) {
    size_t i, out = 0;
    int prev_us = 1;

    for (i = 0; i < src_cap && src[i] && out + 1u < dst_cap; ++i) {
        char c = src[i];
        if (is_safe_tok_char(c) && c != '_') {
            dst[out++] = c;
            prev_us = 0;
        } else if (!prev_us && out + 2u < dst_cap) {
            dst[out++] = '_';
            prev_us = 1;
        }
    }
    while (out > 0u && dst[out - 1u] == '_') --out;
    if (out == 0u && dst_cap >= 5u) {
        dst[0] = 'n'; dst[1] = 'o'; dst[2] = 'n'; dst[3] = 'e'; out = 4u;
    }
    dst[out] = '\0';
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

/* ---- Bounded line builder & immediate-flush stdout writer ---- */

static void write_raw_stdout(const char *buf, size_t len) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    size_t off = 0;
    DWORD ft;

    if (h == NULL || h == INVALID_HANDLE_VALUE) return;
    ft = GetFileType(h);
    if (ft != FILE_TYPE_CHAR && ft != FILE_TYPE_DISK && ft != FILE_TYPE_PIPE) return;

    while (off < len) {
        DWORD done = 0;
        if (!WriteFile(h, buf + off, (DWORD)(len - off), &done, NULL) || done == 0u)
            return;
        off += (size_t)done;
    }
    if (ft == FILE_TYPE_DISK) {
        FlushFileBuffers(h);
    }
}

static void lb_reset(const char *tag) {
    g_ctx.line_len = 0u;
    {
        const char *p = "D3DCHECK ";
        while (*p && g_ctx.line_len < CHK_MAX_LINE_BYTES - 2u)
            g_ctx.line[g_ctx.line_len++] = *p++;
    }
    while (*tag && g_ctx.line_len < CHK_MAX_LINE_BYTES - 2u)
        g_ctx.line[g_ctx.line_len++] = *tag++;
}

static void lb_putc(char c) {
    if (g_ctx.line_len < CHK_MAX_LINE_BYTES - 2u) {
        g_ctx.line[g_ctx.line_len++] = c;
    } else {
        g_ctx.out_trunc = 1;
    }
}

static void lb_puts(const char *s) {
    while (*s) lb_putc(*s++);
}

static void lb_u64(uint64_t v) {
    char tmp[24];
    size_t n = 0;
    if (v == 0u) {
        lb_putc('0');
        return;
    }
    while (v > 0u) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u) lb_putc(tmp[--n]);
}

static void lb_i32(int32_t v) {
    if (v < 0) {
        lb_putc('-');
        lb_u64((uint64_t)(-(int64_t)v));
    } else {
        lb_u64((uint64_t)v);
    }
}

static void lb_hex_n(uint32_t v, int digits) {
    static const char hex[17] = "0123456789ABCDEF";
    int shift;
    lb_puts("0x");
    for (shift = (digits - 1) * 4; shift >= 0; shift -= 4) {
        lb_putc(hex[(v >> shift) & 0xFu]);
    }
}

static void lb_key(const char *k) {
    lb_putc(' ');
    lb_puts(k);
    lb_putc('=');
}

static void lb_kv_u32(const char *k, uint32_t v) {
    lb_key(k);
    lb_u64((uint64_t)v);
}

static void lb_kv_u64(const char *k, uint64_t v) {
    lb_key(k);
    lb_u64(v);
}

static void lb_kv_i32(const char *k, int32_t v) {
    lb_key(k);
    lb_i32(v);
}

static void lb_kv_hex(const char *k, uint32_t v) {
    lb_key(k);
    lb_hex_n(v, 8);
}

static void lb_kv_hex4(const char *k, uint32_t v) {
    lb_key(k);
    lb_hex_n(v & 0xFFFFu, 4);
}

static void lb_kv_hex6(const char *k, uint32_t v) {
    lb_key(k);
    lb_hex_n(v & 0xFFFFFFu, 6);
}

static void lb_kv_hex2(const char *k, uint32_t v) {
    lb_key(k);
    lb_hex_n(v & 0xFFu, 2);
}

static void lb_kv_str(const char *k, const char *s) {
    lb_key(k);
    lb_puts(s);
}

static void lb_kv_dim(const char *k, uint32_t w, uint32_t h) {
    lb_key(k);
    lb_u64((uint64_t)w);
    lb_putc('x');
    lb_u64((uint64_t)h);
}

static void lb_emit(void) {
    size_t off = 0;

    if (g_ctx.out_trunc) {
        g_ctx.io_fail = 1;
    }

    g_ctx.line[g_ctx.line_len++] = '\r';
    g_ctx.line[g_ctx.line_len++] = '\n';

    if ((uint64_t)g_ctx.total_bytes + (uint64_t)g_ctx.line_len > CHK_MAX_TOTAL_BYTES) {
        g_ctx.io_fail = 1;
        return;
    }

    if (g_ctx.h_out == NULL || g_ctx.h_out == INVALID_HANDLE_VALUE) {
        g_ctx.io_fail = 1;
        return;
    }

    while (off < g_ctx.line_len) {
        DWORD done = 0;
        if (!WriteFile(g_ctx.h_out, g_ctx.line + off,
                       (DWORD)(g_ctx.line_len - off), &done, NULL) || done == 0u) {
            g_ctx.io_fail = 1;
            return;
        }
        off += (size_t)done;
    }
    if (g_ctx.out_type == FILE_TYPE_DISK) {
        if (!FlushFileBuffers(g_ctx.h_out)) {
            g_ctx.io_fail = 1;
        }
    }
    g_ctx.total_bytes += (uint32_t)g_ctx.line_len;
}

/* ---- Crash & watchdog handlers (stack-only buffers, zero WER popups) ---- */

static size_t stack_puts(char *buf, size_t cap, size_t pos, const char *s) {
    while (*s && pos + 1u < cap) buf[pos++] = *s++;
    return pos;
}

static size_t stack_hex32(char *buf, size_t cap, size_t pos, uint32_t v) {
    static const char hex[17] = "0123456789ABCDEF";
    int shift;
    pos = stack_puts(buf, cap, pos, "0x");
    for (shift = 28; shift >= 0 && pos + 1u < cap; shift -= 4)
        buf[pos++] = hex[(v >> shift) & 0xFu];
    return pos;
}

static size_t stack_u32(char *buf, size_t cap, size_t pos, uint32_t v) {
    char tmp[12];
    size_t n = 0;
    if (v == 0u) {
        if (pos + 1u < cap) buf[pos++] = '0';
        return pos;
    }
    while (v > 0u) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u && pos + 1u < cap) buf[pos++] = tmp[--n];
    return pos;
}

static LONG WINAPI on_unhandled_exception(EXCEPTION_POINTERS *ep) {
    if (InterlockedCompareExchange(&g_exit_claim, 1, 0) == 0) {
        char buf[128];
        size_t n = 0;
        uint32_t code = (ep && ep->ExceptionRecord)
                        ? (uint32_t)ep->ExceptionRecord->ExceptionCode : 0u;
        const char *step = g_step ? g_step : "unknown";

        n = stack_puts(buf, sizeof(buf), n, "D3DCHECK exception code=");
        n = stack_hex32(buf, sizeof(buf), n, code);
        n = stack_puts(buf, sizeof(buf), n, " step=");
        n = stack_puts(buf, sizeof(buf), n, step);
        n = stack_puts(buf, sizeof(buf), n, "\r\n");
        write_raw_stdout(buf, n);
        ExitProcess(CHK_EXIT_CRASH);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

static DWORD WINAPI watchdog_proc(LPVOID param) {
    DWORD wr;
    (void)param;

    wr = WaitForSingleObject(g_ctx.done_ev, g_ctx.budget_ms);
    if (wr == WAIT_TIMEOUT && InterlockedCompareExchange(&g_exit_claim, 1, 0) == 0) {
        char buf[128];
        size_t n = 0;
        ULONGLONG now = GetTickCount64();
        uint32_t elapsed = (now >= g_ctx.start_tick)
                           ? (uint32_t)(now - g_ctx.start_tick) : g_ctx.budget_ms;
        const char *step = g_step ? g_step : "unknown";

        n = stack_puts(buf, sizeof(buf), n, "D3DCHECK timeout ms=");
        n = stack_u32(buf, sizeof(buf), n, elapsed);
        n = stack_puts(buf, sizeof(buf), n, " step=");
        n = stack_puts(buf, sizeof(buf), n, step);
        n = stack_puts(buf, sizeof(buf), n, "\r\n");
        write_raw_stdout(buf, n);
        TerminateProcess(GetCurrentProcess(), CHK_EXIT_TIMEOUT);
    }
    return 0u;
}

/* ---- CLI parser ---- */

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

    g_ctx.budget_ms = CHK_DEFAULT_BUDGET_MS;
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
            g_ctx.require_aero = 1;
        } else if (wstr_ieq_lit(arg, alen, "request-composition")) {
            g_ctx.request_composition = 1;
        } else if (wstr_ieq_lit(arg, alen, "queue-stress")) {
            g_ctx.queue_stress = 1;
        } else if (wstr_ieq_lit(arg, alen, "require-hw-vp")) {
            g_ctx.require_hw_vp = 1;
        } else if (wstr_ieq_lit(arg, alen, "allow-sw")) {
            g_ctx.allow_sw = 1;
        } else if (wstr_ieq_lit(arg, alen, "no-glass")) {
            g_ctx.no_glass = 1;
        } else if (wstr_istarts_lit(arg, alen, "timeout:", &plen) ||
                   wstr_istarts_lit(arg, alen, "timeout=", &plen)) {
            uint32_t ms = 0;
            if (!parse_u32_w(arg + plen, alen - plen, &ms) ||
                ms < CHK_MIN_BUDGET_MS || ms > CHK_STRESS_BUDGET_MS)
                return 0;
            g_ctx.budget_ms = ms;
        } else if (wstr_ieq_lit(arg, alen, "timeout")) {
            uint32_t ms = 0;
            rc = next_cli_token(&p, g_ctx.path_b, 520u, &tok_len);
            if (rc <= 0 || !parse_u32_w(g_ctx.path_b, tok_len, &ms) ||
                ms < CHK_MIN_BUDGET_MS || ms > CHK_STRESS_BUDGET_MS)
                return 0;
            g_ctx.budget_ms = ms;
        } else {
            return 0;
        }
    }
    /* Stress includes 128 additional fences and three full readbacks. */
    return g_ctx.queue_stress || g_ctx.budget_ms <= CHK_MAX_BUDGET_MS;
}

/* ---- Step 1: OS, Session, Desktop & Primary Display ---- */

static void probe_env(void) {
    HMODULE h_nt;
    PFN_RtlGetVersion p_rtl = NULL;
    SYSTEM_INFO si;
    DWORD disp_bpp = 0, disp_hz = 0, disp_flg = 0, idx;
    uint32_t arch = 0, sp = 0;
    int found = 0, found_primary = 0;

    g_step = "env_os";
    zero_bytes(&g_ctx.os_ver, sizeof(g_ctx.os_ver));
    g_ctx.os_ver.dwOSVersionInfoSize = sizeof(g_ctx.os_ver);

    h_nt = GetModuleHandleW(L"ntdll.dll");
    load_proc(h_nt, "RtlGetVersion", &p_rtl);
    if (p_rtl) {
        if (p_rtl(&g_ctx.os_ver) != 0) {
            zero_bytes(&g_ctx.os_ver, sizeof(g_ctx.os_ver));
            g_ctx.os_ver.dwOSVersionInfoSize = sizeof(OSVERSIONINFOW);
            p_rtl(&g_ctx.os_ver);
        }
        sp = g_ctx.os_ver.wServicePackMajor;
    }

    zero_bytes(&si, sizeof(si));
    GetNativeSystemInfo(&si);
    arch = (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64) ? 64u : 0u;

    g_ctx.os_ok = (arch == 64u &&
                   g_ctx.os_ver.dwMajorVersion == 6u &&
                   g_ctx.os_ver.dwMinorVersion <= 3u) ? 1u : 0u;

    g_ctx.rdp  = GetSystemMetrics(SM_REMOTESESSION) ? 1u : 0u;
    g_ctx.safe = (uint32_t)GetSystemMetrics(SM_CLEANBOOT);

    /* Read-only check that our thread sits on the active interactive input desktop */
    g_step = "env_desk";
    {
        HDESK h_in = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        HDESK h_th = GetThreadDesktop(GetCurrentThreadId());
        if (h_in && h_th) {
            DWORD n1 = 0, n2 = 0;
            zero_bytes(g_ctx.path_a, sizeof(g_ctx.path_a));
            zero_bytes(g_ctx.path_b, sizeof(g_ctx.path_b));
            if (GetUserObjectInformationW(h_in, UOI_NAME, g_ctx.path_a,
                                          (DWORD)(sizeof(g_ctx.path_a) - 2u), &n1) &&
                GetUserObjectInformationW(h_th, UOI_NAME, g_ctx.path_b,
                                          (DWORD)(sizeof(g_ctx.path_b) - 2u), &n2)) {
                size_t l1 = wlen(g_ctx.path_a);
                size_t l2 = wlen(g_ctx.path_b);
                if (l1 > 0u && wstr_ieq_n(g_ctx.path_a, l1, g_ctx.path_b, l2))
                    g_ctx.desk_ok = 1u;
            }
            zero_bytes(g_ctx.path_a, sizeof(g_ctx.path_a));
            zero_bytes(g_ctx.path_b, sizeof(g_ctx.path_b));
        }
        if (h_in) CloseDesktop(h_in);
    }

    /* Active non-mirroring primary display */
    g_step = "env_disp";
    for (idx = 0; idx < 64u; ++idx) {
        DWORD flg;
        size_t i;

        zero_bytes(&g_ctx.disp_dev, sizeof(g_ctx.disp_dev));
        g_ctx.disp_dev.cb = sizeof(g_ctx.disp_dev);
        if (!EnumDisplayDevicesW(NULL, idx, &g_ctx.disp_dev, 0)) break;

        flg = g_ctx.disp_dev.StateFlags;
        if (flg & DISPLAY_DEVICE_MIRRORING_DRIVER) continue;
        if (!(flg & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;

        if (flg & DISPLAY_DEVICE_PRIMARY_DEVICE) {
            disp_flg = flg;
            for (i = 0; i < 31u && g_ctx.disp_dev.DeviceName[i]; ++i)
                g_ctx.primary_dev[i] = g_ctx.disp_dev.DeviceName[i];
            g_ctx.primary_dev[i] = 0;
            found = 1;
            found_primary = 1;
            break;
        }
        if (!found) {
            disp_flg = flg;
            for (i = 0; i < 31u && g_ctx.disp_dev.DeviceName[i]; ++i)
                g_ctx.primary_dev[i] = g_ctx.disp_dev.DeviceName[i];
            g_ctx.primary_dev[i] = 0;
            found = 1;
        }
    }

    if (found && g_ctx.primary_dev[0]) {
        zero_bytes(&g_ctx.disp_mode, sizeof(g_ctx.disp_mode));
        g_ctx.disp_mode.dmSize = sizeof(g_ctx.disp_mode);
        if (EnumDisplaySettingsW(g_ctx.primary_dev, ENUM_CURRENT_SETTINGS, &g_ctx.disp_mode)) {
            g_ctx.disp_w = g_ctx.disp_mode.dmPelsWidth;
            g_ctx.disp_h = g_ctx.disp_mode.dmPelsHeight;
            disp_bpp     = g_ctx.disp_mode.dmBitsPerPel;
            disp_hz      = g_ctx.disp_mode.dmDisplayFrequency;
            if (found_primary && g_ctx.disp_w > 0u && g_ctx.disp_h > 0u && disp_bpp > 0u)
                g_ctx.disp_ok = 1u;
        }
    }
    if (g_ctx.disp_w == 0u || g_ctx.disp_h == 0u) {
        zero_bytes(&g_ctx.disp_mode, sizeof(g_ctx.disp_mode));
        g_ctx.disp_mode.dmSize = sizeof(g_ctx.disp_mode);
        if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &g_ctx.disp_mode)) {
            g_ctx.disp_w = g_ctx.disp_mode.dmPelsWidth;
            g_ctx.disp_h = g_ctx.disp_mode.dmPelsHeight;
            if (disp_bpp == 0u) disp_bpp = g_ctx.disp_mode.dmBitsPerPel;
            if (disp_hz == 0u) disp_hz = g_ctx.disp_mode.dmDisplayFrequency;
        }
    }

    lb_reset("env");
    lb_key("os");
    lb_u64((uint64_t)g_ctx.os_ver.dwMajorVersion);
    lb_putc('.');
    lb_u64((uint64_t)g_ctx.os_ver.dwMinorVersion);
    lb_putc('.');
    lb_u64((uint64_t)g_ctx.os_ver.dwBuildNumber);
    lb_kv_u32("sp", sp);
    lb_kv_u32("arch", arch);
    lb_kv_u32("rdp", g_ctx.rdp);
    lb_kv_u32("safe", g_ctx.safe);
    lb_kv_u32("desk", g_ctx.desk_ok);
    lb_key("disp");
    lb_u64((uint64_t)g_ctx.disp_w);
    lb_putc('x');
    lb_u64((uint64_t)g_ctx.disp_h);
    lb_putc('x');
    lb_u64((uint64_t)disp_bpp);
    lb_putc('@');
    lb_u64((uint64_t)disp_hz);
    lb_kv_hex("flg", disp_flg);
    lb_emit();

    /* Windows 7 SP1's GDI composition check enumerates with a different
     * flag from standard display discovery. Record the same adapter's
     * raw state separately. This never changes the qualification result. */
    if (g_ctx.request_composition && found_primary &&
        g_ctx.os_ver.dwMajorVersion == 6 && g_ctx.os_ver.dwMinorVersion == 1) {
        DISPLAY_DEVICEW *dev = &g_ctx.disp_dev;
        zero_bytes(dev, sizeof(*dev));
        dev->cb = sizeof(*dev);
        lb_reset("dwm_display");
        if (EnumDisplayDevicesW(NULL, idx, dev, 2u) &&
            !lstrcmpiW(dev->DeviceName, g_ctx.primary_dev)) {
            lb_kv_u32("matched", 1);
            lb_kv_hex("flags", dev->StateFlags);
        } else {
            lb_kv_u32("matched", 0);
        }
        lb_emit();
    }
}

/* ---- Step 2: Kernel WDDM (D3DKMT) & System32 DXGI Identity ---- */

static LONG kmt_query(PFN_D3DKMTQueryAdapterInfo p_query, KMT_HANDLE h_ad,
                      uint32_t type, void *buf, uint32_t sz) {
    KMT_QUERY_ADAPTER qa;
    zero_bytes(&qa, sizeof(qa));
    qa.hAdapter = h_ad;
    qa.Type = type;
    qa.pPrivateDriverData = buf;
    qa.PrivateDriverDataSize = sz;
    return p_query(&qa);
}

/* Windows 7 dwmcore imports D3D10CreateDevice1; Windows 8/8.1 dwmcore uses
 * D3D11CreateDevice. Try the 9_1 floor on the matching adapter. No WARP
 * fallback and no inference of composition. */
static void probe_compositor_device(IDXGIAdapter *adapter) {
    typedef HRESULT (WINAPI *CreateFn)(IDXGIAdapter *, D3D10_DRIVER_TYPE, HMODULE,
                                        UINT, D3D10_FEATURE_LEVEL1, UINT, ID3D10Device1 **);
    typedef HRESULT (WINAPI *Create11Fn)(IDXGIAdapter *, UINT, HMODULE, UINT,
                                         const UINT *, UINT, UINT,
                                         IUnknown **, UINT *, IUnknown **);
    static const WCHAR suffix[] = L"\\d3d10_1.dll";
    static const WCHAR suffix11[] = L"\\d3d11.dll";
    WCHAR path[MAX_PATH];
    CreateFn create = NULL;
    ID3D10Device1 *dev = NULL;
    uint32_t status = CHK_UNATTEMPTED, level = 0;
    uint32_t d11_hr = CHK_UNATTEMPTED, d11_lvl = 0;
    uint32_t d11_dwm_hr = CHK_UNATTEMPTED, d11_dwm_lvl = 0;
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    g_step = "d3d10_1";
    if (n && n < MAX_PATH - sizeof(suffix) / sizeof(*suffix)) {
        HMODULE mod;
        for (UINT i = 0; i < sizeof(suffix) / sizeof(*suffix); ++i)
            path[n+i] = suffix[i];
        mod = LoadLibraryW(path);
        if (mod) {
            load_proc(mod, "D3D10CreateDevice1", &create);
            if (create) {
                HRESULT hr = create(adapter, D3D10_DRIVER_TYPE_HARDWARE, NULL,
                                    D3D10_CREATE_DEVICE_BGRA_SUPPORT, D3D10_FEATURE_LEVEL_9_1,
                                    D3D10_1_SDK_VERSION, &dev);
                status = (uint32_t)hr;
                if (SUCCEEDED(hr) && dev) {
                    level = (uint32_t)ID3D10Device1_GetFeatureLevel(dev);
                    ID3D10Device1_Release(dev);
                }

                /* SP1 dwmcore tries D3D10.1 on the display adapter with
                 * different flags from the BGRA test. Check each level
                 * independently of registry policy or DWM's driver list.
                 * Do not use a successful Create as evidence of Glass. */
                if (g_ctx.os_ver.dwMajorVersion == 6 && g_ctx.os_ver.dwMinorVersion == 1) {
                    static const D3D10_FEATURE_LEVEL1 levels[] = {
                        D3D10_FEATURE_LEVEL_10_1, D3D10_FEATURE_LEVEL_10_0,
                        D3D10_FEATURE_LEVEL_9_3, D3D10_FEATURE_LEVEL_9_2,
                        D3D10_FEATURE_LEVEL_9_1
                    };
                    const UINT flags = D3D10_CREATE_DEVICE_SINGLETHREADED |
                        D3D10_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS |
                        D3D10_CREATE_DEVICE_ALLOW_NULL_FROM_MAP |
                        D3D10_CREATE_DEVICE_PREVENT_ALTERING_LAYER_SETTINGS_FROM_REGISTRY;
                    static const char *const keys[] = {"fl101", "fl100", "fl93", "fl92", "fl91"};
                    UINT actual = 0;
                    g_step = "dwm_device";
                    /* Preserve room for the summary in the 3 KiB serial budget. */
                    lb_reset("dwm_device");
                    lb_kv_hex("flags", flags);
                    for (UINT i = 0; i < sizeof(levels) / sizeof(*levels); ++i) {
                        if (actual) {
                            lb_kv_hex(keys[i], CHK_UNATTEMPTED);
                            continue;
                        }
                        dev = NULL;
                        hr = create(adapter, D3D10_DRIVER_TYPE_HARDWARE, NULL, flags,
                                    levels[i], D3D10_1_SDK_VERSION, &dev);
                        if (SUCCEEDED(hr) && dev) {
                            actual = ID3D10Device1_GetFeatureLevel(dev);
                            ID3D10Device1_Release(dev);
                        }
                        lb_kv_hex(keys[i], (uint32_t)hr);
                    }
                    lb_kv_hex("level", actual);
                    lb_emit();
                }
            }
            FreeLibrary(mod);
        }
    }
    lb_reset("d3d10_1");
    lb_kv_hex("fl91_hr", status);
    lb_kv_hex("level", level);
    lb_emit();

    /* Direct3D 11 FL 9_1 probe on the explicit hardware IDXGIAdapter (required
     * by Windows 8 / 8.1 dwmcore.dll; DriverType MUST be D3D_DRIVER_TYPE_UNKNOWN
     * when pAdapter != NULL, preventing silent WARP fallback). */
    g_step = "d3d11";
    if (n && n < MAX_PATH - sizeof(suffix11) / sizeof(*suffix11)) {
        HMODULE mod11;
        for (UINT i = 0; i < sizeof(suffix11) / sizeof(*suffix11); ++i)
            path[n+i] = suffix11[i];
        mod11 = LoadLibraryW(path);
        if (mod11) {
            Create11Fn create11 = NULL;
            load_proc(mod11, "D3D11CreateDevice", &create11);
            if (create11) {
                static const UINT fl91_only[1] = { 0x9100u };
                IUnknown *dev11 = NULL, *ctx11 = NULL;
                UINT out_fl = 0;
                /* DriverType=0 (UNKNOWN), Flags=0x20 (BGRA_SUPPORT), SDK=7 (D3D11_SDK_VERSION) */
                HRESULT hr = create11(adapter, 0u, NULL, 0x20u, fl91_only, 1u, 7u,
                                      &dev11, &out_fl, &ctx11);
                d11_hr = (uint32_t)hr;
                if (SUCCEEDED(hr)) {
                    d11_lvl = out_fl;
                    if (ctx11) IUnknown_Release(ctx11);
                    if (dev11) IUnknown_Release(dev11);
                }
                if (g_ctx.os_ver.dwMajorVersion == 6 && g_ctx.os_ver.dwMinorVersion >= 2) {
                    static const UINT fl_cascade[6] = {
                        0xb000u, 0xa100u, 0xa000u, 0x9300u, 0x9200u, 0x9100u
                    };
                    dev11 = NULL;
                    ctx11 = NULL;
                    out_fl = 0;
                    /* BGRA_SUPPORT | SINGLETHREADED (0x21) matching Win8/8.1 DWM */
                    hr = create11(adapter, 0u, NULL, 0x21u, fl_cascade, 6u, 7u,
                                  &dev11, &out_fl, &ctx11);
                    d11_dwm_hr = (uint32_t)hr;
                    if (SUCCEEDED(hr)) {
                        d11_dwm_lvl = out_fl;
                        if (ctx11) IUnknown_Release(ctx11);
                        if (dev11) IUnknown_Release(dev11);
                    }
                }
            }
            FreeLibrary(mod11);
        }
    }
    lb_reset("d3d11");
    lb_kv_hex("fl91_hr", d11_hr);
    lb_kv_hex("level", d11_lvl);
    if (g_ctx.os_ver.dwMajorVersion == 6 && g_ctx.os_ver.dwMinorVersion >= 2) {
        lb_kv_hex("dwm_hr", d11_dwm_hr);
        lb_kv_hex("dwm_level", d11_dwm_lvl);
    }
    lb_emit();
    g_step = "dxgi";
}

static void probe_kmt_and_dxgi(void) {
    HMODULE h_gdi;
    PFN_D3DKMTOpenAdapterFromGdiDisplayName p_open_name = NULL;
    PFN_D3DKMTOpenAdapterFromHdc p_open_hdc = NULL;
    PFN_D3DKMTQueryAdapterInfo p_query = NULL;
    PFN_D3DKMTCloseAdapter p_close = NULL;
    KMT_HANDLE h_ad = 0;
    uint32_t kmt_api = 0, via = 0, open_nt = CHK_UNATTEMPTED;
    uint32_t ver_nt = CHK_UNATTEMPTED, wddm_ver = 0;
    uint32_t pci_bdf = CHK_UNATTEMPTED, umd_mask = 0;
    int32_t vram_mb = -1;

    g_ctx.tok_a[0] = 'n'; g_ctx.tok_a[1] = 'o';
    g_ctx.tok_a[2] = 'n'; g_ctx.tok_a[3] = 'e'; g_ctx.tok_a[4] = '\0';

    g_step = "kmt_load";
    h_gdi = GetModuleHandleW(L"gdi32.dll");
    load_proc(h_gdi, "D3DKMTOpenAdapterFromGdiDisplayName", &p_open_name);
    load_proc(h_gdi, "D3DKMTOpenAdapterFromHdc", &p_open_hdc);
    load_proc(h_gdi, "D3DKMTQueryAdapterInfo", &p_query);
    load_proc(h_gdi, "D3DKMTCloseAdapter", &p_close);
    kmt_api = ((p_open_name || p_open_hdc) && p_query && p_close) ? 1u : 0u;

    if (kmt_api && g_ctx.primary_dev[0]) {
        g_step = "kmt_open";
        if (p_open_name) {
            KMT_OPEN_GDINAME on;
            LONG st;
            size_t i;
            zero_bytes(&on, sizeof(on));
            for (i = 0; i < 31u && g_ctx.primary_dev[i]; ++i)
                on.DeviceName[i] = g_ctx.primary_dev[i];
            st = p_open_name(&on);
            open_nt = (uint32_t)st;
            if (st >= 0 && on.hAdapter != 0u) {
                h_ad = on.hAdapter;
                g_ctx.kmt_luid = on.AdapterLuid;
                via = 1u;
                g_ctx.kmt_open_ok = 1u;
            }
        }
        if (!g_ctx.kmt_open_ok && p_open_hdc) {
            HDC hdc = CreateDCW(L"DISPLAY", g_ctx.primary_dev, NULL, NULL);
            if (!hdc) hdc = CreateDCW(NULL, g_ctx.primary_dev, NULL, NULL);
            if (hdc) {
                KMT_OPEN_HDC oh;
                LONG st;
                zero_bytes(&oh, sizeof(oh));
                oh.hDc = hdc;
                st = p_open_hdc(&oh);
                DeleteDC(hdc);
                open_nt = (uint32_t)st;
                if (st >= 0 && oh.hAdapter != 0u) {
                    h_ad = oh.hAdapter;
                    g_ctx.kmt_luid = oh.AdapterLuid;
                    via = 2u;
                    g_ctx.kmt_open_ok = 1u;
                }
            }
        }
    }

    if (g_ctx.kmt_open_ok && h_ad != 0u) {
        g_step = "kmt_query";
        {
            uint32_t dv = 0;
            LONG st = kmt_query(p_query, h_ad, KMT_QAI_DRIVERVERSION, &dv, (uint32_t)sizeof(dv));
            ver_nt = (uint32_t)st;
            if (st >= 0) wddm_ver = dv;
        }
        {
            KMT_ADAPTER_ADDR addr;
            LONG st;
            zero_bytes(&addr, sizeof(addr));
            st = kmt_query(p_query, h_ad, KMT_QAI_ADAPTERADDRESS, &addr, (uint32_t)sizeof(addr));
            if (st >= 0) {
                pci_bdf = ((addr.BusNumber & 0xFFu) << 16) |
                          ((addr.DeviceNumber & 0xFFu) << 8) |
                          (addr.FunctionNumber & 0xFFu);
            }
        }
        {
            KMT_SEGMENT_SIZE seg;
            LONG st;
            zero_bytes(&seg, sizeof(seg));
            st = kmt_query(p_query, h_ad, KMT_QAI_GETSEGMENTSIZE, &seg, (uint32_t)sizeof(seg));
            if (st >= 0) {
                uint64_t mb = seg.DedicatedVideoMemorySize >> 20;
                vram_mb = (mb > 0x7FFFFFFFu) ? 0x7FFFFFFF : (int32_t)mb;
            }
        }
        {
            uint32_t v;
            for (v = KMT_UMD_DX9; v <= KMT_UMD_DX11; ++v) {
                LONG st;
                zero_bytes(&g_ctx.kmt_umd, sizeof(g_ctx.kmt_umd));
                g_ctx.kmt_umd.Version = v;
                st = kmt_query(p_query, h_ad, KMT_QAI_UMDRIVERNAME,
                               &g_ctx.kmt_umd, (uint32_t)sizeof(g_ctx.kmt_umd));
                if (st >= 0 && g_ctx.kmt_umd.UmdFileName[0] != 0) {
                    umd_mask |= (1u << v);
                    if (v == KMT_UMD_DX9) {
                        sanitize_basename_w(g_ctx.kmt_umd.UmdFileName, 260u,
                                            g_ctx.tok_a, 32u);
                    }
                }
            }
            zero_bytes(&g_ctx.kmt_umd, sizeof(g_ctx.kmt_umd));
        }
        {
            KMT_CLOSE_ADAPTER ca;
            ca.hAdapter = h_ad;
            p_close(&ca);
        }
    }

    lb_reset("kmt");
    lb_kv_u32("api", kmt_api);
    lb_kv_u32("via", via);
    lb_kv_hex("open_nt", open_nt);
    lb_kv_u32("ok", g_ctx.kmt_open_ok);
    lb_kv_hex("ver_nt", ver_nt);
    lb_kv_u32("wddm", wddm_ver);
    lb_kv_hex("pci", pci_bdf);
    lb_kv_i32("vram_mb", vram_mb);
    lb_kv_u32("umd_mask", umd_mask);
    lb_kv_str("umd9", g_ctx.tok_a);
    lb_emit();

    /* System32 dxgi.dll cross-check (never app-local) */
    g_step = "dxgi";
    {
        uint32_t dll_ok = 0, fac_hr = CHK_UNATTEMPTED, count = 0;
        uint32_t vid = 0, did = 0, dvram = 0, luid_match = 0;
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
            zero_bytes(g_ctx.path_a, sizeof(g_ctx.path_a));
            if (h_dxgi) {
                PFN_CreateDXGIFactory p_fac1 = NULL, p_fac0 = NULL;
                IDXGIFactory *fac = NULL;
                HRESULT hr = E_FAIL;

                dll_ok = 1u;
                load_proc(h_dxgi, "CreateDXGIFactory1", &p_fac1);
                load_proc(h_dxgi, "CreateDXGIFactory", &p_fac0);
                if (p_fac1) hr = p_fac1(&g_iid_dxgi_factory1, (void **)&fac);
                if (FAILED(hr) && p_fac0) hr = p_fac0(&g_iid_dxgi_factory, (void **)&fac);
                fac_hr = (uint32_t)hr;

                if (SUCCEEDED(hr) && fac) {
                    UINT a;
                    for (a = 0; a < 16u; ++a) {
                        IDXGIAdapter *ad = NULL;
                        HRESULT ahr = IDXGIFactory_EnumAdapters(fac, a, &ad);
                        if (FAILED(ahr) || !ad) break;
                        if (a == 0u) {
                            zero_bytes(&g_ctx.dxgi_desc, sizeof(g_ctx.dxgi_desc));
                            if (SUCCEEDED(IDXGIAdapter_GetDesc(ad, &g_ctx.dxgi_desc))) {
                                vid   = g_ctx.dxgi_desc.VendorId;
                                did   = g_ctx.dxgi_desc.DeviceId;
                                dvram = (uint32_t)((uint64_t)g_ctx.dxgi_desc.DedicatedVideoMemory >> 20);
                                if (g_ctx.kmt_open_ok &&
                                    g_ctx.dxgi_desc.AdapterLuid.LowPart == g_ctx.kmt_luid.LowPart &&
                                    g_ctx.dxgi_desc.AdapterLuid.HighPart == g_ctx.kmt_luid.HighPart) {
                                    luid_match = 1u;
                                    if (g_ctx.request_composition)
                                        probe_compositor_device(ad);
                                }
                            }
                            zero_bytes(&g_ctx.dxgi_desc, sizeof(g_ctx.dxgi_desc));
                        }
                        IDXGIAdapter_Release(ad);
                        ++count;
                    }
                    IDXGIFactory_Release(fac);
                }
                FreeLibrary(h_dxgi);
            }
        }

        lb_reset("dxgi");
        lb_kv_u32("dll", dll_ok);
        lb_kv_hex("fac_hr", fac_hr);
        lb_kv_u32("n", count);
        lb_kv_hex4("vid", vid);
        lb_kv_hex4("did", did);
        lb_kv_u32("vram_mb", dvram);
        lb_kv_u32("luid_match", luid_match);
        lb_emit();
    }
}

/* ---- Step 3: Non-Activating Probe Window ---- */

static LRESULT CALLBACK probe_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) return 1;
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
    DWORD style = WS_OVERLAPPEDWINDOW;
    DWORD ex_style = WS_EX_NOACTIVATE;
    int x = 48, y = 48;
    HWND hwnd = NULL;
    uint32_t cl_w = 0, cl_h = 0, fr_w = 0, fr_h = 0, dpi_ok = 0;

    g_step = "wnd_create";
    {
        PFN_SetProcessDPIAware p_dpi = NULL;
        load_proc(GetModuleHandleW(L"user32.dll"), "SetProcessDPIAware", &p_dpi);
        if (p_dpi && p_dpi()) dpi_ok = 1u;
    }

    zero_bytes(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_OWNDC | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = probe_wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hbrBackground = (HBRUSH)(uintptr_t)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"G7D3DCheckWnd";

    *out_atom = RegisterClassExW(&wc);
    if (*out_atom) {
        rc.left = 0;
        rc.top = 0;
        rc.right = (LONG)CHK_RT_W;
        rc.bottom = (LONG)CHK_RT_H;
        AdjustWindowRectEx(&rc, style, FALSE, ex_style);

        if (g_ctx.disp_w < 256u || g_ctx.disp_h < 256u) {
            x = 0;
            y = 0;
        }

        hwnd = CreateWindowExW(ex_style, L"G7D3DCheckWnd", L"D3DCHECK",
                               style, x, y,
                               rc.right - rc.left, rc.bottom - rc.top,
                               NULL, NULL, wc.hInstance, NULL);
        if (hwnd) {
            RECT wr, cr;
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            UpdateWindow(hwnd);
            pump_messages();

            if (GetWindowRect(hwnd, &wr)) {
                fr_w = (wr.right > wr.left) ? (uint32_t)(wr.right - wr.left) : 0u;
                fr_h = (wr.bottom > wr.top) ? (uint32_t)(wr.bottom - wr.top) : 0u;
            }
            if (GetClientRect(hwnd, &cr)) {
                cl_w = (cr.right > cr.left) ? (uint32_t)(cr.right - cr.left) : 0u;
                cl_h = (cr.bottom > cr.top) ? (uint32_t)(cr.bottom - cr.top) : 0u;
            }
            g_ctx.wnd_ok = (cl_w == CHK_RT_W && cl_h == CHK_RT_H) ? 1u : 0u;
        } else {
            UnregisterClassW(L"G7D3DCheckWnd", wc.hInstance);
            *out_atom = 0;
        }
    }

    lb_reset("wnd");
    lb_kv_u32("ok", g_ctx.wnd_ok);
    lb_kv_dim("client", cl_w, cl_h);
    lb_kv_dim("frame", fr_w, fr_h);
    lb_kv_u32("dpi", dpi_ok);
    lb_emit();

    return hwnd;
}

/* ---- Step 4: UxTheme, DWM Composition & Live Non-Activating Glass Check ---- */

static LRESULT CALLBACK glass_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        COLORREF col = GetWindowLongPtrW(hwnd, GWLP_USERDATA) ? RGB(0, 0, 0) : g_ctx.glass_bg;
        HBRUSH br = CreateSolidBrush(col);
        if (br) {
            FillRect(dc, &ps.rcPaint, br);
            DeleteObject(br);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void glass_settle(PFN_DwmFlush p_flush, uint32_t ms) {
    ULONGLONG t0 = GetTickCount64();
    do {
        pump_messages();
        Sleep(15);
    } while (GetTickCount64() - t0 < (ULONGLONG)ms);
    if (p_flush) {
        p_flush();
        p_flush();
    }
}

static int glass_sample(HWND back, HWND front, PFN_DwmFlush p_flush,
                        COLORREF col, COLORREF *out_px, uint32_t *out_occ) {
    RECT r;
    POINT pt;
    HDC dc;

    g_ctx.glass_bg = col;
    InvalidateRect(back, NULL, FALSE);
    UpdateWindow(back);
    glass_settle(p_flush, 250u);

    if (!GetClientRect(front, &r)) return 0;
    pt.x = r.right / 2;
    pt.y = r.bottom / 2;
    if (!ClientToScreen(front, &pt)) return 0;
    if (WindowFromPoint(pt) != front) {
        *out_occ = 1u;
        return 0;
    }
    dc = GetDC(NULL);
    if (!dc) return 0;
    *out_px = GetPixel(dc, pt.x, pt.y);
    ReleaseDC(NULL, dc);
    return (*out_px != CLR_INVALID) ? 1 : 0;
}

static HRESULT query_dwm_timing(PFN_DwmGetCompositionTimingInfo p_timing,
                                HWND hwnd, DWM_TIMING_INFO *ti) {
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

static void probe_theme_dwm_glass(HWND hwnd) {
    HMODULE h_ux, h_dwm;
    uint32_t ux_dll = 0, theme_app = 0, name_hr = CHK_UNATTEMPTED;
    uint32_t request_hr = CHK_UNATTEMPTED;
    uint32_t dwm_dll = 0, en_hr = CHK_UNATTEMPTED, nc_hr = CHK_UNATTEMPTED, nc_en = 0;
    uint32_t ext_hr = CHK_UNATTEMPTED, ext_w = 0, ext_h = 0;
    uint32_t cap_hr = CHK_UNATTEMPTED, cap_w = 0, cap_h = 0;
    uint32_t col_hr = CHK_UNATTEMPTED, col_argb = 0;
    uint32_t tim_hr = CHK_UNATTEMPTED, r_hz = 0, c_hz = 0;
    uint64_t dref = 0;
    PFN_DwmExtendFrameIntoClientArea p_extend = NULL;
    PFN_DwmFlush p_flush = NULL;

    /* UxTheme */
    g_step = "theme";
    h_ux = LoadLibraryW(L"uxtheme.dll");
    if (h_ux) {
        PFN_IsThemeActive p_active = NULL;
        PFN_IsAppThemed p_app = NULL;
        PFN_GetCurrentThemeName p_name = NULL;

        ux_dll = 1u;
        load_proc(h_ux, "IsThemeActive", &p_active);
        load_proc(h_ux, "IsAppThemed", &p_app);
        load_proc(h_ux, "GetCurrentThemeName", &p_name);

        if (p_active) g_ctx.theme_active = p_active() ? 1u : 0u;
        if (p_app) theme_app = p_app() ? 1u : 0u;
        if (p_name) {
            HRESULT hr;
            zero_bytes(g_ctx.path_a, sizeof(g_ctx.path_a));
            zero_bytes(g_ctx.path_b, sizeof(g_ctx.path_b));
            zero_bytes(g_ctx.path_c, sizeof(g_ctx.path_c));
            hr = p_name(g_ctx.path_a, 512, g_ctx.path_b, 256, g_ctx.path_c, 256);
            name_hr = (uint32_t)hr;
            if (SUCCEEDED(hr) && g_ctx.path_a[0]) {
                size_t blen = 0;
                const WCHAR *bn = path_basename_w(g_ctx.path_a, wlen(g_ctx.path_a), &blen);
                if (wstr_ieq_lit(bn, blen, "aero.msstyles"))
                    g_ctx.theme_aero = 1u;
            }
            zero_bytes(g_ctx.path_a, sizeof(g_ctx.path_a));
            zero_bytes(g_ctx.path_b, sizeof(g_ctx.path_b));
            zero_bytes(g_ctx.path_c, sizeof(g_ctx.path_c));
        }
        FreeLibrary(h_ux);
    }

    lb_reset("theme");
    lb_kv_u32("dll", ux_dll);
    lb_kv_u32("active", g_ctx.theme_active);
    lb_kv_u32("app", theme_app);
    lb_kv_hex("name_hr", name_hr);
    lb_kv_u32("aero", g_ctx.theme_aero);
    lb_emit();

    /* DWM composition, frame attributes, colorization, and timing */
    g_step = "dwm";
    g_ctx.dwm_opq = 1u;
    h_dwm = LoadLibraryW(L"dwmapi.dll");
    if (h_dwm) {
        PFN_DwmIsCompositionEnabled p_en = NULL;
        PFN_DwmGetWindowAttribute p_attr = NULL;
        PFN_DwmGetColorizationColor p_col = NULL;
        PFN_DwmGetCompositionTimingInfo p_tim = NULL;

        dwm_dll = 1u;
        load_proc(h_dwm, "DwmIsCompositionEnabled", &p_en);
        load_proc(h_dwm, "DwmGetWindowAttribute", &p_attr);
        load_proc(h_dwm, "DwmGetColorizationColor", &p_col);
        load_proc(h_dwm, "DwmGetCompositionTimingInfo", &p_tim);
        load_proc(h_dwm, "DwmExtendFrameIntoClientArea", &p_extend);
        load_proc(h_dwm, "DwmFlush", &p_flush);

        if (p_en) {
            BOOL en = FALSE;
            HRESULT hr = p_en(&en);
            if (g_ctx.request_composition && SUCCEEDED(hr) && !en) {
                PFN_DwmEnableComposition request = NULL;
                load_proc(h_dwm, "DwmEnableComposition", &request);
                if (request) {
                    request_hr = (uint32_t)request(DWM_EC_ENABLECOMPOSITION);
                    /* A successful request does not establish composition. */
                    for (unsigned i = 0; i < 10u && SUCCEEDED((HRESULT)request_hr); ++i) {
                        glass_settle(NULL, 100u);
                        hr = p_en(&en);
                        if (FAILED(hr) || en) break;
                    }
                }
            }
            en_hr = (uint32_t)hr;
            if (SUCCEEDED(hr) && en) g_ctx.dwm_en = 1u;
        }
        if (p_attr && hwnd) {
            BOOL nc = FALSE;
            RECT rc;
            HRESULT hr;

            hr = p_attr(hwnd, DWMWA_NCRENDERING_ENABLED, &nc, (DWORD)sizeof(nc));
            nc_hr = (uint32_t)hr;
            if (SUCCEEDED(hr) && nc) nc_en = 1u;

            zero_bytes(&rc, sizeof(rc));
            hr = p_attr(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, (DWORD)sizeof(rc));
            ext_hr = (uint32_t)hr;
            if (SUCCEEDED(hr)) {
                ext_w = (rc.right > rc.left) ? (uint32_t)(rc.right - rc.left) : 0u;
                ext_h = (rc.bottom > rc.top) ? (uint32_t)(rc.bottom - rc.top) : 0u;
            }

            zero_bytes(&rc, sizeof(rc));
            hr = p_attr(hwnd, DWMWA_CAPTION_BUTTON_BOUNDS, &rc, (DWORD)sizeof(rc));
            cap_hr = (uint32_t)hr;
            if (SUCCEEDED(hr)) {
                cap_w = (rc.right > rc.left) ? (uint32_t)(rc.right - rc.left) : 0u;
                cap_h = (rc.bottom > rc.top) ? (uint32_t)(rc.bottom - rc.top) : 0u;
            }
        }
        if (p_col) {
            DWORD argb = 0;
            BOOL opq = TRUE;
            HRESULT hr = p_col(&argb, &opq);
            col_hr = (uint32_t)hr;
            if (SUCCEEDED(hr)) {
                col_argb = argb;
                g_ctx.dwm_opq = opq ? 1u : 0u;
            }
        }
        if (p_tim) {
            g_step = "dwm_timing";
            if (g_ctx.dwm_en) {
                HRESULT hr1 = query_dwm_timing(p_tim, hwnd, &g_ctx.dwm_ti1);
                HRESULT hr2 = hr1;
                if (SUCCEEDED(hr1)) {
                    if (hwnd) {
                        InvalidateRect(hwnd, NULL, TRUE);
                        UpdateWindow(hwnd);
                        pump_messages();
                    }
                    if (p_flush) {
                        g_step = "dwm_flush";
                        p_flush();
                        p_flush();
                    } else {
                        Sleep(40);
                    }
                    hr2 = query_dwm_timing(p_tim, hwnd, &g_ctx.dwm_ti2);
                }
                tim_hr = (uint32_t)hr2;
                if (SUCCEEDED(hr1) && SUCCEEDED(hr2)) {
                    if (g_ctx.dwm_ti2.rateRefresh.uiDenominator > 0u) {
                        r_hz = (g_ctx.dwm_ti2.rateRefresh.uiNumerator +
                                g_ctx.dwm_ti2.rateRefresh.uiDenominator / 2u) /
                               g_ctx.dwm_ti2.rateRefresh.uiDenominator;
                    }
                    if (g_ctx.dwm_ti2.rateCompose.uiDenominator > 0u) {
                        c_hz = (g_ctx.dwm_ti2.rateCompose.uiNumerator +
                                g_ctx.dwm_ti2.rateCompose.uiDenominator / 2u) /
                               g_ctx.dwm_ti2.rateCompose.uiDenominator;
                    }
                    if (g_ctx.dwm_ti2.cRefresh >= g_ctx.dwm_ti1.cRefresh) {
                        dref = g_ctx.dwm_ti2.cRefresh - g_ctx.dwm_ti1.cRefresh;
                    }
                }
            } else {
                tim_hr = (uint32_t)query_dwm_timing(p_tim, hwnd, &g_ctx.dwm_ti1);
            }
        }
    }

    g_ctx.dwm_comp = (g_ctx.dwm_en && nc_en &&
                      ext_w >= CHK_RT_W && ext_h >= CHK_RT_H &&
                      cap_w > 0u && cap_h > 0u) ? 1u : 0u;
    g_ctx.glass_cfg = (g_ctx.dwm_comp &&
                       g_ctx.theme_active &&
                       g_ctx.theme_aero &&
                       !g_ctx.dwm_opq) ? 1u : 0u;

    lb_reset("dwm");
    lb_kv_u32("dll", dwm_dll);
    if (g_ctx.request_composition)
        lb_kv_hex("request_hr", request_hr);
    lb_kv_hex("en_hr", en_hr);
    lb_kv_u32("en", g_ctx.dwm_en);
    lb_kv_hex("nc_hr", nc_hr);
    lb_kv_u32("nc", nc_en);
    lb_kv_hex("ext_hr", ext_hr);
    lb_kv_dim("ext", ext_w, ext_h);
    lb_kv_hex("cap_hr", cap_hr);
    lb_kv_dim("cap", cap_w, cap_h);
    lb_emit();

    lb_reset("dwm_col");
    lb_kv_hex("col_hr", col_hr);
    lb_kv_hex("argb", col_argb);
    lb_kv_u32("opq", g_ctx.dwm_opq);
    lb_kv_hex("tim_hr", tim_hr);
    lb_kv_u32("hz", r_hz);
    lb_kv_u32("comp_hz", c_hz);
    lb_kv_u64("dref", dref);
    lb_kv_u32("comp_ok", g_ctx.dwm_comp);
    lb_emit();

    /* Live non-activating two-window Aero Glass transparency check */
    g_step = "glass";
    {
        uint32_t run = 0, g_ext_hr = CHK_UNATTEMPTED, occ = 0;
        int32_t dr = 0, db = 0, dr2 = 0, db2 = 0;

        if (!g_ctx.no_glass && g_ctx.dwm_en && !g_ctx.dwm_opq &&
            g_ctx.theme_active && p_extend &&
            g_ctx.disp_w >= 256u && g_ctx.disp_h >= 256u) {
            WNDCLASSEXW gwc;
            ATOM gatom;
            HINSTANCE hi = GetModuleHandleW(NULL);

            zero_bytes(&gwc, sizeof(gwc));
            gwc.cbSize = sizeof(gwc);
            gwc.lpfnWndProc = glass_wndproc;
            gwc.hInstance = hi;
            gwc.lpszClassName = L"G7D3DCheckGlass";
            gatom = RegisterClassExW(&gwc);

            if (gatom) {
                int cx = (int)(g_ctx.disp_w / 2u);
                int cy = (int)(g_ctx.disp_h / 2u);
                HWND back = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"G7D3DCheckGlass", L"",
                                            WS_POPUP, cx - 100, cy - 70, 200, 140,
                                            NULL, NULL, hi, NULL);
                HWND front = back ? CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"G7D3DCheckGlass", L"Glass",
                                                    WS_POPUP | WS_CAPTION, cx - 64, cy - 48, 128, 96,
                                                    back, NULL, hi, NULL)
                                  : NULL;
                if (back && front) {
                    MARGINS m;
                    HRESULT ehr;

                    run = 1u;
                    g_ctx.glass_bg = RGB(255, 0, 0);
                    SetWindowLongPtrW(front, GWLP_USERDATA, (LONG_PTR)1);
                    m.cxLeftWidth = -1;
                    m.cxRightWidth = -1;
                    m.cyTopHeight = -1;
                    m.cyBottomHeight = -1;
                    ehr = p_extend(front, &m);
                    g_ext_hr = (uint32_t)ehr;

                    ShowWindow(back, SW_SHOWNOACTIVATE);
                    ShowWindow(front, SW_SHOWNOACTIVATE);
                    SetWindowPos(front, HWND_TOPMOST, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                    SetWindowPos(back, front, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                    glass_settle(p_flush, 350u);

                    if (SUCCEEDED(ehr)) {
                        COLORREF c1 = 0, c2 = 0, c3 = 0;
                        g_step = "glass_sample";
                        if (glass_sample(back, front, p_flush, RGB(255, 0, 0), &c1, &occ) &&
                            glass_sample(back, front, p_flush, RGB(0, 0, 255), &c2, &occ) &&
                            glass_sample(back, front, p_flush, RGB(255, 0, 0), &c3, &occ)) {
                            dr  = (int32_t)GetRValue(c1) - (int32_t)GetRValue(c2);
                            db  = (int32_t)GetBValue(c2) - (int32_t)GetBValue(c1);
                            dr2 = (int32_t)GetRValue(c3) - (int32_t)GetRValue(c2);
                            db2 = (int32_t)GetBValue(c2) - (int32_t)GetBValue(c3);
                            if (dr > 8 && db > 8 && dr2 > 8 && db2 > 8)
                                g_ctx.glass_live = 1u;
                        }
                    }
                }
                if (front) DestroyWindow(front);
                if (back) DestroyWindow(back);
                pump_messages();
                UnregisterClassW(L"G7D3DCheckGlass", hi);
            }
        }

        lb_reset("glass");
        lb_kv_u32("run", run);
        lb_kv_hex("ext_hr", g_ext_hr);
        lb_kv_u32("occ", occ);
        lb_kv_i32("dr", dr);
        lb_kv_i32("db", db);
        lb_kv_i32("dr2", dr2);
        lb_kv_i32("db2", db2);
        lb_kv_u32("ok", g_ctx.glass_live);
        lb_emit();
    }

    if (h_dwm) FreeLibrary(h_dwm);
}

/* ---- D3D9 / D3D9Ex helpers: origin, sw-ident, render, readback, present ---- */

static uint32_t classify_d3d9_origin(HMODULE h_d3d9) {
    DWORD mlen, elen;
    UINT slen;
    const WCHAR *mp, *ep, *sp, *mbn;
    size_t mp_len, mp_dir, mbn_len, sp_len, ep_dir;
    uint32_t origin = CHK_ORIGIN_OTHER;

    zero_bytes(g_ctx.path_a, sizeof(g_ctx.path_a));
    zero_bytes(g_ctx.path_b, sizeof(g_ctx.path_b));
    zero_bytes(g_ctx.path_c, sizeof(g_ctx.path_c));

    mlen = GetModuleFileNameW(h_d3d9, g_ctx.path_a, 512u);
    if (mlen == 0u || mlen >= 512u) goto done;

    mp = strip_ext_prefix(g_ctx.path_a);
    mp_len = wlen(mp);
    mp_dir = path_dir_len(mp, mp_len);
    mbn = path_basename_w(mp, mp_len, &mbn_len);

    slen = GetSystemDirectoryW(g_ctx.path_b, 512u);
    if (slen > 0u && slen < 512u) {
        sp = strip_ext_prefix(g_ctx.path_b);
        sp_len = trim_trailing_sep(sp, wlen(sp));
        if (wstr_ieq_n(mp, mp_dir, sp, sp_len) &&
            wstr_ieq_lit(mbn, mbn_len, "d3d9.dll")) {
            origin = CHK_ORIGIN_SYSTEM;
            goto done;
        }
    }

    elen = GetModuleFileNameW(NULL, g_ctx.path_c, 512u);
    if (elen > 0u && elen < 512u) {
        ep = strip_ext_prefix(g_ctx.path_c);
        ep_dir = path_dir_len(ep, wlen(ep));
        if (ep_dir > 0u && wstr_ieq_n(mp, mp_dir, ep, ep_dir)) {
            origin = CHK_ORIGIN_APPLOCAL;
        }
    }

done:
    zero_bytes(g_ctx.path_a, sizeof(g_ctx.path_a));
    zero_bytes(g_ctx.path_b, sizeof(g_ctx.path_b));
    zero_bytes(g_ctx.path_c, sizeof(g_ctx.path_c));
    return origin;
}

static const char *origin_str(uint32_t origin) {
    if (origin == CHK_ORIGIN_SYSTEM) return "system";
    if (origin == CHK_ORIGIN_APPLOCAL) return "applocal";
    if (origin == CHK_ORIGIN_OTHER) return "other";
    return "missing";
}

static const char *vp_str(uint32_t vp) {
    if (vp == CHK_VP_HW) return "hw";
    if (vp == CHK_VP_SW) return "sw";
    return "none";
}

static uint32_t detect_sw_ident(const D3DADAPTER_IDENTIFIER9 *id) {
    static const char *const sw_tokens[] = {
        "g7umd", "swiftshader", "llvmpipe", "lavapipe", "softpipe",
        "microsoft basic render", "warp", "gdi generic", "reference rasterizer"
    };
    size_t i;
    if (id->VendorId == CHK_MS_VENDOR_ID && id->DeviceId == CHK_MS_WARP_DEV_ID)
        return 1u;
    for (i = 0; i < sizeof(sw_tokens) / sizeof(sw_tokens[0]); ++i) {
        if (ascii_contains_ci(id->Driver, sizeof(id->Driver), sw_tokens[i]) ||
            ascii_contains_ci(id->Description, sizeof(id->Description), sw_tokens[i])) {
            return 1u;
        }
    }
    return 0u;
}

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

static uint32_t u8_diff(uint8_t a, uint8_t b) {
    return (a >= b) ? (uint32_t)(a - b) : (uint32_t)(b - a);
}

static void init_render_res(RENDER_RES *res) {
    zero_bytes(res, sizeof(*res));
    res->clr_hr  = CHK_UNATTEMPTED;
    res->beg_hr  = CHK_UNATTEMPTED;
    res->fvf_hr  = CHK_UNATTEMPTED;
    res->draw_hr = CHK_UNATTEMPTED;
    res->end_hr  = CHK_UNATTEMPTED;
    res->bb_hr   = CHK_UNATTEMPTED;
    res->surf_hr = CHK_UNATTEMPTED;
    res->rtd_hr  = CHK_UNATTEMPTED;
    res->lock_hr = CHK_UNATTEMPTED;
    res->pres_hr = CHK_UNATTEMPTED;
}

static void fill_present_params(D3DPRESENT_PARAMETERS *pp, HWND hwnd) {
    zero_bytes(pp, sizeof(*pp));
    pp->BackBufferWidth = CHK_RT_W;
    pp->BackBufferHeight = CHK_RT_H;
    pp->BackBufferFormat = D3DFMT_UNKNOWN;
    pp->BackBufferCount = 1u;
    pp->MultiSampleType = D3DMULTISAMPLE_NONE;
    pp->SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp->hDeviceWindow = hwnd;
    pp->Windowed = TRUE;
    pp->EnableAutoDepthStencil = FALSE;
    pp->PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
}

static void setup_d3d_states(IDirect3DDevice9 *dev) {
    D3DVIEWPORT9 vp;
    vp.X = 0;
    vp.Y = 0;
    vp.Width = CHK_RT_W;
    vp.Height = CHK_RT_H;
    vp.MinZ = 0.0f;
    vp.MaxZ = 1.0f;
    IDirect3DDevice9_SetViewport(dev, &vp);

    IDirect3DDevice9_SetVertexShader(dev, NULL);
    IDirect3DDevice9_SetPixelShader(dev, NULL);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, D3DZB_FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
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

static void emit_render_draw(const char *tag, const RENDER_RES *r) {
    lb_reset(tag);
    lb_kv_hex("clr_hr", r->clr_hr);
    lb_kv_hex("beg_hr", r->beg_hr);
    lb_kv_hex("fvf_hr", r->fvf_hr);
    lb_kv_hex("draw_hr", r->draw_hr);
    lb_kv_hex("end_hr", r->end_hr);
    lb_emit();
}

static void emit_render_rb(const char *tag, const RENDER_RES *r) {
    lb_reset(tag);
    lb_kv_hex("bb_hr", r->bb_hr);
    lb_kv_hex("surf_hr", r->surf_hr);
    lb_kv_hex("rtd_hr", r->rtd_hr);
    lb_kv_hex("lock_hr", r->lock_hr);
    lb_kv_u32("fmt", r->bb_fmt);
    lb_emit();
}

static void emit_render_px(const char *tag, const RENDER_RES *r) {
    lb_reset(tag);
    lb_kv_hex6("bg", r->px_rgb[0]);
    lb_kv_hex6("tri", r->px_rgb[1]);
    lb_kv_hex6("tri2", r->px_rgb[2]);
    lb_kv_hex6("ext", r->px_rgb[3]);
    lb_kv_u32("clr_ok", r->clr_ok);
    lb_kv_u32("tri_ok", r->tri_ok);
    lb_key("match");
    lb_u64((uint64_t)r->match);
    lb_puts("/4");
    lb_kv_hex("pres_hr", r->pres_hr);
    lb_kv_u32("ok", r->ok);
    lb_emit();
}

#include "draw_verify.inc"

static void run_render_pass(IDirect3DDevice9 *dev, int is_ex,
                            DWORD bg_argb, const CHECK_VERT verts[3],
                            const PX_SAMPLE pts[4], RENDER_RES *r) {
    IDirect3DDevice9Ex *devex = is_ex ? (IDirect3DDevice9Ex *)dev : NULL;
    const char *draw_tag = is_ex ? "d3d9ex_draw" : "d3d9_draw";
    const char *rb_tag   = is_ex ? "d3d9ex_rb"   : "d3d9_rb";
    const char *px_tag   = is_ex ? "d3d9ex_px"   : "d3d9_px";
    HRESULT hr;

    init_render_res(r);
    if (!dev) {
        emit_render_draw(draw_tag, r);
        emit_render_rb(rb_tag, r);
        emit_render_px(px_tag, r);
        return;
    }

    g_step = is_ex ? "d3d9ex_state" : "d3d9_state";
    setup_d3d_states(dev);

    g_step = is_ex ? "d3d9ex_clear" : "d3d9_clear";
    hr = IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, bg_argb, 1.0f, 0);
    r->clr_hr = (uint32_t)hr;

    if (SUCCEEDED(hr)) {
        g_step = is_ex ? "d3d9ex_begin" : "d3d9_begin";
        hr = IDirect3DDevice9_BeginScene(dev);
        r->beg_hr = (uint32_t)hr;
        if (SUCCEEDED(hr)) {
            g_step = is_ex ? "d3d9ex_fvf" : "d3d9_fvf";
            hr = IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
            r->fvf_hr = (uint32_t)hr;
            if (SUCCEEDED(hr)) {
                g_step = is_ex ? "d3d9ex_draw" : "d3d9_draw";
                r->draw_hr = (uint32_t)IDirect3DDevice9_DrawPrimitiveUP(
                    dev, D3DPT_TRIANGLELIST, 1u, verts, (UINT)sizeof(CHECK_VERT));
            }
            g_step = is_ex ? "d3d9ex_end" : "d3d9_end";
            r->end_hr = (uint32_t)IDirect3DDevice9_EndScene(dev);
        }
    }

    /* Flush draw HRESULTs before readback so crashes in GetRenderTargetData keep prior state */
    emit_render_draw(draw_tag, r);

    /* Backbuffer readback BEFORE Present/PresentEx (even if Draw failed, to test Clear) */
    if (SUCCEEDED((HRESULT)r->clr_hr)) {
        IDirect3DSurface9 *bb = NULL;
        IDirect3DSurface9 *sys = NULL;
        D3DSURFACE_DESC desc;
        D3DLOCKED_RECT lr;

        g_step = is_ex ? "d3d9ex_bb" : "d3d9_bb";
        hr = IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
        r->bb_hr = (uint32_t)hr;
        if (SUCCEEDED(hr) && bb) {
            zero_bytes(&desc, sizeof(desc));
            hr = IDirect3DSurface9_GetDesc(bb, &desc);
            if (SUCCEEDED(hr)) {
                r->bb_fmt = (uint32_t)desc.Format;
                if (desc.Width >= CHK_RT_W && desc.Height >= CHK_RT_H) {
                    g_step = is_ex ? "d3d9ex_surf" : "d3d9_surf";
                    hr = IDirect3DDevice9_CreateOffscreenPlainSurface(
                        dev, desc.Width, desc.Height, desc.Format,
                        D3DPOOL_SYSTEMMEM, &sys, NULL);
                    r->surf_hr = (uint32_t)hr;
                    if (SUCCEEDED(hr) && sys) {
                        g_step = is_ex ? "d3d9ex_rtd" : "d3d9_rtd";
                        hr = IDirect3DDevice9_GetRenderTargetData(dev, bb, sys);
                        r->rtd_hr = (uint32_t)hr;
                        if (SUCCEEDED(hr)) {
                            g_step = is_ex ? "d3d9ex_lock" : "d3d9_lock";
                            zero_bytes(&lr, sizeof(lr));
                            hr = IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY);
                            r->lock_hr = (uint32_t)hr;
                            if (SUCCEEDED(hr) && lr.pBits && lr.Pitch > 0) {
                                uint32_t i, ok_bits = 0;
                                for (i = 0; i < 4u; ++i) {
                                    uint8_t pr = 0, pg = 0, pb = 0;
                                    uint32_t tol = 0;
                                    const uint8_t *row;
                                    if (pts[i].x >= desc.Width || pts[i].y >= desc.Height)
                                        continue;
                                    row = ((const uint8_t *)lr.pBits) +
                                          (size_t)pts[i].y * (size_t)lr.Pitch;
                                    if (!decode_d3d_pixel(desc.Format, row, pts[i].x,
                                                          &pr, &pg, &pb, &tol))
                                        continue;
                                    r->px_rgb[i] = ((uint32_t)pr << 16) |
                                                   ((uint32_t)pg << 8) |
                                                   (uint32_t)pb;
                                    if (u8_diff(pr, pts[i].r) <= tol &&
                                        u8_diff(pg, pts[i].g) <= tol &&
                                        u8_diff(pb, pts[i].b) <= tol) {
                                        ++r->match;
                                        ok_bits |= (1u << i);
                                    }
                                }
                                r->clr_ok = ((ok_bits & 0x9u) == 0x9u) ? 1u : 0u; /* P0 + P3 */
                                r->tri_ok = ((ok_bits & 0x6u) == 0x6u) ? 1u : 0u; /* P1 + P2 */
                                IDirect3DSurface9_UnlockRect(sys);
                            }
                        }
                        IDirect3DSurface9_Release(sys);
                    }
                }
            }
            IDirect3DSurface9_Release(bb);
        }
    }

    /* Flush readback HRESULTs before Present so hangs/crashes in Present keep readback state */
    emit_render_rb(rb_tag, r);

    if (SUCCEEDED((HRESULT)r->clr_hr)) {
        g_step = is_ex ? "d3d9ex_present" : "d3d9_present";
        if (devex) {
            hr = IDirect3DDevice9Ex_PresentEx(devex, NULL, NULL, NULL, NULL, 0);
        } else {
            hr = IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
        }
        r->pres_hr = (uint32_t)hr;
        pump_messages();
    }

    r->ok = (SUCCEEDED((HRESULT)r->clr_hr) &&
             SUCCEEDED((HRESULT)r->beg_hr) &&
             SUCCEEDED((HRESULT)r->fvf_hr) &&
             SUCCEEDED((HRESULT)r->draw_hr) &&
             SUCCEEDED((HRESULT)r->end_hr) &&
             SUCCEEDED((HRESULT)r->lock_hr) &&
             r->clr_ok &&
             r->tri_ok &&
             r->match == 4u &&
             r->pres_hr == (uint32_t)S_OK) ? 1u : 0u;

    emit_render_px(px_tag, r);
    if (g_ctx.request_composition) {
        HMODULE mod = GetModuleHandleW(L"g7umd.dll");
        typedef void (WINAPI *ReadTriangle)(UINT *);
        ReadTriangle read_triangle = NULL;
        if (mod) load_proc(mod, "G7ReadTriangle", &read_triangle);
        if (read_triangle) {
            UINT info[5] = { CHK_UNATTEMPTED, 0, 0, 0, 0 };
            read_triangle(info);
            lb_reset(is_ex ? "d3d9ex_native" : "d3d9_native");
            lb_kv_hex("hr", info[0]);
            lb_kv_u32("seq", info[1]);
            lb_kv_hex("color", info[2]);
            lb_kv_u32("pixels", info[3]);
            lb_kv_hex("mask", info[4]);
            lb_emit();
        }
    }
    if (is_ex && g_ctx.queue_stress && r->ok) {
        verify_textures(dev, 0, 2);
        verify_textures(dev, 1, 2);
        verify_textures(dev, 0, 8);
        verify_textures(dev, 1, 8);
        verify_packed(dev);
        verify_stretch(dev);
        verify_ring(dev);
        verify_fl91_caps(dev);
        verify_fl91_fmts(dev);
    }
}

/* ---- Step 5 & 6: Direct3D 9 HAL & Direct3D 9Ex HAL ---- */

static void probe_d3d9_and_9ex(HWND hwnd) {
    HMODULE h_d3d9;
    PFN_Direct3DCreate9 p_create9 = NULL;
    PFN_Direct3DCreate9Ex p_create9ex = NULL;
    uint32_t dll_ok = 0, dll_err = 0, has9 = 0, has9ex = 0;
    RENDER_RES res;

    /* Load d3d9.dll without path restriction so app-local shims are honestly detected */
    g_step = "d3d9_dll";
    SetLastError(0);
    h_d3d9 = LoadLibraryW(L"d3d9.dll");
    if (h_d3d9) {
        dll_ok = 1u;
        g_ctx.d3d9_origin = classify_d3d9_origin(h_d3d9);
        load_proc(h_d3d9, "Direct3DCreate9", &p_create9);
        load_proc(h_d3d9, "Direct3DCreate9Ex", &p_create9ex);
        has9 = p_create9 ? 1u : 0u;
        has9ex = p_create9ex ? 1u : 0u;
    } else {
        dll_err = GetLastError();
        g_ctx.d3d9_origin = CHK_ORIGIN_MISSING;
    }

    lb_reset("d3d9_dll");
    lb_kv_u32("ok", dll_ok);
    lb_kv_hex("err", dll_err);
    lb_kv_str("origin", origin_str(g_ctx.d3d9_origin));
    lb_kv_u32("has9", has9);
    lb_kv_u32("has9ex", has9ex);
    lb_emit();

    /* ---- Phase 5: IDirect3D9 HAL ---- */
    {
        IDirect3D9 *d3d = NULL;
        IDirect3DDevice9 *dev = NULL;
        uint32_t obj_ok = 0, adapters = 0;
        uint32_t mode_hr = CHK_UNATTEMPTED, mode_w = 0, mode_h = 0, mode_fmt = 0;
        uint32_t id_hr = CHK_UNATTEMPTED, vid = 0, did = 0, sub = 0, rev = 0;
        uint32_t ver_hi = 0, ver_lo = 0;
        uint32_t chk_hr = CHK_UNATTEMPTED, caps_hr = CHK_UNATTEMPTED, devcaps = 0;
        uint32_t hwtnl = 0, vs_maj = 0, vs_min = 0, ps_maj = 0, ps_min = 0;
        uint32_t tex_w = 0, tex_h = 0, rts = 0;
        uint32_t hw_hr = CHK_UNATTEMPTED, sw_hr = CHK_UNATTEMPTED, dev_ok = 0;
        D3DFORMAT check_fmt = D3DFMT_X8R8G8B8;

        g_ctx.tok_a[0] = 'n'; g_ctx.tok_a[1] = 'o';
        g_ctx.tok_a[2] = 'n'; g_ctx.tok_a[3] = 'e'; g_ctx.tok_a[4] = '\0';
        g_ctx.tok_b[0] = 'n'; g_ctx.tok_b[1] = 'o';
        g_ctx.tok_b[2] = 'n'; g_ctx.tok_b[3] = 'e'; g_ctx.tok_b[4] = '\0';

        if (p_create9) {
            g_step = "d3d9_create";
            d3d = p_create9(D3D_SDK_VERSION);
        }
        if (d3d) {
            obj_ok = 1u;
            adapters = IDirect3D9_GetAdapterCount(d3d);
            if (adapters > 0u) {
                D3DDISPLAYMODE dm;
                HRESULT hr;

                g_step = "d3d9_ident";
                zero_bytes(&dm, sizeof(dm));
                hr = IDirect3D9_GetAdapterDisplayMode(d3d, D3DADAPTER_DEFAULT, &dm);
                mode_hr = (uint32_t)hr;
                if (SUCCEEDED(hr)) {
                    mode_w = dm.Width;
                    mode_h = dm.Height;
                    mode_fmt = (uint32_t)dm.Format;
                    if (dm.Format != D3DFMT_UNKNOWN) check_fmt = dm.Format;
                }

                zero_bytes(&g_ctx.d3d_ident, sizeof(g_ctx.d3d_ident));
                hr = IDirect3D9_GetAdapterIdentifier(d3d, D3DADAPTER_DEFAULT, 0, &g_ctx.d3d_ident);
                id_hr = (uint32_t)hr;
                if (SUCCEEDED(hr)) {
                    vid    = g_ctx.d3d_ident.VendorId;
                    did    = g_ctx.d3d_ident.DeviceId;
                    sub    = g_ctx.d3d_ident.SubSysId;
                    rev    = g_ctx.d3d_ident.Revision;
                    ver_hi = (uint32_t)g_ctx.d3d_ident.DriverVersion.HighPart;
                    ver_lo = g_ctx.d3d_ident.DriverVersion.LowPart;
                    g_ctx.d3d9_sw_ident = detect_sw_ident(&g_ctx.d3d_ident);
                    sanitize_basename_a(g_ctx.d3d_ident.Driver, sizeof(g_ctx.d3d_ident.Driver),
                                        g_ctx.tok_a, 32u);
                    sanitize_desc_a(g_ctx.d3d_ident.Description, sizeof(g_ctx.d3d_ident.Description),
                                    g_ctx.tok_b, 41u);
                }
                zero_bytes(&g_ctx.d3d_ident, sizeof(g_ctx.d3d_ident));
            }
        }

        lb_reset("d3d9_id");
        lb_kv_u32("obj", obj_ok);
        lb_kv_u32("n", adapters);
        lb_kv_hex("mode_hr", mode_hr);
        lb_kv_dim("mode", mode_w, mode_h);
        lb_kv_u32("fmt", mode_fmt);
        lb_kv_hex("id_hr", id_hr);
        lb_kv_hex4("vid", vid);
        lb_kv_hex4("did", did);
        lb_kv_hex("sub", sub);
        lb_kv_hex2("rev", rev);
        lb_emit();

        lb_reset("d3d9_drv");
        lb_key("ver");
        lb_hex_n(ver_hi, 8);
        lb_putc('.');
        lb_hex_n(ver_lo, 8);
        lb_kv_u32("sw", g_ctx.d3d9_sw_ident);
        lb_kv_str("drv", g_ctx.tok_a);
        lb_kv_str("desc", g_ctx.tok_b);
        lb_emit();

        if (d3d && adapters > 0u) {
            HRESULT hr;
            g_step = "d3d9_caps";
            chk_hr = (uint32_t)IDirect3D9_CheckDeviceType(
                d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, check_fmt, check_fmt, TRUE);

            zero_bytes(&g_ctx.d3d_caps, sizeof(g_ctx.d3d_caps));
            hr = IDirect3D9_GetDeviceCaps(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, &g_ctx.d3d_caps);
            caps_hr = (uint32_t)hr;
            if (SUCCEEDED(hr)) {
                devcaps = g_ctx.d3d_caps.DevCaps;
                g_ctx.d3d9_caps_hwrast = (devcaps & D3DDEVCAPS_HWRASTERIZATION) ? 1u : 0u;
                hwtnl  = (devcaps & D3DDEVCAPS_HWTRANSFORMANDLIGHT) ? 1u : 0u;
                vs_maj = D3DSHADER_VERSION_MAJOR(g_ctx.d3d_caps.VertexShaderVersion);
                vs_min = D3DSHADER_VERSION_MINOR(g_ctx.d3d_caps.VertexShaderVersion);
                ps_maj = D3DSHADER_VERSION_MAJOR(g_ctx.d3d_caps.PixelShaderVersion);
                ps_min = D3DSHADER_VERSION_MINOR(g_ctx.d3d_caps.PixelShaderVersion);
                tex_w  = g_ctx.d3d_caps.MaxTextureWidth;
                tex_h  = g_ctx.d3d_caps.MaxTextureHeight;
                rts    = g_ctx.d3d_caps.NumSimultaneousRTs;
            }
        }

        lb_reset("d3d9_caps");
        lb_kv_hex("chk_hr", chk_hr);
        lb_kv_hex("caps_hr", caps_hr);
        lb_kv_hex("devcaps", devcaps);
        lb_kv_u32("hwrast", g_ctx.d3d9_caps_hwrast);
        lb_kv_u32("hwtnl", hwtnl);
        lb_key("vs");
        lb_u64((uint64_t)vs_maj); lb_putc('.'); lb_u64((uint64_t)vs_min);
        lb_key("ps");
        lb_u64((uint64_t)ps_maj); lb_putc('.'); lb_u64((uint64_t)ps_min);
        lb_kv_dim("tex", tex_w, tex_h);
        lb_kv_u32("rts", rts);
        lb_emit();

        /* A successful software VP draw can hide limits visible to 10Level9.
         * Report the adapter caps before creating the software VP device.
         * These observations never qualify composition or change the score. */
        if (g_ctx.request_composition && caps_hr == (uint32_t)S_OK) {
            const D3DCAPS9 *caps = &g_ctx.d3d_caps;
            lb_reset("d3d9_limits");
            lb_kv_u32("stages", caps->MaxTextureBlendStages);
            lb_kv_u32("textures", caps->MaxSimultaneousTextures);
            lb_kv_u32("volume", caps->MaxVolumeExtent);
            lb_kv_u32("aniso", caps->MaxAnisotropy);
            lb_kv_hex("zcmp", caps->ZCmpCaps);
            lb_kv_hex("stencil", caps->StencilCaps);
            lb_emit();
        }

        if (d3d && adapters > 0u && hwnd) {
            D3DPRESENT_PARAMETERS pp;
            HRESULT hr;

            g_step = "d3d9_dev_hw";
            fill_present_params(&pp, hwnd);
            hr = IDirect3D9_CreateDevice(
                d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &pp, &dev);
            hw_hr = (uint32_t)hr;
            if (SUCCEEDED(hr) && dev) {
                dev_ok = 1u;
                g_ctx.d3d9_vp = CHK_VP_HW;
            } else {
                g_step = "d3d9_dev_sw";
                fill_present_params(&pp, hwnd);
                hr = IDirect3D9_CreateDevice(
                    d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                    D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &pp, &dev);
                sw_hr = (uint32_t)hr;
                if (SUCCEEDED(hr) && dev) {
                    dev_ok = 1u;
                    g_ctx.d3d9_vp = CHK_VP_SW;
                }
            }
        }

        lb_reset("d3d9_dev");
        lb_kv_hex("hw_hr", hw_hr);
        lb_kv_hex("sw_hr", sw_hr);
        lb_kv_u32("ok", dev_ok);
        lb_kv_str("vp", vp_str(g_ctx.d3d9_vp));
        lb_emit();

        run_render_pass(dev, 0, D9_BG_ARGB, g_d9_verts, g_d9_pts, &res);
        g_ctx.d3d9_ok = (dev_ok && res.ok) ? 1u : 0u;

        if (dev) {
            g_step = "d3d9_rel_dev";
            IDirect3DDevice9_Release(dev);
        }
        if (d3d) {
            g_step = "d3d9_rel_obj";
            IDirect3D9_Release(d3d);
        }
    }

    /* ---- Phase 6: IDirect3D9Ex HAL (after IDirect3D9 fully released) ---- */
    {
        IDirect3D9Ex *d3dex = NULL;
        IDirect3DDevice9Ex *devex = NULL;
        uint32_t obj_hr = CHK_UNATTEMPTED, obj_ok = 0, adapters = 0;
        uint32_t luid_hr = CHK_UNATTEMPTED, luid_nz = 0, mode_hr = CHK_UNATTEMPTED;
        uint32_t hw_hr = CHK_UNATTEMPTED, sw_hr = CHK_UNATTEMPTED, dev_ok = 0;
        uint32_t state_hr = CHK_UNATTEMPTED;

        if (p_create9ex) {
            HRESULT hr;
            g_step = "d3d9ex_create";
            hr = p_create9ex(D3D_SDK_VERSION, &d3dex);
            obj_hr = (uint32_t)hr;
            if (SUCCEEDED(hr) && d3dex) {
                obj_ok = 1u;
                adapters = IDirect3D9Ex_GetAdapterCount(d3dex);
                if (adapters > 0u) {
                    LUID luid;
                    D3DDISPLAYMODEEX dmex;

                    g_step = "d3d9ex_luid";
                    zero_bytes(&luid, sizeof(luid));
                    hr = IDirect3D9Ex_GetAdapterLUID(d3dex, D3DADAPTER_DEFAULT, &luid);
                    luid_hr = (uint32_t)hr;
                    if (SUCCEEDED(hr)) {
                        luid_nz = (luid.LowPart != 0u || luid.HighPart != 0) ? 1u : 0u;
                        if (g_ctx.kmt_open_ok &&
                            luid.LowPart == g_ctx.kmt_luid.LowPart &&
                            luid.HighPart == g_ctx.kmt_luid.HighPart) {
                            g_ctx.d3d9ex_luid_match = 1u;
                        }
                    }

                    zero_bytes(&dmex, sizeof(dmex));
                    dmex.Size = (UINT)sizeof(dmex);
                    mode_hr = (uint32_t)IDirect3D9Ex_GetAdapterDisplayModeEx(
                        d3dex, D3DADAPTER_DEFAULT, &dmex, NULL);

                    /* Fallback caps/ident query if IDirect3D9 path did not populate them */
                    if (!g_ctx.d3d9_caps_hwrast) {
                        zero_bytes(&g_ctx.d3d_caps, sizeof(g_ctx.d3d_caps));
                        if (SUCCEEDED(IDirect3D9_GetDeviceCaps(
                                (IDirect3D9 *)d3dex, D3DADAPTER_DEFAULT,
                                D3DDEVTYPE_HAL, &g_ctx.d3d_caps))) {
                            g_ctx.d3d9_caps_hwrast =
                                (g_ctx.d3d_caps.DevCaps & D3DDEVCAPS_HWRASTERIZATION) ? 1u : 0u;
                        }
                    }
                    if (!g_ctx.d3d9_sw_ident) {
                        zero_bytes(&g_ctx.d3d_ident, sizeof(g_ctx.d3d_ident));
                        if (SUCCEEDED(IDirect3D9_GetAdapterIdentifier(
                                (IDirect3D9 *)d3dex, D3DADAPTER_DEFAULT, 0, &g_ctx.d3d_ident))) {
                            g_ctx.d3d9_sw_ident = detect_sw_ident(&g_ctx.d3d_ident);
                        }
                        zero_bytes(&g_ctx.d3d_ident, sizeof(g_ctx.d3d_ident));
                    }
                }
            }
        }

        lb_reset("d3d9ex_id");
        lb_kv_hex("obj_hr", obj_hr);
        lb_kv_u32("ok", obj_ok);
        lb_kv_u32("n", adapters);
        lb_kv_hex("luid_hr", luid_hr);
        lb_kv_u32("luid_nz", luid_nz);
        lb_kv_u32("luid_match", g_ctx.d3d9ex_luid_match);
        lb_kv_hex("mode_hr", mode_hr);
        lb_emit();

        if (d3dex && adapters > 0u && hwnd) {
            D3DPRESENT_PARAMETERS pp;
            HRESULT hr;

            g_step = "d3d9ex_dev_hw";
            fill_present_params(&pp, hwnd);
            hr = IDirect3D9Ex_CreateDeviceEx(
                d3dex, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE,
                &pp, NULL, &devex);
            hw_hr = (uint32_t)hr;
            if (SUCCEEDED(hr) && devex) {
                dev_ok = 1u;
                g_ctx.d3d9ex_vp = CHK_VP_HW;
            } else {
                g_step = "d3d9ex_dev_sw";
                fill_present_params(&pp, hwnd);
                hr = IDirect3D9Ex_CreateDeviceEx(
                    d3dex, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                    D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE,
                    &pp, NULL, &devex);
                sw_hr = (uint32_t)hr;
                if (SUCCEEDED(hr) && devex) {
                    dev_ok = 1u;
                    g_ctx.d3d9ex_vp = CHK_VP_SW;
                }
            }

            if (devex) {
                g_step = "d3d9ex_chkstate";
                state_hr = (uint32_t)IDirect3DDevice9Ex_CheckDeviceState(devex, hwnd);
            }
        }

        lb_reset("d3d9ex_dev");
        lb_kv_hex("hw_hr", hw_hr);
        lb_kv_hex("sw_hr", sw_hr);
        lb_kv_u32("ok", dev_ok);
        lb_kv_str("vp", vp_str(g_ctx.d3d9ex_vp));
        lb_kv_hex("state_hr", state_hr);
        lb_emit();

        run_render_pass((IDirect3DDevice9 *)devex, 1,
                        EX_BG_ARGB, g_ex_verts, g_ex_pts, &res);
        g_ctx.d3d9ex_ok = (dev_ok && res.ok) ? 1u : 0u;

        if (devex) {
            g_step = "d3d9ex_rel_dev";
            IDirect3DDevice9Ex_Release(devex);
        }
        if (d3dex) {
            g_step = "d3d9ex_rel_obj";
            IDirect3D9Ex_Release(d3dex);
        }
    }

    if (h_d3d9) FreeLibrary(h_d3d9);
}

/* ---- Step 7: Post-Present DWM Stability Check ---- */

static void probe_dwm_post(void) {
    HMODULE h_dwm;
    uint32_t en_hr = CHK_UNATTEMPTED;

    g_step = "dwm_post";
    h_dwm = LoadLibraryW(L"dwmapi.dll");
    if (h_dwm) {
        PFN_DwmIsCompositionEnabled p_en = NULL;
        load_proc(h_dwm, "DwmIsCompositionEnabled", &p_en);
        if (p_en) {
            BOOL en = FALSE;
            HRESULT hr = p_en(&en);
            en_hr = (uint32_t)hr;
            if (SUCCEEDED(hr) && en) g_ctx.dwm_post_en = 1u;
        }
        FreeLibrary(h_dwm);
    }

    g_ctx.dwm_stable = (!g_ctx.dwm_en || g_ctx.dwm_post_en) ? 1u : 0u;

    lb_reset("dwm_post");
    lb_kv_hex("en_hr", en_hr);
    lb_kv_u32("en", g_ctx.dwm_post_en);
    lb_kv_u32("stable", g_ctx.dwm_stable);
    lb_emit();
}

/* ---- Entry Point ---- */

static void stop_watchdog(void) {
    if (InterlockedCompareExchange(&g_exit_claim, 1, 0) != 0) {
        /* Watchdog already claimed exit and is terminating the process. */
        Sleep(5000u);
    }
    if (g_ctx.done_ev) SetEvent(g_ctx.done_ev);
    if (g_ctx.wd_thread) {
        WaitForSingleObject(g_ctx.wd_thread, 500u);
        CloseHandle(g_ctx.wd_thread);
        g_ctx.wd_thread = NULL;
    }
    if (g_ctx.done_ev) {
        CloseHandle(g_ctx.done_ev);
        g_ctx.done_ev = NULL;
    }
}

static UINT d3dcheck_run(void) {
    ATOM cls_atom = 0;
    HWND hwnd = NULL;
    UINT rc;
    uint32_t d3d9_real, d3d9ex_real, dwm_ok, tier, elapsed_ms;

    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    SetUnhandledExceptionFilter(on_unhandled_exception);

    zero_bytes(&g_ctx, sizeof(g_ctx));
    g_ctx.h_out = GetStdHandle(STD_OUTPUT_HANDLE);
    g_ctx.out_type = (g_ctx.h_out != NULL && g_ctx.h_out != INVALID_HANDLE_VALUE)
                     ? GetFileType(g_ctx.h_out) : FILE_TYPE_UNKNOWN;
    g_ctx.start_tick = GetTickCount64();

    if (!parse_cli()) return CHK_EXIT_USAGE_OR_IO;

    lb_reset("begin");
    lb_kv_u32("ver", CHK_PROTO_VER);
    lb_kv_u32("budget_ms", g_ctx.budget_ms);
    lb_emit();
    if (g_ctx.io_fail) return CHK_EXIT_USAGE_OR_IO;

    /* Start bounded-runtime watchdog before touching display/WDDM/D3D9 APIs */
    g_ctx.done_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (g_ctx.done_ev) {
        g_ctx.wd_thread = CreateThread(NULL, 65536u, watchdog_proc, NULL, 0, NULL);
    }

    probe_env();
    if (!g_ctx.os_ok) {
        stop_watchdog();
        rc = CHK_EXIT_UNSUP_OS;
        lb_reset("end");
        lb_kv_u32("rc", rc);
        lb_kv_u32("bytes", g_ctx.total_bytes);
        lb_kv_u32("complete", 1u);
        lb_emit();
        return g_ctx.io_fail ? CHK_EXIT_USAGE_OR_IO : rc;
    }

    probe_kmt_and_dxgi();
    hwnd = create_probe_window(&cls_atom);
    if (hwnd) {
        probe_theme_dwm_glass(hwnd);
        probe_d3d9_and_9ex(hwnd);
        probe_dwm_post();

        g_step = "wnd_destroy";
        DestroyWindow(hwnd);
        hwnd = NULL;
        pump_messages();
    }
    if (cls_atom) {
        UnregisterClassW(L"G7D3DCheckWnd", GetModuleHandleW(NULL));
    }

    /* Honest summary classification */
    g_step = "summary";
    d3d9_real = (g_ctx.d3d9_ok &&
                 g_ctx.d3d9_origin == CHK_ORIGIN_SYSTEM &&
                 g_ctx.kmt_open_ok &&
                 g_ctx.d3d9_caps_hwrast &&
                 !g_ctx.d3d9_sw_ident) ? 1u : 0u;

    d3d9ex_real = (g_ctx.d3d9ex_ok &&
                   g_ctx.d3d9_origin == CHK_ORIGIN_SYSTEM &&
                   g_ctx.kmt_open_ok &&
                   g_ctx.d3d9ex_luid_match &&
                   g_ctx.d3d9_caps_hwrast &&
                   !g_ctx.d3d9_sw_ident) ? 1u : 0u;

    dwm_ok = (g_ctx.dwm_comp && g_ctx.dwm_post_en && g_ctx.dwm_stable) ? 1u : 0u;

    if (!g_ctx.wnd_ok) {
        tier = 0u;
    } else if (!g_ctx.d3d9_ok) {
        tier = 1u;
    } else if (!d3d9_real || !d3d9ex_real) {
        tier = 2u;
    } else if (!dwm_ok || !g_ctx.glass_cfg || !g_ctx.glass_live) {
        tier = 3u;
    } else {
        tier = 4u;
    }

    {
        ULONGLONG now = GetTickCount64();
        ULONGLONG dt = (now >= g_ctx.start_tick) ? (now - g_ctx.start_tick) : 0u;
        elapsed_ms = (dt > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)dt;
    }

    lb_reset("summary");
    lb_kv_u32("wddm", g_ctx.kmt_open_ok);
    lb_kv_u32("d3d9", g_ctx.d3d9_ok);
    lb_kv_u32("d3d9_real", d3d9_real);
    lb_kv_u32("d3d9ex", g_ctx.d3d9ex_ok);
    lb_kv_u32("d3d9ex_real", d3d9ex_real);
    lb_kv_u32("dwm", dwm_ok);
    lb_kv_u32("glass_cfg", g_ctx.glass_cfg);
    lb_kv_u32("glass_live", g_ctx.glass_live);
    lb_kv_u32("tier", tier);
    lb_kv_u32("ms", elapsed_ms);
    lb_emit();

    /* Stop watchdog before final end record so timeout cannot race final exit */
    stop_watchdog();

    if (!g_ctx.wnd_ok) {
        rc = CHK_EXIT_WND_FAIL;
    } else {
        int pass = (!g_ctx.rdp && !g_ctx.safe && g_ctx.disp_ok) ? 1 : 0;
        if (g_ctx.allow_sw) {
            if (!g_ctx.d3d9_ok) pass = 0;
        } else {
            if (!d3d9_real || !d3d9ex_real) pass = 0;
        }
        if (g_ctx.require_aero && !(dwm_ok && g_ctx.glass_cfg && g_ctx.glass_live))
            pass = 0;
        if (g_ctx.require_hw_vp &&
            !(g_ctx.d3d9_vp == CHK_VP_HW && g_ctx.d3d9ex_vp == CHK_VP_HW))
            pass = 0;
        rc = pass ? CHK_EXIT_PASS : CHK_EXIT_FAIL;
    }

    if (g_ctx.io_fail) rc = CHK_EXIT_USAGE_OR_IO;

    lb_reset("end");
    lb_kv_u32("rc", rc);
    lb_kv_u32("bytes", g_ctx.total_bytes);
    lb_kv_u32("complete", 1u);
    lb_emit();

    return g_ctx.io_fail ? CHK_EXIT_USAGE_OR_IO : rc;
}

void entry(void) {
    ExitProcess(d3dcheck_run());
}
