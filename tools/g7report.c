/* SPDX-License-Identifier: MIT
 * Public, fixed-schema COM1 report for a logged-in x64 test desktop.
 * Never forward command output, disk contents or network identifiers.
 */
#define WINVER 0x0600
#define _WIN32_WINNT 0x0600
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cpuid.h>
#include "gxp.h"
#include "gxp_boards.h"

__declspec(dllimport) LONG NTAPI RtlGetVersion(OSVERSIONINFOW *);
static HANDLE port;

/* Fixed lab markers still work before the OS has enumerated COM1. */
static void marker(unsigned leaf, DWORD build) {
    unsigned a, b, c, d;
    __cpuid_count(leaf, build, a, b, c, d);
}

static void emit(const char *s) {
    DWORD done = 0, n = (DWORD)lstrlenA(s);
    if (port == INVALID_HANDLE_VALUE) return;
    if (!WriteFile(port, s, n, &done, NULL) || done != n) {
        CloseHandle(port);
        port = INVALID_HANDLE_VALUE;
    }
}

static int query(HANDLE h, DWORD ioctl, void *data, DWORD size) {
    DWORD got = 0;
    return DeviceIoControl(h, ioctl, NULL, 0, data, size, &got, NULL) && got == size;
}

static DWORD required_smc_mask(DWORD fan_count, DWORD board_caps) {
    /* B_SOC (0x10) always; B_BATT (0x01) iff battery; B_F0 (0x40) iff >=1 fan; B_F1 (0x80) iff >=2 fans.
     * On J516c (2 fans + battery), this produces 0xD1 identically. */
    DWORD mask = 0x10u;
    if (board_caps & GXP_BOARD_CAP_BATTERY) mask |= 0x01u;
    if (fan_count >= 1u) mask |= 0x40u;
    if (fan_count >= 2u) mask |= 0x80u;
    return mask;
}

static DWORD sample(HANDLE h, DWORD req_mask) {
    DWORD words[8];
    if (!query(h, GXP_IOCTL_SMC, words, sizeof(words)) || words[0] != 0x4d533947 ||
        (words[1] & 0xffff) != 0x2001 || !words[2] || (words[2] & 1))
        return 0;
    if ((HIWORD(words[1]) & req_mask) != req_mask)
        return 0;
    if ((HIWORD(words[1]) & 0x01u) && LOBYTE(words[3]) > 100)
        return 0;
    return words[2];
}

void entry(void) {
    char line[160];
    OSVERSIONINFOW os = {0};
    SYSTEM_INFO sys;
    GXP_INFO info;
    GXP_BOARD_CAPS bcaps;
    DWORD touch[4], seq = 0, req_mask = 0xd1u;
    int identity = 0, smc = 0, trackpad = 0, trackpad_required = 1, shell;
    HANDLE h;
    HKEY mini;
    LONG mini_status;
    COMMTIMEOUTS limits = {0};
    os.dwOSVersionInfoSize = sizeof(os);
    if (RtlGetVersion(&os) != 0 || os.dwMajorVersion != 6 || os.dwMinorVersion > 3)
        ExitProcess(3);
    GetNativeSystemInfo(&sys);
    if (sys.wProcessorArchitecture != PROCESSOR_ARCHITECTURE_AMD64)
        ExitProcess(3);
    port = CreateFileW(L"\\\\.\\COM1", GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    limits.WriteTotalTimeoutConstant = 4000;
    if (port != INVALID_HANDLE_VALUE && !SetCommTimeouts(port, &limits)) {
        CloseHandle(port);
        port = INVALID_HANDLE_VALUE;
    }
    /* Some versions of WinPE own a shell window. Never count that as
       an installed desktop. Registry access failure is inconclusive. */
    mini_status = RegOpenKeyExW(HKEY_LOCAL_MACHINE,
        L"SYSTEM\\CurrentControlSet\\Control\\MiniNT", 0, KEY_QUERY_VALUE, &mini);
    if (mini_status == ERROR_SUCCESS) RegCloseKey(mini);
    shell = 0;
    if (mini_status == ERROR_FILE_NOT_FOUND) {
        for (int i = 0; i < 20 && !GetShellWindow(); ++i) Sleep(500);
        shell = GetShellWindow() != NULL;
    }
    if (shell) marker(0x4f473744u, os.dwBuildNumber);
    wsprintfA(line, "[G7LAB] NT=6.%lu build=%lu arch=x64 shell=%d display=%dx%d\r\n",
              os.dwMinorVersion, os.dwBuildNumber, shell,
              GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    emit(line);
    h = CreateFileA(GXP_PATH, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        wsprintfA(line, "[G7LAB] bridge_error=%lu\r\n", GetLastError());
        emit(line);
    } else {
        int caps_ok = 0;
        const GXP_BOARD_DESC *bd = NULL;
        DWORD fan_count = 2u, board_caps = GXP_BOARD_CAP_LAPTOP;
        if (query(h, GXP_IOCTL_INFO, &info, sizeof(info)) &&
            info.version == GXP_VERSION && info.size == sizeof(info)) {
            caps_ok = query(h, GXP_IOCTL_BOARD_CAPS, &bcaps, sizeof(bcaps)) &&
                      bcaps.version == GXP_VERSION && bcaps.size == sizeof(bcaps);
            identity = GxpBridgeBoardEx(info.chip, info.board, caps_ok ? bcaps.flags : 0u);
            bd = GxpLookupBoard(info.chip, info.board);
            if (caps_ok) {
                fan_count = bcaps.fan_count;
                board_caps = bcaps.board_caps;
            } else if (bd) {
                fan_count = (DWORD)bd->fan_count;
                board_caps = (DWORD)bd->board_caps;
            }
            req_mask = required_smc_mask(fan_count, board_caps);
            trackpad_required = ((board_caps & GXP_BOARD_CAP_TRACKPAD) != 0u) ? 1 : 0;
        }
        if (identity && (info.capabilities & GXP_CAP_SMC)) {
            seq = sample(h, req_mask);
            for (int i = 0; i < 12 && !smc; ++i) {
                DWORD next;
                Sleep(500);
                next = sample(h, req_mask);
                if (seq && next && next != seq) smc = 1;
                if (next) seq = next;
            }
        }
        if (identity && (info.capabilities & GXP_CAP_TRACKPAD))
            trackpad = query(h, GXP_IOCTL_TRACKPAD, touch, sizeof(touch)) &&
                       touch[0] == 0x50543947 && LOWORD(touch[1]) == 0x1001;
        CloseHandle(h);
    }
    wsprintfA(line, "[G7LAB] bridge=%d smc_live=%d trackpad_block=%d\r\n",
              identity, smc, trackpad);
    emit(line);
    if (smc) marker(0x4f473753u, os.dwBuildNumber);
    if (trackpad) marker(0x4f473754u, os.dwBuildNumber);
    emit("[G7LAB] END\r\n");
    if (port != INVALID_HANDLE_VALUE) CloseHandle(port);
    ExitProcess((shell || mini_status == ERROR_SUCCESS) && identity && smc &&
                (!trackpad_required || trackpad) ? 0 : 1);
}
