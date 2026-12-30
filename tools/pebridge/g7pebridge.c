/* SPDX-License-Identifier: MIT
 * Glass7 NT 6 x64 WinPE Bridge Test Launcher (freestanding x64).
 *
 * Designed for disposable offline WinPE BIOS boot media whose BCD has
 * standard supported Windows Test Signing enabled via bcdedit.
 *
 * Execution order (safe when COM1 is absent and safe under J516c guard7.py):
 *   1. Verify NT 6.x x64 WinPE, inspect live kernel boot options
 *      (HKLM\SYSTEM\CurrentControlSet\Control\SystemStartOptions -> sanitized
 *      boolean flags for TESTSIGNING / MININT / NOINTEGRITYCHECKS), and query
 *      NtQuerySystemInformation(SystemCodeIntegrityInformation=0x67).
 *   2. If \\.\COM1 is not yet bound, start drvload.exe on the DriverStore
 *      msports.inf package asynchronously in the background (in WinPE,
 *      ACPI\PNP0501 is skipped by winpeshl/wpeinit because Class=Ports is
 *      omitted) WITHOUT blocking bridge execution.
 *   3. Verify X:\G7LAB\cert\glass7-testsign.cer SHA-1 against
 *      X:\G7LAB\cert\thumbprints.txt and install into LocalMachine\Root and
 *      LocalMachine\TrustedPublisher via crypt32.dll.
 *   4. Invoke X:\G7LAB\G7CTL.EXE start with working directory X:\G7LAB,
 *      capturing sanitized fixed-token diagnostics.
 *   5. If G7CTL.EXE start succeeded, invoke X:\G7LAB\G7SMC.EXE /probe.
 *   6. Invoke X:\G7LAB\G7REPORT.EXE unconditionally (even if COM1 is absent,
 *      because G7REPORT emits CPUID firmware markers 0x4f473753 / 0x4f473754).
 *   7. If COM1 was not open before G7REPORT, wait briefly (bounded) for
 *      background drvload.exe (with one bounded wpeinit+drvload fallback if
 *      needed) to bind COM1; if COM1 appears, flush sanitized [G7PEB]
 *      diagnostics and run G7REPORT.EXE once more so [G7LAB] lines also land
 *      on COM1.
 *   8. Emit fixed user-mode CPUID leaf 0x4f473750 subleaf dwBuildNumber
 *      STRICTLY AFTER G7CTL + G7SMC + G7REPORT complete.
 *   9. If G7CTL.EXE start succeeded, invoke X:\G7LAB\G7CTL.EXE stop.
 *  10. Render persistent sanitized status banner on screen, flush final COM1
 *      lines if COM1 is available, and hold console open (no WinPE reboot).
 */
#define WINVER 0x0600
#define _WIN32_WINNT 0x0600
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
#include <cpuid.h>
#include <stddef.h>

#define G7PE_CPUID_LEAF                  0x4f473750u
#define SYS_CODEINTEGRITY_INFO_CLASS     0x67u
#define CI_OPT_ENABLED                   0x00000001u
#define CI_OPT_TESTSIGN                  0x00000002u

#define CTL_TIMEOUT_MS                   30000u
#define SMC_TIMEOUT_MS                   25000u
#define REPORT_TIMEOUT_MS                45000u
#define DRVLOAD_MAX_TICKS                60u   /* 30s max @ 500ms */
#define DRVLOAD_GRACE_TICKS              6u    /* 3s after drvload exits */

typedef struct {
    ULONG Length;
    ULONG CodeIntegrityOptions;
} G7_SYSTEM_CODEINTEGRITY_INFO;

typedef LONG (WINAPI *PFN_RtlGetVersion)(OSVERSIONINFOEXW *);
typedef LONG (WINAPI *PFN_NtQuerySystemInformation)(ULONG, PVOID, ULONG, PULONG);
typedef LONG (WINAPI *PFN_RegOpenKeyExA)(HKEY, LPCSTR, DWORD, REGSAM, PHKEY);
typedef LONG (WINAPI *PFN_RegQueryValueExA)(HKEY, LPCSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
typedef LONG (WINAPI *PFN_RegCloseKey)(HKEY);
typedef BOOL (WINAPI *PFN_ShowWindow)(HWND, int);
typedef BOOL (WINAPI *PFN_SetForegroundWindow)(HWND);

typedef PCCERT_CONTEXT (WINAPI *PFN_CertCreateCertificateContext)(
    DWORD, const BYTE *, DWORD);
typedef BOOL (WINAPI *PFN_CertGetCertificateContextProperty)(
    PCCERT_CONTEXT, DWORD, void *, DWORD *);
typedef LONG (WINAPI *PFN_CertVerifyTimeValidity)(LPFILETIME, PCERT_INFO);
typedef HCERTSTORE (WINAPI *PFN_CertOpenStore)(
    LPCSTR, DWORD, HCRYPTPROV_LEGACY, DWORD, const void *);
typedef BOOL (WINAPI *PFN_CertAddCertificateContextToStore)(
    HCERTSTORE, PCCERT_CONTEXT, DWORD, PCCERT_CONTEXT *);
typedef BOOL (WINAPI *PFN_CertCloseStore)(HCERTSTORE, DWORD);
typedef BOOL (WINAPI *PFN_CertFreeCertificateContext)(PCCERT_CONTEXT);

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

static void sb_init(StrBuf *sb, char *buf, size_t cap) {
    sb->buf = buf;
    sb->cap = cap;
    sb->len = 0;
    if (cap > 0)
        buf[0] = '\0';
}

static void sb_append(StrBuf *sb, const char *s) {
    while (*s && sb->len + 1 < sb->cap)
        sb->buf[sb->len++] = *s++;
    if (sb->cap > 0)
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
    if (sb->cap > 0)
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
    if (sb->cap > 0)
        sb->buf[sb->len] = '\0';
}

static char upper_ascii(char c) {
    if (c >= 'a' && c <= 'z')
        return (char)(c - 'a' + 'A');
    return c;
}

static BOOL str_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (upper_ascii(*a) != upper_ascii(*b))
            return FALSE;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static BOOL starts_with(const char *s, const char *prefix) {
    while (*prefix) {
        if (*s != *prefix)
            return FALSE;
        ++s;
        ++prefix;
    }
    return TRUE;
}

static const char *find_substr(const char *hay, const char *needle) {
    size_t nlen = (size_t)lstrlenA(needle);
    if (nlen == 0)
        return hay;
    for (; *hay; ++hay) {
        size_t i = 0;
        while (i < nlen && hay[i] == needle[i])
            ++i;
        if (i == nlen)
            return hay;
    }
    return NULL;
}

static BOOL is_opt_delim(char c) {
    return c == '\0' || c == ' ' || c == '\t' || c == '/' || c == '\r' || c == '\n';
}

static BOOL contains_token_ci(const char *hay, const char *tok) {
    size_t tlen = (size_t)lstrlenA(tok);
    const char *p = hay;
    if (tlen == 0)
        return FALSE;
    while (*p) {
        size_t i = 0;
        BOOL left_ok = (p == hay) || is_opt_delim(p[-1]);
        if (left_ok) {
            while (i < tlen && p[i] && upper_ascii(p[i]) == upper_ascii(tok[i]))
                ++i;
            if (i == tlen && is_opt_delim(p[i]))
                return TRUE;
        }
        ++p;
    }
    return FALSE;
}

static BOOL parse_u32(const char *s, DWORD *out) {
    DWORD val = 0;
    BOOL any = FALSE;
    while (*s >= '0' && *s <= '9') {
        any = TRUE;
        val = val * 10u + (DWORD)(*s - '0');
        ++s;
    }
    if (!any)
        return FALSE;
    *out = val;
    return TRUE;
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

static BOOL query_code_integrity(DWORD *opts_out, DWORD *ntstatus_out) {
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    PFN_NtQuerySystemInformation fn;
    G7_SYSTEM_CODEINTEGRITY_INFO info;
    ULONG ret_len = 0;
    LONG st;
    *opts_out = 0;
    *ntstatus_out = 0xFFFFFFFFu;
    if (!ntdll)
        return FALSE;
    fn = (PFN_NtQuerySystemInformation)(void *)GetProcAddress(
        ntdll, "NtQuerySystemInformation");
    if (!fn)
        return FALSE;
    zero_mem(&info, sizeof(info));
    info.Length = (ULONG)sizeof(info);
    st = fn(SYS_CODEINTEGRITY_INFO_CLASS, &info, (ULONG)sizeof(info), &ret_len);
    *ntstatus_out = (DWORD)st;
    if (st == 0) {
        *opts_out = info.CodeIntegrityOptions;
        return TRUE;
    }
    return FALSE;
}

typedef struct {
    BOOL queried;
    BOOL testsigning;
    BOOL minint;
    BOOL nointegrity;
} BootOpts;

static void query_boot_options(BootOpts *out) {
    HMODULE advapi = LoadLibraryA("advapi32.dll");
    PFN_RegOpenKeyExA pOpen;
    PFN_RegQueryValueExA pQuery;
    PFN_RegCloseKey pClose;
    HKEY hk = NULL;
    char raw[1024];
    DWORD type = 0, cb = sizeof(raw) - 1;

    zero_mem(out, sizeof(*out));
    if (!advapi)
        return;
    pOpen = (PFN_RegOpenKeyExA)(void *)GetProcAddress(advapi, "RegOpenKeyExA");
    pQuery = (PFN_RegQueryValueExA)(void *)GetProcAddress(advapi, "RegQueryValueExA");
    pClose = (PFN_RegCloseKey)(void *)GetProcAddress(advapi, "RegCloseKey");
    if (!pOpen || !pQuery || !pClose)
        return;
    if (pOpen(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Control",
              0, KEY_READ, &hk) != ERROR_SUCCESS)
        return;
    zero_mem(raw, sizeof(raw));
    if (pQuery(hk, "SystemStartOptions", NULL, &type, (LPBYTE)raw, &cb) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        raw[sizeof(raw) - 1] = '\0';
        out->queried = TRUE;
        out->testsigning = contains_token_ci(raw, "TESTSIGNING");
        out->minint = contains_token_ci(raw, "MININT");
        out->nointegrity = contains_token_ci(raw, "DISABLE_INTEGRITY_CHECKS") ||
                           contains_token_ci(raw, "NOINTEGRITYCHECKS");
    }
    pClose(hk);
    /* Clear raw registry string from stack before returning. */
    zero_mem(raw, sizeof(raw));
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

static void build_win_path(char *out, size_t cap, const char *windir,
                           const char *suffix) {
    StrBuf sb;
    size_t n = (size_t)lstrlenA(windir);
    sb_init(&sb, out, cap);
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

static HANDLE start_drvload_msports_async(const char *windir, BOOL *from_store_out) {
    char drvload_exe[MAX_PATH + 32];
    char msports_inf[MAX_PATH + 128];
    char cmdline[MAX_PATH * 2 + 160];
    StrBuf sb;
    BOOL from_store;

    build_win_path(drvload_exe, sizeof(drvload_exe), windir, "System32\\drvload.exe");
    from_store = find_driverstore_msports_inf(msports_inf, sizeof(msports_inf), windir);
    if (!from_store)
        build_win_path(msports_inf, sizeof(msports_inf), windir, "inf\\msports.inf");
    *from_store_out = from_store;

    sb_init(&sb, cmdline, sizeof(cmdline));
    sb_append(&sb, drvload_exe);
    sb_append(&sb, " ");
    sb_append(&sb, msports_inf);
    return spawn_hidden(drvload_exe, cmdline);
}

static HANDLE poll_proc_for_com1(HANDLE hProc, DWORD max_ticks, DWORD grace_ticks,
                                 DWORD *last_err, DWORD *proc_rc_out) {
    HANDLE hCom;
    DWORD tick;
    DWORD post_exit = 0;
    BOOL done = (hProc == NULL);

    if (proc_rc_out)
        *proc_rc_out = (hProc == NULL) ? 0xFFFFFFFFu : STILL_ACTIVE;

    for (tick = 0; tick < max_ticks; ++tick) {
        hCom = try_open_and_config_com1(last_err);
        if (hCom != INVALID_HANDLE_VALUE) {
            if (hProc != NULL && proc_rc_out)
                GetExitCodeProcess(hProc, proc_rc_out);
            return hCom;
        }
        if (hProc != NULL && !done &&
            WaitForSingleObject(hProc, 0) == WAIT_OBJECT_0) {
            done = TRUE;
            if (proc_rc_out)
                GetExitCodeProcess(hProc, proc_rc_out);
        }
        if (done && ++post_exit >= grace_ticks)
            break;
        Sleep(500);
    }
    if (hProc != NULL && proc_rc_out)
        GetExitCodeProcess(hProc, proc_rc_out);
    return INVALID_HANDLE_VALUE;
}

static BOOL read_entire_file(const char *path, BYTE *buf, DWORD cap, DWORD *out_len) {
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, 0, NULL);
    DWORD total = 0;
    *out_len = 0;
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    while (total < cap) {
        DWORD got = 0;
        if (!ReadFile(h, buf + total, cap - total, &got, NULL)) {
            CloseHandle(h);
            return FALSE;
        }
        if (got == 0)
            break;
        total += got;
    }
    CloseHandle(h);
    *out_len = total;
    return total > 0 && total < cap;
}

typedef struct {
    BOOL ok;
    BOOL sha1_match;
    BOOL root_ok;
    BOOL pub_ok;
    const char *stage;
    const char *time_status;
    DWORD win32_err;
} CertResult;

static BOOL parse_expected_sha1(const char *thumb_path, char out_hex[41]) {
    static BYTE raw[2048];
    DWORD len = 0;
    const char *p;
    size_t j = 0;
    if (!read_entire_file(thumb_path, raw, sizeof(raw) - 1, &len))
        return FALSE;
    raw[len] = '\0';
    p = (const char *)raw;
    while (*p) {
        const char *line = p;
        while (*p && *p != '\r' && *p != '\n')
            ++p;
        if (starts_with(line, "CERT_SHA1=")) {
            const char *v = line + 10;
            j = 0;
            while (v < p && j < 40) {
                char c = upper_ascii(*v++);
                if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))
                    out_hex[j++] = c;
            }
            if (j == 40) {
                out_hex[40] = '\0';
                return TRUE;
            }
        }
        while (*p == '\r' || *p == '\n')
            ++p;
    }
    return FALSE;
}

static void install_test_cert(const char *g7lab_dir, CertResult *res) {
    static BYTE cer_buf[16384];
    char cer_path[MAX_PATH];
    char thumb_path[MAX_PATH];
    char expected_sha1[41];
    char actual_sha1[41];
    BYTE sha1_bin[20];
    DWORD cer_len = 0, sha1_len = sizeof(sha1_bin);
    HMODULE hCrypt;
    PFN_CertCreateCertificateContext pCreate;
    PFN_CertGetCertificateContextProperty pGetProp;
    PFN_CertVerifyTimeValidity pVerifyTime;
    PFN_CertOpenStore pOpenStore;
    PFN_CertAddCertificateContextToStore pAddCert;
    PFN_CertCloseStore pCloseStore;
    PFN_CertFreeCertificateContext pFreeCert;
    PCCERT_CONTEXT ctx = NULL;
    HCERTSTORE hRoot = NULL, hPub = NULL;
    LONG tv;
    StrBuf sb;
    static const char hex[] = "0123456789ABCDEF";
    DWORD i;

    zero_mem(res, sizeof(*res));
    res->stage = "init";
    res->time_status = "unknown";

    sb_init(&sb, thumb_path, sizeof(thumb_path));
    sb_append(&sb, g7lab_dir);
    sb_append(&sb, "\\cert\\thumbprints.txt");
    if (!parse_expected_sha1(thumb_path, expected_sha1)) {
        res->stage = "thumbprints_missing";
        res->win32_err = GetLastError();
        return;
    }

    sb_init(&sb, cer_path, sizeof(cer_path));
    sb_append(&sb, g7lab_dir);
    sb_append(&sb, "\\cert\\glass7-testsign.cer");
    if (!read_entire_file(cer_path, cer_buf, sizeof(cer_buf) - 1, &cer_len)) {
        res->stage = "cer_missing";
        res->win32_err = GetLastError();
        return;
    }

    hCrypt = LoadLibraryA("crypt32.dll");
    if (!hCrypt) {
        res->stage = "crypt32_missing";
        res->win32_err = GetLastError();
        return;
    }
    pCreate = (PFN_CertCreateCertificateContext)(void *)GetProcAddress(
        hCrypt, "CertCreateCertificateContext");
    pGetProp = (PFN_CertGetCertificateContextProperty)(void *)GetProcAddress(
        hCrypt, "CertGetCertificateContextProperty");
    pVerifyTime = (PFN_CertVerifyTimeValidity)(void *)GetProcAddress(
        hCrypt, "CertVerifyTimeValidity");
    pOpenStore = (PFN_CertOpenStore)(void *)GetProcAddress(
        hCrypt, "CertOpenStore");
    pAddCert = (PFN_CertAddCertificateContextToStore)(void *)GetProcAddress(
        hCrypt, "CertAddCertificateContextToStore");
    pCloseStore = (PFN_CertCloseStore)(void *)GetProcAddress(
        hCrypt, "CertCloseStore");
    pFreeCert = (PFN_CertFreeCertificateContext)(void *)GetProcAddress(
        hCrypt, "CertFreeCertificateContext");
    if (!pCreate || !pGetProp || !pVerifyTime || !pOpenStore || !pAddCert ||
        !pCloseStore || !pFreeCert) {
        res->stage = "crypt32_exports_missing";
        res->win32_err = GetLastError();
        return;
    }

    ctx = pCreate(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, cer_buf, cer_len);
    if (!ctx) {
        res->stage = "cert_parse_failed";
        res->win32_err = GetLastError();
        return;
    }

    if (!pGetProp(ctx, CERT_SHA1_HASH_PROP_ID, sha1_bin, &sha1_len) ||
        sha1_len != 20u) {
        res->stage = "cert_sha1_failed";
        res->win32_err = GetLastError();
        pFreeCert(ctx);
        return;
    }
    for (i = 0; i < 20u; ++i) {
        actual_sha1[i * 2] = hex[(sha1_bin[i] >> 4) & 0xF];
        actual_sha1[i * 2 + 1] = hex[sha1_bin[i] & 0xF];
    }
    actual_sha1[40] = '\0';
    if (!str_eq_ci(actual_sha1, expected_sha1)) {
        res->stage = "cert_sha1_mismatch";
        pFreeCert(ctx);
        return;
    }
    res->sha1_match = TRUE;

    tv = pVerifyTime(NULL, ctx->pCertInfo);
    if (tv == 0)
        res->time_status = "ok";
    else if (tv < 0)
        res->time_status = "before";
    else
        res->time_status = "after";

    hRoot = pOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
                       CERT_SYSTEM_STORE_LOCAL_MACHINE, L"Root");
    if (!hRoot) {
        res->stage = "open_root_failed";
        res->win32_err = GetLastError();
        pFreeCert(ctx);
        return;
    }
    if (!pAddCert(hRoot, ctx, CERT_STORE_ADD_REPLACE_EXISTING, NULL)) {
        res->stage = "add_root_failed";
        res->win32_err = GetLastError();
        pCloseStore(hRoot, 0);
        pFreeCert(ctx);
        return;
    }
    pCloseStore(hRoot, 0);
    res->root_ok = TRUE;

    hPub = pOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
                      CERT_SYSTEM_STORE_LOCAL_MACHINE, L"TrustedPublisher");
    if (!hPub) {
        res->stage = "open_pub_failed";
        res->win32_err = GetLastError();
        pFreeCert(ctx);
        return;
    }
    if (!pAddCert(hPub, ctx, CERT_STORE_ADD_REPLACE_EXISTING, NULL)) {
        res->stage = "add_pub_failed";
        res->win32_err = GetLastError();
        pCloseStore(hPub, 0);
        pFreeCert(ctx);
        return;
    }
    pCloseStore(hPub, 0);
    res->pub_ok = TRUE;
    pFreeCert(ctx);

    res->ok = TRUE;
    res->stage = "ok";
}

typedef struct {
    BOOL launched;
    BOOL timed_out;
    DWORD exit_code;
    DWORD launch_err;
} ChildResult;

static void run_child_bounded(const char *app_path,
                              const char *cmd_line_ro,
                              const char *work_dir,
                              DWORD timeout_ms,
                              char *capture_buf,
                              DWORD capture_cap,
                              DWORD *capture_len,
                              ChildResult *out) {
    SECURITY_ATTRIBUTES sa;
    HANDLE hRead = NULL, hWrite = NULL;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    char cmd_mut[MAX_PATH + 64];
    StrBuf sb;
    DWORD elapsed = 0;

    zero_mem(out, sizeof(*out));
    if (capture_len)
        *capture_len = 0;
    if (capture_buf && capture_cap > 0)
        capture_buf[0] = '\0';

    sb_init(&sb, cmd_mut, sizeof(cmd_mut));
    sb_append(&sb, cmd_line_ro);

    zero_mem(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    if (capture_buf && capture_cap > 1) {
        zero_mem(&sa, sizeof(sa));
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        if (CreatePipe(&hRead, &hWrite, &sa, 4096)) {
            SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);
            si.dwFlags |= STARTF_USESTDHANDLES;
            si.hStdInput = INVALID_HANDLE_VALUE;
            si.hStdOutput = hWrite;
            si.hStdError = hWrite;
        }
    }

    zero_mem(&pi, sizeof(pi));
    if (!CreateProcessA(app_path, cmd_mut, NULL, NULL,
                        (hWrite != NULL) ? TRUE : FALSE,
                        CREATE_NO_WINDOW, NULL, work_dir, &si, &pi)) {
        out->launch_err = GetLastError();
        if (hRead) CloseHandle(hRead);
        if (hWrite) CloseHandle(hWrite);
        return;
    }
    out->launched = TRUE;
    CloseHandle(pi.hThread);
    if (hWrite) {
        CloseHandle(hWrite);
        hWrite = NULL;
    }

    for (;;) {
        DWORD w;
        if (hRead) {
            DWORD avail = 0;
            while (PeekNamedPipe(hRead, NULL, 0, NULL, &avail, NULL) && avail > 0) {
                BYTE discard[256];
                DWORD want = avail < sizeof(discard) ? avail : sizeof(discard);
                DWORD got = 0;
                if (!ReadFile(hRead, discard, want, &got, NULL) || got == 0)
                    break;
                if (capture_buf && capture_len && *capture_len + 1 < capture_cap) {
                    DWORD room = capture_cap - 1 - *capture_len;
                    DWORD take = got < room ? got : room;
                    memcpy(capture_buf + *capture_len, discard, take);
                    *capture_len += take;
                    capture_buf[*capture_len] = '\0';
                }
            }
        }
        w = WaitForSingleObject(pi.hProcess, 50);
        if (w == WAIT_OBJECT_0)
            break;
        elapsed += 50;
        if (elapsed >= timeout_ms) {
            out->timed_out = TRUE;
            TerminateProcess(pi.hProcess, 124);
            WaitForSingleObject(pi.hProcess, 2000);
            break;
        }
    }

    if (hRead) {
        DWORD avail = 0;
        while (PeekNamedPipe(hRead, NULL, 0, NULL, &avail, NULL) && avail > 0) {
            BYTE discard[256];
            DWORD want = avail < sizeof(discard) ? avail : sizeof(discard);
            DWORD got = 0;
            if (!ReadFile(hRead, discard, want, &got, NULL) || got == 0)
                break;
            if (capture_buf && capture_len && *capture_len + 1 < capture_cap) {
                DWORD room = capture_cap - 1 - *capture_len;
                DWORD take = got < room ? got : room;
                memcpy(capture_buf + *capture_len, discard, take);
                *capture_len += take;
                capture_buf[*capture_len] = '\0';
            }
        }
        CloseHandle(hRead);
    }

    if (!GetExitCodeProcess(pi.hProcess, &out->exit_code))
        out->exit_code = 255;
    CloseHandle(pi.hProcess);
}

/* Only fixed status codes cross the diagnostic channel. The optional signed
 * network bundle is placed on the isolated WinPE RAM drive by the builder. */
static void net_marker(unsigned leaf, DWORD build) {
    unsigned a, b, c, d;
    __cpuid_count(leaf, build, a, b, c, d);
}

static DWORD net_drvload = 0xffffffffu;
static DWORD net_status = 0xffffffffu;

static void check_net(DWORD build) {
    const char *dir = "X:\\G7LAB\\G7NET";
    const char *drv = "X:\\Windows\\System32\\drvload.exe";
    const char *check = "X:\\G7LAB\\G7NET\\g7netbind.exe";
    CertResult trust;
    ChildResult child;
    unsigned attempt;
    if (GetFileAttributesA(check) == INVALID_FILE_ATTRIBUTES) return;
    zero_mem(&trust, sizeof(trust));
    install_test_cert(dir, &trust);
    if (!trust.root_ok || !trust.pub_ok) {
        net_marker(0x4f473743u, build);
        return;
    }
    run_child_bounded(drv, "drvload.exe X:\\G7LAB\\G7NET\\package\\g7net.inf", dir,
                      45000, NULL, 0, NULL, &child);
    net_drvload = child.launched ? child.exit_code : child.launch_err;
    if (!child.launched || child.timed_out || child.exit_code) {
        net_marker(0x4f473746u, build);
        return;
    }
    net_marker(0x4f47374cu, build);
    run_child_bounded("X:\\Windows\\System32\\wpeutil.exe", "wpeutil.exe InitializeNetwork",
                      dir, 30000, NULL, 0, NULL, &child);
    for (attempt = 0; attempt < 12; ++attempt) {
        run_child_bounded(check, "g7netbind.exe /status", dir, 6000, NULL, 0, NULL, &child);
        net_status = child.launched ? child.exit_code : child.launch_err;
        if (!child.launched || child.timed_out) break;
        if (!child.exit_code) {
            net_marker(0x4f47374eu, build);
            return;
        }
        Sleep(1000);
    }
    net_marker(0x4f473741u, build);
}

typedef struct {
    ChildResult proc;
    const char *stage;
    const char *hint;
    const char *cleanup;
    DWORD err_code;
    BOOL kmcs_rejected;
    BOOL bridge_ready;
} CtlSummary;

static void parse_ctl_output(const char *buf, CtlSummary *s) {
    const char *p;
    s->stage = "unknown";
    s->hint = "none";
    s->cleanup = "none";
    s->err_code = 0;
    s->kmcs_rejected = FALSE;
    s->bridge_ready = FALSE;

    if (find_substr(buf, "bridge=ready")) {
        s->stage = "bridge_ready";
        s->bridge_ready = TRUE;
    } else if (find_substr(buf, "start=refused")) {
        s->stage = "start_refused";
    } else if (find_substr(buf, "create=refused")) {
        s->stage = "create_refused";
    } else if (find_substr(buf, "copy=refused")) {
        s->stage = "copy_refused";
    } else if (find_substr(buf, "copy=attributes-failed")) {
        s->stage = "copy_attrs_failed";
    } else if (find_substr(buf, "driver=missing")) {
        s->stage = "driver_missing";
    } else if (find_substr(buf, "driver=arch-mismatch")) {
        s->stage = "driver_mismatch";
    } else if (find_substr(buf, "scm=unavailable")) {
        s->stage = "scm_unavail";
    } else if (find_substr(buf, "unsupported OS")) {
        s->stage = "unsupported_os";
    } else if (find_substr(buf, "bridge=unavailable")) {
        s->stage = "bridge_unavail";
    } else if (find_substr(buf, "bridge=invalid")) {
        s->stage = "bridge_invalid";
    }

    p = find_substr(buf, "error=");
    if (p)
        parse_u32(p + 6, &s->err_code);

    if (find_substr(buf, "hint=kmcs-signature-required"))
        s->hint = "kmcs-signature-required";
    else if (find_substr(buf, "hint=elevate-administrator"))
        s->hint = "elevate-administrator";
    else if (find_substr(buf, "hint=driver-blocked"))
        s->hint = "driver-blocked";
    else if (find_substr(buf, "hint=hardware-not-present"))
        s->hint = "hardware-not-present";
    else if (find_substr(buf, "hint=os-rejected"))
        s->hint = "os-rejected";
    else if (find_substr(buf, "hint=service-collision"))
        s->hint = "service-collision";
    else if (find_substr(buf, "hint=service-marked-for-delete"))
        s->hint = "service-marked-for-delete";
    else if (find_substr(buf, "hint=file-collision"))
        s->hint = "file-collision";
    else if (find_substr(buf, "hint=bad-image-format"))
        s->hint = "bad-image-format";
    else if (find_substr(buf, "hint=image-missing"))
        s->hint = "image-missing";

    if (find_substr(buf, "cleanup=complete"))
        s->cleanup = "complete";
    else if (find_substr(buf, "cleanup=refused"))
        s->cleanup = "refused";
    else if (find_substr(buf, "cleanup=file-retained"))
        s->cleanup = "file-retained";

    if (s->err_code == 577u)
        s->kmcs_rejected = TRUE;
}

static void emit_pre_report_com1(HANDLE hCom,
                                 BOOL ver_ok,
                                 const OSVERSIONINFOEXW *vi,
                                 const char *arch,
                                 BOOL is_winpe,
                                 const BootOpts *bopts,
                                 BOOL ci_ok,
                                 DWORD ci_st,
                                 DWORD ci_opts,
                                 const char *com_method,
                                 const CertResult *cert,
                                 const CtlSummary *ctl,
                                 BOOL smc_ran,
                                 const ChildResult *smc,
                                 BOOL report1_done,
                                 const ChildResult *report1) {
    char line[256];
    StrBuf sb;

    write_all(hCom, "[G7PEB] start\r\n");

    sb_init(&sb, line, sizeof(line));
    sb_append(&sb, "[G7PEB] os=NT ");
    if (ver_ok) {
        sb_append_u32(&sb, vi->dwMajorVersion);
        sb_append(&sb, ".");
        sb_append_u32(&sb, vi->dwMinorVersion);
        sb_append(&sb, ".");
        sb_append_u32(&sb, vi->dwBuildNumber);
        sb_append(&sb, " sp=");
        sb_append_u32(&sb, vi->wServicePackMajor);
        sb_append(&sb, ".");
        sb_append_u32(&sb, vi->wServicePackMinor);
    } else {
        sb_append(&sb, "unknown sp=unknown");
    }
    sb_append(&sb, " arch=");
    sb_append(&sb, arch);
    sb_append(&sb, " env=");
    sb_append(&sb, is_winpe ? "winpe" : "windows");
    sb_append(&sb, "\r\n");
    write_all(hCom, line);

    sb_init(&sb, line, sizeof(line));
    sb_append(&sb, "[G7PEB] bootopts queried=");
    sb_append_u32(&sb, bopts->queried ? 1u : 0u);
    sb_append(&sb, " testsigning=");
    sb_append_u32(&sb, bopts->testsigning ? 1u : 0u);
    sb_append(&sb, " minint=");
    sb_append_u32(&sb, bopts->minint ? 1u : 0u);
    sb_append(&sb, " nointegrity=");
    sb_append_u32(&sb, bopts->nointegrity ? 1u : 0u);
    sb_append(&sb, "\r\n");
    write_all(hCom, line);

    sb_init(&sb, line, sizeof(line));
    sb_append(&sb, "[G7PEB] ci=");
    sb_append(&sb, ci_ok ? "ok" : "unavailable");
    sb_append(&sb, " st=");
    sb_append_hex32(&sb, ci_st);
    sb_append(&sb, " opts=");
    sb_append_hex32(&sb, ci_opts);
    sb_append(&sb, " enabled=");
    sb_append_u32(&sb, (ci_ok && (ci_opts & CI_OPT_ENABLED)) ? 1u : 0u);
    sb_append(&sb, " testsign=");
    sb_append_u32(&sb, (ci_ok && (ci_opts & CI_OPT_TESTSIGN)) ? 1u : 0u);
    sb_append(&sb, "\r\n");
    write_all(hCom, line);

    sb_init(&sb, line, sizeof(line));
    sb_append(&sb, "[G7PEB] com1_bind=");
    sb_append(&sb, com_method);
    sb_append(&sb, "\r\n");
    write_all(hCom, line);

    sb_init(&sb, line, sizeof(line));
    sb_append(&sb, "[G7PEB] cert=");
    sb_append(&sb, cert->stage);
    sb_append(&sb, " sha1_match=");
    sb_append_u32(&sb, cert->sha1_match ? 1u : 0u);
    sb_append(&sb, " root=");
    sb_append_u32(&sb, cert->root_ok ? 1u : 0u);
    sb_append(&sb, " pub=");
    sb_append_u32(&sb, cert->pub_ok ? 1u : 0u);
    sb_append(&sb, " time=");
    sb_append(&sb, cert->time_status);
    if (!cert->ok && cert->win32_err) {
        sb_append(&sb, " err=");
        sb_append_u32(&sb, cert->win32_err);
    }
    sb_append(&sb, "\r\n");
    write_all(hCom, line);

    sb_init(&sb, line, sizeof(line));
    sb_append(&sb, "[G7PEB] ctl launched=");
    sb_append_u32(&sb, ctl->proc.launched ? 1u : 0u);
    sb_append(&sb, " timeout=");
    sb_append_u32(&sb, ctl->proc.timed_out ? 1u : 0u);
    sb_append(&sb, " rc=");
    sb_append_u32(&sb, ctl->proc.exit_code);
    sb_append(&sb, " stage=");
    sb_append(&sb, ctl->stage);
    sb_append(&sb, " err=");
    sb_append_u32(&sb, ctl->err_code);
    sb_append(&sb, " hint=");
    sb_append(&sb, ctl->hint);
    sb_append(&sb, " cleanup=");
    sb_append(&sb, ctl->cleanup);
    sb_append(&sb, "\r\n");
    write_all(hCom, line);

    if (smc_ran) {
        sb_init(&sb, line, sizeof(line));
        sb_append(&sb, "[G7PEB] smc_probe launched=");
        sb_append_u32(&sb, smc->launched ? 1u : 0u);
        sb_append(&sb, " timeout=");
        sb_append_u32(&sb, smc->timed_out ? 1u : 0u);
        sb_append(&sb, " rc=");
        sb_append_u32(&sb, smc->exit_code);
        sb_append(&sb, "\r\n");
        write_all(hCom, line);
    }

    if (report1_done) {
        sb_init(&sb, line, sizeof(line));
        sb_append(&sb, "[G7PEB] report1 launched=");
        sb_append_u32(&sb, report1->launched ? 1u : 0u);
        sb_append(&sb, " timeout=");
        sb_append_u32(&sb, report1->timed_out ? 1u : 0u);
        sb_append(&sb, " rc=");
        sb_append_u32(&sb, report1->exit_code);
        sb_append(&sb, "\r\n");
        write_all(hCom, line);
    }

    if (!bopts->testsigning)
        write_all(hCom, "[G7PEB] error=testsigning_not_in_bootopts\r\n");
    if (bopts->nointegrity)
        write_all(hCom, "[G7PEB] error=nointegritychecks_unexpected\r\n");
    if (!cert->ok)
        write_all(hCom, "[G7PEB] error=cert_install_failed\r\n");
    if (!ctl->proc.launched)
        write_all(hCom, "[G7PEB] error=ctl_launch_failed\r\n");
    else if (ctl->kmcs_rejected)
        write_all(hCom, "[G7PEB] error=kmcs_rejected_577\r\n");
}

void entry(void) {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE hCom = INVALID_HANDLE_VALUE;
    HANDLE hDrv = NULL;
    OSVERSIONINFOEXW vi;
    BootOpts bopts;
    BOOL ver_ok, is_winpe, ci_ok;
    DWORD ci_opts = 0, ci_st = 0xFFFFFFFFu;
    DWORD com_err = 0, drv_rc = 0;
    BOOL drv_from_store = FALSE;
    BOOL com1_before_report = FALSE;
    BOOL com1_ever = FALSE;
    BOOL cpuid_ok = FALSE;
    BOOL screen_ok = FALSE;
    const char *arch;
    const char *com_method = "none";
    char win_dir[MAX_PATH];
    char g7lab_dir[MAX_PATH];
    char exe_path[MAX_PATH];
    char cmd_line[MAX_PATH + 32];
    static char ctl_buf[4096];
    DWORD ctl_len = 0;
    CertResult cert;
    CtlSummary ctl;
    ChildResult smc, report1, report2, ctl_stop;
    BOOL smc_ran = FALSE, report2_ran = FALSE, stop_ran = FALSE;
    char scr[1600];
    char line[256];
    StrBuf sb;

    zero_mem(&bopts, sizeof(bopts));
    zero_mem(&cert, sizeof(cert));
    zero_mem(&ctl, sizeof(ctl));
    zero_mem(&smc, sizeof(smc));
    zero_mem(&report1, sizeof(report1));
    zero_mem(&report2, sizeof(report2));
    zero_mem(&ctl_stop, sizeof(ctl_stop));

    SetConsoleTitleA("Glass7 WinPE Signed Bridge Test");
    show_console_window();
    if (hOut != NULL && hOut != INVALID_HANDLE_VALUE) {
        SetConsoleTextAttribute(hOut, FOREGROUND_RED | FOREGROUND_GREEN |
                                      FOREGROUND_BLUE | FOREGROUND_INTENSITY);
    }

    ver_ok = query_os_version(&vi);
    arch = query_arch();
    is_winpe = check_winpe();
    /* Never install a certificate or a service on a full Windows system. */
    if (!ver_ok || !is_winpe || lstrcmpA(arch, "x64") ||
        vi.dwMajorVersion != 6 || vi.dwMinorVersion > 3)
        ExitProcess(ERROR_NOT_SUPPORTED);
    query_boot_options(&bopts);
    ci_ok = query_code_integrity(&ci_opts, &ci_st);

    zero_mem(win_dir, sizeof(win_dir));
    if (GetWindowsDirectoryA(win_dir, MAX_PATH) == 0)
        lstrcpyA(win_dir, "X:\\Windows");

    /* Start drvload msports.inf asynchronously ONLY if COM1 is not prebound. */
    hCom = try_open_and_config_com1(&com_err);
    if (hCom != INVALID_HANDLE_VALUE) {
        com1_ever = TRUE;
        com_method = "prebound";
        CloseHandle(hCom);
        hCom = INVALID_HANDLE_VALUE;
    } else {
        hDrv = start_drvload_msports_async(win_dir, &drv_from_store);
    }

    /* Resolve <SystemDrive>:\G7LAB (X:\G7LAB in WinPE). */
    if (win_dir[0] && win_dir[1] == ':') {
        sb_init(&sb, g7lab_dir, sizeof(g7lab_dir));
        g7lab_dir[0] = win_dir[0];
        g7lab_dir[1] = ':';
        g7lab_dir[2] = '\0';
        sb.len = 2;
        sb_append(&sb, "\\G7LAB");
    } else {
        sb_init(&sb, g7lab_dir, sizeof(g7lab_dir));
        sb_append(&sb, "X:\\G7LAB");
    }

    /* Step 1: Verify & install public test certificate into LocalMachine stores. */
    install_test_cert(g7lab_dir, &cert);

    /* Step 2: Invoke G7CTL.EXE start from X:\G7LAB. */
    sb_init(&sb, exe_path, sizeof(exe_path));
    sb_append(&sb, g7lab_dir);
    sb_append(&sb, "\\G7CTL.EXE");
    sb_init(&sb, cmd_line, sizeof(cmd_line));
    sb_append(&sb, "\"");
    sb_append(&sb, exe_path);
    sb_append(&sb, "\" start");
    run_child_bounded(exe_path, cmd_line, g7lab_dir, CTL_TIMEOUT_MS,
                      ctl_buf, sizeof(ctl_buf), &ctl_len, &ctl.proc);
    parse_ctl_output(ctl_buf, &ctl);

    /* Step 3: If bridge started, invoke bounded G7SMC.EXE /probe. */
    if (ctl.proc.launched && !ctl.proc.timed_out && ctl.proc.exit_code == 0) {
        sb_init(&sb, exe_path, sizeof(exe_path));
        sb_append(&sb, g7lab_dir);
        sb_append(&sb, "\\G7SMC.EXE");
        sb_init(&sb, cmd_line, sizeof(cmd_line));
        sb_append(&sb, "\"");
        sb_append(&sb, exe_path);
        sb_append(&sb, "\" /probe");
        smc_ran = TRUE;
        run_child_bounded(exe_path, cmd_line, g7lab_dir, SMC_TIMEOUT_MS,
                          NULL, 0, NULL, &smc);
    }

    /* Step 4: If COM1 is already bound (prebound or drvload already finished),
     * emit [G7PEB] pre-report lines and CLOSE COM1 before G7REPORT.EXE runs. */
    hCom = try_open_and_config_com1(&com_err);
    if (hCom != INVALID_HANDLE_VALUE) {
        com1_before_report = TRUE;
        com1_ever = TRUE;
        if (str_eq_ci(com_method, "none"))
            com_method = drv_from_store ? "drvload-store" : "drvload-inf";
        emit_pre_report_com1(hCom, ver_ok, &vi, arch, is_winpe,
                             &bopts, ci_ok, ci_st, ci_opts, com_method,
                             &cert, &ctl, smc_ran, &smc, FALSE, &report1);
        FlushFileBuffers(hCom);
        CloseHandle(hCom);
        hCom = INVALID_HANDLE_VALUE;
    }

    /* Step 5: Always invoke G7REPORT.EXE even when COM1 is absent. */
    sb_init(&sb, exe_path, sizeof(exe_path));
    sb_append(&sb, g7lab_dir);
    sb_append(&sb, "\\G7REPORT.EXE");
    sb_init(&sb, cmd_line, sizeof(cmd_line));
    sb_append(&sb, "\"");
    sb_append(&sb, exe_path);
    sb_append(&sb, "\"");
    run_child_bounded(exe_path, cmd_line, g7lab_dir, REPORT_TIMEOUT_MS,
                      NULL, 0, NULL, &report1);

    /* Step 6: If COM1 was not yet open before G7REPORT.EXE, wait briefly
     * (bounded) for background drvload.exe so sanitized diagnostics land on
     * COM1 when present without adding a slow wpeinit stall when absent. */
    if (!com1_before_report) {
        hCom = poll_proc_for_com1(hDrv, DRVLOAD_MAX_TICKS, DRVLOAD_GRACE_TICKS,
                                  &com_err, &drv_rc);
        if (hCom != INVALID_HANDLE_VALUE) {
            com1_ever = TRUE;
            com_method = drv_from_store ? "drvload-store" : "drvload-inf";
            emit_pre_report_com1(hCom, ver_ok, &vi, arch, is_winpe,
                                 &bopts, ci_ok, ci_st, ci_opts, com_method,
                                 &cert, &ctl, smc_ran, &smc, TRUE, &report1);
            FlushFileBuffers(hCom);
            CloseHandle(hCom);
            hCom = INVALID_HANDLE_VALUE;

            /* Re-run G7REPORT.EXE once COM1 is bound so [G7LAB] lines land on COM1. */
            report2_ran = TRUE;
            run_child_bounded(exe_path, cmd_line, g7lab_dir, REPORT_TIMEOUT_MS,
                              NULL, 0, NULL, &report2);
        }
    }

    if (hDrv != NULL) {
        CloseHandle(hDrv);
        hDrv = NULL;
    }

    /* Step 7: Emit fixed user-mode CPUID leaf 0x4f473750 subleaf build AFTER
     * G7CTL.EXE start + G7SMC.EXE /probe + G7REPORT.EXE have completed. */
    if (ver_ok && is_winpe) {
        check_net(vi.dwBuildNumber);
        emit_winpe_cpuid_marker(vi.dwBuildNumber);
        cpuid_ok = TRUE;
    }

    /* Step 8: If bridge started, cleanly unload via G7CTL.EXE stop. */
    if (ctl.proc.launched && !ctl.proc.timed_out && ctl.proc.exit_code == 0) {
        sb_init(&sb, exe_path, sizeof(exe_path));
        sb_append(&sb, g7lab_dir);
        sb_append(&sb, "\\G7CTL.EXE");
        sb_init(&sb, cmd_line, sizeof(cmd_line));
        sb_append(&sb, "\"");
        sb_append(&sb, exe_path);
        sb_append(&sb, "\" stop");
        stop_ran = TRUE;
        run_child_bounded(exe_path, cmd_line, g7lab_dir, CTL_TIMEOUT_MS,
                          NULL, 0, NULL, &ctl_stop);
    }

    /* Step 9: Render complete visible sanitized status banner on screen. */
    sb_init(&sb, scr, sizeof(scr));
    sb_append(&sb, "\r\n============================================================\r\n");
    sb_append(&sb, "  Glass7 NT 6 x64 WinPE Signed Bridge Test\r\n");
    sb_append(&sb, "============================================================\r\n\r\n");
    sb_append(&sb, "  OS Version  : ");
    if (ver_ok) {
        sb_append(&sb, "NT ");
        sb_append_u32(&sb, vi.dwMajorVersion);
        sb_append(&sb, ".");
        sb_append_u32(&sb, vi.dwMinorVersion);
        sb_append(&sb, ".");
        sb_append_u32(&sb, vi.dwBuildNumber);
        sb_append(&sb, " SP");
        sb_append_u32(&sb, vi.wServicePackMajor);
        sb_append(&sb, ".");
        sb_append_u32(&sb, vi.wServicePackMinor);
    } else {
        sb_append(&sb, "UNKNOWN");
    }
    sb_append(&sb, " (");
    sb_append(&sb, arch);
    sb_append(&sb, ", ");
    sb_append(&sb, is_winpe ? "WinPE" : "Windows");
    sb_append(&sb, ")\r\n");

    sb_append(&sb, "  Boot Opts   : testsigning=");
    sb_append_u32(&sb, bopts.testsigning ? 1u : 0u);
    sb_append(&sb, " minint=");
    sb_append_u32(&sb, bopts.minint ? 1u : 0u);
    sb_append(&sb, " nointegrity=");
    sb_append_u32(&sb, bopts.nointegrity ? 1u : 0u);
    sb_append(&sb, "\r\n");

    sb_append(&sb, "  CodeInteg   : ");
    sb_append(&sb, ci_ok ? "OK " : "N/A ");
    sb_append(&sb, "st=");
    sb_append_hex32(&sb, ci_st);
    sb_append(&sb, " opts=");
    sb_append_hex32(&sb, ci_opts);
    sb_append(&sb, "\r\n");

    sb_append(&sb, "  Test Cert   : ");
    sb_append(&sb, cert.stage);
    sb_append(&sb, " (root=");
    sb_append_u32(&sb, cert.root_ok ? 1u : 0u);
    sb_append(&sb, " pub=");
    sb_append_u32(&sb, cert.pub_ok ? 1u : 0u);
    sb_append(&sb, " time=");
    sb_append(&sb, cert.time_status);
    sb_append(&sb, ")\r\n");

    sb_append(&sb, "  G7CTL start : rc=");
    sb_append_u32(&sb, ctl.proc.exit_code);
    sb_append(&sb, " stage=");
    sb_append(&sb, ctl.stage);
    sb_append(&sb, " err=");
    sb_append_u32(&sb, ctl.err_code);
    sb_append(&sb, " hint=");
    sb_append(&sb, ctl.hint);
    sb_append(&sb, "\r\n");

    sb_append(&sb, "  G7CTL clean : ");
    sb_append(&sb, ctl.cleanup);
    sb_append(&sb, "\r\n");

    sb_append(&sb, "  G7SMC probe : ");
    if (smc_ran) {
        sb_append(&sb, "rc=");
        sb_append_u32(&sb, smc.exit_code);
    } else {
        sb_append(&sb, "skipped");
    }
    sb_append(&sb, "\r\n");

    sb_append(&sb, "  G7REPORT    : r1_rc=");
    sb_append_u32(&sb, report1.exit_code);
    if (report2_ran) {
        sb_append(&sb, " r2_rc=");
        sb_append_u32(&sb, report2.exit_code);
    }
    sb_append(&sb, "\r\n");

    sb_append(&sb, "  Serial COM1 : ");
    if (com1_ever) {
        sb_append(&sb, "OK (");
        sb_append(&sb, com_method);
        sb_append(&sb, ")");
    } else {
        sb_append(&sb, "ABSENT (err=");
        sb_append_hex32(&sb, com_err);
        sb_append(&sb, " drvload=");
        sb_append_hex32(&sb, drv_rc);
        sb_append(&sb, ")");
    }
    sb_append(&sb, "\r\n");

    sb_append(&sb, "  CPUID Mark  : ");
    if (cpuid_ok) {
        sb_append(&sb, "OK (0x4F473750/");
        sb_append_u32(&sb, vi.dwBuildNumber);
        sb_append(&sb, ", post-report)");
    } else {
        sb_append(&sb, "SKIPPED");
    }
    sb_append(&sb, "\r\n\r\n");
    sb_append(&sb, "  Run complete. Console held open.\r\n");
    sb_append(&sb, "============================================================\r\n");

    if (net_drvload != 0xffffffffu) {
        sb_append(&sb, "\r\n  G7NET DrvLoad rc=");
        sb_append_hex32(&sb, net_drvload);
        sb_append(&sb, " status=");
        sb_append_hex32(&sb, net_status);
        sb_append(&sb, "\r\n");
    }
    screen_ok = write_all(hOut, scr);
    show_console_window();

    /* Step 10: Emit final completion lines on COM1 if available. */
    hCom = try_open_and_config_com1(&com_err);
    if (hCom != INVALID_HANDLE_VALUE) {
        if (!com1_ever) {
            emit_pre_report_com1(hCom, ver_ok, &vi, arch, is_winpe,
                                 &bopts, ci_ok, ci_st, ci_opts, com_method,
                                 &cert, &ctl, smc_ran, &smc, TRUE, &report1);
            com1_ever = TRUE;
        }
        if (report2_ran) {
            sb_init(&sb, line, sizeof(line));
            sb_append(&sb, "[G7PEB] report2 launched=");
            sb_append_u32(&sb, report2.launched ? 1u : 0u);
            sb_append(&sb, " timeout=");
            sb_append_u32(&sb, report2.timed_out ? 1u : 0u);
            sb_append(&sb, " rc=");
            sb_append_u32(&sb, report2.exit_code);
            sb_append(&sb, "\r\n");
            write_all(hCom, line);
        }
        if (stop_ran) {
            sb_init(&sb, line, sizeof(line));
            sb_append(&sb, "[G7PEB] ctl_stop rc=");
            sb_append_u32(&sb, ctl_stop.exit_code);
            sb_append(&sb, "\r\n");
            write_all(hCom, line);
        }
        sb_init(&sb, line, sizeof(line));
        sb_append(&sb, "[G7PEB] cpuid=");
        sb_append(&sb, cpuid_ok ? "ok" : "skip");
        sb_append(&sb, " leaf=0x4F473750 subleaf=");
        sb_append_u32(&sb, ver_ok ? vi.dwBuildNumber : 0u);
        sb_append(&sb, "\r\n");
        write_all(hCom, line);

        if (net_drvload != 0xffffffffu) {
            sb_init(&sb, line, sizeof(line));
            sb_append(&sb, "[G7PEB] net_drvload=");
            sb_append_hex32(&sb, net_drvload);
            sb_append(&sb, " status=");
            sb_append_hex32(&sb, net_status);
            sb_append(&sb, "\r\n");
            write_all(hCom, line);
        }
        write_all(hCom, screen_ok ? "[G7PEB] screen=ok\r\n" : "[G7PEB] screen=fail\r\n");

        sb_init(&sb, line, sizeof(line));
        sb_append(&sb, "[G7PEB] done bridge_started=");
        sb_append_u32(&sb, ctl.bridge_ready ? 1u : 0u);
        sb_append(&sb, " testsigning=");
        sb_append_u32(&sb, bopts.testsigning ? 1u : 0u);
        sb_append(&sb, " kmcs_ok=");
        sb_append_u32(&sb, (ctl.proc.launched && !ctl.kmcs_rejected) ? 1u : 0u);
        sb_append(&sb, " report_ran=");
        sb_append_u32(&sb, report1.launched ? 1u : 0u);
        sb_append(&sb, " com1=ok\r\n");
        write_all(hCom, line);

        FlushFileBuffers(hCom);
        CloseHandle(hCom);
    }

    for (;;)
        Sleep(60000);
}
