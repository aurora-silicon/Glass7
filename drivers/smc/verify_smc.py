#!/usr/bin/env python3
"""PE32+ NT 6.0-6.3 binary audit and host-emulated E2E verifier for Glass7 G7SMC.EXE.

Audits the cross-built AMD64 PE32+ executable directly:
- PE32+ headers (AMD64, 0x020B, zero timestamp, OS/Subsystem 6.0, Windows CUI,
  DYNAMIC_BASE|NX_COMPAT, HIGH_ENTROPY_VA clear, valid CheckSum, zero W+X)
- Non-empty DIR64 .reloc and AMD64 .pdata (UNWIND_INFO version 1)
- Embedded .rsrc RT_MANIFEST (NT 6.x compatibility <supportedOS> GUIDs, amd64,
  asInvoker, zero Win10 GUID) and RT_VERSION (VS_FIXEDFILEINFO VOS_NT_WINDOWS32)
- Strict Windows Vista SP2 static import allowlist (zero CRT, zero Win7+/8+
  APIs, zero identity/registry/hook/input-injection APIs)
- Disassembly & binary scan (zero port I/O, zero privileged ops, zero BIOS
  physical addresses, exact GXP_PATH from active gxp.h)
- Deterministic dual-build SHA-256 verification

Also compiles and executes g7smc.c against the active gxp.h in a simulated
NT 6.0-6.3 AMD64 Win32 & bridge harness covering Vista SP2, Windows 7 SP1,
Windows 8.1, Win8.1 version-lie cross-checking, Win10/XP/Server
rejection, bounded /probe live power semantics, separate input availability,
all G9SM/G9TP failure modes, privacy zero-leak guarantees, and tray/GUI lifecycle.
"""

from __future__ import annotations

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

DIR = Path(__file__).resolve().parent
SRC = DIR / "g7smc.c"
MANIFEST_SRC = DIR / "g7smc.manifest"
RC_SRC = DIR / "g7smc.rc"

# Strict Windows Vista SP2 (NT 6.0) AMD64 static export allowlist.
# Excludes all CRT/UCRT DLLs, api-ms-win-*, Win7+/8+-only APIs, identity/registry
# APIs, and input-hook/injection APIs.
VISTA_SP2_X64_EXPORTS = {
    "KERNEL32.dll": {
        "CloseHandle",
        "CreateFileA",
        "DeviceIoControl",
        "ExitProcess",
        "FlushFileBuffers",
        "FreeConsole",
        "GetCommandLineA",
        "GetLastError",
        "GetModuleHandleA",
        "GetProcAddress",
        "GetStdHandle",
        "GetSystemInfo",
        "GetSystemPowerStatus",
        "GetTickCount64",
        "GetVersionExA",
        "SetConsoleCtrlHandler",
        "SetLastError",
        "Sleep",
        "WriteFile",
    },
    "USER32.dll": {
        "AdjustWindowRectEx",
        "AppendMenuA",
        "BeginPaint",
        "CreateIcon",
        "CreatePopupMenu",
        "CreateWindowExA",
        "DefWindowProcA",
        "DestroyIcon",
        "DestroyMenu",
        "DestroyWindow",
        "DispatchMessageA",
        "DrawTextA",
        "EndPaint",
        "FillRect",
        "FindWindowA",
        "FrameRect",
        "GetClientRect",
        "GetCursorPos",
        "GetKeyboardType",
        "GetMessageA",
        "GetSystemMetrics",
        "InvalidateRect",
        "IsWindowVisible",
        "KillTimer",
        "LoadCursorA",
        "LoadIconA",
        "PostMessageA",
        "PostQuitMessage",
        "RegisterClassA",
        "RegisterWindowMessageA",
        "SetForegroundWindow",
        "SetTimer",
        "SetWindowTextA",
        "ShowWindow",
        "TrackPopupMenu",
        "TranslateMessage",
        "UpdateWindow",
    },
    "GDI32.dll": {
        "CreateSolidBrush",
        "DeleteObject",
        "GetStockObject",
        "SelectObject",
        "SetBkMode",
        "SetTextColor",
    },
    "SHELL32.dll": {
        "Shell_NotifyIconA",
    },
}

EXPECTED_OS_GUIDS = {
    "{e2011457-1546-43c5-a5fe-008deee3d3f0}",  # Windows Vista (6.0)
    "{35138b9a-5d96-4fbd-8e2d-a2440225f93a}",  # Windows 7 (6.1)
    "{4a2f28e3-53b9-4441-ba9c-d69d4a4a6e38}",  # Windows 8 (6.2)
    "{1f676c76-80e1-4239-95bb-83d0f6d0da78}",  # Windows 8.1 (6.3)
}

E2E_HARNESS_C = r'''
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Minimal NT 6.0-6.3 AMD64 Win32 surface for host E2E of g7smc.c ---- */
#define G7SMC_HOST_TEST 1

typedef uint8_t   BYTE;
typedef uint16_t  WORD;
typedef uint16_t  WCHAR;
typedef uint32_t  DWORD;
typedef uint32_t  ULONG;
typedef uint64_t  ULONGLONG;
typedef int32_t   LONG;
typedef uint32_t  UINT;
typedef int       BOOL;
typedef uintptr_t UINT_PTR;
typedef intptr_t  INT_PTR;
typedef intptr_t  LONG_PTR;
typedef uintptr_t WPARAM;
typedef intptr_t  LPARAM;
typedef intptr_t  LRESULT;
typedef void     *PVOID;
typedef void     *HANDLE;
typedef void     *HWND;
typedef void     *HINSTANCE;
typedef void     *HMODULE;
typedef void    (*FARPROC)(void);
#define VOID void
typedef void     *HDC;
typedef void     *HICON;
typedef void     *HCURSOR;
typedef void     *HBRUSH;
typedef void     *HFONT;
typedef void     *HGDIOBJ;
typedef void     *HMENU;
typedef DWORD     COLORREF;
typedef LRESULT (*WNDPROC)(HWND, UINT, WPARAM, LPARAM);
typedef BOOL    (*PHANDLER_ROUTINE)(DWORD);

#define WINAPI
#define CALLBACK
#define TRUE  1
#define FALSE 0
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define FIELD_OFFSET(type, field) ((DWORD)offsetof(type, field))
#define RGB(r,g,b) ((COLORREF)(((BYTE)(r)) | ((WORD)((BYTE)(g)) << 8) | (((DWORD)(BYTE)(b)) << 16)))

#define GENERIC_READ            0x80000000u
#define GENERIC_WRITE           0x40000000u
#define FILE_SHARE_READ         0x00000001u
#define FILE_SHARE_WRITE        0x00000002u
#define CREATE_ALWAYS           2u
#define OPEN_EXISTING           3u
#define FILE_ATTRIBUTE_NORMAL   0x00000080u

#define STD_OUTPUT_HANDLE       ((DWORD)-11)
#define STD_ERROR_HANDLE        ((DWORD)-12)

#define ERROR_SUCCESS           0u
#define ERROR_FILE_NOT_FOUND    2u
#define ERROR_PATH_NOT_FOUND    3u
#define ERROR_ACCESS_DENIED     5u
#define ERROR_NOT_READY         21u
#define ERROR_CRC               23u
#define ERROR_WRITE_FAULT       29u
#define ERROR_GEN_FAILURE       31u
#define ERROR_NOT_SUPPORTED     50u

#define VER_PLATFORM_WIN32_WINDOWS 1u
#define VER_PLATFORM_WIN32_NT      2u
#define VER_NT_WORKSTATION         1u
#define VER_NT_DOMAIN_CONTROLLER   2u
#define VER_NT_SERVER              3u
#define PROCESSOR_ARCHITECTURE_INTEL 0u
#define PROCESSOR_ARCHITECTURE_AMD64 9u

#define CTRL_C_EVENT            0u
#define CTRL_BREAK_EVENT        1u

#define CS_VREDRAW              0x0001u
#define CS_HREDRAW              0x0002u
#define WS_OVERLAPPED           0x00000000u
#define WS_CAPTION              0x00C00000u
#define WS_SYSMENU              0x00080000u
#define WS_MINIMIZEBOX          0x00020000u
#define SW_HIDE                 0
#define SW_SHOWNORMAL           1
#define SW_RESTORE              9
#define SM_CXSCREEN             0
#define SM_CYSCREEN             1
#define SM_MOUSEPRESENT         19
#define SM_CMOUSEBUTTONS        43
#define SM_MOUSEWHEELPRESENT    75
#define IDI_APPLICATION         ((const char *)(uintptr_t)32512u)
#define IDC_ARROW               ((const char *)(uintptr_t)32512u)
#define DEFAULT_GUI_FONT        17
#define SYSTEM_FONT             13
#define TRANSPARENT             1
#define DT_LEFT                 0x0000u
#define DT_CENTER               0x0001u
#define DT_VCENTER              0x0004u
#define DT_SINGLELINE           0x0020u

#define WM_CREATE               0x0001u
#define WM_DESTROY              0x0002u
#define WM_PAINT                0x000Fu
#define WM_CLOSE                0x0010u
#define WM_QUERYENDSESSION      0x0011u
#define WM_QUIT                 0x0012u
#define WM_ERASEBKGND           0x0014u
#define WM_ENDSESSION           0x0016u
#define WM_COMMAND              0x0111u
#define WM_TIMER                0x0113u
#define WM_LBUTTONUP            0x0202u
#define WM_RBUTTONUP            0x0205u
#define WM_POWERBROADCAST       0x0218u
#define WM_APP                  0x8000u

#define NIM_ADD                 0x00000000u
#define NIM_MODIFY              0x00000001u
#define NIM_DELETE              0x00000002u
#define NIF_MESSAGE             0x00000001u
#define NIF_ICON                0x00000002u
#define NIF_TIP                 0x00000004u

#define MF_STRING               0x00000000u
#define MF_SEPARATOR            0x00000800u
#define TPM_RIGHTBUTTON         0x0002u
#define TPM_BOTTOMALIGN         0x0020u
#define TPM_NONOTIFY            0x0080u
#define TPM_RETURNCMD           0x0100u

typedef struct { LONG left, top, right, bottom; } RECT;
typedef struct { LONG x, y; } POINT;
typedef struct { DWORD Data1; WORD Data2, Data3; BYTE Data4[8]; } GUID;
typedef struct {
    DWORD dwOSVersionInfoSize, dwMajorVersion, dwMinorVersion, dwBuildNumber, dwPlatformId;
    char  szCSDVersion[128];
} OSVERSIONINFOA;
typedef struct {
    DWORD dwOSVersionInfoSize, dwMajorVersion, dwMinorVersion, dwBuildNumber, dwPlatformId;
    char  szCSDVersion[128];
    WORD  wServicePackMajor, wServicePackMinor, wSuiteMask;
    BYTE  wProductType, wReserved;
} OSVERSIONINFOEXA;
typedef struct {
    DWORD dwOSVersionInfoSize, dwMajorVersion, dwMinorVersion, dwBuildNumber, dwPlatformId;
    WCHAR szCSDVersion[128];
    WORD  wServicePackMajor, wServicePackMinor, wSuiteMask;
    BYTE  wProductType, wReserved;
} RTL_OSVERSIONINFOEXW;
typedef struct {
    WORD  wProcessorArchitecture, wReserved;
    DWORD dwPageSize;
    void *lpMinimumApplicationAddress, *lpMaximumApplicationAddress;
    DWORD dwActiveProcessorMask, dwNumberOfProcessors, dwProcessorType, dwAllocationGranularity;
    WORD  wProcessorLevel, wProcessorRevision;
} SYSTEM_INFO, *LPSYSTEM_INFO;
typedef struct {
    BYTE  ACLineStatus, BatteryFlag, BatteryLifePercent, Reserved1;
    DWORD BatteryLifeTime, BatteryFullLifeTime;
} SYSTEM_POWER_STATUS;
typedef struct {
    UINT      style;
    WNDPROC   lpfnWndProc;
    int       cbClsExtra, cbWndExtra;
    HINSTANCE hInstance;
    HICON     hIcon;
    HCURSOR   hCursor;
    HBRUSH    hbrBackground;
    const char *lpszMenuName;
    const char *lpszClassName;
} WNDCLASSA;
typedef struct {
    HWND   hwnd;
    UINT   message;
    WPARAM wParam;
    LPARAM lParam;
    DWORD  time;
    POINT  pt;
} MSG;
typedef struct {
    HDC  hdc;
    BOOL fErase;
    RECT rcPaint;
    BOOL fRestore, fIncUpdate;
    BYTE rgbReserved[32];
} PAINTSTRUCT;
typedef struct {
    DWORD cbSize;
    HWND  hWnd;
    UINT  uID;
    UINT  uFlags;
    UINT  uCallbackMessage;
    HICON hIcon;
    char  szTip[128];
    DWORD dwState, dwStateMask;
    char  szInfo[256];
    union { UINT uTimeout; UINT uVersion; } u;
    char  szInfoTitle[64];
    DWORD dwInfoFlags;
    GUID  guidItem;
    HICON hBalloonIcon;
} NOTIFYICONDATAA;

/* ---- Forward declarations of Win32 stubs ---- */
static DWORD GetLastError(void);
static void  SetLastError(DWORD err);
static ULONGLONG GetTickCount64(void);
static void  Sleep(DWORD ms);
static HANDLE GetStdHandle(DWORD id);
static BOOL  WriteFile(HANDLE h, const void *buf, DWORD len, DWORD *written, void *ov);
static BOOL  FlushFileBuffers(HANDLE h);
static BOOL  CloseHandle(HANDLE h);
static HANDLE CreateFileA(const char *path, DWORD access, DWORD share, void *sa,
                          DWORD disp, DWORD flags, HANDLE tmpl);
static BOOL  DeviceIoControl(HANDLE h, DWORD code, void *inb, DWORD inl,
                             void *outb, DWORD outl, DWORD *ret, void *ov);
static BOOL  GetVersionExA(OSVERSIONINFOA *vi);
static void  GetSystemInfo(SYSTEM_INFO *si);
static BOOL  GetSystemPowerStatus(SYSTEM_POWER_STATUS *sps);
static BOOL  SetConsoleCtrlHandler(PHANDLER_ROUTINE fn, BOOL add);
static BOOL  FreeConsole(void);
static const char *GetCommandLineA(void);
static void  ExitProcess(UINT code) __attribute__((noreturn));
static HMODULE GetModuleHandleA(const char *name);
static FARPROC GetProcAddress(HMODULE mod, const char *name);
static int   GetSystemMetrics(int idx);
static int   GetKeyboardType(int type_flag);
static HICON LoadIconA(HINSTANCE hi, const char *name);
static HCURSOR LoadCursorA(HINSTANCE hi, const char *name);
static HICON CreateIcon(HINSTANCE hi, int w, int h, BYTE planes, BYTE bpp,
                        const BYTE *and_bits, const BYTE *xor_bits);
static BOOL  DestroyIcon(HICON icon);
static WORD  RegisterClassA(const WNDCLASSA *wc);
static BOOL  AdjustWindowRectEx(RECT *r, DWORD st, BOOL menu, DWORD ex);
static HWND  CreateWindowExA(DWORD ex, const char *cls, const char *title, DWORD st,
                             int x, int y, int w, int h, HWND parent, HMENU menu,
                             HINSTANCE hi, void *param);
static HWND  FindWindowA(const char *cls, const char *title);
static BOOL  ShowWindow(HWND hw, int cmd);
static BOOL  UpdateWindow(HWND hw);
static BOOL  IsWindowVisible(HWND hw);
static BOOL  SetForegroundWindow(HWND hw);
static BOOL  SetWindowTextA(HWND hw, const char *txt);
static BOOL  InvalidateRect(HWND hw, const RECT *r, BOOL erase);
static BOOL  DestroyWindow(HWND hw);
static UINT_PTR SetTimer(HWND hw, UINT_PTR id, UINT ms, void *fn);
static BOOL  KillTimer(HWND hw, UINT_PTR id);
static UINT  RegisterWindowMessageA(const char *name);
static BOOL  PostMessageA(HWND hw, UINT msg, WPARAM wp, LPARAM lp);
static void  PostQuitMessage(int code);
static BOOL  GetMessageA(MSG *m, HWND hw, UINT minm, UINT maxm);
static BOOL  TranslateMessage(const MSG *m);
static LRESULT DispatchMessageA(const MSG *m);
static LRESULT DefWindowProcA(HWND hw, UINT msg, WPARAM wp, LPARAM lp);
static HDC   BeginPaint(HWND hw, PAINTSTRUCT *ps);
static BOOL  EndPaint(HWND hw, const PAINTSTRUCT *ps);
static BOOL  GetClientRect(HWND hw, RECT *r);
static HGDIOBJ GetStockObject(int id);
static HGDIOBJ SelectObject(HDC hdc, HGDIOBJ obj);
static int   SetBkMode(HDC hdc, int mode);
static COLORREF SetTextColor(HDC hdc, COLORREF c);
static HBRUSH CreateSolidBrush(COLORREF c);
static BOOL  DeleteObject(HGDIOBJ o);
static int   FillRect(HDC hdc, const RECT *r, HBRUSH br);
static int   FrameRect(HDC hdc, const RECT *r, HBRUSH br);
static int   DrawTextA(HDC hdc, const char *s, int len, RECT *r, UINT fmt);
static HMENU CreatePopupMenu(void);
static BOOL  AppendMenuA(HMENU m, UINT flags, UINT_PTR id, const char *txt);
static BOOL  DestroyMenu(HMENU m);
static BOOL  GetCursorPos(POINT *pt);
static BOOL  TrackPopupMenu(HMENU m, UINT flags, int x, int y, int rsv, HWND hw, const RECT *r);
static BOOL  Shell_NotifyIconA(DWORD msg, NOTIFYICONDATAA *nid);

/* Include the real Glass7 g7smc.c directly! */
#include "g7smc.c"

/* ---- Simulated NT 6.0-6.3 AMD64 kernel & Win32 environment ---- */
#define SIM_H_STDOUT  ((HANDLE)(uintptr_t)0x101u)
#define SIM_H_STDERR  ((HANDLE)(uintptr_t)0x102u)
#define SIM_H_BRIDGE  ((HANDLE)(uintptr_t)0x201u)
#define SIM_H_FILE    ((HANDLE)(uintptr_t)0x301u)
#define SIM_H_NTDLL   ((HMODULE)(uintptr_t)0x401u)
#define SIM_HWND_MAIN ((HWND)(uintptr_t)0x501u)
#define SIM_HWND_TRAY ((HWND)(uintptr_t)0x502u)
#define SIM_HWND_EXIST ((HWND)(uintptr_t)0x503u)

typedef struct {
    int   fail;
    DWORD err;
    DWORD ret_len;
    BYTE  data[32];
} SimSmcResp;

typedef struct {
    UINT   msg;
    WPARAM wp;
    LPARAM lp;
    DWORD  advance_ms;
    int    set_drv_present;
    int    reset_tray_flag;
} SimGuiEvt;

static jmp_buf     g_exit_jmp;
static UINT        g_exit_code;
static const char *g_sim_cmdline;
static DWORD       g_last_err;
static ULONGLONG   g_tick_ms;

/* Simulated OS versions (RtlGetVersion vs GetVersionExA independently configurable!) */
static DWORD g_rtl_plat, g_rtl_maj, g_rtl_min, g_rtl_build;
static WORD  g_rtl_sp_maj, g_rtl_sp_min;
static BYTE  g_rtl_prod;
static int   g_rtl_available;

static DWORD g_vex_plat, g_vex_maj, g_vex_min, g_vex_build;
static WORD  g_vex_sp_maj, g_vex_sp_min;
static BYTE  g_vex_prod;
static char  g_vex_csd[128];

static WORD  g_sim_arch;

/* Simulated bridge state */
static int   g_drv_present;
static DWORD g_drv_open_err;
static int   g_drv_open_calls;
static int   g_drv_open_handles;
static int   g_drv_contract_violations;
static int   g_smc_ioctl_calls;
static int   g_info_ioctl_calls;
static int   g_tp_ioctl_calls;

static int      g_info_ok;
static DWORD    g_info_err;
static GXP_INFO g_info_resp;

static int   g_tp_fail;
static DWORD g_tp_err;
static DWORD g_tp_len;
static BYTE  g_tp_raw[16];

static SimSmcResp g_smc_queue[32];
static int        g_smc_q_len;
static int        g_smc_q_idx;

/* Simulated Win32 power & input */
static int                 g_win32_sps_ok;
static SYSTEM_POWER_STATUS g_win32_sps;
static int g_mouse_present, g_mouse_buttons, g_mouse_wheel, g_kbd_type;

/* Simulated stdout/stderr/file */
static char  g_stdout_buf[32768];
static DWORD g_stdout_len;
static char  g_stderr_buf[4096];
static DWORD g_stderr_len;
static char  g_file_buf[32768];
static DWORD g_file_len;
static char  g_file_path[260];
static int   g_file_open_handles;
static int   g_file_write_fail;

/* Simulated GUI / tray state */
static WNDPROC g_wndproc;
static int     g_free_console_calls;
static int     g_existing_window;
static int     g_existing_restored;
static int     g_taskbar_exists;
static UINT    g_taskbar_msg = 0xC123u;
static int     g_win_visible;
static int     g_win_destroyed;
static int     g_quit_posted;
static char    g_win_title[128];
static int     g_paint_calls;
static int     g_timer_active;
static int     g_timer_killed;
static int     g_defwnd_pbt_calls;
static int     g_icons_created;
static int     g_icons_destroyed;
static int     g_tray_active;
static int     g_tray_add_calls;
static int     g_tray_mod_calls;
static int     g_tray_del_calls;
static DWORD   g_tray_last_cbsize;
static char    g_tray_last_tip[128];
static int     g_tray_tip_overflow;
static UINT    g_menu_return_cmd;
static SimGuiEvt g_gui_evts[32];
static int       g_gui_evt_len;
static int       g_gui_evt_idx;

static void make_g9sm(BYTE out[32], DWORD seq, WORD valid,
                      BYTE batt, BYTE ext, BYTE chg, BYTE pol,
                      int16_t soc, int16_t btmp,
                      WORD f0, WORD f1, WORD f0m, WORD f1m) {
    memset(out, 0, 32);
    out[0] = 'G'; out[1] = '9'; out[2] = 'S'; out[3] = 'M';
    out[4] = 1u; out[5] = 32u;
    out[6] = (BYTE)(valid & 0xFFu); out[7] = (BYTE)(valid >> 8);
    out[8]  = (BYTE)(seq & 0xFFu);
    out[9]  = (BYTE)((seq >> 8) & 0xFFu);
    out[10] = (BYTE)((seq >> 16) & 0xFFu);
    out[11] = (BYTE)((seq >> 24) & 0xFFu);
    out[12] = batt; out[13] = ext; out[14] = chg; out[15] = pol;
    out[16] = (BYTE)((uint16_t)soc & 0xFFu);  out[17] = (BYTE)((uint16_t)soc >> 8);
    out[18] = (BYTE)((uint16_t)btmp & 0xFFu); out[19] = (BYTE)((uint16_t)btmp >> 8);
    out[20] = (BYTE)(f0 & 0xFFu);  out[21] = (BYTE)(f0 >> 8);
    out[22] = (BYTE)(f1 & 0xFFu);  out[23] = (BYTE)(f1 >> 8);
    out[24] = (BYTE)(f0m & 0xFFu); out[25] = (BYTE)(f0m >> 8);
    out[26] = (BYTE)(f1m & 0xFFu); out[27] = (BYTE)(f1m >> 8);
}

static void make_g9tp(BYTE out[16], WORD flags, DWORD counter) {
    memset(out, 0, 16);
    out[0] = 'G'; out[1] = '9'; out[2] = 'T'; out[3] = 'P';
    out[4] = 1u; out[5] = 16u;
    out[6] = (BYTE)(flags & 0xFFu); out[7] = (BYTE)(flags >> 8);
    out[8]  = (BYTE)(counter & 0xFFu);
    out[9]  = (BYTE)((counter >> 8) & 0xFFu);
    out[10] = (BYTE)((counter >> 16) & 0xFFu);
    out[11] = (BYTE)((counter >> 24) & 0xFFu);
}

static void set_os_profile(DWORD maj, DWORD min, DWORD build, WORD sp_maj, BYTE prod, WORD arch) {
    g_rtl_available = 1;
    g_rtl_plat = VER_PLATFORM_WIN32_NT;
    g_rtl_maj = maj; g_rtl_min = min; g_rtl_build = build;
    g_rtl_sp_maj = sp_maj; g_rtl_sp_min = 0u; g_rtl_prod = prod;
    g_vex_plat = VER_PLATFORM_WIN32_NT;
    g_vex_maj = maj; g_vex_min = min; g_vex_build = build;
    g_vex_sp_maj = sp_maj; g_vex_sp_min = 0u; g_vex_prod = prod;
    g_sim_arch = arch;
}

static void sim_reset(void) {
    g_last_err = 0u;
    g_tick_ms = 5000000000ULL; /* > 49.7 days to exercise 64-bit GetTickCount64 */
    set_os_profile(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION, PROCESSOR_ARCHITECTURE_AMD64);
    strcpy(g_vex_csd, "SECRET_CSD_POISON_STRING");

    g_drv_present = 1;
    g_drv_open_err = ERROR_FILE_NOT_FOUND;
    g_drv_open_calls = 0;
    g_drv_open_handles = 0;
    g_drv_contract_violations = 0;
    g_smc_ioctl_calls = 0;
    g_info_ioctl_calls = 0;
    g_tp_ioctl_calls = 0;

    g_info_ok = 1;
    g_info_err = 0u;
    g_info_resp.version = GXP_VERSION;
    g_info_resp.size = (ULONG)sizeof(GXP_INFO);
    g_info_resp.chip = 0x6031u;  /* Real-like poison ID: MUST NEVER appear in output! */
    g_info_resp.board = 0x46u;   /* Real-like poison ID: MUST NEVER appear in output! */
    g_info_resp.capabilities = GXP_CAP_SMC | GXP_CAP_TRACKPAD;

    g_tp_fail = 0;
    g_tp_err = 0u;
    g_tp_len = 16u;
    make_g9tp(g_tp_raw, 0u, 0u);

    g_smc_q_len = 0;
    g_smc_q_idx = 0;

    g_win32_sps_ok = 1;
    g_win32_sps.ACLineStatus = 1u;
    g_win32_sps.BatteryFlag = 0x09u;
    g_win32_sps.BatteryLifePercent = 84u;
    g_win32_sps.Reserved1 = 0u;
    g_win32_sps.BatteryLifeTime = 0xFFFFFFFFu;
    g_win32_sps.BatteryFullLifeTime = 0xFFFFFFFFu;

    g_mouse_present = 1;
    g_mouse_buttons = 2;
    g_mouse_wheel = 1;
    g_kbd_type = 4;

    g_stdout_len = 0u; g_stdout_buf[0] = '\0';
    g_stderr_len = 0u; g_stderr_buf[0] = '\0';
    g_file_len = 0u; g_file_buf[0] = '\0'; g_file_path[0] = '\0';
    g_file_open_handles = 0;
    g_file_write_fail = 0;

    g_wndproc = NULL;
    g_free_console_calls = 0;
    g_existing_window = 0;
    g_existing_restored = 0;
    g_taskbar_exists = 1;
    g_win_visible = 0;
    g_win_destroyed = 0;
    g_quit_posted = 0;
    g_win_title[0] = '\0';
    g_paint_calls = 0;
    g_timer_active = 0;
    g_timer_killed = 0;
    g_defwnd_pbt_calls = 0;
    g_icons_created = 0;
    g_icons_destroyed = 0;
    g_tray_active = 0;
    g_tray_add_calls = 0;
    g_tray_mod_calls = 0;
    g_tray_del_calls = 0;
    g_tray_last_cbsize = 0u;
    g_tray_last_tip[0] = '\0';
    g_tray_tip_overflow = 0;
    g_menu_return_cmd = 0u;
    g_gui_evt_len = 0;
    g_gui_evt_idx = 0;
}

static void push_smc(const BYTE raw[32]) {
    if (g_smc_q_len >= 32) return;
    g_smc_queue[g_smc_q_len].fail = 0;
    g_smc_queue[g_smc_q_len].err = 0u;
    g_smc_queue[g_smc_q_len].ret_len = 32u;
    memcpy(g_smc_queue[g_smc_q_len].data, raw, 32);
    g_smc_q_len++;
}

static void push_smc_err(int fail, DWORD err, DWORD ret_len) {
    if (g_smc_q_len >= 32) return;
    g_smc_queue[g_smc_q_len].fail = fail;
    g_smc_queue[g_smc_q_len].err = err;
    g_smc_queue[g_smc_q_len].ret_len = ret_len;
    memset(g_smc_queue[g_smc_q_len].data, 0, 32);
    g_smc_q_len++;
}

static void push_gui_evt(UINT msg, WPARAM wp, LPARAM lp, DWORD adv_ms, int drv_p, int rst_tray) {
    if (g_gui_evt_len >= 32) return;
    g_gui_evts[g_gui_evt_len].msg = msg;
    g_gui_evts[g_gui_evt_len].wp = wp;
    g_gui_evts[g_gui_evt_len].lp = lp;
    g_gui_evts[g_gui_evt_len].advance_ms = adv_ms;
    g_gui_evts[g_gui_evt_len].set_drv_present = drv_p;
    g_gui_evts[g_gui_evt_len].reset_tray_flag = rst_tray;
    g_gui_evt_len++;
}

static LONG WINAPI SimRtlGetVersion(RTL_OSVERSIONINFOEXW *v) {
    if (!v || v->dwOSVersionInfoSize != sizeof(*v)) return -1;
    v->dwPlatformId = g_rtl_plat;
    v->dwMajorVersion = g_rtl_maj;
    v->dwMinorVersion = g_rtl_min;
    v->dwBuildNumber = g_rtl_build;
    v->wServicePackMajor = g_rtl_sp_maj;
    v->wServicePackMinor = g_rtl_sp_min;
    v->wProductType = g_rtl_prod;
    v->szCSDVersion[0] = (WCHAR)'S';
    v->szCSDVersion[1] = (WCHAR)'P';
    v->szCSDVersion[2] = 0u;
    return 0;
}

static DWORD GetLastError(void) { return g_last_err; }
static void SetLastError(DWORD err) { g_last_err = err; }
static ULONGLONG GetTickCount64(void) { return g_tick_ms; }
static void Sleep(DWORD ms) { g_tick_ms += (ULONGLONG)ms; }
static HANDLE GetStdHandle(DWORD id) {
    if (id == STD_OUTPUT_HANDLE) return SIM_H_STDOUT;
    if (id == STD_ERROR_HANDLE)  return SIM_H_STDERR;
    return INVALID_HANDLE_VALUE;
}
static BOOL WriteFile(HANDLE h, const void *buf, DWORD len, DWORD *written, void *ov) {
    (void)ov;
    if (h == SIM_H_STDOUT) {
        DWORD cp = (g_stdout_len + len < sizeof(g_stdout_buf) - 1u) ? len : (DWORD)(sizeof(g_stdout_buf) - 1u - g_stdout_len);
        memcpy(g_stdout_buf + g_stdout_len, buf, cp);
        g_stdout_len += cp; g_stdout_buf[g_stdout_len] = '\0';
        if (written) *written = len;
        return TRUE;
    }
    if (h == SIM_H_STDERR) {
        DWORD cp = (g_stderr_len + len < sizeof(g_stderr_buf) - 1u) ? len : (DWORD)(sizeof(g_stderr_buf) - 1u - g_stderr_len);
        memcpy(g_stderr_buf + g_stderr_len, buf, cp);
        g_stderr_len += cp; g_stderr_buf[g_stderr_len] = '\0';
        if (written) *written = len;
        return TRUE;
    }
    if (h == SIM_H_FILE) {
        if (g_file_write_fail) { g_last_err = ERROR_WRITE_FAULT; return FALSE; }
        DWORD cp = (g_file_len + len < sizeof(g_file_buf) - 1u) ? len : (DWORD)(sizeof(g_file_buf) - 1u - g_file_len);
        memcpy(g_file_buf + g_file_len, buf, cp);
        g_file_len += cp; g_file_buf[g_file_len] = '\0';
        if (written) *written = len;
        return TRUE;
    }
    return FALSE;
}
static BOOL FlushFileBuffers(HANDLE h) { return (h == SIM_H_FILE && !g_file_write_fail) ? TRUE : FALSE; }
static BOOL CloseHandle(HANDLE h) {
    if (h == SIM_H_BRIDGE) {
        if (g_drv_open_handles > 0) g_drv_open_handles--;
        else g_drv_contract_violations++;
        return TRUE;
    }
    if (h == SIM_H_FILE) {
        if (g_file_open_handles > 0) g_file_open_handles--;
        return TRUE;
    }
    return FALSE;
}
static HANDLE CreateFileA(const char *path, DWORD access, DWORD share, void *sa,
                          DWORD disp, DWORD flags, HANDLE tmpl) {
    (void)sa; (void)flags; (void)tmpl;
    if (strcmp(path, GXP_PATH) == 0) {
        g_drv_open_calls++;
        if (access != GENERIC_READ || share != (FILE_SHARE_READ | FILE_SHARE_WRITE) || disp != OPEN_EXISTING) {
            g_drv_contract_violations++;
            g_last_err = ERROR_ACCESS_DENIED;
            return INVALID_HANDLE_VALUE;
        }
        if (!g_drv_present) {
            g_last_err = g_drv_open_err;
            return INVALID_HANDLE_VALUE;
        }
        g_drv_open_handles++;
        return SIM_H_BRIDGE;
    }
    if (access == GENERIC_WRITE && disp == CREATE_ALWAYS) {
        if (g_file_write_fail == 2) { g_last_err = ERROR_ACCESS_DENIED; return INVALID_HANDLE_VALUE; }
        strncpy(g_file_path, path, sizeof(g_file_path) - 1u);
        g_file_path[sizeof(g_file_path) - 1u] = '\0';
        g_file_len = 0u; g_file_buf[0] = '\0';
        g_file_open_handles++;
        return SIM_H_FILE;
    }
    g_drv_contract_violations++;
    g_last_err = ERROR_FILE_NOT_FOUND;
    return INVALID_HANDLE_VALUE;
}
static BOOL DeviceIoControl(HANDLE h, DWORD code, void *inb, DWORD inl,
                            void *outb, DWORD outl, DWORD *ret, void *ov) {
    (void)ov;
    if (h != SIM_H_BRIDGE || inb != NULL || inl != 0u || outb == NULL || ret == NULL) {
        g_drv_contract_violations++;
        g_last_err = ERROR_GEN_FAILURE;
        return FALSE;
    }
    if (code == GXP_IOCTL_SMC) {
        SimSmcResp *r;
        g_smc_ioctl_calls++;
        if (outl != 32u) { g_drv_contract_violations++; g_last_err = ERROR_GEN_FAILURE; return FALSE; }
        if (g_smc_q_len == 0) { g_last_err = ERROR_NOT_READY; return FALSE; }
        r = &g_smc_queue[(g_smc_q_idx < g_smc_q_len) ? g_smc_q_idx++ : (g_smc_q_len - 1)];
        if (r->fail) { g_last_err = r->err; *ret = 0u; return FALSE; }
        memcpy(outb, r->data, (r->ret_len <= 32u) ? r->ret_len : 32u);
        *ret = r->ret_len;
        return TRUE;
    }
    if (code == GXP_IOCTL_INFO) {
        g_info_ioctl_calls++;
        if (outl != sizeof(GXP_INFO)) { g_drv_contract_violations++; return FALSE; }
        if (!g_info_ok) { g_last_err = g_info_err; *ret = 0u; return FALSE; }
        memcpy(outb, &g_info_resp, sizeof(GXP_INFO));
        *ret = (DWORD)sizeof(GXP_INFO);
        return TRUE;
    }
    if (code == GXP_IOCTL_TRACKPAD) {
        g_tp_ioctl_calls++;
        if (outl != 16u) { g_drv_contract_violations++; return FALSE; }
        if (g_tp_fail) { g_last_err = g_tp_err; *ret = 0u; return FALSE; }
        memcpy(outb, g_tp_raw, (g_tp_len <= 16u) ? g_tp_len : 16u);
        *ret = g_tp_len;
        return TRUE;
    }
    g_drv_contract_violations++;
    return FALSE;
}
static BOOL GetVersionExA(OSVERSIONINFOA *vi) {
    if (!vi || vi->dwOSVersionInfoSize != sizeof(OSVERSIONINFOEXA)) return FALSE;
    OSVERSIONINFOEXA *ex = (OSVERSIONINFOEXA *)vi;
    ex->dwPlatformId = g_vex_plat;
    ex->dwMajorVersion = g_vex_maj;
    ex->dwMinorVersion = g_vex_min;
    ex->dwBuildNumber = g_vex_build;
    strncpy(ex->szCSDVersion, g_vex_csd, sizeof(ex->szCSDVersion) - 1u);
    ex->wServicePackMajor = g_vex_sp_maj;
    ex->wServicePackMinor = g_vex_sp_min;
    ex->wProductType = g_vex_prod;
    return TRUE;
}
static void GetSystemInfo(SYSTEM_INFO *si) {
    memset(si, 0, sizeof(*si));
    si->wProcessorArchitecture = g_sim_arch;
}
static BOOL GetSystemPowerStatus(SYSTEM_POWER_STATUS *sps) {
    if (!g_win32_sps_ok) return FALSE;
    *sps = g_win32_sps;
    return TRUE;
}
static BOOL SetConsoleCtrlHandler(PHANDLER_ROUTINE fn, BOOL add) { (void)fn; (void)add; return TRUE; }
static BOOL FreeConsole(void) { g_free_console_calls++; return TRUE; }
static const char *GetCommandLineA(void) { return g_sim_cmdline; }
static void ExitProcess(UINT code) { g_exit_code = code; longjmp(g_exit_jmp, 1); }
static HMODULE GetModuleHandleA(const char *name) {
    if (name == NULL) return (HMODULE)(uintptr_t)0x1000u;
    if (strcmp(name, "ntdll.dll") == 0) return SIM_H_NTDLL;
    return NULL;
}
static FARPROC GetProcAddress(HMODULE mod, const char *name) {
    if (mod == SIM_H_NTDLL && g_rtl_available && strcmp(name, "RtlGetVersion") == 0) {
        return (FARPROC)(void (*)(void))SimRtlGetVersion;
    }
    return NULL;
}
static int GetSystemMetrics(int idx) {
    if (idx == SM_CXSCREEN) return 1440;
    if (idx == SM_CYSCREEN) return 900;
    if (idx == SM_MOUSEPRESENT) return g_mouse_present;
    if (idx == SM_CMOUSEBUTTONS) return g_mouse_buttons;
    if (idx == SM_MOUSEWHEELPRESENT) return g_mouse_wheel;
    return 0;
}
static int GetKeyboardType(int type_flag) { (void)type_flag; return g_kbd_type; }
static HICON LoadIconA(HINSTANCE hi, const char *name) { (void)hi; (void)name; return (HICON)(uintptr_t)1u; }
static HCURSOR LoadCursorA(HINSTANCE hi, const char *name) { (void)hi; (void)name; return (HCURSOR)(uintptr_t)1u; }
static HICON CreateIcon(HINSTANCE hi, int w, int h, BYTE p, BYTE b, const BYTE *a, const BYTE *x) {
    (void)hi; (void)w; (void)h; (void)p; (void)b; (void)a; (void)x;
    g_icons_created++;
    return (HICON)(uintptr_t)(0x800u + (uintptr_t)g_icons_created);
}
static BOOL DestroyIcon(HICON icon) { if (icon) g_icons_destroyed++; return TRUE; }
static WORD RegisterClassA(const WNDCLASSA *wc) { g_wndproc = wc->lpfnWndProc; return 1u; }
static BOOL AdjustWindowRectEx(RECT *r, DWORD st, BOOL menu, DWORD ex) {
    (void)st; (void)menu; (void)ex; r->right += 16; r->bottom += 36; return TRUE;
}
static HWND CreateWindowExA(DWORD ex, const char *cls, const char *title, DWORD st,
                            int x, int y, int w, int h, HWND parent, HMENU menu,
                            HINSTANCE hi, void *param) {
    (void)ex; (void)cls; (void)st; (void)x; (void)y; (void)w; (void)h; (void)parent; (void)menu; (void)hi; (void)param;
    strncpy(g_win_title, title, sizeof(g_win_title) - 1u);
    if (g_wndproc) g_wndproc(SIM_HWND_MAIN, WM_CREATE, 0u, 0);
    return SIM_HWND_MAIN;
}
static HWND FindWindowA(const char *cls, const char *title) {
    (void)title;
    if (strcmp(cls, "Shell_TrayWnd") == 0) return g_taskbar_exists ? SIM_HWND_TRAY : NULL;
    if (strcmp(cls, APP_CLASS) == 0) return g_existing_window ? SIM_HWND_EXIST : NULL;
    return NULL;
}
static BOOL ShowWindow(HWND hw, int cmd) {
    if (hw == SIM_HWND_EXIST) { g_existing_restored = 1; return TRUE; }
    g_win_visible = (cmd != SW_HIDE) ? 1 : 0;
    return TRUE;
}
static BOOL UpdateWindow(HWND hw) { (void)hw; return TRUE; }
static BOOL IsWindowVisible(HWND hw) { (void)hw; return g_win_visible; }
static BOOL SetForegroundWindow(HWND hw) { (void)hw; return TRUE; }
static BOOL SetWindowTextA(HWND hw, const char *txt) {
    (void)hw;
    strncpy(g_win_title, txt, sizeof(g_win_title) - 1u);
    g_win_title[sizeof(g_win_title) - 1u] = '\0';
    return TRUE;
}
static BOOL InvalidateRect(HWND hw, const RECT *r, BOOL e) { (void)hw; (void)r; (void)e; return TRUE; }
static BOOL DestroyWindow(HWND hw) {
    if (!g_win_destroyed) {
        g_win_destroyed = 1;
        if (g_wndproc) g_wndproc(hw, WM_DESTROY, 0u, 0);
    }
    return TRUE;
}
static UINT_PTR SetTimer(HWND hw, UINT_PTR id, UINT ms, void *fn) { (void)hw; (void)ms; (void)fn; g_timer_active = 1; return id; }
static BOOL KillTimer(HWND hw, UINT_PTR id) { (void)hw; (void)id; g_timer_active = 0; g_timer_killed++; return TRUE; }
static UINT RegisterWindowMessageA(const char *name) {
    if (strcmp(name, "TaskbarCreated") == 0) return g_taskbar_msg;
    return 0xC001u;
}
static BOOL PostMessageA(HWND hw, UINT msg, WPARAM wp, LPARAM lp) { (void)hw; (void)msg; (void)wp; (void)lp; return TRUE; }
static void PostQuitMessage(int code) { (void)code; g_quit_posted = 1; }
static BOOL GetMessageA(MSG *m, HWND hw, UINT minm, UINT maxm) {
    (void)hw; (void)minm; (void)maxm;
    if (g_quit_posted || g_gui_evt_idx >= g_gui_evt_len) return FALSE;
    SimGuiEvt *ev = &g_gui_evts[g_gui_evt_idx++];
    g_tick_ms += (ULONGLONG)ev->advance_ms;
    if (ev->set_drv_present >= 0) g_drv_present = ev->set_drv_present;
    if (ev->reset_tray_flag > 0) g_tray_active = 0;
    memset(m, 0, sizeof(*m));
    m->hwnd = SIM_HWND_MAIN;
    m->message = ev->msg;
    m->wParam = ev->wp;
    m->lParam = ev->lp;
    return TRUE;
}
static BOOL TranslateMessage(const MSG *m) { (void)m; return TRUE; }
static LRESULT DispatchMessageA(const MSG *m) {
    return g_wndproc ? g_wndproc(m->hwnd, m->message, m->wParam, m->lParam) : 0;
}
static LRESULT DefWindowProcA(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
    (void)hw; (void)wp; (void)lp;
    if (msg == WM_POWERBROADCAST) g_defwnd_pbt_calls++;
    return 0;
}
static HDC BeginPaint(HWND hw, PAINTSTRUCT *ps) { (void)hw; memset(ps, 0, sizeof(*ps)); g_paint_calls++; return (HDC)(uintptr_t)0x901u; }
static BOOL EndPaint(HWND hw, const PAINTSTRUCT *ps) { (void)hw; (void)ps; return TRUE; }
static BOOL GetClientRect(HWND hw, RECT *r) { (void)hw; r->left = 0; r->top = 0; r->right = CLIENT_W; r->bottom = CLIENT_H; return TRUE; }
static HGDIOBJ GetStockObject(int id) { (void)id; return (HGDIOBJ)(uintptr_t)1u; }
static HGDIOBJ SelectObject(HDC hdc, HGDIOBJ o) { (void)hdc; return o; }
static int SetBkMode(HDC hdc, int m) { (void)hdc; (void)m; return 1; }
static COLORREF SetTextColor(HDC hdc, COLORREF c) { (void)hdc; (void)c; return 0u; }
static HBRUSH CreateSolidBrush(COLORREF c) { (void)c; return (HBRUSH)(uintptr_t)1u; }
static BOOL DeleteObject(HGDIOBJ o) { (void)o; return TRUE; }
static int FillRect(HDC hdc, const RECT *r, HBRUSH br) { (void)hdc; (void)r; (void)br; return 1; }
static int FrameRect(HDC hdc, const RECT *r, HBRUSH br) { (void)hdc; (void)r; (void)br; return 1; }
static int DrawTextA(HDC hdc, const char *s, int len, RECT *r, UINT fmt) { (void)hdc; (void)s; (void)len; (void)r; (void)fmt; return 16; }
static HMENU CreatePopupMenu(void) { return (HMENU)(uintptr_t)1u; }
static BOOL AppendMenuA(HMENU m, UINT f, UINT_PTR id, const char *t) { (void)m; (void)f; (void)id; (void)t; return TRUE; }
static BOOL DestroyMenu(HMENU m) { (void)m; return TRUE; }
static BOOL GetCursorPos(POINT *pt) { pt->x = 100; pt->y = 100; return TRUE; }
static BOOL TrackPopupMenu(HMENU m, UINT f, int x, int y, int rsv, HWND hw, const RECT *r) {
    (void)m; (void)f; (void)x; (void)y; (void)rsv; (void)hw; (void)r;
    return (BOOL)g_menu_return_cmd;
}
static BOOL Shell_NotifyIconA(DWORD msg, NOTIFYICONDATAA *nid) {
    g_tray_last_cbsize = nid->cbSize;
    if (msg == NIM_ADD || msg == NIM_MODIFY) {
        size_t n = 0;
        while (n < 128 && nid->szTip[n] != '\0') n++;
        if (n >= 128) g_tray_tip_overflow = 1;
        memcpy(g_tray_last_tip, nid->szTip, (n < 128) ? n + 1 : 128);
        g_tray_last_tip[127] = '\0';
        if (msg == NIM_ADD) g_tray_add_calls++;
        else                g_tray_mod_calls++;
        g_tray_active = 1;
        return TRUE;
    }
    if (msg == NIM_DELETE) {
        g_tray_del_calls++;
        g_tray_active = 0;
        return TRUE;
    }
    return FALSE;
}

/* ---- Scenario test helpers ---- */
static UINT run_cmd(const char *cmd) {
    g_sim_cmdline = cmd;
    g_exit_code = 999u;
    if (setjmp(g_exit_jmp) == 0) {
        entry();
    }
    return g_exit_code;
}

static int has_line(const char *hay, const char *needle) {
    size_t nlen = strlen(needle);
    const char *p = hay;
    while (*p) {
        const char *e = p;
        while (*e && *e != '\r' && *e != '\n') e++;
        if ((size_t)(e - p) == nlen && memcmp(p, needle, nlen) == 0) return 1;
        while (*e == '\r' || *e == '\n') e++;
        p = e;
    }
    return 0;
}

static int g_first_scen = 1;
static int g_all_ok = 1;

static void emit_scenario(const char *name, int passed, const char *detail) {
    if (!passed) g_all_ok = 0;
    if (!g_first_scen) fputs(",\n", stdout);
    g_first_scen = 0;
    printf("    {\"name\": \"%s\", \"passed\": %s, \"detail\": \"%s\"}",
           name, passed ? "true" : "false", detail);
}

int main(void) {
    BYTE s1[32], s2[32], s3[32];
    UINT rc;

    fputs("{\n  \"scenarios\": [\n", stdout);

    /* 1. All three AMD64 targets: Vista SP2, Win7 SP1, Win8.1 */
    {
        struct { DWORD maj, min, bld; WORD sp; const char *tok; } targets[] = {
            { 6u, 0u, 6002u, 2u, "os_target=vista_sp2" },
            { 6u, 1u, 7601u, 1u, "os_target=win7_sp1" },
            { 6u, 3u, 9600u, 0u, "os_target=win81" },
        };
        int ok = 1;
        size_t i;
        for (i = 0; i < sizeof(targets)/sizeof(targets[0]); i++) {
            sim_reset();
            set_os_profile(targets[i].maj, targets[i].min, targets[i].bld, targets[i].sp,
                           VER_NT_WORKSTATION, PROCESSOR_ARCHITECTURE_AMD64);
            make_g9sm(s1, 10u, 0x03FFu, 84u, 1u, 1u, 1u, 523, 315, 1400u, 1420u, 5349u, 5777u);
            make_g9sm(s2, 12u, 0x03FFu, 85u, 1u, 1u, 1u, 526, 316, 1450u, 1460u, 5349u, 5777u);
            push_smc(s1); push_smc(s2);
            rc = run_cmd("G7SMC.EXE /probe");
            ok &= (rc == 0u &&
                   g_drv_contract_violations == 0 &&
                   g_drv_open_handles == 0 &&
                   has_line(g_stdout_buf, targets[i].tok) &&
                   has_line(g_stdout_buf, "os_supported=yes") &&
                   has_line(g_stdout_buf, "os_baseline_match=yes") &&
                   has_line(g_stdout_buf, "os_version_source=rtl_get_version") &&
                   has_line(g_stdout_buf, "os_manifest_version_match=yes") &&
                   has_line(g_stdout_buf, "power.live=yes") &&
                   has_line(g_stdout_buf, "power.polls_completed=2/5") &&
                   has_line(g_stdout_buf, "power.elapsed_ms=1000") &&
                   has_line(g_stdout_buf, "input.g9tp_status=ok") &&
                   has_line(g_stdout_buf, "input.scroll_mode=native_wheel") &&
                   has_line(g_stdout_buf, "input.availability=available") &&
                   has_line(g_stdout_buf, "summary.power_result=PASS") &&
                   has_line(g_stdout_buf, "summary.exit_code=0"));
        }
        emit_scenario("nt60_to_nt63_all_four_targets_probe_pass", ok,
                      "Vista SP2, Win7 SP1, Win8.1 AMD64 /probe exits 0 early after live power advancement and reports input");
    }

    /* 2. Win8.1 version-lie detection & Win10 spoof-resistant OS gate + XP/Server/non-x64 rejection */
    {
        /* Win8.1 where GetVersionExA lies as 6.2.9200 -> RtlGetVersion still yields true 6.3.9600 & flags manifest mismatch */
        sim_reset();
        set_os_profile(6u, 3u, 9600u, 0u, VER_NT_WORKSTATION, PROCESSOR_ARCHITECTURE_AMD64);
        g_vex_maj = 6u; g_vex_min = 2u; g_vex_build = 9200u;
        make_g9sm(s1, 2u, 0x03FFu, 80u, 1u, 1u, 1u, 500, 310, 1200u, 1200u, 5000u, 5000u);
        make_g9sm(s2, 4u, 0x03FFu, 80u, 1u, 1u, 1u, 502, 310, 1210u, 1210u, 5000u, 5000u);
        push_smc(s1); push_smc(s2);
        rc = run_cmd("G7SMC.EXE /probe");
        int ok_w81_lie = (rc == 0u &&
                          has_line(g_stdout_buf, "os_version=6.3.9600") &&
                          has_line(g_stdout_buf, "os_target=win81") &&
                          has_line(g_stdout_buf, "os_manifest_version_match=no"));

        /* Windows 10 (10.0.19045) spoofing GetVersionExA as 6.3.9600 -> MUST reject with exit 10 and ZERO bridge I/O! */
        sim_reset();
        set_os_profile(10u, 0u, 19045u, 0u, VER_NT_WORKSTATION, PROCESSOR_ARCHITECTURE_AMD64);
        g_vex_maj = 6u; g_vex_min = 3u; g_vex_build = 9600u;
        rc = run_cmd("G7SMC.EXE /probe");
        int ok_w10 = (rc == 10u && g_drv_open_calls == 0 &&
                      has_line(g_stdout_buf, "os_version=10.0.19045") &&
                      has_line(g_stdout_buf, "os_supported=no") &&
                      has_line(g_stdout_buf, "power.status=unsupported_os") &&
                      has_line(g_stdout_buf, "summary.power_result=UNSUPPORTED_OS"));

        /* Windows XP x64 (5.2.3790) -> reject exit 10, zero bridge I/O */
        sim_reset();
        set_os_profile(5u, 2u, 3790u, 2u, VER_NT_WORKSTATION, PROCESSOR_ARCHITECTURE_AMD64);
        rc = run_cmd("G7SMC.EXE /probe");
        int ok_xp64 = (rc == 10u && g_drv_open_calls == 0 && has_line(g_stdout_buf, "os_supported=no"));

        /* Windows Server 2008 R2 (6.1.7601 Server) & Server 2012 R2 (6.3.9600 Server) -> reject exit 10 */
        sim_reset();
        set_os_profile(6u, 1u, 7601u, 1u, VER_NT_SERVER, PROCESSOR_ARCHITECTURE_AMD64);
        rc = run_cmd("G7SMC.EXE /probe");
        int ok_srv1 = (rc == 10u && g_drv_open_calls == 0 && has_line(g_stdout_buf, "os_product=server"));

        sim_reset();
        set_os_profile(6u, 3u, 9600u, 0u, VER_NT_DOMAIN_CONTROLLER, PROCESSOR_ARCHITECTURE_AMD64);
        rc = run_cmd("G7SMC.EXE /probe");
        int ok_srv2 = (rc == 10u && g_drv_open_calls == 0 && has_line(g_stdout_buf, "os_product=domain_controller"));

        /* Non-AMD64 arch -> reject exit 10 */
        sim_reset();
        set_os_profile(6u, 1u, 7601u, 1u, VER_NT_WORKSTATION, PROCESSOR_ARCHITECTURE_INTEL);
        rc = run_cmd("G7SMC.EXE /probe");
        int ok_arch = (rc == 10u && g_drv_open_calls == 0 && has_line(g_stdout_buf, "os_arch=x86"));

        emit_scenario("manifest_version_cross_check_and_os_gate",
                      ok_w81_lie && ok_w10 && ok_xp64 && ok_srv1 && ok_srv2 && ok_arch,
                      "Detects Win8.1 GetVersionEx lie, blocks Win10 spoof, XP x64, Server editions, and non-AMD64 with zero bridge I/O");
    }

    /* 3. Strict /probe exit-0-only-on-live-power & separate input availability + bounded runtime cap */
    {
        /* Frozen power seq while input IS available -> MUST exit 7 (STALE), never 0! */
        sim_reset();
        make_g9sm(s1, 100u, 0x03FFu, 75u, 1u, 1u, 1u, 520, 310, 1400u, 1400u, 5349u, 5777u);
        push_smc(s1);
        rc = run_cmd("G7SMC.EXE /probe /polls:4 /interval:1000");
        int ok_stale = (rc == 7u &&
                        has_line(g_stdout_buf, "power.live=no") &&
                        has_line(g_stdout_buf, "power.seq_advanced=no") &&
                        has_line(g_stdout_buf, "power.polls_completed=4/4") &&
                        has_line(g_stdout_buf, "power.elapsed_ms=3000") &&
                        has_line(g_stdout_buf, "input.availability=available") &&
                        has_line(g_stdout_buf, "summary.power_result=STALE") &&
                        has_line(g_stdout_buf, "summary.input_availability=available"));

        /* Valid live power on desktop Mac where GXP_CAP_TRACKPAD=0 (not_supported) -> MUST still exit 0! */
        sim_reset();
        g_info_resp.capabilities = GXP_CAP_SMC;
        g_tp_fail = 1; g_tp_err = ERROR_NOT_SUPPORTED;
        make_g9sm(s1, 20u, 0x0152u, 0u, 1u, 0u, 1u, 480, 0, 1300u, 0u, 4500u, 0u);
        make_g9sm(s2, 22u, 0x0152u, 0u, 1u, 0u, 1u, 482, 0, 1310u, 0u, 4500u, 0u);
        push_smc(s1); push_smc(s2);
        rc = run_cmd("G7SMC.EXE /probe");
        int ok_desk = (rc == 0u &&
                       has_line(g_stdout_buf, "bridge_cap_trackpad=no") &&
                       has_line(g_stdout_buf, "input.g9tp_status=not_supported") &&
                       has_line(g_stdout_buf, "input.availability=win32_only") &&
                       has_line(g_stdout_buf, "summary.power_result=PASS_PARTIAL"));

        /* Valid live power with AuroraCsm lazy G9TP (cap_trackpad=1, ERROR_CRC before first scroll) -> awaiting_event + exit 0 */
        sim_reset();
        g_tp_fail = 1; g_tp_err = ERROR_CRC;
        make_g9sm(s1, 30u, 0x03FFu, 80u, 1u, 1u, 1u, 500, 310, 1400u, 1400u, 5349u, 5777u);
        make_g9sm(s2, 32u, 0x03FFu, 80u, 1u, 1u, 1u, 501, 310, 1410u, 1410u, 5349u, 5777u);
        push_smc(s1); push_smc(s2);
        rc = run_cmd("G7SMC.EXE /probe");
        int ok_lazy = (rc == 0u &&
                       has_line(g_stdout_buf, "input.bridge_cap=yes") &&
                       has_line(g_stdout_buf, "input.g9tp_status=awaiting_event") &&
                       has_line(g_stdout_buf, "input.g9tp_win32_err=23") &&
                       has_line(g_stdout_buf, "input.availability=available") &&
                       has_line(g_stdout_buf, "summary.power_result=PASS"));

        /* Post-boot warmup: poll 1 ERROR_NOT_READY (bridge STATUS_DEVICE_NOT_READY) -> poll 2 seq=2 -> poll 3 seq=4 -> exit 0 */
        sim_reset();
        push_smc_err(1, ERROR_NOT_READY, 0u);
        make_g9sm(s2, 2u, 0x03FFu, 80u, 1u, 1u, 1u, 500, 310, 1400u, 1400u, 5349u, 5777u);
        make_g9sm(s3, 4u, 0x03FFu, 80u, 1u, 1u, 1u, 502, 310, 1400u, 1400u, 5349u, 5777u);
        push_smc(s2); push_smc(s3);
        rc = run_cmd("G7SMC.EXE /probe");
        int ok_warm_nr = (rc == 0u &&
                          has_line(g_stdout_buf, "power.polls_completed=3/5") &&
                          has_line(g_stdout_buf, "power.live=yes"));

        /* Post-boot warmup: poll 1 seq=0 -> poll 2 seq=2 -> poll 3 seq=4 -> converges and exits 0 */
        sim_reset();
        make_g9sm(s1, 0u, 0x03FFu, 80u, 1u, 1u, 1u, 500, 310, 1400u, 1400u, 5349u, 5777u);
        make_g9sm(s2, 2u, 0x03FFu, 80u, 1u, 1u, 1u, 500, 310, 1400u, 1400u, 5349u, 5777u);
        make_g9sm(s3, 4u, 0x03FFu, 80u, 1u, 1u, 1u, 502, 310, 1400u, 1400u, 5349u, 5777u);
        push_smc(s1); push_smc(s2); push_smc(s3);
        rc = run_cmd("G7SMC.EXE /probe");
        int ok_warm = (rc == 0u &&
                       has_line(g_stdout_buf, "power.polls_completed=3/5") &&
                       has_line(g_stdout_buf, "power.live=yes"));

        /* Hard 30000 ms wall-clock cap even on /polls:16 /interval:5000 */
        sim_reset();
        make_g9sm(s1, 50u, 0x03FFu, 80u, 1u, 1u, 1u, 500, 310, 1400u, 1400u, 5349u, 5777u);
        push_smc(s1);
        rc = run_cmd("G7SMC.EXE /probe /polls:16 /interval:5000");
        int ok_cap = (rc == 7u &&
                      has_line(g_stdout_buf, "power.polls_completed=7/16") &&
                      has_line(g_stdout_buf, "power.elapsed_ms=30000"));

        emit_scenario("probe_live_power_gate_input_separation_and_bounds",
                      ok_stale && ok_desk && ok_lazy && ok_warm_nr && ok_warm && ok_cap,
                      "Exit 0 strictly requires live advancing power; reports input independently; enforces 30s hard bound");
    }

    /* 4. Driver missing, access denied, IOCTL failure, short length (fast fail, no sleep, zero leaks) */
    {
        sim_reset(); g_drv_present = 0; g_drv_open_err = ERROR_FILE_NOT_FOUND;
        rc = run_cmd("G7SMC.EXE /probe");
        int ok_miss = (rc == 3u && g_drv_open_handles == 0 && g_smc_ioctl_calls == 0 &&
                       has_line(g_stdout_buf, "power.elapsed_ms=0") &&
                       has_line(g_stdout_buf, "power.status=driver_not_found") &&
                       has_line(g_stdout_buf, "input.g9tp_status=driver_not_found") &&
                       has_line(g_stdout_buf, "input.availability=win32_only") &&
                       has_line(g_stdout_buf, "summary.power_result=DRIVER_UNAVAILABLE"));

        sim_reset(); g_drv_present = 0; g_drv_open_err = ERROR_ACCESS_DENIED;
        rc = run_cmd("G7SMC.EXE /probe");
        int ok_den = (rc == 3u && g_drv_contract_violations == 0 &&
                      has_line(g_stdout_buf, "power.status=access_denied") &&
                      has_line(g_stdout_buf, "power.win32_err=5"));

        sim_reset(); push_smc_err(1, ERROR_NOT_READY, 0u);
        rc = run_cmd("G7SMC.EXE /probe");
        int ok_fail = (rc == 4u && g_drv_open_handles == 0 &&
                       has_line(g_stdout_buf, "power.status=ioctl_failed") &&
                       has_line(g_stdout_buf, "summary.power_result=IOCTL_ERROR"));

        sim_reset(); push_smc_err(0, 0u, 16u);
        rc = run_cmd("G7SMC.EXE /probe");
        int ok_short = (rc == 4u && g_drv_open_handles == 0 &&
                        has_line(g_stdout_buf, "power.status=bad_ioctl_len"));

        emit_scenario("driver_absent_denied_and_ioctl_failures",
                      ok_miss && ok_den && ok_fail && ok_short,
                      "Fails fast without sleeping on missing/denied driver or bad SMC IOCTL with zero handle leaks");
    }

    /* 5. G9SM schema, seqlock retries, seq=0, valid=0, metadata-only mask */
    {
        int ok = 1;
        /* Bad magic */
        sim_reset(); make_g9sm(s1, 2u, 0x03FFu, 50u, 1u, 1u, 1u, 450, 300, 1200u, 1200u, 5000u, 5000u);
        s1[0] = 'X'; push_smc(s1);
        ok &= (run_cmd("G7SMC.EXE /probe") == 5u && has_line(g_stdout_buf, "power.status=no_signature"));

        /* Bad version */
        sim_reset(); make_g9sm(s1, 2u, 0x03FFu, 50u, 1u, 1u, 1u, 450, 300, 1200u, 1200u, 5000u, 5000u);
        s1[4] = 2u; push_smc(s1);
        ok &= (run_cmd("G7SMC.EXE /probe") == 5u && has_line(g_stdout_buf, "power.status=bad_version"));

        /* Bad size */
        sim_reset(); make_g9sm(s1, 2u, 0x03FFu, 50u, 1u, 1u, 1u, 450, 300, 1200u, 1200u, 5000u, 5000u);
        s1[5] = 28u; push_smc(s1);
        ok &= (run_cmd("G7SMC.EXE /probe") == 5u && has_line(g_stdout_buf, "power.status=bad_size"));

        /* Undefined valid mask bits 10..15 */
        sim_reset(); make_g9sm(s1, 2u, 0x07FFu, 50u, 1u, 1u, 1u, 450, 300, 1200u, 1200u, 5000u, 5000u);
        push_smc(s1);
        ok &= (run_cmd("G7SMC.EXE /probe") == 5u && has_line(g_stdout_buf, "power.status=bad_valid_mask"));

        /* Non-zero reserved bytes */
        sim_reset(); make_g9sm(s1, 2u, 0x03FFu, 50u, 1u, 1u, 1u, 450, 300, 1200u, 1200u, 5000u, 5000u);
        s1[31] = 1u; push_smc(s1);
        ok &= (run_cmd("G7SMC.EXE /probe") == 5u && has_line(g_stdout_buf, "power.status=nonzero_reserved"));

        /* Persistent seq=0 across all polls -> exit 5 */
        sim_reset(); make_g9sm(s1, 0u, 0x03FFu, 50u, 1u, 1u, 1u, 450, 300, 1200u, 1200u, 5000u, 5000u);
        push_smc(s1);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 5u && has_line(g_stdout_buf, "power.status=seq_zero"));

        /* Transient odd seq recovers on retry #3 then advances */
        sim_reset();
        make_g9sm(s1, 7u, 0x03FFu, 50u, 1u, 1u, 1u, 450, 300, 1200u, 1200u, 5000u, 5000u);
        make_g9sm(s2, 8u, 0x03FFu, 50u, 1u, 1u, 1u, 450, 300, 1200u, 1200u, 5000u, 5000u);
        make_g9sm(s3, 10u, 0x03FFu, 50u, 1u, 1u, 1u, 452, 300, 1200u, 1200u, 5000u, 5000u);
        push_smc(s1); push_smc(s1); push_smc(s2); push_smc(s3);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 0u && g_smc_ioctl_calls == 4);

        /* Persistent odd seq -> 8 retries per poll -> exit 5 */
        sim_reset();
        make_g9sm(s1, 9u, 0x03FFu, 50u, 1u, 1u, 1u, 450, 300, 1200u, 1200u, 5000u, 5000u);
        push_smc(s1);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 5u && g_smc_ioctl_calls == 16 &&
               has_line(g_stdout_buf, "power.status=unstable"));

        /* Empty valid=0 or metadata-only mask (B_POL|B_F0M = 0x0108) -> exit 5 */
        sim_reset(); make_g9sm(s1, 10u, 0x0000u, 50u, 1u, 1u, 1u, 450, 300, 1200u, 1200u, 5000u, 5000u);
        push_smc(s1);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 5u && has_line(g_stdout_buf, "power.status=no_valid_fields"));

        sim_reset(); make_g9sm(s1, 10u, 0x0108u, 50u, 1u, 1u, 1u, 450, 300, 1200u, 1200u, 5000u, 5000u);
        push_smc(s1);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 5u && has_line(g_stdout_buf, "power.status=no_valid_fields"));

        emit_scenario("g9sm_schema_seqlock_and_sensor_mask", ok,
                      "Rejects bad magic/ver/size/mask/reserved/seq=0/unstable/no_live_sensors and recovers transient odd seq");
    }

    /* 6. All 10 G9SM field range boundaries & unset validity bit suppression */
    {
        int ok = 1;
        /* Min bounds */
        sim_reset();
        make_g9sm(s1, 2u, 0x03FFu, 0u, 0u, 0u, 0u, -400, -400, 0u, 0u, 1u, 1u);
        make_g9sm(s2, 4u, 0x03FFu, 0u, 0u, 0u, 0u, -400, -400, 0u, 0u, 1u, 1u);
        push_smc(s1); push_smc(s2);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 0u &&
               has_line(g_stdout_buf, "power.soc_temp_c=-40.0") &&
               has_line(g_stdout_buf, "power.battery_temp_c=-40.0"));

        /* Max bounds */
        sim_reset();
        make_g9sm(s1, 2u, 0x03FFu, 100u, 1u, 1u, 2u, 1500, 1000, 20000u, 20000u, 20000u, 20000u);
        make_g9sm(s2, 4u, 0x03FFu, 100u, 1u, 1u, 2u, 1500, 1000, 20000u, 20000u, 20000u, 20000u);
        push_smc(s1); push_smc(s2);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 0u &&
               has_line(g_stdout_buf, "power.soc_temp_c=150.0") &&
               has_line(g_stdout_buf, "power.fan_policy=boost"));

        /* Out-of-range for every field */
        struct { BYTE b, e, c, p; int16_t s, bt; WORD f0, f1, f0m, f1m; } bads[] = {
            { 101, 1, 1, 1, 450, 300, 1200, 1200, 5000, 5000 },
            { 50,  2, 1, 1, 450, 300, 1200, 1200, 5000, 5000 },
            { 50,  1, 2, 1, 450, 300, 1200, 1200, 5000, 5000 },
            { 50,  1, 1, 3, 450, 300, 1200, 1200, 5000, 5000 },
            { 50,  1, 1, 1, -401, 300, 1200, 1200, 5000, 5000 },
            { 50,  1, 1, 1, 1501, 300, 1200, 1200, 5000, 5000 },
            { 50,  1, 1, 1, 450, -401, 1200, 1200, 5000, 5000 },
            { 50,  1, 1, 1, 450, 1001, 1200, 1200, 5000, 5000 },
            { 50,  1, 1, 1, 450, 300, 20001, 1200, 5000, 5000 },
            { 50,  1, 1, 1, 450, 300, 1200, 20001, 5000, 5000 },
            { 50,  1, 1, 1, 450, 300, 1200, 1200, 0, 5000 },
            { 50,  1, 1, 1, 450, 300, 1200, 1200, 5000, 20001 },
        };
        size_t i;
        for (i = 0; i < sizeof(bads)/sizeof(bads[0]); i++) {
            sim_reset();
            make_g9sm(s1, 4u, 0x03FFu, bads[i].b, bads[i].e, bads[i].c, bads[i].p,
                      bads[i].s, bads[i].bt, bads[i].f0, bads[i].f1, bads[i].f0m, bads[i].f1m);
            push_smc(s1);
            rc = run_cmd("G7SMC.EXE /probe");
            ok &= (rc == 6u && has_line(g_stdout_buf, "summary.power_result=RANGE_ERROR") &&
                   strstr(g_stdout_buf, "=invalid") != NULL);
        }

        /* Unset valid bits ignore garbage raw bytes */
        sim_reset();
        make_g9sm(s1, 6u, 0x0010u, 255u, 9u, 9u, 9u, 480, 9999, 65000u, 65000u, 0u, 0u);
        make_g9sm(s2, 8u, 0x0010u, 255u, 9u, 9u, 9u, 485, 9999, 65000u, 65000u, 0u, 0u);
        push_smc(s1); push_smc(s2);
        rc = run_cmd("G7SMC.EXE /probe /polls:2 /interval:250");
        ok &= (rc == 0u && has_line(g_stdout_buf, "power.soc_temp_c=48.5") &&
               has_line(g_stdout_buf, "power.battery_pct=unavailable") &&
               has_line(g_stdout_buf, "power.bad_mask=0x0000"));

        emit_scenario("field_range_and_validity_mask_enforcement", ok,
                      "Validates all 10 field bounds, rejects out-of-range with exit 6, suppresses unset bits");
    }

    /* 7. 32-bit sequence wraparound, thermal hysteresis, stalled fans vs fanless, and AC deficit drain */
    {
        int ok = 1;
        /* Sequence wraparound 0xFFFFFFFE -> 0x00000002 */
        sim_reset();
        make_g9sm(s1, 0xFFFFFFFEu, 0x03FFu, 70u, 1u, 1u, 1u, 550, 310, 1500u, 1500u, 5349u, 5777u);
        make_g9sm(s2, 0x00000002u, 0x03FFu, 70u, 1u, 1u, 1u, 552, 310, 1500u, 1500u, 5349u, 5777u);
        push_smc(s1); push_smc(s2);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 0u &&
               has_line(g_stdout_buf, "power.seq_advanced=yes") &&
               has_line(g_stdout_buf, "power.seq=2"));

        /* Thermal hysteresis via /watch: 79 -> 85 (0 RPM hot!) -> 95 -> 82 (held_very_high) -> 80 (off) */
        BYTE t1[32], t2[32], t3[32], t4[32], t5[32];
        sim_reset();
        make_g9sm(t1, 2u, 0x03FFu, 80u, 1u, 0u, 1u, 790, 310, 1800u, 1800u, 5349u, 5777u);
        make_g9sm(t2, 4u, 0x03FFu, 80u, 1u, 0u, 1u, 850, 310, 0u, 0u, 5349u, 5777u);
        make_g9sm(t3, 6u, 0x03FFu, 80u, 1u, 0u, 2u, 950, 310, 4800u, 5100u, 5349u, 5777u);
        make_g9sm(t4, 8u, 0x03FFu, 80u, 1u, 0u, 2u, 820, 310, 4000u, 4200u, 5349u, 5777u);
        make_g9sm(t5, 10u, 0x03FFu, 80u, 1u, 0u, 1u, 800, 310, 2000u, 2000u, 5349u, 5777u);
        push_smc(t1); push_smc(t2); push_smc(t3); push_smc(t4); push_smc(t5);
        ok &= (run_cmd("G7SMC.EXE /watch /polls:5 /interval:500") == 0u &&
               strstr(g_stdout_buf, "poll=2 state=live seq=4") != NULL &&
               strstr(g_stdout_buf, "thermal=high") != NULL &&
               strstr(g_stdout_buf, "thermal=very_high") != NULL &&
               strstr(g_stdout_buf, "thermal=held_very_high") != NULL &&
               strstr(g_stdout_buf, "poll=5 ") != NULL);

        /* Fanless Mac at 90 C -> fans_zero_hot=no */
        sim_reset();
        make_g9sm(s1, 2u, 0x0037u, 80u, 1u, 1u, 0u, 900, 340, 0u, 0u, 0u, 0u);
        make_g9sm(s2, 4u, 0x0037u, 80u, 1u, 1u, 0u, 905, 340, 0u, 0u, 0u, 0u);
        push_smc(s1); push_smc(s2);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 0u &&
               has_line(g_stdout_buf, "power.thermal_band=high") &&
               has_line(g_stdout_buf, "power.fans_zero_hot=no"));

        /* AC charging deficit drain: 12% -> 10% while ext=1, chg=1 -> draining + battery_alert=low */
        sim_reset();
        make_g9sm(s1, 2u, 0x03FFu, 12u, 1u, 1u, 1u, 500, 310, 1200u, 1200u, 5349u, 5777u);
        make_g9sm(s2, 4u, 0x03FFu, 10u, 1u, 1u, 1u, 500, 310, 1200u, 1200u, 5349u, 5777u);
        push_smc(s1); push_smc(s2);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 0u &&
               has_line(g_stdout_buf, "power.charging=draining") &&
               has_line(g_stdout_buf, "power.battery_alert=low"));

        emit_scenario("seq_wrap_thermal_hysteresis_fanless_and_ac_drain", ok,
                      "Handles 32-bit seq wrap, thermal band hysteresis, fanless Macs, and AC deficit drain");
    }

    /* 8. G9TP input schema validation & scroll mode classification */
    {
        int ok = 1;
        /* 3-byte PS/2 fallback active (no native wheel, G9TP flags=1) */
        sim_reset();
        g_mouse_wheel = 0;
        make_g9tp(g_tp_raw, 1u, 42u);
        make_g9sm(s1, 2u, 0x03FFu, 80u, 1u, 1u, 1u, 500, 310, 1200u, 1200u, 5000u, 5000u);
        make_g9sm(s2, 4u, 0x03FFu, 80u, 1u, 1u, 1u, 500, 310, 1200u, 1200u, 5000u, 5000u);
        push_smc(s1); push_smc(s2);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 0u &&
               has_line(g_stdout_buf, "input.g9tp_status=ok") &&
               has_line(g_stdout_buf, "input.g9tp_fallback=yes") &&
               has_line(g_stdout_buf, "input.scroll_mode=g9tp_fallback_ready"));

        /* Bad G9TP magic, bad flags (bit 1 set), non-zero reserved, short length */
        sim_reset();
        make_g9tp(g_tp_raw, 0u, 0u); g_tp_raw[0] = 'X';
        push_smc(s1); push_smc(s2);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 0u &&
               has_line(g_stdout_buf, "input.g9tp_status=no_signature"));

        sim_reset();
        make_g9tp(g_tp_raw, 0x0002u, 0u);
        push_smc(s1); push_smc(s2);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 0u &&
               has_line(g_stdout_buf, "input.g9tp_status=bad_flags"));

        sim_reset();
        make_g9tp(g_tp_raw, 0u, 0u); g_tp_raw[15] = 1u;
        push_smc(s1); push_smc(s2);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 0u &&
               has_line(g_stdout_buf, "input.g9tp_status=nonzero_reserved"));

        sim_reset();
        g_tp_len = 8u;
        push_smc(s1); push_smc(s2);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 0u &&
               has_line(g_stdout_buf, "input.g9tp_status=bad_ioctl_len"));

        /* No mouse, no keyboard, no trackpad -> input.availability=unavailable, power still exits 0 */
        sim_reset();
        g_mouse_present = 0; g_mouse_buttons = 0; g_mouse_wheel = 0; g_kbd_type = 0;
        g_info_resp.capabilities = GXP_CAP_SMC;
        g_tp_fail = 1; g_tp_err = ERROR_NOT_SUPPORTED;
        push_smc(s1); push_smc(s2);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250") == 0u &&
               has_line(g_stdout_buf, "input.availability=unavailable") &&
               has_line(g_stdout_buf, "input.scroll_mode=unavailable"));

        emit_scenario("g9tp_input_validation_and_scroll_modes", ok,
                      "Validates G9TP magic/ver/size/flags/reserved/len and reports scroll mode & availability independently");
    }

    /* 9. Privacy zero-leak audit (/out file + stdout: no paths, chip/board IDs, addresses, or keys) */
    {
        sim_reset();
        make_g9sm(s1, 10u, 0x03FFu, 84u, 1u, 1u, 1u, 523, 315, 1400u, 1420u, 5349u, 5777u);
        make_g9sm(s2, 12u, 0x03FFu, 85u, 1u, 1u, 1u, 525, 315, 1410u, 1430u, 5349u, 5777u);
        push_smc(s1); push_smc(s2);
        rc = run_cmd("G7SMC.EXE /probe /out:C:\\Users\\SecretAlice\\MyMachine\\probe.txt");
        int ok = (rc == 0u && g_file_open_handles == 0 &&
                  has_line(g_file_buf, "privacy=sanitized_no_identifiers") &&
                  has_line(g_file_buf, "summary.power_result=PASS") &&
                  strstr(g_file_buf, "SecretAlice") == NULL &&
                  strstr(g_file_buf, "MyMachine") == NULL &&
                  strstr(g_file_buf, "probe.txt") == NULL &&
                  strstr(g_stdout_buf, "SecretAlice") == NULL &&
                  strstr(g_file_buf, "SECRET_CSD_POISON") == NULL &&
                  strstr(g_file_buf, "6031") == NULL &&
                  strstr(g_file_buf, "24625") == NULL &&
                  strstr(g_file_buf, "0x46") == NULL &&
                  strstr(g_file_buf, "Glass7") == NULL &&
                  strstr(g_file_buf, "GlassXP") == NULL &&
                  strstr(g_file_buf, "FD000") == NULL &&
                  strstr(g_file_buf, "FE000") == NULL &&
                  strstr(g_file_buf, "TC0P") == NULL &&
                  strstr(g_file_buf, "B0FC") == NULL);
        emit_scenario("privacy_zero_leak_in_probe_reports", ok,
                      "Confirms zero local paths, chip/board IDs, device paths, BIOS addresses, CSD text, or SMC keys in output");
    }

    /* 10. Optional tray & GUI lifecycle (V2 504-byte NOTIFYICONDATAA, 128-char tip, TaskbarCreated, resume, shutdown, concurrency) */
    {
        sim_reset();
        g_drv_present = 0; /* Recover when driver comes online on timer */
        make_g9sm(s1, 10u, 0x03FFu, 84u, 1u, 1u, 1u, 523, 315, 1400u, 1420u, 5349u, 5777u);
        make_g9sm(s2, 12u, 0x03FFu, 84u, 1u, 1u, 1u, 525, 315, 1410u, 1430u, 5349u, 5777u);
        push_smc(s1); push_smc(s2); push_smc(s2); push_smc(s2); push_smc(s2);
        push_gui_evt(WM_TIMER, 1u, 0, 2000u, 1, -1);
        push_gui_evt(WM_TIMER, 1u, 0, 2000u, -1, -1);
        push_gui_evt(WM_PAINT, 0u, 0, 0u, -1, -1);
        push_gui_evt(WM_APP + 17u, 1u, WM_LBUTTONUP, 0u, -1, -1);
        push_gui_evt(WM_CLOSE, 0u, 0, 0u, -1, -1);
        push_gui_evt(g_taskbar_msg, 0u, 0, 0u, -1, 1);
        push_gui_evt(WM_POWERBROADCAST, 0x0004u, 0, 0u, -1, -1);
        push_gui_evt(WM_POWERBROADCAST, 0x0012u, 0, 20000u, -1, -1);
        push_gui_evt(WM_POWERBROADCAST, 0x0007u, 0, 5000u, -1, -1);
        push_gui_evt(WM_TIMER, 1u, 0, 6000u, -1, -1); /* 5s + 6s = 11s -> STALE */
        push_gui_evt(WM_QUERYENDSESSION, 0u, 0, 0u, -1, -1);
        push_gui_evt(WM_ENDSESSION, 1u, 0, 0u, -1, -1);

        rc = run_cmd("G7SMC.EXE /tray");
        int ok_tray = (rc == 0u &&
                       g_free_console_calls == 1 &&
                       g_drv_contract_violations == 0 &&
                       g_drv_open_handles == 0 &&
                       g_tray_last_cbsize == (DWORD)FIELD_OFFSET(NOTIFYICONDATAA, guidItem) &&
                       g_tray_tip_overflow == 0 &&
                       g_tray_add_calls >= 2 &&
                       g_tray_del_calls >= 1 &&
                       g_tray_active == 0 &&
                       g_icons_created > 0 &&
                       g_icons_created == g_icons_destroyed &&
                       g_defwnd_pbt_calls == 3 &&
                       g_timer_killed >= 1 &&
                       g_win_destroyed == 1 &&
                       g_paint_calls >= 1 &&
                       strstr(g_win_title, "STALE") != NULL);

        /* Right-click Exit + live tooltip contents check (battery/AC/temps/fans) */
        sim_reset();
        make_g9sm(s1, 10u, 0x03FFu, 84u, 1u, 1u, 1u, 523, 315, 1400u, 1420u, 5349u, 5777u);
        make_g9sm(s2, 12u, 0x03FFu, 84u, 1u, 1u, 1u, 525, 315, 1410u, 1430u, 5349u, 5777u);
        push_smc(s1); push_smc(s2);
        push_gui_evt(WM_TIMER, 1u, 0, 2000u, -1, -1);
        g_menu_return_cmd = 1003u;
        push_gui_evt(WM_APP + 17u, 1u, WM_RBUTTONUP, 0u, -1, -1);
        rc = run_cmd("G7SMC.EXE /tray");
        int ok_menu = (rc == 0u && g_win_destroyed == 1 && g_tray_active == 0 &&
                       g_icons_created == g_icons_destroyed &&
                       strstr(g_tray_last_tip, "84% chg") != NULL &&
                       strstr(g_tray_last_tip, "SoC 52.5C") != NULL &&
                       strstr(g_tray_last_tip, "Batt 31.5C") != NULL);

        /* /fallback-tray suppresses tray icon when Win32 battery exists */
        sim_reset();
        push_smc(s1);
        push_gui_evt(WM_CLOSE, 0u, 0, 0u, -1, -1);
        rc = run_cmd("G7SMC.EXE /gui /fallback-tray");
        int ok_fb = (rc == 0u && g_tray_add_calls == 0 && g_win_destroyed == 1);

        /* Single-instance GUI activates existing window while /probe STILL runs concurrently */
        sim_reset();
        g_existing_window = 1;
        rc = run_cmd("G7SMC.EXE /gui");
        int ok_dup = (rc == 0u && g_existing_restored == 1 && g_drv_open_calls == 0);

        sim_reset();
        g_existing_window = 1;
        push_smc(s1); push_smc(s2);
        rc = run_cmd("G7SMC.EXE /probe /polls:2 /interval:250");
        int ok_conc = (rc == 0u && g_existing_restored == 0 && g_drv_open_calls >= 2);

        emit_scenario("tray_gui_lifecycle_and_probe_concurrency",
                      ok_tray && ok_menu && ok_fb && ok_dup && ok_conc,
                      "Verifies V2 x64 tray tooltip (batt/AC/temps), TaskbarCreated, paired resume grace, WM_ENDSESSION, and /probe concurrency");
    }

    /* 11. CLI usage validation, /help, /version, and /out write failure (exit 8) */
    {
        int ok = 1;
        sim_reset(); ok &= (run_cmd("G7SMC.EXE /help") == 0u && strstr(g_stdout_buf, "/probe") != NULL);
        sim_reset(); ok &= (run_cmd("G7SMC.EXE /?") == 0u && strstr(g_stdout_buf, "Exit codes:") != NULL);
        sim_reset(); ok &= (run_cmd("G7SMC.EXE /version") == 0u && strstr(g_stdout_buf, "G7SMC") != NULL);
        sim_reset(); ok &= (run_cmd("G7SMC.EXE /unknown") == 2u);
        sim_reset(); ok &= (run_cmd("G7SMC.EXE /probe /tray") == 2u);
        sim_reset(); ok &= (run_cmd("G7SMC.EXE /probe /polls:1") == 2u);
        sim_reset(); ok &= (run_cmd("G7SMC.EXE /probe /polls:17") == 2u);
        sim_reset(); ok &= (run_cmd("G7SMC.EXE /probe /interval:100") == 2u);
        sim_reset(); ok &= (run_cmd("G7SMC.EXE /probe /interval:5001") == 2u);
        sim_reset(); ok &= (run_cmd("G7SMC.EXE /probe /fallback-tray") == 2u);
        sim_reset(); ok &= (run_cmd("G7SMC.EXE /probe /out:a.txt /out:b.txt") == 2u);
        sim_reset(); ok &= (run_cmd("G7SMC.EXE /tray /polls:3") == 2u);

        /* Write error -> exit 8, zero leaked handles */
        sim_reset();
        g_file_write_fail = 1;
        make_g9sm(s1, 2u, 0x03FFu, 80u, 1u, 1u, 1u, 500, 310, 1200u, 1200u, 5000u, 5000u);
        make_g9sm(s2, 4u, 0x03FFu, 80u, 1u, 1u, 1u, 502, 310, 1200u, 1200u, 5000u, 5000u);
        push_smc(s1); push_smc(s2);
        ok &= (run_cmd("G7SMC.EXE /probe /polls:2 /interval:250 /out:C:\\NOPE\\OUT.TXT") == 8u &&
               g_file_open_handles == 0);

        emit_scenario("cli_usage_help_version_and_write_error", ok,
                      "Verifies /help, /version, strict /probe usage bounds (exit 2), and /out write failure (exit 8)");
    }

    fputs("\n  ],\n", stdout);
    printf("  \"all_passed\": %s\n}\n", g_all_ok ? "true" : "false");
    return g_all_ok ? 0 : 1;
}
'''


def sha256_file(path: Path) -> str:
    return sha256(path.read_bytes()).hexdigest()


def git_rev() -> str:
    try:
        return subprocess.check_output(
            ["git", "-C", str(DIR), "rev-parse", "--short=12", "HEAD"],
            text=True,
            stderr=subprocess.DEVNULL,
        ).strip()
    except Exception:
        return "unknown"


def extract_gxp_path(gxp_h: Path) -> str:
    text = gxp_h.read_text(encoding="utf-8")
    m = re.search(r'#\s*define\s+GXP_PATH\s+"([^"]+)"', text)
    if not m:
        raise ValueError(f"GXP_PATH macro not found in {gxp_h}")
    return m.group(1).replace("\\\\", "\\")


def rva_to_offset(rva: int, sections: list[dict]) -> int | None:
    for s in sections:
        vstart = s["va"]
        vsize = max(s["vsz"], s["rsz"])
        if vstart <= rva < vstart + vsize:
            off = s["ra"] + (rva - vstart)
            if off < s["ra"] + s["rsz"]:
                return off
    return None


def compute_pe_checksum(data: bytes, checksum_offset: int) -> int:
    total = 0
    n = len(data)
    for off in range(0, n, 2):
        if off == checksum_offset or off == checksum_offset + 2:
            continue
        w = data[off] | ((data[off + 1] << 8) if off + 1 < n else 0)
        total += w
        total = (total & 0xFFFF) + (total >> 16)
    total = (total & 0xFFFF) + (total >> 16)
    return total + n


def parse_rsrc_entries(data: bytes, rsrc_rva: int, rsrc_raw: int, sections: list[dict]) -> tuple[dict, list[int]]:
    """Walk the 3-level PE .rsrc tree and return {(type_id, res_id): raw_bytes} and directory timestamps."""
    timestamps: list[int] = []
    resources: dict[tuple[int, int], bytes] = {}

    def walk(dir_off: int, depth: int, path_ids: list[int]) -> None:
        if dir_off + 16 > len(data):
            return
        _chars, ts, _maj, _min, n_named, n_id = struct.unpack_from("<IIHHHH", data, dir_off)
        timestamps.append(ts)
        count = n_named + n_id
        for i in range(count):
            ent_off = dir_off + 16 + i * 8
            if ent_off + 8 > len(data):
                break
            name_or_id, sub_off = struct.unpack_from("<II", data, ent_off)
            is_dir = bool(sub_off & 0x80000000)
            target = rsrc_raw + (sub_off & 0x7FFFFFFF)
            if is_dir and depth < 3:
                walk(target, depth + 1, path_ids + [name_or_id])
            elif not is_dir and depth == 2:
                if target + 16 <= len(data):
                    data_rva, data_sz, _cp, _rsv = struct.unpack_from("<IIII", data, target)
                    file_off = rva_to_offset(data_rva, sections)
                    if file_off is not None and file_off + data_sz <= len(data):
                        resources[(path_ids[0], path_ids[1])] = data[file_off:file_off + data_sz]

    walk(rsrc_raw, 0, [])
    return resources, timestamps


def audit_pe32_plus(binary: Path, objdump: str, gxp_inc: Path) -> dict:
    data = binary.read_bytes()
    if len(data) < 0x100 or data[:2] != b"MZ":
        raise ValueError("not an MZ/PE binary")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe_off:pe_off + 4] != b"PE\x00\x00":
        raise ValueError("missing PE signature")

    machine, num_sec, timestamp, _, _, opt_sz, _chars = struct.unpack_from("<HHIIIHH", data, pe_off + 4)
    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    os_maj, os_min, _, _, sub_maj, sub_min = struct.unpack_from("<HHHHHH", data, opt_off + 40)
    checksum_off = opt_off + 64
    stored_checksum = struct.unpack_from("<I", data, checksum_off)[0]
    calc_checksum = compute_pe_checksum(data, checksum_off)
    subsystem, dll_chars = struct.unpack_from("<HH", data, opt_off + 68)
    num_rva_sizes = struct.unpack_from("<I", data, opt_off + 108)[0]
    dd_off = opt_off + 112

    data_dirs = []
    for i in range(min(num_rva_sizes, 16)):
        rva, sz = struct.unpack_from("<II", data, dd_off + i * 8)
        data_dirs.append((rva, sz))

    sec_off = opt_off + opt_sz
    sections = []
    wx_sections = []
    for i in range(num_sec):
        s = sec_off + i * 40
        sname = data[s:s + 8].rstrip(b"\x00").decode("ascii", "replace")
        vsz, va, rsz, ra = struct.unpack_from("<IIII", data, s + 8)
        sch = struct.unpack_from("<I", data, s + 36)[0]
        if (sch & 0x20000000) and (sch & 0x80000000):
            wx_sections.append(sname)
        sections.append({"name": sname, "vsz": vsz, "va": va, "rsz": rsz, "ra": ra, "ch": sch})

    # Verify .reloc has genuine DIR64 (type 10) entries.
    reloc_rva, reloc_sz = data_dirs[5]
    dir64_count = 0
    if reloc_rva and reloc_sz:
        ro = rva_to_offset(reloc_rva, sections)
        if ro is not None:
            pos = ro
            end = min(ro + reloc_sz, len(data))
            while pos + 8 <= end:
                _page_rva, blk_sz = struct.unpack_from("<II", data, pos)
                if blk_sz < 8:
                    break
                entries = (blk_sz - 8) // 2
                for j in range(entries):
                    ent = struct.unpack_from("<H", data, pos + 8 + j * 2)[0]
                    if (ent >> 12) == 10:
                        dir64_count += 1
                pos += blk_sz

    # Verify .pdata Exception Directory & AMD64 UNWIND_INFO version 1.
    exc_rva, exc_sz = data_dirs[3]
    pdata_funcs = 0
    unwind_versions: set[int] = set()
    if exc_rva and exc_sz and (exc_sz % 12) == 0:
        eo = rva_to_offset(exc_rva, sections)
        if eo is not None:
            pdata_funcs = exc_sz // 12
            for j in range(pdata_funcs):
                _begin, _end, unw_rva = struct.unpack_from("<III", data, eo + j * 12)
                uo = rva_to_offset(unw_rva, sections)
                if uo is not None and uo < len(data):
                    unwind_versions.add(data[uo] & 0x07)

    # Verify embedded .rsrc RT_MANIFEST (24, 1) and RT_VERSION (16, 1).
    rsrc_rva, rsrc_sz = data_dirs[2]
    rsrc_timestamps: list[int] = []
    manifest_info: dict = {"present": False}
    version_info: dict = {"present": False}
    if rsrc_rva and rsrc_sz:
        ro = rva_to_offset(rsrc_rva, sections)
        if ro is not None:
            res_map, rsrc_timestamps = parse_rsrc_entries(data, rsrc_rva, ro, sections)
            m_bytes = res_map.get((24, 1))
            if m_bytes:
                m_text = m_bytes.decode("utf-8", errors="strict")
                root = ET.fromstring(m_text)
                guids = {
                    el.attrib.get("Id", "").lower()
                    for el in root.iter()
                    if el.tag.endswith("supportedOS")
                }
                arch_ok = any(
                    el.tag.endswith("assemblyIdentity")
                    and el.attrib.get("processorArchitecture") == "amd64"
                    for el in root.iter()
                )
                as_invoker_ok = any(
                    el.tag.endswith("requestedExecutionLevel")
                    and el.attrib.get("level") == "asInvoker"
                    and el.attrib.get("uiAccess") == "false"
                    for el in root.iter()
                )
                manifest_info = {
                    "present": True,
                    "size_bytes": len(m_bytes),
                    "amd64_identity": arch_ok,
                    "as_invoker": as_invoker_ok,
                    "supported_os_guids": sorted(guids),
                    "exact_nt60_to_nt63_guids": guids == EXPECTED_OS_GUIDS,
                }
            v_bytes = res_map.get((16, 1))
            if v_bytes:
                sig_idx = v_bytes.find(struct.pack("<I", 0xFEEF04BD))
                if sig_idx >= 0 and sig_idx + 52 <= len(v_bytes):
                    ffi = struct.unpack_from("<13I", v_bytes, sig_idx)
                    file_os = ffi[8]
                    file_type = ffi[9]
                    version_info = {
                        "present": True,
                        "size_bytes": len(v_bytes),
                        "signature_ok": True,
                        "file_os_nt_win32": file_os == 0x00040004,
                        "file_type_app": file_type == 1,
                    }

    # Parse imports from objdump -p.
    hdr = subprocess.check_output([objdump, "-p", str(binary)], text=True)
    imports: dict[str, list[str]] = {}
    cur_dll = None
    for line in hdr.splitlines():
        m = re.match(r"^\s*DLL Name:\s*(\S+)", line)
        if m:
            cur_dll = m.group(1)
            imports[cur_dll] = []
            continue
        if cur_dll:
            m2 = re.match(r"^\s*[0-9a-fA-F]+\s+(?:<none>|\d+)\s+[0-9a-fA-F]+\s+(\S+)\s*$", line)
            if m2:
                imports[cur_dll].append(m2.group(1))
            elif line.strip() == "":
                cur_dll = None

    unexpected_dlls = sorted(set(imports) - set(VISTA_SP2_X64_EXPORTS))
    unexpected_syms = {}
    for dll, syms in imports.items():
        bad = sorted(set(syms) - VISTA_SP2_X64_EXPORTS.get(dll, set()))
        if bad:
            unexpected_syms[dll] = bad

    # Disassembly & raw binary safety scan.
    dis = subprocess.check_output([objdump, "-d", str(binary)], text=True)
    port_ops = re.findall(r"\t(in[bwl]?|out[bwl]?|ins[bwd]?|outs[bwd]?)\s", dis, re.I)
    priv_ops = re.findall(r"\t(rdmsr|wrmsr|lgdt|lidt|lldt|ltr|cli|sti|hlt|int)\b", dis, re.I)
    bios_addrs_dis = re.findall(r"0x0*f[de]000\b|0x0*fd040\b|0x0*fd080\b|0x0*e0000\b", dis, re.I)
    bios_addrs_bin = any(
        struct.pack("<I", addr) in data
        for addr in (0x000FD000, 0x000FD040, 0x000FD080, 0x000FE000, 0x000E0000)
    )

    gxp_h = (gxp_inc / "gxp.h").resolve()
    expected_gxp_path = extract_gxp_path(gxp_h)
    expected_gxp_bytes = expected_gxp_path.encode("ascii") + b"\x00"
    has_expected_path = expected_gxp_bytes in data
    has_wrong_glassxp_path = (expected_gxp_path != "\\\\.\\GlassXP") and (b"\\\\.\\GlassXP" in data)

    # Deterministic dual-build SHA-256 verification.
    with tempfile.TemporaryDirectory() as tmp:
        rebuilt = Path(tmp) / "G7SMC.EXE"
        rebuild_cmd = ["make", "-C", str(DIR), "all", f"OUT={rebuilt}"]
        if gxp_inc != (DIR / "../../include").resolve():
            rebuild_cmd.append(f"GXP_INC={gxp_inc}")
        subprocess.run(
            rebuild_cmd,
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        deterministic = sha256_file(rebuilt) == sha256_file(binary)

    checks = {
        "machine_amd64": machine == 0x8664,
        "pe32_plus_magic": magic == 0x020B,
        "timestamp_zero": timestamp == 0,
        "os_version_6_0": (os_maj, os_min) == (6, 0),
        "subsystem_version_6_0": (sub_maj, sub_min) == (6, 0),
        "subsystem_windows_cui": subsystem == 3,
        "dll_chars_dynamicbase_nx_no_highentropy": (dll_chars & 0x0160) == 0x0140,
        "pe_checksum_valid": stored_checksum != 0 and stored_checksum == calc_checksum,
        "zero_wx_sections": len(wx_sections) == 0,
        "nonempty_dir64_relocs": dir64_count > 0,
        "pdata_unwind_v1_ok": pdata_funcs > 0 and unwind_versions == {1},
        "rsrc_timestamps_zero": bool(rsrc_timestamps) and all(t == 0 for t in rsrc_timestamps),
        "manifest_present_and_valid": bool(
            manifest_info.get("present")
            and manifest_info.get("amd64_identity")
            and manifest_info.get("as_invoker")
            and manifest_info.get("exact_nt60_to_nt63_guids")
        ),
        "version_resource_valid": bool(
            version_info.get("present")
            and version_info.get("signature_ok")
            and version_info.get("file_os_nt_win32")
            and version_info.get("file_type_app")
        ),
        "dll_allowlist_ok": len(unexpected_dlls) == 0 and set(imports) == set(VISTA_SP2_X64_EXPORTS),
        "vista_sp2_exports_ok": bool(imports) and all(len(v) > 0 for v in imports.values()) and len(unexpected_syms) == 0,
        "zero_port_io": len(port_ops) == 0,
        "zero_privileged_ops": len(priv_ops) == 0,
        "zero_direct_bios_addresses": len(bios_addrs_dis) == 0 and not bios_addrs_bin,
        "contains_active_gxp_path": has_expected_path and not has_wrong_glassxp_path,
        "deterministic_rebuild": deterministic,
    }

    return {
        "binary_name": binary.name,
        "size_bytes": len(data),
        "sha256": sha256_file(binary),
        "sections": [s["name"] for s in sections],
        "checksum": f"0x{stored_checksum:08x}",
        "dll_characteristics": f"0x{dll_chars:04x}",
        "dir64_reloc_count": dir64_count,
        "pdata_function_count": pdata_funcs,
        "manifest": manifest_info,
        "version_resource": version_info,
        "imports": {k: sorted(v) for k, v in sorted(imports.items())},
        "import_count": sum(len(v) for v in imports.values()),
        "unexpected_dlls": unexpected_dlls,
        "unexpected_symbols": unexpected_syms,
        "checks": checks,
        "all_passed": all(checks.values()),
    }


def run_e2e_scenarios(host_cc: str, gxp_inc: Path) -> dict:
    with tempfile.TemporaryDirectory() as tmp:
        tdir = Path(tmp)
        harness = tdir / "e2e_harness.c"
        exe = tdir / "e2e_harness"
        harness.write_text(E2E_HARNESS_C, encoding="ascii")
        cmd = [
            host_cc,
            "-std=c99",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(DIR),
        ]
        if gxp_inc.resolve() != (DIR / "../../include").resolve():
            cmd.extend(["-I", str(gxp_inc.resolve()), "-DG7SMC_CUSTOM_GXP_INC=1"])
        cmd.extend([str(harness), "-o", str(exe)])
        subprocess.run(cmd, check=True)
        proc = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
        if not proc.stdout.strip():
            raise RuntimeError(f"E2E harness produced no output (rc={proc.returncode}): {proc.stderr}")
        data = json.loads(proc.stdout)
        if proc.returncode != 0:
            data["all_passed"] = False
        return data


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True, help="Path to built G7SMC.EXE")
    parser.add_argument("--objdump", default="x86_64-w64-mingw32-objdump")
    parser.add_argument("--host-cc", default="cc")
    parser.add_argument("--gxp-inc", type=Path, default=(DIR / "../../include"))
    parser.add_argument("--audit-only", action="store_true", help="Run PE32+ binary audit only")
    parser.add_argument("--report", type=Path, help="Optional output path for JSON artifact")
    args = parser.parse_args()

    gxp_inc = args.gxp_inc
    if not gxp_inc.is_absolute():
        gxp_inc = (DIR / gxp_inc).resolve()

    pe_audit = audit_pe32_plus(args.binary.resolve(), args.objdump, gxp_inc)
    e2e = None if args.audit_only else run_e2e_scenarios(args.host_cc, gxp_inc)
    overall = bool(pe_audit["all_passed"] and (True if e2e is None else e2e["all_passed"]))

    result = {
        "component": "Glass7/drivers/smc/G7SMC.EXE",
        "git_commit": git_rev(),
        "qualification_scope": "cross_build_and_host_e2e_only" if e2e is not None else "cross_build_pe_audit_only",
        "targets": [
            "Windows Vista SP2 (NT 6.0.6002 AMD64)",
            "Windows 7 SP1 (NT 6.1.7601 AMD64)",
            "Windows 8.1 (NT 6.3.9600 AMD64)",
        ],
        "on_device_verified": False,
        "source_sha256": sha256_file(SRC),
        "manifest_sha256": sha256_file(MANIFEST_SRC),
        "rc_sha256": sha256_file(RC_SRC),
        "gxp_header_sha256": sha256_file(gxp_inc / "gxp.h"),
        "pe32_plus_audit": pe_audit,
        "e2e_scenarios": e2e,
        "overall_pass": overall,
    }

    text = json.dumps(result, indent=2, sort_keys=True) + "\n"
    if args.report:
        os.umask(0o077)
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(text, encoding="utf-8")
    else:
        sys.stdout.write(text)
    return 0 if overall else 1


if __name__ == "__main__":
    sys.exit(main())
