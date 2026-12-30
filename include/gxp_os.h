/*
 * Shared freestanding NT 6.0-6.3 AMD64 (Windows Vista, 7, 8.1 x64)
 * user-mode OS & architecture validation and WOW64 filesystem redirection helpers.
 * Adapted from GlassXP (Acelogic) for Glass7.
 *
 * Include <windows.h> before this header.
 *
 * Design invariants:
 * - Zero CRT calls; zero post-Vista (NT 6.0) static imports.
 * - Resolves ntdll.dll!RtlGetVersion dynamically FIRST so Windows 8.1 (6.3)
 *   and Windows 10/11 (10.0) are reported truthfully even without an
 *   application compatibility manifest (GetVersionExA lies and returns 6.2.9200
 *   for unmanifested binaries on 8.1 and 10/11). Falls back to GetVersionExA
 *   only when RtlGetVersion is unavailable.
 * - Explicitly admits only NT 6.0 (Vista), 6.1 (Windows 7), 6.2 (Windows 8),
 *   and 6.3 (Windows 8.1) Workstation (VER_NT_WORKSTATION) on AMD64
 *   (PROCESSOR_ARCHITECTURE_AMD64), rejecting NT 5.x, NT 10+, Server editions,
 *   and non-AMD64 architectures.
 */
#ifndef GLASS7_GXP_OS_H
#define GLASS7_GXP_OS_H

#ifndef VER_PLATFORM_WIN32_NT
#define VER_PLATFORM_WIN32_NT 2u
#endif
#ifndef VER_NT_WORKSTATION
#define VER_NT_WORKSTATION 1u
#endif
#ifndef VER_NT_DOMAIN_CONTROLLER
#define VER_NT_DOMAIN_CONTROLLER 2u
#endif
#ifndef VER_NT_SERVER
#define VER_NT_SERVER 3u
#endif

#ifndef PROCESSOR_ARCHITECTURE_INTEL
#define PROCESSOR_ARCHITECTURE_INTEL 0u
#endif
#ifndef PROCESSOR_ARCHITECTURE_IA64
#define PROCESSOR_ARCHITECTURE_IA64 6u
#endif
#ifndef PROCESSOR_ARCHITECTURE_AMD64
#define PROCESSOR_ARCHITECTURE_AMD64 9u
#endif
#ifndef PROCESSOR_ARCHITECTURE_ARM64
#define PROCESSOR_ARCHITECTURE_ARM64 12u
#endif
#ifndef PROCESSOR_ARCHITECTURE_UNKNOWN
#define PROCESSOR_ARCHITECTURE_UNKNOWN 0xFFFFu
#endif

#define GXP_OS_KIND_UNSUPPORTED    0
#define GXP_OS_KIND_VISTA_X64      1
#define GXP_OS_KIND_WIN7_X64       2
#define GXP_OS_KIND_WIN8_X64       3
#define GXP_OS_KIND_WIN81_X64      4

typedef struct {
    DWORD platform;
    DWORD major;
    DWORD minor;
    DWORD build;
    WORD  sp_major;
    WORD  sp_minor;
    WORD  native_arch;
    BYTE  product_type;
    BYTE  has_ex;
    BYTE  is_wow64;
    BYTE  is_server;
    BYTE  used_rtl_version;
    int   kind;
} GXP_OS_INFO;

typedef struct {
    PVOID old_value;
    int   active;
} GXP_WOW64_FS_REDIR;

/* Binary-identical to RTL_OSVERSIONINFOEXW / OSVERSIONINFOEXW (284 bytes). */
typedef struct {
    DWORD dwOSVersionInfoSize;
    DWORD dwMajorVersion;
    DWORD dwMinorVersion;
    DWORD dwBuildNumber;
    DWORD dwPlatformId;
    WORD  szCSDVersion[128];
    WORD  wServicePackMajor;
    WORD  wServicePackMinor;
    WORD  wSuiteMask;
    BYTE  wProductType;
    BYTE  wReserved;
} GXP_RTL_OSVERSIONINFOEXW;

typedef char gxp_os_chk_rtl_ver_size[(sizeof(GXP_RTL_OSVERSIONINFOEXW) == 284u) ? 1 : -1];

typedef DWORD (WINAPI *GXP_FN_RTL_GET_VERSION)(GXP_RTL_OSVERSIONINFOEXW *);
typedef VOID  (WINAPI *GXP_FN_GET_NATIVE_SYSTEM_INFO)(LPSYSTEM_INFO);
typedef BOOL  (WINAPI *GXP_FN_IS_WOW64_PROCESS)(HANDLE, PBOOL);
typedef BOOL  (WINAPI *GXP_FN_WOW64_DISABLE_FS)(PVOID *);
typedef BOOL  (WINAPI *GXP_FN_WOW64_REVERT_FS)(PVOID);

static inline void
gxp_os_zero(void *dst, unsigned int len)
{
    volatile unsigned char *p = (volatile unsigned char *)dst;
    while (len > 0u) {
        *p++ = 0u;
        --len;
    }
}

static inline int
gxp_os_classify_nt6_build(DWORD minor, DWORD build)
{
    if (minor == 0u && build >= 6000u && build < 7000u) {
        return GXP_OS_KIND_VISTA_X64;
    }
    if (minor == 1u && build >= 7600u && build < 8000u) {
        return GXP_OS_KIND_WIN7_X64;
    }
    if (minor == 2u && build >= 9200u && build < 9600u) {
        return GXP_OS_KIND_WIN8_X64;
    }
    if (minor == 3u && build >= 9600u && build < 10000u) {
        return GXP_OS_KIND_WIN81_X64;
    }
    return GXP_OS_KIND_UNSUPPORTED;
}

static inline void
gxp_os_query(GXP_OS_INFO *out)
{
    SYSTEM_INFO si;
    int got_version = 0;

    gxp_os_zero(out, (unsigned int)sizeof(*out));
    out->native_arch = (WORD)PROCESSOR_ARCHITECTURE_UNKNOWN;

    /* Prefer ntdll!RtlGetVersion for truthful NT 6.3 / NT 10+ detection. */
    {
        HMODULE ntdll = GetModuleHandleA("ntdll.dll");
        if (ntdll != NULL) {
            GXP_FN_RTL_GET_VERSION pRtlGetVersion =
                (GXP_FN_RTL_GET_VERSION)(void (*)(void))
                    GetProcAddress(ntdll, "RtlGetVersion");
            if (pRtlGetVersion != NULL) {
                GXP_RTL_OSVERSIONINFOEXW wex;
                gxp_os_zero(&wex, (unsigned int)sizeof(wex));
                wex.dwOSVersionInfoSize = (DWORD)sizeof(wex);
                if (pRtlGetVersion(&wex) == 0u) {
                    out->has_ex = 1u;
                    out->used_rtl_version = 1u;
                    out->platform = wex.dwPlatformId;
                    out->major = wex.dwMajorVersion;
                    out->minor = wex.dwMinorVersion;
                    out->build = wex.dwBuildNumber & 0xFFFFu;
                    out->sp_major = wex.wServicePackMajor;
                    out->sp_minor = wex.wServicePackMinor;
                    out->product_type = wex.wProductType;
                    got_version = 1;
                }
            }
        }
    }

    if (!got_version) {
        OSVERSIONINFOEXA ex;
        gxp_os_zero(&ex, (unsigned int)sizeof(ex));
        ex.dwOSVersionInfoSize = (DWORD)sizeof(ex);
        if (GetVersionExA((OSVERSIONINFOA *)&ex)) {
            out->has_ex = 1u;
            out->platform = ex.dwPlatformId;
            out->major = ex.dwMajorVersion;
            out->minor = ex.dwMinorVersion;
            out->build = ex.dwBuildNumber & 0xFFFFu;
            out->sp_major = ex.wServicePackMajor;
            out->sp_minor = ex.wServicePackMinor;
            out->product_type = ex.wProductType;
        } else {
            OSVERSIONINFOA vi;
            gxp_os_zero(&vi, (unsigned int)sizeof(vi));
            vi.dwOSVersionInfoSize = (DWORD)sizeof(vi);
            if (GetVersionExA(&vi)) {
                out->platform = vi.dwPlatformId;
                out->major = vi.dwMajorVersion;
                out->minor = vi.dwMinorVersion;
                out->build = vi.dwBuildNumber & 0xFFFFu;
            }
        }
    }

    gxp_os_zero(&si, (unsigned int)sizeof(si));
    {
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        GXP_FN_GET_NATIVE_SYSTEM_INFO pNative = NULL;
#if !defined(_WIN64) && !defined(__x86_64__) && !defined(_M_AMD64) && !defined(G7_HOST_TEST_X64)
        GXP_FN_IS_WOW64_PROCESS pIsWow64 = NULL;
        BOOL wow64 = FALSE;
#endif
        if (k32 != NULL) {
            pNative = (GXP_FN_GET_NATIVE_SYSTEM_INFO)(void (*)(void))
                GetProcAddress(k32, "GetNativeSystemInfo");
#if !defined(_WIN64) && !defined(__x86_64__) && !defined(_M_AMD64) && !defined(G7_HOST_TEST_X64)
            pIsWow64 = (GXP_FN_IS_WOW64_PROCESS)(void (*)(void))
                GetProcAddress(k32, "IsWow64Process");
#endif
        }
        if (pNative != NULL) {
            pNative(&si);
        } else {
            GetSystemInfo(&si);
        }
        out->native_arch = si.wProcessorArchitecture;
#if defined(_WIN64) || defined(__x86_64__) || defined(_M_AMD64) || defined(G7_HOST_TEST_X64)
        out->is_wow64 = 0u;
#else
        if (pIsWow64 != NULL &&
            pIsWow64((HANDLE)(INT_PTR)-1, &wow64) &&
            wow64) {
            out->is_wow64 = 1u;
        }
#endif
    }

    if (out->has_ex &&
        (out->product_type == VER_NT_SERVER ||
         out->product_type == VER_NT_DOMAIN_CONTROLLER)) {
        out->is_server = 1u;
    }

    if (out->platform == VER_PLATFORM_WIN32_NT &&
        out->major == 6u &&
        out->has_ex &&
        out->product_type == VER_NT_WORKSTATION &&
        out->native_arch == (WORD)PROCESSOR_ARCHITECTURE_AMD64
#if !defined(_WIN64) && !defined(__x86_64__) && !defined(_M_AMD64) && !defined(G7_HOST_TEST_X64)
        && out->is_wow64
#endif
        ) {
        out->kind = gxp_os_classify_nt6_build(out->minor, out->build);
    }
}

/* Primary Glass7 NT 6.0-6.3 AMD64 Workstation admission predicate. */
static inline int
gxp_os_is_supported_nt6(const GXP_OS_INFO *os)
{
    if (!os || !os->has_ex || os->product_type != VER_NT_WORKSTATION) {
        return 0;
    }
    return (os->kind >= GXP_OS_KIND_VISTA_X64 &&
            os->kind <= GXP_OS_KIND_WIN81_X64) ? 1 : 0;
}

/* Compatible aliases matching GlassXP client conventions. */
static inline int
gxp_os_is_supported_exact(const GXP_OS_INFO *os)
{
    return gxp_os_is_supported_nt6(os);
}

static inline int
gxp_os_is_supported_client(const GXP_OS_INFO *os)
{
    return gxp_os_is_supported_nt6(os);
}

static inline int
gxp_wow64_fs_disable(GXP_WOW64_FS_REDIR *st, int is_wow64)
{
    st->old_value = NULL;
    st->active = 0;
    if (!is_wow64) {
        return 1;
    }
#if defined(_WIN64) || defined(__x86_64__) || defined(_M_AMD64) || defined(G7_HOST_TEST_X64)
    return 1;
#else
    {
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        GXP_FN_WOW64_DISABLE_FS pDisable = NULL;
        if (k32 == NULL) {
            return 0;
        }
        pDisable = (GXP_FN_WOW64_DISABLE_FS)(void (*)(void))
            GetProcAddress(k32, "Wow64DisableWow64FsRedirection");
        if (pDisable == NULL) {
            return 0;
        }
        if (!pDisable(&st->old_value)) {
            return 0;
        }
        st->active = 1;
        return 1;
    }
#endif
}

static inline void
gxp_wow64_fs_revert(GXP_WOW64_FS_REDIR *st)
{
    if (!st || !st->active) {
        return;
    }
#if !defined(_WIN64) && !defined(__x86_64__) && !defined(_M_AMD64) && !defined(G7_HOST_TEST_X64)
    {
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        if (k32 != NULL) {
            GXP_FN_WOW64_REVERT_FS pRevert =
                (GXP_FN_WOW64_REVERT_FS)(void (*)(void))
                GetProcAddress(k32, "Wow64RevertWow64FsRedirection");
            if (pRevert != NULL) {
                (void)pRevert(st->old_value);
            }
        }
    }
#endif
    st->old_value = NULL;
    st->active = 0;
}

#endif /* GLASS7_GXP_OS_H */
