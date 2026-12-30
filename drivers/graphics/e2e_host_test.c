/*
 * End-to-end host behavioral verification suite for Glass7 G7GFX.EXE.
 *
 * Compiles and executes the verbatim drivers/graphics/g7gfx.c inside a
 * simulated NT 6.0-6.3 AMD64 Win32 + \\.\Glass7 bridge environment covering
 * Windows Vista SP2, Windows 7 SP1, Windows 8.1, negative OS/arch
 * gates, Safe Mode refusal/override, inbox recovery checks, mode enumeration &
 * AuroraCsm aperture bounds, CDS_TEST fallback, guarded temporary switching,
 * DWM-safe 5-point probe window readback (asserting zero desktop-DC captures),
 * cursor reach/restore, Ctrl+C emergency auto-revert, interactive /persist vs
 * non-interactive refusal, AGX acceleration separation / zero fake GPU
 * identity, and strict privacy invariants (FM-G01 through FM-G15).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "g7gfx.c"

#define SIM_H_STDIN      ((HANDLE)(uintptr_t)0x100u)
#define SIM_H_STDOUT     ((HANDLE)(uintptr_t)0x101u)
#define SIM_H_BRIDGE     ((HANDLE)(uintptr_t)0x201u)
#define SIM_H_FILE       ((HANDLE)(uintptr_t)0x301u)
#define SIM_H_NTDLL      ((HMODULE)(uintptr_t)0x401u)
#define SIM_H_K32        ((HMODULE)(uintptr_t)0x402u)
#define SIM_H_APP        ((HMODULE)(uintptr_t)0x403u)
#define SIM_HDC_DESKTOP  ((HDC)(uintptr_t)0x501u)
#define SIM_HDC_PROBE    ((HDC)(uintptr_t)0x502u)
#define SIM_HWND_PROBE   ((HWND)(uintptr_t)0x601u)

#define SIM_REG_MININT   ((HKEY)(uintptr_t)0x701u)
#define SIM_REG_PCI      ((HKEY)(uintptr_t)0x702u)
#define SIM_REG_PCI_DEV  ((HKEY)(uintptr_t)0x703u)
#define SIM_REG_PCI_INST ((HKEY)(uintptr_t)0x704u)
#define SIM_REG_DEVKEY   ((HKEY)(uintptr_t)0x705u)

#define SIM_MAX_MODES    32
#define SIM_MAX_PIXELS   32

typedef struct {
    int      x;
    int      y;
    COLORREF c;
} SimPixel;

typedef struct {
    const char *name;
    const char *fm_ids;
    int         passed;
} ScenarioResult;

static const char *g_sim_cmdline;
static DWORD       g_sim_last_err;
static ULONGLONG   g_sim_tick_ms;

/* OS simulation (RtlGetVersion vs GetVersionExA independently configurable) */
static DWORD g_rtl_plat, g_rtl_maj, g_rtl_min, g_rtl_build;
static WORD  g_rtl_sp_maj;
static BYTE  g_rtl_prod;
static DWORD g_vex_plat, g_vex_maj, g_vex_min, g_vex_build;
static WORD  g_vex_sp_maj;
static BYTE  g_vex_prod;
static WORD  g_sim_arch;
static int   g_sim_is_winpe;
static int   g_sim_safe_mode;
static int   g_sim_dpi;
static int   g_sim_mouse_present;

/* Inbox files & registry */
static int         g_has_vga_sys, g_has_vgapnp_sys, g_has_vgasave_sys;
static int         g_has_framebuf_dll, g_has_basicdisplay_sys, g_has_basicrender_sys;
static const char *g_sim_pci_svc;
static const char *g_sim_devkey;
static const char *g_sim_installed_drv;

/* Display state & fault injection */
static int      g_has_primary;
static DEVMODEA g_sim_modes[SIM_MAX_MODES];
static int      g_sim_mode_count;
static DEVMODEA g_sim_cur_mode;
static DEVMODEA g_sim_reg_mode;
static int      g_sim_cur_w, g_sim_cur_h, g_sim_cur_bpp;
static int      g_sim_metric_w, g_sim_metric_h;
static int      g_cds_test_calls;
static int      g_cds_switch_calls;
static int      g_cds_persist_calls;
static int      g_cds_reject_first_test;
static int      g_cds_reject_all_test;
static int      g_cds_reject_freq_gt0_restore;
static int      g_cds_fail_temp_mismatch;
static int      g_cds_corrupt_registry_on_temp;
static int      g_drift_during_hold;

/* Probe window & surface simulation (tracks desktop-DC capture violations!) */
static int      g_probe_wnd_registered;
static int      g_probe_wnd_open;
static int      g_probe_wnd_w, g_probe_wnd_h;
static int      g_probe_wnd_created_count;
static int      g_probe_wnd_destroyed_count;
static int      g_probe_fail_pixel_mismatch;
static int      g_probe_fail_geom;
static COLORREF g_probe_bg_filled;
static SimPixel g_probe_pixels[SIM_MAX_PIXELS];
static int      g_probe_pixel_count;
static int      g_desktop_getpixel_calls; /* MUST ALWAYS REMAIN 0! */
static int      g_desktop_setpixel_calls; /* MUST ALWAYS REMAIN 0! */
static POINT    g_sim_cursor;
static int      g_cursor_moves;

/* Console & ctrl handler simulation */
static int              g_stdin_interactive;
static char             g_stdin_key_char;
static WORD             g_stdin_key_vk;
static int              g_stdin_key_ready;
static int              g_fire_ctrl_c_on_sleep;
static PHANDLER_ROUTINE g_ctrl_handler;
static int              g_ctrl_handler_active;

/* Bridge simulation */
static int              g_bridge_present;
static DWORD            g_bridge_open_err;
static int              g_bridge_open_calls;
static int              g_bridge_open_handles;
static int              g_bridge_contract_violations;
static GXP_INFO         g_bridge_info;
static int              g_panel_ioctl_ok;
static DWORD            g_panel_ioctl_err;
static GXP_PANEL_STATUS g_panel_status;

/* Output capture */
static char  g_stdout_buf[65536];
static DWORD g_stdout_len;
static char  g_file_buf[65536];
static DWORD g_file_len;
static int   g_file_open_handles;
static int   g_file_write_fail;

static ScenarioResult g_results[64];
static int            g_result_count;
static int            g_total_desktop_capture_violations;
static int            g_total_bridge_violations;

static DEVMODEA
make_mode(DWORD w, DWORD h, DWORD bpp, DWORD hz)
{
    DEVMODEA dm;
    memset(&dm, 0, sizeof(dm));
    dm.dmSize = (WORD)sizeof(dm);
    dm.dmPelsWidth = w;
    dm.dmPelsHeight = h;
    dm.dmBitsPerPel = bpp;
    dm.dmDisplayFrequency = hz;
    return dm;
}

static COLORREF
quantize_for_bpp(COLORREF c, int bpp)
{
    if (bpp >= 24) {
        return c;
    }
    /* Simulate 16-bpp RGB565 quantization */
    DWORD r = (c & 0xFFu) & 0xF8u;
    DWORD g = ((c >> 8) & 0xFFu) & 0xFCu;
    DWORD b = ((c >> 16) & 0xFFu) & 0xF8u;
    return (COLORREF)(r | (g << 8) | (b << 16));
}

static void
sim_set_os(DWORD maj, DWORD min, DWORD build, WORD sp, BYTE prod, WORD arch)
{
    g_rtl_plat = VER_PLATFORM_WIN32_NT;
    g_rtl_maj = maj;
    g_rtl_min = min;
    g_rtl_build = build;
    g_rtl_sp_maj = sp;
    g_rtl_prod = prod;
    g_vex_plat = VER_PLATFORM_WIN32_NT;
    g_vex_maj = maj;
    g_vex_min = min;
    g_vex_build = build;
    g_vex_sp_maj = sp;
    g_vex_prod = prod;
    g_sim_arch = arch;
}

static void
sim_reset_vista_baseline(void)
{
    g_sim_last_err = 0u;
    g_sim_tick_ms = 5000000000ULL; /* > 49.7 days to exercise 64-bit GetTickCount64 */
    sim_set_os(6u, 0u, 6002u, 2u, VER_NT_WORKSTATION, PROCESSOR_ARCHITECTURE_AMD64);
    g_sim_is_winpe = 0;
    g_sim_safe_mode = 0;
    g_sim_dpi = 96;
    g_sim_mouse_present = 1;

    g_has_vga_sys = 1;
    g_has_vgapnp_sys = 1;
    g_has_vgasave_sys = 1;
    g_has_framebuf_dll = 1;
    g_has_basicdisplay_sys = 0;
    g_has_basicrender_sys = 0;
    g_sim_pci_svc = "vgapnp";
    g_sim_devkey = "\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\Video\\{POISON-GUID-9999}\\0000";
    g_sim_installed_drv = "framebuf";

    g_has_primary = 1;
    g_sim_mode_count = 0;
    g_sim_modes[g_sim_mode_count++] = make_mode(640u, 480u, 8u, 60u);
    g_sim_modes[g_sim_mode_count++] = make_mode(800u, 600u, 32u, 1u);
    g_sim_modes[g_sim_mode_count++] = make_mode(1024u, 768u, 32u, 60u);
    g_sim_modes[g_sim_mode_count++] = make_mode(1280u, 1024u, 16u, 60u);
    g_sim_modes[g_sim_mode_count++] = make_mode(1728u, 1117u, 32u, 60u);
    g_sim_modes[g_sim_mode_count++] = make_mode(1920u, 1080u, 32u, 60u);
    g_sim_modes[g_sim_mode_count++] = make_mode(3456u, 2234u, 32u, 60u);

    g_sim_cur_mode = make_mode(800u, 600u, 32u, 1u);
    g_sim_reg_mode = make_mode(800u, 600u, 32u, 1u);
    g_sim_cur_w = 800;
    g_sim_cur_h = 600;
    g_sim_cur_bpp = 32;
    g_sim_metric_w = 800;
    g_sim_metric_h = 600;

    g_cds_test_calls = 0;
    g_cds_switch_calls = 0;
    g_cds_persist_calls = 0;
    g_cds_reject_first_test = 0;
    g_cds_reject_all_test = 0;
    g_cds_reject_freq_gt0_restore = 0;
    g_cds_fail_temp_mismatch = 0;
    g_cds_corrupt_registry_on_temp = 0;
    g_drift_during_hold = 0;

    g_probe_wnd_registered = 0;
    g_probe_wnd_open = 0;
    g_probe_wnd_w = 0;
    g_probe_wnd_h = 0;
    g_probe_wnd_created_count = 0;
    g_probe_wnd_destroyed_count = 0;
    g_probe_fail_pixel_mismatch = 0;
    g_probe_fail_geom = 0;
    g_probe_bg_filled = 0u;
    g_probe_pixel_count = 0;
    g_desktop_getpixel_calls = 0;
    g_desktop_setpixel_calls = 0;
    g_sim_cursor.x = 120;
    g_sim_cursor.y = 90;
    g_cursor_moves = 0;

    g_stdin_interactive = 0;
    g_stdin_key_char = 0;
    g_stdin_key_vk = 0;
    g_stdin_key_ready = 0;
    g_fire_ctrl_c_on_sleep = 0;
    g_ctrl_handler = NULL;
    g_ctrl_handler_active = 0;

    g_bridge_present = 1;
    g_bridge_open_err = ERROR_FILE_NOT_FOUND;
    g_bridge_open_calls = 0;
    g_bridge_open_handles = 0;
    g_bridge_contract_violations = 0;
    g_bridge_info.version = GXP_VERSION;
    g_bridge_info.size = (ULONG)sizeof(GXP_INFO);
    g_bridge_info.chip = 0x6031u; /* Poison hardware ID: MUST NEVER leak */
    g_bridge_info.board = 0x46u;  /* Poison hardware ID: MUST NEVER leak */
    g_bridge_info.capabilities = GXP_CAP_SMC | GXP_CAP_TRACKPAD;

    g_panel_ioctl_ok = 1;
    g_panel_ioctl_err = 0u;
    memset(&g_panel_status, 0, sizeof(g_panel_status));
    g_panel_status.version = GXP_PANEL_ABI_VERSION;
    g_panel_status.size = (ULONG)sizeof(GXP_PANEL_STATUS);
    g_panel_status.magic = GXP_PANEL_MAGIC;
    g_panel_status.flags = GXP_PANEL_FLAG_LIVE | GXP_PANEL_FLAG_RATE_VALID |
                           GXP_PANEL_FLAG_NITS_VALID | GXP_PANEL_FLAG_READY;
    g_panel_status.refresh_hz = 120u;
    g_panel_status.brightness_nits = 250u;
    g_panel_status.hw_status = GXP_PANEL_HW_READY;

    g_stdout_len = 0u;
    g_stdout_buf[0] = '\0';
    g_file_len = 0u;
    g_file_buf[0] = '\0';
    g_file_open_handles = 0;
    g_file_write_fail = 0;
}

static void
sim_set_win8_profile(DWORD minor, DWORD build)
{
    sim_reset_vista_baseline();
    sim_set_os(6u, minor, build, 0u, VER_NT_WORKSTATION, PROCESSOR_ARCHITECTURE_AMD64);
    g_has_vga_sys = 0;
    g_has_vgapnp_sys = 0;
    g_has_framebuf_dll = 0;
    g_has_basicdisplay_sys = 1;
    g_has_basicrender_sys = 1;
    g_sim_pci_svc = "BasicDisplay";
    g_sim_devkey = "\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\BasicDisplay\\Device0";
    g_sim_installed_drv = "BasicDisplay";
    g_sim_cur_mode = make_mode(1024u, 768u, 32u, 60u);
    g_sim_reg_mode = make_mode(1024u, 768u, 32u, 60u);
    g_sim_cur_w = 1024;
    g_sim_cur_h = 768;
    g_sim_cur_bpp = 32;
    g_sim_metric_w = 1024;
    g_sim_metric_h = 768;
}

/* ---- Simulated Win32 API Implementations ---- */

static DWORD WINAPI
SimRtlGetVersion(GXP_RTL_OSVERSIONINFOEXW *w)
{
    if (!w || w->dwOSVersionInfoSize != sizeof(*w)) {
        return 1u;
    }
    w->dwPlatformId = g_rtl_plat;
    w->dwMajorVersion = g_rtl_maj;
    w->dwMinorVersion = g_rtl_min;
    w->dwBuildNumber = g_rtl_build;
    w->wServicePackMajor = g_rtl_sp_maj;
    w->wProductType = g_rtl_prod;
    return 0u;
}

static VOID WINAPI
SimGetNativeSystemInfo(LPSYSTEM_INFO si)
{
    memset(si, 0, sizeof(*si));
    si->wProcessorArchitecture = g_sim_arch;
}

DWORD GetLastError(void) { return g_sim_last_err; }
void SetLastError(DWORD err) { g_sim_last_err = err; }
ULONGLONG GetTickCount64(void) { return g_sim_tick_ms; }

void
Sleep(DWORD ms)
{
    g_sim_tick_ms += (ULONGLONG)ms;
    if (g_drift_during_hold && g_sim_cur_w != 640) {
        g_sim_cur_w = 640;
        g_sim_cur_h = 480;
        g_sim_metric_w = 640;
        g_sim_metric_h = 480;
    }
    if (g_fire_ctrl_c_on_sleep && g_ctrl_handler_active && g_ctrl_handler) {
        g_fire_ctrl_c_on_sleep = 0;
        (void)g_ctrl_handler(CTRL_C_EVENT);
    }
}

HANDLE
GetStdHandle(DWORD id)
{
    if (id == STD_INPUT_HANDLE) {
        return SIM_H_STDIN;
    }
    if (id == STD_OUTPUT_HANDLE) {
        return SIM_H_STDOUT;
    }
    return INVALID_HANDLE_VALUE;
}

const char *GetCommandLineA(void) { return g_sim_cmdline; }
void ExitProcess(UINT code) { (void)code; }

BOOL
WriteFile(HANDLE h, const void *buf, DWORD len, DWORD *written, void *ov)
{
    (void)ov;
    if (h == SIM_H_STDOUT) {
        DWORD cp = (g_stdout_len + len < sizeof(g_stdout_buf) - 1u)
                       ? len
                       : (DWORD)(sizeof(g_stdout_buf) - 1u - g_stdout_len);
        memcpy(g_stdout_buf + g_stdout_len, buf, cp);
        g_stdout_len += cp;
        g_stdout_buf[g_stdout_len] = '\0';
        if (written) {
            *written = len;
        }
        return TRUE;
    }
    if (h == SIM_H_FILE) {
        if (g_file_write_fail == 1) {
            g_sim_last_err = ERROR_WRITE_FAULT;
            return FALSE;
        }
        DWORD cp = (g_file_len + len < sizeof(g_file_buf) - 1u)
                       ? len
                       : (DWORD)(sizeof(g_file_buf) - 1u - g_file_len);
        memcpy(g_file_buf + g_file_len, buf, cp);
        g_file_len += cp;
        g_file_buf[g_file_len] = '\0';
        if (written) {
            *written = len;
        }
        return TRUE;
    }
    return FALSE;
}

BOOL
FlushFileBuffers(HANDLE h)
{
    return (h == SIM_H_FILE && g_file_write_fail == 0) ? TRUE : FALSE;
}

BOOL
CloseHandle(HANDLE h)
{
    if (h == SIM_H_BRIDGE) {
        if (g_bridge_open_handles > 0) {
            g_bridge_open_handles--;
        } else {
            g_bridge_contract_violations++;
        }
        return TRUE;
    }
    if (h == SIM_H_FILE) {
        if (g_file_open_handles > 0) {
            g_file_open_handles--;
        }
        return TRUE;
    }
    return FALSE;
}

HANDLE
CreateFileA(const char *path, DWORD access, DWORD share, void *sa,
            DWORD disp, DWORD flags, HANDLE tmpl)
{
    (void)sa;
    (void)flags;
    (void)tmpl;
    if (strcmp(path, GXP_PATH) == 0) {
        g_bridge_open_calls++;
        /* Must be strictly read-only! */
        if (access != GENERIC_READ || share != (FILE_SHARE_READ | FILE_SHARE_WRITE) ||
            disp != OPEN_EXISTING) {
            g_bridge_contract_violations++;
            g_sim_last_err = ERROR_ACCESS_DENIED;
            return INVALID_HANDLE_VALUE;
        }
        if (!g_bridge_present) {
            g_sim_last_err = g_bridge_open_err;
            return INVALID_HANDLE_VALUE;
        }
        g_bridge_open_handles++;
        return SIM_H_BRIDGE;
    }
    if (access == GENERIC_WRITE && disp == CREATE_ALWAYS) {
        if (g_file_write_fail == 2) {
            g_sim_last_err = ERROR_ACCESS_DENIED;
            return INVALID_HANDLE_VALUE;
        }
        g_file_len = 0u;
        g_file_buf[0] = '\0';
        g_file_open_handles++;
        return SIM_H_FILE;
    }
    g_bridge_contract_violations++;
    return INVALID_HANDLE_VALUE;
}

BOOL
DeviceIoControl(HANDLE h, DWORD code, void *inb, DWORD inl,
                void *outb, DWORD outl, DWORD *ret, void *ov)
{
    (void)ov;
    if (h != SIM_H_BRIDGE || inb != NULL || inl != 0u || outb == NULL || ret == NULL) {
        g_bridge_contract_violations++;
        return FALSE;
    }
    /* Must NEVER send mutating GPU or panel step IOCTLs! */
    if (code == GXP_IOCTL_GPU || code == GXP_IOCTL_PANEL_STEP) {
        g_bridge_contract_violations++;
        g_sim_last_err = ERROR_NOT_SUPPORTED;
        return FALSE;
    }
    if (code == GXP_IOCTL_INFO) {
        if (outl != sizeof(GXP_INFO)) {
            g_bridge_contract_violations++;
            return FALSE;
        }
        memcpy(outb, &g_bridge_info, sizeof(GXP_INFO));
        *ret = (DWORD)sizeof(GXP_INFO);
        return TRUE;
    }
    if (code == GXP_IOCTL_PANEL_STATUS) {
        if (outl != sizeof(GXP_PANEL_STATUS)) {
            g_bridge_contract_violations++;
            return FALSE;
        }
        if (!g_panel_ioctl_ok) {
            g_sim_last_err = g_panel_ioctl_err;
            *ret = 0u;
            return FALSE;
        }
        memcpy(outb, &g_panel_status, sizeof(GXP_PANEL_STATUS));
        *ret = (DWORD)sizeof(GXP_PANEL_STATUS);
        return TRUE;
    }
    g_bridge_contract_violations++;
    return FALSE;
}

HMODULE
GetModuleHandleA(const char *name)
{
    if (!name) {
        return SIM_H_APP;
    }
    if (strcmp(name, "ntdll.dll") == 0) {
        return SIM_H_NTDLL;
    }
    if (strcmp(name, "kernel32.dll") == 0) {
        return SIM_H_K32;
    }
    return NULL;
}

FARPROC
GetProcAddress(HMODULE mod, const char *name)
{
    if (mod == SIM_H_NTDLL && strcmp(name, "RtlGetVersion") == 0) {
        return (FARPROC)SimRtlGetVersion;
    }
    if (mod == SIM_H_K32 && strcmp(name, "GetNativeSystemInfo") == 0) {
        return (FARPROC)SimGetNativeSystemInfo;
    }
    return NULL;
}

BOOL
GetVersionExA(OSVERSIONINFOA *vi)
{
    if (!vi) {
        return FALSE;
    }
    vi->dwPlatformId = g_vex_plat;
    vi->dwMajorVersion = g_vex_maj;
    vi->dwMinorVersion = g_vex_min;
    vi->dwBuildNumber = g_vex_build;
    strcpy(vi->szCSDVersion, "SECRET_CSD_POISON");
    if (vi->dwOSVersionInfoSize >= sizeof(OSVERSIONINFOEXA)) {
        OSVERSIONINFOEXA *ex = (OSVERSIONINFOEXA *)vi;
        ex->wServicePackMajor = g_vex_sp_maj;
        ex->wProductType = g_vex_prod;
    }
    return TRUE;
}

void
GetSystemInfo(SYSTEM_INFO *si)
{
    SimGetNativeSystemInfo(si);
}

DWORD
GetSystemDirectoryA(char *buf, DWORD size)
{
    static const char s[] = "C:\\Windows\\system32";
    if (size < sizeof(s)) {
        return 0u;
    }
    memcpy(buf, s, sizeof(s));
    return (DWORD)(sizeof(s) - 1u);
}

DWORD
GetFileAttributesA(const char *path)
{
    if (strstr(path, "drivers\\vga.sys"))          return g_has_vga_sys ? FILE_ATTRIBUTE_NORMAL : 0xFFFFFFFFu;
    if (strstr(path, "drivers\\vgapnp.sys"))       return g_has_vgapnp_sys ? FILE_ATTRIBUTE_NORMAL : 0xFFFFFFFFu;
    if (strstr(path, "drivers\\vgasave.sys"))      return g_has_vgasave_sys ? FILE_ATTRIBUTE_NORMAL : 0xFFFFFFFFu;
    if (strstr(path, "\\framebuf.dll"))            return g_has_framebuf_dll ? FILE_ATTRIBUTE_NORMAL : 0xFFFFFFFFu;
    if (strstr(path, "drivers\\basicdisplay.sys")) return g_has_basicdisplay_sys ? FILE_ATTRIBUTE_NORMAL : 0xFFFFFFFFu;
    if (strstr(path, "drivers\\basicrender.sys"))  return g_has_basicrender_sys ? FILE_ATTRIBUTE_NORMAL : 0xFFFFFFFFu;
    return 0xFFFFFFFFu;
}

BOOL
GetConsoleMode(HANDLE h, DWORD *mode)
{
    if (h != SIM_H_STDIN || !g_stdin_interactive) {
        return FALSE;
    }
    if (mode) {
        *mode = 1u;
    }
    return TRUE;
}

BOOL FlushConsoleInputBuffer(HANDLE h) { (void)h; return TRUE; }

BOOL
PeekConsoleInputA(HANDLE h, INPUT_RECORD *buf, DWORD len, DWORD *read)
{
    (void)h;
    (void)buf;
    (void)len;
    if (g_stdin_key_ready) {
        *read = 1u;
        return TRUE;
    }
    *read = 0u;
    return TRUE;
}

BOOL
ReadConsoleInputA(HANDLE h, INPUT_RECORD *buf, DWORD len, DWORD *read)
{
    (void)h;
    (void)len;
    if (!g_stdin_key_ready) {
        *read = 0u;
        return FALSE;
    }
    memset(buf, 0, sizeof(*buf));
    buf->EventType = KEY_EVENT;
    buf->Event.KeyEvent.bKeyDown = TRUE;
    buf->Event.KeyEvent.uChar.AsciiChar = g_stdin_key_char;
    buf->Event.KeyEvent.wVirtualKeyCode = g_stdin_key_vk;
    g_stdin_key_ready = 0;
    *read = 1u;
    return TRUE;
}

BOOL
SetConsoleCtrlHandler(PHANDLER_ROUTINE fn, BOOL add)
{
    if (add) {
        g_ctrl_handler = fn;
        g_ctrl_handler_active = 1;
    } else {
        g_ctrl_handler_active = 0;
        g_ctrl_handler = NULL;
    }
    return TRUE;
}

LONG
RegOpenKeyExA(HKEY root, const char *subkey, DWORD opt, DWORD sam, HKEY *out)
{
    (void)opt;
    (void)sam;
    if (root == HKEY_LOCAL_MACHINE && strcmp(subkey, REG_PATH_MININT) == 0) {
        if (g_sim_is_winpe) {
            *out = SIM_REG_MININT;
            return ERROR_SUCCESS;
        }
        return ERROR_FILE_NOT_FOUND;
    }
    if (root == HKEY_LOCAL_MACHINE && strcmp(subkey, REG_PATH_PCI_ENUM) == 0) {
        *out = SIM_REG_PCI;
        return ERROR_SUCCESS;
    }
    if (root == SIM_REG_PCI && strstr(subkey, "VEN_1234&DEV_1111")) {
        *out = SIM_REG_PCI_DEV;
        return ERROR_SUCCESS;
    }
    if (root == SIM_REG_PCI_DEV) {
        *out = SIM_REG_PCI_INST;
        return ERROR_SUCCESS;
    }
    if (root == HKEY_LOCAL_MACHINE && g_sim_devkey && strstr(g_sim_devkey, subkey)) {
        *out = SIM_REG_DEVKEY;
        return ERROR_SUCCESS;
    }
    return ERROR_FILE_NOT_FOUND;
}

LONG RegCloseKey(HKEY key) { (void)key; return ERROR_SUCCESS; }

LONG
RegEnumKeyExA(HKEY key, DWORD idx, char *name, DWORD *len,
              void *rsv, char *cls, DWORD *clsLen, void *ft)
{
    (void)rsv;
    (void)cls;
    (void)clsLen;
    (void)ft;
    if (key == SIM_REG_PCI && idx == 0u) {
        static const char k[] = "VEN_1234&DEV_1111&SUBSYS_11001AF4&REV_02";
        memcpy(name, k, sizeof(k));
        *len = (DWORD)(sizeof(k) - 1u);
        return ERROR_SUCCESS;
    }
    if (key == SIM_REG_PCI_DEV && idx == 0u) {
        static const char inst[] = "3&POISON_INST_1234&0&10";
        memcpy(name, inst, sizeof(inst));
        *len = (DWORD)(sizeof(inst) - 1u);
        return ERROR_SUCCESS;
    }
    return ERROR_FILE_NOT_FOUND;
}

LONG
RegQueryValueExA(HKEY key, const char *name, void *rsv, DWORD *type,
                 BYTE *data, DWORD *len)
{
    (void)rsv;
    if (key == SIM_REG_PCI_INST && strcmp(name, "Service") == 0 && g_sim_pci_svc) {
        DWORD sz = (DWORD)strlen(g_sim_pci_svc) + 1u;
        if (*len < sz) return ERROR_GEN_FAILURE;
        memcpy(data, g_sim_pci_svc, sz);
        *type = REG_SZ;
        *len = sz;
        return ERROR_SUCCESS;
    }
    if (key == SIM_REG_PCI_INST && strcmp(name, "ConfigFlags") == 0) {
        DWORD zero = 0u;
        memcpy(data, &zero, 4u);
        *type = REG_DWORD;
        *len = 4u;
        return ERROR_SUCCESS;
    }
    if (key == SIM_REG_DEVKEY && strcmp(name, "InstalledDisplayDrivers") == 0 && g_sim_installed_drv) {
        DWORD sz = (DWORD)strlen(g_sim_installed_drv) + 1u;
        if (*len < sz) return ERROR_GEN_FAILURE;
        memcpy(data, g_sim_installed_drv, sz);
        *type = REG_MULTI_SZ;
        *len = sz;
        return ERROR_SUCCESS;
    }
    return ERROR_FILE_NOT_FOUND;
}

int
GetSystemMetrics(int idx)
{
    if (idx == SM_CLEANBOOT)    return g_sim_safe_mode;
    if (idx == SM_CMONITORS)    return 1;
    if (idx == SM_CXSCREEN)     return g_sim_metric_w;
    if (idx == SM_CYSCREEN)     return g_sim_metric_h;
    if (idx == SM_MOUSEPRESENT) return g_sim_mouse_present;
    return 0;
}

HDC
GetDC(HWND hwnd)
{
    if (hwnd == NULL) {
        return SIM_HDC_DESKTOP;
    }
    if (hwnd == SIM_HWND_PROBE && g_probe_wnd_open) {
        return SIM_HDC_PROBE;
    }
    return NULL;
}

int ReleaseDC(HWND hwnd, HDC dc) { (void)hwnd; (void)dc; return 1; }

int
GetDeviceCaps(HDC dc, int idx)
{
    if (dc != SIM_HDC_DESKTOP) {
        return 0;
    }
    if (idx == HORZRES)    return g_sim_cur_w;
    if (idx == VERTRES)    return g_sim_cur_h;
    if (idx == PLANES)     return 1;
    if (idx == BITSPIXEL)  return g_sim_cur_bpp;
    if (idx == VREFRESH)   return (int)g_sim_cur_mode.dmDisplayFrequency;
    if (idx == LOGPIXELSX) return g_sim_dpi;
    if (idx == LOGPIXELSY) return g_sim_dpi;
    return 0;
}

BOOL
EnumDisplayDevicesA(const char *dev, DWORD idx, DISPLAY_DEVICEA *dd, DWORD flags)
{
    (void)dev;
    (void)flags;
    if (!g_has_primary || idx > 0u) {
        return FALSE;
    }
    memset(dd, 0, sizeof(*dd));
    dd->cb = (DWORD)sizeof(*dd);
    strcpy(dd->DeviceName, "\\\\.\\DISPLAY1");
    strcpy(dd->DeviceString, "POISON_ADAPTER_DESC_DO_NOT_LEAK");
    dd->StateFlags = DISPLAY_DEVICE_PRIMARY_DEVICE | 1u;
    if (g_sim_devkey) {
        strncpy(dd->DeviceKey, g_sim_devkey, sizeof(dd->DeviceKey) - 1u);
    }
    return TRUE;
}

BOOL
EnumDisplaySettingsA(const char *dev, DWORD modeNum, DEVMODEA *dm)
{
    (void)dev;
    if (modeNum == ENUM_CURRENT_SETTINGS) {
        *dm = g_sim_cur_mode;
        return TRUE;
    }
    if (modeNum == ENUM_REGISTRY_SETTINGS) {
        *dm = g_sim_reg_mode;
        return TRUE;
    }
    if ((int)modeNum < g_sim_mode_count) {
        *dm = g_sim_modes[modeNum];
        return TRUE;
    }
    return FALSE;
}

LONG
ChangeDisplaySettingsExA(const char *dev, DEVMODEA *dm, HWND hwnd, DWORD flags, void *lparam)
{
    (void)dev;
    (void)hwnd;
    (void)lparam;
    if (flags == CDS_TEST) {
        g_cds_test_calls++;
        if (g_cds_reject_all_test) {
            return DISP_CHANGE_BADMODE;
        }
        if (g_cds_reject_first_test && g_cds_test_calls == 1) {
            return DISP_CHANGE_BADMODE;
        }
        return DISP_CHANGE_SUCCESSFUL;
    }
    if (dm == NULL) {
        g_sim_cur_mode = g_sim_reg_mode;
        g_sim_cur_w = (int)g_sim_reg_mode.dmPelsWidth;
        g_sim_cur_h = (int)g_sim_reg_mode.dmPelsHeight;
        g_sim_cur_bpp = (int)g_sim_reg_mode.dmBitsPerPel;
        g_sim_metric_w = g_sim_cur_w;
        g_sim_metric_h = g_sim_cur_h;
        return DISP_CHANGE_SUCCESSFUL;
    }
    if ((flags & CDS_UPDATEREGISTRY) != 0u) {
        g_cds_persist_calls++;
        g_sim_reg_mode = *dm;
        g_sim_cur_mode = *dm;
        g_sim_cur_w = (int)dm->dmPelsWidth;
        g_sim_cur_h = (int)dm->dmPelsHeight;
        g_sim_cur_bpp = (int)dm->dmBitsPerPel;
        g_sim_metric_w = g_sim_cur_w;
        g_sim_metric_h = g_sim_cur_h;
        return DISP_CHANGE_SUCCESSFUL;
    }
    g_cds_switch_calls++;
    if (g_cds_reject_freq_gt0_restore && g_cds_switch_calls >= 2 &&
        (dm->dmFields & DM_DISPLAYFREQUENCY) != 0u) {
        return DISP_CHANGE_BADMODE;
    }
    g_sim_cur_mode = *dm;
    g_sim_cur_w = (int)dm->dmPelsWidth;
    g_sim_cur_h = (int)dm->dmPelsHeight;
    g_sim_cur_bpp = (int)dm->dmBitsPerPel;
    g_sim_metric_w = g_sim_cur_w;
    g_sim_metric_h = g_sim_cur_h;
    if (g_cds_fail_temp_mismatch && g_cds_switch_calls == 1) {
        g_sim_cur_w = 800;
        g_sim_metric_w = 800;
    }
    if (g_cds_corrupt_registry_on_temp && g_cds_switch_calls == 1) {
        g_sim_reg_mode = *dm;
    }
    return DISP_CHANGE_SUCCESSFUL;
}

BOOL GetCursorPos(POINT *pt) { *pt = g_sim_cursor; return TRUE; }

BOOL
SetCursorPos(int x, int y)
{
    g_cursor_moves++;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= g_sim_cur_w) x = g_sim_cur_w - 1;
    if (y >= g_sim_cur_h) y = g_sim_cur_h - 1;
    g_sim_cursor.x = x;
    g_sim_cursor.y = y;
    return TRUE;
}

WORD RegisterClassA(const WNDCLASSA *wc) { (void)wc; g_probe_wnd_registered = 1; return 1u; }
BOOL UnregisterClassA(const char *cls, HINSTANCE inst) { (void)cls; (void)inst; g_probe_wnd_registered = 0; return TRUE; }

HWND
CreateWindowExA(DWORD ex, const char *cls, const char *title, DWORD style,
                int x, int y, int w, int h, HWND parent, HMENU menu,
                HINSTANCE inst, void *param)
{
    (void)ex; (void)cls; (void)title; (void)style; (void)x; (void)y;
    (void)parent; (void)menu; (void)inst; (void)param;
    g_probe_wnd_open = 1;
    g_probe_wnd_w = g_probe_fail_geom ? (w / 2) : w;
    g_probe_wnd_h = h;
    g_probe_wnd_created_count++;
    g_probe_pixel_count = 0;
    g_probe_bg_filled = 0u;
    return SIM_HWND_PROBE;
}

BOOL
DestroyWindow(HWND hwnd)
{
    if (hwnd == SIM_HWND_PROBE && g_probe_wnd_open) {
        g_probe_wnd_open = 0;
        g_probe_wnd_destroyed_count++;
        return TRUE;
    }
    return FALSE;
}

BOOL ShowWindow(HWND hwnd, int cmd) { (void)hwnd; (void)cmd; return TRUE; }
BOOL UpdateWindow(HWND hwnd) { (void)hwnd; return TRUE; }
BOOL PeekMessageA(MSG *msg, HWND hwnd, UINT minm, UINT maxm, UINT remove) { (void)msg; (void)hwnd; (void)minm; (void)maxm; (void)remove; return FALSE; }
BOOL TranslateMessage(const MSG *msg) { (void)msg; return TRUE; }
LRESULT DispatchMessageA(const MSG *msg) { (void)msg; return 0; }
LRESULT DefWindowProcA(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) { (void)hwnd; (void)msg; (void)wp; (void)lp; return 0; }

BOOL
GetWindowRect(HWND hwnd, RECT *r)
{
    if (hwnd != SIM_HWND_PROBE || !g_probe_wnd_open) return FALSE;
    r->left = 0; r->top = 0; r->right = g_probe_wnd_w; r->bottom = g_probe_wnd_h;
    return TRUE;
}

BOOL
GetClientRect(HWND hwnd, RECT *r)
{
    return GetWindowRect(hwnd, r);
}

HBRUSH CreateSolidBrush(COLORREF color) { return (HBRUSH)(uintptr_t)(color | 0x10000000u); }
BOOL DeleteObject(HGDIOBJ obj) { (void)obj; return TRUE; }

int
FillRect(HDC dc, const RECT *r, HBRUSH br)
{
    (void)r;
    if (dc != SIM_HDC_PROBE || !g_probe_wnd_open) {
        return 0;
    }
    g_probe_bg_filled = quantize_for_bpp((COLORREF)((uintptr_t)br & 0x00FFFFFFu), g_sim_cur_bpp);
    g_probe_pixel_count = 0;
    return 1;
}

BOOL GdiFlush(void) { return TRUE; }

COLORREF
GetPixel(HDC dc, int x, int y)
{
    int i;
    if (dc == SIM_HDC_DESKTOP) {
        g_desktop_getpixel_calls++;
        g_total_desktop_capture_violations++;
        return CLR_INVALID;
    }
    if (dc != SIM_HDC_PROBE || !g_probe_wnd_open ||
        x < 0 || y < 0 || x >= g_probe_wnd_w || y >= g_probe_wnd_h) {
        return CLR_INVALID;
    }
    for (i = 0; i < g_probe_pixel_count; i++) {
        if (g_probe_pixels[i].x == x && g_probe_pixels[i].y == y) {
            return g_probe_fail_pixel_mismatch ? g_probe_bg_filled : g_probe_pixels[i].c;
        }
    }
    return g_probe_bg_filled;
}

COLORREF
SetPixel(HDC dc, int x, int y, COLORREF color)
{
    int i;
    COLORREF q;
    if (dc == SIM_HDC_DESKTOP) {
        g_desktop_setpixel_calls++;
        g_total_desktop_capture_violations++;
        return CLR_INVALID;
    }
    if (dc != SIM_HDC_PROBE || !g_probe_wnd_open ||
        x < 0 || y < 0 || x >= g_probe_wnd_w || y >= g_probe_wnd_h) {
        return CLR_INVALID;
    }
    q = quantize_for_bpp(color, g_sim_cur_bpp);
    for (i = 0; i < g_probe_pixel_count; i++) {
        if (g_probe_pixels[i].x == x && g_probe_pixels[i].y == y) {
            g_probe_pixels[i].c = q;
            return q;
        }
    }
    if (g_probe_pixel_count < SIM_MAX_PIXELS) {
        g_probe_pixels[g_probe_pixel_count].x = x;
        g_probe_pixels[g_probe_pixel_count].y = y;
        g_probe_pixels[g_probe_pixel_count].c = q;
        g_probe_pixel_count++;
    }
    return q;
}

/* ---- Assertion Helpers ---- */

static int
run_cli(const char *cmdline)
{
    int rc;
    g_stdout_len = 0u;
    g_stdout_buf[0] = '\0';
    g_file_len = 0u;
    g_file_buf[0] = '\0';
    g_sim_cmdline = cmdline;
    rc = RunApp();
    g_total_bridge_violations += g_bridge_contract_violations;
    return rc;
}

static int
has_str(const char *hay, const char *needle)
{
    return strstr(hay, needle) != NULL;
}

static int
check_privacy_invariants(const char *text)
{
    static const char *const poison[] = {
        "6031", "0x46", "POISON", "SECRET_CSD", "Apple M3", "M3 Max",
        "\\\\.\\Glass7", "\\\\.\\DISPLAY1", "C:\\PRIVATE", "G15C"
    };
    size_t i;
    for (i = 0; i < sizeof(poison) / sizeof(poison[0]); i++) {
        if (strstr(text, poison[i]) != NULL) {
            fprintf(stderr, "PRIVACY VIOLATION: leaked token '%s' in output:\n%s\n",
                    poison[i], text);
            return 0;
        }
    }
    return 1;
}

static void
record(const char *name, const char *fm_ids, int ok)
{
    if (g_result_count < 64) {
        g_results[g_result_count].name = name;
        g_results[g_result_count].fm_ids = fm_ids;
        g_results[g_result_count].passed = ok ? 1 : 0;
        g_result_count++;
    }
    if (!ok) {
        fprintf(stderr, "FAIL [%s] (%s)\nSTDOUT:\n%s\n", name, fm_ids, g_stdout_buf);
    }
}

int
main(int argc, char **argv)
{
    const char *report_path = NULL;
    int i;
    int failed = 0;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
            report_path = argv[++i];
        }
    }

    /* 1. Vista SP2 x64 status + modes + exercise (including dmDisplayFrequency <= 1 restore) */
    {
        int rc1, rc2, rc3, ok;
        sim_reset_vista_baseline();
        rc1 = run_cli("G7GFX.EXE status /out:C:\\PRIVATE\\SECRET_PATH.TXT");
        ok = (rc1 == 0) &&
             has_str(g_stdout_buf, "OS_EDITION=VISTA_X64") &&
             has_str(g_stdout_buf, "DISPLAY_MODEL=XDDM_NT60_61") &&
             has_str(g_stdout_buf, "DISPLAY_DRIVER_CLASS=INBOX_VGAPNP_XDDM") &&
             has_str(g_stdout_buf, "INBOX_RECOVERY_OK=YES") &&
             has_str(g_stdout_buf, "AGX_ACCEL_STATE=UNAVAILABLE") &&
             has_str(g_stdout_buf, "AGX_GPU_IDENTITY=NONE") &&
             has_str(g_stdout_buf, "PANEL_DXP1_STATE=LIVE") &&
             has_str(g_stdout_buf, "PANEL_REFRESH_HZ=120") &&
             has_str(g_stdout_buf, "RESULT=PASS") &&
             (g_file_len == g_stdout_len) && (g_file_open_handles == 0) &&
             (g_bridge_open_handles == 0) &&
             check_privacy_invariants(g_stdout_buf) && check_privacy_invariants(g_file_buf);
        rc2 = run_cli("G7GFX.EXE modes");
        ok = ok && (rc2 == 0) &&
             has_str(g_stdout_buf, "RECOMMENDED_16M_MODE=1728x1117x32@60") &&
             has_str(g_stdout_buf, "HALF_RETINA_1728x1117x32=AVAILABLE") &&
             has_str(g_stdout_buf, "NATIVE_RETINA_3456x2234x32=AVAILABLE") &&
             check_privacy_invariants(g_stdout_buf);
        rc3 = run_cli("G7GFX.EXE exercise /hold:3000");
        ok = ok && (rc3 == 0) &&
             has_str(g_stdout_buf, "SELECTED_W=1728") &&
             has_str(g_stdout_buf, "SELECTED_H=1117") &&
             has_str(g_stdout_buf, "READBACK_POINTS_PASSED=5") &&
             has_str(g_stdout_buf, "HOLD_MS=3000") &&
             has_str(g_stdout_buf, "REGISTRY_UNCHANGED=YES") &&
             has_str(g_stdout_buf, "RESTORED=YES") &&
             (g_cds_persist_calls == 0) &&
             (g_sim_cur_w == 800 && g_sim_cur_h == 600) &&
             (g_probe_wnd_created_count == 1 && g_probe_wnd_destroyed_count == 1) &&
             (g_desktop_getpixel_calls == 0 && g_desktop_setpixel_calls == 0);
        record("vista_sp2_status_modes_exercise", "FM-G01,FM-G06,FM-G09,FM-G11,FM-G13,FM-G15", ok);
    }

    /* 2. Windows 7 SP1 x64 + 150% DPI: dryrun, temporary /probe + timeout auto-revert + cursor restore */
    {
        int rc1, rc2, rc3, ok;
        sim_reset_vista_baseline();
        sim_set_os(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION, PROCESSOR_ARCHITECTURE_AMD64);
        g_sim_dpi = 144;
        rc1 = run_cli("G7GFX.EXE status");
        ok = (rc1 == 0) &&
             has_str(g_stdout_buf, "OS_EDITION=WIN7_X64") &&
             has_str(g_stdout_buf, "DISPLAY_SCALE_PCT=150");
        rc2 = run_cli("G7GFX.EXE test 1728 1117 32 /dryrun");
        ok = ok && (rc2 == 0) &&
             has_str(g_stdout_buf, "REASON=DRYRUN_PASS") &&
             (g_cds_switch_calls == 0 && g_cds_persist_calls == 0);
        g_stdin_interactive = 1; /* No key pressed -> times out and auto-reverts */
        rc3 = run_cli("G7GFX.EXE test 1728 1117 32 /probe /timeout:3");
        ok = ok && (rc3 == 0) &&
             has_str(g_stdout_buf, "PROBE_SURFACE=PASS") &&
             has_str(g_stdout_buf, "PROBE_CURSOR=PASS") &&
             has_str(g_stdout_buf, "RESTORE_VERIFIED=YES") &&
             has_str(g_stdout_buf, "PERSISTED=NO") &&
             (g_sim_cur_w == 800 && g_sim_cur_h == 600) &&
             (g_sim_cursor.x == 120 && g_sim_cursor.y == 90 && g_cursor_moves == 2) &&
             (g_desktop_getpixel_calls == 0);
        record("win7_sp1_dpi150_dryrun_probe_timeout_revert", "FM-G02,FM-G07,FM-G08,FM-G11,FM-G12", ok);
    }

    /* 3. NT 6.2 compatibility (WDDM 1.2 BasicDisplay + DWM): selects 1920x1080x32 & DWM-safe readback */
    {
        int rc1, rc2, ok;
        sim_set_win8_profile(2u, 9200u);
        g_sim_mode_count = 0;
        g_sim_modes[g_sim_mode_count++] = make_mode(1024u, 768u, 32u, 60u);
        g_sim_modes[g_sim_mode_count++] = make_mode(1280u, 800u, 32u, 60u);
        g_sim_modes[g_sim_mode_count++] = make_mode(1920u, 1080u, 32u, 60u);
        rc1 = run_cli("G7GFX.EXE status");
        ok = (rc1 == 0) &&
             has_str(g_stdout_buf, "OS_EDITION=WIN8_X64") &&
             has_str(g_stdout_buf, "DISPLAY_MODEL=WDDM_NT62_63") &&
             has_str(g_stdout_buf, "DISPLAY_DRIVER_CLASS=INBOX_BASICDISPLAY_WDDM") &&
             has_str(g_stdout_buf, "INBOX_RECOVERY_OK=YES");
        rc2 = run_cli("G7GFX.EXE exercise /hold:500");
        ok = ok && (rc2 == 0) &&
             has_str(g_stdout_buf, "SELECTED_W=1920") &&
             has_str(g_stdout_buf, "SELECTED_H=1080") &&
             has_str(g_stdout_buf, "READBACK_POINTS_PASSED=5") &&
             has_str(g_stdout_buf, "RESTORED=YES") &&
             (g_sim_cur_w == 1024 && g_sim_cur_h == 768) &&
             (g_desktop_getpixel_calls == 0);
        record("nt62_compat_wddm_basicdisplay_dwm_safe_exercise", "FM-G01,FM-G10,FM-G11,FM-G13", ok);
    }

    /* 4. Windows 8.1 x64: truthful manifest + GetVersionExA lie cross-check + headless no-mouse */
    {
        int rc1, rc2, rc3, ok;
        sim_set_win8_profile(3u, 9600u);
        rc1 = run_cli("G7GFX.EXE status");
        ok = (rc1 == 0) &&
             has_str(g_stdout_buf, "OS_EDITION=WIN81_X64") &&
             has_str(g_stdout_buf, "OS_MANIFEST_VERSION_MATCH=YES");
        /* Simulate unmanifested Win8.1 GetVersionExA reporting 6.2.9200 */
        g_vex_min = 2u;
        g_vex_build = 9200u;
        rc2 = run_cli("G7GFX.EXE status");
        ok = ok && (rc2 == 0) &&
             has_str(g_stdout_buf, "OS_EDITION=WIN81_X64") &&
             has_str(g_stdout_buf, "OS_USED_RTL_VERSION=YES") &&
             has_str(g_stdout_buf, "OS_MANIFEST_VERSION_MATCH=NO");
        g_sim_mouse_present = 0;
        rc3 = run_cli("G7GFX.EXE test 1728 1117 32 /probe");
        ok = ok && (rc3 == 0) &&
             has_str(g_stdout_buf, "PROBE_SURFACE=PASS") &&
             has_str(g_stdout_buf, "PROBE_CURSOR=SKIPPED_NO_MOUSE") &&
             (g_cursor_moves == 0);
        record("win81_version_lie_and_no_mouse_probe", "FM-G02,FM-G12", ok);
    }

    /* 5. Negative OS & architecture rejection (Win10, XP x64, Server 2008 R2, x86) */
    {
        int ok = 1;
        struct { DWORD maj, min, bld; BYTE prod; WORD arch; } bad_os[] = {
            { 10u, 0u, 19045u, VER_NT_WORKSTATION, PROCESSOR_ARCHITECTURE_AMD64 },
            {  5u, 2u,  3790u, VER_NT_WORKSTATION, PROCESSOR_ARCHITECTURE_AMD64 },
            {  6u, 1u,  7601u, VER_NT_SERVER,      PROCESSOR_ARCHITECTURE_AMD64 },
            {  6u, 1u,  7601u, VER_NT_WORKSTATION, PROCESSOR_ARCHITECTURE_INTEL },
        };
        for (i = 0; i < 4; i++) {
            int rc;
            sim_reset_vista_baseline();
            sim_set_os(bad_os[i].maj, bad_os[i].min, bad_os[i].bld, 0u, bad_os[i].prod, bad_os[i].arch);
            rc = run_cli("G7GFX.EXE exercise");
            if (rc != (int)G7GFX_EXIT_UNSUPPORTED_OS ||
                !has_str(g_stdout_buf, "REASON=UNSUPPORTED_OS") ||
                g_cds_switch_calls != 0 || g_bridge_open_calls != 0) {
                ok = 0;
            }
        }
        record("unsupported_os_and_arch_fail_closed", "FM-G03", ok);
    }

    /* 6. Safe Mode refusal + read-only /dryrun + opt-in /allow-safemode + missing inbox recovery */
    {
        int rc1, rc2, rc_dry, rc3, rc4, ok;
        sim_reset_vista_baseline();
        g_sim_safe_mode = 1;
        rc1 = run_cli("G7GFX.EXE exercise");
        rc2 = run_cli("G7GFX.EXE test 1728 1117 32");
        rc_dry = run_cli("G7GFX.EXE test 1728 1117 32 /dryrun");
        ok = (rc1 == (int)G7GFX_EX_SAFE_MODE) && (rc2 == 1) &&
             (rc_dry == 0 && has_str(g_stdout_buf, "REASON=DRYRUN_PASS")) &&
             (g_cds_switch_calls == 0);
        rc3 = run_cli("G7GFX.EXE exercise /allow-safemode /hold:0");
        ok = ok && (rc3 == 0) && has_str(g_stdout_buf, "RESULT=PASS");
        sim_set_win8_profile(3u, 9600u);
        g_has_basicdisplay_sys = 0;
        rc4 = run_cli("G7GFX.EXE exercise");
        ok = ok && (rc4 == (int)G7GFX_EX_INBOX_MISSING) &&
             has_str(g_stdout_buf, "REASON=INBOX_RECOVERY_MISSING");
        record("safe_mode_guard_and_inbox_recovery", "FM-G10", ok);
    }

    /* 7. Aperture/16-bpp bounds, unenumerated rejection, CDS_TEST fallback to 16-bpp RGB565 */
    {
        int rc1, rc2, rc3, rc4, ok;
        sim_reset_vista_baseline();
        rc1 = run_cli("G7GFX.EXE test 1920 1080 16");
        ok = (rc1 == 1) && has_str(g_stdout_buf, "REASON=MODE_OUT_OF_SAFETY_BOUNDS");
        rc2 = run_cli("G7GFX.EXE test 800 600 8");
        ok = ok && (rc2 == 1) && has_str(g_stdout_buf, "REASON=MODE_OUT_OF_SAFETY_BOUNDS");
        rc3 = run_cli("G7GFX.EXE test 1400 1050 32");
        ok = ok && (rc3 == 1) && has_str(g_stdout_buf, "REASON=MODE_NOT_ENUMERATED") &&
             (g_cds_test_calls == 0 && g_cds_switch_calls == 0);
        /* Top 32-bpp candidate rejected by CDS_TEST -> falls back to 1280x1024x16 RGB565 */
        sim_reset_vista_baseline();
        g_sim_mode_count = 0;
        g_sim_modes[g_sim_mode_count++] = make_mode(1728u, 1117u, 32u, 60u);
        g_sim_modes[g_sim_mode_count++] = make_mode(1280u, 1024u, 16u, 60u);
        g_cds_reject_first_test = 1;
        rc4 = run_cli("G7GFX.EXE exercise /hold:0");
        ok = ok && (rc4 == 0) &&
             has_str(g_stdout_buf, "CANDIDATES_TESTED=2") &&
             has_str(g_stdout_buf, "SELECTED_W=1280") &&
             has_str(g_stdout_buf, "SELECTED_BPP=16") &&
             has_str(g_stdout_buf, "READBACK_POINTS_PASSED=5");
        record("aperture_16bpp_bounds_and_cds_fallback", "FM-G06,FM-G11,FM-G13", ok);
    }

    /* 8. /persist guard (non-interactive refusal, cancel revert, interactive Y commit) + Ctrl+C revert */
    {
        int rc1, rc2, rc3, rc4, ok;
        sim_reset_vista_baseline();
        g_stdin_interactive = 0;
        rc1 = run_cli("G7GFX.EXE test 1728 1117 32 /persist");
        ok = (rc1 == 1) &&
             has_str(g_stdout_buf, "REASON=PERSIST_NONINTERACTIVE_REVERTED") &&
             has_str(g_stdout_buf, "PERSISTED=NO") &&
             has_str(g_stdout_buf, "RESTORED=YES") &&
             (g_cds_persist_calls == 0);

        sim_reset_vista_baseline();
        g_stdin_interactive = 1;
        g_stdin_key_vk = VK_ESCAPE;
        g_stdin_key_ready = 1;
        rc2 = run_cli("G7GFX.EXE test 1728 1117 32 /persist /timeout:5");
        ok = ok && (rc2 == 1) &&
             has_str(g_stdout_buf, "REASON=PERSIST_CANCELLED_REVERTED") &&
             (g_cds_persist_calls == 0 && g_sim_cur_w == 800);

        sim_reset_vista_baseline();
        g_stdin_interactive = 1;
        g_stdin_key_char = 'Y';
        g_stdin_key_ready = 1;
        rc3 = run_cli("G7GFX.EXE test 1728 1117 32 /probe /persist /timeout:5");
        ok = ok && (rc3 == 0) &&
             has_str(g_stdout_buf, "REASON=PERSISTED_OK") &&
             has_str(g_stdout_buf, "PERSISTED=YES") &&
             (g_cds_persist_calls == 1 && g_sim_reg_mode.dmPelsWidth == 1728u);

        /* Ctrl+C during interactive wait triggers emergency handler auto-revert */
        sim_reset_vista_baseline();
        g_stdin_interactive = 1;
        g_fire_ctrl_c_on_sleep = 1;
        rc4 = run_cli("G7GFX.EXE test 1728 1117 32 /timeout:10");
        ok = ok && (rc4 == 1) &&
             has_str(g_stdout_buf, "CTRL_INTERRUPTED=YES") &&
             has_str(g_stdout_buf, "CDS_RESTORE_STATUS=REVERTED_BY_CTRL_HANDLER") &&
             has_str(g_stdout_buf, "RESTORED=YES") &&
             (g_sim_cur_w == 800 && g_sim_cur_h == 600);
        record("persist_confirmation_and_ctrl_c_auto_revert", "FM-G07,FM-G08", ok);
    }

    /* 9. Fault auto-revert: geometry mismatch, probe mismatch, hold drift, restore freq retry, persist leak */
    {
        int rc1, rc2, rc3, rc4, rc5, ok;
        sim_reset_vista_baseline();
        g_cds_fail_temp_mismatch = 1;
        rc1 = run_cli("G7GFX.EXE exercise /hold:0");
        ok = (rc1 == (int)G7GFX_EX_LIVE_GDI_MISMATCH) &&
             has_str(g_stdout_buf, "RESTORED=YES");

        sim_reset_vista_baseline();
        g_probe_fail_pixel_mismatch = 1;
        rc2 = run_cli("G7GFX.EXE exercise /hold:0");
        ok = ok && (rc2 == (int)G7GFX_EX_PROBE_PIXEL_MISMATCH) &&
             has_str(g_stdout_buf, "RESTORED=YES");

        sim_reset_vista_baseline();
        g_drift_during_hold = 1;
        rc3 = run_cli("G7GFX.EXE exercise /hold:500");
        ok = ok && (rc3 == (int)G7GFX_EX_HOLD_DRIFT) &&
             has_str(g_stdout_buf, "RESTORED=YES");

        sim_reset_vista_baseline();
        g_sim_cur_mode = make_mode(800u, 600u, 32u, 60u);
        g_sim_reg_mode = make_mode(800u, 600u, 32u, 60u);
        g_cds_reject_freq_gt0_restore = 1;
        rc4 = run_cli("G7GFX.EXE exercise /hold:0");
        ok = ok && (rc4 == 0) && has_str(g_stdout_buf, "RESTORED=YES");

        sim_reset_vista_baseline();
        g_cds_corrupt_registry_on_temp = 1;
        rc5 = run_cli("G7GFX.EXE exercise /hold:0");
        ok = ok && (rc5 == (int)G7GFX_EX_PERSIST_DETECTED) &&
             has_str(g_stdout_buf, "REGISTRY_UNCHANGED=NO");
        record("fault_injection_auto_revert_and_restore_retry", "FM-G07,FM-G08,FM-G09,FM-G11,FM-G13", ok);
    }

    /* 10. AGX acceleration separation & zero fake GPU identity (absent, denied, future GXP_CAP_GPU=1) */
    {
        int rc1, rc2, rc3, rc4, ok;
        /* Missing bridge must NOT block guest display status/exercise */
        sim_reset_vista_baseline();
        g_bridge_present = 0;
        g_bridge_open_err = ERROR_FILE_NOT_FOUND;
        rc1 = run_cli("G7GFX.EXE status");
        ok = (rc1 == 0) &&
             has_str(g_stdout_buf, "AGX_BRIDGE_STATE=NOT_FOUND") &&
             has_str(g_stdout_buf, "AGX_ACCEL_STATE=UNAVAILABLE") &&
             has_str(g_stdout_buf, "AGX_GPU_IDENTITY=NONE");

        /* Non-elevated ERROR_ACCESS_DENIED on bridge must NOT block display */
        sim_reset_vista_baseline();
        g_bridge_present = 0;
        g_bridge_open_err = ERROR_ACCESS_DENIED;
        rc2 = run_cli("G7GFX.EXE exercise /hold:0");
        ok = ok && (rc2 == 0) &&
             has_str(g_stdout_buf, "AGX_ACCEL_STATE=UNAVAILABLE") &&
             has_str(g_stdout_buf, "AGX_GPU_IDENTITY=NONE");

        /* Future bridge advertising GXP_CAP_GPU=1 STILL never fakes identity or claims accel */
        sim_reset_vista_baseline();
        g_bridge_info.capabilities |= GXP_CAP_GPU;
        rc3 = run_cli("G7GFX.EXE agx");
        ok = ok && (rc3 == 0) &&
             has_str(g_stdout_buf, "AGX_CAP_ADVERTISED=YES_UNVERIFIED") &&
             has_str(g_stdout_buf, "AGX_ACCEL_STATE=UNAVAILABLE") &&
             has_str(g_stdout_buf, "AGX_GPU_IDENTITY=NONE") &&
             has_str(g_stdout_buf, "AGX_FAKE_IDENTITY_BLOCKED=YES") &&
             check_privacy_invariants(g_stdout_buf);

        /* Strict acceleration gate always fails closed */
        rc4 = run_cli("G7GFX.EXE agx /require-accel");
        ok = ok && (rc4 == 1) &&
             has_str(g_stdout_buf, "REASON=AGX_ACCEL_UNAVAILABLE");
        record("agx_separation_and_zero_fake_gpu_identity", "FM-G14,FM-G15", ok);
    }

    /* 11. CLI validation & output write failure */
    {
        int rc1, rc2, rc3, rc4, rc5, ok;
        sim_reset_vista_baseline();
        rc1 = run_cli("G7GFX.EXE test 1728 1117 32 /dryrun /persist");
        rc2 = run_cli("G7GFX.EXE test 1728 1117 32 /timeout:99");
        rc3 = run_cli("G7GFX.EXE exercise /hold:99999");
        rc4 = run_cli("G7GFX.EXE unknowncmd");
        g_file_write_fail = 1;
        rc5 = run_cli("G7GFX.EXE status /out:C:\\PRIVATE\\FAIL.TXT");
        ok = (rc1 == 2) && (rc2 == 2) && (rc3 == 2) && (rc4 == 2) &&
             (rc5 == 2) && (g_file_open_handles == 0) &&
             (g_total_desktop_capture_violations == 0) &&
             (g_total_bridge_violations == 0);
        record("cli_validation_io_failure_and_zero_violations", "FM-G11,FM-G14,FM-G15", ok);
    }

    for (i = 0; i < g_result_count; i++) {
        if (!g_results[i].passed) {
            failed++;
        }
    }

    {
        FILE *fp = report_path ? fopen(report_path, "w") : NULL;
        FILE *out = fp ? fp : stdout;
        fprintf(out, "{\n");
        fprintf(out, "  \"project\": \"Glass7\",\n");
        fprintf(out, "  \"component\": \"drivers/graphics\",\n");
        fprintf(out, "  \"suite\": \"host-e2e-g7gfx\",\n");
        fprintf(out, "  \"target_os\": \"Vista SP2 / Win7 SP1 / Win8.1 x64 (simulated)\",\n");
        fprintf(out, "  \"total_scenarios\": %d,\n", g_result_count);
        fprintf(out, "  \"passed_scenarios\": %d,\n", g_result_count - failed);
        fprintf(out, "  \"failed_scenarios\": %d,\n", failed);
        fprintf(out, "  \"desktop_raw_capture_violations\": %d,\n", g_total_desktop_capture_violations);
        fprintf(out, "  \"bridge_readonly_contract_violations\": %d,\n", g_total_bridge_violations);
        fprintf(out, "  \"status\": \"%s\",\n", (failed == 0) ? "PASS" : "FAIL");
        fprintf(out, "  \"scenarios\": [\n");
        for (i = 0; i < g_result_count; i++) {
            fprintf(out, "    {\"name\": \"%s\", \"failure_modes\": \"%s\", \"status\": \"%s\"}%s\n",
                    g_results[i].name, g_results[i].fm_ids,
                    g_results[i].passed ? "PASS" : "FAIL",
                    (i + 1 < g_result_count) ? "," : "");
        }
        fprintf(out, "  ]\n");
        fprintf(out, "}\n");
        if (fp) {
            fclose(fp);
        }
    }

    printf("G7GFX host E2E: %d/%d scenarios PASSED (desktop_capture_violations=%d bridge_violations=%d)\n",
           g_result_count - failed, g_result_count,
           g_total_desktop_capture_violations, g_total_bridge_violations);
    return (failed == 0 && g_total_desktop_capture_violations == 0 && g_total_bridge_violations == 0) ? 0 : 1;
}
