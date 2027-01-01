/* SPDX-License-Identifier: MIT
 * Glass7 Windows 7 SP1 x64 WDDM 1.1 Active-Display Diagnostic (G7WDDM.EXE).
 *
 * Freestanding PE32+ AMD64 console diagnostic (zero CRT/UCRT, custom entry,
 * Win7 inbox static imports KERNEL32/USER32/GDI32 only, zero D3D9/DXGI/DWM).
 *
 * Opens the kernel adapter bound to the physical active primary display via
 * D3DKMT, queries KMTQAITYPE_DRIVERVERSION (distinguishing WDDM 1.0, WDDM 1.1
 * prerelease 1102, WDDM 1.1 release 1105, and WDDM 1.2+) and read-only D3DKMT
 * kernel capabilities (including WDDM 1.2 GDI SupportKernelModeCommandBuffer
 * where supported by dxgkrnl.sys), and emits strictly numeric ASCII key=value
 * output under 500 bytes suitable for COM1 capture.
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

#include <windows.h>
#include <stddef.h>
#include <stdint.h>
#include "g7wddm_abi.h"

/* Dynamic function pointer types */
typedef LONG (NTAPI *PFN_RtlGetVersion)(OSVERSIONINFOEXW *);
typedef LONG (NTAPI *PFN_D3DKMTOpenAdapterFromGdiDisplayName)(
    G7_D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME *);
typedef LONG (NTAPI *PFN_D3DKMTOpenAdapterFromHdc)(
    G7_D3DKMT_OPENADAPTERFROMHDC *);
typedef LONG (NTAPI *PFN_D3DKMTQueryAdapterInfo)(
    G7_D3DKMT_QUERYADAPTERINFO *);
typedef LONG (NTAPI *PFN_D3DKMTCloseAdapter)(
    const G7_D3DKMT_CLOSEADAPTER *);

typedef struct {
    /* OS & session */
    uint32_t os_maj;
    uint32_t os_min;
    uint32_t os_bld;
    uint32_t rdp;
    uint32_t safe;

    /* Physical active display */
    uint32_t disp_ok;
    uint32_t disp_flg;
    uint32_t disp_w;
    uint32_t disp_h;
    uint32_t disp_bpp;

    /* D3DKMT open on physical active display */
    uint32_t kmt_api;
    uint32_t open_via;
    uint32_t open_nt;
    uint32_t open_ok;
    int      vidpn_ok;
    uint32_t vidpn;

    /* KMTQAITYPE_DRIVERVERSION (13) */
    uint32_t ver_nt;
    uint32_t wddm_ver;
    uint32_t wddm_10;
    uint32_t wddm_11_pre;
    uint32_t wddm_11;

    /* KMTQAITYPE_WDDM_1_2_CAPS (17): GDI SupportKernelModeCommandBuffer */
    uint32_t c12_nt;
    uint32_t c12_val;
    int32_t  gdi_kmcb; /* 1=set, 0=clear, -1=query unsupported/unattempted */

    /* KMTQAITYPE_VIRTUALADDRESSINFO (12) */
    uint32_t va_nt;
    int32_t  va_sup;   /* 1=set, 0=clear, -1=query unsupported/unattempted */

    /* Supporting read-only D3DKMT adapter queries */
    uint32_t umd_mask; /* bit0=DX9, bit1=DX10, bit2=DX11 */
    uint32_t pci_bdf;  /* 0x00BBDDFF, or 0xFFFFFFFF if unavailable */
    int      seg_ok;
    uint32_t vram_mb;
    int      flip_ok;
    uint32_t flip_hw;
    uint32_t atype;    /* KMTQAITYPE_ADAPTERTYPE (15), or 0xFFFFFFFF if unsup */

    uint32_t wddm_done;
} G7WDDM_REPORT;

/* Large buffers live in static .bss to avoid stack probes (___chkstk_ms). */
typedef struct {
    G7WDDM_REPORT             rep;
    char                      out_buf[512];
    size_t                    out_len;
    int                       out_overflow;
    WCHAR                     primary_dev[32];
    OSVERSIONINFOEXW          os_ver;
    DISPLAY_DEVICEW           disp_dev;
    DEVMODEW                  disp_mode;
    G7_D3DKMT_UMDFILENAMEINFO kmt_umd;
} G7WDDM_CTX;

static G7WDDM_CTX g_ctx;

/* ---- Freestanding memory helpers (volatile defeats memset/memcpy synth) ---- */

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

/* ---- Bounded ASCII key=value output builder (< 500 bytes hard cap) ---- */

static void out_putc(char c) {
    if (g_ctx.out_len >= G7WDDM_MAX_OUT_BYTES) {
        g_ctx.out_overflow = 1;
        return;
    }
    g_ctx.out_buf[g_ctx.out_len++] = c;
}

static void out_puts(const char *s) {
    while (*s) out_putc(*s++);
}

static void out_u32(uint32_t v) {
    char tmp[12];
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
        out_u32((uint32_t)(-(int64_t)v));
    } else {
        out_u32((uint32_t)v);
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
    out_u32(v);
    out_puts("\r\n");
}

static void kv_i32(const char *k, int32_t v) {
    out_puts(k);
    out_putc('=');
    out_i32(v);
    out_puts("\r\n");
}

static void kv_opt_u32(const char *k, int valid, uint32_t v) {
    out_puts(k);
    out_putc('=');
    if (valid) {
        out_u32(v);
    } else {
        out_puts("-1");
    }
    out_puts("\r\n");
}

static void kv_hex(const char *k, uint32_t v) {
    out_puts(k);
    out_putc('=');
    out_hex32(v);
    out_puts("\r\n");
}

static int flush_stdout(void) {
    HANDLE h_out;
    size_t off = 0;

    if (g_ctx.out_overflow || g_ctx.out_len > G7WDDM_MAX_OUT_BYTES) return 0;

    h_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h_out == NULL || h_out == INVALID_HANDLE_VALUE) return 0;

    while (off < g_ctx.out_len) {
        DWORD chunk = (DWORD)(g_ctx.out_len - off);
        DWORD done = 0;
        if (!WriteFile(h_out, g_ctx.out_buf + off, chunk, &done, NULL) || done == 0u)
            return 0;
        off += (size_t)done;
    }
    if (GetFileType(h_out) == FILE_TYPE_DISK) {
        if (!FlushFileBuffers(h_out)) return 0;
    }
    return 1;
}

/* ---- Step 1: OS & Architecture Gate ---- */

static int probe_os(void) {
    HMODULE h_nt;
    PFN_RtlGetVersion p_rtl;
    SYSTEM_INFO si;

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
        g_ctx.rep.os_maj = g_ctx.os_ver.dwMajorVersion;
        g_ctx.rep.os_min = g_ctx.os_ver.dwMinorVersion;
        g_ctx.rep.os_bld = g_ctx.os_ver.dwBuildNumber;
    }

    g_ctx.rep.rdp  = GetSystemMetrics(SM_REMOTESESSION) ? 1u : 0u;
    g_ctx.rep.safe = (uint32_t)GetSystemMetrics(SM_CLEANBOOT);

    zero_bytes(&si, sizeof(si));
    GetNativeSystemInfo(&si);
    if (si.wProcessorArchitecture != PROCESSOR_ARCHITECTURE_AMD64) return 0;
    if (g_ctx.rep.os_maj < 6u) return 0;
    return 1;
}

/* ---- Step 2: Physical Active Display Discovery ---- */

static void probe_physical_display(void) {
    DWORD idx;
    int found = 0;
    int found_primary = 0;
    DWORD best_flags = 0;
    WCHAR best_dev[32];

    zero_bytes(best_dev, sizeof(best_dev));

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
            best_flags = flg;
            for (i = 0; i < 31u && g_ctx.disp_dev.DeviceName[i]; ++i)
                best_dev[i] = g_ctx.disp_dev.DeviceName[i];
            best_dev[i] = 0;
            found = 1;
            found_primary = 1;
            break;
        }
        if (!found) {
            best_flags = flg;
            for (i = 0; i < 31u && g_ctx.disp_dev.DeviceName[i]; ++i)
                best_dev[i] = g_ctx.disp_dev.DeviceName[i];
            best_dev[i] = 0;
            found = 1;
        }
    }

    if (!found || !best_dev[0]) return;

    {
        size_t i;
        for (i = 0; i < 31u && best_dev[i]; ++i)
            g_ctx.primary_dev[i] = best_dev[i];
        g_ctx.primary_dev[i] = 0;
    }
    g_ctx.rep.disp_flg = best_flags;

    zero_bytes(&g_ctx.disp_mode, sizeof(g_ctx.disp_mode));
    g_ctx.disp_mode.dmSize = sizeof(g_ctx.disp_mode);
    if (EnumDisplaySettingsW(g_ctx.primary_dev, ENUM_CURRENT_SETTINGS, &g_ctx.disp_mode)) {
        g_ctx.rep.disp_w   = g_ctx.disp_mode.dmPelsWidth;
        g_ctx.rep.disp_h   = g_ctx.disp_mode.dmPelsHeight;
        g_ctx.rep.disp_bpp = g_ctx.disp_mode.dmBitsPerPel;
        if (found_primary &&
            g_ctx.rep.disp_w > 0u &&
            g_ctx.rep.disp_h > 0u &&
            g_ctx.rep.disp_bpp > 0u) {
            g_ctx.rep.disp_ok = 1u;
        }
    }
}

/* ---- Step 3: Real D3DKMT Adapter Queries on Physical Active Display ---- */

static LONG kmt_query(PFN_D3DKMTQueryAdapterInfo p_query,
                      G7_D3DKMT_HANDLE h_adapter,
                      uint32_t type,
                      void *buf,
                      uint32_t buf_sz) {
    G7_D3DKMT_QUERYADAPTERINFO qa;
    zero_bytes(&qa, sizeof(qa));
    qa.hAdapter = h_adapter;
    qa.Type = type;
    qa.pPrivateDriverData = buf;
    qa.PrivateDriverDataSize = buf_sz;
    return p_query(&qa);
}

static void probe_d3dkmt(void) {
    HMODULE h_gdi;
    PFN_D3DKMTOpenAdapterFromGdiDisplayName p_open_name = NULL;
    PFN_D3DKMTOpenAdapterFromHdc p_open_hdc = NULL;
    PFN_D3DKMTQueryAdapterInfo p_query = NULL;
    PFN_D3DKMTCloseAdapter p_close = NULL;
    G7_D3DKMT_HANDLE h_adapter = 0;
    uint32_t vidpn_id = 0;

    h_gdi = GetModuleHandleW(L"gdi32.dll");
    load_proc(h_gdi, "D3DKMTOpenAdapterFromGdiDisplayName", &p_open_name);
    load_proc(h_gdi, "D3DKMTOpenAdapterFromHdc", &p_open_hdc);
    load_proc(h_gdi, "D3DKMTQueryAdapterInfo", &p_query);
    load_proc(h_gdi, "D3DKMTCloseAdapter", &p_close);

    g_ctx.rep.kmt_api = ((p_open_name || p_open_hdc) && p_query && p_close) ? 1u : 0u;
    if (!g_ctx.rep.kmt_api || !g_ctx.primary_dev[0]) return;

    /* 1. Direct open by exact active GDI display name (avoids virtual-desktop HDC bug) */
    if (p_open_name) {
        G7_D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME oname;
        LONG st;
        size_t i;

        zero_bytes(&oname, sizeof(oname));
        for (i = 0; i < 31u && g_ctx.primary_dev[i]; ++i)
            oname.DeviceName[i] = g_ctx.primary_dev[i];
        st = p_open_name(&oname);
        g_ctx.rep.open_nt = (uint32_t)st;
        if (st >= 0 && oname.hAdapter != 0u) {
            h_adapter = oname.hAdapter;
            vidpn_id = oname.VidPnSourceId;
            g_ctx.rep.open_via = G7WDDM_OPEN_GDINAME;
            g_ctx.rep.open_ok = 1u;
        }
    }

    /* 2. Single-monitor HDC fallback (never pass NULL lpszDevice virtual desktop DC) */
    if (!g_ctx.rep.open_ok && p_open_hdc) {
        HDC hdc = CreateDCW(L"DISPLAY", g_ctx.primary_dev, NULL, NULL);
        if (!hdc)
            hdc = CreateDCW(NULL, g_ctx.primary_dev, NULL, NULL);
        if (hdc) {
            G7_D3DKMT_OPENADAPTERFROMHDC ohdc;
            LONG st;

            zero_bytes(&ohdc, sizeof(ohdc));
            ohdc.hDc = hdc;
            st = p_open_hdc(&ohdc);
            DeleteDC(hdc);
            g_ctx.rep.open_nt = (uint32_t)st;
            if (st >= 0 && ohdc.hAdapter != 0u) {
                h_adapter = ohdc.hAdapter;
                vidpn_id = ohdc.VidPnSourceId;
                g_ctx.rep.open_via = G7WDDM_OPEN_HDC;
                g_ctx.rep.open_ok = 1u;
            }
        }
    }

    if (!g_ctx.rep.open_ok || h_adapter == 0u) return;

    g_ctx.rep.vidpn_ok = 1;
    g_ctx.rep.vidpn = vidpn_id;

    /* A. KMTQAITYPE_DRIVERVERSION (13): WDDM 1.0 (1000) vs 1.1 prerelease (1102) vs 1.1 (1105+) */
    {
        uint32_t drv_ver = 0;
        LONG st = kmt_query(p_query, h_adapter, G7_KMTQAITYPE_DRIVERVERSION,
                            &drv_ver, (uint32_t)sizeof(drv_ver));
        g_ctx.rep.ver_nt = (uint32_t)st;
        if (st >= 0) {
            g_ctx.rep.wddm_ver    = drv_ver;
            g_ctx.rep.wddm_10     = (drv_ver == G7_WDDM_1_0) ? 1u : 0u;
            g_ctx.rep.wddm_11_pre = (drv_ver >= G7_WDDM_1_1_PRERELEASE &&
                                     drv_ver < G7_WDDM_1_1) ? 1u : 0u;
            g_ctx.rep.wddm_11     = (drv_ver >= G7_WDDM_1_1) ? 1u : 0u;
        }
    }

    /* B. KMTQAITYPE_WDDM_1_2_CAPS (17): direct SupportKernelModeCommandBuffer bit where supported */
    {
        G7_D3DKMT_WDDM_1_2_CAPS caps12;
        LONG st;
        zero_bytes(&caps12, sizeof(caps12));
        st = kmt_query(p_query, h_adapter, G7_KMTQAITYPE_WDDM_1_2_CAPS,
                       &caps12, (uint32_t)sizeof(caps12));
        g_ctx.rep.c12_nt = (uint32_t)st;
        if (st >= 0) {
            g_ctx.rep.c12_val  = caps12.Value;
            g_ctx.rep.gdi_kmcb = (caps12.Value & G7_C12_SUPPORT_KM_CMD_BUF) ? 1 : 0;
        }
    }

    /* C. KMTQAITYPE_VIRTUALADDRESSINFO (12): Win7 kernel VA cap */
    {
        G7_D3DKMT_VIRTUALADDRESSINFO va;
        LONG st;
        zero_bytes(&va, sizeof(va));
        st = kmt_query(p_query, h_adapter, G7_KMTQAITYPE_VIRTUALADDRESSINFO,
                       &va, (uint32_t)sizeof(va));
        g_ctx.rep.va_nt = (uint32_t)st;
        if (st >= 0) {
            g_ctx.rep.va_sup = (va.VirtualAddressFlags & G7_VA_SUPPORTED) ? 1 : 0;
        }
    }

    /* D. KMTQAITYPE_UMDRIVERNAME (1): DX9/DX10/DX11 UMD presence bitmask (never emit strings) */
    {
        uint32_t v;
        for (v = G7_KMTUMDVERSION_DX9; v <= G7_KMTUMDVERSION_DX11; ++v) {
            LONG st;
            zero_bytes(&g_ctx.kmt_umd, sizeof(g_ctx.kmt_umd));
            g_ctx.kmt_umd.Version = v;
            st = kmt_query(p_query, h_adapter, G7_KMTQAITYPE_UMDRIVERNAME,
                           &g_ctx.kmt_umd, (uint32_t)sizeof(g_ctx.kmt_umd));
            if (st >= 0 && g_ctx.kmt_umd.UmdFileName[0] != 0)
                g_ctx.rep.umd_mask |= (1u << v);
        }
        zero_bytes(&g_ctx.kmt_umd, sizeof(g_ctx.kmt_umd));
    }

    /* E. KMTQAITYPE_ADAPTERADDRESS (6): physical PCI Bus:Device.Function */
    {
        G7_D3DKMT_ADAPTERADDRESS addr;
        LONG st;
        zero_bytes(&addr, sizeof(addr));
        st = kmt_query(p_query, h_adapter, G7_KMTQAITYPE_ADAPTERADDRESS,
                       &addr, (uint32_t)sizeof(addr));
        if (st >= 0) {
            g_ctx.rep.pci_bdf = ((addr.BusNumber & 0xFFu) << 16) |
                                ((addr.DeviceNumber & 0xFFu) << 8) |
                                (addr.FunctionNumber & 0xFFu);
        }
    }

    /* F. KMTQAITYPE_GETSEGMENTSIZE (3): dedicated VRAM MiB */
    {
        G7_D3DKMT_SEGMENTSIZEINFO seg;
        LONG st;
        zero_bytes(&seg, sizeof(seg));
        st = kmt_query(p_query, h_adapter, G7_KMTQAITYPE_GETSEGMENTSIZE,
                       &seg, (uint32_t)sizeof(seg));
        if (st >= 0) {
            uint64_t mb = seg.DedicatedVideoMemorySize >> 20;
            g_ctx.rep.seg_ok = 1;
            g_ctx.rep.vram_mb = (mb > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)mb;
        }
    }

    /* G. KMTQAITYPE_FLIPQUEUEINFO (5): hardware flip queue length */
    {
        G7_D3DKMT_FLIPQUEUEINFO fq;
        LONG st;
        zero_bytes(&fq, sizeof(fq));
        st = kmt_query(p_query, h_adapter, G7_KMTQAITYPE_FLIPQUEUEINFO,
                       &fq, (uint32_t)sizeof(fq));
        if (st >= 0) {
            g_ctx.rep.flip_ok = 1;
            g_ctx.rep.flip_hw = fq.MaxHardwareFlipQueueLength;
        }
    }

    /* H. KMTQAITYPE_ADAPTERTYPE (15): render/display/software flags where supported */
    {
        G7_D3DKMT_ADAPTERTYPE at;
        LONG st;
        zero_bytes(&at, sizeof(at));
        st = kmt_query(p_query, h_adapter, G7_KMTQAITYPE_ADAPTERTYPE,
                       &at, (uint32_t)sizeof(at));
        if (st >= 0) {
            g_ctx.rep.atype = at.Value;
        }
    }

    {
        G7_D3DKMT_CLOSEADAPTER ca;
        ca.hAdapter = h_adapter;
        p_close(&ca);
    }
}

static void init_report_defaults(void) {
    G7WDDM_REPORT *r = &g_ctx.rep;
    r->open_nt  = G7_NT_UNATTEMPTED;
    r->ver_nt   = G7_NT_UNATTEMPTED;
    r->c12_nt   = G7_NT_UNATTEMPTED;
    r->gdi_kmcb = -1;
    r->va_nt    = G7_NT_UNATTEMPTED;
    r->va_sup   = -1;
    r->pci_bdf  = G7_NT_UNATTEMPTED;
    r->atype    = G7_NT_UNATTEMPTED;
}

static void format_report(void) {
    const G7WDDM_REPORT *r = &g_ctx.rep;

    kv_u32("os_maj", r->os_maj);
    kv_u32("os_min", r->os_min);
    kv_u32("os_bld", r->os_bld);
    kv_u32("rdp", r->rdp);
    kv_u32("safe", r->safe);
    kv_u32("disp_ok", r->disp_ok);
    kv_hex("disp_flg", r->disp_flg);
    kv_u32("disp_w", r->disp_w);
    kv_u32("disp_h", r->disp_h);
    kv_u32("disp_bpp", r->disp_bpp);
    kv_u32("kmt_api", r->kmt_api);
    kv_u32("open_via", r->open_via);
    kv_hex("open_nt", r->open_nt);
    kv_u32("open_ok", r->open_ok);
    kv_opt_u32("vidpn", r->vidpn_ok, r->vidpn);
    kv_hex("ver_nt", r->ver_nt);
    kv_u32("wddm_ver", r->wddm_ver);
    kv_u32("wddm_10", r->wddm_10);
    kv_u32("wddm_11_pre", r->wddm_11_pre);
    kv_u32("wddm_11", r->wddm_11);
    kv_hex("c12_nt", r->c12_nt);
    kv_hex("c12_val", r->c12_val);
    kv_i32("gdi_kmcb", r->gdi_kmcb);
    kv_hex("va_nt", r->va_nt);
    kv_i32("va_sup", r->va_sup);
    kv_u32("umd_mask", r->umd_mask);
    kv_hex("pci_bdf", r->pci_bdf);
    kv_opt_u32("vram_mb", r->seg_ok, r->vram_mb);
    kv_opt_u32("flip_hw", r->flip_ok, r->flip_hw);
    kv_hex("atype", r->atype);
    kv_u32("wddm_done", r->wddm_done);
}

static UINT g7wddm_run(void) {
    int os_ok;

    zero_bytes(&g_ctx, sizeof(g_ctx));
    init_report_defaults();

    os_ok = probe_os();
    if (os_ok) {
        probe_physical_display();
        probe_d3dkmt();
    }

    g_ctx.rep.wddm_done = 1u;
    format_report();

    if (!flush_stdout()) return G7WDDM_EXIT_IO_FAIL;
    if (!os_ok) return G7WDDM_EXIT_UNSUP_OS;

    if (g_ctx.rep.disp_ok &&
        !g_ctx.rep.rdp &&
        !g_ctx.rep.safe &&
        g_ctx.rep.open_ok &&
        g_ctx.rep.wddm_11) {
        return G7WDDM_EXIT_WDDM_1_1;
    }
    return G7WDDM_EXIT_NOT_WDDM_1_1;
}

void entry(void) {
    ExitProcess(g7wddm_run());
}
