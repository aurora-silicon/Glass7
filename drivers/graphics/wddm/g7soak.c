/* SPDX-License-Identifier: MIT
 * Glass7 Windows 7 x64 Interactive Aero Glass & 1728x1117 Panel Soak Probe.
 *
 * Single-file, freestanding PE32+ AMD64 console executable (zero CRT/UCRT;
 * static imports strictly Win7 inbox KERNEL32.dll, USER32.dll, GDI32.dll).
 * Exercises prolonged interactive DWM Aero Glass composition, odd/prime window
 * resizes (including 1728x1117 panel edges), Aero Snap bounds transitions,
 * z-order flips, live DWM thumbnails, and D3D9Ex StretchRect/PresentEx/ResetEx
 * while checking glass transparency deltas, device health, and handle/VidMm
 * leak bounds with COM1-safe (<500 B per burst) machine-parseable output.
 *
 * Failure modes documented beforehand in PANEL_SOAK_FAILURE_MODES.md.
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
#include <dxgi.h>

#include <stddef.h>
#include <stdint.h>

/* Required by MSVC/Clang x64 freestanding when floating-point is used. */
int _fltused = 1;

/* ---- Constants & compile-time ABI assertions ---- */

#define SOAK_PROTO_VER           1u
#define SOAK_DEFAULT_SECONDS     20u
#define SOAK_MIN_SECONDS         3u
#define SOAK_MAX_SECONDS         300u
#define SOAK_WATCHDOG_SLACK_MS   20000u
#define SOAK_MAX_LINE_BYTES      156u
#define SOAK_BURST_LIMIT_BYTES   440u
#define SOAK_BURST_PAUSE_MS      40u
#define SOAK_MAX_TOTAL_BYTES     16384u
#define SOAK_UNATTEMPTED         0xFFFFFFFFu

#define SOAK_EXIT_PASS           0u
#define SOAK_EXIT_FAIL           1u
#define SOAK_EXIT_USAGE_OR_IO    2u
#define SOAK_EXIT_UNSUP_OS       3u
#define SOAK_EXIT_WND_FAIL       4u
#define SOAK_EXIT_CRASH          5u
#define SOAK_EXIT_TIMEOUT        6u

#define SOAK_GLASS_WND_COUNT     3u
#define SOAK_TICK_SLEEP_MS       30u
#define SOAK_PROBE_INTERVAL_MS   4000u
#define SOAK_WARMUP_MS           1500u

/* Steady-state leak ceilings (end vs post-warmup baseline) */
#define SOAK_MAX_GDI_DELTA       16
#define SOAK_MAX_USER_DELTA      16
#define SOAK_MAX_HANDLE_DELTA    32
#define SOAK_MAX_MEM_DELTA_KB    32768

/* WDDM D3DKMT kernel thunk ABI definitions (Windows Vista / 7 / 8.1 x64) */
#define KMT_QAI_UMDRIVERNAME     1u
#define KMT_QAI_GETSEGMENTSIZE   3u
#define KMT_QAI_DRIVERVERSION    13u
#define KMT_UMD_DX9              0u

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

/* PROCESS_MEMORY_COUNTERS_EX layout on Win64 (80 bytes; base struct is 72 bytes) */
typedef struct {
    DWORD  cb;
    DWORD  PageFaultCount;
    SIZE_T PeakWorkingSetSize;
    SIZE_T WorkingSetSize;
    SIZE_T QuotaPeakPagedPoolUsage;
    SIZE_T QuotaPagedPoolUsage;
    SIZE_T QuotaPeakNonPagedPoolUsage;
    SIZE_T QuotaNonPagedPoolUsage;
    SIZE_T PagefileUsage;
    SIZE_T PeakPagefileUsage;
    SIZE_T PrivateUsage;
} SOAK_PMC_EX;

typedef struct {
    float x, y, z, rhw;
    DWORD color;
} SOAK_VERT;

typedef struct {
    uint32_t gdi;
    uint32_t user;
    uint32_t handles;
    uint64_t vq_kb;
    uint64_t pmi_kb;
    uint64_t ws_kb;
    uint32_t pmi_ok;
} RESOURCE_SNAP;

#if defined(__clang__) || defined(__GNUC__)
#define SOAK_OFFSETOF(type, field) __builtin_offsetof(type, field)
#else
#define SOAK_OFFSETOF(type, field) offsetof(type, field)
#endif

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define SOAK_STATIC_ASSERT(name, cond) _Static_assert((cond), #name)
#else
#define SOAK_STATIC_ASSERT(name, cond) \
    typedef char soak_assert_##name[(cond) ? 1 : -1]
#endif

SOAK_STATIC_ASSERT(ptr_is_x64, sizeof(void *) == 8);
SOAK_STATIC_ASSERT(d3d_sdk_ver, D3D_SDK_VERSION == 32);
SOAK_STATIC_ASSERT(dwm_timing_sz, sizeof(DWM_TIMING_INFO) == 292);
SOAK_STATIC_ASSERT(vert_sz, sizeof(SOAK_VERT) == 20);
SOAK_STATIC_ASSERT(pmc_ex_sz, sizeof(SOAK_PMC_EX) == 80);
SOAK_STATIC_ASSERT(kmt_open_gdiname_sz, sizeof(KMT_OPEN_GDINAME) == 80);
SOAK_STATIC_ASSERT(kmt_open_gdiname_luid, SOAK_OFFSETOF(KMT_OPEN_GDINAME, AdapterLuid) == 68);
SOAK_STATIC_ASSERT(kmt_open_hdc_sz, sizeof(KMT_OPEN_HDC) == 24);
SOAK_STATIC_ASSERT(kmt_close_sz, sizeof(KMT_CLOSE_ADAPTER) == 4);
SOAK_STATIC_ASSERT(kmt_query_sz, sizeof(KMT_QUERY_ADAPTER) == 24);
SOAK_STATIC_ASSERT(kmt_umd_sz, sizeof(KMT_UMD_FILENAME) == 524);
SOAK_STATIC_ASSERT(kmt_seg_sz, sizeof(KMT_SEGMENT_SIZE) == 24);

/* Local DXGI GUID (avoids linking uuid/dxgi import libs) */
static const GUID g_iid_dxgi_factory = {
    0x7b7166ecu, 0x21c7u, 0x44aeu,
    { 0xb2u, 0x1au, 0xc9u, 0xaeu, 0x32u, 0x1au, 0xe3u, 0x69u }
};

/* Dynamic function pointer types */
typedef LONG    (NTAPI  *PFN_RtlGetVersion)(OSVERSIONINFOEXW *);
typedef BOOL    (WINAPI *PFN_SetProcessDPIAware)(void);
typedef BOOL    (WINAPI *PFN_GetProcessMemoryInfo)(HANDLE, SOAK_PMC_EX *, DWORD);
typedef LONG    (NTAPI  *PFN_D3DKMTOpenAdapterFromGdiDisplayName)(KMT_OPEN_GDINAME *);
typedef LONG    (NTAPI  *PFN_D3DKMTOpenAdapterFromHdc)(KMT_OPEN_HDC *);
typedef LONG    (NTAPI  *PFN_D3DKMTQueryAdapterInfo)(KMT_QUERY_ADAPTER *);
typedef LONG    (NTAPI  *PFN_D3DKMTCloseAdapter)(const KMT_CLOSE_ADAPTER *);
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory)(REFIID, void **);
typedef HRESULT (WINAPI *PFN_DwmIsCompositionEnabled)(BOOL *);
typedef HRESULT (WINAPI *PFN_DwmGetColorizationColor)(DWORD *, BOOL *);
typedef HRESULT (WINAPI *PFN_DwmGetCompositionTimingInfo)(HWND, DWM_TIMING_INFO *);
typedef HRESULT (WINAPI *PFN_DwmExtendFrameIntoClientArea)(HWND, const MARGINS *);
typedef HRESULT (WINAPI *PFN_DwmFlush)(void);
typedef HRESULT (WINAPI *PFN_DwmRegisterThumbnail)(HWND, HWND, PHTHUMBNAIL);
typedef HRESULT (WINAPI *PFN_DwmUnregisterThumbnail)(HTHUMBNAIL);
typedef HRESULT (WINAPI *PFN_DwmUpdateThumbnailProperties)(HTHUMBNAIL, const DWM_THUMBNAIL_PROPERTIES *);
typedef HRESULT (WINAPI *PFN_DwmQueryThumbnailSourceSize)(HTHUMBNAIL, PSIZE);
typedef HRESULT (WINAPI *PFN_Direct3DCreate9Ex)(UINT, IDirect3D9Ex **);

/* Odd/prime window dimensions specifically targeting non-multiple-of-16 boundaries */
typedef struct {
    int w;
    int h;
} SOAK_DIM;

static const SOAK_DIM g_odd_dims[] = {
    { 333, 217 },
    { 641, 479 },
    { 777, 555 },
    { 1117, 713 },
    { 509, 311 },
    { 883, 619 },
    { 413, 317 },
    { 997, 701 }
};

/* ---- Global state in .bss (avoids >4 KiB stack frames / __chkstk) ---- */

typedef struct {
    /* CLI options */
    uint32_t  soak_seconds;
    uint32_t  budget_ms;
    int       require_panel;
    int       allow_no_aero;
    int       no_glass;

    /* Output / watchdog */
    HANDLE    h_out;
    DWORD     out_type;
    uint32_t  total_bytes;
    uint32_t  burst_bytes;
    int       io_fail;
    int       out_trunc;
    ULONGLONG start_tick;
    HANDLE    done_ev;
    HANDLE    wd_thread;
    char      line[192];
    size_t    line_len;

    /* Environment & display mode */
    uint32_t  os_ok;
    uint32_t  rdp;
    uint32_t  safe;
    uint32_t  desk_ok;
    uint32_t  disp_ok;
    uint32_t  disp_w;
    uint32_t  disp_h;
    uint32_t  disp_bpp;
    uint32_t  disp_hz;
    uint32_t  mode_known;
    uint32_t  panel_native;
    RECT      work_rc;

    /* Adapter / WDDM / DXGI */
    uint32_t  kmt_ok;
    uint32_t  wddm_ver;
    uint32_t  vram_mb;
    uint32_t  shared_mb;
    LUID      kmt_luid;
    uint32_t  dxgi_ok;
    uint32_t  dxgi_vid;
    uint32_t  dxgi_did;
    uint32_t  dxgi_vram_mb;
    uint32_t  dxgi_shr_mb;
    uint32_t  dxgi_luid_match;
    char      umd9_name[48];

    /* Dynamic modules & function pointers */
    HMODULE   h_dwm;
    HMODULE   h_d3d9;
    HMODULE   h_psapi;
    PFN_GetProcessMemoryInfo          p_get_pmi;
    PFN_DwmIsCompositionEnabled       p_dwm_en;
    PFN_DwmGetColorizationColor       p_dwm_col;
    PFN_DwmGetCompositionTimingInfo   p_dwm_tim;
    PFN_DwmExtendFrameIntoClientArea  p_dwm_ext;
    PFN_DwmFlush                      p_dwm_flush;
    PFN_DwmRegisterThumbnail          p_dwm_reg_thumb;
    PFN_DwmUnregisterThumbnail        p_dwm_unreg_thumb;
    PFN_DwmUpdateThumbnailProperties  p_dwm_upd_thumb;
    PFN_DwmQueryThumbnailSourceSize   p_dwm_q_thumb;
    PFN_Direct3DCreate9Ex             p_d3d9ex_create;

    /* DWM initial & runtime status */
    uint32_t  dwm_init_en;
    uint32_t  dwm_init_opq;
    uint32_t  dwm_init_argb;
    uint32_t  dwm_aero_ok;
    uint32_t  dwm_drops;
    uint64_t  dwm_ref_start;
    uint64_t  dwm_ref_end;

    /* Windows & thumbnails */
    ATOM      cls_atom;
    HWND      w_back;
    HWND      w_glass[SOAK_GLASS_WND_COUNT];
    HWND      w_thumb;
    HWND      w_d3d;
    HTHUMBNAIL th_back;
    HTHUMBNAIL th_d3d;
    uint32_t  thumb_reg_ok;
    uint32_t  thumb_updates;
    uint32_t  thumb_errs;

    /* Backdrop paint state */
    int       back_solid_mode;
    COLORREF  back_solid_color;
    uint32_t  back_phase;

    /* D3D9Ex state */
    IDirect3D9Ex       *d3d9ex;
    IDirect3DDevice9Ex *d3d_dev;
    IDirect3DSurface9  *rt_odd;
    IDirect3DSurface9  *rt_big;
    uint32_t  d3d_init_ok;
    uint32_t  d3d_luid_match;
    uint32_t  d3d_frames;
    uint32_t  d3d_stretch_ok;
    uint32_t  d3d_resets;
    uint32_t  d3d_lost;
    uint32_t  d3d_errs;
    uint32_t  d3d_last_hr;
    uint32_t  d3d_w;
    uint32_t  d3d_h;

    /* Soak activity & glass check counters */
    uint32_t  ticks;
    uint32_t  moves;
    uint32_t  resizes;
    uint32_t  zflips;
    uint32_t  snaps;
    uint32_t  glass_checks;
    uint32_t  glass_pass;
    uint32_t  glass_fail;
    uint32_t  glass_occ;
    int32_t   glass_min_dr;
    int32_t   glass_min_db;
    int32_t   glass_last_dr;
    int32_t   glass_last_db;

    /* Resource / leak snapshots */
    int           has_base_snap;
    RESOURCE_SNAP snap_base;
    RESOURCE_SNAP snap_end;
    RESOURCE_SNAP snap_post;

    /* Large Win32 / D3D structs kept off stack */
    WCHAR            primary_dev[32];
    WCHAR            path_buf[520];
    OSVERSIONINFOEXW os_ver;
    DISPLAY_DEVICEW  disp_dev;
    DEVMODEW         disp_mode;
    KMT_UMD_FILENAME kmt_umd;
    DXGI_ADAPTER_DESC dxgi_desc;
    DWM_TIMING_INFO  dwm_ti;
} SOAK_CTX;

static SOAK_CTX g_ctx;
static volatile LONG g_exit_claim = 0;
static const char *volatile g_step = "init";

/* ---- Freestanding memory helpers (also satisfy compiler builtins) ---- */

static void zero_bytes(void *ptr, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (n--) *p++ = 0u;
}

static void copy_bytes(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    while (n--) *d++ = *s++;
}

void *memset(void *dst, int c, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    uint8_t v = (uint8_t)c;
    while (n--) *p++ = v;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    copy_bytes(dst, src, n);
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else if (d > s) {
        d += n;
        s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

static void load_proc(HMODULE mod, const char *name, void *fn_out) {
    FARPROC fp = mod ? GetProcAddress(mod, name) : NULL;
    copy_bytes(fn_out, &fp, sizeof(fp));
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

static int wstr_ieq_lit(const WCHAR *s, size_t len, const char *lit) {
    size_t i = 0u;
    while (i < len && lit[i]) {
        if (w_lower(s[i]) != (WCHAR)(unsigned char)a_lower(lit[i])) return 0;
        ++i;
    }
    return (i == len && lit[i] == '\0') ? 1 : 0;
}

static int wstr_istarts_lit(const WCHAR *s, size_t len, const char *lit, size_t *out_len) {
    size_t i = 0u;
    while (lit[i]) {
        if (i >= len) return 0;
        if (w_lower(s[i]) != (WCHAR)(unsigned char)a_lower(lit[i])) return 0;
        ++i;
    }
    if (out_len) *out_len = i;
    return 1;
}

static int is_safe_tok_char(char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
        return 1;
    if (c == '.' || c == '_' || c == '-')
        return 1;
    return 0;
}

static void sanitize_basename_w(const WCHAR *src, size_t src_cap, char *dst, size_t dst_cap) {
    size_t len = 0u, start = 0u, i, out = 0u;
    while (len < src_cap && src[len]) ++len;
    for (i = len; i > 0u; --i) {
        if (w_sep(src[i - 1u])) {
            start = i;
            break;
        }
    }
    for (i = start; i < len && out + 1u < dst_cap; ++i) {
        WCHAR wc = src[i];
        char c = (wc >= 0x20u && wc <= 0x7Eu) ? a_lower((char)wc) : '_';
        if (!is_safe_tok_char(c)) c = '_';
        dst[out++] = c;
    }
    if (out == 0u && dst_cap >= 5u) {
        dst[0] = 'n'; dst[1] = 'o'; dst[2] = 'n'; dst[3] = 'e'; out = 4u;
    }
    dst[out] = '\0';
}

static int parse_u32_w(const WCHAR *s, size_t len, uint32_t *out) {
    uint64_t acc = 0u;
    size_t i;
    if (len == 0u || len > 10u) return 0;
    for (i = 0u; i < len; ++i) {
        if (s[i] < (WCHAR)'0' || s[i] > (WCHAR)'9') return 0;
        acc = acc * 10u + (uint64_t)(s[i] - (WCHAR)'0');
        if (acc > 0xFFFFFFFFu) return 0;
    }
    *out = (uint32_t)acc;
    return 1;
}

/* ---- Bounded line builder & COM1 burst-paced stdout writer (<500 B/burst) ---- */

static void write_raw_stdout(const char *buf, size_t len) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    size_t off = 0u;
    DWORD ft;

    if (h == NULL || h == INVALID_HANDLE_VALUE) return;
    ft = GetFileType(h);
    if (ft != FILE_TYPE_CHAR && ft != FILE_TYPE_DISK && ft != FILE_TYPE_PIPE) return;

    while (off < len) {
        DWORD done = 0u;
        if (!WriteFile(h, buf + off, (DWORD)(len - off), &done, NULL) || done == 0u)
            return;
        off += (size_t)done;
    }
    if (ft == FILE_TYPE_DISK)
        FlushFileBuffers(h);
}

static void lb_reset(const char *tag) {
    const char *p = "G7SOAK ";
    g_ctx.line_len = 0u;
    while (*p && g_ctx.line_len < SOAK_MAX_LINE_BYTES - 2u)
        g_ctx.line[g_ctx.line_len++] = *p++;
    while (*tag && g_ctx.line_len < SOAK_MAX_LINE_BYTES - 2u)
        g_ctx.line[g_ctx.line_len++] = *tag++;
}

static void lb_putc(char c) {
    if (g_ctx.line_len < SOAK_MAX_LINE_BYTES - 2u)
        g_ctx.line[g_ctx.line_len++] = c;
    else
        g_ctx.out_trunc = 1;
}

static void lb_puts(const char *s) {
    while (*s) lb_putc(*s++);
}

static void lb_u64(uint64_t v) {
    char tmp[24];
    size_t n = 0u;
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

static void lb_i64(int64_t v) {
    if (v < 0) {
        lb_putc('-');
        lb_u64((uint64_t)(-(v + 1)) + 1u);
    } else {
        lb_u64((uint64_t)v);
    }
}

static void lb_hex_n(uint32_t v, int digits) {
    static const char hex[17] = "0123456789ABCDEF";
    int shift;
    lb_puts("0x");
    for (shift = (digits - 1) * 4; shift >= 0; shift -= 4)
        lb_putc(hex[(v >> shift) & 0xFu]);
}

static void lb_key(const char *k) {
    lb_putc(' ');
    lb_puts(k);
    lb_putc('=');
}

static void lb_kv_u32(const char *k, uint32_t v) { lb_key(k); lb_u64((uint64_t)v); }
static void lb_kv_u64(const char *k, uint64_t v) { lb_key(k); lb_u64(v); }
static void lb_kv_i64(const char *k, int64_t v)  { lb_key(k); lb_i64(v); }
static void lb_kv_hex(const char *k, uint32_t v) { lb_key(k); lb_hex_n(v, 8); }
static void lb_kv_hex4(const char *k, uint32_t v){ lb_key(k); lb_hex_n(v & 0xFFFFu, 4); }
static void lb_kv_str(const char *k, const char *s) { lb_key(k); lb_puts(s); }

static void lb_emit(void) {
    size_t off = 0u;

    if (g_ctx.out_trunc)
        g_ctx.io_fail = 1;

    g_ctx.line[g_ctx.line_len++] = '\r';
    g_ctx.line[g_ctx.line_len++] = '\n';

    if ((uint64_t)g_ctx.total_bytes + (uint64_t)g_ctx.line_len > SOAK_MAX_TOTAL_BYTES) {
        g_ctx.io_fail = 1;
        return;
    }

    if (g_ctx.h_out == NULL || g_ctx.h_out == INVALID_HANDLE_VALUE) {
        g_ctx.io_fail = 1;
        return;
    }

    /* Enforce <500 B per COM1 burst by pacing before exceeding SOAK_BURST_LIMIT_BYTES. */
    if (g_ctx.burst_bytes > 0u &&
        g_ctx.burst_bytes + (uint32_t)g_ctx.line_len > SOAK_BURST_LIMIT_BYTES) {
        Sleep(SOAK_BURST_PAUSE_MS);
        g_ctx.burst_bytes = 0u;
    }

    while (off < g_ctx.line_len) {
        DWORD done = 0u;
        if (!WriteFile(g_ctx.h_out, g_ctx.line + off,
                       (DWORD)(g_ctx.line_len - off), &done, NULL) || done == 0u) {
            g_ctx.io_fail = 1;
            return;
        }
        off += (size_t)done;
    }
    if (g_ctx.out_type == FILE_TYPE_DISK) {
        if (!FlushFileBuffers(g_ctx.h_out))
            g_ctx.io_fail = 1;
    }
    g_ctx.total_bytes += (uint32_t)g_ctx.line_len;
    g_ctx.burst_bytes += (uint32_t)g_ctx.line_len;
}

static void lb_burst_break(void) {
    if (g_ctx.burst_bytes > 0u) {
        Sleep(SOAK_BURST_PAUSE_MS);
        g_ctx.burst_bytes = 0u;
    }
}

/* ---- Crash & Watchdog Handlers (stack-only buffers, zero WER popups) ---- */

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
    size_t n = 0u;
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
        size_t n = 0u;
        uint32_t code = (ep && ep->ExceptionRecord)
                        ? (uint32_t)ep->ExceptionRecord->ExceptionCode : 0u;
        const char *step = g_step ? g_step : "unknown";

        n = stack_puts(buf, sizeof(buf), n, "G7SOAK exception code=");
        n = stack_hex32(buf, sizeof(buf), n, code);
        n = stack_puts(buf, sizeof(buf), n, " step=");
        n = stack_puts(buf, sizeof(buf), n, step);
        n = stack_puts(buf, sizeof(buf), n, "\r\n");
        write_raw_stdout(buf, n);
        ExitProcess(SOAK_EXIT_CRASH);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

static DWORD WINAPI watchdog_proc(LPVOID param) {
    DWORD wr;
    (void)param;

    wr = WaitForSingleObject(g_ctx.done_ev, g_ctx.budget_ms);
    if (wr == WAIT_TIMEOUT && InterlockedCompareExchange(&g_exit_claim, 1, 0) == 0) {
        char buf[128];
        size_t n = 0u;
        ULONGLONG now = GetTickCount64();
        uint32_t elapsed = (now >= g_ctx.start_tick)
                           ? (uint32_t)(now - g_ctx.start_tick) : g_ctx.budget_ms;
        const char *step = g_step ? g_step : "unknown";

        n = stack_puts(buf, sizeof(buf), n, "G7SOAK timeout ms=");
        n = stack_u32(buf, sizeof(buf), n, elapsed);
        n = stack_puts(buf, sizeof(buf), n, " step=");
        n = stack_puts(buf, sizeof(buf), n, step);
        n = stack_puts(buf, sizeof(buf), n, "\r\n");
        write_raw_stdout(buf, n);
        TerminateProcess(GetCurrentProcess(), SOAK_EXIT_TIMEOUT);
    }
    return 0u;
}

static void stop_watchdog(void) {
    if (g_ctx.done_ev)
        SetEvent(g_ctx.done_ev);
    if (g_ctx.wd_thread) {
        WaitForSingleObject(g_ctx.wd_thread, 2000u);
        CloseHandle(g_ctx.wd_thread);
        g_ctx.wd_thread = NULL;
    }
    if (g_ctx.done_ev) {
        CloseHandle(g_ctx.done_ev);
        g_ctx.done_ev = NULL;
    }
}

/* ---- CLI Parser ---- */

static int next_cli_token(const WCHAR **pp, WCHAR *buf, size_t cap, size_t *out_len) {
    const WCHAR *p = *pp;
    size_t n = 0u;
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
    size_t tok_len = 0u;
    int rc;

    g_ctx.soak_seconds = SOAK_DEFAULT_SECONDS;
    g_ctx.budget_ms = 0u;
    if (!p) goto finalize;

    /* Skip argv[0] */
    rc = next_cli_token(&p, g_ctx.path_buf, 512u, &tok_len);
    if (rc < 0) return 0;
    if (rc == 0) goto finalize;

    for (;;) {
        const WCHAR *arg;
        size_t alen, plen = 0u;

        rc = next_cli_token(&p, g_ctx.path_buf, 512u, &tok_len);
        if (rc < 0) return 0;
        if (rc == 0) break;

        arg = g_ctx.path_buf;
        alen = tok_len;
        if (alen >= 2u && arg[0] == (WCHAR)'-' && arg[1] == (WCHAR)'-') {
            arg += 2;
            alen -= 2u;
        } else if (alen >= 1u && (arg[0] == (WCHAR)'-' || arg[0] == (WCHAR)'/')) {
            arg += 1;
            alen -= 1u;
        } else {
            return 0;
        }

        if (wstr_ieq_lit(arg, alen, "seconds")) {
            uint32_t sec = 0u;
            rc = next_cli_token(&p, g_ctx.path_buf, 512u, &tok_len);
            if (rc <= 0 || !parse_u32_w(g_ctx.path_buf, tok_len, &sec))
                return 0;
            if (sec < SOAK_MIN_SECONDS || sec > SOAK_MAX_SECONDS)
                return 0;
            g_ctx.soak_seconds = sec;
        } else if (wstr_istarts_lit(arg, alen, "seconds=", &plen) ||
                   wstr_istarts_lit(arg, alen, "seconds:", &plen)) {
            uint32_t sec = 0u;
            if (!parse_u32_w(arg + plen, alen - plen, &sec))
                return 0;
            if (sec < SOAK_MIN_SECONDS || sec > SOAK_MAX_SECONDS)
                return 0;
            g_ctx.soak_seconds = sec;
        } else if (wstr_ieq_lit(arg, alen, "require-panel")) {
            g_ctx.require_panel = 1;
        } else if (wstr_ieq_lit(arg, alen, "allow-no-aero")) {
            g_ctx.allow_no_aero = 1;
        } else if (wstr_ieq_lit(arg, alen, "no-glass")) {
            g_ctx.no_glass = 1;
        } else if (wstr_istarts_lit(arg, alen, "timeout=", &plen) ||
                   wstr_istarts_lit(arg, alen, "timeout:", &plen)) {
            uint32_t ms = 0u;
            if (!parse_u32_w(arg + plen, alen - plen, &ms) ||
                ms < 5000u || ms > 360000u)
                return 0;
            g_ctx.budget_ms = ms;
        } else {
            return 0;
        }
    }

finalize:
    if (g_ctx.budget_ms == 0u)
        g_ctx.budget_ms = g_ctx.soak_seconds * 1000u + SOAK_WATCHDOG_SLACK_MS;
    return 1;
}

/* ---- Message pump & resource/leak sampling ---- */

static void pump_messages(void) {
    MSG msg;
    uint32_t n = 0u;
    while (n < 128u && PeekMessageW(&msg, NULL, 0u, 0u, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        ++n;
    }
}

static uint64_t sample_virtual_private_kb(void) {
    SYSTEM_INFO si;
    MEMORY_BASIC_INFORMATION mbi;
    uintptr_t addr = 0u;
    uintptr_t max_addr;
    uint64_t priv_bytes = 0u;
    uint32_t iter;

    zero_bytes(&si, sizeof(si));
    GetSystemInfo(&si);
    max_addr = (uintptr_t)si.lpMaximumApplicationAddress;

    for (iter = 0u; iter < 65536u && addr < max_addr; ++iter) {
        SIZE_T got = VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi));
        uintptr_t next;
        if (got == 0u || mbi.RegionSize == 0u)
            break;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE)
            priv_bytes += (uint64_t)mbi.RegionSize;
        next = (uintptr_t)mbi.BaseAddress + (uintptr_t)mbi.RegionSize;
        if (next <= addr)
            break;
        addr = next;
    }
    return priv_bytes >> 10;
}

static void init_pmi_loader(void) {
    HMODULE h_k32 = GetModuleHandleW(L"kernel32.dll");
    load_proc(h_k32, "K32GetProcessMemoryInfo", &g_ctx.p_get_pmi);
    if (!g_ctx.p_get_pmi) {
        g_ctx.h_psapi = LoadLibraryW(L"psapi.dll");
        if (g_ctx.h_psapi)
            load_proc(g_ctx.h_psapi, "GetProcessMemoryInfo", &g_ctx.p_get_pmi);
    }
}

static void capture_resource_snap(RESOURCE_SNAP *out) {
    HANDLE proc = GetCurrentProcess();
    DWORD hdl = 0u;

    zero_bytes(out, sizeof(*out));
    out->gdi = (uint32_t)GetGuiResources(proc, GR_GDIOBJECTS);
    out->user = (uint32_t)GetGuiResources(proc, GR_USEROBJECTS);
    if (GetProcessHandleCount(proc, &hdl))
        out->handles = (uint32_t)hdl;
    out->vq_kb = sample_virtual_private_kb();

    if (g_ctx.p_get_pmi) {
        SOAK_PMC_EX pmc;
        zero_bytes(&pmc, sizeof(pmc));
        pmc.cb = (DWORD)sizeof(pmc);
        if (g_ctx.p_get_pmi(proc, &pmc, pmc.cb)) {
            out->pmi_kb = (uint64_t)(pmc.PrivateUsage >> 10);
            out->ws_kb = (uint64_t)(pmc.WorkingSetSize >> 10);
            out->pmi_ok = 1u;
        } else {
            zero_bytes(&pmc, sizeof(pmc));
            pmc.cb = (DWORD)offsetof(SOAK_PMC_EX, PrivateUsage);
            if (g_ctx.p_get_pmi(proc, &pmc, pmc.cb)) {
                out->pmi_kb = (uint64_t)(pmc.PagefileUsage >> 10);
                out->ws_kb = (uint64_t)(pmc.WorkingSetSize >> 10);
                out->pmi_ok = 1u;
            }
        }
    }
}

/* ---- Step 1: OS, Session, Desktop & Display Mode Qualification ---- */

static void probe_env(void) {
    HMODULE h_nt = GetModuleHandleW(L"ntdll.dll");
    HMODULE h_u32 = GetModuleHandleW(L"user32.dll");
    PFN_RtlGetVersion p_ver = NULL;
    PFN_SetProcessDPIAware p_dpi = NULL;
    SYSTEM_INFO si;
    HDESK h_in, h_th;
    DWORD idx;
    int found = 0, found_primary = 0;

    g_step = "env";
    load_proc(h_u32, "SetProcessDPIAware", &p_dpi);
    if (p_dpi)
        (void)p_dpi();

    load_proc(h_nt, "RtlGetVersion", &p_ver);
    zero_bytes(&g_ctx.os_ver, sizeof(g_ctx.os_ver));
    g_ctx.os_ver.dwOSVersionInfoSize = sizeof(g_ctx.os_ver);
    if (p_ver)
        (void)p_ver(&g_ctx.os_ver);

    zero_bytes(&si, sizeof(si));
    GetNativeSystemInfo(&si);
    if (g_ctx.os_ver.dwMajorVersion == 6u &&
        si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64) {
        g_ctx.os_ok = 1u;
    }

    g_ctx.rdp = GetSystemMetrics(SM_REMOTESESSION) ? 1u : 0u;
    g_ctx.safe = (uint32_t)GetSystemMetrics(SM_CLEANBOOT);

    h_in = OpenInputDesktop(0u, FALSE, DESKTOP_READOBJECTS);
    h_th = GetThreadDesktop(GetCurrentThreadId());
    if (h_in && h_th) {
        WCHAR n_in[64], n_th[64];
        DWORD l_in = 0u, l_th = 0u;
        zero_bytes(n_in, sizeof(n_in));
        zero_bytes(n_th, sizeof(n_th));
        if (GetUserObjectInformationW(h_in, UOI_NAME, n_in, sizeof(n_in) - 2u, &l_in) &&
            GetUserObjectInformationW(h_th, UOI_NAME, n_th, sizeof(n_th) - 2u, &l_th)) {
            if (lstrcmpiW(n_in, n_th) == 0)
                g_ctx.desk_ok = 1u;
        }
    }
    if (h_in)
        CloseDesktop(h_in);

    for (idx = 0u; idx < 32u; ++idx) {
        DWORD flg;
        size_t i;
        zero_bytes(&g_ctx.disp_dev, sizeof(g_ctx.disp_dev));
        g_ctx.disp_dev.cb = sizeof(g_ctx.disp_dev);
        if (!EnumDisplayDevicesW(NULL, idx, &g_ctx.disp_dev, 0u))
            break;
        flg = g_ctx.disp_dev.StateFlags;
        if (flg & DISPLAY_DEVICE_MIRRORING_DRIVER)
            continue;
        if (!(flg & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP))
            continue;
        if (flg & DISPLAY_DEVICE_PRIMARY_DEVICE) {
            for (i = 0u; i < 31u && g_ctx.disp_dev.DeviceName[i]; ++i)
                g_ctx.primary_dev[i] = g_ctx.disp_dev.DeviceName[i];
            g_ctx.primary_dev[i] = 0;
            found = 1;
            found_primary = 1;
            break;
        }
        if (!found) {
            for (i = 0u; i < 31u && g_ctx.disp_dev.DeviceName[i]; ++i)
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
            g_ctx.disp_bpp = g_ctx.disp_mode.dmBitsPerPel;
            g_ctx.disp_hz = g_ctx.disp_mode.dmDisplayFrequency;
            if (found_primary && g_ctx.disp_w >= 640u && g_ctx.disp_h >= 480u &&
                g_ctx.disp_bpp > 0u) {
                g_ctx.disp_ok = 1u;
            }
        }
    }
    if (g_ctx.disp_w == 0u || g_ctx.disp_h == 0u) {
        zero_bytes(&g_ctx.disp_mode, sizeof(g_ctx.disp_mode));
        g_ctx.disp_mode.dmSize = sizeof(g_ctx.disp_mode);
        if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &g_ctx.disp_mode)) {
            g_ctx.disp_w = g_ctx.disp_mode.dmPelsWidth;
            g_ctx.disp_h = g_ctx.disp_mode.dmPelsHeight;
            g_ctx.disp_bpp = g_ctx.disp_mode.dmBitsPerPel;
            g_ctx.disp_hz = g_ctx.disp_mode.dmDisplayFrequency;
            if (g_ctx.disp_w >= 640u && g_ctx.disp_h >= 480u && g_ctx.disp_bpp > 0u)
                g_ctx.disp_ok = 1u;
        }
    }

    if (g_ctx.disp_bpp == 32u &&
        ((g_ctx.disp_w == 1728u && g_ctx.disp_h == 1117u) ||
         (g_ctx.disp_w == 1280u && g_ctx.disp_h == 1024u))) {
        g_ctx.mode_known = 1u;
    }
    if (g_ctx.disp_bpp == 32u && g_ctx.disp_w == 1728u && g_ctx.disp_h == 1117u)
        g_ctx.panel_native = 1u;

    zero_bytes(&g_ctx.work_rc, sizeof(g_ctx.work_rc));
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0u, &g_ctx.work_rc, 0u) ||
        g_ctx.work_rc.right <= g_ctx.work_rc.left ||
        g_ctx.work_rc.bottom <= g_ctx.work_rc.top) {
        g_ctx.work_rc.left = 0;
        g_ctx.work_rc.top = 0;
        g_ctx.work_rc.right = (LONG)g_ctx.disp_w;
        g_ctx.work_rc.bottom = (LONG)g_ctx.disp_h;
    }

    lb_reset("env");
    lb_key("os");
    lb_u64((uint64_t)g_ctx.os_ver.dwMajorVersion);
    lb_putc('.');
    lb_u64((uint64_t)g_ctx.os_ver.dwMinorVersion);
    lb_putc('.');
    lb_u64((uint64_t)g_ctx.os_ver.dwBuildNumber);
    lb_key("disp");
    lb_u64((uint64_t)g_ctx.disp_w);
    lb_putc('x');
    lb_u64((uint64_t)g_ctx.disp_h);
    lb_putc('x');
    lb_u64((uint64_t)g_ctx.disp_bpp);
    lb_putc('@');
    lb_u64((uint64_t)g_ctx.disp_hz);
    lb_kv_u32("mode_ok", g_ctx.mode_known);
    lb_kv_u32("panel", g_ctx.panel_native);
    lb_kv_u32("desk", g_ctx.desk_ok);
    lb_kv_u32("rdp", g_ctx.rdp);
    lb_emit();
}

/* ---- Step 2: WDDM D3DKMT & System32 DXGI Adapter / Memory Query ---- */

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

static void probe_adapter(void) {
    HMODULE h_gdi = GetModuleHandleW(L"gdi32.dll");
    PFN_D3DKMTOpenAdapterFromGdiDisplayName p_open_name = NULL;
    PFN_D3DKMTOpenAdapterFromHdc p_open_hdc = NULL;
    PFN_D3DKMTQueryAdapterInfo p_query = NULL;
    PFN_D3DKMTCloseAdapter p_close = NULL;
    KMT_HANDLE h_ad = 0u;

    g_step = "adapter";
    g_ctx.umd9_name[0] = 'n'; g_ctx.umd9_name[1] = 'o';
    g_ctx.umd9_name[2] = 'n'; g_ctx.umd9_name[3] = 'e'; g_ctx.umd9_name[4] = '\0';

    load_proc(h_gdi, "D3DKMTOpenAdapterFromGdiDisplayName", &p_open_name);
    load_proc(h_gdi, "D3DKMTOpenAdapterFromHdc", &p_open_hdc);
    load_proc(h_gdi, "D3DKMTQueryAdapterInfo", &p_query);
    load_proc(h_gdi, "D3DKMTCloseAdapter", &p_close);

    if ((p_open_name || p_open_hdc) && p_query && p_close && g_ctx.primary_dev[0]) {
        if (p_open_name) {
            KMT_OPEN_GDINAME on;
            size_t i;
            zero_bytes(&on, sizeof(on));
            for (i = 0u; i < 31u && g_ctx.primary_dev[i]; ++i)
                on.DeviceName[i] = g_ctx.primary_dev[i];
            if (p_open_name(&on) >= 0 && on.hAdapter != 0u) {
                h_ad = on.hAdapter;
                g_ctx.kmt_luid = on.AdapterLuid;
                g_ctx.kmt_ok = 1u;
            }
        }
        if (!g_ctx.kmt_ok && p_open_hdc) {
            HDC hdc = CreateDCW(L"DISPLAY", g_ctx.primary_dev, NULL, NULL);
            if (hdc) {
                KMT_OPEN_HDC oh;
                zero_bytes(&oh, sizeof(oh));
                oh.hDc = hdc;
                if (p_open_hdc(&oh) >= 0 && oh.hAdapter != 0u) {
                    h_ad = oh.hAdapter;
                    g_ctx.kmt_luid = oh.AdapterLuid;
                    g_ctx.kmt_ok = 1u;
                }
                DeleteDC(hdc);
            }
        }
        if (g_ctx.kmt_ok) {
            uint32_t dv = 0u;
            KMT_SEGMENT_SIZE seg;
            KMT_CLOSE_ADAPTER cl;

            if (kmt_query(p_query, h_ad, KMT_QAI_DRIVERVERSION, &dv, (uint32_t)sizeof(dv)) >= 0)
                g_ctx.wddm_ver = dv;

            zero_bytes(&seg, sizeof(seg));
            if (kmt_query(p_query, h_ad, KMT_QAI_GETSEGMENTSIZE, &seg, (uint32_t)sizeof(seg)) >= 0) {
                g_ctx.vram_mb = (uint32_t)(seg.DedicatedVideoMemorySize >> 20);
                g_ctx.shared_mb = (uint32_t)(seg.SharedSystemMemorySize >> 20);
            }

            zero_bytes(&g_ctx.kmt_umd, sizeof(g_ctx.kmt_umd));
            g_ctx.kmt_umd.Version = KMT_UMD_DX9;
            if (kmt_query(p_query, h_ad, KMT_QAI_UMDRIVERNAME,
                          &g_ctx.kmt_umd, (uint32_t)sizeof(g_ctx.kmt_umd)) >= 0) {
                sanitize_basename_w(g_ctx.kmt_umd.UmdFileName, 260u,
                                    g_ctx.umd9_name, sizeof(g_ctx.umd9_name));
            }

            cl.hAdapter = h_ad;
            (void)p_close(&cl);
        }
    }

    /* System32 dxgi.dll query */
    {
        static const WCHAR suffix[] = L"\\dxgi.dll";
        UINT n = GetSystemDirectoryW(g_ctx.path_buf, 480u);
        if (n > 0u && n < 480u) {
            HMODULE h_dxgi;
            size_t i;
            for (i = 0u; i < sizeof(suffix) / sizeof(suffix[0]); ++i)
                g_ctx.path_buf[n + i] = suffix[i];
            h_dxgi = LoadLibraryW(g_ctx.path_buf);
            if (h_dxgi) {
                PFN_CreateDXGIFactory p_fac = NULL;
                load_proc(h_dxgi, "CreateDXGIFactory", &p_fac);
                if (p_fac) {
                    IDXGIFactory *fac = NULL;
                    if (SUCCEEDED(p_fac(&g_iid_dxgi_factory, (void **)&fac)) && fac) {
                        UINT aidx;
                        for (aidx = 0u; aidx < 8u; ++aidx) {
                            IDXGIAdapter *ad = NULL;
                            if (FAILED(IDXGIFactory_EnumAdapters(fac, aidx, &ad)) || !ad)
                                break;
                            zero_bytes(&g_ctx.dxgi_desc, sizeof(g_ctx.dxgi_desc));
                            if (SUCCEEDED(IDXGIAdapter_GetDesc(ad, &g_ctx.dxgi_desc))) {
                                int match = (g_ctx.kmt_ok &&
                                             g_ctx.dxgi_desc.AdapterLuid.LowPart == g_ctx.kmt_luid.LowPart &&
                                             g_ctx.dxgi_desc.AdapterLuid.HighPart == g_ctx.kmt_luid.HighPart)
                                            ? 1 : 0;
                                if (!g_ctx.dxgi_ok || match) {
                                    g_ctx.dxgi_ok = 1u;
                                    g_ctx.dxgi_vid = g_ctx.dxgi_desc.VendorId;
                                    g_ctx.dxgi_did = g_ctx.dxgi_desc.DeviceId;
                                    g_ctx.dxgi_vram_mb = (uint32_t)(g_ctx.dxgi_desc.DedicatedVideoMemory >> 20);
                                    g_ctx.dxgi_shr_mb = (uint32_t)(g_ctx.dxgi_desc.SharedSystemMemory >> 20);
                                    if (match)
                                        g_ctx.dxgi_luid_match = 1u;
                                }
                            }
                            IDXGIAdapter_Release(ad);
                            if (g_ctx.dxgi_luid_match)
                                break;
                        }
                        IDXGIFactory_Release(fac);
                    }
                }
                FreeLibrary(h_dxgi);
            }
        }
    }

    lb_reset("adapter");
    lb_kv_u32("kmt", g_ctx.kmt_ok);
    lb_kv_u32("wddm", g_ctx.wddm_ver);
    lb_kv_str("umd9", g_ctx.umd9_name);
    lb_kv_hex4("vid", g_ctx.dxgi_vid);
    lb_kv_hex4("did", g_ctx.dxgi_did);
    lb_kv_u32("vram_mb", g_ctx.kmt_ok ? g_ctx.vram_mb : g_ctx.dxgi_vram_mb);
    lb_kv_u32("shr_mb", g_ctx.kmt_ok ? g_ctx.shared_mb : g_ctx.dxgi_shr_mb);
    lb_kv_u32("luid", g_ctx.dxgi_luid_match);
    lb_emit();
}

/* ---- Step 3: DWM Aero Composition & Thumbnail API Init ---- */

static HRESULT query_dwm_timing(HWND hwnd, DWM_TIMING_INFO *ti) {
    HRESULT hr;
    if (!g_ctx.p_dwm_tim)
        return E_NOTIMPL;
    zero_bytes(ti, sizeof(*ti));
    ti->cbSize = (UINT32)sizeof(*ti);
    hr = g_ctx.p_dwm_tim(NULL, ti);
    if (FAILED(hr) && hwnd) {
        zero_bytes(ti, sizeof(*ti));
        ti->cbSize = (UINT32)sizeof(*ti);
        hr = g_ctx.p_dwm_tim(hwnd, ti);
    }
    return hr;
}

static void probe_dwm_init(void) {
    BOOL en = FALSE, opq = TRUE;
    DWORD argb = 0u;

    g_step = "dwm_init";
    g_ctx.dwm_init_opq = 1u;

    g_ctx.h_dwm = LoadLibraryW(L"dwmapi.dll");
    if (g_ctx.h_dwm) {
        load_proc(g_ctx.h_dwm, "DwmIsCompositionEnabled", &g_ctx.p_dwm_en);
        load_proc(g_ctx.h_dwm, "DwmGetColorizationColor", &g_ctx.p_dwm_col);
        load_proc(g_ctx.h_dwm, "DwmGetCompositionTimingInfo", &g_ctx.p_dwm_tim);
        load_proc(g_ctx.h_dwm, "DwmExtendFrameIntoClientArea", &g_ctx.p_dwm_ext);
        load_proc(g_ctx.h_dwm, "DwmFlush", &g_ctx.p_dwm_flush);
        load_proc(g_ctx.h_dwm, "DwmRegisterThumbnail", &g_ctx.p_dwm_reg_thumb);
        load_proc(g_ctx.h_dwm, "DwmUnregisterThumbnail", &g_ctx.p_dwm_unreg_thumb);
        load_proc(g_ctx.h_dwm, "DwmUpdateThumbnailProperties", &g_ctx.p_dwm_upd_thumb);
        load_proc(g_ctx.h_dwm, "DwmQueryThumbnailSourceSize", &g_ctx.p_dwm_q_thumb);

        if (g_ctx.p_dwm_en && SUCCEEDED(g_ctx.p_dwm_en(&en)) && en)
            g_ctx.dwm_init_en = 1u;
        if (g_ctx.p_dwm_col && SUCCEEDED(g_ctx.p_dwm_col(&argb, &opq))) {
            g_ctx.dwm_init_argb = argb;
            g_ctx.dwm_init_opq = opq ? 1u : 0u;
        }
        if (g_ctx.dwm_init_en && SUCCEEDED(query_dwm_timing(NULL, &g_ctx.dwm_ti)))
            g_ctx.dwm_ref_start = g_ctx.dwm_ti.cRefresh;
    }

    g_ctx.dwm_aero_ok = (g_ctx.dwm_init_en && !g_ctx.dwm_init_opq) ? 1u : 0u;

    lb_reset("dwm_init");
    lb_kv_u32("dll", g_ctx.h_dwm ? 1u : 0u);
    lb_kv_u32("en", g_ctx.dwm_init_en);
    lb_kv_u32("opq", g_ctx.dwm_init_opq);
    lb_kv_hex("argb", g_ctx.dwm_init_argb);
    lb_kv_u32("aero", g_ctx.dwm_aero_ok);
    lb_kv_u64("c_ref", g_ctx.dwm_ref_start);
    lb_emit();
}

/* ---- Window Procedure & Glass Helpers ---- */

#define SOAK_WND_ROLE_BACK   1
#define SOAK_WND_ROLE_GLASS  2
#define SOAK_WND_ROLE_THUMB  3
#define SOAK_WND_ROLE_D3D    4

static LRESULT CALLBACK soak_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) {
        LONG_PTR role = GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        if (role == SOAK_WND_ROLE_D3D || role == SOAK_WND_ROLE_BACK)
            return 1;
    }
    if (msg == WM_PAINT) {
        LONG_PTR role = GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);

        if (role == SOAK_WND_ROLE_GLASS || role == SOAK_WND_ROLE_THUMB) {
            /* Alpha=0 black lets DWM extended glass frame show live blur behind client. */
            HBRUSH br = CreateSolidBrush(RGB(0, 0, 0));
            if (br) {
                FillRect(dc, &ps.rcPaint, br);
                DeleteObject(br);
            }
        } else if (role == SOAK_WND_ROLE_BACK) {
            RECT cr;
            GetClientRect(hwnd, &cr);
            if (g_ctx.back_solid_mode) {
                HBRUSH br = CreateSolidBrush(g_ctx.back_solid_color);
                if (br) {
                    FillRect(dc, &cr, br);
                    DeleteObject(br);
                }
            } else {
                /* High-contrast animated multi-color bands behind overlapping glass windows. */
                static const COLORREF cols[6] = {
                    RGB(235, 32, 32),  RGB(28, 176, 64),  RGB(32, 72, 236),
                    RGB(232, 184, 24), RGB(196, 36, 212), RGB(24, 196, 216)
                };
                int w = cr.right - cr.left;
                int h = cr.bottom - cr.top;
                int stripe_w = (w > 6) ? (w / 6) : 1;
                int k;
                for (k = 0; k < 6; ++k) {
                    RECT sr;
                    HBRUSH br;
                    sr.left = k * stripe_w;
                    sr.right = (k == 5) ? w : ((k + 1) * stripe_w);
                    sr.top = 0;
                    sr.bottom = h;
                    br = CreateSolidBrush(cols[((uint32_t)k + g_ctx.back_phase) % 6u]);
                    if (br) {
                        FillRect(dc, &sr, br);
                        DeleteObject(br);
                    }
                }
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void dwm_settle(uint32_t ms) {
    ULONGLONG t0 = GetTickCount64();
    do {
        pump_messages();
        Sleep(15u);
    } while (GetTickCount64() - t0 < (ULONGLONG)ms);
    if (g_ctx.p_dwm_flush) {
        (void)g_ctx.p_dwm_flush();
        (void)g_ctx.p_dwm_flush();
    }
}

static void apply_glass_sheet(HWND hwnd) {
    if (hwnd && g_ctx.p_dwm_ext) {
        MARGINS m;
        m.cxLeftWidth = -1;
        m.cxRightWidth = -1;
        m.cyTopHeight = -1;
        m.cyBottomHeight = -1;
        (void)g_ctx.p_dwm_ext(hwnd, &m);
    }
}

static int glass_sample_color(HWND back, HWND front, COLORREF col,
                              COLORREF *out_px, uint32_t *out_occ) {
    RECT r;
    POINT pt;
    HDC dc;

    g_ctx.back_solid_mode = 1;
    g_ctx.back_solid_color = col;
    InvalidateRect(back, NULL, FALSE);
    UpdateWindow(back);
    dwm_settle(160u);

    if (!GetClientRect(front, &r) || r.right <= 8 || r.bottom <= 8)
        return 0;
    pt.x = r.right / 2;
    pt.y = r.bottom / 2;
    if (!ClientToScreen(front, &pt))
        return 0;
    if (WindowFromPoint(pt) != front) {
        *out_occ = 1u;
        return 0;
    }
    dc = GetDC(NULL);
    if (!dc)
        return 0;
    *out_px = GetPixel(dc, pt.x, pt.y);
    ReleaseDC(NULL, dc);
    return (*out_px != CLR_INVALID) ? 1 : 0;
}

static void run_glass_delta_check(void) {
    RECT saved_back, saved_front;
    int cx = (int)(g_ctx.disp_w / 2u);
    int cy = (int)(g_ctx.disp_h / 2u);
    uint32_t occ = 0u;
    COLORREF c1 = 0u, c2 = 0u, c3 = 0u;
    int32_t dr = 0, db = 0, dr2 = 0, db2 = 0;

    if (g_ctx.no_glass || !g_ctx.w_back || !g_ctx.w_glass[2])
        return;

    g_step = "glass_check";
    g_ctx.glass_checks++;

    GetWindowRect(g_ctx.w_back, &saved_back);
    GetWindowRect(g_ctx.w_glass[2], &saved_front);

    /* Position backdrop + glass[2] cleanly centered and unoccluded without focus theft. */
    SetWindowPos(g_ctx.w_glass[2], HWND_TOPMOST, cx - 96, cy - 64, 192, 128,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetWindowPos(g_ctx.w_back, g_ctx.w_glass[2], cx - 150, cy - 100, 300, 200,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    apply_glass_sheet(g_ctx.w_glass[2]);
    dwm_settle(180u);

    if (glass_sample_color(g_ctx.w_back, g_ctx.w_glass[2], RGB(255, 0, 0), &c1, &occ) &&
        glass_sample_color(g_ctx.w_back, g_ctx.w_glass[2], RGB(0, 0, 255), &c2, &occ) &&
        glass_sample_color(g_ctx.w_back, g_ctx.w_glass[2], RGB(255, 0, 0), &c3, &occ)) {
        dr  = (int32_t)GetRValue(c1) - (int32_t)GetRValue(c2);
        db  = (int32_t)GetBValue(c2) - (int32_t)GetBValue(c1);
        dr2 = (int32_t)GetRValue(c3) - (int32_t)GetRValue(c2);
        db2 = (int32_t)GetBValue(c2) - (int32_t)GetBValue(c3);
        g_ctx.glass_last_dr = dr;
        g_ctx.glass_last_db = db;
        if (g_ctx.glass_pass == 0u && g_ctx.glass_fail == 0u) {
            g_ctx.glass_min_dr = dr;
            g_ctx.glass_min_db = db;
        } else {
            if (dr < g_ctx.glass_min_dr) g_ctx.glass_min_dr = dr;
            if (db < g_ctx.glass_min_db) g_ctx.glass_min_db = db;
        }
        if (dr > 8 && db > 8 && dr2 > 8 && db2 > 8)
            g_ctx.glass_pass++;
        else
            g_ctx.glass_fail++;
    } else if (occ) {
        g_ctx.glass_occ++;
    } else {
        g_ctx.glass_fail++;
    }

    g_ctx.back_solid_mode = 0;
    SetWindowPos(g_ctx.w_glass[2], HWND_NOTOPMOST,
                 saved_front.left, saved_front.top,
                 saved_front.right - saved_front.left,
                 saved_front.bottom - saved_front.top,
                 SWP_NOACTIVATE);
    SetWindowPos(g_ctx.w_back, HWND_BOTTOM,
                 saved_back.left, saved_back.top,
                 saved_back.right - saved_back.left,
                 saved_back.bottom - saved_back.top,
                 SWP_NOACTIVATE);
    InvalidateRect(g_ctx.w_back, NULL, FALSE);
    pump_messages();
}

/* ---- D3D9Ex Setup, Animated Present, StretchRect & ResetEx ---- */

static void release_d3d_surfaces(void) {
    if (g_ctx.rt_odd) {
        IDirect3DSurface9_Release(g_ctx.rt_odd);
        g_ctx.rt_odd = NULL;
    }
    if (g_ctx.rt_big) {
        IDirect3DSurface9_Release(g_ctx.rt_big);
        g_ctx.rt_big = NULL;
    }
}

static HRESULT alloc_d3d_surfaces(void) {
    HRESULT hr;
    release_d3d_surfaces();
    if (!g_ctx.d3d_dev)
        return E_FAIL;

    /* Odd/prime dimensions intentionally exercise non-multiple-of-16 accel2d tiles. */
    hr = IDirect3DDevice9Ex_CreateRenderTarget(
        g_ctx.d3d_dev, 333u, 217u, D3DFMT_A8R8G8B8,
        D3DMULTISAMPLE_NONE, 0u, FALSE, &g_ctx.rt_odd, NULL);
    if (FAILED(hr))
        return hr;

    hr = IDirect3DDevice9Ex_CreateRenderTarget(
        g_ctx.d3d_dev, 777u, 555u, D3DFMT_A8R8G8B8,
        D3DMULTISAMPLE_NONE, 0u, FALSE, &g_ctx.rt_big, NULL);
    return hr;
}

static void init_d3d9ex(void) {
    D3DPRESENT_PARAMETERS pp;
    HRESULT hr = (HRESULT)SOAK_UNATTEMPTED;
    LUID luid;

    g_step = "d3d9ex_init";
    g_ctx.d3d_w = 413u;
    g_ctx.d3d_h = 317u;

    g_ctx.h_d3d9 = LoadLibraryW(L"d3d9.dll");
    if (!g_ctx.h_d3d9 || !g_ctx.w_d3d)
        goto emit;

    load_proc(g_ctx.h_d3d9, "Direct3DCreate9Ex", &g_ctx.p_d3d9ex_create);
    if (!g_ctx.p_d3d9ex_create)
        goto emit;

    hr = g_ctx.p_d3d9ex_create(D3D_SDK_VERSION, &g_ctx.d3d9ex);
    if (FAILED(hr) || !g_ctx.d3d9ex)
        goto emit;

    zero_bytes(&luid, sizeof(luid));
    if (SUCCEEDED(IDirect3D9Ex_GetAdapterLUID(g_ctx.d3d9ex, D3DADAPTER_DEFAULT, &luid))) {
        if (g_ctx.kmt_ok &&
            luid.LowPart == g_ctx.kmt_luid.LowPart &&
            luid.HighPart == g_ctx.kmt_luid.HighPart) {
            g_ctx.d3d_luid_match = 1u;
        }
    }

    zero_bytes(&pp, sizeof(pp));
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_A8R8G8B8;
    pp.BackBufferWidth = g_ctx.d3d_w;
    pp.BackBufferHeight = g_ctx.d3d_h;
    pp.BackBufferCount = 1u;
    pp.hDeviceWindow = g_ctx.w_d3d;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

    hr = IDirect3D9Ex_CreateDeviceEx(
        g_ctx.d3d9ex, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, g_ctx.w_d3d,
        D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_NOWINDOWCHANGES,
        &pp, NULL, &g_ctx.d3d_dev);
    if (FAILED(hr) || !g_ctx.d3d_dev) {
        hr = IDirect3D9Ex_CreateDeviceEx(
            g_ctx.d3d9ex, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, g_ctx.w_d3d,
            D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_NOWINDOWCHANGES,
            &pp, NULL, &g_ctx.d3d_dev);
    }
    if (SUCCEEDED(hr) && g_ctx.d3d_dev) {
        hr = alloc_d3d_surfaces();
        if (SUCCEEDED(hr))
            g_ctx.d3d_init_ok = 1u;
    }

emit:
    g_ctx.d3d_last_hr = (uint32_t)hr;
    lb_reset("d3d9ex");
    lb_kv_u32("ok", g_ctx.d3d_init_ok);
    lb_kv_u32("luid", g_ctx.d3d_luid_match);
    lb_kv_hex("hr", (uint32_t)hr);
    lb_kv_u32("w", g_ctx.d3d_w);
    lb_kv_u32("h", g_ctx.d3d_h);
    lb_emit();
}

static void step_d3d9ex_reset(uint32_t new_w, uint32_t new_h) {
    D3DPRESENT_PARAMETERS pp;
    HRESULT hr;

    if (!g_ctx.d3d_dev || !g_ctx.w_d3d)
        return;

    g_step = "d3d9ex_reset";
    release_d3d_surfaces();

    zero_bytes(&pp, sizeof(pp));
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_A8R8G8B8;
    pp.BackBufferWidth = new_w;
    pp.BackBufferHeight = new_h;
    pp.BackBufferCount = 1u;
    pp.hDeviceWindow = g_ctx.w_d3d;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

    hr = IDirect3DDevice9Ex_ResetEx(g_ctx.d3d_dev, &pp, NULL);
    if (SUCCEEDED(hr)) {
        g_ctx.d3d_w = new_w;
        g_ctx.d3d_h = new_h;
        g_ctx.d3d_resets++;
        hr = alloc_d3d_surfaces();
    }
    if (FAILED(hr)) {
        g_ctx.d3d_errs++;
        g_ctx.d3d_last_hr = (uint32_t)hr;
        if (hr == D3DERR_DEVICELOST || hr == D3DERR_DEVICENOTRESET ||
            hr == D3DERR_DEVICEHUNG || hr == D3DERR_DEVICEREMOVED) {
            g_ctx.d3d_lost++;
        }
    }
}

static void render_d3d9ex_frame(uint32_t tick) {
    HRESULT hr;
    IDirect3DSurface9 *bb = NULL;
    uint32_t r = (uint32_t)((tick * 13u + 40u) & 0xFFu);
    uint32_t g = (uint32_t)((tick * 23u + 90u) & 0xFFu);
    uint32_t b = (uint32_t)((tick * 37u + 150u) & 0xFFu);
    DWORD bg = 0xFF000000u | (r << 16) | (g << 8) | b;
    DWORD fg = 0xFF000000u | ((255u - r) << 16) | ((255u - g) << 8) | ((b ^ 0xA5u) & 0xFFu);
    float x0, y0, x1, y1;
    SOAK_VERT quad[4];

    if (!g_ctx.d3d_init_ok || !g_ctx.d3d_dev)
        return;

    g_step = "d3d9ex_frame";
    hr = IDirect3DDevice9Ex_CheckDeviceState(g_ctx.d3d_dev, g_ctx.w_d3d);
    if (FAILED(hr) && hr != S_PRESENT_OCCLUDED) {
        g_ctx.d3d_lost++;
        g_ctx.d3d_errs++;
        g_ctx.d3d_last_hr = (uint32_t)hr;
        return;
    }

    /* Every 4th frame, draw into odd RT, StretchRect to large RT, then StretchRect to BB. */
    if ((tick & 3u) == 0u && g_ctx.rt_odd && g_ctx.rt_big) {
        hr = IDirect3DDevice9Ex_GetBackBuffer(g_ctx.d3d_dev, 0u, 0u, D3DBACKBUFFER_TYPE_MONO, &bb);
        if (SUCCEEDED(hr) && bb) {
            hr = IDirect3DDevice9Ex_SetRenderTarget(g_ctx.d3d_dev, 0u, g_ctx.rt_odd);
            if (SUCCEEDED(hr)) {
                (void)IDirect3DDevice9Ex_Clear(g_ctx.d3d_dev, 0u, NULL, D3DCLEAR_TARGET, bg, 1.0f, 0u);
                hr = IDirect3DDevice9Ex_StretchRect(g_ctx.d3d_dev, g_ctx.rt_odd, NULL,
                                                    g_ctx.rt_big, NULL, D3DTEXF_LINEAR);
                if (SUCCEEDED(hr)) {
                    hr = IDirect3DDevice9Ex_StretchRect(g_ctx.d3d_dev, g_ctx.rt_big, NULL,
                                                        bb, NULL, D3DTEXF_LINEAR);
                }
                if (SUCCEEDED(hr))
                    g_ctx.d3d_stretch_ok++;
                else {
                    g_ctx.d3d_errs++;
                    g_ctx.d3d_last_hr = (uint32_t)hr;
                }
                (void)IDirect3DDevice9Ex_SetRenderTarget(g_ctx.d3d_dev, 0u, bb);
            }
            IDirect3DSurface9_Release(bb);
        }
    } else {
        hr = IDirect3DDevice9Ex_Clear(g_ctx.d3d_dev, 0u, NULL, D3DCLEAR_TARGET, bg, 1.0f, 0u);
        if (FAILED(hr)) {
            g_ctx.d3d_errs++;
            g_ctx.d3d_last_hr = (uint32_t)hr;
        }
    }

    x0 = (float)(16u + ((tick * 11u) % (g_ctx.d3d_w > 120u ? (g_ctx.d3d_w - 112u) : 32u)));
    y0 = (float)(16u + ((tick * 7u)  % (g_ctx.d3d_h > 100u ? (g_ctx.d3d_h - 92u)  : 32u)));
    x1 = x0 + 87.0f;
    y1 = y0 + 63.0f;

    quad[0].x = x0; quad[0].y = y0; quad[0].z = 0.5f; quad[0].rhw = 1.0f; quad[0].color = fg;
    quad[1].x = x1; quad[1].y = y0; quad[1].z = 0.5f; quad[1].rhw = 1.0f; quad[1].color = bg ^ 0x00FFFFFFu;
    quad[2].x = x0; quad[2].y = y1; quad[2].z = 0.5f; quad[2].rhw = 1.0f; quad[2].color = fg;
    quad[3].x = x1; quad[3].y = y1; quad[3].z = 0.5f; quad[3].rhw = 1.0f; quad[3].color = 0xFFE8E820u;

    hr = IDirect3DDevice9Ex_BeginScene(g_ctx.d3d_dev);
    if (SUCCEEDED(hr)) {
        (void)IDirect3DDevice9Ex_SetRenderState(g_ctx.d3d_dev, D3DRS_ALPHABLENDENABLE, FALSE);
        (void)IDirect3DDevice9Ex_SetFVF(g_ctx.d3d_dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
        (void)IDirect3DDevice9Ex_DrawPrimitiveUP(g_ctx.d3d_dev, D3DPT_TRIANGLESTRIP,
                                                 2u, quad, (UINT)sizeof(SOAK_VERT));
        (void)IDirect3DDevice9Ex_EndScene(g_ctx.d3d_dev);
    }

    hr = IDirect3DDevice9Ex_PresentEx(g_ctx.d3d_dev, NULL, NULL, NULL, NULL, 0u);
    if (SUCCEEDED(hr)) {
        g_ctx.d3d_frames++;
    } else {
        g_ctx.d3d_errs++;
        g_ctx.d3d_last_hr = (uint32_t)hr;
        if (hr == D3DERR_DEVICELOST || hr == D3DERR_DEVICENOTRESET ||
            hr == D3DERR_DEVICEHUNG || hr == D3DERR_DEVICEREMOVED) {
            g_ctx.d3d_lost++;
        }
    }
}

/* ---- Live DWM Thumbnail Registration & Updates ---- */

static void setup_thumbnails(void) {
    uint32_t ok_cnt = 0u;
    g_step = "thumb_setup";

    if (!g_ctx.p_dwm_reg_thumb || !g_ctx.p_dwm_upd_thumb || !g_ctx.w_thumb)
        return;

    if (g_ctx.w_back &&
        SUCCEEDED(g_ctx.p_dwm_reg_thumb(g_ctx.w_thumb, g_ctx.w_back, &g_ctx.th_back)) &&
        g_ctx.th_back) {
        ok_cnt++;
    }
    if (g_ctx.w_d3d &&
        SUCCEEDED(g_ctx.p_dwm_reg_thumb(g_ctx.w_thumb, g_ctx.w_d3d, &g_ctx.th_d3d)) &&
        g_ctx.th_d3d) {
        ok_cnt++;
    }
    g_ctx.thumb_reg_ok = (ok_cnt == 2u) ? 1u : 0u;
}

static void update_thumbnails(uint32_t tick) {
    RECT cr;
    int cw, ch, half;
    DWM_THUMBNAIL_PROPERTIES props;

    if (!g_ctx.p_dwm_upd_thumb || !g_ctx.w_thumb)
        return;
    if (!GetClientRect(g_ctx.w_thumb, &cr))
        return;

    cw = cr.right - cr.left;
    ch = cr.bottom - cr.top;
    if (cw < 32 || ch < 32)
        return;
    half = cw / 2;

    if (g_ctx.th_back) {
        int pad = (int)(4u + (tick & 7u));
        zero_bytes(&props, sizeof(props));
        props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_OPACITY |
                        DWM_TNP_VISIBLE | DWM_TNP_SOURCECLIENTAREAONLY;
        props.rcDestination.left = pad;
        props.rcDestination.top = pad;
        props.rcDestination.right = (half - pad > pad + 16) ? (half - pad) : (pad + 16);
        props.rcDestination.bottom = (ch - pad > pad + 16) ? (ch - pad) : (pad + 16);
        props.opacity = (BYTE)(192u + ((tick * 5u) & 63u));
        props.fVisible = ((tick & 31u) == 31u) ? FALSE : TRUE;
        props.fSourceClientAreaOnly = TRUE;
        if (SUCCEEDED(g_ctx.p_dwm_upd_thumb(g_ctx.th_back, &props)))
            g_ctx.thumb_updates++;
        else
            g_ctx.thumb_errs++;
    }

    if (g_ctx.th_d3d) {
        int pad = (int)(4u + ((tick + 3u) & 7u));
        zero_bytes(&props, sizeof(props));
        props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_OPACITY |
                        DWM_TNP_VISIBLE | DWM_TNP_SOURCECLIENTAREAONLY;
        props.rcDestination.left = half + pad;
        props.rcDestination.top = pad;
        props.rcDestination.right = (cw - pad > half + pad + 16) ? (cw - pad) : (half + pad + 16);
        props.rcDestination.bottom = (ch - pad > pad + 16) ? (ch - pad) : (pad + 16);
        props.opacity = (BYTE)(200u + ((tick * 3u) % 56u));
        props.fVisible = TRUE;
        props.fSourceClientAreaOnly = TRUE;
        if (SUCCEEDED(g_ctx.p_dwm_upd_thumb(g_ctx.th_d3d, &props)))
            g_ctx.thumb_updates++;
        else
            g_ctx.thumb_errs++;
    }
}

/* ---- Window Suite Creation & Teardown ---- */

static int create_soak_windows(void) {
    WNDCLASSEXW wc;
    HINSTANCE hi = GetModuleHandleW(NULL);
    int dw = (int)g_ctx.disp_w;
    int dh = (int)g_ctx.disp_h;
    int bw, bh;
    uint32_t i;

    g_step = "wnd_create";
    zero_bytes(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = soak_wndproc;
    wc.hInstance = hi;
    wc.lpszClassName = L"G7SoakWnd";
    g_ctx.cls_atom = RegisterClassExW(&wc);
    if (!g_ctx.cls_atom)
        return 0;

    bw = (dw > 160) ? (dw - 120) : dw;
    bh = (dh > 160) ? (dh - 120) : dh;
    if (bw > 1200) bw = 1200;
    if (bh > 820)  bh = 820;

    g_ctx.w_back = CreateWindowExW(
        WS_EX_NOACTIVATE, L"G7SoakWnd", L"G7SoakBack",
        WS_POPUP, 40, 40, bw, bh, NULL, NULL, hi, NULL);
    if (!g_ctx.w_back)
        return 0;
    SetWindowLongPtrW(g_ctx.w_back, GWLP_USERDATA, (LONG_PTR)SOAK_WND_ROLE_BACK);
    ShowWindow(g_ctx.w_back, SW_SHOWNOACTIVATE);

    for (i = 0u; i < SOAK_GLASS_WND_COUNT; ++i) {
        int gx = 80 + (int)(i * 117u);
        int gy = 70 + (int)(i * 83u);
        int gw = g_odd_dims[i].w;
        int gh = g_odd_dims[i].h;
        if (gx + gw > dw) gx = (dw > gw) ? (dw - gw) : 0;
        if (gy + gh > dh) gy = (dh > gh) ? (dh - gh) : 0;

        g_ctx.w_glass[i] = CreateWindowExW(
            WS_EX_NOACTIVATE, L"G7SoakWnd", L"G7SoakGlass",
            WS_POPUP | WS_CAPTION | WS_THICKFRAME,
            gx, gy, gw, gh, NULL, NULL, hi, NULL);
        if (!g_ctx.w_glass[i])
            return 0;
        SetWindowLongPtrW(g_ctx.w_glass[i], GWLP_USERDATA, (LONG_PTR)SOAK_WND_ROLE_GLASS);
        apply_glass_sheet(g_ctx.w_glass[i]);
        ShowWindow(g_ctx.w_glass[i], SW_SHOWNOACTIVATE);
    }

    g_ctx.w_thumb = CreateWindowExW(
        WS_EX_NOACTIVATE, L"G7SoakWnd", L"G7SoakThumb",
        WS_POPUP | WS_CAPTION | WS_THICKFRAME,
        (dw > 540) ? (dw - 520) : 20, 48, 497, 263,
        NULL, NULL, hi, NULL);
    if (!g_ctx.w_thumb)
        return 0;
    SetWindowLongPtrW(g_ctx.w_thumb, GWLP_USERDATA, (LONG_PTR)SOAK_WND_ROLE_THUMB);
    apply_glass_sheet(g_ctx.w_thumb);
    ShowWindow(g_ctx.w_thumb, SW_SHOWNOACTIVATE);

    g_ctx.w_d3d = CreateWindowExW(
        WS_EX_NOACTIVATE, L"G7SoakWnd", L"G7SoakD3D9Ex",
        WS_POPUP | WS_CAPTION,
        64, (dh > 400) ? (dh - 370) : 64, 429, 349,
        NULL, NULL, hi, NULL);
    if (!g_ctx.w_d3d)
        return 0;
    SetWindowLongPtrW(g_ctx.w_d3d, GWLP_USERDATA, (LONG_PTR)SOAK_WND_ROLE_D3D);
    ShowWindow(g_ctx.w_d3d, SW_SHOWNOACTIVATE);

    pump_messages();
    return 1;
}

static void teardown_all(void) {
    uint32_t i;

    g_step = "teardown";
    if (g_ctx.p_dwm_unreg_thumb) {
        if (g_ctx.th_back) {
            (void)g_ctx.p_dwm_unreg_thumb(g_ctx.th_back);
            g_ctx.th_back = NULL;
        }
        if (g_ctx.th_d3d) {
            (void)g_ctx.p_dwm_unreg_thumb(g_ctx.th_d3d);
            g_ctx.th_d3d = NULL;
        }
    }

    release_d3d_surfaces();
    if (g_ctx.d3d_dev) {
        IDirect3DDevice9Ex_Release(g_ctx.d3d_dev);
        g_ctx.d3d_dev = NULL;
    }
    if (g_ctx.d3d9ex) {
        IDirect3D9Ex_Release(g_ctx.d3d9ex);
        g_ctx.d3d9ex = NULL;
    }

    if (g_ctx.w_d3d)   { DestroyWindow(g_ctx.w_d3d);   g_ctx.w_d3d = NULL; }
    if (g_ctx.w_thumb) { DestroyWindow(g_ctx.w_thumb); g_ctx.w_thumb = NULL; }
    for (i = 0u; i < SOAK_GLASS_WND_COUNT; ++i) {
        if (g_ctx.w_glass[i]) {
            DestroyWindow(g_ctx.w_glass[i]);
            g_ctx.w_glass[i] = NULL;
        }
    }
    if (g_ctx.w_back)  { DestroyWindow(g_ctx.w_back);  g_ctx.w_back = NULL; }
    pump_messages();

    if (g_ctx.cls_atom) {
        UnregisterClassW(L"G7SoakWnd", GetModuleHandleW(NULL));
        g_ctx.cls_atom = 0;
    }
    if (g_ctx.h_d3d9)  { FreeLibrary(g_ctx.h_d3d9);  g_ctx.h_d3d9 = NULL; }
    if (g_ctx.h_dwm)   { FreeLibrary(g_ctx.h_dwm);   g_ctx.h_dwm = NULL; }
    if (g_ctx.h_psapi) { FreeLibrary(g_ctx.h_psapi); g_ctx.h_psapi = NULL; }
}

/* ---- Interactive Aero Soak Loop ---- */

static void check_dwm_health(void) {
    BOOL en = FALSE, opq = TRUE;
    DWORD argb = 0u;
    if (g_ctx.p_dwm_en) {
        if (FAILED(g_ctx.p_dwm_en(&en)) || !en)
            g_ctx.dwm_drops++;
    }
    if (g_ctx.p_dwm_col && g_ctx.dwm_aero_ok) {
        if (FAILED(g_ctx.p_dwm_col(&argb, &opq)) || opq)
            g_ctx.dwm_drops++;
    }
}

static void emit_tick_telemetry(uint32_t elapsed_ms, const RESOURCE_SNAP *snap) {
    lb_reset("tick");
    lb_kv_u32("ms", elapsed_ms);
    lb_kv_u32("frm", g_ctx.d3d_frames);
    lb_kv_u32("mv", g_ctx.moves);
    lb_kv_u32("rsz", g_ctx.resizes);
    lb_kv_u32("snp", g_ctx.snaps);
    lb_kv_u32("thm", g_ctx.thumb_updates);
    lb_kv_u32("dr", (uint32_t)(g_ctx.glass_last_dr > 0 ? g_ctx.glass_last_dr : 0));
    lb_kv_u32("db", (uint32_t)(g_ctx.glass_last_db > 0 ? g_ctx.glass_last_db : 0));
    lb_kv_u32("gdi", snap->gdi);
    lb_kv_u32("usr", snap->user);
    lb_kv_u32("hdl", snap->handles);
    lb_kv_u64("kb", snap->pmi_ok ? snap->pmi_kb : snap->vq_kb);
    lb_kv_u32("drop", g_ctx.dwm_drops);
    lb_kv_u32("lost", g_ctx.d3d_lost);
    lb_emit();
}

static void run_soak_loop(void) {
    ULONGLONG soak_start = GetTickCount64();
    ULONGLONG soak_end = soak_start + (ULONGLONG)g_ctx.soak_seconds * 1000ULL;
    ULONGLONG next_probe = soak_start + SOAK_PROBE_INTERVAL_MS;
    int did_mid_reset = 0;
    int dw = (int)g_ctx.disp_w;
    int dh = (int)g_ctx.disp_h;
    int wl = g_ctx.work_rc.left;
    int wt = g_ctx.work_rc.top;
    int ww = g_ctx.work_rc.right - g_ctx.work_rc.left;
    int wh = g_ctx.work_rc.bottom - g_ctx.work_rc.top;

    /* Initial live glass delta check before heavy churn. */
    run_glass_delta_check();

    for (;;) {
        ULONGLONG now = GetTickCount64();
        uint32_t tick;

        if (now >= soak_end)
            break;

        tick = g_ctx.ticks++;
        g_step = "soak_tick";

        /* 1. Animate colored backdrop behind glass windows. */
        if ((tick & 3u) == 0u) {
            g_ctx.back_phase++;
            InvalidateRect(g_ctx.w_back, NULL, FALSE);
        }

        /* 2. Programmatic smooth moves covering right/bottom panel edges (incl. y=1117). */
        {
            uint32_t i;
            for (i = 0u; i < SOAK_GLASS_WND_COUNT; ++i) {
                int span_x = (dw > 120) ? (dw - 97) : 32;
                int span_y = (dh > 120) ? (dh - 83) : 32;
                int x = (int)(((tick * (29u + i * 17u)) + i * 211u) % (uint32_t)span_x);
                int y = (int)(((tick * (19u + i * 13u)) + i * 149u) % (uint32_t)span_y);
                /* Periodically push window right up to the odd/prime panel bottom-right edge. */
                if ((tick % 23u) == i) {
                    x = dw - 61;
                    y = dh - 53;
                }
                SetWindowPos(g_ctx.w_glass[i], NULL, x, y, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                g_ctx.moves++;
            }
        }

        /* 3. Odd/prime window resizes (churns DWM redirection & 64 MiB accel2d pool). */
        if ((tick % 5u) == 0u) {
            uint32_t widx = (tick / 5u) % SOAK_GLASS_WND_COUNT;
            uint32_t didx = (tick / 5u) % (uint32_t)(sizeof(g_odd_dims) / sizeof(g_odd_dims[0]));
            int nw = g_odd_dims[didx].w;
            int nh = g_odd_dims[didx].h;
            if (nw > dw - 1) nw = dw - 1;
            if (nh > dh - 1) nh = dh - 1;
            SetWindowPos(g_ctx.w_glass[widx], NULL, 0, 0, nw, nh,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            g_ctx.resizes++;
        }

        /* 4. Aero Snap-style bounds transitions (left half, right half, full panel, restore). */
        if ((tick % 17u) == 8u) {
            uint32_t phase = (tick / 17u) & 3u;
            int sx = wl, sy = wt, sw = ww, sh = wh;
            if (phase == 0u) {
                sw = ww / 2;
            } else if (phase == 1u) {
                sx = wl + ww / 2;
                sw = ww - (ww / 2);
            } else if (phase == 2u) {
                /* Full native display bounds (literally 1728x1117 on panel!). */
                sx = 0; sy = 0; sw = dw; sh = dh;
            } else {
                sx = 123; sy = 89; sw = 641; sh = 479;
            }
            SetWindowPos(g_ctx.w_glass[0], NULL, sx, sy, sw, sh,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            g_ctx.snaps++;
        }

        /* 5. Z-order flips across overlapping glass, thumbnail, and D3D9Ex windows. */
        if ((tick % 7u) == 3u) {
            HWND order[5];
            uint32_t rot = (tick / 7u) % 5u;
            order[0] = g_ctx.w_glass[0];
            order[1] = g_ctx.w_glass[1];
            order[2] = g_ctx.w_glass[2];
            order[3] = g_ctx.w_thumb;
            order[4] = g_ctx.w_d3d;
            SetWindowPos(order[rot], HWND_TOP, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            SetWindowPos(g_ctx.w_back, HWND_BOTTOM, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            g_ctx.zflips++;
        }

        /* 6. Live DWM thumbnail updates (rect, opacity, Aero Peek visibility toggle). */
        update_thumbnails(tick);

        /* 7. Mid-soak D3D9Ex swapchain odd-size ResetEx to stress GPU cache invalidation. */
        if (!did_mid_reset && (now - soak_start) >= ((ULONGLONG)g_ctx.soak_seconds * 500ULL)) {
            did_mid_reset = 1;
            SetWindowPos(g_ctx.w_d3d, NULL, 64, (dh > 460) ? (dh - 440) : 48, 557, 421,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            step_d3d9ex_reset(541u, 389u);
        }

        /* 8. D3D9Ex render + StretchRect + PresentEx + CheckDeviceState. */
        render_d3d9ex_frame(tick);

        pump_messages();

        /* Capture steady-state post-warmup leak baseline once (~1.5 s in). */
        if (!g_ctx.has_base_snap && (now - soak_start) >= SOAK_WARMUP_MS) {
            capture_resource_snap(&g_ctx.snap_base);
            g_ctx.has_base_snap = 1;
        }

        /* Periodic health, glass delta, and leak telemetry (burst-safe). */
        if (now >= next_probe) {
            RESOURCE_SNAP snap;
            check_dwm_health();
            run_glass_delta_check();
            capture_resource_snap(&snap);
            emit_tick_telemetry((uint32_t)(now - soak_start), &snap);
            next_probe = GetTickCount64() + SOAK_PROBE_INTERVAL_MS;
        }

        Sleep(SOAK_TICK_SLEEP_MS);
    }

    /* Final in-soak DWM health, glass delta, and steady-state resource snapshot. */
    check_dwm_health();
    run_glass_delta_check();
    if (g_ctx.p_dwm_tim && g_ctx.dwm_init_en && SUCCEEDED(query_dwm_timing(g_ctx.w_glass[0], &g_ctx.dwm_ti)))
        g_ctx.dwm_ref_end = g_ctx.dwm_ti.cRefresh;
    capture_resource_snap(&g_ctx.snap_end);
    if (!g_ctx.has_base_snap) {
        g_ctx.snap_base = g_ctx.snap_end;
        g_ctx.has_base_snap = 1;
    }
}

/* ---- Entry Point & Final Verdict ---- */

static UINT g7soak_run(void) {
    UINT rc = SOAK_EXIT_FAIL;
    int64_t d_gdi, d_user, d_hdl, d_vq, d_pmi;
    uint32_t leak_ok, glass_ok, d3d_ok, dwm_ok, pass;
    uint32_t elapsed_ms;

    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    SetUnhandledExceptionFilter(on_unhandled_exception);

    zero_bytes(&g_ctx, sizeof(g_ctx));
    g_ctx.h_out = GetStdHandle(STD_OUTPUT_HANDLE);
    g_ctx.out_type = (g_ctx.h_out != NULL && g_ctx.h_out != INVALID_HANDLE_VALUE)
                     ? GetFileType(g_ctx.h_out) : FILE_TYPE_UNKNOWN;
    g_ctx.start_tick = GetTickCount64();

    if (!parse_cli())
        return SOAK_EXIT_USAGE_OR_IO;

    lb_reset("begin");
    lb_kv_u32("ver", SOAK_PROTO_VER);
    lb_kv_u32("sec", g_ctx.soak_seconds);
    lb_kv_u32("budget_ms", g_ctx.budget_ms);
    lb_emit();
    if (g_ctx.io_fail)
        return SOAK_EXIT_USAGE_OR_IO;

    g_ctx.done_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (g_ctx.done_ev)
        g_ctx.wd_thread = CreateThread(NULL, 65536u, watchdog_proc, NULL, 0u, NULL);

    init_pmi_loader();
    probe_env();
    if (!g_ctx.os_ok) {
        stop_watchdog();
        rc = SOAK_EXIT_UNSUP_OS;
        lb_reset("end");
        lb_kv_u32("rc", rc);
        lb_kv_u32("bytes", g_ctx.total_bytes);
        lb_kv_u32("complete", 1u);
        lb_emit();
        return g_ctx.io_fail ? SOAK_EXIT_USAGE_OR_IO : rc;
    }

    probe_adapter();
    probe_dwm_init();

    if (!create_soak_windows()) {
        teardown_all();
        stop_watchdog();
        rc = SOAK_EXIT_WND_FAIL;
        lb_reset("end");
        lb_kv_u32("rc", rc);
        lb_kv_u32("bytes", g_ctx.total_bytes);
        lb_kv_u32("complete", 1u);
        lb_emit();
        return g_ctx.io_fail ? SOAK_EXIT_USAGE_OR_IO : rc;
    }

    init_d3d9ex();
    setup_thumbnails();

    /* Pace serial burst before starting the interactive soak phase. */
    lb_burst_break();
    run_soak_loop();
    teardown_all();
    capture_resource_snap(&g_ctx.snap_post);

    d_gdi  = (int64_t)g_ctx.snap_end.gdi - (int64_t)g_ctx.snap_base.gdi;
    d_user = (int64_t)g_ctx.snap_end.user - (int64_t)g_ctx.snap_base.user;
    d_hdl  = (int64_t)g_ctx.snap_end.handles - (int64_t)g_ctx.snap_base.handles;
    d_vq   = (int64_t)g_ctx.snap_end.vq_kb - (int64_t)g_ctx.snap_base.vq_kb;
    d_pmi  = (int64_t)g_ctx.snap_end.pmi_kb - (int64_t)g_ctx.snap_base.pmi_kb;

    leak_ok = (d_gdi <= SOAK_MAX_GDI_DELTA &&
               d_user <= SOAK_MAX_USER_DELTA &&
               d_hdl <= SOAK_MAX_HANDLE_DELTA &&
               d_vq <= SOAK_MAX_MEM_DELTA_KB &&
               (!g_ctx.snap_end.pmi_ok || d_pmi <= SOAK_MAX_MEM_DELTA_KB)) ? 1u : 0u;

    dwm_ok = (g_ctx.dwm_aero_ok && g_ctx.dwm_drops == 0u) ? 1u : 0u;
    d3d_ok = (g_ctx.d3d_init_ok && g_ctx.d3d_frames > 0u &&
              g_ctx.d3d_lost == 0u && g_ctx.d3d_errs == 0u) ? 1u : 0u;
    if (g_ctx.no_glass)
        glass_ok = 1u;
    else
        glass_ok = (g_ctx.glass_pass > 0u && g_ctx.glass_fail == 0u) ? 1u : 0u;

    {
        ULONGLONG now = GetTickCount64();
        ULONGLONG dt = (now >= g_ctx.start_tick) ? (now - g_ctx.start_tick) : 0ULL;
        elapsed_ms = (dt > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)dt;
    }

    lb_burst_break();
    lb_reset("mem");
    lb_kv_i64("d_gdi", d_gdi);
    lb_kv_i64("d_usr", d_user);
    lb_kv_i64("d_hdl", d_hdl);
    lb_kv_i64("d_vq_kb", d_vq);
    lb_kv_i64("d_pmi_kb", d_pmi);
    lb_kv_u32("post_gdi", g_ctx.snap_post.gdi);
    lb_kv_u32("post_usr", g_ctx.snap_post.user);
    lb_kv_u32("leak_ok", leak_ok);
    lb_emit();

    lb_reset("glass");
    lb_kv_u32("chk", g_ctx.glass_checks);
    lb_kv_u32("pass", g_ctx.glass_pass);
    lb_kv_u32("fail", g_ctx.glass_fail);
    lb_kv_u32("occ", g_ctx.glass_occ);
    lb_kv_i64("min_dr", (int64_t)g_ctx.glass_min_dr);
    lb_kv_i64("min_db", (int64_t)g_ctx.glass_min_db);
    lb_kv_u32("ok", glass_ok);
    lb_emit();

    lb_reset("summary");
    lb_kv_u32("mode_ok", g_ctx.mode_known);
    lb_kv_u32("dwm_ok", dwm_ok);
    lb_kv_u32("glass_ok", glass_ok);
    lb_kv_u32("d3d_ok", d3d_ok);
    lb_kv_u32("thm_ok", (g_ctx.thumb_reg_ok && g_ctx.thumb_errs == 0u) ? 1u : 0u);
    lb_kv_u32("leak_ok", leak_ok);
    lb_kv_u32("frm", g_ctx.d3d_frames);
    lb_kv_u32("str", g_ctx.d3d_stretch_ok);
    lb_kv_u32("rst", g_ctx.d3d_resets);
    lb_kv_u32("ms", elapsed_ms);
    lb_emit();

    stop_watchdog();

    pass = (!g_ctx.rdp && !g_ctx.safe && g_ctx.disp_ok && g_ctx.kmt_ok &&
            d3d_ok && leak_ok) ? 1u : 0u;
    if (g_ctx.require_panel && !g_ctx.mode_known)
        pass = 0u;
    if (!g_ctx.allow_no_aero) {
        if (!dwm_ok || !glass_ok || !g_ctx.thumb_reg_ok || g_ctx.thumb_errs != 0u)
            pass = 0u;
    }

    rc = pass ? SOAK_EXIT_PASS : SOAK_EXIT_FAIL;
    if (g_ctx.io_fail)
        rc = SOAK_EXIT_USAGE_OR_IO;

    lb_reset("end");
    lb_kv_u32("rc", rc);
    lb_kv_u32("bytes", g_ctx.total_bytes);
    lb_kv_u32("complete", 1u);
    lb_emit();

    return g_ctx.io_fail ? SOAK_EXIT_USAGE_OR_IO : rc;
}

void entry(void) {
    ExitProcess(g7soak_run());
}
