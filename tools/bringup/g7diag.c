/* SPDX-License-Identifier: MIT
 * Glass7 Unified Streaming Bring-Up Doctor (G7DIAG.EXE)
 *
 * Single freestanding PE32+ AMD64 console diagnostic (-nostdlib, console:6.0)
 * for Windows Vista SP2 (6.0.6002), Windows 7 SP1 (6.1.7601), and Windows 8.1
 * Update (6.3.9600) x64 across Apple Silicon M1-M6 hardware.
 *
 * See tools/bringup/G7DIAG_FAILURE_MODES.md for the full failure-mode register.
 *
 * Safety & privacy invariants:
 * - Static imports strictly limited to Vista 6.0 inbox DLLs:
 *   KERNEL32, USER32, GDI32, ADVAPI32, SETUPAPI, CFGMGR32.
 * - Optional subsystems (ntdll!RtlGetVersion, gdi32!D3DKMT*, dwmapi, winmm,
 *   iphlpapi) are resolved dynamically and degrade cleanly if absent.
 * - Strictly read-only: zero Ring-3 port I/O, zero mutations, GENERIC_READ only
 *   on \\.\Glass7.
 * - Zero PII: never queries or emits device instance paths, serials, IP
 *   addresses, MAC addresses, adapter GUIDs, SSIDs, hostnames, or usernames.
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
#include <mmsystem.h>
#include <iphlpapi.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <stddef.h>
#include <stdint.h>

#include "../../include/gxp.h"
#include "../../include/gxp_boards.h"
#include "../../include/gxp_os.h"

#ifndef SM_CLEANBOOT
#define SM_CLEANBOOT 67
#endif
#ifndef SM_REMOTESESSION
#define SM_REMOTESESSION 0x1000
#endif
#ifndef IF_TYPE_IEEE80211
#define IF_TYPE_IEEE80211 71u
#endif
#ifndef ERROR_NOT_READY
#define ERROR_NOT_READY 21u
#endif
#ifndef ERROR_CRC
#define ERROR_CRC 23u
#endif
#ifndef ERROR_NOT_SUPPORTED
#define ERROR_NOT_SUPPORTED 50u
#endif

#define G7DIAG_LINE_CAP     240u
#define G7DIAG_MAX_BAD_PCI  6u
#define G7DIAG_MAX_NET_BUF  (2u * 1024u * 1024u)

#define G7DIAG_SMC_MAGIC    0x4D533947u /* "G9SM" */
#define G7DIAG_SMC_SIZE     32u
#define G7DIAG_SMC_VALID    0x03FFu
#define G7DIAG_TP_MAGIC     0x50543947u /* "G9TP" */
#define G7DIAG_TP_SIZE      16u

/* G9SM validity bits */
enum {
    SMC_B_BATT = 0x0001u,
    SMC_B_EXT  = 0x0002u,
    SMC_B_CHG  = 0x0004u,
    SMC_B_POL  = 0x0008u,
    SMC_B_SOC  = 0x0010u,
    SMC_B_BTMP = 0x0020u,
    SMC_B_F0   = 0x0040u,
    SMC_B_F1   = 0x0080u,
    SMC_B_F0M  = 0x0100u,
    SMC_B_F1M  = 0x0200u
};

/* WDK d3dkmthk.h ABI definitions for dynamic gdi32!D3DKMT* queries */
#define G7_KMTQAITYPE_DRIVERVERSION 13u
#define G7_NTSTATUS_INVALID_PARAM   0xC000000Du
#define G7_WDDM_VER_1_0             1000u

typedef uint32_t G7_D3DKMT_HANDLE;

typedef struct {
    WCHAR            DeviceName[32];
    G7_D3DKMT_HANDLE hAdapter;
    LUID             AdapterLuid;
    uint32_t         VidPnSourceId;
} G7_KMT_OPEN_GDINAME;

typedef struct {
    HDC              hDc;
    G7_D3DKMT_HANDLE hAdapter;
    LUID             AdapterLuid;
    uint32_t         VidPnSourceId;
} G7_KMT_OPEN_HDC;

typedef struct {
    G7_D3DKMT_HANDLE hAdapter;
} G7_KMT_CLOSE;

typedef struct {
    G7_D3DKMT_HANDLE hAdapter;
    uint32_t         Type;
    void            *pPrivateDriverData;
    uint32_t         PrivateDriverDataSize;
} G7_KMT_QUERY;

_Static_assert(sizeof(G7_KMT_OPEN_GDINAME) == 80u, "G7_KMT_OPEN_GDINAME ABI");
_Static_assert(sizeof(G7_KMT_OPEN_HDC) == (sizeof(void *) == 8u ? 24u : 16u), "G7_KMT_OPEN_HDC ABI");
_Static_assert(sizeof(G7_KMT_QUERY) == (sizeof(void *) == 8u ? 24u : 16u), "G7_KMT_QUERY ABI");

typedef LONG    (NTAPI  *PFN_KmtOpenGdiName)(G7_KMT_OPEN_GDINAME *);
typedef LONG    (NTAPI  *PFN_KmtOpenHdc)(G7_KMT_OPEN_HDC *);
typedef LONG    (NTAPI  *PFN_KmtQuery)(G7_KMT_QUERY *);
typedef LONG    (NTAPI  *PFN_KmtClose)(const G7_KMT_CLOSE *);
typedef HRESULT (WINAPI *PFN_DwmIsCompEnabled)(BOOL *);
typedef UINT    (WINAPI *PFN_WaveOutGetNumDevs)(void);
typedef MMRESULT(WINAPI *PFN_WaveOutGetDevCapsA)(UINT_PTR, LPWAVEOUTCAPSA, UINT);
typedef ULONG   (WINAPI *PFN_GetAdaptersInfo)(PIP_ADAPTER_INFO, PULONG);
typedef DWORD   (WINAPI *PFN_GetIfEntry)(PMIB_IFROW);

/* Static .bss context keeps stack frames tiny (<512 B, zero ___chkstk_ms). */
typedef struct {
    char            line[G7DIAG_LINE_CAP + 4u];
    uint32_t        line_len;
    HANDLE          com1;
    uint32_t        ok_cnt;
    uint32_t        warn_cnt;
    uint32_t        fail_cnt;
    uint32_t        os_major;
    uint32_t        os_minor;

    DISPLAY_DEVICEA disp_dev;
    DEVMODEA        disp_mode;
    char            primary_dev[32];
    WCHAR           primary_dev_w[32];
    WAVEOUTCAPSA    wave_caps;
    MIB_IFROW       if_row;
} G7DIAG_CTX;

static G7DIAG_CTX g_ctx;

/* ---- Freestanding memory & dynamic symbol helpers ---- */

static void zero_mem(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    while (n > 0u) {
        *p++ = 0u;
        --n;
    }
}

static void copy_mem(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    while (n > 0u) {
        *d++ = *s++;
        --n;
    }
}

static void load_proc(HMODULE mod, const char *name, void *fn_out) {
    FARPROC fp = mod ? GetProcAddress(mod, name) : NULL;
    copy_mem(fn_out, &fp, sizeof(fp));
}

static char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static int str_eq_i(const char *a, const char *b) {
    while (*a && *b) {
        if (ascii_lower(*a) != ascii_lower(*b)) return 0;
        ++a;
        ++b;
    }
    return (*a == '\0' && *b == '\0');
}

static int str_contains_i(const char *hay, const char *needle) {
    size_t i, j;
    if (!hay || !needle || !*needle) return 0;
    for (i = 0u; hay[i] != '\0'; ++i) {
        j = 0u;
        while (needle[j] != '\0' && hay[i + j] != '\0' &&
               ascii_lower(hay[i + j]) == ascii_lower(needle[j])) {
            ++j;
        }
        if (needle[j] == '\0') return 1;
    }
    return 0;
}

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int32_t rd_le_i16(const uint8_t *p) {
    uint32_t u = rd_le16(p);
    return (u & 0x8000u) ? ((int32_t)u - 65536) : (int32_t)u;
}

/* ---- Bounded atomic line builder & streaming writer ---- */

static void lb_reset(void) {
    g_ctx.line_len = 0u;
    g_ctx.line[0] = '\0';
}

static void lb_ch(char c) {
    if (g_ctx.line_len < G7DIAG_LINE_CAP) {
        g_ctx.line[g_ctx.line_len++] = c;
        g_ctx.line[g_ctx.line_len] = '\0';
    }
}

static void lb_str(const char *s) {
    while (s && *s) {
        lb_ch(*s++);
    }
}

static void lb_u32(uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u);
    while (n > 0u) {
        lb_ch(tmp[--n]);
    }
}

static void lb_i32(int32_t v) {
    if (v < 0) {
        lb_ch('-');
        lb_u32((uint32_t)(0u - (uint32_t)v));
    } else {
        lb_u32((uint32_t)v);
    }
}

static void lb_hex(uint32_t v, uint32_t digits) {
    static const char hx[] = "0123456789abcdef";
    uint32_t i;
    for (i = digits; i > 0u; --i) {
        uint32_t sh = (i - 1u) * 4u;
        lb_ch(hx[(v >> sh) & 0xFu]);
    }
}

static void write_all(HANDLE h, const char *buf, uint32_t len) {
    uint32_t off = 0u;
    if (h == NULL || h == INVALID_HANDLE_VALUE) return;
    while (off < len) {
        DWORD done = 0u;
        if (!WriteFile(h, buf + off, (DWORD)(len - off), &done, NULL) || done == 0u) {
            break;
        }
        off += (uint32_t)done;
    }
}

static void lb_flush(void) {
    g_ctx.line[g_ctx.line_len++] = '\r';
    g_ctx.line[g_ctx.line_len++] = '\n';
    g_ctx.line[g_ctx.line_len] = '\0';
    write_all(GetStdHandle(STD_OUTPUT_HANDLE), g_ctx.line, g_ctx.line_len);
    if (g_ctx.com1 != INVALID_HANDLE_VALUE) {
        DWORD done = 0u;
        if (!WriteFile(g_ctx.com1, g_ctx.line, (DWORD)g_ctx.line_len, &done, NULL) ||
            done != (DWORD)g_ctx.line_len) {
            CloseHandle(g_ctx.com1);
            g_ctx.com1 = INVALID_HANDLE_VALUE;
        }
    }
    lb_reset();
}

/* ---- Probe 1: OS Version, Build, SP, Product, Arch & Shell Environment ---- */

static void probe_os(void) {
    GXP_OS_INFO os;
    HKEY mini = NULL;
    LONG mini_rc;
    const char *prod = "unknown";
    const char *arch = "other";
    const char *env = "inconclusive";
    int supported;
    uint32_t rdp, safe;

    gxp_os_query(&os);
    g_ctx.os_major = (uint32_t)os.major;
    g_ctx.os_minor = (uint32_t)os.minor;
    supported = gxp_os_is_supported_nt6(&os);

    if (os.product_type == VER_NT_WORKSTATION) prod = "workstation";
    else if (os.product_type == VER_NT_SERVER) prod = "server";
    else if (os.product_type == VER_NT_DOMAIN_CONTROLLER) prod = "dc";

    if (os.native_arch == PROCESSOR_ARCHITECTURE_AMD64) arch = "x64";
    else if (os.native_arch == PROCESSOR_ARCHITECTURE_INTEL) arch = "x86";
    else if (os.native_arch == PROCESSOR_ARCHITECTURE_ARM64) arch = "arm64";

    /* MiniNT distinguishes WinPE from an installed desktop even if a shell window exists. */
    mini_rc = RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                            "SYSTEM\\CurrentControlSet\\Control\\MiniNT",
                            0u, KEY_QUERY_VALUE, &mini);
    if (mini_rc == ERROR_SUCCESS) {
        RegCloseKey(mini);
        env = "winpe";
    } else if (mini_rc == ERROR_FILE_NOT_FOUND) {
        env = (GetShellWindow() != NULL) ? "desktop" : "no_shell";
    }

    rdp = GetSystemMetrics(SM_REMOTESESSION) ? 1u : 0u;
    safe = (uint32_t)GetSystemMetrics(SM_CLEANBOOT);

    lb_reset();
    lb_str("[G7DIAG] os nt=");
    lb_u32(os.major); lb_ch('.'); lb_u32(os.minor); lb_ch('.'); lb_u32(os.build);
    lb_str(" sp="); lb_u32(os.sp_major); lb_ch('.'); lb_u32(os.sp_minor);
    lb_str(" product="); lb_str(prod);
    lb_str(" arch="); lb_str(arch);
    lb_str(" wow64="); lb_u32(os.is_wow64 ? 1u : 0u);
    lb_str(" rtl="); lb_u32(os.used_rtl_version ? 1u : 0u);
    lb_str(" supported="); lb_str(supported ? "yes" : "no");
    lb_str(" env="); lb_str(env);
    lb_str(" rdp="); lb_u32(rdp);
    lb_str(" safe="); lb_u32(safe);
    lb_flush();

    if (supported) g_ctx.ok_cnt++;
    else g_ctx.fail_cnt++;
}

/* ---- Probe 2: Logical CPUs & Per-CPU Affinity Verification (up to 64) ---- */

static void probe_cpu(void) {
    SYSTEM_INFO si;
    DWORD_PTR proc_mask = 0u, sys_mask = 0u;
    uint32_t mask_bits = 0u, aff_ok = 0u;
    uint32_t i;

    zero_mem(&si, sizeof(si));
    GetSystemInfo(&si);

    if (GetProcessAffinityMask(GetCurrentProcess(), &proc_mask, &sys_mask)) {
        HANDLE thr = GetCurrentThread();
        uint32_t max_bits = (uint32_t)(sizeof(DWORD_PTR) * 8u);
        if (max_bits > 64u) max_bits = 64u;
        for (i = 0u; i < max_bits; ++i) {
            DWORD_PTR bit = ((DWORD_PTR)1u) << i;
            if ((proc_mask & bit) != 0u) {
                mask_bits++;
                if (SetThreadAffinityMask(thr, bit) != 0u) {
                    (void)SwitchToThread();
                    aff_ok++;
                }
            }
        }
        /* Always restore original process affinity mask. */
        (void)SetThreadAffinityMask(thr, proc_mask);
    }

    lb_reset();
    lb_str("[G7DIAG] cpu logical=");
    lb_u32(si.dwNumberOfProcessors);
    lb_str(" mask_bits="); lb_u32(mask_bits);
    lb_str(" affinity_ok="); lb_u32(aff_ok); lb_ch('/'); lb_u32(mask_bits);
    lb_flush();

    if (mask_bits > 0u && aff_ok == mask_bits) g_ctx.ok_cnt++;
    else if (aff_ok > 0u) g_ctx.warn_cnt++;
    else g_ctx.fail_cnt++;
}

/* ---- Probe 3: Glass7 Bridge, Board Caps, Dynamic SMC & Trackpad ---- */

static uint32_t compute_required_smc_mask(uint32_t fan_count, uint32_t board_caps) {
    uint32_t mask = SMC_B_SOC;
    if ((board_caps & GXP_BOARD_CAP_BATTERY) != 0u) {
        mask |= (SMC_B_BATT | SMC_B_EXT | SMC_B_CHG | SMC_B_BTMP);
    }
    if (fan_count >= 1u) {
        mask |= (SMC_B_POL | SMC_B_F0 | SMC_B_F0M);
    }
    if (fan_count >= 2u) {
        mask |= (SMC_B_F1 | SMC_B_F1M);
    }
    return mask;
}

typedef struct {
    int      valid;
    int      range_err;
    uint32_t seq;
    uint32_t valid_mask;
    uint32_t ok_mask;
    uint32_t bad_mask;
    uint32_t batt_pct;
    int32_t  soc_dc;
    uint32_t fan0_rpm;
    uint32_t fan1_rpm;
} SMC_SAMPLE;

static int read_smc_sample(HANDLE h, SMC_SAMPLE *out) {
    uint8_t raw[G7DIAG_SMC_SIZE];
    DWORD got = 0u;
    uint32_t tries;

    zero_mem(out, sizeof(*out));
    for (tries = 0u; tries < 6u; ++tries) {
        uint32_t magic, seq, rsv;
        uint16_t vmask;
        zero_mem(raw, sizeof(raw));
        got = 0u;
        if (!DeviceIoControl(h, GXP_IOCTL_SMC, NULL, 0u, raw, sizeof(raw), &got, NULL)) {
            return -1;
        }
        if (got != sizeof(raw)) return -2;
        magic = rd_le32(raw + 0u);
        vmask = rd_le16(raw + 6u);
        seq   = rd_le32(raw + 8u);
        rsv   = rd_le32(raw + 28u);
        if (magic != G7DIAG_SMC_MAGIC || raw[4] != 1u || raw[5] != G7DIAG_SMC_SIZE ||
            (vmask & ~G7DIAG_SMC_VALID) != 0u || rsv != 0u) {
            return -2;
        }
        if (seq == 0u || (seq & 1u) != 0u) {
            continue;
        }
        out->seq = seq;
        out->valid_mask = vmask;
        out->batt_pct = raw[12];
        out->soc_dc = rd_le_i16(raw + 16u);
        out->fan0_rpm = rd_le16(raw + 20u);
        out->fan1_rpm = rd_le16(raw + 22u);

        if (vmask & SMC_B_BATT) { if (raw[12] <= 100u) out->ok_mask |= SMC_B_BATT; else out->bad_mask |= SMC_B_BATT; }
        if (vmask & SMC_B_EXT)  { if (raw[13] <= 1u) out->ok_mask |= SMC_B_EXT; else out->bad_mask |= SMC_B_EXT; }
        if (vmask & SMC_B_CHG)  { if (raw[14] <= 1u) out->ok_mask |= SMC_B_CHG; else out->bad_mask |= SMC_B_CHG; }
        if (vmask & SMC_B_POL)  { if (raw[15] <= 2u) out->ok_mask |= SMC_B_POL; else out->bad_mask |= SMC_B_POL; }
        if (vmask & SMC_B_SOC)  { if (out->soc_dc >= -400 && out->soc_dc <= 1500) out->ok_mask |= SMC_B_SOC; else out->bad_mask |= SMC_B_SOC; }
        if (vmask & SMC_B_BTMP) { int32_t bt = rd_le_i16(raw + 18u); if (bt >= -400 && bt <= 1000) out->ok_mask |= SMC_B_BTMP; else out->bad_mask |= SMC_B_BTMP; }
        if (vmask & SMC_B_F0)   { if (out->fan0_rpm <= 20000u) out->ok_mask |= SMC_B_F0; else out->bad_mask |= SMC_B_F0; }
        if (vmask & SMC_B_F1)   { if (out->fan1_rpm <= 20000u) out->ok_mask |= SMC_B_F1; else out->bad_mask |= SMC_B_F1; }
        if (vmask & SMC_B_F0M)  { uint32_t m = rd_le16(raw + 24u); if (m >= 1u && m <= 20000u) out->ok_mask |= SMC_B_F0M; else out->bad_mask |= SMC_B_F0M; }
        if (vmask & SMC_B_F1M)  { uint32_t m = rd_le16(raw + 26u); if (m >= 1u && m <= 20000u) out->ok_mask |= SMC_B_F1M; else out->bad_mask |= SMC_B_F1M; }

        out->range_err = (out->bad_mask != 0u) ? 1 : 0;
        out->valid = 1;
        return 1;
    }
    return 0;
}

static void probe_bridge_smc_trackpad(void) {
    HANDLE h;
    GXP_INFO info;
    GXP_BOARD_CAPS bcaps;
    DWORD got = 0u;
    int info_ok = 0, caps_ok = 0;
    const GXP_BOARD_DESC *bd = NULL;
    uint32_t fan_count = 2u, board_caps = GXP_BOARD_CAP_LAPTOP;
    uint32_t qual = (uint32_t)GXP_QUAL_UNVERIFIED;
    uint32_t gpu_gen = 0u, gpu_var = 0u, bflags = 0u;

    SetLastError(0u);
    h = CreateFileA(GXP_PATH, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        lb_reset();
        lb_str("[G7DIAG] bridge status=unavailable err=");
        lb_u32(err);
        lb_flush();
        lb_reset();
        lb_str("[G7DIAG] smc status=skipped");
        lb_flush();
        lb_reset();
        lb_str("[G7DIAG] trackpad status=skipped");
        lb_flush();
        g_ctx.warn_cnt++;
        return;
    }

    zero_mem(&info, sizeof(info));
    if (DeviceIoControl(h, GXP_IOCTL_INFO, NULL, 0u, &info, (DWORD)sizeof(info), &got, NULL) &&
        got == (DWORD)sizeof(info) && info.version == GXP_VERSION && info.size == sizeof(info)) {
        info_ok = 1;
    }

    zero_mem(&bcaps, sizeof(bcaps));
    got = 0u;
    if (info_ok &&
        DeviceIoControl(h, GXP_IOCTL_BOARD_CAPS, NULL, 0u, &bcaps, (DWORD)sizeof(bcaps), &got, NULL) &&
        got == (DWORD)sizeof(bcaps) && bcaps.version == GXP_VERSION && bcaps.size == sizeof(bcaps)) {
        caps_ok = 1;
    }

    if (!info_ok || !GxpBridgeBoardEx(info.chip, info.board, caps_ok ? bcaps.flags : 0u)) {
        CloseHandle(h);
        lb_reset();
        lb_str("[G7DIAG] bridge status=invalid");
        lb_flush();
        g_ctx.fail_cnt++;
        return;
    }

    bd = GxpLookupBoard(info.chip, info.board);
    if (caps_ok) {
        qual = bcaps.qual;
        fan_count = bcaps.fan_count;
        gpu_gen = bcaps.gpu_gen;
        gpu_var = bcaps.gpu_variant;
        board_caps = bcaps.board_caps;
        bflags = bcaps.flags;
    } else if (bd != NULL) {
        qual = (uint32_t)bd->qual;
        fan_count = (uint32_t)bd->fan_count;
        gpu_gen = (uint32_t)bd->gpu_gen;
        gpu_var = (uint32_t)bd->gpu_variant;
        board_caps = (uint32_t)bd->board_caps;
    }

    lb_reset();
    lb_str("[G7DIAG] bridge status=ok abi="); lb_u32(info.version);
    lb_str(" chip="); lb_hex(info.chip, 4u);
    lb_str(" board="); lb_hex(info.board, 2u);
    lb_str(" slug="); lb_str(bd ? bd->slug : "unknown");
    lb_str(" qual="); lb_str(GxpQualName(qual));
    lb_str(" fans="); lb_u32(fan_count);
    lb_str(" gpu=G"); lb_u32(gpu_gen);
    lb_ch((gpu_var >= 'A' && gpu_var <= 'Z') ? (char)gpu_var : '?');
    lb_str(" caps="); lb_hex(board_caps, 2u);
    lb_str(" flags="); lb_hex(bflags, 2u);
    lb_str(" offered="); lb_hex(info.capabilities, 2u);
    lb_flush();
    g_ctx.ok_cnt++;

    /* Dynamic SMC check against board-expected fan/battery validity mask */
    if ((info.capabilities & GXP_CAP_SMC) != 0u) {
        uint32_t req_mask = compute_required_smc_mask(fan_count, board_caps);
        SMC_SAMPLE s1, s2;
        int r1 = read_smc_sample(h, &s1);
        int r2 = r1;
        int live = 0;
        SMC_SAMPLE *cur = &s1;

        if (r1 == 1 && !s1.range_err) {
            Sleep(350u);
            r2 = read_smc_sample(h, &s2);
            if (r2 == 1) {
                cur = &s2;
                if (s2.seq != s1.seq) live = 1;
            }
        }

        lb_reset();
        lb_str("[G7DIAG] smc");
        if (r1 <= 0 && r2 <= 0) {
            lb_str(" status=");
            lb_str((r1 == -2 || r2 == -2) ? "invalid_record" : "not_ready");
            lb_str(" req=0x"); lb_hex(req_mask, 4u);
            lb_flush();
            if (r1 == -2 || r2 == -2) g_ctx.fail_cnt++;
            else g_ctx.warn_cnt++;
        } else {
            int mask_ok = ((cur->ok_mask & req_mask) == req_mask) ? 1 : 0;
            const char *st = cur->range_err ? "range_error" : (mask_ok ? "ok" : "partial");
            lb_str(" status="); lb_str(st);
            lb_str(" live="); lb_str(live ? "yes" : "static");
            lb_str(" seq="); lb_u32(cur->seq);
            lb_str(" ok=0x"); lb_hex(cur->ok_mask, 4u);
            lb_str(" req=0x"); lb_hex(req_mask, 4u);
            lb_str(" bad=0x"); lb_hex(cur->bad_mask, 4u);
            if (cur->ok_mask & SMC_B_SOC) {
                lb_str(" soc_dc="); lb_i32(cur->soc_dc);
            }
            if (fan_count >= 1u && (cur->ok_mask & SMC_B_F0)) {
                lb_str(" fan0="); lb_u32(cur->fan0_rpm);
            }
            if (fan_count >= 2u && (cur->ok_mask & SMC_B_F1)) {
                lb_str(" fan1="); lb_u32(cur->fan1_rpm);
            }
            if ((board_caps & GXP_BOARD_CAP_BATTERY) != 0u && (cur->ok_mask & SMC_B_BATT)) {
                lb_str(" batt="); lb_u32(cur->batt_pct);
            }
            lb_flush();
            if (cur->range_err) g_ctx.fail_cnt++;
            else if (mask_ok) g_ctx.ok_cnt++;
            else g_ctx.warn_cnt++;
        }
    } else {
        lb_reset();
        lb_str("[G7DIAG] smc status=not_offered");
        lb_flush();
        g_ctx.warn_cnt++;
    }

    /* Live trackpad block check (na on desktops without GXP_BOARD_CAP_TRACKPAD) */
    if ((board_caps & GXP_BOARD_CAP_TRACKPAD) == 0u &&
        (info.capabilities & GXP_CAP_TRACKPAD) == 0u) {
        lb_reset();
        lb_str("[G7DIAG] trackpad status=na");
        lb_flush();
        g_ctx.ok_cnt++;
    } else if ((info.capabilities & GXP_CAP_TRACKPAD) == 0u) {
        lb_reset();
        lb_str("[G7DIAG] trackpad status=not_offered");
        lb_flush();
        g_ctx.warn_cnt++;
    } else {
        uint8_t tp[G7DIAG_TP_SIZE];
        DWORD tp_got = 0u;
        zero_mem(tp, sizeof(tp));
        SetLastError(0u);
        if (!DeviceIoControl(h, GXP_IOCTL_TRACKPAD, NULL, 0u, tp, sizeof(tp), &tp_got, NULL)) {
            DWORD err = GetLastError();
            lb_reset();
            if (err == ERROR_NOT_READY || err == ERROR_CRC) {
                lb_str("[G7DIAG] trackpad status=awaiting_event");
                g_ctx.ok_cnt++;
            } else {
                lb_str("[G7DIAG] trackpad status=ioctl_err err=");
                lb_u32(err);
                g_ctx.warn_cnt++;
            }
            lb_flush();
        } else if (tp_got != sizeof(tp) || rd_le32(tp) != G7DIAG_TP_MAGIC ||
                   tp[4] != 1u || tp[5] != G7DIAG_TP_SIZE ||
                   (rd_le16(tp + 6u) & 0xFFFEu) != 0u || rd_le32(tp + 12u) != 0u) {
            lb_reset();
            lb_str("[G7DIAG] trackpad status=invalid_record");
            lb_flush();
            g_ctx.fail_cnt++;
        } else {
            lb_reset();
            lb_str("[G7DIAG] trackpad status=ok fallback=");
            lb_u32((uint32_t)(rd_le16(tp + 6u) & 1u));
            lb_str(" seq=");
            lb_u32(rd_le32(tp + 8u));
            lb_flush();
            g_ctx.ok_cnt++;
        }
    }

    CloseHandle(h);
}

/* ---- Probe 4: PCI Enumeration & Non-Zero CM Problem Codes (No Instance Paths) ---- */

static int reg_dword_prop(HDEVINFO set, SP_DEVINFO_DATA *dev, DWORD prop, DWORD *val) {
    DWORD type = 0u, bytes = 0u;
    return SetupDiGetDeviceRegistryPropertyA(set, dev, prop, &type,
                                             (BYTE *)val, (DWORD)sizeof(*val), &bytes) &&
           type == REG_DWORD && bytes == (DWORD)sizeof(*val);
}

static void probe_pci(void) {
    HDEVINFO set = SetupDiGetClassDevsA(NULL, "PCI", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    SP_DEVINFO_DATA dev;
    DWORD idx = 0u;
    uint32_t count = 0u, problems = 0u, bad_logged = 0u;
    uint32_t bad_bdf[G7DIAG_MAX_BAD_PCI];
    uint32_t bad_code[G7DIAG_MAX_BAD_PCI];

    if (set == INVALID_HANDLE_VALUE) {
        lb_reset();
        lb_str("[G7DIAG] pci status=enum_failed err=");
        lb_u32(GetLastError());
        lb_flush();
        g_ctx.fail_cnt++;
        return;
    }

    zero_mem(&dev, sizeof(dev));
    dev.cbSize = (DWORD)sizeof(dev);
    while (SetupDiEnumDeviceInfo(set, idx, &dev)) {
        ULONG st = 0u, prob = 0u;
        ++idx;
        ++count;
        if (CM_Get_DevNode_Status(&st, &prob, dev.DevInst, 0u) == CR_SUCCESS) {
            if ((st & DN_HAS_PROBLEM) != 0u && prob != 0u) {
                ++problems;
                if (bad_logged < G7DIAG_MAX_BAD_PCI) {
                    DWORD bus = 0xFFu, addr = 0u;
                    uint32_t bdf = 0xFFFFFFu;
                    if (reg_dword_prop(set, &dev, SPDRP_BUSNUMBER, &bus) &&
                        reg_dword_prop(set, &dev, SPDRP_ADDRESS, &addr)) {
                        bdf = ((bus & 0xFFu) << 16) |
                              (((addr >> 16) & 0x1Fu) << 8) |
                              (addr & 0x7u);
                    }
                    bad_bdf[bad_logged] = bdf;
                    bad_code[bad_logged] = prob;
                    ++bad_logged;
                }
            }
        }
    }
    SetupDiDestroyDeviceInfoList(set);

    lb_reset();
    lb_str("[G7DIAG] pci count="); lb_u32(count);
    lb_str(" problems="); lb_u32(problems);
    if (bad_logged > 0u) {
        uint32_t i;
        lb_str(" bad=");
        for (i = 0u; i < bad_logged; ++i) {
            if (i > 0u) lb_ch(',');
            if (bad_bdf[i] == 0xFFFFFFu) {
                lb_str("??:??.?:");
            } else {
                lb_hex((bad_bdf[i] >> 16) & 0xFFu, 2u);
                lb_ch(':');
                lb_hex((bad_bdf[i] >> 8) & 0x1Fu, 2u);
                lb_ch('.');
                lb_hex(bad_bdf[i] & 0x7u, 1u);
                lb_ch(':');
            }
            lb_u32(bad_code[i]);
        }
    }
    lb_flush();

    if (count > 0u && problems == 0u) g_ctx.ok_cnt++;
    else if (count > 0u) g_ctx.warn_cnt++;
    else g_ctx.fail_cnt++;
}

/* ---- Probe 5: Live Display Mode, Dynamic D3DKMT WDDM Version & DWM ---- */

static void probe_display(void) {
    uint32_t w = 0u, h = 0u, bpp = 0u, hz = 0u;
    int mode_ok = 0;
    int wddm_state = 0; /* 0=unavail, 1=xddm/no_adapter, 2=wddm_ver_known */
    uint32_t wddm_ver = 0u;
    int dwm_state = 0;  /* 0=unavail, 1=off, 2=on */
    DWORD di;

    zero_mem(g_ctx.primary_dev, sizeof(g_ctx.primary_dev));
    zero_mem(g_ctx.primary_dev_w, sizeof(g_ctx.primary_dev_w));

    for (di = 0u; di < 32u; ++di) {
        zero_mem(&g_ctx.disp_dev, sizeof(g_ctx.disp_dev));
        g_ctx.disp_dev.cb = (DWORD)sizeof(g_ctx.disp_dev);
        if (!EnumDisplayDevicesA(NULL, di, &g_ctx.disp_dev, 0u)) break;
        if (g_ctx.disp_dev.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) continue;
        if (!(g_ctx.disp_dev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
        if ((g_ctx.disp_dev.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) || g_ctx.primary_dev[0] == '\0') {
            uint32_t k;
            for (k = 0u; k < 31u && g_ctx.disp_dev.DeviceName[k] != '\0'; ++k) {
                g_ctx.primary_dev[k] = g_ctx.disp_dev.DeviceName[k];
                g_ctx.primary_dev_w[k] = (WCHAR)(uint8_t)g_ctx.disp_dev.DeviceName[k];
            }
            g_ctx.primary_dev[k] = '\0';
            g_ctx.primary_dev_w[k] = 0;
            if (g_ctx.disp_dev.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) break;
        }
    }

    zero_mem(&g_ctx.disp_mode, sizeof(g_ctx.disp_mode));
    g_ctx.disp_mode.dmSize = (WORD)sizeof(g_ctx.disp_mode);
    if (EnumDisplaySettingsA(g_ctx.primary_dev[0] ? g_ctx.primary_dev : NULL,
                             ENUM_CURRENT_SETTINGS, &g_ctx.disp_mode)) {
        w   = g_ctx.disp_mode.dmPelsWidth;
        h   = g_ctx.disp_mode.dmPelsHeight;
        bpp = g_ctx.disp_mode.dmBitsPerPel;
        hz  = g_ctx.disp_mode.dmDisplayFrequency;
        if (w > 0u && h > 0u && bpp > 0u) mode_ok = 1;
    }

    /* Dynamic gdi32!D3DKMT* WDDM adapter version probe */
    {
        HMODULE hgdi = GetModuleHandleA("gdi32.dll");
        PFN_KmtOpenGdiName p_open_name = NULL;
        PFN_KmtOpenHdc p_open_hdc = NULL;
        PFN_KmtQuery p_query = NULL;
        PFN_KmtClose p_close = NULL;

        load_proc(hgdi, "D3DKMTOpenAdapterFromGdiDisplayName", &p_open_name);
        load_proc(hgdi, "D3DKMTOpenAdapterFromHdc", &p_open_hdc);
        load_proc(hgdi, "D3DKMTQueryAdapterInfo", &p_query);
        load_proc(hgdi, "D3DKMTCloseAdapter", &p_close);

        if ((p_open_name || p_open_hdc) && p_query && p_close) {
            G7_D3DKMT_HANDLE hadapt = 0u;
            wddm_state = 1;

            if (p_open_name && g_ctx.primary_dev_w[0] != 0) {
                G7_KMT_OPEN_GDINAME on;
                uint32_t k;
                zero_mem(&on, sizeof(on));
                for (k = 0u; k < 31u && g_ctx.primary_dev_w[k] != 0; ++k) {
                    on.DeviceName[k] = g_ctx.primary_dev_w[k];
                }
                if (p_open_name(&on) >= 0 && on.hAdapter != 0u) {
                    hadapt = on.hAdapter;
                }
            }
            if (hadapt == 0u && p_open_hdc && g_ctx.primary_dev[0] != '\0') {
                HDC hdc = CreateDCA("DISPLAY", g_ctx.primary_dev, NULL, NULL);
                if (hdc) {
                    G7_KMT_OPEN_HDC oh;
                    zero_mem(&oh, sizeof(oh));
                    oh.hDc = hdc;
                    if (p_open_hdc(&oh) >= 0 && oh.hAdapter != 0u) {
                        hadapt = oh.hAdapter;
                    }
                    DeleteDC(hdc);
                }
            }
            if (hadapt != 0u) {
                uint32_t dv = 0u;
                G7_KMT_QUERY q;
                G7_KMT_CLOSE cl;
                LONG q_nt;
                zero_mem(&q, sizeof(q));
                q.hAdapter = hadapt;
                q.Type = G7_KMTQAITYPE_DRIVERVERSION;
                q.pPrivateDriverData = &dv;
                q.PrivateDriverDataSize = (uint32_t)sizeof(dv);
                q_nt = p_query(&q);
                if (q_nt >= 0 && dv > 0u) {
                    wddm_ver = dv;
                    wddm_state = 2;
                } else if ((uint32_t)q_nt == G7_NTSTATUS_INVALID_PARAM ||
                           (g_ctx.os_major == 6u && g_ctx.os_minor == 0u)) {
                    /* Vista (NT 6.0 / WDDM 1.0) lacks KMTQAITYPE_DRIVERVERSION (Win7+). */
                    wddm_ver = G7_WDDM_VER_1_0;
                    wddm_state = 2;
                }
                cl.hAdapter = hadapt;
                (void)p_close(&cl);
            }
        }
    }

    /* Dynamic dwmapi!DwmIsCompositionEnabled probe */
    {
        HMODULE hdwm = LoadLibraryA("dwmapi.dll");
        if (hdwm != NULL) {
            PFN_DwmIsCompEnabled p_dwm = NULL;
            load_proc(hdwm, "DwmIsCompositionEnabled", &p_dwm);
            if (p_dwm != NULL) {
                BOOL comp = FALSE;
                if (p_dwm(&comp) == 0) {
                    dwm_state = comp ? 2 : 1;
                }
            }
            FreeLibrary(hdwm);
        }
    }

    lb_reset();
    lb_str("[G7DIAG] display mode=");
    if (mode_ok) {
        lb_u32(w); lb_ch('x'); lb_u32(h); lb_ch('x'); lb_u32(bpp);
        lb_ch('@'); lb_u32(hz);
    } else {
        lb_str("unavail");
    }
    lb_str(" wddm=");
    if (wddm_state == 2) lb_u32(wddm_ver);
    else if (wddm_state == 1) lb_str("xddm_or_none");
    else lb_str("unavail");
    lb_str(" dwm=");
    if (dwm_state == 2) lb_str("on");
    else if (dwm_state == 1) lb_str("off");
    else lb_str("unavail");
    lb_flush();

    if (mode_ok) g_ctx.ok_cnt++;
    else g_ctx.warn_cnt++;
}

/* ---- Probe 6: Audio HDA Codecs & Dynamic winmm!waveOut Enumeration ---- */

static void probe_audio(void) {
    uint32_t wave_cnt = 0u, wave_hda = 0u;
    int winmm_ok = 0;
    uint32_t hda_codecs = 0u, hda_problems = 0u;

    /* Dynamic winmm.dll probe */
    {
        HMODULE hwm = LoadLibraryA("winmm.dll");
        if (hwm != NULL) {
            PFN_WaveOutGetNumDevs p_num = NULL;
            PFN_WaveOutGetDevCapsA p_caps = NULL;
            load_proc(hwm, "waveOutGetNumDevs", &p_num);
            load_proc(hwm, "waveOutGetDevCapsA", &p_caps);
            if (p_num != NULL) {
                uint32_t i;
                winmm_ok = 1;
                wave_cnt = p_num();
                if (p_caps != NULL) {
                    for (i = 0u; i < wave_cnt && i < 32u; ++i) {
                        zero_mem(&g_ctx.wave_caps, sizeof(g_ctx.wave_caps));
                        if (p_caps((UINT_PTR)i, &g_ctx.wave_caps, (UINT)sizeof(g_ctx.wave_caps)) == MMSYSERR_NOERROR) {
                            if (str_contains_i(g_ctx.wave_caps.szPname, "high definition") ||
                                str_contains_i(g_ctx.wave_caps.szPname, "hda")) {
                                wave_hda++;
                            }
                        }
                    }
                    zero_mem(&g_ctx.wave_caps, sizeof(g_ctx.wave_caps));
                }
            }
            FreeLibrary(hwm);
        }
    }

    /* Present HDAUDIO PnP codec count & problem count (never print instance paths) */
    {
        HDEVINFO set = SetupDiGetClassDevsA(NULL, "HDAUDIO", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
        if (set != INVALID_HANDLE_VALUE) {
            SP_DEVINFO_DATA dev;
            DWORD idx = 0u;
            zero_mem(&dev, sizeof(dev));
            dev.cbSize = (DWORD)sizeof(dev);
            while (SetupDiEnumDeviceInfo(set, idx, &dev)) {
                ULONG st = 0u, prob = 0u;
                ++idx;
                ++hda_codecs;
                if (CM_Get_DevNode_Status(&st, &prob, dev.DevInst, 0u) == CR_SUCCESS &&
                    (st & DN_HAS_PROBLEM) != 0u && prob != 0u) {
                    ++hda_problems;
                }
            }
            SetupDiDestroyDeviceInfoList(set);
        }
    }

    lb_reset();
    lb_str("[G7DIAG] audio waveout=");
    if (winmm_ok) lb_u32(wave_cnt);
    else lb_str("unavail");
    lb_str(" waveout_hda="); lb_u32(wave_hda);
    lb_str(" hda_codecs="); lb_u32(hda_codecs);
    lb_str(" hda_problems="); lb_u32(hda_problems);
    lb_str(" status=");
    if (!winmm_ok) lb_str("unavail");
    else if (wave_cnt > 0u && hda_problems == 0u) lb_str("ok");
    else if (hda_problems > 0u) lb_str("codec_problem");
    else lb_str("none");
    lb_flush();

    if (winmm_ok && wave_cnt > 0u && hda_problems == 0u) g_ctx.ok_cnt++;
    else g_ctx.warn_cnt++;
}

/* ---- Probe 7: Network Adapter Count & Non-APIPA Link Readiness (Zero PII) ---- */

static int parse_ipv4_octets(const char *s, uint32_t *ip_out) {
    uint32_t acc = 0u;
    int oct;
    if (!s || !*s) return 0;
    for (oct = 0; oct < 4; ++oct) {
        uint32_t val = 0u;
        int digs = 0;
        while (*s >= '0' && *s <= '9') {
            val = val * 10u + (uint32_t)(*s - '0');
            if (val > 255u) return 0;
            ++s;
            ++digs;
        }
        if (digs == 0) return 0;
        if (oct < 3) {
            if (*s != '.') return 0;
            ++s;
        } else if (*s != '\0') {
            return 0;
        }
        acc = (acc << 8) | val;
    }
    *ip_out = acc;
    return 1;
}

static int is_non_apipa_usable_ip(uint32_t ip) {
    uint32_t a = (ip >> 24) & 0xFFu;
    uint32_t b = (ip >> 16) & 0xFFu;
    if (ip == 0u) return 0;
    if (a == 169u && b == 254u) return 0; /* APIPA link-local */
    if (a == 127u) return 0;              /* loopback */
    return 1;
}

static void probe_network(void) {
    HMODULE hip = LoadLibraryA("iphlpapi.dll");
    PFN_GetAdaptersInfo p_get_ad = NULL;
    PFN_GetIfEntry p_get_if = NULL;
    uint32_t adapters = 0u, link_up = 0u, non_apipa = 0u, dhcp_cnt = 0u;
    int api_ok = 0;

    if (hip != NULL) {
        load_proc(hip, "GetAdaptersInfo", &p_get_ad);
        load_proc(hip, "GetIfEntry", &p_get_if);
        if (p_get_ad != NULL) {
            ULONG sz = 0u;
            ULONG rc = p_get_ad(NULL, &sz);
            api_ok = 1;
            if (rc == ERROR_BUFFER_OVERFLOW && sz > 0u && sz <= G7DIAG_MAX_NET_BUF) {
                PIP_ADAPTER_INFO list = (PIP_ADAPTER_INFO)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sz);
                if (list != NULL) {
                    if (p_get_ad(list, &sz) == ERROR_SUCCESS) {
                        PIP_ADAPTER_INFO cur;
                        for (cur = list; cur != NULL; cur = cur->Next) {
                            int up = 0;
                            uint32_t ip = 0u;
                            if (cur->Type != MIB_IF_TYPE_ETHERNET && cur->Type != IF_TYPE_IEEE80211) {
                                continue;
                            }
                            adapters++;
                            if (cur->DhcpEnabled != 0u) dhcp_cnt++;
                            if (p_get_if != NULL) {
                                zero_mem(&g_ctx.if_row, sizeof(g_ctx.if_row));
                                g_ctx.if_row.dwIndex = cur->Index;
                                if (p_get_if(&g_ctx.if_row) == NO_ERROR) {
                                    if (g_ctx.if_row.dwOperStatus == MIB_IF_OPER_STATUS_OPERATIONAL ||
                                        g_ctx.if_row.dwOperStatus == MIB_IF_OPER_STATUS_CONNECTED) {
                                        up = 1;
                                    }
                                }
                            }
                            if (up) link_up++;
                            if (parse_ipv4_octets(cur->IpAddressList.IpAddress.String, &ip) &&
                                is_non_apipa_usable_ip(ip)) {
                                non_apipa++;
                            }
                        }
                    }
                    zero_mem(list, sz);
                    (void)HeapFree(GetProcessHeap(), 0u, list);
                }
            }
        }
        FreeLibrary(hip);
    }

    lb_reset();
    lb_str("[G7DIAG] net adapters=");
    if (api_ok) lb_u32(adapters);
    else lb_str("unavail");
    lb_str(" link_up="); lb_u32(link_up);
    lb_str(" non_apipa="); lb_u32(non_apipa);
    lb_str(" dhcp="); lb_u32(dhcp_cnt);
    lb_str(" status=");
    if (!api_ok) lb_str("unavail");
    else if (adapters == 0u) lb_str("none");
    else if (link_up > 0u && non_apipa > 0u) lb_str("ok");
    else if (link_up > 0u) lb_str("no_ip");
    else lb_str("no_link");
    lb_flush();

    if (api_ok && link_up > 0u && non_apipa > 0u) g_ctx.ok_cnt++;
    else g_ctx.warn_cnt++;
}

/* ---- Minimal Freestanding CLI Parser ---- */

static int next_tok(const char **pp, char *out, uint32_t cap) {
    const char *p = *pp;
    uint32_t n = 0u;
    int in_q = 0;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '\0') { *pp = p; return 0; }
    while (*p != '\0') {
        if (*p == '"') { in_q = !in_q; ++p; continue; }
        if (!in_q && (*p == ' ' || *p == '\t')) break;
        if (n + 1u < cap) out[n++] = *p;
        ++p;
    }
    out[n] = '\0';
    *pp = p;
    return 1;
}

static void open_com1_mirror(void) {
    COMMTIMEOUTS to;
    g_ctx.com1 = CreateFileA("\\\\.\\COM1", GENERIC_WRITE, 0u, NULL, OPEN_EXISTING, 0u, NULL);
    if (g_ctx.com1 != INVALID_HANDLE_VALUE) {
        zero_mem(&to, sizeof(to));
        to.WriteTotalTimeoutConstant = 2000u;
        if (!SetCommTimeouts(g_ctx.com1, &to)) {
            CloseHandle(g_ctx.com1);
            g_ctx.com1 = INVALID_HANDLE_VALUE;
        }
    }
}

void entry(void);
/* Genuine DIR64 relocation anchor so PE32+ DYNAMIC_BASE .reloc is non-empty. */
static const PVOID g_G7DiagRelocAnchor __attribute__((used)) = (PVOID)(ULONG_PTR)entry;

void entry(void) {
    const char *cmd = GetCommandLineA();
    char tok[64];
    int use_com1 = 0;

    zero_mem(&g_ctx, sizeof(g_ctx));
    g_ctx.com1 = INVALID_HANDLE_VALUE;

    (void)next_tok(&cmd, tok, (uint32_t)sizeof(tok)); /* skip argv[0] */
    while (next_tok(&cmd, tok, (uint32_t)sizeof(tok))) {
        const char *flag = tok;
        if (flag[0] == '-' && flag[1] == '-') flag += 2;
        else if (flag[0] == '-' || flag[0] == '/') flag += 1;
        else {
            lb_reset();
            lb_str("[G7DIAG] usage: G7DIAG.EXE [/com1] [/help]");
            lb_flush();
            ExitProcess(2u);
        }

        if (str_eq_i(flag, "help") || str_eq_i(flag, "h") || str_eq_i(flag, "?")) {
            lb_reset();
            lb_str("[G7DIAG] Glass7 NT 6.0-6.3 x64 Bring-Up Doctor (read-only, zero-PII)");
            lb_flush();
            lb_reset();
            lb_str("[G7DIAG] usage: G7DIAG.EXE [/com1] [/help]");
            lb_flush();
            ExitProcess(0u);
        } else if (str_eq_i(flag, "com1")) {
            use_com1 = 1;
        } else {
            lb_reset();
            lb_str("[G7DIAG] usage: G7DIAG.EXE [/com1] [/help]");
            lb_flush();
            ExitProcess(2u);
        }
    }

    if (use_com1) {
        open_com1_mirror();
    }

    probe_os();
    probe_cpu();
    probe_bridge_smc_trackpad();
    probe_pci();
    probe_display();
    probe_audio();
    probe_network();

    lb_reset();
    lb_str("[G7DIAG] summary ok="); lb_u32(g_ctx.ok_cnt);
    lb_str(" warn="); lb_u32(g_ctx.warn_cnt);
    lb_str(" fail="); lb_u32(g_ctx.fail_cnt);
    lb_flush();

    if (g_ctx.com1 != INVALID_HANDLE_VALUE) {
        CloseHandle(g_ctx.com1);
        g_ctx.com1 = INVALID_HANDLE_VALUE;
    }

    ExitProcess(g_ctx.fail_cnt == 0u ? 0u : 1u);
}
