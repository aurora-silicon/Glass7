// SPDX-License-Identifier: MIT
// Paired, foreground maintenance for an offline Windows installation.
// Windows CNG validates every command and signs replies. A fresh challenge
// is consumed before performing any action. Never turn a frame into a shell,
// keystroke, file name or arbitrary device path.
#include <bcrypt.h>
#include "display_update.h"

#define HOME_DIR L"C:\\Program Files\\Glass7 Control\\"
static BYTE key[32];
static BCRYPT_ALG_HANDLE algorithm;
static char challenge[33];
static DWORD issued;
static const char digits[] = "0123456789abcdef";

static void encode(char *out, const BYTE *in, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        *out++ = digits[in[i] >> 4];
        *out++ = digits[in[i] & 15];
    }
    *out = 0;
}

static BOOL decode(BYTE *out, const char *in, unsigned n)
{
    unsigned value = 0;
    for (unsigned i = 0; i < 2 * n; ++i) {
        unsigned c = (unsigned char)in[i];
        if (c >= '0' && c <= '9') value = (value << 4) | (c - '0');
        else if (c >= 'a' && c <= 'f') value = (value << 4) | (c - 'a' + 10);
        else return FALSE;
        if (i & 1) out[i / 2] = (BYTE)value;
    }
    return TRUE;
}

static void mac(char *dst, char *data, unsigned length)
{
    BCRYPT_HASH_HANDLE h;
    BYTE digest[32];
    static BYTE object[2048];
    if (BCryptCreateHash(algorithm, &h, object, sizeof(object), key, sizeof(key), 0) ||
        BCryptHashData(h, (BYTE *)data, length, 0) ||
        BCryptFinishHash(h, digest, sizeof(digest), 0) || BCryptDestroyHash(h))
        ExitProcess(8);
    encode(dst, digest, sizeof(digest));
}

static void next_challenge(void)
{
    BYTE nonce[16];
    if (BCryptGenRandom(NULL, nonce, sizeof(nonce), BCRYPT_USE_SYSTEM_PREFERRED_RNG))
        ExitProcess(9);
    encode(challenge, nonce, sizeof(nonce));
    issued = GetTickCount();
}

static void control_start(void)
{
    HANDLE f = CreateFileW(HOME_DIR L"pair.bin", GENERIC_READ, 0, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    DWORD got;
    LARGE_INTEGER size;
    if (f == INVALID_HANDLE_VALUE || !GetFileSizeEx(f, &size) || size.QuadPart != sizeof(key) ||
        !ReadFile(f, key, sizeof(key), &got, NULL) || got != sizeof(key))
        ExitProcess(10);
    CloseHandle(f);
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, NULL,
                                    BCRYPT_ALG_HANDLE_HMAC_FLAG))
        ExitProcess(11);
    next_challenge();
    SetConsoleTitleW(L"Glass7 USB maintenance - close to disconnect");
    static const char notice[] = "Paired USB maintenance is active. Close this window to disconnect.\r\n";
    WriteConsoleA(GetStdHandle(STD_OUTPUT_HANDLE), notice, sizeof(notice)-1, &got, NULL);
}

static BOOL shutdown_privilege(void)
{
    HANDLE token;
    TOKEN_PRIVILEGES tp = {0};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token)) return FALSE;
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    BOOL ok = LookupPrivilegeValueW(NULL, L"SeShutdownPrivilege", &tp.Privileges[0].Luid) &&
        AdjustTokenPrivileges(token, FALSE, &tp, 0, NULL, NULL) && GetLastError() == ERROR_SUCCESS;
    CloseHandle(token);
    return ok;
}

// A single, bounded, in-memory package. Each frame authenticates its offset
// and bytes. Only these four file names may be staged in the protected folder.
static BYTE package[1024 * 1024];
static DWORD sizes[4], total, received;
static const WCHAR *const paths[4] = {
    HOME_DIR L"Display\\g7vbe.inf", HOME_DIR L"Display\\g7vbe.cat",
    HOME_DIR L"Display\\g7vbe.sys", HOME_DIR L"Display\\g7disp.dll"
};

static BOOL store_package(void)
{
    DWORD pos = 0;
    DWORD attrs = GetFileAttributesW(HOME_DIR L"Display");
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) ||
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return FALSE;
    for (int i = 0; i < 4; ++i) {
        // Never follow a link or truncate an existing hard-linked file.
        if (!DeleteFileW(paths[i]) && GetLastError() != ERROR_FILE_NOT_FOUND) return FALSE;
        HANDLE f = CreateFileW(paths[i], GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f == INVALID_HANDLE_VALUE) return FALSE;
        DWORD count;
        BOOL ok = WriteFile(f, package + pos, sizes[i], &count, NULL) &&
                  count == sizes[i] && FlushFileBuffers(f);
        CloseHandle(f);
        if (!ok) return FALSE;
        pos += sizes[i];
    }
    return TRUE;
}

static BOOL prefix(const char *text, const char *start)
{
    while (*start)
        if (*text++ != *start++) return FALSE;
    return TRUE;
}

static void transfer(const char *cmd, char *result)
{
    unsigned n = lstrlenA(cmd);
    lstrcpyA(result, "rejected=1");
    if (n == 38 && prefix(cmd, "begin ")) {
        total = received = 0;
        if (!decode((BYTE *)sizes, cmd + 6, sizeof(sizes))) return;
        DWORD sum = 0;
        for (int i = 0; i < 4; ++i) {
            if (!sizes[i] || sizes[i] > sizeof(package) - sum) return;
            sum += sizes[i];
        }
        total = sum;
        wsprintfA(result, "size=%lu", total);
    } else if (n > 13 && prefix(cmd, "part ") && total && (n & 1)) {
        DWORD offset, bytes = (n - 13) / 2;
        if (!decode((BYTE *)&offset, cmd + 5, 4) || offset != received || bytes > total - received ||
            !decode(package + received, cmd + 13, bytes)) return;
        received += bytes;
        wsprintfA(result, "received=%lu", received);
    } else if (!lstrcmpA(cmd, "install") && total && received == total) {
        total = received = 0;
        if (store_package()) display_update(result);
        else lstrcpyA(result, "stage_error=1");
    }
}

static BOOL same_tag(const char *a, const char *b)
{
    volatile unsigned diff = 0;
    for (unsigned i = 0; i < 64; ++i) diff |= a[i] ^ b[i];
    return diff == 0;
}

static BOOL dispatch(char *line, unsigned n)
{
    static char reply[384], previous[65];
    static DWORD length;
    BYTE id[16];
    char tag[65], result[160];
    BOOL restart = FALSE;
    if (n < 36 || line[0] != 'G' || line[1] != '7' || line[3] != ' ' ||
        !decode(id, line + 4, sizeof(id))) return TRUE;
    if (line[2] == 'H' && n == 36) {
        next_challenge();
        lstrcpyA(result, "protocol=2");
    } else {
        if (n < 136 || line[2] != 'C' || line[36] != ' ' || line[69] != ' ' ||
            line[n - 65] != ' ') return TRUE;
        mac(tag, line, n - 65);
        if (!same_tag(tag, line + n - 64)) return TRUE;
        if (same_tag(tag, previous)) goto resend;
        line[69] = line[n - 65] = 0;
        if (GetTickCount() - issued > 180000 || lstrcmpA(challenge, line + 37)) return TRUE;
        next_challenge();
        lstrcpyA(previous, tag);
        const char *cmd = line + 70;
        if (!lstrcmpA(cmd, "ping")) wsprintfA(result, "protocol=2 build=%lu", build);
        else if (!lstrcmpA(cmd, "display")) display_status(result);
        else if (!lstrcmpA(cmd, "restart")) {
            restart = shutdown_privilege();
            wsprintfA(result, "restart=%u", restart);
        } else if (!diagnostic(cmd, result)) transfer(cmd, result);
    }
    line[36] = 0;
    length = wsprintfA(reply, "\nG7R %s %s %s", line + 4, challenge, result);
    mac(tag, reply + 1, length - 1);
    length += wsprintfA(reply + length, " %s\n", tag);
    if (line[2] == 'H') previous[0] = 0;
resend:
    DWORD sent;
    if (!WriteFile(port, reply, length, &sent, NULL) || sent != length) return TRUE;
    if (restart) {
        Sleep(1250);
        ExitWindowsEx(EWX_REBOOT, SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_FLAG_PLANNED);
    }
    return TRUE;
}
