/* Minimal host-emulation DDK shim used strictly with -DG7_BRIDGE_HOST_TEST
 * to compile verbatim bridge.c, wifi_kernel.c, and panel_kernel.c on the host.
 * Never used by production x86_64-w64-mingw32 builds. */
#ifndef GLASS7_BRIDGE_TEST_NTDDK_H
#define GLASS7_BRIDGE_TEST_NTDDK_H

#include <stdint.h>
#include <stddef.h>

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

typedef int32_t   NTSTATUS;
typedef uint8_t   KIRQL;
typedef int8_t    CCHAR;
typedef WCHAR    *PWSTR;
typedef const WCHAR *PCWSTR;

#define NTAPI
#define PASSIVE_LEVEL               ((KIRQL)0u)
#define DISPATCH_LEVEL              ((KIRQL)2u)
#define IO_NO_INCREMENT             ((CCHAR)0)
#define NT_SUCCESS(s)               (((NTSTATUS)(s)) >= 0)

#define STATUS_SUCCESS                ((NTSTATUS)0x00000000L)
#define STATUS_UNSUCCESSFUL           ((NTSTATUS)0xC0000001L)
#define STATUS_DEVICE_BUSY            ((NTSTATUS)0x80000011L)
#define STATUS_INFO_LENGTH_MISMATCH   ((NTSTATUS)0xC0000004L)
#define STATUS_INVALID_PARAMETER      ((NTSTATUS)0xC000000DL)
#define STATUS_NO_SUCH_DEVICE         ((NTSTATUS)0xC000000EL)
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)0xC0000010L)
#define STATUS_ACCESS_DENIED          ((NTSTATUS)0xC0000022L)
#define STATUS_BUFFER_TOO_SMALL       ((NTSTATUS)0xC0000023L)
#define STATUS_SHARING_VIOLATION      ((NTSTATUS)0xC0000043L)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009AL)
#define STATUS_DEVICE_DATA_ERROR      ((NTSTATUS)0xC000009CL)
#define STATUS_DEVICE_NOT_READY       ((NTSTATUS)0xC00000A3L)
#define STATUS_NOT_SUPPORTED          ((NTSTATUS)0xC00000BBL)
#define STATUS_INTERNAL_ERROR         ((NTSTATUS)0xC00000E5L)
#define STATUS_INVALID_DEVICE_STATE   ((NTSTATUS)0xC0000184L)
#define STATUS_IO_DEVICE_ERROR        ((NTSTATUS)0xC0000185L)

#define VER_NT_WORKSTATION            1u
#define VER_NT_DOMAIN_CONTROLLER      2u
#define VER_NT_SERVER                 3u

#define FILE_DEVICE_UNKNOWN           0x00000022u
#define FILE_DEVICE_SECURE_OPEN       0x00000100u
#define DO_DEVICE_INITIALIZING        0x00000080u

#define IRP_MJ_CREATE                 0x00u
#define IRP_MJ_CLOSE                  0x02u
#define IRP_MJ_DEVICE_CONTROL         0x0Eu
#define IRP_MJ_CLEANUP                0x12u
#define IRP_MJ_MAXIMUM_FUNCTION       0x1Bu

typedef union {
    struct {
        ULONG LowPart;
        LONG  HighPart;
    };
    int64_t QuadPart;
} LARGE_INTEGER, PHYSICAL_ADDRESS, *PLARGE_INTEGER;

typedef struct {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR  Buffer;
} UNICODE_STRING, *PUNICODE_STRING;

/* In host tests, L"..." may be 4-byte wchar_t on macOS, so represent strings simply. */
typedef struct {
    USHORT Length;
    USHORT MaximumLength;
    const void *Buffer;
} G7_TEST_UNICODE_LITERAL;

#define RTL_CONSTANT_STRING(s) { (USHORT)(sizeof(s) - sizeof((s)[0])), (USHORT)sizeof(s), (PWSTR)(const void *)(s) }

typedef struct {
    ULONG  dwOSVersionInfoSize;
    ULONG  dwMajorVersion;
    ULONG  dwMinorVersion;
    ULONG  dwBuildNumber;
    ULONG  dwPlatformId;
    USHORT szCSDVersion[128];
} RTL_OSVERSIONINFOW, *PRTL_OSVERSIONINFOW;

typedef struct {
    ULONG  dwOSVersionInfoSize;
    ULONG  dwMajorVersion;
    ULONG  dwMinorVersion;
    ULONG  dwBuildNumber;
    ULONG  dwPlatformId;
    USHORT szCSDVersion[128];
    USHORT wServicePackMajor;
    USHORT wServicePackMinor;
    USHORT wSuiteMask;
    UCHAR  wProductType;
    UCHAR  wReserved;
} RTL_OSVERSIONINFOEXW, *PRTL_OSVERSIONINFOEXW;

typedef enum {
    MmNonCached = 0,
    MmCached = 1
} MEMORY_CACHING_TYPE;

typedef enum {
    Executive = 0
} KWAIT_REASON;

typedef enum {
    KernelMode = 0,
    UserMode = 1
} KPROCESSOR_MODE;

typedef struct {
    int initialized;
    int held;
    int acquires;
    int releases;
} KMUTEX, *PKMUTEX;

typedef struct _FILE_OBJECT {
    PVOID FsContext;
    UNICODE_STRING FileName;
    struct _FILE_OBJECT *RelatedFileObject;
} FILE_OBJECT, *PFILE_OBJECT;

struct _DRIVER_OBJECT;
typedef struct _DEVICE_OBJECT {
    struct _DRIVER_OBJECT *DriverObject;
    PVOID DeviceExtension;
    ULONG Flags;
} DEVICE_OBJECT, *PDEVICE_OBJECT;

typedef struct _IO_STATUS_BLOCK {
    NTSTATUS  Status;
    ULONG_PTR Information;
} IO_STATUS_BLOCK;

typedef struct _IO_STACK_LOCATION {
    UCHAR MajorFunction;
    UCHAR MinorFunction;
    UCHAR Flags;
    UCHAR Control;
    union {
        struct {
            ULONG OutputBufferLength;
            ULONG InputBufferLength;
            ULONG IoControlCode;
        } DeviceIoControl;
    } Parameters;
    PDEVICE_OBJECT DeviceObject;
    PFILE_OBJECT FileObject;
} IO_STACK_LOCATION, *PIO_STACK_LOCATION;

typedef struct _IRP {
    union {
        PVOID SystemBuffer;
    } AssociatedIrp;
    IO_STATUS_BLOCK IoStatus;
    PIO_STACK_LOCATION CurrentStackLocation;
    int completed;
} IRP, *PIRP;

typedef NTSTATUS (NTAPI *PDRIVER_DISPATCH)(PDEVICE_OBJECT, PIRP);
typedef VOID (NTAPI *PDRIVER_UNLOAD)(struct _DRIVER_OBJECT *);

typedef struct _DRIVER_OBJECT {
    PDEVICE_OBJECT DeviceObject;
    PDRIVER_UNLOAD DriverUnload;
    PDRIVER_DISPATCH MajorFunction[IRP_MJ_MAXIMUM_FUNCTION + 1];
} DRIVER_OBJECT, *PDRIVER_OBJECT;

typedef void *PACCESS_TOKEN;
typedef struct {
    PACCESS_TOKEN PrimaryToken;
    int captured;
} SECURITY_SUBJECT_CONTEXT, *PSECURITY_SUBJECT_CONTEXT;

extern KIRQL g7_test_KeGetCurrentIrql(VOID);
extern NTSTATUS g7_test_RtlGetVersion(PRTL_OSVERSIONINFOW info);
extern PVOID g7_test_MmMapIoSpace(PHYSICAL_ADDRESS addr, size_t bytes, MEMORY_CACHING_TYPE cache);
extern VOID g7_test_MmUnmapIoSpace(PVOID base, size_t bytes);
extern NTSTATUS g7_test_IoCreateDevice(PDRIVER_OBJECT drv, ULONG ext_sz, PUNICODE_STRING name,
                                       ULONG dev_type, ULONG dev_chars, BOOLEAN excl,
                                       PDEVICE_OBJECT *out_dev);
extern VOID g7_test_IoDeleteDevice(PDEVICE_OBJECT dev);
extern NTSTATUS g7_test_IoCreateSymbolicLink(PUNICODE_STRING link, PUNICODE_STRING target);
extern NTSTATUS g7_test_IoDeleteSymbolicLink(PUNICODE_STRING link);
extern VOID g7_test_KeInitializeMutex(PKMUTEX m, ULONG level);
extern NTSTATUS g7_test_KeWaitForSingleObject(PVOID obj, KWAIT_REASON reason,
                                              KPROCESSOR_MODE mode, BOOLEAN alertable,
                                              PLARGE_INTEGER timeout);
extern LONG g7_test_KeReleaseMutex(PKMUTEX m, BOOLEAN wait);
extern VOID g7_test_IoCompleteRequest(PIRP irp, CCHAR boost);
extern VOID g7_test_SeCaptureSubjectContext(PSECURITY_SUBJECT_CONTEXT ctx);
extern PACCESS_TOKEN g7_test_SeQuerySubjectContextToken(PSECURITY_SUBJECT_CONTEXT ctx);
extern BOOLEAN g7_test_SeTokenIsAdmin(PACCESS_TOKEN tok);
extern VOID g7_test_SeReleaseSubjectContext(PSECURITY_SUBJECT_CONTEXT ctx);

static inline PIO_STACK_LOCATION IoGetCurrentIrpStackLocation(PIRP irp) {
    return irp->CurrentStackLocation;
}

#define KeGetCurrentIrql           g7_test_KeGetCurrentIrql
#define RtlGetVersion              g7_test_RtlGetVersion
#define MmMapIoSpace               g7_test_MmMapIoSpace
#define MmUnmapIoSpace             g7_test_MmUnmapIoSpace
#define IoCreateDevice             g7_test_IoCreateDevice
#define IoDeleteDevice             g7_test_IoDeleteDevice
#define IoCreateSymbolicLink       g7_test_IoCreateSymbolicLink
#define IoDeleteSymbolicLink       g7_test_IoDeleteSymbolicLink
#define KeInitializeMutex          g7_test_KeInitializeMutex
#define KeWaitForSingleObject      g7_test_KeWaitForSingleObject
#define KeReleaseMutex             g7_test_KeReleaseMutex
#define IoCompleteRequest          g7_test_IoCompleteRequest
#define SeCaptureSubjectContext    g7_test_SeCaptureSubjectContext
#define SeQuerySubjectContextToken g7_test_SeQuerySubjectContextToken
#define SeTokenIsAdmin             g7_test_SeTokenIsAdmin
#define SeReleaseSubjectContext    g7_test_SeReleaseSubjectContext

#endif /* GLASS7_BRIDGE_TEST_NTDDK_H */
