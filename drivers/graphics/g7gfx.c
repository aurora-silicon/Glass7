/*
 * Glass7 Shared NT 6.0-6.3 AMD64 Guest Display & Graphics Utility (G7GFX.EXE)
 *
 * Single native AMD64 (PE32+) binary for Windows Vista SP2 (NT 6.0),
 * Windows 7 SP1 (NT 6.1), and Windows 8.1 (NT 6.3).
 *
 * Scope & safety contract:
 * - Freestanding PE32+ (-nostdlib, zero CRT), Windows Vista SP2 import floor.
 * - Zero Ring-3 port I/O, zero direct physical/BIOS memory reads, zero inbox
 *   display driver modifications, zero raw desktop captures.
 * - Guest display functions operate through standard Win32 Display/GDI APIs
 *   on the active PnP display stack (inbox or Glass7 XDDM on Vista/7,
 *   inbox WDDM on Windows 8.1).
 * - AGX acceleration status and firmware-owned DCP panel telemetry are probed
 *   strictly read-only through \\.\Glass7 (GXP_IOCTL_INFO, GXP_IOCTL_PANEL_STATUS)
 *   and kept explicitly separated from guest display functions. GPU identity is
 *   never faked.
 * - Temporary mode switching always runs CDS_TEST first, arms a console-ctrl
 *   auto-revert guard, validates live geometry + DWM-safe probe-window readback,
 *   and auto-reverts unless both /persist and interactive 'Y' confirmation occur.
 */

#ifndef G7GFX_HOST_TEST
#ifndef WINVER
#define WINVER       0x0600
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "gxp.h"
#include "gxp_boards.h"
#include "gxp_os.h"
#include "panel_abi.h"
typedef char g7gfx_assert_ptr_64[(sizeof(void *) == 8u) ? 1 : -1];
#else
#include <windows.h>
#include "gxp.h"
#include "gxp_boards.h"
#include "gxp_os.h"
#include "panel_abi.h"
#endif

#include "g7gfx_abi.h"

#define MAX_OUT_PATH            240u
#define REPORT_CAP              32768u
#define MAX_ENUM_MODES          512u
#define PROBE_WND_CLASS         "G7GfxProbeSurfaceWnd"
#define PROBE_BG_COLOR          RGB(16u, 24u, 32u)

#define REG_PATH_MININT         "SYSTEM\\CurrentControlSet\\Control\\MiniNT"
#define REG_PATH_PCI_ENUM       "SYSTEM\\CurrentControlSet\\Enum\\PCI"
#define REG_PATH_DEVICEMAP_VID  "HARDWARE\\DEVICEMAP\\VIDEO"

#ifndef SM_CLEANBOOT
#define SM_CLEANBOOT            67
#endif
#ifndef SM_CMONITORS
#define SM_CMONITORS            80
#endif
#ifndef SM_MOUSEPRESENT
#define SM_MOUSEPRESENT         19
#endif
#ifndef VREFRESH
#define VREFRESH                116
#endif
#ifndef WS_EX_NOACTIVATE
#define WS_EX_NOACTIVATE        0x08000000u
#endif
#ifndef WS_EX_TOOLWINDOW
#define WS_EX_TOOLWINDOW        0x00000080u
#endif
#ifndef WS_EX_TOPMOST
#define WS_EX_TOPMOST           0x00000008u
#endif
#ifndef SW_SHOWNA
#define SW_SHOWNA               8
#endif
#ifndef PM_REMOVE
#define PM_REMOVE               0x0001u
#endif
#ifndef WM_ERASEBKGND
#define WM_ERASEBKGND           0x0014u
#endif
#ifndef DISPLAY_DEVICE_PRIMARY_DEVICE
#define DISPLAY_DEVICE_PRIMARY_DEVICE 0x00000004u
#endif
#ifndef ENUM_CURRENT_SETTINGS
#define ENUM_CURRENT_SETTINGS   ((DWORD)-1)
#endif
#ifndef ENUM_REGISTRY_SETTINGS
#define ENUM_REGISTRY_SETTINGS  ((DWORD)-2)
#endif
#ifndef CDS_UPDATEREGISTRY
#define CDS_UPDATEREGISTRY      0x00000001u
#endif
#ifndef CDS_TEST
#define CDS_TEST                0x00000002u
#endif
#ifndef DISP_CHANGE_SUCCESSFUL
#define DISP_CHANGE_SUCCESSFUL  0
#endif
#ifndef DISP_CHANGE_RESTART
#define DISP_CHANGE_RESTART     1
#endif
#ifndef DISP_CHANGE_FAILED
#define DISP_CHANGE_FAILED      (-1)
#endif
#ifndef DISP_CHANGE_BADMODE
#define DISP_CHANGE_BADMODE     (-2)
#endif
#ifndef DISP_CHANGE_NOTUPDATED
#define DISP_CHANGE_NOTUPDATED  (-3)
#endif
#ifndef DISP_CHANGE_BADFLAGS
#define DISP_CHANGE_BADFLAGS    (-4)
#endif
#ifndef DISP_CHANGE_BADPARAM
#define DISP_CHANGE_BADPARAM    (-5)
#endif
#ifndef CLR_INVALID
#define CLR_INVALID             0xFFFFFFFFu
#endif
#ifndef ERROR_FILE_NOT_FOUND
#define ERROR_FILE_NOT_FOUND    2u
#endif
#ifndef ERROR_PATH_NOT_FOUND
#define ERROR_PATH_NOT_FOUND    3u
#endif
#ifndef ERROR_ACCESS_DENIED
#define ERROR_ACCESS_DENIED     5u
#endif
#ifndef ERROR_NOT_SUPPORTED
#define ERROR_NOT_SUPPORTED     50u
#endif
#ifndef CTRL_C_EVENT
#define CTRL_C_EVENT            0u
#endif
#ifndef CTRL_BREAK_EVENT
#define CTRL_BREAK_EVENT        1u
#endif
#ifndef CTRL_CLOSE_EVENT
#define CTRL_CLOSE_EVENT        2u
#endif
#ifndef CTRL_LOGOFF_EVENT
#define CTRL_LOGOFF_EVENT       5u
#endif
#ifndef CTRL_SHUTDOWN_EVENT
#define CTRL_SHUTDOWN_EVENT     6u
#endif

typedef enum {
    CMD_STATUS = 0,
    CMD_MODES,
    CMD_TEST,
    CMD_EXERCISE,
    CMD_SURFACE,
    CMD_AGX,
    CMD_VERSION,
    CMD_HELP
} AppCommand;

typedef struct {
    AppCommand cmd;
    int        bad_args;
    int        allow_safemode;
    int        dryrun;
    int        probe;
    int        persist;
    int        require_accel;
    int        has_out;
    DWORD      timeout_sec;
    DWORD      hold_ms;
    DWORD      max_w;
    DWORD      max_h;
    DWORD      req_w;
    DWORD      req_h;
    DWORD      req_bpp;
    DWORD      req_hz;
    char       out_path[MAX_OUT_PATH];
} AppConfig;

typedef struct {
    char  *data;
    DWORD  len;
    DWORD  cap;
    int    overflow;
} StrBuf;

typedef struct {
    const char *bridge_state;
    DWORD       bridge_error;
    const char *bridge_board;
    const char *agx_cap_advertised;
    const char *agx_accel_state;
    const char *agx_gpu_identity;
    const char *agx_render_path;
    const char *panel_dxp1_state;
    DWORD       panel_refresh_hz;
    DWORD       panel_brightness_nits;
} AgxBoundaryState;

typedef struct {
    GXP_OS_INFO os;
    const char *os_edition;
    const char *display_model;
    const char *manifest_ver_match;
    const char *is_winpe;
    int         safe_mode;
    const char *safe_mode_class;
    int         monitors;

    int         disp_w;
    int         disp_h;
    int         disp_bpp;
    int         disp_vrefresh;
    int         dpi_x;
    int         dpi_y;
    DWORD       scale_pct;
    int         metric_cx;
    int         metric_cy;

    DWORD       adapter_count;
    int         primary_found;
    char        primary_dev_name[32];
    DWORD       primary_state_flags;
    char        primary_dev_key_hklm[256];
    const char *display_driver_class;
    const char *installed_drivers_class;

    int         pci_1234_found;
    const char *pci_1234_service;
    DWORD       pci_1234_config_flags;

    int         inbox_vga_sys;
    int         inbox_vgapnp_sys;
    int         inbox_vgasave_sys;
    int         inbox_framebuf_dll;
    int         inbox_basicdisplay_sys;
    int         inbox_basicrender_sys;
    int         inbox_recovery_ok;

    DWORD       enum_total;
    DWORD       highres_direct_count;
    int         has_half_retina;
    int         has_native_retina;
    DEVMODEA    max_direct_mode;
    int         has_max_direct;

    AgxBoundaryState agx;

    int         pass;
    const char *reason;
} DisplayState;

/* Static storage keeps all kernel/Win32 stack frames well below 4 KiB (zero __chkstk_ms). */
static char         g_report_buf[REPORT_CAP];
static DisplayState g_disp_state;
static AppConfig    g_app_cfg;
static DEVMODEA     g_exercise_cands[G7GFX_EXERCISE_MAX_CANDS];
static DEVMODEA     g_saved_dm;
static DEVMODEA     g_reg_before;
static DEVMODEA     g_reg_after;
static DEVMODEA     g_target_dm;
static DEVMODEA     g_live_enum;
static DEVMODEA     g_post_enum;

/* Emergency console-ctrl auto-revert state */
static volatile LONG g_revert_armed;
static volatile LONG g_ctrl_interrupted;
static int           g_revert_has_dev;
static char          g_revert_dev_name[32];
static DEVMODEA      g_revert_dm;
static int           g_revert_has_reg;
static DEVMODEA      g_revert_reg_dm;

static void
ZeroBytes(void *ptr, DWORD count)
{
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    DWORD i;
    for (i = 0u; i < count; i++) {
        p[i] = 0u;
    }
}

static void
CopyBytes(void *dst, const void *src, DWORD count)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    DWORD i;
    for (i = 0u; i < count; i++) {
        d[i] = s[i];
    }
}

static char
AsciiLower(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return (char)(c + ('a' - 'A'));
    }
    return c;
}

static DWORD
StrLenA(const char *s)
{
    DWORD n = 0u;
    if (!s) {
        return 0u;
    }
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static int
StrEqIgnoreCaseA(const char *a, const char *b)
{
    DWORD i = 0u;
    while (a[i] != '\0' && b[i] != '\0') {
        if (AsciiLower(a[i]) != AsciiLower(b[i])) {
            return 0;
        }
        i++;
    }
    return (a[i] == '\0' && b[i] == '\0') ? 1 : 0;
}

static int
StrStartsWithIgnoreCaseA(const char *s, const char *prefix)
{
    DWORD i = 0u;
    while (prefix[i] != '\0') {
        if (s[i] == '\0' || AsciiLower(s[i]) != AsciiLower(prefix[i])) {
            return 0;
        }
        i++;
    }
    return 1;
}

static int
StrContainsIgnoreCaseA(const char *haystack, const char *needle)
{
    DWORD i;
    DWORD nlen = StrLenA(needle);
    if (nlen == 0u) {
        return 1;
    }
    for (i = 0u; haystack[i] != '\0'; i++) {
        DWORD j = 0u;
        while (j < nlen && haystack[i + j] != '\0' &&
               AsciiLower(haystack[i + j]) == AsciiLower(needle[j])) {
            j++;
        }
        if (j == nlen) {
            return 1;
        }
    }
    return 0;
}

static int
CopyStrSafe(char *dst, DWORD cap, const char *src)
{
    DWORD i = 0u;
    if (cap == 0u) {
        return 0;
    }
    while (src[i] != '\0') {
        if (i + 1u >= cap) {
            dst[i] = '\0';
            return 0;
        }
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
    return 1;
}

static int
AppendStrSafe(char *dst, DWORD cap, const char *src)
{
    DWORD cur = StrLenA(dst);
    if (cur >= cap) {
        return 0;
    }
    return CopyStrSafe(dst + cur, cap - cur, src);
}

static int
ParseU32(const char *s, DWORD *outVal)
{
    DWORD v = 0u;
    DWORD i = 0u;
    if (!s || s[0] == '\0') {
        return 0;
    }
    while (s[i] != '\0') {
        DWORD digit;
        if (s[i] < '0' || s[i] > '9') {
            return 0;
        }
        digit = (DWORD)(s[i] - '0');
        if (v > (0xFFFFFFFFu - digit) / 10u) {
            return 0;
        }
        v = v * 10u + digit;
        i++;
    }
    *outVal = v;
    return 1;
}

static void
BufInit(StrBuf *b, char *storage, DWORD cap)
{
    b->data = storage;
    b->len = 0u;
    b->cap = cap;
    b->overflow = 0;
    if (cap > 0u) {
        b->data[0] = '\0';
    }
}

static void
BufPutChar(StrBuf *b, char c)
{
    if (b->len + 1u >= b->cap) {
        b->overflow = 1;
        return;
    }
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

static void
BufPutStr(StrBuf *b, const char *s)
{
    DWORD i = 0u;
    if (!s) {
        return;
    }
    while (s[i] != '\0') {
        BufPutChar(b, s[i]);
        i++;
    }
}

static void
BufPutU32(StrBuf *b, DWORD v)
{
    char tmp[12];
    DWORD n = 0u;
    if (v == 0u) {
        BufPutChar(b, '0');
        return;
    }
    while (v > 0u && n < (DWORD)sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u) {
        BufPutChar(b, tmp[--n]);
    }
}

static void
BufPutI32(StrBuf *b, int v)
{
    DWORD mag;
    if (v < 0) {
        BufPutChar(b, '-');
        mag = (DWORD)(-(v + 1)) + 1u;
    } else {
        mag = (DWORD)v;
    }
    BufPutU32(b, mag);
}

static void
BufPutHex32(StrBuf *b, DWORD v)
{
    static const char hex[] = "0123456789ABCDEF";
    int shift;
    BufPutStr(b, "0x");
    for (shift = 28; shift >= 0; shift -= 4) {
        BufPutChar(b, hex[(v >> (unsigned int)shift) & 0xFu]);
    }
}

static void
BufPutMode(StrBuf *b, DWORD w, DWORD h, DWORD bpp, DWORD hz)
{
    BufPutU32(b, w);
    BufPutChar(b, 'x');
    BufPutU32(b, h);
    BufPutChar(b, 'x');
    BufPutU32(b, bpp);
    BufPutChar(b, '@');
    BufPutU32(b, hz);
}

static void
BufPutKVStr(StrBuf *b, const char *k, const char *v)
{
    BufPutStr(b, k);
    BufPutChar(b, '=');
    BufPutStr(b, v ? v : "UNKNOWN");
    BufPutStr(b, "\r\n");
}

static void
BufPutKVU32(StrBuf *b, const char *k, DWORD v)
{
    BufPutStr(b, k);
    BufPutChar(b, '=');
    BufPutU32(b, v);
    BufPutStr(b, "\r\n");
}

static void
BufPutKVI32(StrBuf *b, const char *k, int v)
{
    BufPutStr(b, k);
    BufPutChar(b, '=');
    BufPutI32(b, v);
    BufPutStr(b, "\r\n");
}

static void
BufPutKVHex32(StrBuf *b, const char *k, DWORD v)
{
    BufPutStr(b, k);
    BufPutChar(b, '=');
    BufPutHex32(b, v);
    BufPutStr(b, "\r\n");
}

static int
WriteStdout(const char *text, DWORD len)
{
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD written = 0u;
    if (hOut == INVALID_HANDLE_VALUE || hOut == NULL) {
        return 0;
    }
    return (WriteFile(hOut, text, len, &written, NULL) && written == len) ? 1 : 0;
}

static int
WriteStdoutStr(const char *text)
{
    return WriteStdout(text, StrLenA(text));
}

static int
EmitBuffer(const StrBuf *sb, const char *outPath)
{
    int ok = 1;
    HANDLE hOut;

    if (sb->overflow) {
        return 0;
    }
    hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut != INVALID_HANDLE_VALUE && hOut != NULL) {
        if (!WriteStdout(sb->data, sb->len)) {
            ok = 0;
        }
    } else if (!outPath || outPath[0] == '\0') {
        ok = 0;
    }
    if (outPath && outPath[0] != '\0') {
        HANDLE hFile = CreateFileA(
            outPath, GENERIC_WRITE, 0u, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD written = 0u;
        if (hFile == INVALID_HANDLE_VALUE) {
            return 0;
        }
        if (!WriteFile(hFile, sb->data, sb->len, &written, NULL) || written != sb->len) {
            ok = 0;
        }
        if (ok && !FlushFileBuffers(hFile)) {
            ok = 0;
        }
        if (!CloseHandle(hFile)) {
            ok = 0;
        }
    }
    return ok;
}

static const char *
SkipSpaces(const char *p)
{
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

static const char *
NextToken(const char *p, char *out, DWORD cap, int *truncated)
{
    DWORD len = 0u;
    int inQuotes = 0;

    *truncated = 0;
    p = SkipSpaces(p);
    if (*p == '\0') {
        if (cap > 0u) {
            out[0] = '\0';
        }
        return p;
    }
    while (*p != '\0') {
        if (*p == '"') {
            inQuotes = !inQuotes;
            p++;
            continue;
        }
        if (!inQuotes && (*p == ' ' || *p == '\t')) {
            break;
        }
        if (len + 1u < cap) {
            out[len++] = *p;
        } else {
            *truncated = 1;
        }
        p++;
    }
    if (cap > 0u) {
        out[len] = '\0';
    }
    return p;
}

static const char *
MatchOptValue(const char *arg, const char *name)
{
    DWORD nlen = StrLenA(name);
    if (!StrStartsWithIgnoreCaseA(arg, name)) {
        return NULL;
    }
    if (arg[nlen] != ':' && arg[nlen] != '=') {
        return NULL;
    }
    return arg + nlen + 1u;
}

static void
ParseCommandLine(AppConfig *cfg)
{
    const char *p = GetCommandLineA();
    char tok[MAX_OUT_PATH + 16u];
    char pos[6][64];
    DWORD posCount = 0u;
    int truncated = 0;
    int set_timeout = 0;
    int set_hold = 0;
    int set_max_w = 0;
    int set_max_h = 0;

    ZeroBytes(cfg, (DWORD)sizeof(*cfg));
    cfg->cmd = CMD_STATUS;
    cfg->timeout_sec = G7GFX_TEST_DEF_TIMEOUT_S;
    cfg->hold_ms = G7GFX_EXERCISE_DEF_HOLD_MS;
    cfg->max_w = G7GFX_EXERCISE_DEF_MAX_W;
    cfg->max_h = G7GFX_EXERCISE_DEF_MAX_H;

    if (!p) {
        return;
    }
    /* Skip executable token */
    p = NextToken(p, tok, (DWORD)sizeof(tok), &truncated);

    while (*(p = SkipSpaces(p)) != '\0') {
        const char *val;
        p = NextToken(p, tok, (DWORD)sizeof(tok), &truncated);
        if (truncated || tok[0] == '\0') {
            cfg->bad_args = 1;
            return;
        }
        if (tok[0] == '/' || tok[0] == '-') {
            const char *arg = tok + 1;
            if (tok[0] == '-' && arg[0] == '-') {
                arg++;
            }
            if (StrEqIgnoreCaseA(arg, "?") || StrEqIgnoreCaseA(arg, "h") ||
                StrEqIgnoreCaseA(arg, "help")) {
                cfg->cmd = CMD_HELP;
                return;
            }
            if (StrEqIgnoreCaseA(arg, "version")) {
                if (posCount == 0u) {
                    CopyStrSafe(pos[posCount++], (DWORD)sizeof(pos[0]), "version");
                    continue;
                }
                cfg->bad_args = 1;
                return;
            }
            val = MatchOptValue(arg, "out");
            if (val != NULL) {
                if (cfg->has_out || val[0] == '\0' ||
                    !CopyStrSafe(cfg->out_path, MAX_OUT_PATH, val)) {
                    cfg->bad_args = 1;
                    return;
                }
                cfg->has_out = 1;
                continue;
            }
            val = MatchOptValue(arg, "timeout");
            if (val != NULL) {
                DWORD t = 0u;
                if (set_timeout || !ParseU32(val, &t) ||
                    t < G7GFX_TEST_MIN_TIMEOUT_S || t > G7GFX_TEST_MAX_TIMEOUT_S) {
                    cfg->bad_args = 1;
                    return;
                }
                cfg->timeout_sec = t;
                set_timeout = 1;
                continue;
            }
            val = MatchOptValue(arg, "hold");
            if (val != NULL) {
                DWORD h = 0u;
                if (set_hold || !ParseU32(val, &h) || h > G7GFX_EXERCISE_MAX_HOLD_MS) {
                    cfg->bad_args = 1;
                    return;
                }
                cfg->hold_ms = h;
                set_hold = 1;
                continue;
            }
            val = MatchOptValue(arg, "max-w");
            if (val != NULL) {
                DWORD mw = 0u;
                if (set_max_w || !ParseU32(val, &mw) ||
                    mw < G7GFX_MIN_WIDTH || mw > G7GFX_MAX_WIDTH) {
                    cfg->bad_args = 1;
                    return;
                }
                cfg->max_w = mw;
                set_max_w = 1;
                continue;
            }
            val = MatchOptValue(arg, "max-h");
            if (val != NULL) {
                DWORD mh = 0u;
                if (set_max_h || !ParseU32(val, &mh) ||
                    mh < G7GFX_MIN_HEIGHT || mh > G7GFX_MAX_HEIGHT) {
                    cfg->bad_args = 1;
                    return;
                }
                cfg->max_h = mh;
                set_max_h = 1;
                continue;
            }
            if (StrEqIgnoreCaseA(arg, "allow-safemode")) {
                cfg->allow_safemode = 1;
                continue;
            }
            if (StrEqIgnoreCaseA(arg, "dryrun")) {
                cfg->dryrun = 1;
                continue;
            }
            if (StrEqIgnoreCaseA(arg, "probe")) {
                cfg->probe = 1;
                continue;
            }
            if (StrEqIgnoreCaseA(arg, "persist")) {
                cfg->persist = 1;
                continue;
            }
            if (StrEqIgnoreCaseA(arg, "require-accel")) {
                cfg->require_accel = 1;
                continue;
            }
            if (posCount == 0u &&
                (StrEqIgnoreCaseA(arg, "status") || StrEqIgnoreCaseA(arg, "modes") ||
                 StrEqIgnoreCaseA(arg, "exercise") || StrEqIgnoreCaseA(arg, "surface") ||
                 StrEqIgnoreCaseA(arg, "agx"))) {
                CopyStrSafe(pos[posCount++], (DWORD)sizeof(pos[0]), arg);
                continue;
            }
            cfg->bad_args = 1;
            return;
        } else {
            if (posCount >= 6u || !CopyStrSafe(pos[posCount], (DWORD)sizeof(pos[0]), tok)) {
                cfg->bad_args = 1;
                return;
            }
            posCount++;
        }
    }

    if (posCount == 0u) {
        if (cfg->dryrun || cfg->probe || cfg->persist || cfg->require_accel ||
            cfg->allow_safemode || set_timeout || set_hold || set_max_w || set_max_h) {
            cfg->bad_args = 1;
        } else {
            cfg->cmd = CMD_STATUS;
        }
        return;
    }

    if (StrEqIgnoreCaseA(pos[0], "help")) {
        cfg->cmd = CMD_HELP;
    } else if (StrEqIgnoreCaseA(pos[0], "version")) {
        if (posCount != 1u || cfg->dryrun || cfg->probe || cfg->persist ||
            cfg->require_accel || cfg->allow_safemode || set_timeout || set_hold ||
            set_max_w || set_max_h) {
            cfg->bad_args = 1;
        } else {
            cfg->cmd = CMD_VERSION;
        }
    } else if (StrEqIgnoreCaseA(pos[0], "status")) {
        if (posCount != 1u || cfg->dryrun || cfg->probe || cfg->persist ||
            cfg->require_accel || cfg->allow_safemode || set_timeout || set_hold ||
            set_max_w || set_max_h) {
            cfg->bad_args = 1;
        } else {
            cfg->cmd = CMD_STATUS;
        }
    } else if (StrEqIgnoreCaseA(pos[0], "modes")) {
        if (posCount != 1u || cfg->dryrun || cfg->probe || cfg->persist ||
            cfg->require_accel || cfg->allow_safemode || set_timeout || set_hold ||
            set_max_w || set_max_h) {
            cfg->bad_args = 1;
        } else {
            cfg->cmd = CMD_MODES;
        }
    } else if (StrEqIgnoreCaseA(pos[0], "agx")) {
        if (posCount != 1u || cfg->dryrun || cfg->probe || cfg->persist ||
            cfg->allow_safemode || set_timeout || set_hold || set_max_w || set_max_h) {
            cfg->bad_args = 1;
        } else {
            cfg->cmd = CMD_AGX;
        }
    } else if (StrEqIgnoreCaseA(pos[0], "surface")) {
        if (posCount != 1u || cfg->dryrun || cfg->probe || cfg->persist || cfg->require_accel ||
            cfg->allow_safemode || set_timeout || set_max_w || set_max_h) {
            cfg->bad_args = 1;
        } else {
            cfg->cmd = CMD_SURFACE;
        }
    } else if (StrEqIgnoreCaseA(pos[0], "exercise")) {
        if (posCount != 1u || cfg->dryrun || cfg->probe || cfg->persist ||
            cfg->require_accel || set_timeout) {
            cfg->bad_args = 1;
        } else {
            cfg->cmd = CMD_EXERCISE;
        }
    } else if (StrEqIgnoreCaseA(pos[0], "test")) {
        if (posCount < 4u || posCount > 5u || cfg->require_accel ||
            set_hold || set_max_w || set_max_h ||
            (cfg->dryrun && (cfg->probe || cfg->persist))) {
            cfg->bad_args = 1;
            return;
        }
        if (!ParseU32(pos[1], &cfg->req_w) || !ParseU32(pos[2], &cfg->req_h) ||
            !ParseU32(pos[3], &cfg->req_bpp)) {
            cfg->bad_args = 1;
            return;
        }
        if (posCount == 5u && !ParseU32(pos[4], &cfg->req_hz)) {
            cfg->bad_args = 1;
            return;
        }
        cfg->cmd = CMD_TEST;
    } else {
        cfg->bad_args = 1;
    }
}

static int
ReadRegU32(HKEY key, const char *name, DWORD *outVal)
{
    DWORD type = 0u;
    BYTE raw[4];
    DWORD sz = (DWORD)sizeof(raw);
    if (RegQueryValueExA(key, name, NULL, &type, raw, &sz) != ERROR_SUCCESS) {
        return 0;
    }
    if ((type == REG_DWORD || type == REG_BINARY) && sz == 4u) {
        *outVal = (DWORD)raw[0] | ((DWORD)raw[1] << 8) |
                  ((DWORD)raw[2] << 16) | ((DWORD)raw[3] << 24);
        return 1;
    }
    return 0;
}

static int
ReadRegText(HKEY key, const char *name, char *buf, DWORD cap)
{
    DWORD type = 0u;
    BYTE raw[256];
    DWORD sz = (DWORD)sizeof(raw);
    DWORD i;
    DWORD outLen = 0u;

    if (cap == 0u) {
        return 0;
    }
    buf[0] = '\0';
    if (RegQueryValueExA(key, name, NULL, &type, raw, &sz) != ERROR_SUCCESS || sz == 0u) {
        return 0;
    }
    if (type == REG_SZ || type == REG_EXPAND_SZ || type == REG_MULTI_SZ) {
        for (i = 0u; i < sz && outLen + 1u < cap; i++) {
            char c = (char)raw[i];
            if (c == '\0') {
                if (type == REG_MULTI_SZ && i + 1u < sz && raw[i + 1u] != 0u) {
                    buf[outLen++] = ',';
                    continue;
                }
                break;
            }
            buf[outLen++] = c;
        }
        buf[outLen] = '\0';
        return outLen > 0u;
    }
    return 0;
}

static int
SysFileExists(const char *relSubpath)
{
    char dir[200];
    char full[260];
    DWORD attr;

    ZeroBytes(dir, (DWORD)sizeof(dir));
    if (GetSystemDirectoryA(dir, (DWORD)sizeof(dir)) == 0u) {
        return 0;
    }
    if (!CopyStrSafe(full, (DWORD)sizeof(full), dir) ||
        !AppendStrSafe(full, (DWORD)sizeof(full), "\\") ||
        !AppendStrSafe(full, (DWORD)sizeof(full), relSubpath)) {
        return 0;
    }
    attr = GetFileAttributesA(full);
    return (attr != 0xFFFFFFFFu && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0u) ? 1 : 0;
}

static int
NormalizeDeviceKeyToHklm(const char *deviceKey, char *outPath, DWORD cap)
{
    static const char pfx[] = "\\Registry\\Machine\\";
    if (!deviceKey || deviceKey[0] == '\0') {
        return 0;
    }
    if (StrStartsWithIgnoreCaseA(deviceKey, pfx)) {
        return CopyStrSafe(outPath, cap, deviceKey + (sizeof(pfx) - 1u));
    }
    return 0;
}

static const char *
ClassifyInstalledDrivers(const char *s)
{
    if (!s || s[0] == '\0') {
        return "MISSING";
    }
    if (StrContainsIgnoreCaseA(s, "basicdisplay")) {
        return "BASICDISPLAY";
    }
    if (StrEqIgnoreCaseA(s, "g7disp")) {
        return "G7DISP";
    }
    if (StrContainsIgnoreCaseA(s, "framebuf")) {
        return "FRAMEBUF";
    }
    if (StrContainsIgnoreCaseA(s, "vga")) {
        return "VGA";
    }
    return "OTHER";
}

static const char *
ClassifyServiceName(const char *s)
{
    if (!s || s[0] == '\0') {
        return "NONE";
    }
    if (StrEqIgnoreCaseA(s, "basicdisplay")) {
        return "BASICDISPLAY";
    }
    if (StrEqIgnoreCaseA(s, "g7vbe")) {
        return "G7VBE";
    }
    if (StrEqIgnoreCaseA(s, "vgapnp")) {
        return "VGAPNP";
    }
    if (StrEqIgnoreCaseA(s, "vgasave")) {
        return "VGASAVE";
    }
    if (StrEqIgnoreCaseA(s, "vga")) {
        return "VGA";
    }
    return "OTHER";
}

static const char *
ClassifyOsEdition(int kind)
{
    switch (kind) {
    case GXP_OS_KIND_VISTA_X64: return "VISTA_X64";
    case GXP_OS_KIND_WIN7_X64:  return "WIN7_X64";
    case GXP_OS_KIND_WIN8_X64:  return "WIN8_X64";
    case GXP_OS_KIND_WIN81_X64: return "WIN81_X64";
    default:                    return "UNSUPPORTED";
    }
}

static const char *
ClassifyDisplayModel(int kind)
{
    if (kind == GXP_OS_KIND_VISTA_X64 || kind == GXP_OS_KIND_WIN7_X64) {
        return "XDDM_NT60_61";
    }
    if (kind == GXP_OS_KIND_WIN8_X64 || kind == GXP_OS_KIND_WIN81_X64) {
        return "WDDM_NT62_63";
    }
    return "UNKNOWN";
}

static const char *
ApertureClassStr(uint32_t ap)
{
    switch (ap) {
    case G7GFX_AP_OK_16M:       return "OK_16M";
    case G7GFX_AP_REQUIRES_32M: return "REQUIRES_32M";
    case G7GFX_AP_OVER_32M:     return "OVER_32M";
    default:                    return "OVER_64M";
    }
}

static const char *
DispChangeStatusStr(LONG rc)
{
    switch (rc) {
    case DISP_CHANGE_SUCCESSFUL: return "DISP_CHANGE_SUCCESSFUL";
    case DISP_CHANGE_RESTART:    return "DISP_CHANGE_RESTART";
    case DISP_CHANGE_FAILED:     return "DISP_CHANGE_FAILED";
    case DISP_CHANGE_BADMODE:    return "DISP_CHANGE_BADMODE";
    case DISP_CHANGE_NOTUPDATED: return "DISP_CHANGE_NOTUPDATED";
    case DISP_CHANGE_BADFLAGS:   return "DISP_CHANGE_BADFLAGS";
    case DISP_CHANGE_BADPARAM:   return "DISP_CHANGE_BADPARAM";
    default:                     return "DISP_CHANGE_OTHER";
    }
}

static void
ProbePci1234(DisplayState *st)
{
    HKEY pci = NULL;
    DWORD idx;
    char devKeyName[128];

    st->pci_1234_service = "NONE";
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, REG_PATH_PCI_ENUM, 0u, KEY_READ, &pci) != ERROR_SUCCESS) {
        return;
    }
    for (idx = 0u; idx < 256u; idx++) {
        DWORD len = (DWORD)sizeof(devKeyName);
        HKEY devKey = NULL;
        if (RegEnumKeyExA(pci, idx, devKeyName, &len, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
            break;
        }
        if (!StrStartsWithIgnoreCaseA(devKeyName, "VEN_1234&DEV_1111")) {
            continue;
        }
        if (RegOpenKeyExA(pci, devKeyName, 0u, KEY_READ, &devKey) == ERROR_SUCCESS) {
            DWORD instIdx;
            for (instIdx = 0u; instIdx < 16u; instIdx++) {
                char instName[128];
                DWORD instLen = (DWORD)sizeof(instName);
                HKEY instKey = NULL;
                if (RegEnumKeyExA(devKey, instIdx, instName, &instLen,
                                  NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
                    break;
                }
                if (RegOpenKeyExA(devKey, instName, 0u, KEY_READ, &instKey) == ERROR_SUCCESS) {
                    char svc[64];
                    DWORD cfgFlags = 0u;
                    const char *svcClass = "NONE";
                    if (ReadRegText(instKey, "Service", svc, (DWORD)sizeof(svc))) {
                        svcClass = ClassifyServiceName(svc);
                    }
                    (void)ReadRegU32(instKey, "ConfigFlags", &cfgFlags);
                    if (!st->pci_1234_found ||
                        StrEqIgnoreCaseA(st->pci_1234_service, "NONE") ||
                        StrEqIgnoreCaseA(svcClass, "BASICDISPLAY") ||
                        StrEqIgnoreCaseA(svcClass, "VGAPNP")) {
                        st->pci_1234_found = 1;
                        st->pci_1234_service = svcClass;
                        st->pci_1234_config_flags = cfgFlags;
                    }
                    RegCloseKey(instKey);
                }
            }
            RegCloseKey(devKey);
        }
    }
    RegCloseKey(pci);
}

static void
ProbeActiveDeviceKey(DisplayState *st)
{
    HKEY dk = NULL;
    char text[128];

    st->installed_drivers_class = "MISSING";
    st->display_driver_class = "OTHER";

    if (st->primary_dev_key_hklm[0] == '\0') {
        HKEY vm = NULL;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, REG_PATH_DEVICEMAP_VID, 0u, KEY_READ, &vm) == ERROR_SUCCESS) {
            char rawKey[256];
            if (ReadRegText(vm, "\\Device\\Video0", rawKey, (DWORD)sizeof(rawKey))) {
                (void)NormalizeDeviceKeyToHklm(rawKey, st->primary_dev_key_hklm,
                                               (DWORD)sizeof(st->primary_dev_key_hklm));
            }
            RegCloseKey(vm);
        }
    }

    if (st->primary_dev_key_hklm[0] != '\0' &&
        RegOpenKeyExA(HKEY_LOCAL_MACHINE, st->primary_dev_key_hklm, 0u, KEY_READ, &dk) == ERROR_SUCCESS) {
        if (ReadRegText(dk, "InstalledDisplayDrivers", text, (DWORD)sizeof(text))) {
            st->installed_drivers_class = ClassifyInstalledDrivers(text);
        }
        RegCloseKey(dk);
    }

    if (StrEqIgnoreCaseA(st->pci_1234_service, "G7VBE") &&
        StrEqIgnoreCaseA(st->installed_drivers_class, "G7DISP")) {
        st->display_driver_class = "GLASS7_VBE_XDDM";
    } else if (StrEqIgnoreCaseA(st->pci_1234_service, "BASICDISPLAY") ||
        StrContainsIgnoreCaseA(st->primary_dev_key_hklm, "BasicDisplay") ||
        StrEqIgnoreCaseA(st->installed_drivers_class, "BASICDISPLAY")) {
        st->display_driver_class = "INBOX_BASICDISPLAY_WDDM";
    } else if (StrEqIgnoreCaseA(st->pci_1234_service, "VGAPNP") ||
               StrContainsIgnoreCaseA(st->primary_dev_key_hklm, "vgapnp")) {
        st->display_driver_class = "INBOX_VGAPNP_XDDM";
    } else if (StrEqIgnoreCaseA(st->pci_1234_service, "VGASAVE") ||
               StrContainsIgnoreCaseA(st->primary_dev_key_hklm, "VgaSave")) {
        st->display_driver_class = "INBOX_VGASAVE";
    } else if (StrEqIgnoreCaseA(st->pci_1234_service, "VGA") ||
               StrEqIgnoreCaseA(st->installed_drivers_class, "FRAMEBUF") ||
               StrEqIgnoreCaseA(st->installed_drivers_class, "VGA")) {
        st->display_driver_class = "INBOX_VGA_XDDM";
    }
}

/*
 * Strictly read-only bridge probe for AGX acceleration and DCP panel separation.
 * Never opens \\.\Glass7 with write access, never sends IOCTL input bytes,
 * never writes to GXP_IOCTL_GPU or GXP_IOCTL_PANEL_STEP, and never fakes any
 * GPU identity.
 */
static void
ProbeBridgeAgxAndPanel(AgxBoundaryState *agx, int supported_os)
{
    HANDLE h;
    GXP_INFO info;
    GXP_PANEL_STATUS ps;
    DWORD got = 0u;

    ZeroBytes(agx, (DWORD)sizeof(*agx));
    agx->bridge_state = "SKIPPED_UNSUPPORTED_OS";
    agx->bridge_board = "UNKNOWN";
    agx->agx_cap_advertised = "NO";
    agx->agx_accel_state = "UNAVAILABLE";
    agx->agx_gpu_identity = "NONE";
    agx->agx_render_path = "GUEST_DISPLAY_ONLY";
    agx->panel_dxp1_state = "UNAVAILABLE";

    if (!supported_os) {
        return;
    }

    h = CreateFileA(GXP_PATH, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        agx->bridge_error = err;
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            agx->bridge_state = "NOT_FOUND";
        } else if (err == ERROR_ACCESS_DENIED) {
            agx->bridge_state = "ACCESS_DENIED";
        } else {
            agx->bridge_state = "OPEN_FAILED";
        }
        return;
    }

    ZeroBytes(&info, (DWORD)sizeof(info));
    if (!DeviceIoControl(h, GXP_IOCTL_INFO, NULL, 0u, &info, (DWORD)sizeof(info), &got, NULL)) {
        agx->bridge_error = GetLastError();
        agx->bridge_state = "IOCTL_ERROR";
        CloseHandle(h);
        return;
    }
    if (got != (DWORD)sizeof(info) || info.version != GXP_VERSION ||
        info.size != (ULONG)sizeof(info)) {
        agx->bridge_state = "INVALID_INFO";
        CloseHandle(h);
        return;
    }

    agx->bridge_state = "READY";
    agx->bridge_board = GxpBridgeBoard(info.chip, info.board) ? "SUPPORTED" : "UNSUPPORTED";
    /*
     * Even if a future bridge advertises GXP_CAP_GPU, never claim live AGX
     * acceleration or fake a GPU identity without a dedicated live AGX backend
     * handshake and hardware verification.
     */
    agx->agx_cap_advertised =
        ((info.capabilities & GXP_CAP_GPU) != 0u) ? "YES_UNVERIFIED" : "NO";
    agx->agx_accel_state = "UNAVAILABLE";
    agx->agx_gpu_identity = "NONE";
    agx->agx_render_path = "GUEST_DISPLAY_ONLY";

    /* Optional read-only firmware DCP panel telemetry (zero input bytes). */
    ZeroBytes(&ps, (DWORD)sizeof(ps));
    got = 0u;
    if (!DeviceIoControl(h, GXP_IOCTL_PANEL_STATUS, NULL, 0u, &ps, (DWORD)sizeof(ps), &got, NULL)) {
        DWORD perr = GetLastError();
        agx->panel_dxp1_state = (perr == ERROR_NOT_SUPPORTED) ? "UNSUPPORTED" : "ERROR";
    } else if (got != (DWORD)sizeof(ps) || ps.version != GXP_PANEL_ABI_VERSION ||
               ps.size != (ULONG)sizeof(ps) || ps.reserved != 0u) {
        agx->panel_dxp1_state = "ERROR";
    } else if ((ps.flags & GXP_PANEL_FLAG_LIVE) != 0u && ps.magic == GXP_PANEL_MAGIC &&
               (ps.flags & (GXP_PANEL_FLAG_DATA_INVALID | GXP_PANEL_FLAG_ABSENT)) == 0u) {
        agx->panel_dxp1_state = "LIVE";
        if ((ps.flags & GXP_PANEL_FLAG_RATE_VALID) != 0u &&
            ps.refresh_hz >= GXP_PANEL_MIN_HZ && ps.refresh_hz <= GXP_PANEL_MAX_HZ) {
            agx->panel_refresh_hz = ps.refresh_hz;
        }
        if ((ps.flags & GXP_PANEL_FLAG_NITS_VALID) != 0u &&
            ps.brightness_nits <= GXP_PANEL_MAX_NITS) {
            agx->panel_brightness_nits = ps.brightness_nits;
        }
    } else if ((ps.flags & GXP_PANEL_FLAG_ABSENT) != 0u) {
        agx->panel_dxp1_state = "ABSENT";
    } else {
        agx->panel_dxp1_state = "NOT_READY";
    }

    CloseHandle(h);
}

static void
EmitAgxBoundaryKV(StrBuf *sb, const AgxBoundaryState *agx)
{
    BufPutKVStr(sb, "AGX_BRIDGE_STATE", agx->bridge_state);
    BufPutKVU32(sb, "AGX_BRIDGE_ERROR", agx->bridge_error);
    BufPutKVStr(sb, "AGX_BRIDGE_BOARD", agx->bridge_board);
    BufPutKVStr(sb, "AGX_CAP_ADVERTISED", agx->agx_cap_advertised);
    BufPutKVStr(sb, "AGX_ACCEL_STATE", agx->agx_accel_state);
    BufPutKVStr(sb, "AGX_GPU_IDENTITY", agx->agx_gpu_identity);
    BufPutKVStr(sb, "AGX_RENDER_PATH", agx->agx_render_path);
    BufPutKVStr(sb, "AGX_FAKE_IDENTITY_BLOCKED", "YES");
    BufPutKVStr(sb, "PANEL_DXP1_STATE", agx->panel_dxp1_state);
    BufPutKVU32(sb, "PANEL_REFRESH_HZ", agx->panel_refresh_hz);
    BufPutKVU32(sb, "PANEL_BRIGHTNESS_NITS", agx->panel_brightness_nits);
}

static int
IsBetterMode(const DEVMODEA *a, const DEVMODEA *b)
{
    uint32_t bppA = g7gfx_bpp_rank(a->dmBitsPerPel);
    uint32_t bppB = g7gfx_bpp_rank(b->dmBitsPerPel);
    int halfA;
    int halfB;
    uint64_t areaA;
    uint64_t areaB;
    uint32_t hzA;
    uint32_t hzB;

    if (bppA != bppB) {
        return (bppA > bppB) ? 1 : 0;
    }
    halfA = (a->dmPelsWidth == G7GFX_J516C_HALF_W && a->dmPelsHeight == G7GFX_J516C_HALF_H) ? 1 : 0;
    halfB = (b->dmPelsWidth == G7GFX_J516C_HALF_W && b->dmPelsHeight == G7GFX_J516C_HALF_H) ? 1 : 0;
    if (halfA != halfB) {
        return (halfA > halfB) ? 1 : 0;
    }
    areaA = (uint64_t)a->dmPelsWidth * (uint64_t)a->dmPelsHeight;
    areaB = (uint64_t)b->dmPelsWidth * (uint64_t)b->dmPelsHeight;
    if (areaA != areaB) {
        return (areaA > areaB) ? 1 : 0;
    }
    if (a->dmPelsWidth != b->dmPelsWidth) {
        return (a->dmPelsWidth > b->dmPelsWidth) ? 1 : 0;
    }
    hzA = g7gfx_hz_rank(a->dmDisplayFrequency);
    hzB = g7gfx_hz_rank(b->dmDisplayFrequency);
    if (hzA != hzB) {
        return (hzA > hzB) ? 1 : 0;
    }
    return (a->dmDisplayFrequency < b->dmDisplayFrequency) ? 1 : 0;
}

static void
SummarizeEnumeratedModes(DisplayState *st)
{
    const char *devName = st->primary_found ? st->primary_dev_name : NULL;
    DWORD i;

    for (i = 0u; i < MAX_ENUM_MODES; i++) {
        DEVMODEA dm;
        ZeroBytes(&dm, (DWORD)sizeof(dm));
        dm.dmSize = (WORD)sizeof(dm);
        if (!EnumDisplaySettingsA(devName, i, &dm)) {
            break;
        }
        st->enum_total++;
        if (dm.dmPelsWidth == G7GFX_J516C_HALF_W && dm.dmPelsHeight == G7GFX_J516C_HALF_H &&
            dm.dmBitsPerPel == 32u) {
            st->has_half_retina = 1;
        }
        if (dm.dmPelsWidth == G7GFX_J516C_NATIVE_W && dm.dmPelsHeight == G7GFX_J516C_NATIVE_H &&
            dm.dmBitsPerPel == 32u) {
            st->has_native_retina = 1;
        }
        if (g7gfx_bpp_rank(dm.dmBitsPerPel) > 0u) {
            if (dm.dmPelsWidth >= 1024u && dm.dmPelsHeight >= 768u) {
                st->highres_direct_count++;
            }
            if (g7gfx_mode_in_bounds(dm.dmPelsWidth, dm.dmPelsHeight, dm.dmBitsPerPel,
                                     G7GFX_MAX_WIDTH, G7GFX_MAX_HEIGHT, G7GFX_MAX_APERTURE_BYTES)) {
                if (!st->has_max_direct || IsBetterMode(&dm, &st->max_direct_mode)) {
                    st->max_direct_mode = dm;
                    st->has_max_direct = 1;
                }
            }
        }
    }
}

static void
CollectDisplayState(DisplayState *st)
{
    OSVERSIONINFOEXA vex;
    HKEY mini = NULL;
    LONG miniRc;
    HDC hdc;
    DWORD i;
    int supported;

    ZeroBytes(st, (DWORD)sizeof(*st));
    gxp_os_query(&st->os);
    supported = gxp_os_is_supported_nt6(&st->os);
    st->os_edition = ClassifyOsEdition(st->os.kind);
    st->display_model = ClassifyDisplayModel(st->os.kind);

    /* Cross-check GetVersionExA against RtlGetVersion (detects Win8.1 manifest lie). */
    ZeroBytes(&vex, (DWORD)sizeof(vex));
    vex.dwOSVersionInfoSize = (DWORD)sizeof(vex);
    if (GetVersionExA((OSVERSIONINFOA *)&vex)) {
        if (vex.dwMajorVersion == st->os.major &&
            vex.dwMinorVersion == st->os.minor &&
            (vex.dwBuildNumber & 0xFFFFu) == st->os.build) {
            st->manifest_ver_match = "YES";
        } else {
            st->manifest_ver_match = "NO";
        }
    } else {
        st->manifest_ver_match = "UNKNOWN";
    }

    miniRc = RegOpenKeyExA(HKEY_LOCAL_MACHINE, REG_PATH_MININT, 0u, KEY_READ, &mini);
    if (miniRc == ERROR_SUCCESS) {
        st->is_winpe = "YES";
        RegCloseKey(mini);
    } else if (miniRc == ERROR_FILE_NOT_FOUND) {
        st->is_winpe = "NO";
    } else {
        st->is_winpe = "UNKNOWN";
    }

    st->safe_mode = GetSystemMetrics(SM_CLEANBOOT);
    if (st->safe_mode == 0) {
        st->safe_mode_class = "NORMAL";
    } else if (st->safe_mode == 1) {
        st->safe_mode_class = "MINIMAL";
    } else {
        st->safe_mode_class = "NETWORK";
    }

    st->monitors = GetSystemMetrics(SM_CMONITORS);
    if (st->monitors <= 0) {
        st->monitors = 1;
    }
    st->metric_cx = GetSystemMetrics(SM_CXSCREEN);
    st->metric_cy = GetSystemMetrics(SM_CYSCREEN);

    hdc = GetDC(NULL);
    if (hdc) {
        st->disp_w = GetDeviceCaps(hdc, HORZRES);
        st->disp_h = GetDeviceCaps(hdc, VERTRES);
        st->disp_bpp = GetDeviceCaps(hdc, PLANES) * GetDeviceCaps(hdc, BITSPIXEL);
        st->disp_vrefresh = GetDeviceCaps(hdc, VREFRESH);
        st->dpi_x = GetDeviceCaps(hdc, LOGPIXELSX);
        st->dpi_y = GetDeviceCaps(hdc, LOGPIXELSY);
        ReleaseDC(NULL, hdc);
    }
    if (st->dpi_x > 0) {
        st->scale_pct = ((DWORD)st->dpi_x * 100u + 48u) / 96u;
    }

    for (i = 0u; i < 16u; i++) {
        DISPLAY_DEVICEA dd;
        ZeroBytes(&dd, (DWORD)sizeof(dd));
        dd.cb = (DWORD)sizeof(dd);
        if (!EnumDisplayDevicesA(NULL, i, &dd, 0u)) {
            break;
        }
        st->adapter_count++;
        if (!st->primary_found ||
            (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0u) {
            st->primary_found = 1;
            st->primary_state_flags = dd.StateFlags;
            (void)CopyStrSafe(st->primary_dev_name, (DWORD)sizeof(st->primary_dev_name), dd.DeviceName);
            (void)NormalizeDeviceKeyToHklm(dd.DeviceKey, st->primary_dev_key_hklm,
                                           (DWORD)sizeof(st->primary_dev_key_hklm));
            if ((dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0u) {
                break;
            }
        }
    }

    st->inbox_vga_sys          = SysFileExists("drivers\\vga.sys");
    st->inbox_vgapnp_sys       = SysFileExists("drivers\\vgapnp.sys");
    st->inbox_vgasave_sys      = SysFileExists("drivers\\vgasave.sys");
    st->inbox_framebuf_dll     = SysFileExists("framebuf.dll");
    st->inbox_basicdisplay_sys = SysFileExists("drivers\\basicdisplay.sys");
    st->inbox_basicrender_sys  = SysFileExists("drivers\\basicrender.sys");

    if (st->os.kind == GXP_OS_KIND_VISTA_X64 || st->os.kind == GXP_OS_KIND_WIN7_X64) {
        st->inbox_recovery_ok =
            ((st->inbox_vga_sys || st->inbox_vgapnp_sys) && st->inbox_framebuf_dll) ? 1 : 0;
    } else if (st->os.kind == GXP_OS_KIND_WIN8_X64 || st->os.kind == GXP_OS_KIND_WIN81_X64) {
        st->inbox_recovery_ok =
            (st->inbox_basicdisplay_sys && st->inbox_basicrender_sys) ? 1 : 0;
    } else {
        st->inbox_recovery_ok = 0;
    }

    ProbePci1234(st);
    ProbeActiveDeviceKey(st);
    SummarizeEnumeratedModes(st);
    ProbeBridgeAgxAndPanel(&st->agx, supported);

    if (!supported) {
        st->pass = 0;
        st->reason = "UNSUPPORTED_OS";
    } else if (st->disp_w <= 0 || st->disp_h <= 0 || st->disp_bpp <= 0) {
        st->pass = 0;
        st->reason = "INVALID_DISPLAY_CAPS";
    } else if (!st->primary_found) {
        st->pass = 0;
        st->reason = "NO_PRIMARY_ADAPTER";
    } else if (!st->inbox_recovery_ok) {
        st->pass = 0;
        st->reason = "INBOX_RECOVERY_MISSING";
    } else if (st->safe_mode != 0) {
        st->pass = 0;
        st->reason = "SAFE_MODE_BOOT";
    } else {
        st->pass = 1;
        st->reason = "DISPLAY_OK";
    }
}

static void
PrepareDevModeFields(DEVMODEA *dm)
{
    dm->dmSize = (WORD)sizeof(*dm);
    dm->dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
    if (dm->dmDisplayFrequency > 1u) {
        dm->dmFields |= DM_DISPLAYFREQUENCY;
    }
}

static LONG
RestoreDisplayModeReliable(const char *devName, const DEVMODEA *savedDm,
                           int hasRegBefore, const DEVMODEA *regBefore)
{
    DEVMODEA dm;
    LONG rc;

    CopyBytes(&dm, savedDm, (DWORD)sizeof(dm));
    PrepareDevModeFields(&dm);
    rc = ChangeDisplaySettingsExA(devName, &dm, NULL, 0u, NULL);
    if (rc == DISP_CHANGE_SUCCESSFUL) {
        return rc;
    }
    if ((dm.dmFields & DM_DISPLAYFREQUENCY) != 0u) {
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
        rc = ChangeDisplaySettingsExA(devName, &dm, NULL, 0u, NULL);
        if (rc == DISP_CHANGE_SUCCESSFUL) {
            return rc;
        }
    }
    if (hasRegBefore &&
        regBefore->dmPelsWidth == savedDm->dmPelsWidth &&
        regBefore->dmPelsHeight == savedDm->dmPelsHeight &&
        regBefore->dmBitsPerPel == savedDm->dmBitsPerPel) {
        rc = ChangeDisplaySettingsExA(devName, NULL, NULL, 0u, NULL);
    }
    return rc;
}

static BOOL WINAPI
G7ConsoleCtrlHandler(DWORD ctrlType)
{
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT ||
        ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_LOGOFF_EVENT ||
        ctrlType == CTRL_SHUTDOWN_EVENT) {
        g_ctrl_interrupted = 1;
        if (g_revert_armed) {
            g_revert_armed = 0;
            (void)RestoreDisplayModeReliable(
                g_revert_has_dev ? g_revert_dev_name : NULL,
                &g_revert_dm,
                g_revert_has_reg,
                g_revert_has_reg ? &g_revert_reg_dm : NULL);
        }
        if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT) {
            return TRUE;
        }
    }
    return FALSE;
}

static void
ArmEmergencyRevert(const char *devName, const DEVMODEA *savedDm,
                   int hasReg, const DEVMODEA *regBefore)
{
    g_ctrl_interrupted = 0;
    g_revert_has_dev = (devName != NULL && devName[0] != '\0') ? 1 : 0;
    if (g_revert_has_dev) {
        (void)CopyStrSafe(g_revert_dev_name, (DWORD)sizeof(g_revert_dev_name), devName);
    } else {
        g_revert_dev_name[0] = '\0';
    }
    CopyBytes(&g_revert_dm, savedDm, (DWORD)sizeof(g_revert_dm));
    g_revert_has_reg = hasReg ? 1 : 0;
    if (hasReg && regBefore != NULL) {
        CopyBytes(&g_revert_reg_dm, regBefore, (DWORD)sizeof(g_revert_reg_dm));
    } else {
        ZeroBytes(&g_revert_reg_dm, (DWORD)sizeof(g_revert_reg_dm));
    }
    g_revert_armed = 1;
    (void)SetConsoleCtrlHandler(G7ConsoleCtrlHandler, TRUE);
}

static void
DisarmEmergencyRevert(void)
{
    g_revert_armed = 0;
    (void)SetConsoleCtrlHandler(G7ConsoleCtrlHandler, FALSE);
}

static int
ReadLiveGdiGeometry(int *w, int *h, int *bpp, int *cx, int *cy)
{
    HDC dc = GetDC(NULL);
    if (!dc) {
        return 0;
    }
    *w = GetDeviceCaps(dc, HORZRES);
    *h = GetDeviceCaps(dc, VERTRES);
    *bpp = GetDeviceCaps(dc, PLANES) * GetDeviceCaps(dc, BITSPIXEL);
    ReleaseDC(NULL, dc);
    *cx = GetSystemMetrics(SM_CXSCREEN);
    *cy = GetSystemMetrics(SM_CYSCREEN);
    return 1;
}

static LRESULT CALLBACK
G7ProbeWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_ERASEBKGND) {
        return 1;
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

/*
 * DWM-safe bounded 5-point GDI surface write/readback verification.
 * Draws and reads strictly inside our own temporary topmost no-activate WS_POPUP
 * window covering (0, 0, w, h) so Windows 8.1 always-on DWM composition does
 * not race with desktop DC pixels and zero existing desktop pixels are read
 * (strictly no raw captures).
 */
static DWORD
RunProbeWindowReadback(int w, int h, int bpp, DWORD *pointsPassed, DWORD presentMs)
{
    static const COLORREF probes[5] = {
        RGB(255u,   0u,   0u),
        RGB(  0u, 255u,   0u),
        RGB(  0u,   0u, 255u),
        RGB(255u, 255u,   0u),
        RGB(  0u, 255u, 255u)
    };
    WNDCLASSA wc;
    HINSTANCE hInst;
    HWND hwnd = NULL;
    HDC hdc = NULL;
    HBRUSH bgBrush = NULL;
    RECT wr;
    RECT cr;
    MSG msg;
    int coords[5][2];
    int i;
    DWORD okCount = 0u;
    DWORD errCode = G7GFX_EXIT_PASS;

    *pointsPassed = 0u;
    if (w < 64 || h < 64) {
        return G7GFX_EX_PROBE_GEOM_MISMATCH;
    }

    hInst = GetModuleHandleA(NULL);
    ZeroBytes(&wc, (DWORD)sizeof(wc));
    wc.lpfnWndProc = G7ProbeWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = PROBE_WND_CLASS;
    (void)UnregisterClassA(PROBE_WND_CLASS, hInst);
    if (!RegisterClassA(&wc)) {
        return G7GFX_EX_PROBE_WND_FAIL;
    }

    hwnd = CreateWindowExA(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        PROBE_WND_CLASS, "", WS_POPUP,
        0, 0, w, h,
        NULL, NULL, hInst, NULL);
    if (!hwnd) {
        (void)UnregisterClassA(PROBE_WND_CLASS, hInst);
        return G7GFX_EX_PROBE_WND_FAIL;
    }

    (void)ShowWindow(hwnd, SW_SHOWNA);
    (void)UpdateWindow(hwnd);
    for (i = 0; i < 16; i++) {
        if (!PeekMessageA(&msg, hwnd, 0u, 0u, PM_REMOVE)) {
            break;
        }
        (void)TranslateMessage(&msg);
        (void)DispatchMessageA(&msg);
    }

    ZeroBytes(&wr, (DWORD)sizeof(wr));
    ZeroBytes(&cr, (DWORD)sizeof(cr));
    if (!GetWindowRect(hwnd, &wr) || !GetClientRect(hwnd, &cr) ||
        (wr.right - wr.left) != w || (wr.bottom - wr.top) != h ||
        (cr.right - cr.left) != w || (cr.bottom - cr.top) != h) {
        errCode = G7GFX_EX_PROBE_GEOM_MISMATCH;
        goto cleanup;
    }

    hdc = GetDC(hwnd);
    if (!hdc) {
        errCode = G7GFX_EX_PROBE_WND_FAIL;
        goto cleanup;
    }

    coords[0][0] = 1;     coords[0][1] = 1;
    coords[1][0] = w - 2; coords[1][1] = 1;
    coords[2][0] = 1;     coords[2][1] = h - 2;
    coords[3][0] = w - 2; coords[3][1] = h - 2;
    coords[4][0] = w / 2; coords[4][1] = h / 2;

#ifdef _WIN32
    /* Explorer can raise its taskbar between ShowWindow and the first
     * paint. Check clipping, never the contents of another window. */
    if (presentMs != 0u) {
        ULONGLONG start = GetTickCount64();
        unsigned stable = 0;
        /* At login the DC may still report an unobstructed clip region
         * just as Explorer raises a tray. Require all five points to be
         * ours across message pumps before the one paint and readback. */
        for (;;) {
            for (i = 0; i < 5; ++i) {
                POINT pt = { coords[i][0], coords[i][1] };
                if (!PtVisible(hdc, pt.x, pt.y) || !ClientToScreen(hwnd, &pt) ||
                    WindowFromPoint(pt) != hwnd)
                    break;
            }
            stable = i == 5 ? stable + 1 : 0;
            if (stable == 4)
                break;
            if (GetTickCount64() - start >= 5000u ||
                (!stable && !SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                                          SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE))) {
                errCode = G7GFX_EX_PROBE_WND_FAIL;
                goto cleanup;
            }
            Sleep(100u);
            for (i = 0; i < 16 && PeekMessageA(&msg, hwnd, 0u, 0u, PM_REMOVE); ++i) {
                (void)TranslateMessage(&msg);
                (void)DispatchMessageA(&msg);
            }
        }
    }
#endif
    bgBrush = CreateSolidBrush(PROBE_BG_COLOR);
    if (!bgBrush) {
        errCode = G7GFX_EX_PROBE_WND_FAIL;
        goto cleanup;
    }
    if (!FillRect(hdc, &cr, bgBrush)) {
        errCode = G7GFX_EX_PROBE_WRITE_FAIL;
        goto cleanup;
    }
    (void)GdiFlush();

    for (i = 0; i < 5; i++) {
        int x = coords[i][0];
        int y = coords[i][1];
        COLORREF bgRead = GetPixel(hdc, x, y);
        COLORREF placed;
        COLORREF got;

        if (!g7gfx_color_matches((uint32_t)PROBE_BG_COLOR, (uint32_t)bgRead, bpp)) {
            errCode = G7GFX_EX_PROBE_BG_MISMATCH;
            goto cleanup;
        }
        placed = SetPixel(hdc, x, y, probes[i]);
        if (placed == CLR_INVALID) {
            errCode = G7GFX_EX_PROBE_WRITE_FAIL;
            goto cleanup;
        }
        (void)GdiFlush();
        got = GetPixel(hdc, x, y);
        if (got == CLR_INVALID || got == bgRead ||
            !g7gfx_color_matches((uint32_t)probes[i], (uint32_t)got, bpp) ||
            (bpp < 24 && got != placed)) {
            errCode = G7GFX_EX_PROBE_PIXEL_MISMATCH;
            goto cleanup;
        }
        okCount++;
    }
    /* Let the host independently check these pixels in the scanout before
     * destroying the window. GetPixel alone could read a shadow surface. */
    if (presentMs != 0u) {
#ifdef _WIN32
        /* Move the cyan center pixel right, down, left and up. Each blit
         * overlaps its source. A forward-only copy smears the marker. */
        static const int step[4][2] = { {1,0}, {0,1}, {-1,0}, {0,-1} };
        int x = w / 2, y = h / 2;
        for (i = 0; i < 4; i++) {
            int dx = step[i][0], dy = step[i][1];
            if (!BitBlt(hdc, x - 16 + dx, y - 16 + dy, 32, 32,
                        hdc, x - 16, y - 16, SRCCOPY) || !GdiFlush() ||
                GetPixel(hdc, x + dx, y + dy) != probes[4] ||
                GetPixel(hdc, x, y) != PROBE_BG_COLOR ||
                GetPixel(hdc, x + 2 * dx, y + 2 * dy) != PROBE_BG_COLOR) {
                errCode = G7GFX_EX_PROBE_PIXEL_MISMATCH;
                goto cleanup;
            }
            x += dx;
            y += dy;
        }
        Sleep(presentMs);
#else
        /* The simulated Win32 harness cannot qualify a kernel display DLL. */
        errCode = G7GFX_EX_PROBE_WRITE_FAIL;
#endif
    }

cleanup:
    if (bgBrush) {
        (void)DeleteObject((HGDIOBJ)bgBrush);
    }
    if (hdc) {
        (void)ReleaseDC(hwnd, hdc);
    }
    if (hwnd) {
        (void)DestroyWindow(hwnd);
    }
    (void)UnregisterClassA(PROBE_WND_CLASS, hInst);
    *pointsPassed = okCount;
    return errCode;
}

static const char *
RunCursorBoundsProbe(int w, int h, int *cursorPass)
{
    POINT orig;
    POINT check;
    int ok = 0;

    *cursorPass = 1;
    if (GetSystemMetrics(SM_MOUSEPRESENT) == 0) {
        return "SKIPPED_NO_MOUSE";
    }
    if (!GetCursorPos(&orig)) {
        *cursorPass = 0;
        return "FAIL";
    }
    if (SetCursorPos(w - 2, h - 2)) {
        if (GetCursorPos(&check) && check.x == w - 2 && check.y == h - 2) {
            ok = 1;
        }
        if (!SetCursorPos(orig.x, orig.y)) {
            ok = 0;
        }
    }
    *cursorPass = ok;
    return ok ? "PASS" : "FAIL";
}

/*
 * Wait up to timeoutSec for interactive 'Y' confirmation on console stdin.
 * Returns 1 only on explicit interactive 'Y'/'y'; returns 0 on timeout,
 * cancel ('N'/'ESC'), Ctrl+C/Break, or non-interactive stdin.
 */
static int
WaitForInteractiveConfirm(DWORD timeoutSec, int *wasInteractive, int *userCancelled)
{
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0u;
    ULONGLONG startTick;
    ULONGLONG timeoutMs = (ULONGLONG)timeoutSec * 1000ULL;

    *wasInteractive = 0;
    *userCancelled = 0;

    if (hIn == INVALID_HANDLE_VALUE || hIn == NULL || !GetConsoleMode(hIn, &mode)) {
        return 0;
    }

    *wasInteractive = 1;
    (void)FlushConsoleInputBuffer(hIn);
    (void)WriteStdoutStr("Press Y to confirm this display mode, or N/ESC/Ctrl+C to revert...\r\n");

    startTick = GetTickCount64();
    for (;;) {
        INPUT_RECORD rec;
        DWORD avail = 0u;
        DWORD nRead = 0u;

        if (g_ctrl_interrupted) {
            *userCancelled = 1;
            return 0;
        }
        if ((ULONGLONG)(GetTickCount64() - startTick) >= timeoutMs) {
            return 0;
        }
        if (PeekConsoleInputA(hIn, &rec, 1u, &avail) && avail > 0u) {
            if (ReadConsoleInputA(hIn, &rec, 1u, &nRead) && nRead > 0u &&
                rec.EventType == KEY_EVENT && rec.Event.KeyEvent.bKeyDown) {
                char ch = rec.Event.KeyEvent.uChar.AsciiChar;
                WORD vk = rec.Event.KeyEvent.wVirtualKeyCode;
                if (ch == 'y' || ch == 'Y') {
                    return 1;
                }
                if (ch == 'n' || ch == 'N' || vk == VK_ESCAPE) {
                    *userCancelled = 1;
                    return 0;
                }
            }
        }
        Sleep(100u);
    }
}

static int
RunStatusCommand(const AppConfig *cfg)
{
    StrBuf sb;
    DisplayState *st = &g_disp_state;

    CollectDisplayState(st);
    BufInit(&sb, g_report_buf, (DWORD)sizeof(g_report_buf));

    BufPutKVStr(&sb, "GLASS7_GFX_STATUS", "1");
    BufPutKVStr(&sb, "TOOL_VERSION", G7GFX_TOOL_VERSION);
    BufPutKVStr(&sb, "RESULT", st->pass ? "PASS" : "FAIL");
    BufPutKVStr(&sb, "REASON", st->reason);

    BufPutKVStr(&sb, "OS_EDITION", st->os_edition);
    BufPutKVU32(&sb, "OS_MAJOR", st->os.major);
    BufPutKVU32(&sb, "OS_MINOR", st->os.minor);
    BufPutKVU32(&sb, "OS_BUILD", st->os.build);
    BufPutKVU32(&sb, "OS_SP_MAJOR", (DWORD)st->os.sp_major);
    BufPutKVStr(&sb, "OS_USED_RTL_VERSION", st->os.used_rtl_version ? "YES" : "NO");
    BufPutKVStr(&sb, "OS_MANIFEST_VERSION_MATCH", st->manifest_ver_match);
    BufPutKVStr(&sb, "OS_NATIVE_ARCH",
                (st->os.native_arch == PROCESSOR_ARCHITECTURE_AMD64) ? "AMD64" : "OTHER");
    BufPutKVStr(&sb, "IS_WINPE", st->is_winpe);
    BufPutKVI32(&sb, "SAFE_MODE", st->safe_mode);
    BufPutKVStr(&sb, "SAFE_MODE_CLASS", st->safe_mode_class);

    BufPutKVI32(&sb, "MONITORS", st->monitors);
    BufPutKVI32(&sb, "DISPLAY_W", st->disp_w);
    BufPutKVI32(&sb, "DISPLAY_H", st->disp_h);
    BufPutKVI32(&sb, "DISPLAY_BPP", st->disp_bpp);
    BufPutKVI32(&sb, "DISPLAY_VREFRESH", st->disp_vrefresh);
    BufPutKVI32(&sb, "DISPLAY_METRIC_CX", st->metric_cx);
    BufPutKVI32(&sb, "DISPLAY_METRIC_CY", st->metric_cy);
    BufPutKVI32(&sb, "DISPLAY_LOGPIXELSX", st->dpi_x);
    BufPutKVI32(&sb, "DISPLAY_LOGPIXELSY", st->dpi_y);
    BufPutKVU32(&sb, "DISPLAY_SCALE_PCT", st->scale_pct);

    BufPutKVU32(&sb, "ADAPTER_COUNT", st->adapter_count);
    BufPutKVStr(&sb, "ADAPTER_PRIMARY_FOUND", st->primary_found ? "YES" : "NO");
    BufPutKVHex32(&sb, "ADAPTER_STATE_FLAGS", st->primary_state_flags);
    BufPutKVStr(&sb, "DISPLAY_MODEL", st->display_model);
    BufPutKVStr(&sb, "DISPLAY_DRIVER_CLASS", st->display_driver_class);
    BufPutKVStr(&sb, "INSTALLED_DISPLAY_DRIVERS", st->installed_drivers_class);

    BufPutKVStr(&sb, "PCI_1234_1111_FOUND", st->pci_1234_found ? "YES" : "NO");
    BufPutKVStr(&sb, "PCI_1234_1111_SERVICE", st->pci_1234_service);
    BufPutKVHex32(&sb, "PCI_1234_1111_CONFIG_FLAGS", st->pci_1234_config_flags);

    BufPutKVStr(&sb, "INBOX_VGA_SYS", st->inbox_vga_sys ? "PRESENT" : "ABSENT");
    BufPutKVStr(&sb, "INBOX_VGAPNP_SYS", st->inbox_vgapnp_sys ? "PRESENT" : "ABSENT");
    BufPutKVStr(&sb, "INBOX_VGASAVE_SYS", st->inbox_vgasave_sys ? "PRESENT" : "ABSENT");
    BufPutKVStr(&sb, "INBOX_FRAMEBUF_DLL", st->inbox_framebuf_dll ? "PRESENT" : "ABSENT");
    BufPutKVStr(&sb, "INBOX_BASICDISPLAY_SYS", st->inbox_basicdisplay_sys ? "PRESENT" : "ABSENT");
    BufPutKVStr(&sb, "INBOX_BASICRENDER_SYS", st->inbox_basicrender_sys ? "PRESENT" : "ABSENT");
    BufPutKVStr(&sb, "INBOX_RECOVERY_OK", st->inbox_recovery_ok ? "YES" : "NO");

    BufPutKVU32(&sb, "ENUM_MODES_TOTAL", st->enum_total);
    BufPutKVU32(&sb, "HIGHRES_MODES_AVAILABLE", st->highres_direct_count);
    if (st->has_max_direct) {
        BufPutStr(&sb, "RECOMMENDED_HIGHRES_MODE=");
        BufPutMode(&sb, st->max_direct_mode.dmPelsWidth, st->max_direct_mode.dmPelsHeight,
                   st->max_direct_mode.dmBitsPerPel, st->max_direct_mode.dmDisplayFrequency);
        BufPutStr(&sb, "\r\n");
    } else {
        BufPutKVStr(&sb, "RECOMMENDED_HIGHRES_MODE", "NONE");
    }
    BufPutKVStr(&sb, "HALF_RETINA_1728x1117x32", st->has_half_retina ? "AVAILABLE" : "UNAVAILABLE");
    BufPutKVStr(&sb, "NATIVE_RETINA_3456x2234x32", st->has_native_retina ? "AVAILABLE" : "UNAVAILABLE");

    EmitAgxBoundaryKV(&sb, &st->agx);

    if (!EmitBuffer(&sb, cfg->out_path)) {
        return (int)G7GFX_EXIT_USAGE_OR_IO;
    }
    if (!gxp_os_is_supported_nt6(&st->os)) {
        return (int)G7GFX_EXIT_UNSUPPORTED_OS;
    }
    return st->pass ? (int)G7GFX_EXIT_PASS : (int)G7GFX_EXIT_FAIL;
}

static int
RunModesCommand(const AppConfig *cfg)
{
    StrBuf sb;
    DisplayState *st = &g_disp_state;
    const char *devName;
    int hasCur;
    int hasReg;
    int hasRec = 0;
    DEVMODEA recDm;
    DWORD i;
    DWORD count = 0u;

    CollectDisplayState(st);
    BufInit(&sb, g_report_buf, (DWORD)sizeof(g_report_buf));
    devName = st->primary_found ? st->primary_dev_name : NULL;

    BufPutKVStr(&sb, "GLASS7_GFX_MODES", "1");
    BufPutKVStr(&sb, "OS_EDITION", st->os_edition);
    BufPutKVStr(&sb, "DISPLAY_MODEL", st->display_model);
    BufPutKVStr(&sb, "DISPLAY_DRIVER_CLASS", st->display_driver_class);

    if (!gxp_os_is_supported_nt6(&st->os)) {
        EmitAgxBoundaryKV(&sb, &st->agx);
        BufPutKVStr(&sb, "RESULT", "FAIL");
        BufPutKVStr(&sb, "REASON", "UNSUPPORTED_OS");
        if (!EmitBuffer(&sb, cfg->out_path)) {
            return (int)G7GFX_EXIT_USAGE_OR_IO;
        }
        return (int)G7GFX_EXIT_UNSUPPORTED_OS;
    }

    ZeroBytes(&g_saved_dm, (DWORD)sizeof(g_saved_dm));
    g_saved_dm.dmSize = (WORD)sizeof(g_saved_dm);
    hasCur = EnumDisplaySettingsA(devName, ENUM_CURRENT_SETTINGS, &g_saved_dm) ? 1 : 0;

    ZeroBytes(&g_reg_before, (DWORD)sizeof(g_reg_before));
    g_reg_before.dmSize = (WORD)sizeof(g_reg_before);
    hasReg = EnumDisplaySettingsA(devName, ENUM_REGISTRY_SETTINGS, &g_reg_before) ? 1 : 0;

    if (hasCur) {
        BufPutStr(&sb, "CURRENT_MODE=");
        BufPutMode(&sb, g_saved_dm.dmPelsWidth, g_saved_dm.dmPelsHeight,
                   g_saved_dm.dmBitsPerPel, g_saved_dm.dmDisplayFrequency);
        BufPutStr(&sb, "\r\n");
    } else {
        BufPutKVStr(&sb, "CURRENT_MODE", "UNKNOWN");
    }
    if (hasReg) {
        BufPutStr(&sb, "REGISTRY_MODE=");
        BufPutMode(&sb, g_reg_before.dmPelsWidth, g_reg_before.dmPelsHeight,
                   g_reg_before.dmBitsPerPel, g_reg_before.dmDisplayFrequency);
        BufPutStr(&sb, "\r\n");
    } else {
        BufPutKVStr(&sb, "REGISTRY_MODE", "UNKNOWN");
    }

    ZeroBytes(&recDm, (DWORD)sizeof(recDm));
    for (i = 0u; i < MAX_ENUM_MODES; i++) {
        DEVMODEA dm;
        uint64_t bytes64;
        uint32_t apClass;
        int direct;
        int safe16;

        ZeroBytes(&dm, (DWORD)sizeof(dm));
        dm.dmSize = (WORD)sizeof(dm);
        if (!EnumDisplaySettingsA(devName, i, &dm)) {
            break;
        }
        bytes64 = g7gfx_frame_bytes(dm.dmPelsWidth, dm.dmPelsHeight, dm.dmBitsPerPel);
        apClass = g7gfx_aperture_class(bytes64);
        direct = (g7gfx_bpp_rank(dm.dmBitsPerPel) > 0u) ? 1 : 0;
        safe16 = !(dm.dmBitsPerPel == 16u &&
                   (dm.dmPelsWidth > G7GFX_MAX_16BPP_WIDTH ||
                    dm.dmPelsHeight > G7GFX_MAX_16BPP_HEIGHT));

        if (g7gfx_mode_in_bounds(dm.dmPelsWidth, dm.dmPelsHeight, dm.dmBitsPerPel,
                                 G7GFX_EXERCISE_DEF_MAX_W, G7GFX_EXERCISE_DEF_MAX_H,
                                 G7GFX_BASE_LFB_BYTES)) {
            if (!hasRec || IsBetterMode(&dm, &recDm)) {
                recDm = dm;
                hasRec = 1;
            }
        }

        BufPutStr(&sb, "MODE_");
        BufPutU32(&sb, count);
        BufPutChar(&sb, '=');
        BufPutMode(&sb, dm.dmPelsWidth, dm.dmPelsHeight, dm.dmBitsPerPel, dm.dmDisplayFrequency);
        BufPutStr(&sb, " BYTES=");
        BufPutU32(&sb, (bytes64 > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (DWORD)bytes64);
        BufPutStr(&sb, " APERTURE=");
        BufPutStr(&sb, ApertureClassStr(apClass));
        BufPutStr(&sb, " DIRECT=");
        BufPutStr(&sb, direct ? "YES" : "NO");
        if (!safe16) {
            BufPutStr(&sb, " RENDERBUF_CAP=EXCEEDED");
        }
        if (hasCur && dm.dmPelsWidth == g_saved_dm.dmPelsWidth &&
            dm.dmPelsHeight == g_saved_dm.dmPelsHeight &&
            dm.dmBitsPerPel == g_saved_dm.dmBitsPerPel &&
            dm.dmDisplayFrequency == g_saved_dm.dmDisplayFrequency) {
            BufPutStr(&sb, " CURRENT");
        }
        BufPutStr(&sb, "\r\n");
        count++;
    }

    BufPutKVU32(&sb, "MODE_TOTAL", count);
    if (hasRec) {
        BufPutStr(&sb, "RECOMMENDED_16M_MODE=");
        BufPutMode(&sb, recDm.dmPelsWidth, recDm.dmPelsHeight,
                   recDm.dmBitsPerPel, recDm.dmDisplayFrequency);
        BufPutStr(&sb, "\r\n");
    } else {
        BufPutKVStr(&sb, "RECOMMENDED_16M_MODE", "NONE");
    }
    BufPutKVStr(&sb, "HALF_RETINA_1728x1117x32", st->has_half_retina ? "AVAILABLE" : "UNAVAILABLE");
    BufPutKVStr(&sb, "NATIVE_RETINA_3456x2234x32", st->has_native_retina ? "AVAILABLE" : "UNAVAILABLE");
    EmitAgxBoundaryKV(&sb, &st->agx);
    BufPutKVStr(&sb, "RESULT", count > 0u ? "PASS" : "FAIL");
    BufPutKVStr(&sb, "REASON", count > 0u ? "MODES_ENUMERATED" : "NO_MODES_ENUMERATED");

    if (!EmitBuffer(&sb, cfg->out_path)) {
        return (int)G7GFX_EXIT_USAGE_OR_IO;
    }
    return count > 0u ? (int)G7GFX_EXIT_PASS : (int)G7GFX_EXIT_FAIL;
}

static int
RunAgxCommand(const AppConfig *cfg)
{
    StrBuf sb;
    DisplayState *st = &g_disp_state;
    int pass;
    const char *reason;

    CollectDisplayState(st);
    BufInit(&sb, g_report_buf, (DWORD)sizeof(g_report_buf));

    BufPutKVStr(&sb, "GLASS7_GFX_AGX_AUDIT", "1");
    BufPutKVStr(&sb, "OS_EDITION", st->os_edition);
    BufPutKVStr(&sb, "DISPLAY_MODEL", st->display_model);
    BufPutKVStr(&sb, "DISPLAY_DRIVER_CLASS", st->display_driver_class);
    BufPutKVStr(&sb, "REQUIRE_ACCEL", cfg->require_accel ? "YES" : "NO");
    EmitAgxBoundaryKV(&sb, &st->agx);

    if (!gxp_os_is_supported_nt6(&st->os)) {
        BufPutKVStr(&sb, "RESULT", "FAIL");
        BufPutKVStr(&sb, "REASON", "UNSUPPORTED_OS");
        if (!EmitBuffer(&sb, cfg->out_path)) {
            return (int)G7GFX_EXIT_USAGE_OR_IO;
        }
        return (int)G7GFX_EXIT_UNSUPPORTED_OS;
    }

    /* AGX acceleration is never available in the guest-display-only path. */
    if (cfg->require_accel) {
        pass = 0;
        reason = "AGX_ACCEL_UNAVAILABLE";
    } else {
        pass = 1;
        reason = "AGX_SEPARATED_UNAVAILABLE";
    }
    BufPutKVStr(&sb, "RESULT", pass ? "PASS" : "FAIL");
    BufPutKVStr(&sb, "REASON", reason);

    if (!EmitBuffer(&sb, cfg->out_path)) {
        return (int)G7GFX_EXIT_USAGE_OR_IO;
    }
    return pass ? (int)G7GFX_EXIT_PASS : (int)G7GFX_EXIT_FAIL;
}

static int
RunTestModeCommand(const AppConfig *cfg)
{
    StrBuf sb;
    DisplayState *st = &g_disp_state;
    const char *devName;
    int hasRegBefore = 0;
    int foundMode = 0;
    int switched = 0;
    int liveW = 0, liveH = 0, liveBpp = 0, liveCx = 0, liveCy = 0;
    int postW = 0, postH = 0, postBpp = 0, postCx = 0, postCy = 0;
    DWORD probePts = 0u;
    int cursorPass = 1;
    int confirmed = 0, wasInteractive = 0, userCancelled = 0;
    int restored = 0, persisted = 0;
    int pass = 0;
    DWORD exitCode = G7GFX_EXIT_FAIL;
    DWORD i;
    LONG rc;
    const char *reason = "UNKNOWN";

    CollectDisplayState(st);
    BufInit(&sb, g_report_buf, (DWORD)sizeof(g_report_buf));
    devName = st->primary_found ? st->primary_dev_name : NULL;

    BufPutKVStr(&sb, "GLASS7_GFX_TEST", "1");
    BufPutKVStr(&sb, "OS_EDITION", st->os_edition);
    BufPutKVStr(&sb, "DISPLAY_MODEL", st->display_model);
    BufPutKVU32(&sb, "REQUEST_W", cfg->req_w);
    BufPutKVU32(&sb, "REQUEST_H", cfg->req_h);
    BufPutKVU32(&sb, "REQUEST_BPP", cfg->req_bpp);
    BufPutKVU32(&sb, "REQUEST_HZ", cfg->req_hz);
    BufPutKVI32(&sb, "SAFE_MODE", st->safe_mode);
    BufPutKVStr(&sb, "OPT_DRYRUN", cfg->dryrun ? "YES" : "NO");
    BufPutKVStr(&sb, "OPT_PROBE", cfg->probe ? "YES" : "NO");
    BufPutKVStr(&sb, "OPT_PERSIST", cfg->persist ? "YES" : "NO");
    BufPutKVStr(&sb, "AGX_ACCEL_STATE", st->agx.agx_accel_state);
    BufPutKVStr(&sb, "AGX_GPU_IDENTITY", st->agx.agx_gpu_identity);

    if (!gxp_os_is_supported_nt6(&st->os)) {
        exitCode = G7GFX_EXIT_UNSUPPORTED_OS;
        reason = "UNSUPPORTED_OS";
        goto done;
    }
    if (st->safe_mode != 0 && !cfg->allow_safemode && !cfg->dryrun) {
        reason = "SAFE_MODE_REFUSED";
        goto done;
    }
    if (!st->primary_found) {
        reason = "NO_PRIMARY_ADAPTER";
        goto done;
    }
    if (!g7gfx_mode_in_bounds(cfg->req_w, cfg->req_h, cfg->req_bpp,
                              G7GFX_MAX_WIDTH, G7GFX_MAX_HEIGHT, G7GFX_MAX_APERTURE_BYTES)) {
        reason = "MODE_OUT_OF_SAFETY_BOUNDS";
        goto done;
    }

    ZeroBytes(&g_saved_dm, (DWORD)sizeof(g_saved_dm));
    g_saved_dm.dmSize = (WORD)sizeof(g_saved_dm);
    if (!EnumDisplaySettingsA(devName, ENUM_CURRENT_SETTINGS, &g_saved_dm)) {
        reason = "CANNOT_QUERY_CURRENT_MODE";
        goto done;
    }
    ZeroBytes(&g_reg_before, (DWORD)sizeof(g_reg_before));
    g_reg_before.dmSize = (WORD)sizeof(g_reg_before);
    hasRegBefore = EnumDisplaySettingsA(devName, ENUM_REGISTRY_SETTINGS, &g_reg_before) ? 1 : 0;

    BufPutKVU32(&sb, "SAVED_W", g_saved_dm.dmPelsWidth);
    BufPutKVU32(&sb, "SAVED_H", g_saved_dm.dmPelsHeight);
    BufPutKVU32(&sb, "SAVED_BPP", g_saved_dm.dmBitsPerPel);
    BufPutKVU32(&sb, "SAVED_HZ", g_saved_dm.dmDisplayFrequency);

    ZeroBytes(&g_target_dm, (DWORD)sizeof(g_target_dm));
    for (i = 0u; i < MAX_ENUM_MODES; i++) {
        DEVMODEA dm;
        ZeroBytes(&dm, (DWORD)sizeof(dm));
        dm.dmSize = (WORD)sizeof(dm);
        if (!EnumDisplaySettingsA(devName, i, &dm)) {
            break;
        }
        if (dm.dmPelsWidth == cfg->req_w &&
            dm.dmPelsHeight == cfg->req_h &&
            dm.dmBitsPerPel == cfg->req_bpp &&
            (cfg->req_hz == 0u || dm.dmDisplayFrequency == cfg->req_hz)) {
            if (!foundMode || g7gfx_hz_rank(dm.dmDisplayFrequency) >
                              g7gfx_hz_rank(g_target_dm.dmDisplayFrequency)) {
                g_target_dm = dm;
                foundMode = 1;
            }
        }
    }

    if (!foundMode) {
        reason = "MODE_NOT_ENUMERATED";
        goto done;
    }

    PrepareDevModeFields(&g_target_dm);
    rc = ChangeDisplaySettingsExA(devName, &g_target_dm, NULL, CDS_TEST, NULL);
    BufPutKVStr(&sb, "CDS_TEST_STATUS", DispChangeStatusStr(rc));
    if (rc != DISP_CHANGE_SUCCESSFUL) {
        reason = "CDS_TEST_REJECTED";
        goto done;
    }

    if (cfg->dryrun) {
        pass = 1;
        exitCode = G7GFX_EXIT_PASS;
        reason = "DRYRUN_PASS";
        goto done;
    }

    ArmEmergencyRevert(devName, &g_saved_dm, hasRegBefore, &g_reg_before);

    /* Apply temporary non-persistent mode first (flags = 0 -> zero registry writes). */
    rc = ChangeDisplaySettingsExA(devName, &g_target_dm, NULL, 0u, NULL);
    BufPutKVStr(&sb, "CDS_TEMP_STATUS", DispChangeStatusStr(rc));
    if (rc != DISP_CHANGE_SUCCESSFUL) {
        DisarmEmergencyRevert();
        reason = (rc == DISP_CHANGE_RESTART) ? "CDS_TEMP_REQUIRED_RESTART" : "CDS_TEMP_APPLY_FAILED";
        goto done;
    }
    switched = 1;

    if (!ReadLiveGdiGeometry(&liveW, &liveH, &liveBpp, &liveCx, &liveCy) ||
        liveW != (int)g_target_dm.dmPelsWidth || liveH != (int)g_target_dm.dmPelsHeight ||
        liveBpp != (int)g_target_dm.dmBitsPerPel ||
        liveCx != (int)g_target_dm.dmPelsWidth || liveCy != (int)g_target_dm.dmPelsHeight) {
        reason = "LIVE_GEOMETRY_MISMATCH_REVERTED";
        goto revert_now;
    }

    ZeroBytes(&g_live_enum, (DWORD)sizeof(g_live_enum));
    g_live_enum.dmSize = (WORD)sizeof(g_live_enum);
    if (!EnumDisplaySettingsA(devName, ENUM_CURRENT_SETTINGS, &g_live_enum) ||
        g_live_enum.dmPelsWidth != g_target_dm.dmPelsWidth ||
        g_live_enum.dmPelsHeight != g_target_dm.dmPelsHeight ||
        g_live_enum.dmBitsPerPel != g_target_dm.dmBitsPerPel) {
        reason = "LIVE_ENUM_MISMATCH_REVERTED";
        goto revert_now;
    }

    BufPutKVI32(&sb, "LIVE_W", liveW);
    BufPutKVI32(&sb, "LIVE_H", liveH);
    BufPutKVI32(&sb, "LIVE_BPP", liveBpp);

    if (cfg->probe) {
        DWORD prc = RunProbeWindowReadback(liveW, liveH, liveBpp, &probePts, 0u);
        const char *curStr = RunCursorBoundsProbe(liveW, liveH, &cursorPass);
        BufPutKVU32(&sb, "READBACK_POINTS_PASSED", probePts);
        BufPutKVU32(&sb, "READBACK_POINTS_TOTAL", 5u);
        BufPutKVStr(&sb, "PROBE_SURFACE", (prc == G7GFX_EXIT_PASS) ? "PASS" : "FAIL");
        BufPutKVStr(&sb, "PROBE_CURSOR", curStr);
        if (prc != G7GFX_EXIT_PASS || !cursorPass) {
            reason = "PROBE_FAILED_REVERTED";
            goto revert_now;
        }
    }

    confirmed = WaitForInteractiveConfirm(cfg->timeout_sec, &wasInteractive, &userCancelled);
    BufPutKVStr(&sb, "CONFIRM_INTERACTIVE", wasInteractive ? "YES" : "NO");
    BufPutKVStr(&sb, "CONFIRM_ACCEPTED", confirmed ? "YES" : "NO");
    BufPutKVStr(&sb, "CONFIRM_CANCELLED", userCancelled ? "YES" : "NO");
    BufPutKVStr(&sb, "CTRL_INTERRUPTED", g_ctrl_interrupted ? "YES" : "NO");

    if (cfg->persist && confirmed && !g_ctrl_interrupted) {
        rc = ChangeDisplaySettingsExA(devName, &g_target_dm, NULL, CDS_UPDATEREGISTRY, NULL);
        BufPutKVStr(&sb, "CDS_PERSIST_STATUS", DispChangeStatusStr(rc));
        if (rc == DISP_CHANGE_SUCCESSFUL || rc == DISP_CHANGE_RESTART) {
            DisarmEmergencyRevert();
            persisted = 1;
            pass = 1;
            exitCode = G7GFX_EXIT_PASS;
            reason = (rc == DISP_CHANGE_RESTART) ? "PERSISTED_RESTART_REQUIRED" : "PERSISTED_OK";
            goto done;
        }
        reason = "PERSIST_FAILED_REVERTED";
        goto revert_now;
    }

    /* Normal temporary test or unconfirmed persist: auto-revert safely. */
    reason = NULL;

revert_now:
    if (switched) {
        int alreadyRevertedByCtrl = (g_ctrl_interrupted && !g_revert_armed) ? 1 : 0;
        g_revert_armed = 0;
        if (!alreadyRevertedByCtrl) {
            rc = RestoreDisplayModeReliable(devName, &g_saved_dm, hasRegBefore, &g_reg_before);
            BufPutKVStr(&sb, "CDS_RESTORE_STATUS", DispChangeStatusStr(rc));
        } else {
            rc = DISP_CHANGE_SUCCESSFUL;
            BufPutKVStr(&sb, "CDS_RESTORE_STATUS", "REVERTED_BY_CTRL_HANDLER");
        }
        DisarmEmergencyRevert();

        ZeroBytes(&g_post_enum, (DWORD)sizeof(g_post_enum));
        g_post_enum.dmSize = (WORD)sizeof(g_post_enum);
        if (rc == DISP_CHANGE_SUCCESSFUL &&
            ReadLiveGdiGeometry(&postW, &postH, &postBpp, &postCx, &postCy) &&
            postW == (int)g_saved_dm.dmPelsWidth && postH == (int)g_saved_dm.dmPelsHeight &&
            postBpp == (int)g_saved_dm.dmBitsPerPel &&
            EnumDisplaySettingsA(devName, ENUM_CURRENT_SETTINGS, &g_post_enum) &&
            g_post_enum.dmPelsWidth == g_saved_dm.dmPelsWidth &&
            g_post_enum.dmPelsHeight == g_saved_dm.dmPelsHeight &&
            g_post_enum.dmBitsPerPel == g_saved_dm.dmBitsPerPel) {
            restored = 1;
            BufPutKVStr(&sb, "RESTORE_VERIFIED", "YES");
        } else {
            restored = 0;
            BufPutKVStr(&sb, "RESTORE_VERIFIED", "NO");
        }

        if (hasRegBefore) {
            ZeroBytes(&g_reg_after, (DWORD)sizeof(g_reg_after));
            g_reg_after.dmSize = (WORD)sizeof(g_reg_after);
            if (EnumDisplaySettingsA(devName, ENUM_REGISTRY_SETTINGS, &g_reg_after) &&
                (g_reg_after.dmPelsWidth != g_reg_before.dmPelsWidth ||
                 g_reg_after.dmPelsHeight != g_reg_before.dmPelsHeight ||
                 g_reg_after.dmBitsPerPel != g_reg_before.dmBitsPerPel)) {
                BufPutKVStr(&sb, "REGISTRY_UNCHANGED", "NO");
                pass = 0;
                exitCode = G7GFX_EXIT_FAIL;
                reason = "UNEXPECTED_PERSISTENCE_DETECTED";
                goto done;
            }
            BufPutKVStr(&sb, "REGISTRY_UNCHANGED", "YES");
        }
    }

    if (!restored) {
        pass = 0;
        exitCode = G7GFX_EXIT_FAIL;
        reason = "RESTORE_FAILED";
    } else if (reason != NULL) {
        pass = 0;
        exitCode = G7GFX_EXIT_FAIL;
    } else if (g_ctrl_interrupted) {
        pass = 0;
        exitCode = G7GFX_EXIT_FAIL;
        reason = "CTRL_INTERRUPTED_REVERTED";
    } else if (cfg->persist && !confirmed) {
        pass = 0;
        exitCode = G7GFX_EXIT_FAIL;
        if (!wasInteractive) {
            reason = "PERSIST_NONINTERACTIVE_REVERTED";
        } else {
            reason = userCancelled ? "PERSIST_CANCELLED_REVERTED" : "PERSIST_TIMEOUT_REVERTED";
        }
    } else {
        pass = 1;
        exitCode = G7GFX_EXIT_PASS;
        reason = confirmed ? "TEST_CONFIRMED_AND_REVERTED" : "TEST_COMPLETED_AND_REVERTED";
    }

done:
    BufPutKVStr(&sb, "PERSISTED", persisted ? "YES" : "NO");
    BufPutKVStr(&sb, "RESTORED", restored ? "YES" : "NO");
    BufPutKVStr(&sb, "RESULT", pass ? "PASS" : "FAIL");
    BufPutKVStr(&sb, "REASON", reason);

    if (!EmitBuffer(&sb, cfg->out_path)) {
        return (int)G7GFX_EXIT_USAGE_OR_IO;
    }
    return (int)exitCode;
}

static int
RunExerciseCommand(const AppConfig *cfg)
{
    StrBuf sb;
    DisplayState *st = &g_disp_state;
    const char *devName;
    int hasRegBefore = 0;
    DWORD i;
    DWORD j;
    DWORD totalModes = 0u;
    DWORD directModes = 0u;
    DWORD candCount = 0u;
    DWORD testedCount = 0u;
    DWORD maxAperture;
    int selected = 0;
    int switched = 0;
    int restored = 0;
    int liveW = 0, liveH = 0, liveBpp = 0, liveCx = 0, liveCy = 0;
    int holdW = 0, holdH = 0, holdBpp = 0, holdCx = 0, holdCy = 0;
    int postW = 0, postH = 0, postBpp = 0, postCx = 0, postCy = 0;
    DWORD pixelsPassed = 0u;
    DWORD presentMs = 0u;
    ULONGLONG holdElapsed = 0ULL;
    DWORD exitCode = G7GFX_EXIT_PASS;
    LONG rc;
    const char *reason = "EXERCISE_PASS";

    CollectDisplayState(st);
    BufInit(&sb, g_report_buf, (DWORD)sizeof(g_report_buf));
    devName = st->primary_found ? st->primary_dev_name : NULL;

    maxAperture = (cfg->max_w > G7GFX_EXERCISE_DEF_MAX_W || cfg->max_h > G7GFX_EXERCISE_DEF_MAX_H)
                      ? G7GFX_PANEL_LFB_BYTES
                      : G7GFX_BASE_LFB_BYTES;

    BufPutKVStr(&sb, "GLASS7_GFX_EXERCISE", "1");
    BufPutKVStr(&sb, "OS_EDITION", st->os_edition);
    BufPutKVStr(&sb, "DISPLAY_MODEL", st->display_model);
    BufPutKVStr(&sb, "DISPLAY_DRIVER_CLASS", st->display_driver_class);
    BufPutKVI32(&sb, "SAFE_MODE", st->safe_mode);
    BufPutKVU32(&sb, "BOUND_MAX_W", cfg->max_w);
    BufPutKVU32(&sb, "BOUND_MAX_H", cfg->max_h);
    BufPutKVU32(&sb, "BOUND_APERTURE_BYTES", maxAperture);
    BufPutKVStr(&sb, "AGX_ACCEL_STATE", st->agx.agx_accel_state);
    BufPutKVStr(&sb, "AGX_GPU_IDENTITY", st->agx.agx_gpu_identity);

    if (!gxp_os_is_supported_nt6(&st->os)) {
        exitCode = G7GFX_EXIT_UNSUPPORTED_OS;
        reason = "UNSUPPORTED_OS";
        goto done;
    }
    if (st->safe_mode != 0 && !cfg->allow_safemode) {
        exitCode = G7GFX_EX_SAFE_MODE;
        reason = "SAFE_MODE_REFUSED";
        goto done;
    }
    if (!st->primary_found) {
        exitCode = G7GFX_EX_NO_PRIMARY;
        reason = "NO_PRIMARY_ADAPTER";
        goto done;
    }
    if (!st->inbox_recovery_ok) {
        exitCode = G7GFX_EX_INBOX_MISSING;
        reason = "INBOX_RECOVERY_MISSING";
        goto done;
    }

    ZeroBytes(&g_saved_dm, (DWORD)sizeof(g_saved_dm));
    g_saved_dm.dmSize = (WORD)sizeof(g_saved_dm);
    if (!EnumDisplaySettingsA(devName, ENUM_CURRENT_SETTINGS, &g_saved_dm)) {
        exitCode = G7GFX_EX_QUERY_CURRENT;
        reason = "CANNOT_QUERY_CURRENT_MODE";
        goto done;
    }
    ZeroBytes(&g_reg_before, (DWORD)sizeof(g_reg_before));
    g_reg_before.dmSize = (WORD)sizeof(g_reg_before);
    hasRegBefore = EnumDisplaySettingsA(devName, ENUM_REGISTRY_SETTINGS, &g_reg_before) ? 1 : 0;

    BufPutKVU32(&sb, "SAVED_W", g_saved_dm.dmPelsWidth);
    BufPutKVU32(&sb, "SAVED_H", g_saved_dm.dmPelsHeight);
    BufPutKVU32(&sb, "SAVED_BPP", g_saved_dm.dmBitsPerPel);
    BufPutKVU32(&sb, "SAVED_HZ", g_saved_dm.dmDisplayFrequency);

    /* Deduplicate and insertion-sort bounded direct-color modes by preference. */
    for (i = 0u; i < MAX_ENUM_MODES; i++) {
        DEVMODEA dm;
        int dup = 0;

        ZeroBytes(&dm, (DWORD)sizeof(dm));
        dm.dmSize = (WORD)sizeof(dm);
        if (!EnumDisplaySettingsA(devName, i, &dm)) {
            break;
        }
        totalModes++;
        if (g7gfx_bpp_rank(dm.dmBitsPerPel) == 0u) {
            continue;
        }
        directModes++;
        if (!g7gfx_mode_in_bounds(dm.dmPelsWidth, dm.dmPelsHeight, dm.dmBitsPerPel,
                                  cfg->max_w, cfg->max_h, maxAperture)) {
            continue;
        }
        for (j = 0u; j < candCount; j++) {
            if (g_exercise_cands[j].dmPelsWidth == dm.dmPelsWidth &&
                g_exercise_cands[j].dmPelsHeight == dm.dmPelsHeight &&
                g_exercise_cands[j].dmBitsPerPel == dm.dmBitsPerPel &&
                g_exercise_cands[j].dmDisplayFrequency == dm.dmDisplayFrequency) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        if (candCount < G7GFX_EXERCISE_MAX_CANDS) {
            DWORD pos = candCount++;
            while (pos > 0u && IsBetterMode(&dm, &g_exercise_cands[pos - 1u])) {
                g_exercise_cands[pos] = g_exercise_cands[pos - 1u];
                pos--;
            }
            g_exercise_cands[pos] = dm;
        } else if (IsBetterMode(&dm, &g_exercise_cands[G7GFX_EXERCISE_MAX_CANDS - 1u])) {
            DWORD pos = G7GFX_EXERCISE_MAX_CANDS - 1u;
            while (pos > 0u && IsBetterMode(&dm, &g_exercise_cands[pos - 1u])) {
                g_exercise_cands[pos] = g_exercise_cands[pos - 1u];
                pos--;
            }
            g_exercise_cands[pos] = dm;
        }
    }

    BufPutKVU32(&sb, "ENUM_MODES_TOTAL", totalModes);
    BufPutKVU32(&sb, "ENUM_MODES_DIRECT", directModes);
    BufPutKVU32(&sb, "CANDIDATES_SUITABLE", candCount);

    if (candCount == 0u) {
        if (totalModes > 0u && directModes == 0u) {
            exitCode = G7GFX_EX_NO_DIRECT_COLOR;
            reason = "NO_DIRECT_COLOR_MODES";
        } else {
            exitCode = G7GFX_EX_NO_SUITABLE_MODE;
            reason = "NO_SUITABLE_MODE";
        }
        goto done;
    }

    ZeroBytes(&g_target_dm, (DWORD)sizeof(g_target_dm));
    for (i = 0u; i < candCount; i++) {
        DEVMODEA cand = g_exercise_cands[i];
        PrepareDevModeFields(&cand);
        testedCount++;
        rc = ChangeDisplaySettingsExA(devName, &cand, NULL, CDS_TEST, NULL);
        if (rc == DISP_CHANGE_SUCCESSFUL) {
            g_target_dm = cand;
            selected = 1;
            break;
        }
    }
    BufPutKVU32(&sb, "CANDIDATES_TESTED", testedCount);

    if (!selected) {
        exitCode = G7GFX_EX_CDS_TEST_FAILED;
        reason = "CDS_TEST_REJECTED_ALL";
        goto done;
    }

    BufPutKVU32(&sb, "SELECTED_W", g_target_dm.dmPelsWidth);
    BufPutKVU32(&sb, "SELECTED_H", g_target_dm.dmPelsHeight);
    BufPutKVU32(&sb, "SELECTED_BPP", g_target_dm.dmBitsPerPel);
    BufPutKVU32(&sb, "SELECTED_HZ", g_target_dm.dmDisplayFrequency);

    ArmEmergencyRevert(devName, &g_saved_dm, hasRegBefore, &g_reg_before);

    /* Temporary non-persistent live switch (flags = 0 -> never writes registry). */
    rc = ChangeDisplaySettingsExA(devName, &g_target_dm, NULL, 0u, NULL);
    BufPutKVStr(&sb, "CDS_SWITCH_STATUS", DispChangeStatusStr(rc));
    if (rc == DISP_CHANGE_RESTART) {
        DisarmEmergencyRevert();
        exitCode = G7GFX_EX_CDS_SWITCH_RESTART;
        reason = "CDS_SWITCH_REQUIRED_RESTART";
        goto done;
    }
    if (rc != DISP_CHANGE_SUCCESSFUL) {
        DisarmEmergencyRevert();
        exitCode = G7GFX_EX_CDS_SWITCH_FAILED;
        reason = "CDS_SWITCH_FAILED";
        goto done;
    }
    switched = 1;

    if (!ReadLiveGdiGeometry(&liveW, &liveH, &liveBpp, &liveCx, &liveCy)) {
        exitCode = G7GFX_EX_LIVE_GDI_QUERY;
        reason = "LIVE_GDI_QUERY_FAILED";
        goto revert_on_error;
    }
    BufPutKVI32(&sb, "LIVE_W", liveW);
    BufPutKVI32(&sb, "LIVE_H", liveH);
    BufPutKVI32(&sb, "LIVE_BPP", liveBpp);

    if (liveW != (int)g_target_dm.dmPelsWidth || liveH != (int)g_target_dm.dmPelsHeight ||
        liveBpp != (int)g_target_dm.dmBitsPerPel) {
        exitCode = G7GFX_EX_LIVE_GDI_MISMATCH;
        reason = "LIVE_GDI_GEOMETRY_MISMATCH";
        goto revert_on_error;
    }
    if (liveCx != (int)g_target_dm.dmPelsWidth || liveCy != (int)g_target_dm.dmPelsHeight) {
        exitCode = G7GFX_EX_LIVE_METRIC_MISMATCH;
        reason = "LIVE_METRIC_GEOMETRY_MISMATCH";
        goto revert_on_error;
    }

    ZeroBytes(&g_live_enum, (DWORD)sizeof(g_live_enum));
    g_live_enum.dmSize = (WORD)sizeof(g_live_enum);
    if (!EnumDisplaySettingsA(devName, ENUM_CURRENT_SETTINGS, &g_live_enum) ||
        g_live_enum.dmPelsWidth != g_target_dm.dmPelsWidth ||
        g_live_enum.dmPelsHeight != g_target_dm.dmPelsHeight ||
        g_live_enum.dmBitsPerPel != g_target_dm.dmBitsPerPel) {
        exitCode = G7GFX_EX_LIVE_ENUM_MISMATCH;
        reason = "LIVE_ENUM_SETTINGS_MISMATCH";
        goto revert_on_error;
    }

    if (StrEqIgnoreCaseA(st->display_driver_class, "GLASS7_VBE_XDDM") && cfg->hold_ms >= 250u) {
        presentMs = 250u;
    }
    exitCode = RunProbeWindowReadback(liveW, liveH, liveBpp, &pixelsPassed, presentMs);
    if (presentMs && exitCode == G7GFX_EXIT_PASS) {
        BufPutKVU32(&sb, "READBACK_OVERLAP_MOVES", 4u);
    }
    BufPutKVU32(&sb, "READBACK_POINTS_PASSED", pixelsPassed);
    BufPutKVU32(&sb, "READBACK_POINTS_TOTAL", 5u);
    if (exitCode != G7GFX_EXIT_PASS) {
        reason = "SURFACE_READBACK_FAILED";
        goto revert_on_error;
    }

    /* Hold active mode for bounded duration (wrap-safe 64-bit GetTickCount64). */
    if (cfg->hold_ms > 0u) {
        ULONGLONG holdStart = GetTickCount64();
        for (;;) {
            holdElapsed = (ULONGLONG)(GetTickCount64() - holdStart);
            if (g_ctrl_interrupted || holdElapsed >= (ULONGLONG)cfg->hold_ms) {
                break;
            }
            {
                ULONGLONG remain = (ULONGLONG)cfg->hold_ms - holdElapsed;
                Sleep((remain > 250ULL) ? 250u : (DWORD)remain);
            }
        }
    }
    BufPutKVU32(&sb, "HOLD_MS", (holdElapsed > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (DWORD)holdElapsed);

    if (g_ctrl_interrupted) {
        exitCode = G7GFX_EX_HOLD_DRIFT;
        reason = "HOLD_INTERRUPTED";
        goto revert_on_error;
    }

    if (!ReadLiveGdiGeometry(&holdW, &holdH, &holdBpp, &holdCx, &holdCy) ||
        holdW != (int)g_target_dm.dmPelsWidth || holdH != (int)g_target_dm.dmPelsHeight ||
        holdBpp != (int)g_target_dm.dmBitsPerPel ||
        holdCx != (int)g_target_dm.dmPelsWidth || holdCy != (int)g_target_dm.dmPelsHeight) {
        exitCode = G7GFX_EX_HOLD_DRIFT;
        reason = "HOLD_GEOMETRY_DRIFT";
        goto revert_on_error;
    }

    g_revert_armed = 0;
    rc = RestoreDisplayModeReliable(devName, &g_saved_dm, hasRegBefore, &g_reg_before);
    DisarmEmergencyRevert();
    BufPutKVStr(&sb, "CDS_RESTORE_STATUS", DispChangeStatusStr(rc));
    if (rc != DISP_CHANGE_SUCCESSFUL) {
        exitCode = G7GFX_EX_RESTORE_CDS_FAIL;
        reason = "RESTORE_CDS_FAILED";
        goto done;
    }

    if (!ReadLiveGdiGeometry(&postW, &postH, &postBpp, &postCx, &postCy) ||
        postW != (int)g_saved_dm.dmPelsWidth || postH != (int)g_saved_dm.dmPelsHeight ||
        postBpp != (int)g_saved_dm.dmBitsPerPel) {
        exitCode = G7GFX_EX_RESTORE_GDI_MISMATCH;
        reason = "RESTORE_GDI_MISMATCH";
        goto done;
    }

    ZeroBytes(&g_post_enum, (DWORD)sizeof(g_post_enum));
    g_post_enum.dmSize = (WORD)sizeof(g_post_enum);
    if (!EnumDisplaySettingsA(devName, ENUM_CURRENT_SETTINGS, &g_post_enum) ||
        g_post_enum.dmPelsWidth != g_saved_dm.dmPelsWidth ||
        g_post_enum.dmPelsHeight != g_saved_dm.dmPelsHeight ||
        g_post_enum.dmBitsPerPel != g_saved_dm.dmBitsPerPel) {
        exitCode = G7GFX_EX_RESTORE_ENUM_MISMATCH;
        reason = "RESTORE_ENUM_MISMATCH";
        goto done;
    }
    restored = 1;

    if (hasRegBefore) {
        ZeroBytes(&g_reg_after, (DWORD)sizeof(g_reg_after));
        g_reg_after.dmSize = (WORD)sizeof(g_reg_after);
        if (EnumDisplaySettingsA(devName, ENUM_REGISTRY_SETTINGS, &g_reg_after) &&
            (g_reg_after.dmPelsWidth != g_reg_before.dmPelsWidth ||
             g_reg_after.dmPelsHeight != g_reg_before.dmPelsHeight ||
             g_reg_after.dmBitsPerPel != g_reg_before.dmBitsPerPel)) {
            BufPutKVStr(&sb, "REGISTRY_UNCHANGED", "NO");
            exitCode = G7GFX_EX_PERSIST_DETECTED;
            reason = "UNEXPECTED_PERSISTENCE_DETECTED";
            goto done;
        }
        BufPutKVStr(&sb, "REGISTRY_UNCHANGED", "YES");
    }

    exitCode = G7GFX_EXIT_PASS;
    reason = "EXERCISE_PASS";
    goto done;

revert_on_error:
    if (switched) {
        int alreadyRevertedByCtrl = (g_ctrl_interrupted && !g_revert_armed) ? 1 : 0;
        LONG revRc;
        int revW = 0, revH = 0, revBpp = 0, revCx = 0, revCy = 0;

        g_revert_armed = 0;
        if (!alreadyRevertedByCtrl) {
            revRc = RestoreDisplayModeReliable(devName, &g_saved_dm, hasRegBefore, &g_reg_before);
            BufPutKVStr(&sb, "CDS_RESTORE_STATUS", DispChangeStatusStr(revRc));
        } else {
            revRc = DISP_CHANGE_SUCCESSFUL;
            BufPutKVStr(&sb, "CDS_RESTORE_STATUS", "REVERTED_BY_CTRL_HANDLER");
        }
        DisarmEmergencyRevert();

        if (revRc == DISP_CHANGE_SUCCESSFUL &&
            ReadLiveGdiGeometry(&revW, &revH, &revBpp, &revCx, &revCy) &&
            revW == (int)g_saved_dm.dmPelsWidth && revH == (int)g_saved_dm.dmPelsHeight &&
            revBpp == (int)g_saved_dm.dmBitsPerPel) {
            restored = 1;
        } else {
            restored = 0;
            exitCode = G7GFX_EX_REVERT_ALSO_FAILED;
        }
    }

done:
    BufPutKVStr(&sb, "PERSISTED", "NO");
    BufPutKVStr(&sb, "RESTORED", restored ? "YES" : "NO");
    BufPutKVU32(&sb, "ERROR_CODE", exitCode);
    BufPutKVStr(&sb, "RESULT", (exitCode == G7GFX_EXIT_PASS) ? "PASS" : "FAIL");
    BufPutKVStr(&sb, "REASON", reason);

    if (!EmitBuffer(&sb, cfg->out_path)) {
        return (int)G7GFX_EXIT_USAGE_OR_IO;
    }
    return (int)exitCode;
}

static int
RunVersionCommand(const AppConfig *cfg)
{
    StrBuf sb;
    BufInit(&sb, g_report_buf, (DWORD)sizeof(g_report_buf));
    BufPutKVStr(&sb, "GLASS7_GFX_TOOL", "G7GFX.EXE");
    BufPutKVStr(&sb, "TOOL_VERSION", G7GFX_TOOL_VERSION);
    BufPutKVStr(&sb, "TARGET_OS", "NT_6_0_TO_6_3_AMD64");
    BufPutKVStr(&sb, "AGX_ACCEL_STATE", "UNAVAILABLE");
    BufPutKVStr(&sb, "AGX_GPU_IDENTITY", "NONE");
    if (!EmitBuffer(&sb, cfg->out_path)) {
        return (int)G7GFX_EXIT_USAGE_OR_IO;
    }
    return (int)G7GFX_EXIT_PASS;
}

#ifdef _WIN32
/* Explorer can start behind Winlogon. Wait for this thread's desktop to
 * become visible. A busy tray window is independent of display readiness. */
static int
LocalDesktopReady(void)
{
    char active[128], current[128];
    DWORD needed;
    HDESK input;
    int ready;
    input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!input)
        return 0;
    ready = GetUserObjectInformationA(input, UOI_NAME, active, sizeof(active), &needed) &&
            GetUserObjectInformationA(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME,
                                      current, sizeof(current), &needed) &&
            StrEqIgnoreCaseA(active, current);
    CloseDesktop(input);
    return ready;
}
#endif

/* Fixed-mode adapters can draw even when ChangeDisplaySettings rejects a mode test. */
static int
RunSurfaceCommand(const AppConfig *cfg)
{
    StrBuf sb;
    int w = 0, h = 0, bpp = 0, cx = 0, cy = 0;
    DWORD points = 0;
    DWORD rc;
    if (GetSystemMetrics(SM_CLEANBOOT))
        return (int)G7GFX_EXIT_UNSUPPORTED_OS;
#ifdef _WIN32
    if (GetSystemMetrics(SM_REMOTESESSION))
        return (int)G7GFX_EXIT_UNSUPPORTED_OS;
    ULONGLONG start = GetTickCount64();
    while (!LocalDesktopReady()) {
        if (GetTickCount64() - start >= 30000u)
            break;
        Sleep(250u);
    }
#endif
    if (!ReadLiveGdiGeometry(&w, &h, &bpp, &cx, &cy))
        rc = G7GFX_EX_LIVE_GDI_QUERY;
    else if (w != cx || h != cy || w < 64 || h < 64 || (DWORD)w > G7GFX_MAX_WIDTH ||
             (DWORD)h > G7GFX_MAX_HEIGHT || !g7gfx_bpp_rank((DWORD)bpp))
        rc = G7GFX_EX_LIVE_GDI_MISMATCH;
#ifdef _WIN32
    else if (!LocalDesktopReady())
        rc = G7GFX_EX_PROBE_WND_FAIL;
#endif
    else
        rc = RunProbeWindowReadback(w, h, bpp, &points, cfg->hold_ms);
    BufInit(&sb, g_report_buf, (DWORD)sizeof(g_report_buf));
    BufPutKVU32(&sb, "LIVE_W", (DWORD)w);
    BufPutKVU32(&sb, "LIVE_H", (DWORD)h);
    BufPutKVU32(&sb, "LIVE_BPP", (DWORD)bpp);
    BufPutKVU32(&sb, "READBACK_POINTS_PASSED", points);
    BufPutKVU32(&sb, "READBACK_POINTS_TOTAL", 5u);
    BufPutKVU32(&sb, "READBACK_EXIT", rc);
    BufPutKVStr(&sb, "RESULT", rc == G7GFX_EXIT_PASS ? "PASS" : "FAIL");
    if (!EmitBuffer(&sb, cfg->out_path))
        return (int)G7GFX_EXIT_USAGE_OR_IO;
    return (int)rc;
}

static int
RunHelpCommand(const AppConfig *cfg)
{
    StrBuf sb;
    BufInit(&sb, g_report_buf, (DWORD)sizeof(g_report_buf));
    BufPutStr(&sb, "Glass7 NT 6.0-6.3 x64 Guest Display & Graphics Utility (G7GFX.EXE " G7GFX_TOOL_VERSION ")\r\n");
    BufPutStr(&sb, "Usage:\r\n");
    BufPutStr(&sb, "  G7GFX.EXE [status] [/out:PATH]\r\n");
    BufPutStr(&sb, "  G7GFX.EXE modes [/out:PATH]\r\n");
    BufPutStr(&sb, "  G7GFX.EXE test <W> <H> <BPP> [HZ] [/dryrun | /probe /persist /timeout:3..60] [/allow-safemode] [/out:PATH]\r\n");
    BufPutStr(&sb, "  G7GFX.EXE exercise [/hold:0..10000] [/max-w:640..4096] [/max-h:480..2400] [/allow-safemode] [/out:PATH]\r\n");
    BufPutStr(&sb, "  G7GFX.EXE surface [/hold:MS] [/out:PATH]\r\n");
    BufPutStr(&sb, "  G7GFX.EXE agx [/require-accel] [/out:PATH]\r\n");
    BufPutStr(&sb, "  G7GFX.EXE version [/out:PATH]\r\n");
    BufPutStr(&sb, "  G7GFX.EXE help\r\n");
    if (!EmitBuffer(&sb, cfg->out_path)) {
        return (int)G7GFX_EXIT_USAGE_OR_IO;
    }
    return (int)G7GFX_EXIT_PASS;
}

static int
RunApp(void)
{
    ParseCommandLine(&g_app_cfg);
    if (g_app_cfg.bad_args) {
        (void)WriteStdoutStr("ERROR: Invalid arguments. Run G7GFX.EXE help\r\n");
        return (int)G7GFX_EXIT_USAGE_OR_IO;
    }

    switch (g_app_cfg.cmd) {
    case CMD_STATUS:   return RunStatusCommand(&g_app_cfg);
    case CMD_MODES:    return RunModesCommand(&g_app_cfg);
    case CMD_TEST:     return RunTestModeCommand(&g_app_cfg);
    case CMD_SURFACE:  return RunSurfaceCommand(&g_app_cfg);
    case CMD_EXERCISE: return RunExerciseCommand(&g_app_cfg);
    case CMD_AGX:      return RunAgxCommand(&g_app_cfg);
    case CMD_VERSION:  return RunVersionCommand(&g_app_cfg);
    case CMD_HELP:     return RunHelpCommand(&g_app_cfg);
    default:           return (int)G7GFX_EXIT_USAGE_OR_IO;
    }
}

void
entry(void)
{
    int rc = RunApp();
    ExitProcess((UINT)rc);
}

#ifndef G7GFX_HOST_TEST
/* Guarantee a genuine DIR64 base relocation entry on RIP-relative PE32+ images. */
static void (* const g_g7gfx_reloc_anchor)(void) __attribute__((used)) = entry;
#endif
