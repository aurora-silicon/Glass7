/*
 * Glass7 BIOS WinPE guest-side boot probe (x64, subsystem 6.0, freestanding).
 *
 * 1. Queries true kernel version via ntdll!RtlGetVersion, native arch, and
 *    WinPE MiniNT presence (no identifiers queried or emitted).
 * 2. On verified WinPE, immediately emits fixed user-mode CPUID leaf
 *    0x4f473750u with subleaf ECX=dwBuildNumber (no other data) as a COM1-
 *    independent firmware marker.
 * 3. Opens \\.\COM1 (16550, 115200 8N1). In WinPE, ACPI\PNP0501 is not bound
 *    automatically by winpeshl or wpeinit because Class=Ports is skipped; if
 *    COM1 is not yet present, runs drvload.exe on %SystemRoot%\inf\msports.inf
 *    (with wpeinit.exe + drvload.exe fallback) while polling \\.\COM1.
 * 4. Renders a persistent visible status banner on screen, emits sanitized
 *    markers to COM1, flushes, and holds the console open so WinPE does not
 *    reboot.
 */
#define WINVER 0x0600
#define _WIN32_WINNT 0x0600
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cpuid.h>
#include <stddef.h>

#define G7PE_CPUID_LEAF 0x4f473750u

typedef LONG (WINAPI *PFN_RtlGetVersion)(OSVERSIONINFOEXW *);
typedef LONG (WINAPI *PFN_RegOpenKeyExA)(HKEY, LPCSTR, DWORD, REGSAM, PHKEY);
typedef LONG (WINAPI *PFN_RegCloseKey)(HKEY);
typedef BOOL (WINAPI *PFN_ShowWindow)(HWND, int);
typedef BOOL (WINAPI *PFN_SetForegroundWindow)(HWND);

static void zero_mem(void *dst, size_t n) {
    volatile unsigned char *p = (volatile unsigned char *)dst;
    while (n--) *p++ = 0;
}

void *memset(void *dst, int val, size_t n) {
    volatile unsigned char *p = (volatile unsigned char *)dst;
    while (n--) *p++ = (unsigned char)val;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    volatile unsigned char *d = (volatile unsigned char *)dst;
    const volatile unsigned char *s = (const volatile unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
} StrBuf;

static void sb_append(StrBuf *sb, const char *s) {
    while (*s && sb->len + 1 < sb->cap)
        sb->buf[sb->len++] = *s++;
    sb->buf[sb->len] = '\0';
}

static void sb_append_u32(StrBuf *sb, DWORD v) {
    char tmp[16];
    size_t n = 0;
    if (v == 0) {
        sb_append(sb, "0");
        return;
    }
    while (v && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n && sb->len + 1 < sb->cap)
        sb->buf[sb->len++] = tmp[--n];
    sb->buf[sb->len] = '\0';
}

static void sb_append_hex32(StrBuf *sb, DWORD v) {
    static const char digits[] = "0123456789ABCDEF";
    int shift;
    sb_append(sb, "0x");
    for (shift = 28; shift >= 0; shift -= 4) {
        if (sb->len + 1 < sb->cap)
            sb->buf[sb->len++] = digits[(v >> shift) & 0xF];
    }
    sb->buf[sb->len] = '\0';
}

static BOOL write_all(HANDLE h, const char *s) {
    DWORD total = 0;
    DWORD len = (DWORD)lstrlenA(s);
    if (h == NULL || h == INVALID_HANDLE_VALUE)
        return FALSE;
    while (total < len) {
        DWORD done = 0;
        if (!WriteFile(h, s + total, len - total, &done, NULL) || done == 0)
            return FALSE;
        total += done;
    }
    return TRUE;
}

static BOOL query_os_version(OSVERSIONINFOEXW *out) {
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    PFN_RtlGetVersion fn;
    zero_mem(out, sizeof(*out));
    out->dwOSVersionInfoSize = sizeof(*out);
    if (!ntdll)
        return FALSE;
    fn = (PFN_RtlGetVersion)(void *)GetProcAddress(ntdll, "RtlGetVersion");
    if (!fn)
        return FALSE;
    return fn(out) == 0;
}

static const char *query_arch(void) {
    SYSTEM_INFO si;
    zero_mem(&si, sizeof(si));
    GetNativeSystemInfo(&si);
    if (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64)
        return "x64";
    if (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL)
        return "x86";
    return "unknown";
}

static BOOL check_winpe(void) {
    HMODULE advapi = LoadLibraryA("advapi32.dll");
    PFN_RegOpenKeyExA pOpen;
    PFN_RegCloseKey pClose;
    HKEY hk = NULL;
    if (!advapi)
        return FALSE;
    pOpen = (PFN_RegOpenKeyExA)(void *)GetProcAddress(advapi, "RegOpenKeyExA");
    pClose = (PFN_RegCloseKey)(void *)GetProcAddress(advapi, "RegCloseKey");
    if (!pOpen || !pClose)
        return FALSE;
    if (pOpen(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Control\\MiniNT",
              0, KEY_READ, &hk) == ERROR_SUCCESS) {
        pClose(hk);
        return TRUE;
    }
    return FALSE;
}

static void emit_winpe_cpuid_marker(DWORD build_number) {
    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    __cpuid_count(G7PE_CPUID_LEAF, (unsigned int)build_number, eax, ebx, ecx, edx);
    (void)eax;
    (void)ebx;
    (void)ecx;
    (void)edx;
}

static void show_console_window(void) {
    HWND hwnd = GetConsoleWindow();
    HMODULE user32;
    PFN_ShowWindow pShow;
    PFN_SetForegroundWindow pFg;
    if (!hwnd)
        return;
    user32 = LoadLibraryA("user32.dll");
    if (!user32)
        return;
    pShow = (PFN_ShowWindow)(void *)GetProcAddress(user32, "ShowWindow");
    pFg = (PFN_SetForegroundWindow)(void *)GetProcAddress(user32, "SetForegroundWindow");
    if (pShow)
        pShow(hwnd, SW_SHOWNORMAL);
    if (pFg)
        pFg(hwnd);
}

static HANDLE try_open_and_config_com1(DWORD *last_err) {
    HANDLE h = CreateFileA("\\\\.\\COM1", GENERIC_WRITE, 0, NULL,
                           OPEN_EXISTING, 0, NULL);
    DCB dcb;
    COMMTIMEOUTS to;
    DWORD err;
    if (h == INVALID_HANDLE_VALUE) {
        *last_err = GetLastError();
        return INVALID_HANDLE_VALUE;
    }
    zero_mem(&dcb, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);
    GetCommState(h, &dcb);
    dcb.BaudRate = CBR_115200;
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fTXContinueOnXoff = TRUE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fErrorChar = FALSE;
    dcb.fNull = FALSE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    dcb.fAbortOnError = FALSE;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    if (!SetCommState(h, &dcb)) {
        err = GetLastError();
        CloseHandle(h);
        *last_err = err;
        return INVALID_HANDLE_VALUE;
    }
    zero_mem(&to, sizeof(to));
    to.ReadIntervalTimeout = MAXDWORD;
    to.WriteTotalTimeoutMultiplier = 50;
    to.WriteTotalTimeoutConstant = 5000;
    if (!SetCommTimeouts(h, &to)) {
        err = GetLastError();
        CloseHandle(h);
        *last_err = err;
        return INVALID_HANDLE_VALUE;
    }
    *last_err = 0;
    return h;
}

static HANDLE spawn_hidden(const char *app, char *cmdline) {
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    zero_mem(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    zero_mem(&pi, sizeof(pi));
    if (!CreateProcessA(app, cmdline, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                        NULL, NULL, &si, &pi)) {
        return NULL;
    }
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

static HANDLE run_and_poll_com1(const char *app, char *cmdline,
                                DWORD max_ticks, DWORD post_exit_limit,
                                DWORD *last_err, DWORD *exit_code_out) {
    HANDLE hProc = spawn_hidden(app, cmdline);
    HANDLE hCom;
    DWORD tick;
    DWORD post_ticks = 0;
    BOOL done = (hProc == NULL);

    if (exit_code_out)
        *exit_code_out = (hProc == NULL) ? GetLastError() : STILL_ACTIVE;

    for (tick = 0; tick < max_ticks; ++tick) {
        Sleep(500);
        hCom = try_open_and_config_com1(last_err);
        if (hCom != INVALID_HANDLE_VALUE) {
            if (hProc != NULL) {
                if (exit_code_out)
                    GetExitCodeProcess(hProc, exit_code_out);
                CloseHandle(hProc);
            }
            return hCom;
        }
        if (hProc != NULL && !done && WaitForSingleObject(hProc, 0) == WAIT_OBJECT_0) {
            done = TRUE;
            if (exit_code_out)
                GetExitCodeProcess(hProc, exit_code_out);
        }
        if (done && ++post_ticks >= post_exit_limit)
            break;
    }
    if (hProc != NULL) {
        if (exit_code_out)
            GetExitCodeProcess(hProc, exit_code_out);
        CloseHandle(hProc);
    }
    return INVALID_HANDLE_VALUE;
}

static void build_win_path(char *out, size_t cap, const char *windir,
                           const char *suffix) {
    StrBuf sb;
    size_t n = (size_t)lstrlenA(windir);
    sb.buf = out;
    sb.cap = cap;
    sb.len = 0;
    sb_append(&sb, windir);
    if (n > 0 && windir[n - 1] != '\\')
        sb_append(&sb, "\\");
    sb_append(&sb, suffix);
}

static BOOL find_driverstore_msports_inf(char *out, size_t cap, const char *windir) {
    char pattern[MAX_PATH + 64];
    WIN32_FIND_DATAA fd;
    HANDLE hf;
    StrBuf sb;

    build_win_path(pattern, sizeof(pattern), windir,
                   "System32\\DriverStore\\FileRepository\\msports.inf_*");
    zero_mem(&fd, sizeof(fd));
    hf = FindFirstFileA(pattern, &fd);
    if (hf == INVALID_HANDLE_VALUE)
        return FALSE;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            build_win_path(out, cap, windir,
                           "System32\\DriverStore\\FileRepository\\");
            sb.buf = out;
            sb.cap = cap;
            sb.len = (size_t)lstrlenA(out);
            sb_append(&sb, fd.cFileName);
            sb_append(&sb, "\\msports.inf");
            if (GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES) {
                FindClose(hf);
                return TRUE;
            }
        }
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
    return FALSE;
}

static HANDLE acquire_com1(DWORD *last_err, DWORD *drv_rc_out, const char **method_out) {
    char windir[MAX_PATH];
    char drvload_exe[MAX_PATH + 32];
    char msports_inf[MAX_PATH + 128];
    char wpeinit_exe[MAX_PATH + 32];
    char cmdline[MAX_PATH * 2 + 160];
    StrBuf sb;
    HANDLE h;
    UINT wn;
    BOOL from_store;

    *drv_rc_out = 0;
    *method_out = "prebound";
    h = try_open_and_config_com1(last_err);
    if (h != INVALID_HANDLE_VALUE)
        return h;

    wn = GetWindowsDirectoryA(windir, MAX_PATH);
    if (wn == 0 || wn >= MAX_PATH) {
        *method_out = "none";
        return INVALID_HANDLE_VALUE;
    }
    build_win_path(drvload_exe, sizeof(drvload_exe), windir, "System32\\drvload.exe");
    build_win_path(wpeinit_exe, sizeof(wpeinit_exe), windir, "System32\\wpeinit.exe");
    from_store = find_driverstore_msports_inf(msports_inf, sizeof(msports_inf), windir);
    if (!from_store)
        build_win_path(msports_inf, sizeof(msports_inf), windir, "inf\\msports.inf");

    /*
     * 1. Bind ACPI\PNP0501 directly via drvload.exe on the DriverStore
     *    msports.inf package (which sits alongside serial.sys/serenum.sys).
     */
    sb.buf = cmdline;
    sb.cap = sizeof(cmdline);
    sb.len = 0;
    sb_append(&sb, drvload_exe);
    sb_append(&sb, " ");
    sb_append(&sb, msports_inf);
    h = run_and_poll_com1(drvload_exe, cmdline, 120, 6, last_err, drv_rc_out);
    if (h != INVALID_HANDLE_VALUE) {
        *method_out = from_store ? "drvload-store" : "drvload-inf";
        return h;
    }

    /*
     * 2. Fallback: run wpeinit.exe (in case bus enumeration was incomplete),
     *    then invoke drvload.exe on msports.inf again.
     */
    sb.buf = cmdline;
    sb.cap = sizeof(cmdline);
    sb.len = 0;
    sb_append(&sb, wpeinit_exe);
    h = run_and_poll_com1(wpeinit_exe, cmdline, 180, 4, last_err, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        *method_out = "wpeinit";
        return h;
    }

    sb.buf = cmdline;
    sb.cap = sizeof(cmdline);
    sb.len = 0;
    sb_append(&sb, drvload_exe);
    sb_append(&sb, " ");
    sb_append(&sb, msports_inf);
    h = run_and_poll_com1(drvload_exe, cmdline, 120, 6, last_err, drv_rc_out);
    if (h != INVALID_HANDLE_VALUE) {
        *method_out = "wpeinit+drvload";
        return h;
    }

    *method_out = from_store ? "store+wpeinit-absent" : "inf+wpeinit-absent";
    return INVALID_HANDLE_VALUE;
}

void entry(void) {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE hCom;
    OSVERSIONINFOEXW vi;
    BOOL ver_ok;
    BOOL is_winpe;
    BOOL cpuid_ok = FALSE;
    BOOL com_ok = FALSE;
    BOOL screen_ok = FALSE;
    DWORD com_err = 0;
    DWORD drv_rc = 0;
    const char *arch;
    const char *env_str;
    const char *com_method = "none";
    char os_line[160];
    char hdr[512];
    char tail[512];
    StrBuf sb;

    SetConsoleTitleA("Glass7 BIOS WinPE Boot Probe");
    show_console_window();

    if (hOut != NULL && hOut != INVALID_HANDLE_VALUE) {
        SetConsoleTextAttribute(hOut, FOREGROUND_RED | FOREGROUND_GREEN |
                                      FOREGROUND_BLUE | FOREGROUND_INTENSITY);
    }

    ver_ok = query_os_version(&vi);
    arch = query_arch();
    is_winpe = check_winpe();
    env_str = is_winpe ? "winpe" : "windows";

    /*
     * Emit fixed user-mode CPUID fallback marker immediately after version
     * query on verified WinPE only, independent of drvload/wpeinit/COM1.
     */
    if (ver_ok && is_winpe) {
        emit_winpe_cpuid_marker(vi.dwBuildNumber);
        cpuid_ok = TRUE;
    }

    /* Show initial visible banner immediately while COM1 binding runs. */
    sb.buf = hdr;
    sb.cap = sizeof(hdr);
    sb.len = 0;
    sb_append(&sb, "\r\n");
    sb_append(&sb, "============================================================\r\n");
    sb_append(&sb, "  Glass7 BIOS WinPE Boot Probe\r\n");
    sb_append(&sb, "============================================================\r\n");
    sb_append(&sb, "\r\n");
    sb_append(&sb, "  OS Version  : ");
    if (ver_ok) {
        sb_append(&sb, "NT ");
        sb_append_u32(&sb, vi.dwMajorVersion);
        sb_append(&sb, ".");
        sb_append_u32(&sb, vi.dwMinorVersion);
        sb_append(&sb, ".");
        sb_append_u32(&sb, vi.dwBuildNumber);
        sb_append(&sb, " (SP ");
        sb_append_u32(&sb, vi.wServicePackMajor);
        sb_append(&sb, ".");
        sb_append_u32(&sb, vi.wServicePackMinor);
        sb_append(&sb, ")");
    } else {
        sb_append(&sb, "UNKNOWN");
    }
    sb_append(&sb, "\r\n");
    sb_append(&sb, "  Arch        : ");
    sb_append(&sb, arch);
    sb_append(&sb, "\r\n");
    sb_append(&sb, "  Environment : ");
    sb_append(&sb, is_winpe ? "WinPE (RAMDISK)" : "Windows");
    sb_append(&sb, "\r\n");
    sb_append(&sb, "  CPUID Mark  : ");
    sb_append(&sb, cpuid_ok ? "OK (leaf 0x4F473750)" : "SKIPPED");
    sb_append(&sb, "\r\n");
    screen_ok = write_all(hOut, hdr);

    hCom = acquire_com1(&com_err, &drv_rc, &com_method);
    com_ok = (hCom != INVALID_HANDLE_VALUE);

    /* Build sanitized OS marker line (no identifiers). */
    sb.buf = os_line;
    sb.cap = sizeof(os_line);
    sb.len = 0;
    sb_append(&sb, "[G7PE] os=NT ");
    if (ver_ok) {
        sb_append_u32(&sb, vi.dwMajorVersion);
        sb_append(&sb, ".");
        sb_append_u32(&sb, vi.dwMinorVersion);
        sb_append(&sb, ".");
        sb_append_u32(&sb, vi.dwBuildNumber);
        sb_append(&sb, " sp=");
        sb_append_u32(&sb, vi.wServicePackMajor);
        sb_append(&sb, ".");
        sb_append_u32(&sb, vi.wServicePackMinor);
    } else {
        sb_append(&sb, "unknown sp=unknown");
    }
    sb_append(&sb, " arch=");
    sb_append(&sb, arch);
    sb_append(&sb, " env=");
    sb_append(&sb, env_str);
    sb_append(&sb, "\r\n");

    /* Complete visible console status BEFORE emitting final COM1 PASS. */
    sb.buf = tail;
    sb.cap = sizeof(tail);
    sb.len = 0;
    sb_append(&sb, "  COM1 Bind   : ");
    sb_append(&sb, com_method);
    sb_append(&sb, "\r\n");
    sb_append(&sb, "  Serial COM1 : ");
    if (com_ok) {
        sb_append(&sb, "OK (115200 8N1)");
    } else {
        sb_append(&sb, "ABSENT (err=");
        sb_append_hex32(&sb, com_err);
        sb_append(&sb, ", drv=");
        sb_append_hex32(&sb, drv_rc);
        sb_append(&sb, ")");
    }
    sb_append(&sb, "\r\n");
    sb_append(&sb, "  Result      : ");
    sb_append(&sb, (ver_ok && is_winpe && cpuid_ok && com_ok) ? "PASS" : "FAIL");
    sb_append(&sb, "\r\n\r\n");
    sb_append(&sb, "  Sanitized boot check complete. Console held open.\r\n");
    sb_append(&sb, "============================================================\r\n");

    if (!write_all(hOut, tail))
        screen_ok = FALSE;
    if (hOut != NULL && hOut != INVALID_HANDLE_VALUE) {
        BOOL ok = ver_ok && is_winpe && cpuid_ok && com_ok && screen_ok;
        SetConsoleTextAttribute(
            hOut,
            ok ? (FOREGROUND_GREEN | FOREGROUND_INTENSITY)
               : (FOREGROUND_RED | FOREGROUND_INTENSITY));
        if (!write_all(hOut, ok ? "\r\n  [G7PE] STATUS: PASS\r\n"
                                : "\r\n  [G7PE] STATUS: FAIL\r\n")) {
            screen_ok = FALSE;
        }
        SetConsoleTextAttribute(hOut, FOREGROUND_RED | FOREGROUND_GREEN |
                                      FOREGROUND_BLUE);
    }
    show_console_window();

    if (com_ok) {
        BOOL tx_ok = TRUE;
        tx_ok = tx_ok && write_all(hCom, "[G7PE] start\r\n");
        tx_ok = tx_ok && write_all(hCom, os_line);
        tx_ok = tx_ok && write_all(hCom, cpuid_ok ? "[G7PE] cpuid=ok\r\n"
                                                  : "[G7PE] cpuid=fail\r\n");
        tx_ok = tx_ok && write_all(hCom, "[G7PE] com1=ok\r\n");
        tx_ok = tx_ok && write_all(hCom, screen_ok ? "[G7PE] screen=ok\r\n"
                                                   : "[G7PE] screen=fail\r\n");
        tx_ok = tx_ok && write_all(hCom, (ver_ok && is_winpe && cpuid_ok && screen_ok)
                                             ? "[G7PE] status=PASS\r\n"
                                             : "[G7PE] status=FAIL\r\n");
        (void)tx_ok;
        FlushFileBuffers(hCom);
        CloseHandle(hCom);
    }

    /* Keep console visible indefinitely so WinPE does not reboot. */
    for (;;)
        Sleep(60000);
}
