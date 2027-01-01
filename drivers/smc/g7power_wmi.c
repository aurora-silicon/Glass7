/*
 * Glass7 Native x64 Power, Brightness, Battery & Keyboard Backlight Utility
 * (g7power_wmi.c -> G7POWER_WMI.EXE)
 *
 * Targets Windows Vista SP2 (6.0), Windows 7 SP1 (6.1), and Windows 8.1 (6.3)
 * AMD64 Workstation running under AuroraCsm on Apple silicon (M1-M6 laptops
 * and desktops, with J516c as the first qualified target).
 *
 * Interfaces verified (ZERO Ring-3 port I/O, ZERO direct physical memory reads):
 *   1. Windows ACPI / Win32 Battery & AC: GetSystemPowerStatus()
 *      (backed by DSDT PNP0C0A BAT0 + ACPI0003 AC0 via cmbatt.sys / acpi.sys)
 *   2. Glass7 Bridge (\\.\Glass7): GXP_IOCTL_INFO, GXP_IOCTL_BOARD_CAPS,
 *      GXP_IOCTL_SMC (G9SM v1), GXP_IOCTL_PANEL_STATUS & GXP_IOCTL_PANEL_STEP
 *   3. Native Panel Brightness (_BCL / _BCM / _BQC):
 *      - Primary: \\.\LCD IOCTL_VIDEO_QUERY_SUPPORTED_BRIGHTNESS /
 *                 IOCTL_VIDEO_QUERY_DISPLAY_BRIGHTNESS /
 *                 IOCTL_VIDEO_SET_DISPLAY_BRIGHTNESS (monitor.sys)
 *      - Cross-check: WMI root\WMI WmiMonitorBrightness /
 *                     WmiMonitorBrightnessMethods (COM IWbemLocator)
 *   4. Keyboard Backlight (AppleKbdBacklight / KBL0 FPWM0 0..255):
 *      - IOCTL_APPLE_KBL_GET_BRIGHTNESS / IOCTL_APPLE_KBL_SET_BRIGHTNESS
 *
 * Desktop handling (Mac mini / desktop M-series without battery/panel/KBL):
 *   - Uses GXP_IOCTL_BOARD_CAPS (with GxpLookupBoard fallback) and Win32
 *     BatteryFlag no-battery bit so battery-less / panel-less / KBL-less
 *     desktops report `not_applicable` cleanly and succeed read-only probes.
 *
 * Privacy & safety invariants:
 *   - Freestanding zero-CRT when built with -DG7POWER_FREESTANDING=1 (imports
 *     strictly Vista 6.0 inbox KERNEL32.dll, ole32.dll, OLEAUT32.dll; zero UCRT).
 *   - Fixed ASCII key=value diagnostics only; never emits chip/board IDs,
 *     physical/virtual addresses, device paths, hostnames, usernames, or keys.
 *   - Strict input bounds: brightness 0..100%, keyboard backlight 0..255,
 *     panel step up|down only; rejects invalid values fail-closed (EXIT_USAGE=2).
 */

#ifndef G7POWER_HOST_TEST
#ifndef WINVER
#define WINVER       0x0600
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <ole2.h>
#include <oleauto.h>
#include <wbemidl.h>
#include "../../include/gxp.h"
#include "../../include/gxp_boards.h"
#include "../../include/gxp_os.h"
#include "../bridge/panel_abi.h"
#else
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t  BYTE;
typedef uint16_t WORD;
typedef uint32_t DWORD;
typedef uint32_t ULONG;
typedef int32_t  LONG;
typedef int      BOOL;
typedef void    *PVOID;
typedef void    *HANDLE;
#define TRUE  1
#define FALSE 0
#include "../../include/gxp.h"
#include "../../include/gxp_boards.h"
#include "../bridge/panel_abi.h"
#endif

#define G7PWR_VERSION_STR "1.1.0"

/* Standard Windows monitor.sys \\.\LCD IOCTLs (ntddvdeo.h) */
#ifndef IOCTL_VIDEO_QUERY_SUPPORTED_BRIGHTNESS
#define IOCTL_VIDEO_QUERY_SUPPORTED_BRIGHTNESS 0x00230494u
#endif
#ifndef IOCTL_VIDEO_QUERY_DISPLAY_BRIGHTNESS
#define IOCTL_VIDEO_QUERY_DISPLAY_BRIGHTNESS   0x00230498u
#endif
#ifndef IOCTL_VIDEO_SET_DISPLAY_BRIGHTNESS
#define IOCTL_VIDEO_SET_DISPLAY_BRIGHTNESS     0x0023049Cu
#endif

#ifndef DISPLAYPOLICY_AC
#define DISPLAYPOLICY_AC   0x00000001u
#define DISPLAYPOLICY_DC   0x00000002u
#define DISPLAYPOLICY_BOTH 0x00000003u
#endif

typedef struct {
    BYTE ucDisplayPolicy;
    BYTE ucACBrightness;
    BYTE ucDCBrightness;
} G7_DISPLAY_BRIGHTNESS;

/* AppleKbdBacklight IOCTL ABI (matches AuroraSilicon AppleKbdBacklightIoctl.h) */
#define G7_APPLE_KBL_DEV_PATH          "\\\\.\\AppleKbdBacklight"
#define G7_IOCTL_APPLE_KBL_GET         0x8A316000u
#define G7_IOCTL_APPLE_KBL_SET         0x8A31A004u
#define G7_KBL_MAX_LEVEL               255u
#define G7_KBL_FPWM_TOTAL_CYCLES       960u

typedef struct {
    ULONG Brightness;
    ULONG MaxBrightness;
} G7_APPLE_KBL_BRIGHTNESS;

/* G9SM v1 32-byte SMC telemetry record layout */
#define G7_SMC_MAGIC       0x4D533947u /* "G9SM" */
#define G7_SMC_SIZE        32u
#define G7_SMC_VALID_MASK  0x03FFu

enum {
    EXIT_OK          = 0,
    EXIT_USAGE       = 2,
    EXIT_UNAVAILABLE = 3,
    EXIT_IO_ERROR    = 4,
    EXIT_DATA_ERROR  = 5,
    EXIT_UNSUPPORTED = 10
};

typedef struct {
    int   available;
    int   ac_online;       /* 0=offline, 1=online, -1=unknown */
    int   batt_pct;        /* 0..100, -1=unknown */
    int   charging;        /* 0/1/-1 */
    int   critical;        /* 0/1 */
    int   no_battery;      /* 0/1 */
    DWORD life_sec;        /* 0xFFFFFFFF = unknown */
} G7_ACPI_POWER_INFO;

typedef struct {
    int    valid;
    int    status_code;    /* 0=ok, 1=absent, 2=ioctl_err, 3=bad_record, 4=range_err */
    ULONG  seq;
    ULONG  valid_mask;
    int    batt_pct;
    int    ac_online;
    int    charging;
    int    fan_policy;
    int    soc_temp_decic;
    int    batt_temp_decic;
    ULONG  fan0_rpm;
    ULONG  fan1_rpm;
    ULONG  caps;
    int    board_known;
    int    has_panel;
    int    has_battery;
    int    has_kbd_bl;
    ULONG  fan_count;
} G7_SMC_INFO;

typedef struct {
    int   lcd_available;
    int   level_count;
    BYTE  levels[256];
    int   policy;
    int   ac_brightness;
    int   dc_brightness;
    int   wmi_available;
    int   wmi_current;
    int   wmi_level_count;
    int   dxp_available;
    GXP_PANEL_STATUS dxp;
} G7_BRIGHTNESS_INFO;

typedef struct {
    int   available;
    ULONG level;
    ULONG max_level;
    ULONG on_cycles;
    ULONG off_cycles;
} G7_KBL_INFO;

/* ==========================================================================
 * Freestanding Memory & Output Helpers (Zero CRT on Windows)
 * ========================================================================== */

static void g7p_zero(void *dst, unsigned int len) {
    volatile BYTE *p = (volatile BYTE *)dst;
    while (len > 0u) {
        *p++ = 0u;
        --len;
    }
}

static unsigned int g7p_strlen(const char *s) {
    unsigned int n = 0u;
    while (s[n] != '\0') {
        ++n;
    }
    return n;
}

static void g7p_write(int is_err, const char *s, unsigned int len) {
    if (len == 0u) return;
#ifdef G7POWER_HOST_TEST
    (void)fwrite(s, 1u, (size_t)len, is_err ? stderr : stdout);
#else
    HANDLE h = GetStdHandle(is_err ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
    DWORD off = 0u;
    if (h == NULL || h == INVALID_HANDLE_VALUE) return;
    while (off < (DWORD)len) {
        DWORD done = 0u;
        if (!WriteFile(h, s + off, (DWORD)len - off, &done, NULL) || done == 0u) {
            break;
        }
        off += done;
    }
#endif
}

static void g7p_out(const char *s) {
    g7p_write(0, s, g7p_strlen(s));
}

static void g7p_err(const char *s) {
    g7p_write(1, s, g7p_strlen(s));
}

static void g7p_out_u32(ULONG v) {
    char tmp[12];
    unsigned int n = 0u;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u);
    while (n > 0u) {
        --n;
        g7p_write(0, &tmp[n], 1u);
    }
}

static void g7p_out_i32(int v) {
    if (v < 0) {
        g7p_write(0, "-", 1u);
        g7p_out_u32((ULONG)(0u - (ULONG)v));
    } else {
        g7p_out_u32((ULONG)v);
    }
}

static void g7p_out_hex4(ULONG v) {
    static const char hx[] = "0123456789abcdef";
    char buf[6];
    buf[0] = '0';
    buf[1] = 'x';
    buf[2] = hx[(v >> 12) & 0xFu];
    buf[3] = hx[(v >> 8)  & 0xFu];
    buf[4] = hx[(v >> 4)  & 0xFu];
    buf[5] = hx[v & 0xFu];
    g7p_write(0, buf, 6u);
}

static void g7p_kv_str(const char *k, const char *v) {
    g7p_out(k);
    g7p_out("=");
    g7p_out(v);
    g7p_out("\n");
}

static void g7p_kv_u32(const char *k, ULONG v) {
    g7p_out(k);
    g7p_out("=");
    g7p_out_u32(v);
    g7p_out("\n");
}

static void g7p_kv_i32(const char *k, int v) {
    g7p_out(k);
    g7p_out("=");
    g7p_out_i32(v);
    g7p_out("\n");
}

static void g7p_kv_hex4(const char *k, ULONG v) {
    g7p_out(k);
    g7p_out("=");
    g7p_out_hex4(v);
    g7p_out("\n");
}

static ULONG rd_le32(const BYTE *p) {
    return (ULONG)p[0] | ((ULONG)p[1] << 8) | ((ULONG)p[2] << 16) | ((ULONG)p[3] << 24);
}

static WORD rd_le16(const BYTE *p) {
    return (WORD)((WORD)p[0] | ((WORD)p[1] << 8));
}

static int parse_u32_bounded(const char *s, ULONG min_v, ULONG max_v, ULONG *out) {
    ULONG val = 0u;
    if (!s || *s == '\0') {
        return 0;
    }
    for (const char *p = s; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') {
            return 0;
        }
        ULONG d = (ULONG)(*p - '0');
        if (val > (max_v - d) / 10u) {
            return 0;
        }
        val = val * 10u + d;
    }
    if (val < min_v || val > max_v) {
        return 0;
    }
    *out = val;
    return 1;
}

static int str_ieq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + ('a' - 'A')) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + ('a' - 'A')) : *b;
        if (ca != cb) {
            return 0;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static int str_iprefix(const char *s, const char *pfx, const char **rest) {
    while (*pfx) {
        char cs = (*s >= 'A' && *s <= 'Z') ? (char)(*s + ('a' - 'A')) : *s;
        char cp = (*pfx >= 'A' && *pfx <= 'Z') ? (char)(*pfx + ('a' - 'A')) : *pfx;
        if (cs != cp) {
            return 0;
        }
        ++s;
        ++pfx;
    }
    if (rest) {
        *rest = s;
    }
    return 1;
}

static void apply_board_caps_to_smc(G7_SMC_INFO *out, ULONG fan_count, ULONG board_caps) {
    out->board_known = 1;
    out->fan_count   = fan_count;
    out->has_panel   = ((board_caps & (ULONG)GXP_BOARD_CAP_PANEL) != 0u) ? 1 : 0;
    out->has_battery = ((board_caps & (ULONG)GXP_BOARD_CAP_BATTERY) != 0u) ? 1 : 0;
    out->has_kbd_bl  = ((board_caps & (ULONG)GXP_BOARD_CAP_KBD_BL) != 0u) ? 1 : 0;
}

static int validate_g9sm_record(const BYTE raw[32], G7_SMC_INFO *out) {
    ULONG magic = rd_le32(raw + 0);
    BYTE  ver   = raw[4];
    BYTE  sz    = raw[5];
    WORD  vmask = rd_le16(raw + 6);
    ULONG seq   = rd_le32(raw + 8);
    ULONG rsv   = rd_le32(raw + 28);

    if (magic != G7_SMC_MAGIC || ver != 1u || sz != G7_SMC_SIZE ||
        (vmask & ~G7_SMC_VALID_MASK) != 0u || rsv != 0u ||
        seq == 0u || (seq & 1u) != 0u || (vmask & 0x00FFu) == 0u) {
        out->status_code = 3;
        return 0;
    }

    out->seq        = seq;
    out->valid_mask = vmask;
    out->batt_pct   = -1;
    out->ac_online  = -1;
    out->charging   = -1;
    out->fan_policy = -1;

    if (vmask & 0x0001u) {
        if (raw[12] > 100u) { out->status_code = 4; return 0; }
        out->batt_pct = (int)raw[12];
    }
    if (vmask & 0x0002u) {
        if (raw[13] > 1u) { out->status_code = 4; return 0; }
        out->ac_online = (int)raw[13];
    }
    if (vmask & 0x0004u) {
        if (raw[14] > 1u) { out->status_code = 4; return 0; }
        out->charging = (int)raw[14];
    }
    if (vmask & 0x0008u) {
        if (raw[15] > 2u) { out->status_code = 4; return 0; }
        out->fan_policy = (int)raw[15];
    }
    if (vmask & 0x0010u) {
        short t = (short)rd_le16(raw + 16);
        if (t < -400 || t > 1500) { out->status_code = 4; return 0; }
        out->soc_temp_decic = (int)t;
    }
    if (vmask & 0x0020u) {
        short t = (short)rd_le16(raw + 18);
        if (t < -400 || t > 1000) { out->status_code = 4; return 0; }
        out->batt_temp_decic = (int)t;
    }
    if (vmask & 0x0040u) {
        ULONG r = rd_le16(raw + 20);
        if (r > 20000u) { out->status_code = 4; return 0; }
        out->fan0_rpm = r;
    }
    if (vmask & 0x0080u) {
        ULONG r = rd_le16(raw + 22);
        if (r > 20000u) { out->status_code = 4; return 0; }
        out->fan1_rpm = r;
    }
    out->valid       = 1;
    out->status_code = 0;
    return 1;
}

/* ==========================================================================
 * Platform Backend (Real Windows NT 6.0-6.3 APIs vs Host E2E Mock Seam)
 * ========================================================================== */

#ifdef G7POWER_HOST_TEST

extern int  mock_check_os(DWORD *maj, DWORD *min, DWORD *bld);
extern void mock_query_acpi_power(G7_ACPI_POWER_INFO *out);
extern int  mock_query_smc_raw(GXP_INFO *info_out, BYTE g9sm_out[32]);
extern int  mock_query_dxp_panel(GXP_PANEL_STATUS *out);
extern int  mock_step_dxp_panel(ULONG dir, GXP_PANEL_STATUS *out);
extern int  mock_lcd_query_levels(BYTE levels[256], int *count_out);
extern int  mock_lcd_query_brightness(G7_DISPLAY_BRIGHTNESS *out);
extern int  mock_lcd_set_brightness(const G7_DISPLAY_BRIGHTNESS *in);
extern int  mock_wmi_query_brightness(int *cur_out, int *levels_out);
extern int  mock_kbl_get(G7_APPLE_KBL_BRIGHTNESS *out);
extern int  mock_kbl_set(ULONG level);

static int platform_check_os(DWORD *maj, DWORD *min, DWORD *bld) {
    return mock_check_os(maj, min, bld);
}

static void platform_query_acpi_power(G7_ACPI_POWER_INFO *out) {
    mock_query_acpi_power(out);
}

static void platform_query_smc(G7_SMC_INFO *out) {
    GXP_INFO info;
    BYTE raw[32];
    const GXP_BOARD_DESC *bd;
    g7p_zero(out, (unsigned int)sizeof(*out));
    g7p_zero(&info, (unsigned int)sizeof(info));
    g7p_zero(raw, (unsigned int)sizeof(raw));
    int rc = mock_query_smc_raw(&info, raw);
    if (rc == 1) {
        out->status_code = 1;
        return;
    }
    if (rc != 0) {
        out->status_code = 2;
        return;
    }
    out->caps = info.capabilities;
    bd = GxpLookupBoard(info.chip, info.board);
    if (bd != NULL) {
        apply_board_caps_to_smc(out, (ULONG)bd->fan_count, (ULONG)bd->board_caps);
    }
    g7p_zero(&info, (unsigned int)sizeof(info));
    (void)validate_g9sm_record(raw, out);
}

static int platform_query_dxp_panel(GXP_PANEL_STATUS *out) {
    return mock_query_dxp_panel(out);
}

static int platform_step_dxp_panel(ULONG dir, GXP_PANEL_STATUS *out) {
    return mock_step_dxp_panel(dir, out);
}

static int platform_lcd_query_levels(BYTE levels[256], int *count_out) {
    return mock_lcd_query_levels(levels, count_out);
}

static int platform_lcd_query_brightness(G7_DISPLAY_BRIGHTNESS *out) {
    return mock_lcd_query_brightness(out);
}

static int platform_lcd_set_brightness(BYTE pct) {
    G7_DISPLAY_BRIGHTNESS req;
    req.ucDisplayPolicy = DISPLAYPOLICY_BOTH;
    req.ucACBrightness  = pct;
    req.ucDCBrightness  = pct;
    return mock_lcd_set_brightness(&req);
}

static int platform_wmi_query_brightness(int *cur_out, int *levels_out) {
    return mock_wmi_query_brightness(cur_out, levels_out);
}

static int platform_kbl_get(G7_APPLE_KBL_BRIGHTNESS *out) {
    return mock_kbl_get(out);
}

static int platform_kbl_set(ULONG level) {
    return mock_kbl_set(level);
}

#else /* Real Windows x64 NT 6.0-6.3 implementation */

static int platform_check_os(DWORD *maj, DWORD *min, DWORD *bld) {
    GXP_OS_INFO os;
    gxp_os_query(&os);
    if (maj) *maj = os.major;
    if (min) *min = os.minor;
    if (bld) *bld = os.build;
    return gxp_os_is_supported_nt6(&os);
}

static void platform_query_acpi_power(G7_ACPI_POWER_INFO *out) {
    SYSTEM_POWER_STATUS sps;
    g7p_zero(out, (unsigned int)sizeof(*out));
    out->ac_online = -1;
    out->batt_pct  = -1;
    out->charging  = -1;
    out->life_sec  = 0xFFFFFFFFu;
    if (!GetSystemPowerStatus(&sps)) {
        return;
    }
    out->available = 1;
    if (sps.ACLineStatus == 0u || sps.ACLineStatus == 1u) {
        out->ac_online = (int)sps.ACLineStatus;
    }
    if (sps.BatteryLifePercent <= 100u) {
        out->batt_pct = (int)sps.BatteryLifePercent;
    }
    if ((sps.BatteryFlag & 128u) != 0u) {
        out->no_battery = 1;
    }
    if (sps.BatteryFlag != 255u) {
        out->charging = ((sps.BatteryFlag & 8u) != 0u) ? 1 : 0;
        out->critical = ((sps.BatteryFlag & 4u) != 0u) ? 1 : 0;
    }
    out->life_sec = sps.BatteryLifeTime;
}

static void platform_query_smc(G7_SMC_INFO *out) {
    HANDLE h;
    GXP_INFO info;
    GXP_BOARD_CAPS bcaps;
    BYTE raw[32];
    DWORD got = 0u;

    g7p_zero(out, (unsigned int)sizeof(*out));
    h = CreateFileA(GXP_PATH, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        out->status_code = 1;
        return;
    }
    g7p_zero(&info, (unsigned int)sizeof(info));
    if (DeviceIoControl(h, GXP_IOCTL_INFO, NULL, 0u, &info, (DWORD)sizeof(info), &got, NULL) &&
        got == (DWORD)sizeof(info) && info.version == GXP_VERSION && info.size == sizeof(info)) {
        out->caps = info.capabilities;
    }
    g7p_zero(&bcaps, (unsigned int)sizeof(bcaps));
    got = 0u;
    if (DeviceIoControl(h, GXP_IOCTL_BOARD_CAPS, NULL, 0u, &bcaps, (DWORD)sizeof(bcaps), &got, NULL) &&
        got == (DWORD)sizeof(bcaps) && bcaps.version == GXP_VERSION && bcaps.size == sizeof(bcaps)) {
        apply_board_caps_to_smc(out, bcaps.fan_count, bcaps.board_caps);
    } else if (info.version == GXP_VERSION && info.size == sizeof(info)) {
        const GXP_BOARD_DESC *bd = GxpLookupBoard(info.chip, info.board);
        if (bd != NULL) {
            apply_board_caps_to_smc(out, (ULONG)bd->fan_count, (ULONG)bd->board_caps);
        }
    }
    g7p_zero(&info, (unsigned int)sizeof(info));
    g7p_zero(&bcaps, (unsigned int)sizeof(bcaps));

    g7p_zero(raw, (unsigned int)sizeof(raw));
    got = 0u;
    if (!DeviceIoControl(h, GXP_IOCTL_SMC, NULL, 0u, raw, (DWORD)sizeof(raw), &got, NULL) ||
        got != (DWORD)sizeof(raw)) {
        CloseHandle(h);
        out->status_code = 2;
        return;
    }
    CloseHandle(h);
    (void)validate_g9sm_record(raw, out);
}

static int platform_query_dxp_panel(GXP_PANEL_STATUS *out) {
    HANDLE h;
    DWORD got = 0u;
    BOOL ok;

    g7p_zero(out, (unsigned int)sizeof(*out));
    h = CreateFileA(GXP_PATH, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    ok = DeviceIoControl(h, GXP_IOCTL_PANEL_STATUS, NULL, 0u,
                         out, (DWORD)sizeof(*out), &got, NULL);
    CloseHandle(h);
    return ok && got == (DWORD)sizeof(*out) &&
           out->version == GXP_PANEL_ABI_VERSION &&
           out->size == sizeof(*out);
}

static int platform_step_dxp_panel(ULONG dir, GXP_PANEL_STATUS *out) {
    HANDLE h;
    GXP_PANEL_STEP_REQ req;
    DWORD got = 0u;
    BOOL ok;

    if (dir != GXP_PANEL_STEP_UP && dir != GXP_PANEL_STEP_DOWN) {
        return 0;
    }
    g7p_zero(&req, (unsigned int)sizeof(req));
    g7p_zero(out, (unsigned int)sizeof(*out));
    req.version   = GXP_PANEL_ABI_VERSION;
    req.size      = (ULONG)sizeof(req);
    req.direction = dir;
    req.reserved  = 0u;

    h = CreateFileA(GXP_PATH, GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    ok = DeviceIoControl(h, GXP_IOCTL_PANEL_STEP, &req, (DWORD)sizeof(req),
                         out, (DWORD)sizeof(*out), &got, NULL);
    CloseHandle(h);
    return ok && got == (DWORD)sizeof(*out) &&
           out->version == GXP_PANEL_ABI_VERSION &&
           out->size == sizeof(*out);
}

static int platform_lcd_query_levels(BYTE levels[256], int *count_out) {
    HANDLE h;
    DWORD got = 0u;
    BOOL ok;

    *count_out = 0;
    h = CreateFileA("\\\\.\\LCD", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    ok = DeviceIoControl(h, IOCTL_VIDEO_QUERY_SUPPORTED_BRIGHTNESS, NULL, 0u,
                         levels, 256u, &got, NULL);
    CloseHandle(h);
    if (!ok || got == 0u || got > 256u) {
        return 0;
    }
    *count_out = (int)got;
    return 1;
}

static int platform_lcd_query_brightness(G7_DISPLAY_BRIGHTNESS *out) {
    HANDLE h;
    DWORD got = 0u;
    BOOL ok;

    g7p_zero(out, (unsigned int)sizeof(*out));
    h = CreateFileA("\\\\.\\LCD", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    ok = DeviceIoControl(h, IOCTL_VIDEO_QUERY_DISPLAY_BRIGHTNESS, NULL, 0u,
                         out, (DWORD)sizeof(*out), &got, NULL);
    CloseHandle(h);
    return ok && got == (DWORD)sizeof(*out);
}

static int platform_lcd_set_brightness(BYTE pct) {
    HANDLE h;
    G7_DISPLAY_BRIGHTNESS req;
    DWORD got = 0u;
    BOOL ok;

    if (pct > 100u) {
        return 0;
    }
    req.ucDisplayPolicy = DISPLAYPOLICY_BOTH;
    req.ucACBrightness  = pct;
    req.ucDCBrightness  = pct;

    h = CreateFileA("\\\\.\\LCD", GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    ok = DeviceIoControl(h, IOCTL_VIDEO_SET_DISPLAY_BRIGHTNESS,
                         &req, (DWORD)sizeof(req), NULL, 0u, &got, NULL);
    CloseHandle(h);
    return ok ? 1 : 0;
}

static int platform_wmi_query_brightness(int *cur_out, int *levels_out) {
    HRESULT hr;
    IWbemLocator *loc = NULL;
    IWbemServices *svc = NULL;
    IEnumWbemClassObject *en = NULL;
    IWbemClassObject *obj = NULL;
    ULONG ret = 0u;
    int ok = 0;

    *cur_out    = -1;
    *levels_out = 0;

    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
        return 0;
    }
    int need_uninit = SUCCEEDED(hr);

    hr = CoCreateInstance(&CLSID_WbemLocator, NULL, CLSCTX_INPROC_SERVER,
                          &IID_IWbemLocator, (void **)&loc);
    if (SUCCEEDED(hr) && loc != NULL) {
        BSTR ns = SysAllocString(L"ROOT\\WMI");
        if (ns != NULL) {
            hr = IWbemLocator_ConnectServer(loc, ns, NULL, NULL, NULL, 0, NULL, NULL, &svc);
            SysFreeString(ns);
        }
    }
    if (SUCCEEDED(hr) && svc != NULL) {
        (void)CoSetProxyBlanket((IUnknown *)svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, NULL,
                                RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE,
                                NULL, EOAC_NONE);
        BSTR lang = SysAllocString(L"WQL");
        BSTR qry  = SysAllocString(L"SELECT CurrentBrightness, Levels FROM WmiMonitorBrightness");
        if (lang && qry) {
            hr = IWbemServices_ExecQuery(svc, lang, qry,
                                         WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                         NULL, &en);
        }
        if (lang) SysFreeString(lang);
        if (qry)  SysFreeString(qry);
    }
    if (SUCCEEDED(hr) && en != NULL) {
        hr = IEnumWbemClassObject_Next(en, 3000, 1u, &obj, &ret);
        if (hr == WBEM_S_NO_ERROR && ret == 1u && obj != NULL) {
            VARIANT v_cur, v_lvls;
            VariantInit(&v_cur);
            VariantInit(&v_lvls);
            if (SUCCEEDED(IWbemClassObject_Get(obj, L"CurrentBrightness", 0, &v_cur, NULL, NULL))) {
                if (v_cur.vt == VT_UI1) {
                    *cur_out = (int)v_cur.bVal;
                    ok = 1;
                } else if (v_cur.vt == VT_I4) {
                    *cur_out = (int)v_cur.lVal;
                    ok = 1;
                }
            }
            if (SUCCEEDED(IWbemClassObject_Get(obj, L"Levels", 0, &v_lvls, NULL, NULL))) {
                if ((v_lvls.vt & VT_ARRAY) != 0 && v_lvls.parray != NULL) {
                    LONG lb = 0, ub = -1;
                    if (SUCCEEDED(SafeArrayGetLBound(v_lvls.parray, 1u, &lb)) &&
                        SUCCEEDED(SafeArrayGetUBound(v_lvls.parray, 1u, &ub)) &&
                        ub >= lb) {
                        *levels_out = (int)(ub - lb + 1);
                    }
                }
            }
            VariantClear(&v_cur);
            VariantClear(&v_lvls);
            IWbemClassObject_Release(obj);
        }
        IEnumWbemClassObject_Release(en);
    }
    if (svc) IWbemServices_Release(svc);
    if (loc) IWbemLocator_Release(loc);
    if (need_uninit) CoUninitialize();
    return ok;
}

static int platform_kbl_get(G7_APPLE_KBL_BRIGHTNESS *out) {
    HANDLE h;
    DWORD got = 0u;
    BOOL ok;

    g7p_zero(out, (unsigned int)sizeof(*out));
    h = CreateFileA(G7_APPLE_KBL_DEV_PATH, GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    ok = DeviceIoControl(h, G7_IOCTL_APPLE_KBL_GET, NULL, 0u,
                         out, (DWORD)sizeof(*out), &got, NULL);
    CloseHandle(h);
    return ok && got == (DWORD)sizeof(*out);
}

static int platform_kbl_set(ULONG level) {
    HANDLE h;
    G7_APPLE_KBL_BRIGHTNESS req;
    DWORD got = 0u;
    BOOL ok;

    if (level > G7_KBL_MAX_LEVEL) {
        return 0;
    }
    req.Brightness    = level;
    req.MaxBrightness = G7_KBL_MAX_LEVEL;
    h = CreateFileA(G7_APPLE_KBL_DEV_PATH, GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    ok = DeviceIoControl(h, G7_IOCTL_APPLE_KBL_SET, &req, (DWORD)sizeof(req),
                         NULL, 0u, &got, NULL);
    CloseHandle(h);
    return ok ? 1 : 0;
}

#endif /* G7POWER_HOST_TEST */

/* ==========================================================================
 * Subsystem Collectors & Formatters
 * ========================================================================== */

static void collect_brightness(G7_BRIGHTNESS_INFO *out) {
    G7_DISPLAY_BRIGHTNESS db;
    g7p_zero(out, (unsigned int)sizeof(*out));
    out->ac_brightness = -1;
    out->dc_brightness = -1;
    out->wmi_current   = -1;

    if (platform_lcd_query_levels(out->levels, &out->level_count) &&
        platform_lcd_query_brightness(&db)) {
        out->lcd_available = 1;
        out->policy        = (int)db.ucDisplayPolicy;
        out->ac_brightness = (int)db.ucACBrightness;
        out->dc_brightness = (int)db.ucDCBrightness;
    }
    if (platform_wmi_query_brightness(&out->wmi_current, &out->wmi_level_count)) {
        out->wmi_available = 1;
    }
    if (platform_query_dxp_panel(&out->dxp)) {
        out->dxp_available = 1;
    }
}

static void collect_kbd_backlight(G7_KBL_INFO *out) {
    G7_APPLE_KBL_BRIGHTNESS raw;
    g7p_zero(out, (unsigned int)sizeof(*out));
    if (!platform_kbl_get(&raw)) {
        return;
    }
    if (raw.MaxBrightness == 0u || raw.MaxBrightness > G7_KBL_MAX_LEVEL ||
        raw.Brightness > raw.MaxBrightness) {
        return;
    }
    out->available  = 1;
    out->level      = raw.Brightness;
    out->max_level  = raw.MaxBrightness;
    out->on_cycles  = (G7_KBL_FPWM_TOTAL_CYCLES * raw.Brightness) / raw.MaxBrightness;
    out->off_cycles = G7_KBL_FPWM_TOTAL_CYCLES - out->on_cycles;
}

static void print_battery_section(const G7_ACPI_POWER_INFO *acpi, const G7_SMC_INFO *smc) {
    int battery_expected = 1;
    if (smc->board_known && !smc->has_battery) {
        battery_expected = 0;
    } else if (!smc->board_known && acpi->available && acpi->no_battery) {
        battery_expected = 0;
    }

    if (smc->board_known) {
        g7p_kv_str("board.form_factor", smc->has_battery ? "laptop" : "desktop");
    }
    g7p_kv_str("battery.expected", battery_expected ? "yes" : "no");

    if (!acpi->available) {
        g7p_kv_str("acpi.power", "unavailable");
    } else {
        g7p_kv_str("acpi.ac",
                   acpi->ac_online == 1 ? "online" : (acpi->ac_online == 0 ? "offline" : "unknown"));
        g7p_kv_str("acpi.battery_present", acpi->no_battery ? "no" : "yes");
        if (acpi->batt_pct >= 0) {
            g7p_kv_i32("acpi.battery_pct", acpi->batt_pct);
        } else {
            g7p_kv_str("acpi.battery_pct", battery_expected ? "unknown" : "not_applicable");
        }
        g7p_kv_str("acpi.charging",
                   acpi->charging == 1 ? "yes" : (acpi->charging == 0 ? "no" : "unknown"));
        g7p_kv_str("acpi.critical", acpi->critical ? "yes" : "no");
    }

    if (smc->valid) {
        g7p_kv_str("smc.status", "ok");
        g7p_kv_u32("smc.seq", smc->seq);
        g7p_kv_hex4("smc.valid_mask", smc->valid_mask);
        if (smc->ac_online >= 0) {
            g7p_kv_str("smc.ac", smc->ac_online ? "online" : "offline");
        }
        if (smc->batt_pct >= 0) {
            g7p_kv_i32("smc.battery_pct", smc->batt_pct);
        }
        if (smc->charging >= 0) {
            g7p_kv_str("smc.charging", smc->charging ? "yes" : "no");
        }
        if (smc->valid_mask & 0x0010u) {
            g7p_kv_i32("smc.soc_temp_decic", smc->soc_temp_decic);
        }
        if (smc->valid_mask & 0x0020u) {
            g7p_kv_i32("smc.batt_temp_decic", smc->batt_temp_decic);
        }
        if (smc->valid_mask & 0x0040u) {
            g7p_kv_u32("smc.fan0_rpm", smc->fan0_rpm);
        }
        if (smc->valid_mask & 0x0080u) {
            g7p_kv_u32("smc.fan1_rpm", smc->fan1_rpm);
        }
        if (acpi->available && acpi->ac_online >= 0 && smc->ac_online >= 0) {
            g7p_kv_str("power.ac_agreement",
                       (acpi->ac_online == smc->ac_online) ? "match" : "mismatch");
        }
    } else {
        const char *tok = "unavailable";
        if (smc->status_code == 2) tok = "ioctl_error";
        else if (smc->status_code == 3) tok = "invalid_record";
        else if (smc->status_code == 4) tok = "range_error";
        g7p_kv_str("smc.status", tok);
    }
}

static void print_brightness_section(const G7_BRIGHTNESS_INFO *b, int panel_expected) {
    if (b->lcd_available) {
        g7p_kv_str("brightness.lcd", "ok");
        g7p_kv_i32("brightness.lcd_levels", b->level_count);
        g7p_kv_i32("brightness.lcd_ac_pct", b->ac_brightness);
        g7p_kv_i32("brightness.lcd_dc_pct", b->dc_brightness);
    } else {
        g7p_kv_str("brightness.lcd", panel_expected ? "unavailable" : "not_applicable");
    }

    if (b->wmi_available) {
        g7p_kv_str("brightness.wmi", "ok");
        g7p_kv_i32("brightness.wmi_current_pct", b->wmi_current);
        g7p_kv_i32("brightness.wmi_levels", b->wmi_level_count);
    } else {
        g7p_kv_str("brightness.wmi", panel_expected ? "unavailable" : "not_applicable");
    }

    if (b->dxp_available && (b->dxp.flags & GXP_PANEL_FLAG_LIVE) != 0u) {
        g7p_kv_str("panel.dxp1", "live");
        g7p_kv_u32("panel.refresh_hz", b->dxp.refresh_hz);
        g7p_kv_u32("panel.brightness_nits", b->dxp.brightness_nits);
    } else {
        g7p_kv_str("panel.dxp1", panel_expected ? "unavailable" : "not_applicable");
    }
}

static void print_kbd_section(const G7_KBL_INFO *k, int kbl_expected) {
    if (k->available) {
        g7p_kv_str("kbd_backlight.status", "ok");
        g7p_kv_u32("kbd_backlight.level", k->level);
        g7p_kv_u32("kbd_backlight.max", k->max_level);
        g7p_kv_u32("kbd_backlight.fpwm_on", k->on_cycles);
        g7p_kv_u32("kbd_backlight.fpwm_off", k->off_cycles);
    } else {
        g7p_kv_str("kbd_backlight.status", kbl_expected ? "unavailable" : "not_applicable");
    }
}

static void print_usage(void) {
    g7p_out("Glass7 Power, Brightness, Battery & Keyboard Backlight Utility v" G7PWR_VERSION_STR "\n");
    g7p_out("Usage:\n");
    g7p_out("  G7POWER_WMI.EXE /probe                  Full read-only power/brightness/kbd probe\n");
    g7p_out("  G7POWER_WMI.EXE /battery                Query ACPI + G9SM battery and AC status\n");
    g7p_out("  G7POWER_WMI.EXE /get-brightness         Query _BCL/_BQC, WMI and DXP1 brightness\n");
    g7p_out("  G7POWER_WMI.EXE /set-brightness:0..100  Set native panel brightness percentage\n");
    g7p_out("  G7POWER_WMI.EXE /panel-step:up|down     Step DXP1 panel brightness by +/-25 nits\n");
    g7p_out("  G7POWER_WMI.EXE /get-kbd-bl             Query keyboard backlight (0..255)\n");
    g7p_out("  G7POWER_WMI.EXE /set-kbd-bl:0..255      Set keyboard backlight level\n");
    g7p_out("  G7POWER_WMI.EXE /version | /help\n");
}

static void print_os_version(int supported, DWORD maj, DWORD min, DWORD bld) {
    g7p_kv_str("os.supported", supported ? "yes" : "no");
    g7p_out("os.version=");
    g7p_out_u32(maj);
    g7p_out(".");
    g7p_out_u32(min);
    g7p_out(".");
    g7p_out_u32(bld);
    g7p_out("\n");
}

int g7power_main(int argc, char **argv) {
    enum {
        ACT_PROBE = 0,
        ACT_BATTERY,
        ACT_GET_BRIGHT,
        ACT_SET_BRIGHT,
        ACT_PANEL_STEP,
        ACT_GET_KBL,
        ACT_SET_KBL,
        ACT_HELP,
        ACT_VERSION
    } action = ACT_PROBE;
    ULONG target_val = 0u;
    int   action_set = 0;

    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        const char *rest = NULL;
        if (!arg || arg[0] == '\0') {
            return EXIT_USAGE;
        }
        if (arg[0] == '/' || arg[0] == '-') {
            const char *opt = arg + 1;
            if (opt[0] == '-') {
                ++opt;
            }
            if (str_ieq(opt, "help") || str_ieq(opt, "h") || str_ieq(opt, "?")) {
                action = ACT_HELP;
                action_set = 1;
            } else if (str_ieq(opt, "version")) {
                action = ACT_VERSION;
                action_set = 1;
            } else if (str_ieq(opt, "probe")) {
                if (action_set) return EXIT_USAGE;
                action = ACT_PROBE;
                action_set = 1;
            } else if (str_ieq(opt, "battery")) {
                if (action_set) return EXIT_USAGE;
                action = ACT_BATTERY;
                action_set = 1;
            } else if (str_ieq(opt, "get-brightness")) {
                if (action_set) return EXIT_USAGE;
                action = ACT_GET_BRIGHT;
                action_set = 1;
            } else if (str_iprefix(opt, "set-brightness:", &rest) ||
                       str_iprefix(opt, "set-brightness=", &rest)) {
                if (action_set || !parse_u32_bounded(rest, 0u, 100u, &target_val)) {
                    g7p_err("error=invalid_brightness_range\n");
                    return EXIT_USAGE;
                }
                action = ACT_SET_BRIGHT;
                action_set = 1;
            } else if (str_iprefix(opt, "panel-step:", &rest) ||
                       str_iprefix(opt, "panel-step=", &rest)) {
                if (action_set) return EXIT_USAGE;
                if (str_ieq(rest, "up")) {
                    target_val = GXP_PANEL_STEP_UP;
                } else if (str_ieq(rest, "down")) {
                    target_val = GXP_PANEL_STEP_DOWN;
                } else {
                    g7p_err("error=invalid_panel_step\n");
                    return EXIT_USAGE;
                }
                action = ACT_PANEL_STEP;
                action_set = 1;
            } else if (str_ieq(opt, "get-kbd-bl")) {
                if (action_set) return EXIT_USAGE;
                action = ACT_GET_KBL;
                action_set = 1;
            } else if (str_iprefix(opt, "set-kbd-bl:", &rest) ||
                       str_iprefix(opt, "set-kbd-bl=", &rest)) {
                if (action_set || !parse_u32_bounded(rest, 0u, G7_KBL_MAX_LEVEL, &target_val)) {
                    g7p_err("error=invalid_kbd_backlight_range\n");
                    return EXIT_USAGE;
                }
                action = ACT_SET_KBL;
                action_set = 1;
            } else {
                g7p_err("error=unknown_argument\n");
                return EXIT_USAGE;
            }
        } else {
            g7p_err("error=unexpected_positional_argument\n");
            return EXIT_USAGE;
        }
    }

    if (action == ACT_HELP) {
        print_usage();
        return EXIT_OK;
    }
    if (action == ACT_VERSION) {
        g7p_kv_str("g7power_wmi.version", G7PWR_VERSION_STR);
        return EXIT_OK;
    }

    DWORD os_maj = 0u, os_min = 0u, os_bld = 0u;
    if (!platform_check_os(&os_maj, &os_min, &os_bld)) {
        print_os_version(0, os_maj, os_min, os_bld);
        return EXIT_UNSUPPORTED;
    }
    print_os_version(1, os_maj, os_min, os_bld);

    if (action == ACT_PROBE) {
        G7_ACPI_POWER_INFO acpi;
        G7_SMC_INFO smc;
        G7_BRIGHTNESS_INFO brt;
        G7_KBL_INFO kbl;
        int panel_expected;
        int kbl_expected;

        platform_query_acpi_power(&acpi);
        platform_query_smc(&smc);
        panel_expected = smc.board_known ? smc.has_panel : (!acpi.no_battery);
        kbl_expected   = smc.board_known ? smc.has_kbd_bl : (!acpi.no_battery);

        if (panel_expected) {
            collect_brightness(&brt);
        } else {
            g7p_zero(&brt, (unsigned int)sizeof(brt));
            brt.ac_brightness = -1;
            brt.dc_brightness = -1;
            brt.wmi_current   = -1;
        }
        if (kbl_expected) {
            collect_kbd_backlight(&kbl);
        } else {
            g7p_zero(&kbl, (unsigned int)sizeof(kbl));
        }

        print_battery_section(&acpi, &smc);
        print_brightness_section(&brt, panel_expected);
        print_kbd_section(&kbl, kbl_expected);

        if (smc.status_code == 3 || smc.status_code == 4) {
            return EXIT_DATA_ERROR;
        }
        if (!acpi.available && !smc.valid && !brt.lcd_available && !brt.dxp_available) {
            return EXIT_UNAVAILABLE;
        }
        g7p_kv_str("probe.result", "pass");
        return EXIT_OK;
    }

    if (action == ACT_BATTERY) {
        G7_ACPI_POWER_INFO acpi;
        G7_SMC_INFO smc;
        platform_query_acpi_power(&acpi);
        platform_query_smc(&smc);
        print_battery_section(&acpi, &smc);
        if (smc.status_code == 3 || smc.status_code == 4) {
            return EXIT_DATA_ERROR;
        }
        return (acpi.available || smc.valid) ? EXIT_OK : EXIT_UNAVAILABLE;
    }

    if (action == ACT_GET_BRIGHT) {
        G7_SMC_INFO smc;
        G7_BRIGHTNESS_INFO brt;
        int panel_expected;
        platform_query_smc(&smc);
        panel_expected = smc.board_known ? smc.has_panel : 1;
        if (!panel_expected) {
            g7p_zero(&brt, (unsigned int)sizeof(brt));
            brt.ac_brightness = -1;
            brt.dc_brightness = -1;
            brt.wmi_current   = -1;
            print_brightness_section(&brt, 0);
            return EXIT_OK;
        }
        collect_brightness(&brt);
        print_brightness_section(&brt, 1);
        return (brt.lcd_available || brt.wmi_available || brt.dxp_available)
                   ? EXIT_OK : EXIT_UNAVAILABLE;
    }

    if (action == ACT_SET_BRIGHT) {
        G7_SMC_INFO smc;
        G7_DISPLAY_BRIGHTNESS rb;
        platform_query_smc(&smc);
        if (smc.board_known && !smc.has_panel) {
            g7p_kv_str("brightness.set", "not_applicable");
            return EXIT_UNAVAILABLE;
        }
        if (!platform_lcd_set_brightness((BYTE)target_val)) {
            g7p_kv_str("brightness.set", "failed");
            return EXIT_IO_ERROR;
        }
        g7p_kv_str("brightness.set", "ok");
        g7p_kv_u32("brightness.requested_pct", target_val);
        if (platform_lcd_query_brightness(&rb)) {
            g7p_kv_u32("brightness.readback_ac_pct", (ULONG)rb.ucACBrightness);
            g7p_kv_u32("brightness.readback_dc_pct", (ULONG)rb.ucDCBrightness);
        }
        return EXIT_OK;
    }

    if (action == ACT_PANEL_STEP) {
        G7_SMC_INFO smc;
        GXP_PANEL_STATUS st;
        platform_query_smc(&smc);
        if (smc.board_known && !smc.has_panel) {
            g7p_kv_str("panel.step", "not_applicable");
            return EXIT_UNAVAILABLE;
        }
        if (!platform_step_dxp_panel(target_val, &st)) {
            g7p_kv_str("panel.step", "failed");
            return EXIT_IO_ERROR;
        }
        g7p_kv_str("panel.step", "ok");
        g7p_kv_u32("panel.brightness_nits", st.brightness_nits);
        g7p_kv_u32("panel.refresh_hz", st.refresh_hz);
        return EXIT_OK;
    }

    if (action == ACT_GET_KBL) {
        G7_SMC_INFO smc;
        G7_KBL_INFO kbl;
        int kbl_expected;
        platform_query_smc(&smc);
        kbl_expected = smc.board_known ? smc.has_kbd_bl : 1;
        if (!kbl_expected) {
            g7p_zero(&kbl, (unsigned int)sizeof(kbl));
            print_kbd_section(&kbl, 0);
            return EXIT_OK;
        }
        collect_kbd_backlight(&kbl);
        print_kbd_section(&kbl, 1);
        return kbl.available ? EXIT_OK : EXIT_UNAVAILABLE;
    }

    if (action == ACT_SET_KBL) {
        G7_SMC_INFO smc;
        G7_KBL_INFO rb;
        platform_query_smc(&smc);
        if (smc.board_known && !smc.has_kbd_bl) {
            g7p_kv_str("kbd_backlight.set", "not_applicable");
            return EXIT_UNAVAILABLE;
        }
        if (!platform_kbl_set(target_val)) {
            g7p_kv_str("kbd_backlight.set", "failed");
            return EXIT_IO_ERROR;
        }
        g7p_kv_str("kbd_backlight.set", "ok");
        g7p_kv_u32("kbd_backlight.requested", target_val);
        collect_kbd_backlight(&rb);
        print_kbd_section(&rb, 1);
        return EXIT_OK;
    }

    return EXIT_USAGE;
}

#if defined(G7POWER_FREESTANDING) && !defined(G7POWER_HOST_TEST)
static char  g_cmd_buf[1024];
static char *g_cmd_argv[32];

void entry(void);
static const PVOID g_G7PowerRelocAnchor __attribute__((used)) = (PVOID)(ULONG_PTR)entry;

void entry(void) {
    const char *p = GetCommandLineA();
    int argc = 0;
    unsigned int pos = 0u;

    g7p_zero(g_cmd_buf, (unsigned int)sizeof(g_cmd_buf));
    while (p && *p && argc < 32) {
        int in_quote = 0;
        while (*p == ' ' || *p == '\t') {
            ++p;
        }
        if (*p == '\0') {
            break;
        }
        if (pos + 1u >= (unsigned int)sizeof(g_cmd_buf)) {
            ExitProcess((UINT)EXIT_USAGE);
        }
        g_cmd_argv[argc++] = &g_cmd_buf[pos];
        while (*p) {
            if (*p == '"') {
                in_quote = !in_quote;
                ++p;
                continue;
            }
            if (!in_quote && (*p == ' ' || *p == '\t')) {
                break;
            }
            if (pos + 1u >= (unsigned int)sizeof(g_cmd_buf)) {
                ExitProcess((UINT)EXIT_USAGE);
            }
            g_cmd_buf[pos++] = *p++;
        }
        g_cmd_buf[pos++] = '\0';
    }
    ExitProcess((UINT)g7power_main(argc, g_cmd_argv));
}
#elif !defined(G7POWER_HOST_TEST)
int main(int argc, char **argv) {
    return g7power_main(argc, argv);
}
#endif
