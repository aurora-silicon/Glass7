/* Demand-load service controller for the unified Glass7 AMD64 NT 6.0-6.3
 * kernel bridge (device \\.\Glass7, service G7, image System32\drivers\G7.SYS).
 * Adapted from GlassXP (Acelogic) for Glass7.
 *
 * Safety contract:
 * - No registry persistence for the normal probe; never overwrites a
 *   pre-existing file or takes over a foreign service named G7.
 * - Never attempts to bypass Windows x64 Kernel-Mode Code Signing (KMCS);
 *   reports signing and elevation errors clearly and rolls back cleanly.
 * - Zero CRT, zero Ring-3 port I/O, privacy-safe fixed ASCII diagnostics only.
 */
#ifndef G7_BRIDGE_HOST_TEST
#define _WIN32_WINNT 0x0600
#define WINVER 0x0600
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#else
#include <windows.h>
#endif
#include "../../include/gxp.h"
#include "../../include/gxp_boards.h"
#include "../../include/gxp_os.h"

#define G7_SERVICE "G7"
#define G7_IMAGE   "System32\\drivers\\G7.SYS"
#define G7_TITLE   "Glass7 NT6 firmware bridge"

#define PE_MACHINE_AMD64      0x8664u
#define PE_MAGIC_PE32P        0x020Bu
#define PE_SUBSYSTEM_NATIVE   1u
#define G7_SERVED_CAPS_MASK   (GXP_CAP_SMC | GXP_CAP_TRACKPAD | GXP_CAP_WIFI)

#ifndef ERROR_BAD_UNIT
#define ERROR_BAD_UNIT                  20u
#endif
#ifndef ERROR_NOT_SUPPORTED
#define ERROR_NOT_SUPPORTED             50u
#endif
#ifndef ERROR_FILE_EXISTS
#define ERROR_FILE_EXISTS               80u
#endif
#ifndef ERROR_BAD_EXE_FORMAT
#define ERROR_BAD_EXE_FORMAT            193u
#endif
#ifndef ERROR_NO_SUCH_DEVICE
#define ERROR_NO_SUCH_DEVICE            433u
#endif
#ifndef ERROR_INVALID_IMAGE_HASH
#define ERROR_INVALID_IMAGE_HASH        577u
#endif
#ifndef ERROR_SERVICE_NOT_ACTIVE
#define ERROR_SERVICE_NOT_ACTIVE        1062u
#endif
#ifndef ERROR_SERVICE_DOES_NOT_EXIST
#define ERROR_SERVICE_DOES_NOT_EXIST    1060u
#endif
#ifndef ERROR_SERVICE_MARKED_FOR_DELETE
#define ERROR_SERVICE_MARKED_FOR_DELETE 1072u
#endif
#ifndef ERROR_SERVICE_EXISTS
#define ERROR_SERVICE_EXISTS            1073u
#endif
#ifndef ERROR_DRIVER_BLOCKED
#define ERROR_DRIVER_BLOCKED            1275u
#endif

static char src[MAX_PATH], dst[MAX_PATH];
static int g_is_wow64;

static void line(const char *msg) {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD n;
    /* Even a closed pipe must not interrupt service cleanup. */
    WriteFile(out, msg, (DWORD)lstrlenA(msg), &n, NULL);
    WriteFile(out, "\r\n", 2, &n, NULL);
}

/* All formats below are constants and only receive 32-bit numeric values. */
static void numbers(const char *format, ...) {
    char buf[160];
    va_list ap;
    va_start(ap, format);
    wvsprintfA(buf, format, ap);
    va_end(ap);
    line(buf);
}

static void emit_error_hint(DWORD error) {
    if (error == ERROR_ACCESS_DENIED) {
        line("hint=elevate-administrator");
    } else if (error == ERROR_INVALID_IMAGE_HASH) {
        line("hint=kmcs-signature-required");
    } else if (error == ERROR_DRIVER_BLOCKED) {
        line("hint=driver-blocked");
    } else if (error == ERROR_BAD_UNIT || error == ERROR_NO_SUCH_DEVICE) {
        line("hint=hardware-not-present");
    } else if (error == ERROR_NOT_SUPPORTED) {
        line("hint=os-rejected");
    } else if (error == ERROR_SERVICE_EXISTS) {
        line("hint=service-collision");
    } else if (error == ERROR_SERVICE_MARKED_FOR_DELETE) {
        line("hint=service-marked-for-delete");
    } else if (error == ERROR_FILE_EXISTS) {
        line("hint=file-collision");
    } else if (error == ERROR_BAD_EXE_FORMAT) {
        line("hint=bad-image-format");
    } else if (error == ERROR_FILE_NOT_FOUND) {
        line("hint=image-missing");
    }
}

static WORD rd16(const BYTE *p) {
    return (WORD)((WORD)p[0] | ((WORD)p[1] << 8));
}

static DWORD rd32(const BYTE *p) {
    return (DWORD)p[0] | ((DWORD)p[1] << 8) | ((DWORD)p[2] << 16) | ((DWORD)p[3] << 24);
}

/* Returns: 1 if file exists and is a PE32+ AMD64 NT 6.0 native driver,
 *         -1 if file exists with mismatched/invalid PE header,
 *          0 if file does not exist or cannot be opened. */
static int check_driver_image(const char *path) {
    static BYTE hdr[4096];
    DWORD got = 0;
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    BOOL ok = ReadFile(h, hdr, sizeof hdr, &got, NULL);
    CloseHandle(h);
    if (!ok || got < 0x40u + 96u || hdr[0] != 'M' || hdr[1] != 'Z') return -1;
    DWORD pe_off = rd32(hdr + 0x3Cu);
    if (pe_off < 0x40u || pe_off > got - 96u) return -1;
    if (hdr[pe_off] != 'P' || hdr[pe_off + 1] != 'E' ||
        hdr[pe_off + 2] != 0 || hdr[pe_off + 3] != 0)
        return -1;
    WORD machine = rd16(hdr + pe_off + 4u);
    const BYTE *opt = hdr + pe_off + 24u;
    WORD magic = rd16(opt + 0u);
    WORD sub_maj = rd16(opt + 48u);
    WORD sub_min = rd16(opt + 50u);
    WORD subsys = rd16(opt + 68u);
    if (machine != PE_MACHINE_AMD64 || magic != PE_MAGIC_PE32P) return -1;
    if (subsys != PE_SUBSYSTEM_NATIVE || sub_maj != 6u || sub_min != 0u) return -1;
    return 1;
}

static int try_candidate(const char *dir, DWORD dir_len, const char *rel, int *saw_mismatch) {
    DWORD rel_len = (DWORD)lstrlenA(rel);
    if (dir_len + rel_len + 1u > MAX_PATH) return 0;
    for (DWORD i = 0; i < dir_len; ++i) src[i] = dir[i];
    for (DWORD i = 0; i <= rel_len; ++i) src[dir_len + i] = rel[i];
    int rc = check_driver_image(src);
    if (rc > 0) return 1;
    if (rc < 0) *saw_mismatch = 1;
    return 0;
}

static int paths(void) {
    static char exe_dir[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, exe_dir, sizeof exe_dir);
    if (!n || n >= MAX_PATH) return 0;
    char *end = NULL;
    for (char *at = exe_dir; *at; at = CharNextA(at))
        if (*at == '\\') end = at;
    if (!end) return 0;
    DWORD dir_len = (DWORD)(end - exe_dir);
    int saw_mismatch = 0;

    if (!try_candidate(exe_dir, dir_len, "\\G7.SYS", &saw_mismatch) &&
        !try_candidate(exe_dir, dir_len, "\\X64\\G7.SYS", &saw_mismatch) &&
        !try_candidate(exe_dir, dir_len, "\\AMD64\\G7.SYS", &saw_mismatch)) {
        line(saw_mismatch ? "driver=arch-mismatch" : "driver=missing");
        return 0;
    }

    n = GetSystemDirectoryA(dst, MAX_PATH);
    if (!n || n + sizeof "\\drivers\\G7.SYS" > MAX_PATH) return 0;
    lstrcatA(dst, "\\drivers\\G7.SYS");
    return 1;
}

static int matching(void) {
    static BYTE a[4096], b[4096];
    DWORD x, y;
    int same = 0;
    GXP_WOW64_FS_REDIR redir;
    HANDLE first = CreateFileA(src, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    HANDLE second = INVALID_HANDLE_VALUE;
    if (first != INVALID_HANDLE_VALUE) {
        if (gxp_wow64_fs_disable(&redir, g_is_wow64)) {
            second = CreateFileA(dst, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
            gxp_wow64_fs_revert(&redir);
        }
    }
    if (first != INVALID_HANDLE_VALUE && second != INVALID_HANDLE_VALUE) {
        while (ReadFile(first, a, sizeof a, &x, NULL) && ReadFile(second, b, sizeof b, &y, NULL)) {
            if (x != y) break;
            DWORD i = 0;
            while (i < x && a[i] == b[i]) ++i;
            if (i != x) break;
            if (!x) { same = 1; break; }
        }
    }
    if (first != INVALID_HANDLE_VALUE) CloseHandle(first);
    if (second != INVALID_HANDLE_VALUE) CloseHandle(second);
    return same;
}

static int delete_dst(void) {
    GXP_WOW64_FS_REDIR redir;
    if (!gxp_wow64_fs_disable(&redir, g_is_wow64)) return 0;
    BOOL ok = DeleteFileA(dst);
    gxp_wow64_fs_revert(&redir);
    return ok != 0;
}

static void inspect_service_readonly(void) {
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        DWORD err = GetLastError();
        numbers("service=scm-inaccessible error=%lu", err);
        emit_error_hint(err);
        return;
    }
    SC_HANDLE svc = OpenServiceA(scm, G7_SERVICE, SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG);
    if (!svc) {
        DWORD err = GetLastError();
        if (err == ERROR_SERVICE_DOES_NOT_EXIST) {
            line("service=absent");
        } else {
            numbers("service=inaccessible error=%lu", err);
            emit_error_hint(err);
        }
        CloseServiceHandle(scm);
        return;
    }
    SERVICE_STATUS st;
    if (QueryServiceStatus(svc, &st)) {
        if (st.dwCurrentState == SERVICE_RUNNING) {
            line("service=running");
        } else if (st.dwCurrentState == SERVICE_STOPPED) {
            line("service=stopped");
        } else {
            numbers("service=state-%lu", st.dwCurrentState);
        }
    } else {
        numbers("service=query-failed error=%lu", GetLastError());
    }
    {
        static union { QUERY_SERVICE_CONFIGA cfg; BYTE buf[4096]; } q;
        DWORD n = 0;
        if (QueryServiceConfigA(svc, &q.cfg, sizeof q, &n)) {
            int own = (q.cfg.dwServiceType == SERVICE_KERNEL_DRIVER &&
                       q.cfg.dwStartType == SERVICE_DEMAND_START &&
                       !lstrcmpiA(q.cfg.lpBinaryPathName, G7_IMAGE) &&
                       !lstrcmpA(q.cfg.lpDisplayName, G7_TITLE));
            line(own ? "service_match=yes" : "service_match=foreign");
        }
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
}

static int inspect(void) {
    GXP_INFO info;
    GXP_BOARD_CAPS caps;
    DWORD n = 0, cn = 0;
    int caps_ok = 0;
    const GXP_BOARD_DESC *bd;
    HANDLE h = CreateFileA(GXP_PATH, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        numbers("bridge=unavailable error=%lu", err);
        emit_error_hint(err);
        return 1;
    }
    int info_ok = DeviceIoControl(h, GXP_IOCTL_INFO, NULL, 0, &info, sizeof info, &n, NULL) &&
                  n == sizeof info && info.size == n && info.version == GXP_VERSION &&
                  !(info.capabilities & ~G7_SERVED_CAPS_MASK);
    if (info_ok) {
        caps_ok = DeviceIoControl(h, GXP_IOCTL_BOARD_CAPS, NULL, 0, &caps, sizeof caps, &cn, NULL) &&
                  cn == sizeof caps && caps.size == cn && caps.version == GXP_VERSION;
    }
    CloseHandle(h);
    if (!info_ok || !GxpBridgeBoardEx(info.chip, info.board, caps_ok ? caps.flags : 0u)) {
        line("bridge=invalid");
        return 1;
    }
    numbers("bridge=ready abi=%lu chip=%04lx board=%02lx offered=%02lx",
            info.version, info.chip, info.board, info.capabilities);
    bd = GxpLookupBoard(info.chip, info.board);
    {
        const char *slug = bd ? bd->slug : "unknown";
        ULONG qual = caps_ok ? caps.qual : (ULONG)(bd ? bd->qual : (unsigned long)GXP_QUAL_UNVERIFIED);
        ULONG fans = caps_ok ? caps.fan_count : (ULONG)(bd ? bd->fan_count : 0u);
        ULONG gpu_gen = caps_ok ? caps.gpu_gen : (ULONG)(bd ? bd->gpu_gen : 0u);
        ULONG gpu_var = caps_ok ? caps.gpu_variant : (ULONG)(bd ? bd->gpu_variant : 0u);
        ULONG bcaps = caps_ok ? caps.board_caps : (ULONG)(bd ? bd->board_caps : 0u);
        ULONG bflags = caps_ok ? caps.flags : 0u;
        int gch = (gpu_var >= (ULONG)'A' && gpu_var <= (ULONG)'Z') ? (int)gpu_var : (int)'?';
        numbers("board=%s qual=%s fans=%lu gpu=G%lu%c caps=%02lx flags=%02lx",
                slug, GxpQualName(qual), fans, gpu_gen, gch, bcaps, bflags);
    }
    return 0;
}

static int remove_service(SC_HANDLE svc, int running) {
    SERVICE_STATUS status;
    if (running && !ControlService(svc, SERVICE_CONTROL_STOP, &status) &&
        GetLastError() != ERROR_SERVICE_NOT_ACTIVE) return 0;
    for (int i = 0; i < 50; ++i) {
        if (!QueryServiceStatus(svc, &status)) return 0;
        if (status.dwCurrentState == SERVICE_STOPPED)
            return DeleteService(svc) != 0;
        Sleep(100);
    }
    return 0;
}

static int manage(SC_HANDLE scm, int start, int probe) {
    SC_HANDLE svc;
    int result = 1;
    if (start) {
        GXP_WOW64_FS_REDIR redir;
        BOOL copied, attrs_ok;
        DWORD copy_err = 0;
        if (!gxp_wow64_fs_disable(&redir, g_is_wow64)) {
            line("wow64=redir-failed");
            return 1;
        }
        copied = CopyFileA(src, dst, TRUE);
        if (!copied) copy_err = GetLastError();
        gxp_wow64_fs_revert(&redir);
        if (!copied) {
            numbers("copy=refused error=%lu", copy_err);
            emit_error_hint(copy_err);
            return 1;
        }
        /* A read-only ISO/CD transfers its read-only attribute to the copy. */
        if (!gxp_wow64_fs_disable(&redir, g_is_wow64)) {
            line("wow64=redir-failed");
            if (!delete_dst()) line("cleanup=file-retained");
            return 1;
        }
        attrs_ok = SetFileAttributesA(dst, FILE_ATTRIBUTE_NORMAL);
        gxp_wow64_fs_revert(&redir);
        if (!attrs_ok) {
            line("copy=attributes-failed");
            if (!delete_dst()) line("cleanup=file-retained");
            return 1;
        }
        svc = CreateServiceA(scm, G7_SERVICE, G7_TITLE,
                             SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE,
                             SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
                             G7_IMAGE, NULL, NULL, NULL, NULL, NULL);
        if (!svc) {
            DWORD error = GetLastError();
            numbers("create=refused error=%lu", error);
            emit_error_hint(error);
            if (!delete_dst()) line("cleanup=file-retained");
            return 1;
        }
        int running = StartServiceA(svc, 0, NULL) != 0;
        if (running) {
            result = inspect();
        } else {
            DWORD error = GetLastError();
            numbers("start=refused error=%lu", error);
            emit_error_hint(error);
            /* Only explicit missing-hardware refusal yields exit 3 on probe.
             * Cleanup failure still takes precedence. */
            if (probe && (error == ERROR_BAD_UNIT || error == ERROR_NO_SUCH_DEVICE))
                result = 3;
        }
        if (running && !probe && !result) { CloseServiceHandle(svc); return 0; }
        if (!remove_service(svc, running)) goto retained;
    } else {
        static union { QUERY_SERVICE_CONFIGA cfg; BYTE buf[4096]; } q;
        DWORD n;
        svc = OpenServiceA(scm, G7_SERVICE,
                           SERVICE_STOP | SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG | DELETE);
        if (!svc) {
            DWORD err = GetLastError();
            numbers("service=absent-or-inaccessible error=%lu", err);
            emit_error_hint(err);
            return 1;
        }
        if (!QueryServiceConfigA(svc, &q.cfg, sizeof q, &n) ||
            q.cfg.dwServiceType != SERVICE_KERNEL_DRIVER ||
            q.cfg.dwStartType != SERVICE_DEMAND_START ||
            lstrcmpiA(q.cfg.lpBinaryPathName, G7_IMAGE) ||
            lstrcmpA(q.cfg.lpDisplayName, G7_TITLE) ||
            !matching() || !remove_service(svc, 1))
            goto retained;
        result = 0;
    }
    CloseServiceHandle(svc);
    if (!delete_dst()) { line("cleanup=file-retained"); return 1; }
    line("cleanup=complete");
    return result;
retained:
    CloseServiceHandle(svc);
    line("cleanup=refused check the service and close all clients");
    return 1;
}

int g7ctl_run(int argc, WCHAR **argv) {
    GXP_OS_INFO os;
    gxp_os_query(&os);
    if (!gxp_os_is_supported_nt6(&os)) {
        line("unsupported OS");
        return 1;
    }
    numbers("NT=6.%lu.%lu SP%u arch=amd64", os.minor, os.build, (unsigned)os.sp_major);
    if (argc == 2 && !lstrcmpiW(argv[1], L"status")) {
        int rc = inspect();
        inspect_service_readonly();
        return rc;
    }
    if (argc != 2 ||
        (lstrcmpiW(argv[1], L"probe") &&
         lstrcmpiW(argv[1], L"start") &&
         lstrcmpiW(argv[1], L"stop"))) {
        line("G7CTL status | probe | start | stop");
        return 2;
    }
    g_is_wow64 = (int)os.is_wow64;
    if (!paths()) return 1;
    int start = lstrcmpiW(argv[1], L"stop") != 0;
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL,
                                   SC_MANAGER_CONNECT | (start ? SC_MANAGER_CREATE_SERVICE : 0));
    if (!scm) {
        DWORD err = GetLastError();
        numbers("scm=unavailable error=%lu", err);
        emit_error_hint(err);
        return 1;
    }
    int rc = manage(scm, start, !lstrcmpiW(argv[1], L"probe"));
    CloseServiceHandle(scm);
    return rc;
}

#ifndef G7_BRIDGE_HOST_TEST
void entry(void);
/* Emit a genuine DIR64 base relocation entry for DYNAMIC_BASE PE32+ ASLR. */
static const PVOID g_G7CtlRelocAnchor __attribute__((used)) = (PVOID)(ULONG_PTR)entry;

void entry(void) {
    int argc = 0;
    WCHAR **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) ExitProcess(2);
    int result = g7ctl_run(argc, argv);
    LocalFree(argv);
    ExitProcess((UINT)result);
}
#endif
