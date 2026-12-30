/* SPDX-License-Identifier: MIT
 * Glass7 Stage-1 Offline QEMU WinPE Helper for Windows bcdedit.exe.
 *
 * Runs ONLY inside a disposable offline QEMU TCG WinPE guest with a scratch
 * FAT16 volume containing \BCD_WORK\G7BCD.TAG and \BCD_WORK\BCD (copied from
 * boot media). Runs genuine Windows bcdedit.exe to enable standard supported
 * Test Signing on the WinPE OS loader entry, flushes logs, and shuts down.
 */
#define WINVER 0x0600
#define _WIN32_WINNT 0x0600
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stddef.h>

#define OSLOADER_GUID "{7619dcc9-fafe-11d9-b411-000476eba25f}"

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
    if (cap > 0) buf[0] = '\0';
}

static void sb_append(StrBuf *sb, const char *s) {
    while (*s && sb->len + 1 < sb->cap)
        sb->buf[sb->len++] = *s++;
    if (sb->cap > 0) sb->buf[sb->len] = '\0';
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
    if (sb->cap > 0) sb->buf[sb->len] = '\0';
}

static void write_str(HANDLE h, const char *s) {
    DWORD len = (DWORD)lstrlenA(s);
    DWORD total = 0;
    if (h == NULL || h == INVALID_HANDLE_VALUE) return;
    while (total < len) {
        DWORD done = 0;
        if (!WriteFile(h, s + total, len - total, &done, NULL) || done == 0)
            break;
        total += done;
    }
}

static BOOL file_exists(const char *path) {
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

static char find_scratch_drive(void) {
    char drv;
    char tag_path[32];
    char bcd_path[32];
    for (drv = 'C'; drv <= 'Z'; ++drv) {
        if (drv == 'X') continue;
        tag_path[0] = drv; tag_path[1] = ':'; tag_path[2] = '\0';
        lstrcatA(tag_path, "\\BCD_WORK\\G7BCD.TAG");
        bcd_path[0] = drv; bcd_path[1] = ':'; bcd_path[2] = '\0';
        lstrcatA(bcd_path, "\\BCD_WORK\\BCD");
        if (file_exists(tag_path) && file_exists(bcd_path))
            return drv;
    }
    return '\0';
}

static DWORD run_logged(const char *app, const char *cmd_ro, HANDLE hLog) {
    char cmd[512];
    StrBuf sb;
    SECURITY_ATTRIBUTES sa;
    HANDLE hRead = NULL, hWrite = NULL;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD rc = 255;

    sb_init(&sb, cmd, sizeof(cmd));
    sb_append(&sb, cmd_ro);

    zero_mem(&sa, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&hRead, &hWrite, &sa, 4096))
        return 251;
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    zero_mem(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = INVALID_HANDLE_VALUE;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;

    zero_mem(&pi, sizeof(pi));
    if (!CreateProcessA(app, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                        NULL, NULL, &si, &pi)) {
        CloseHandle(hRead);
        CloseHandle(hWrite);
        return 252;
    }
    CloseHandle(pi.hThread);
    CloseHandle(hWrite);

    for (;;) {
        BYTE buf[256];
        DWORD got = 0;
        if (!ReadFile(hRead, buf, sizeof(buf), &got, NULL) || got == 0)
            break;
        if (hLog != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(hLog, buf, got, &written, NULL);
        }
    }
    CloseHandle(hRead);
    WaitForSingleObject(pi.hProcess, 30000);
    GetExitCodeProcess(pi.hProcess, &rc);
    CloseHandle(pi.hProcess);
    return rc;
}

static void run_simple(const char *app, const char *cmd_ro, DWORD wait_ms) {
    char cmd[256];
    StrBuf sb;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    sb_init(&sb, cmd, sizeof(cmd));
    sb_append(&sb, cmd_ro);
    zero_mem(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    zero_mem(&pi, sizeof(pi));
    if (CreateProcessA(app, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                       NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        WaitForSingleObject(pi.hProcess, wait_ms);
        CloseHandle(pi.hProcess);
    }
}

void entry(void) {
    char sys_dir[MAX_PATH];
    char bcdedit[MAX_PATH + 32];
    char wpeinit[MAX_PATH + 32];
    char wpeutil[MAX_PATH + 32];
    char store[64];
    char log_path[64];
    char done_path[64];
    char cmd[512];
    char line[128];
    StrBuf sb;
    UINT n;
    char drv = '\0';
    int tries;
    HANDLE hLog = INVALID_HANDLE_VALUE;
    HANDLE hDone = INVALID_HANDLE_VALUE;
    HANDLE hVol = INVALID_HANDLE_VALUE;
    DWORD set_rc = 99;

    n = GetSystemDirectoryA(sys_dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        lstrcpyA(sys_dir, "X:\\Windows\\System32");
    }

    sb_init(&sb, bcdedit, sizeof(bcdedit));
    sb_append(&sb, sys_dir); sb_append(&sb, "\\bcdedit.exe");
    sb_init(&sb, wpeinit, sizeof(wpeinit));
    sb_append(&sb, sys_dir); sb_append(&sb, "\\wpeinit.exe");
    sb_init(&sb, wpeutil, sizeof(wpeutil));
    sb_append(&sb, sys_dir); sb_append(&sb, "\\wpeutil.exe");

    for (tries = 0; tries < 20 && drv == '\0'; ++tries) {
        drv = find_scratch_drive();
        if (drv != '\0') break;
        if (tries == 5)
            run_simple(wpeinit, wpeinit, 60000);
        Sleep(500);
    }

    if (drv != '\0') {
        store[0] = drv; store[1] = ':'; store[2] = '\0';
        lstrcatA(store, "\\BCD_WORK\\BCD");
        log_path[0] = drv; log_path[1] = ':'; log_path[2] = '\0';
        lstrcatA(log_path, "\\BCD_WORK\\BCDEDIT.LOG");
        done_path[0] = drv; done_path[1] = ':'; done_path[2] = '\0';
        lstrcatA(done_path, "\\BCD_WORK\\DONE.TXT");

        hLog = CreateFileA(log_path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
                           NULL);

        write_str(hLog, "=== BEFORE ===\r\n");
        sb_init(&sb, cmd, sizeof(cmd));
        sb_append(&sb, "\""); sb_append(&sb, bcdedit);
        sb_append(&sb, "\" /store \""); sb_append(&sb, store);
        sb_append(&sb, "\" /enum all");
        run_logged(bcdedit, cmd, hLog);

        write_str(hLog, "\r\n=== SET_TESTSIGNING ===\r\n");
        sb_init(&sb, cmd, sizeof(cmd));
        sb_append(&sb, "\""); sb_append(&sb, bcdedit);
        sb_append(&sb, "\" /store \""); sb_append(&sb, store);
        sb_append(&sb, "\" /set " OSLOADER_GUID " testsigning on");
        set_rc = run_logged(bcdedit, cmd, hLog);

        sb_init(&sb, line, sizeof(line));
        sb_append(&sb, "SET_RC="); sb_append_u32(&sb, set_rc); sb_append(&sb, "\r\n");
        write_str(hLog, line);

        write_str(hLog, "\r\n=== AFTER ===\r\n");
        sb_init(&sb, cmd, sizeof(cmd));
        sb_append(&sb, "\""); sb_append(&sb, bcdedit);
        sb_append(&sb, "\" /store \""); sb_append(&sb, store);
        sb_append(&sb, "\" /enum all");
        run_logged(bcdedit, cmd, hLog);

        write_str(hLog, "\r\n=== VERIFY_DEFAULT ===\r\n");
        sb_init(&sb, cmd, sizeof(cmd));
        sb_append(&sb, "\""); sb_append(&sb, bcdedit);
        sb_append(&sb, "\" /store \""); sb_append(&sb, store);
        sb_append(&sb, "\" /enum {default}");
        run_logged(bcdedit, cmd, hLog);

        if (hLog != INVALID_HANDLE_VALUE) {
            FlushFileBuffers(hLog);
            CloseHandle(hLog);
        }

        hDone = CreateFileA(done_path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
                            NULL);
        if (hDone != INVALID_HANDLE_VALUE) {
            sb_init(&sb, line, sizeof(line));
            sb_append(&sb, "DONE_RC="); sb_append_u32(&sb, set_rc); sb_append(&sb, "\r\n");
            write_str(hDone, line);
            FlushFileBuffers(hDone);
            CloseHandle(hDone);
        }

        /* Flush the scratch FAT volume before shutdown. */
        sb_init(&sb, line, sizeof(line));
        sb_append(&sb, "\\\\.\\");
        line[4] = drv; line[5] = ':'; line[6] = '\0';
        hVol = CreateFileA(line, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
        if (hVol != INVALID_HANDLE_VALUE) {
            FlushFileBuffers(hVol);
            CloseHandle(hVol);
        }
        Sleep(1000);
    }

    sb_init(&sb, cmd, sizeof(cmd));
    sb_append(&sb, "\""); sb_append(&sb, wpeutil); sb_append(&sb, "\" shutdown");
    run_simple(wpeutil, cmd, 30000);
    ExitProcess(set_rc);
}
