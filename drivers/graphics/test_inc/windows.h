/* Minimal host-test Win32 surface for end-to-end testing of real g7gfx.c. */
#ifndef G7GFX_TEST_WINDOWS_H
#define G7GFX_TEST_WINDOWS_H

#include <stddef.h>
#include <stdint.h>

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
typedef void     *HDC;
typedef void     *HBRUSH;
typedef void     *HICON;
typedef void     *HCURSOR;
typedef void     *HMENU;
typedef void     *HGDIOBJ;
typedef void     *HKEY;
typedef void    (*FARPROC)(void);
typedef DWORD     COLORREF;
typedef LRESULT (*WNDPROC)(HWND, UINT, WPARAM, LPARAM);
typedef BOOL    (*PHANDLER_ROUTINE)(DWORD);
#define VOID void
typedef int      *PBOOL;

#define WINAPI
#define CALLBACK
#define TRUE  1
#define FALSE 0
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)

#define RGB(r, g, b) ((COLORREF)(((BYTE)(r)) | ((WORD)((BYTE)(g)) << 8) | (((DWORD)(BYTE)(b)) << 16)))

#define GENERIC_READ            0x80000000u
#define GENERIC_WRITE           0x40000000u
#define FILE_SHARE_READ         0x00000001u
#define FILE_SHARE_WRITE        0x00000002u
#define CREATE_ALWAYS           2u
#define OPEN_EXISTING           3u
#define FILE_ATTRIBUTE_DIRECTORY 0x00000010u
#define FILE_ATTRIBUTE_NORMAL   0x00000080u

#define STD_INPUT_HANDLE        ((DWORD)-10)
#define STD_OUTPUT_HANDLE       ((DWORD)-11)

#define ERROR_SUCCESS           0u
#define ERROR_FILE_NOT_FOUND    2u
#define ERROR_PATH_NOT_FOUND    3u
#define ERROR_ACCESS_DENIED     5u
#define ERROR_WRITE_FAULT       29u
#define ERROR_GEN_FAILURE       31u
#define ERROR_NOT_SUPPORTED     50u

#define HKEY_LOCAL_MACHINE      ((HKEY)(uintptr_t)0x80000002u)
#define KEY_READ                0x00020019u
#define REG_SZ                  1u
#define REG_EXPAND_SZ           2u
#define REG_BINARY              3u
#define REG_DWORD               4u
#define REG_MULTI_SZ            7u

#define SM_CXSCREEN             0
#define SM_CYSCREEN             1
#define SM_MOUSEPRESENT         19
#define SM_CLEANBOOT            67
#define SM_CMONITORS            80

#define HORZRES                 8
#define VERTRES                 10
#define BITSPIXEL               12
#define PLANES                  14
#define LOGPIXELSX              88
#define LOGPIXELSY              90
#define VREFRESH                116

#define WS_POPUP                0x80000000u
#define WS_EX_TOPMOST           0x00000008u
#define WS_EX_TOOLWINDOW        0x00000080u
#define WS_EX_NOACTIVATE        0x08000000u
#define SW_SHOWNA               8
#define PM_REMOVE               0x0001u
#define WM_ERASEBKGND           0x0014u

#define DM_BITSPERPEL           0x00040000u
#define DM_PELSWIDTH            0x00080000u
#define DM_PELSHEIGHT           0x00100000u
#define DM_DISPLAYFREQUENCY     0x00400000u

#define KEY_EVENT               0x0001u
#define VK_ESCAPE               0x1Bu

typedef struct { LONG left, top, right, bottom; } RECT;
typedef struct { LONG x, y; } POINT;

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
    WORD  wProcessorArchitecture, wReserved;
    DWORD dwPageSize;
    void *lpMinimumApplicationAddress, *lpMaximumApplicationAddress;
    DWORD dwActiveProcessorMask, dwNumberOfProcessors, dwProcessorType, dwAllocationGranularity;
    WORD  wProcessorLevel, wProcessorRevision;
} SYSTEM_INFO, *LPSYSTEM_INFO;

typedef struct {
    DWORD cb;
    char  DeviceName[32];
    char  DeviceString[128];
    DWORD StateFlags;
    char  DeviceID[128];
    char  DeviceKey[128];
} DISPLAY_DEVICEA;

typedef struct {
    char  dmDeviceName[32];
    WORD  dmSpecVersion;
    WORD  dmDriverVersion;
    WORD  dmSize;
    WORD  dmDriverExtra;
    DWORD dmFields;
    DWORD dmBitsPerPel;
    DWORD dmPelsWidth;
    DWORD dmPelsHeight;
    DWORD dmDisplayFlags;
    DWORD dmDisplayFrequency;
} DEVMODEA;

typedef struct {
    UINT        style;
    WNDPROC     lpfnWndProc;
    int         cbClsExtra, cbWndExtra;
    HINSTANCE   hInstance;
    HICON       hIcon;
    HCURSOR     hCursor;
    HBRUSH      hbrBackground;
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
    BOOL bKeyDown;
    WORD wRepeatCount;
    WORD wVirtualKeyCode;
    WORD wVirtualScanCode;
    union {
        WCHAR UnicodeChar;
        char  AsciiChar;
    } uChar;
    DWORD dwControlKeyState;
} KEY_EVENT_RECORD;

typedef struct {
    WORD EventType;
    union {
        KEY_EVENT_RECORD KeyEvent;
    } Event;
} INPUT_RECORD;

/* Forward declarations provided by e2e_host_test.c */
DWORD       GetLastError(void);
void        SetLastError(DWORD err);
ULONGLONG   GetTickCount64(void);
void        Sleep(DWORD ms);
HANDLE      GetStdHandle(DWORD id);
const char *GetCommandLineA(void);
void        ExitProcess(UINT code);
BOOL        WriteFile(HANDLE h, const void *buf, DWORD len, DWORD *written, void *ov);
BOOL        FlushFileBuffers(HANDLE h);
BOOL        CloseHandle(HANDLE h);
HANDLE      CreateFileA(const char *path, DWORD access, DWORD share, void *sa,
                        DWORD disp, DWORD flags, HANDLE tmpl);
BOOL        DeviceIoControl(HANDLE h, DWORD code, void *inb, DWORD inl,
                            void *outb, DWORD outl, DWORD *ret, void *ov);
HMODULE     GetModuleHandleA(const char *name);
FARPROC     GetProcAddress(HMODULE mod, const char *name);
BOOL        GetVersionExA(OSVERSIONINFOA *vi);
void        GetSystemInfo(SYSTEM_INFO *si);
DWORD       GetSystemDirectoryA(char *buf, DWORD size);
DWORD       GetFileAttributesA(const char *path);
BOOL        GetConsoleMode(HANDLE h, DWORD *mode);
BOOL        FlushConsoleInputBuffer(HANDLE h);
BOOL        PeekConsoleInputA(HANDLE h, INPUT_RECORD *buf, DWORD len, DWORD *read);
BOOL        ReadConsoleInputA(HANDLE h, INPUT_RECORD *buf, DWORD len, DWORD *read);
BOOL        SetConsoleCtrlHandler(PHANDLER_ROUTINE fn, BOOL add);

LONG        RegOpenKeyExA(HKEY root, const char *subkey, DWORD opt, DWORD sam, HKEY *out);
LONG        RegCloseKey(HKEY key);
LONG        RegEnumKeyExA(HKEY key, DWORD idx, char *name, DWORD *len,
                          void *rsv, char *cls, DWORD *clsLen, void *ft);
LONG        RegQueryValueExA(HKEY key, const char *name, void *rsv, DWORD *type,
                             BYTE *data, DWORD *len);

int         GetSystemMetrics(int idx);
HDC         GetDC(HWND hwnd);
int         ReleaseDC(HWND hwnd, HDC dc);
int         GetDeviceCaps(HDC dc, int idx);
BOOL        EnumDisplayDevicesA(const char *dev, DWORD idx, DISPLAY_DEVICEA *dd, DWORD flags);
BOOL        EnumDisplaySettingsA(const char *dev, DWORD modeNum, DEVMODEA *dm);
LONG        ChangeDisplaySettingsExA(const char *dev, DEVMODEA *dm, HWND hwnd, DWORD flags, void *lparam);
BOOL        GetCursorPos(POINT *pt);
BOOL        SetCursorPos(int x, int y);
WORD        RegisterClassA(const WNDCLASSA *wc);
BOOL        UnregisterClassA(const char *cls, HINSTANCE inst);
HWND        CreateWindowExA(DWORD ex, const char *cls, const char *title, DWORD style,
                            int x, int y, int w, int h, HWND parent, HMENU menu,
                            HINSTANCE inst, void *param);
BOOL        DestroyWindow(HWND hwnd);
BOOL        ShowWindow(HWND hwnd, int cmd);
BOOL        UpdateWindow(HWND hwnd);
BOOL        PeekMessageA(MSG *msg, HWND hwnd, UINT minm, UINT maxm, UINT remove);
BOOL        TranslateMessage(const MSG *msg);
LRESULT     DispatchMessageA(const MSG *msg);
LRESULT     DefWindowProcA(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
BOOL        GetWindowRect(HWND hwnd, RECT *r);
BOOL        GetClientRect(HWND hwnd, RECT *r);
HBRUSH      CreateSolidBrush(COLORREF color);
BOOL        DeleteObject(HGDIOBJ obj);
int         FillRect(HDC dc, const RECT *r, HBRUSH br);
BOOL        GdiFlush(void);
COLORREF    GetPixel(HDC dc, int x, int y);
COLORREF    SetPixel(HDC dc, int x, int y, COLORREF color);

#endif /* G7GFX_TEST_WINDOWS_H */
