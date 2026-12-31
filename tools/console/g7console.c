// SPDX-License-Identifier: MIT
// COM1 diagnostics. Installed maintenance uses a separate, authenticated binary.
#define WINVER 0x0600
#define _WIN32_WINNT 0x0600
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

__declspec(dllimport) LONG NTAPI RtlGetVersion(OSVERSIONINFOW *);

static HANDLE port;
static DWORD build;

#ifndef G7_CONTROL
static DWORD checksum(const char *p, unsigned n)
{
    DWORD crc = ~0u;
    while (n--) {
        crc ^= (BYTE)*p++;
        for (int i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (0xedb88320u & -(crc & 1));
    }
    return ~crc;
}

#endif

static BOOL responsive(HWND w)
{
    DWORD_PTR result;
    return w && IsWindowVisible(w) &&
        SendMessageTimeoutW(w, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 150, &result);
}

static BOOL shell_ready(void)
{
    return GetShellWindow() && responsive(FindWindowA("Shell_TrayWnd", NULL));
}

static BOOL CALLBACK find_view(HWND w, LPARAM found)
{
    char name[64];
    if (GetClassNameA(w, name, sizeof(name)) &&
        !lstrcmpA(name, "SHELLDLL_DefView") && responsive(w)) {
        *(BOOL *)found = TRUE;
        return FALSE;
    }
    return TRUE;
}

// Only the disposable bench closes the window. Leave an installed desktop intact.
static void folder(char *out)
{
    WCHAR command[] = L"explorer.exe C:\\";
    STARTUPINFOW si = {0};
    PROCESS_INFORMATION process;
    DWORD start, visible = 0;
    si.cb = sizeof(si);
    if (!shell_ready() || FindWindowA("CabinetWClass", NULL)) {
        lstrcpyA(out, "busy=1");
        return;
    }
    start = GetTickCount();
    if (!CreateProcessW(L"C:\\Windows\\explorer.exe", command, NULL, NULL, FALSE, 0,
                        NULL, NULL, &si, &process)) {
        wsprintfA(out, "launch_error=%lu", GetLastError());
        return;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    while (GetTickCount() - start < 90000) {
        BOOL found = FALSE;
        Sleep(35);
        HWND w = FindWindowA("CabinetWClass", NULL);
        if (!w || !IsWindowVisible(w))
            continue;
        if (!visible)
            visible = GetTickCount() - start;
        EnumChildWindows(w, find_view, (LPARAM)&found);
        if (!found || !responsive(w))
            continue;
        DWORD elapsed = GetTickCount() - start;
#ifndef G7_CONTROL
        if (!FindWindowExA(NULL, w, "CabinetWClass", NULL))
            PostMessageW(w, WM_CLOSE, 0, 0);
        start = GetTickCount();
        while (IsWindow(w) && GetTickCount() - start < 10000)
            Sleep(10);
#endif
        wsprintfA(out, "visible_ms=%lu view_ms=%lu closed=%u", visible, elapsed, !IsWindow(w));
        return;
    }
    wsprintfA(out, "visible_ms=%lu timeout=1", visible);
}

static void status(char *out)
{
    SYSTEM_INFO cpu;
    MEMORYSTATUSEX mem = {0};
    mem.dwLength = sizeof(mem);
    GetSystemInfo(&cpu);
    if (!GlobalMemoryStatusEx(&mem)) {
        lstrcpyA(out, "memory_error=1");
        return;
    }
    wsprintfA(out, "build=%lu cpus=%lu tick_ms=%lu free_mib=%lu width=%d height=%d shell=%u folder=%u",
        build, cpu.dwNumberOfProcessors, GetTickCount(), (DWORD)(mem.ullAvailPhys >> 20),
        GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
        shell_ready(), !!FindWindowA("CabinetWClass", NULL));
}

static ULONGLONG ticks(FILETIME t)
{
    return ((ULONGLONG)t.dwHighDateTime << 32) | t.dwLowDateTime;
}

static void load(char *out)
{
    FILETIME i, k, u, i2, k2, u2;
    DWORD start = GetTickCount();
    lstrcpyA(out, "sample_error=1");
    if (!GetSystemTimes(&i, &k, &u))
        return;
    Sleep(1000);
    if (!GetSystemTimes(&i2, &k2, &u2))
        return;
    ULONGLONG idle = ticks(i2) - ticks(i), kernel = ticks(k2) - ticks(k), user = ticks(u2) - ticks(u);
    if (idle > kernel || !(kernel + user) || ticks(k2) < ticks(k) || ticks(u2) < ticks(u))
        return;
    wsprintfA(out, "interval_ms=%lu busy_pct=%u user_pct=%u", GetTickCount() - start,
              (unsigned)(100 * (kernel + user - idle) / (kernel + user)),
              (unsigned)(100 * user / (kernel + user)));
}

// Check the live DOS namespace. The offline PnP registry retains removed
// devices, so counting registry instances can report a phantom second disk.
static void storage(char *out)
{
    static const WCHAR *const names[] = {L"PhysicalDrive0", L"PhysicalDrive1", L"CdRom0"};
    WCHAR target[512];
    unsigned found[3];
    for (unsigned i = 0; i < 3; i++) {
        found[i] = QueryDosDeviceW(names[i], target, 512) != 0;
        if (!found[i]) {
            DWORD err = GetLastError();
            if (err != ERROR_FILE_NOT_FOUND) {
                wsprintfA(out, "storage_error=%lu", err);
                return;
            }
        }
    }
    wsprintfA(out, "disk0=%u disk1=%u cdrom0=%u", found[0], found[1], found[2]);
}

// The host chooses between two local channels. Never return event text,
// machine names, account SIDs or arbitrary insertion data.
static void events(char *out, BOOL system_log)
{
    // ReadEventLogW caps a single request at 0x7ffff bytes. Keep the
    // transfer small while fitting a full Vista/7 event.
    static DWORD buffer[65536 / sizeof(DWORD)];
    DWORD checked = 0, errors = 0, warnings = 0, err = 0;
    DWORD number = 0, id = 0, when = 0, level = 0;
    HANDLE log = OpenEventLogW(NULL, system_log ? L"System" : L"Application");
    if (!log) {
        wsprintfA(out, "log_error=%lu", GetLastError());
        return;
    }
    while (!err && checked < 256) {
        DWORD bytes, need;
        if (!ReadEventLogW(log, EVENTLOG_BACKWARDS_READ | EVENTLOG_SEQUENTIAL_READ,
                           0, buffer, sizeof(buffer), &bytes, &need)) {
            err = GetLastError();
            if (err == ERROR_HANDLE_EOF)
                err = 0;
            break;
        }
        if (!bytes || bytes > sizeof(buffer)) {
            err = ERROR_INVALID_DATA;
            break;
        }
        for (DWORD off = 0; off < bytes && checked < 256; ) {
            const EVENTLOGRECORD *row = (const EVENTLOGRECORD *)((BYTE *)buffer + off);
            if (bytes - off < sizeof(*row) || row->Length < sizeof(*row) ||
                row->Length > bytes - off || (row->Length & 3)) {
                err = ERROR_INVALID_DATA;
                break;
            }
            off += row->Length;
            checked++;
            if (row->EventType == EVENTLOG_ERROR_TYPE)
                errors++;
            else if (row->EventType == EVENTLOG_WARNING_TYPE)
                warnings++;
            else
                continue;
            if (!number) {
                number = row->RecordNumber;
                id = row->EventID & 0xffff;
                when = row->TimeGenerated;
                level = row->EventType;
            }
        }
    }
    CloseEventLog(log);
    if (err)
        wsprintfA(out, "log_error=%lu", err);
    else
        wsprintfA(out, "checked=%lu errors=%lu warnings=%lu record=%lu id=%lu unix=%lu type=%lu",
                  checked, errors, warnings, number, id, when, level);
}

static BOOL diagnostic(const char *cmd, char *result)
{
    if (!lstrcmpA(cmd, "ping"))
        wsprintfA(result, "protocol=1 build=%lu", build);
    else if (!lstrcmpA(cmd, "status"))
        status(result);
    else if (!lstrcmpA(cmd, "load"))
        load(result);
    else if (!lstrcmpA(cmd, "storage"))
        storage(result);
    else if (!lstrcmpA(cmd, "system"))
        events(result, TRUE);
    else if (!lstrcmpA(cmd, "application"))
        events(result, FALSE);
    else if (!lstrcmpA(cmd, "folder"))
        folder(result);
    else
        return FALSE;
    return TRUE;
}

#ifdef G7_CONTROL
#include "control.inc"
#else
static BOOL dispatch(char *line, unsigned n)
{
    // G7?0123ABCD verb CRC32. Validate the entire line before taking any action.
    char check[12], reply[256], result[160];
    if (n < 22 || line[0] != 'G' || line[1] != '7' || line[2] != '?' || line[11] != ' ')
        return TRUE;
    for (int i = 3; i < 11; i++)
        if (!(line[i] >= '0' && line[i] <= '9') && !(line[i] >= 'A' && line[i] <= 'F'))
            return TRUE;
    wsprintfA(check, " %08lX", checksum(line, n - 9));
    if (lstrcmpA(line + n - 9, check))
        return TRUE;
    line[n - 9] = line[11] = 0;
    const char *cmd = line + 12;
    BOOL done = FALSE;
    if (!lstrcmpA(cmd, "done")) {
        lstrcpyA(result, "done=1");
        done = TRUE;
    } else if (!diagnostic(cmd, result))
        lstrcpyA(result, "unknown=1");
    int len = wsprintfA(reply, "\nG7!%s %s", line + 3, result);
    len += wsprintfA(reply + len, " %08lX\n", checksum(reply + 1, len - 1));
    DWORD sent;
    if (!WriteFile(port, reply, len, &sent, NULL) || sent != (DWORD)len)
        ExitProcess(5);
    return !done;
}

#endif

void entry(void)
{
    OSVERSIONINFOW os = {0};
    DCB dcb = {0};
    COMMTIMEOUTS timeouts = {MAXDWORD, 0, 0, 0, 1500};
    os.dwOSVersionInfoSize = sizeof(os);
    if (RtlGetVersion(&os) || os.dwMajorVersion != 6 ||
        !(os.dwBuildNumber == 6002 || os.dwBuildNumber == 7601 || os.dwBuildNumber == 9600) ||
        GetFileAttributesW(L"C:\\Glass7\\G7LAB\\disposable.nt6") == INVALID_FILE_ATTRIBUTES)
        ExitProcess(2);
    build = os.dwBuildNumber;
    port = CreateFileW(L"\\\\.\\COM1", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (port == INVALID_HANDLE_VALUE)
        ExitProcess(3);
    dcb.DCBlength = sizeof(dcb);
    dcb.BaudRate = CBR_115200;
    dcb.ByteSize = 8;
    dcb.fBinary = TRUE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    if (!SetCommState(port, &dcb) || !SetCommTimeouts(port, &timeouts) ||
        !PurgeComm(port, PURGE_RXCLEAR))
        ExitProcess(4);
#ifdef G7_CONTROL
    control_start();
    static char line[1280];
    char buf[256];
#else
    char line[48], buf[64];
#endif
    unsigned used = 0;
#ifdef G7_CONTROL
    for (;;) {
#else
    DWORD start = GetTickCount();
    while (GetTickCount() - start < 300000) {
#endif
        DWORD got;
        if (!ReadFile(port, buf, sizeof(buf), &got, NULL))
            ExitProcess(6);
        if (!got)
            Sleep(10);
        for (DWORD i = 0; i < got; i++) {
            char b = buf[i];
            if (b == '\n') {
                if (used && used < sizeof(line)) {
                    line[used] = 0;
                    if (!dispatch(line, used)) {
                        Sleep(250);
                        CloseHandle(port);
                        ExitProcess(0);
                    }
                }
                used = 0;
            } else if (b < ' ' || b > '~' || used >= sizeof(line) - 1) {
                used = sizeof(line);
            } else {
                line[used++] = b;
            }
        }
    }
    CloseHandle(port);
    ExitProcess(7);
}
