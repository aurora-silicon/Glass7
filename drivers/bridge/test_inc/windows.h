/* Minimal host-emulation Win32 shim used strictly with -DG7_BRIDGE_HOST_TEST
 * to compile verbatim ctl.c and include/gxp_os.h on the host.
 * Never used by production x86_64-w64-mingw32 builds. */
#ifndef GLASS7_BRIDGE_TEST_WINDOWS_H
#define GLASS7_BRIDGE_TEST_WINDOWS_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

#ifndef G7_TEST_BASE_TYPES
#define G7_TEST_BASE_TYPES
typedef void      VOID;
typedef void     *PVOID;
typedef uint8_t   UCHAR;
typedef uint8_t  *PUCHAR;
typedef uint16_t  USHORT;
typedef uint32_t  ULONG;
typedef uint32_t *PULONG;
typedef int32_t   LONG;
typedef uint8_t   BOOLEAN;
typedef uintptr_t ULONG_PTR;
typedef intptr_t  LONG_PTR;
typedef wchar_t   WCHAR;
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#endif

typedef uint8_t     BYTE;
typedef uint16_t    WORD;
typedef uint32_t    DWORD;
typedef uint32_t    UINT;
typedef uint32_t   *LPDWORD;
typedef int         BOOL;
typedef int        *PBOOL;
typedef void       *HANDLE;
typedef void       *HMODULE;
typedef void       *SC_HANDLE;
typedef void       *LPVOID;
typedef intptr_t    INT_PTR;
typedef void      (*FARPROC)(void);
typedef const char *LPCSTR;
typedef char       *LPSTR;
typedef char        CHAR;
typedef const WCHAR *LPCWSTR;
#define WINAPI

#define MAX_PATH                  260u
#define INVALID_HANDLE_VALUE      ((HANDLE)(intptr_t)-1)
#define STD_OUTPUT_HANDLE         ((DWORD)-11)

#define GENERIC_READ              0x80000000u
#define GENERIC_WRITE             0x40000000u
#define FILE_SHARE_READ           0x00000001u
#define FILE_SHARE_WRITE          0x00000002u
#define OPEN_EXISTING             3u
#define FILE_ATTRIBUTE_NORMAL     0x00000080u

#define VER_PLATFORM_WIN32_NT     2u
#define VER_NT_WORKSTATION        1u
#define VER_NT_DOMAIN_CONTROLLER  2u
#define VER_NT_SERVER             3u

#define ERROR_SUCCESS                   0u
#define ERROR_INVALID_FUNCTION          1u
#define ERROR_FILE_NOT_FOUND            2u
#define ERROR_PATH_NOT_FOUND            3u
#define ERROR_ACCESS_DENIED             5u
#define ERROR_INVALID_HANDLE            6u
#define ERROR_BAD_UNIT                  20u
#define ERROR_NOT_READY                 21u
#define ERROR_CRC                       23u
#define ERROR_BAD_LENGTH                24u
#define ERROR_SHARING_VIOLATION         32u
#define ERROR_NOT_SUPPORTED             50u
#define ERROR_FILE_EXISTS               80u
#define ERROR_INVALID_PARAMETER         87u
#define ERROR_INSUFFICIENT_BUFFER       122u
#define ERROR_BUSY                      170u
#define ERROR_BAD_EXE_FORMAT            193u
#define ERROR_NO_SUCH_DEVICE            433u
#define ERROR_INVALID_IMAGE_HASH        577u
#define ERROR_SERVICE_DOES_NOT_EXIST    1060u
#define ERROR_SERVICE_NOT_ACTIVE        1062u
#define ERROR_SERVICE_MARKED_FOR_DELETE 1072u
#define ERROR_SERVICE_EXISTS            1073u
#define ERROR_IO_DEVICE                 1117u
#define ERROR_DRIVER_BLOCKED            1275u

#define SC_MANAGER_CONNECT              0x0001u
#define SC_MANAGER_CREATE_SERVICE       0x0002u
#define SERVICE_QUERY_CONFIG            0x0001u
#define SERVICE_QUERY_STATUS            0x0004u
#define SERVICE_START                   0x0010u
#define SERVICE_STOP                    0x0020u
#define DELETE                          0x00010000u

#define SERVICE_KERNEL_DRIVER           0x00000001u
#define SERVICE_DEMAND_START            0x00000003u
#define SERVICE_ERROR_NORMAL            0x00000001u
#define SERVICE_CONTROL_STOP            0x00000001u
#define SERVICE_STOPPED                 0x00000001u
#define SERVICE_RUNNING                 0x00000004u

typedef struct {
    DWORD dwOSVersionInfoSize;
    DWORD dwMajorVersion;
    DWORD dwMinorVersion;
    DWORD dwBuildNumber;
    DWORD dwPlatformId;
    CHAR  szCSDVersion[128];
} OSVERSIONINFOA;

typedef struct {
    DWORD dwOSVersionInfoSize;
    DWORD dwMajorVersion;
    DWORD dwMinorVersion;
    DWORD dwBuildNumber;
    DWORD dwPlatformId;
    CHAR  szCSDVersion[128];
    WORD  wServicePackMajor;
    WORD  wServicePackMinor;
    WORD  wSuiteMask;
    BYTE  wProductType;
    BYTE  wReserved;
} OSVERSIONINFOEXA;

typedef struct {
    WORD  wProcessorArchitecture;
    WORD  wReserved;
    DWORD dwPageSize;
    LPVOID lpMinimumApplicationAddress;
    LPVOID lpMaximumApplicationAddress;
    DWORD dwActiveProcessorMask;
    DWORD dwNumberOfProcessors;
    DWORD dwProcessorType;
    DWORD dwAllocationGranularity;
    WORD  wProcessorLevel;
    WORD  wProcessorRevision;
} SYSTEM_INFO, *LPSYSTEM_INFO;

typedef struct {
    DWORD dwServiceType;
    DWORD dwCurrentState;
    DWORD dwControlsAccepted;
    DWORD dwWin32ExitCode;
    DWORD dwServiceSpecificExitCode;
    DWORD dwCheckPoint;
    DWORD dwWaitHint;
} SERVICE_STATUS, *LPSERVICE_STATUS;

typedef struct {
    DWORD dwServiceType;
    DWORD dwStartType;
    DWORD dwErrorControl;
    LPSTR lpBinaryPathName;
    LPSTR lpLoadOrderGroup;
    DWORD dwTagId;
    LPSTR lpDependencies;
    LPSTR lpServiceStartName;
    LPSTR lpDisplayName;
} QUERY_SERVICE_CONFIGA, *LPQUERY_SERVICE_CONFIGA;

extern BOOL      g7_w32_GetVersionExA(OSVERSIONINFOA *info);
extern VOID      g7_w32_GetSystemInfo(LPSYSTEM_INFO si);
extern HMODULE   g7_w32_GetModuleHandleA(LPCSTR name);
extern FARPROC   g7_w32_GetProcAddress(HMODULE mod, LPCSTR name);
extern HANDLE    g7_w32_GetStdHandle(DWORD id);
extern BOOL      g7_w32_WriteFile(HANDLE h, const void *buf, DWORD len, LPDWORD done, LPVOID ovl);
extern int       g7_w32_wvsprintfA(LPSTR out, LPCSTR fmt, va_list ap);
extern int       g7_w32_lstrlenA(LPCSTR s);
extern LPSTR     g7_w32_lstrcatA(LPSTR dst, LPCSTR src);
extern int       g7_w32_lstrcmpA(LPCSTR a, LPCSTR b);
extern int       g7_w32_lstrcmpiA(LPCSTR a, LPCSTR b);
extern int       g7_w32_lstrcmpiW(LPCWSTR a, LPCWSTR b);
extern LPSTR     g7_w32_CharNextA(LPCSTR s);
extern DWORD     g7_w32_GetModuleFileNameA(HMODULE mod, LPSTR buf, DWORD cap);
extern UINT      g7_w32_GetSystemDirectoryA(LPSTR buf, UINT cap);
extern HANDLE    g7_w32_CreateFileA(LPCSTR name, DWORD access, DWORD share, LPVOID sec,
                                    DWORD disp, DWORD flags, HANDLE tmpl);
extern BOOL      g7_w32_ReadFile(HANDLE h, LPVOID buf, DWORD len, LPDWORD got, LPVOID ovl);
extern BOOL      g7_w32_CloseHandle(HANDLE h);
extern BOOL      g7_w32_CopyFileA(LPCSTR src, LPCSTR dst, BOOL fail_if_exists);
extern BOOL      g7_w32_SetFileAttributesA(LPCSTR path, DWORD attrs);
extern BOOL      g7_w32_DeleteFileA(LPCSTR path);
extern BOOL      g7_w32_DeviceIoControl(HANDLE h, DWORD code, LPVOID in_buf, DWORD in_len,
                                        LPVOID out_buf, DWORD out_len, LPDWORD bytes, LPVOID ovl);
extern DWORD     g7_w32_GetLastError(VOID);
extern VOID      g7_w32_Sleep(DWORD ms);
extern SC_HANDLE g7_w32_OpenSCManagerA(LPCSTR machine, LPCSTR db, DWORD access);
extern SC_HANDLE g7_w32_CreateServiceA(SC_HANDLE scm, LPCSTR name, LPCSTR display,
                                       DWORD access, DWORD svc_type, DWORD start_type,
                                       DWORD err_ctl, LPCSTR bin_path, LPCSTR load_grp,
                                       LPDWORD tag_id, LPCSTR deps, LPCSTR start_name, LPCSTR pass);
extern SC_HANDLE g7_w32_OpenServiceA(SC_HANDLE scm, LPCSTR name, DWORD access);
extern BOOL      g7_w32_StartServiceA(SC_HANDLE svc, DWORD argc, LPCSTR *argv);
extern BOOL      g7_w32_ControlService(SC_HANDLE svc, DWORD ctl, LPSERVICE_STATUS st);
extern BOOL      g7_w32_QueryServiceStatus(SC_HANDLE svc, LPSERVICE_STATUS st);
extern BOOL      g7_w32_QueryServiceConfigA(SC_HANDLE svc, LPQUERY_SERVICE_CONFIGA cfg,
                                            DWORD buf_sz, LPDWORD needed);
extern BOOL      g7_w32_DeleteService(SC_HANDLE svc);
extern BOOL      g7_w32_CloseServiceHandle(SC_HANDLE h);

#define GetVersionExA        g7_w32_GetVersionExA
#define GetSystemInfo        g7_w32_GetSystemInfo
#define GetModuleHandleA     g7_w32_GetModuleHandleA
#define GetProcAddress       g7_w32_GetProcAddress
#define GetStdHandle         g7_w32_GetStdHandle
#define WriteFile            g7_w32_WriteFile
#define wvsprintfA           g7_w32_wvsprintfA
#define lstrlenA             g7_w32_lstrlenA
#define lstrcatA             g7_w32_lstrcatA
#define lstrcmpA             g7_w32_lstrcmpA
#define lstrcmpiA            g7_w32_lstrcmpiA
#define lstrcmpiW            g7_w32_lstrcmpiW
#define CharNextA            g7_w32_CharNextA
#define GetModuleFileNameA   g7_w32_GetModuleFileNameA
#define GetSystemDirectoryA  g7_w32_GetSystemDirectoryA
#define CreateFileA          g7_w32_CreateFileA
#define ReadFile             g7_w32_ReadFile
#define CloseHandle          g7_w32_CloseHandle
#define CopyFileA            g7_w32_CopyFileA
#define SetFileAttributesA   g7_w32_SetFileAttributesA
#define DeleteFileA          g7_w32_DeleteFileA
#define DeviceIoControl(h, c, ib, il, ob, ol, br, ov) \
    g7_w32_DeviceIoControl((h), (c), (ib), (il), (ob), (ol), (br), (ov))
#define GetLastError         g7_w32_GetLastError
#define Sleep                g7_w32_Sleep
#define OpenSCManagerA       g7_w32_OpenSCManagerA
#define CreateServiceA       g7_w32_CreateServiceA
#define OpenServiceA         g7_w32_OpenServiceA
#define StartServiceA        g7_w32_StartServiceA
#define ControlService       g7_w32_ControlService
#define QueryServiceStatus   g7_w32_QueryServiceStatus
#define QueryServiceConfigA  g7_w32_QueryServiceConfigA
#define DeleteService        g7_w32_DeleteService
#define CloseServiceHandle   g7_w32_CloseServiceHandle

#endif /* GLASS7_BRIDGE_TEST_WINDOWS_H */
