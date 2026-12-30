/*
 * Glass7 Optional PCnet Adapter Binding & Privacy-Safe DHCP Validator (g7netbind.exe)
 *
 * Freestanding AMD64 console utility (subsystem 6.0, zero CRT) for Windows
 * Vista (6.0), Windows 7 (6.1), and Windows 8.1 (6.3) x64.
 *
 * Usage:
 *   g7netbind.exe                Read-only PnP / binding / link / DHCP check
 *   g7netbind.exe /status        Same read-only check
 *   g7netbind.exe /bind <inf>    Bind g7net.inf to present PCI\VEN_1022&DEV_2000
 *                                via standard Windows UpdateDriverForPlugAndPlayDevicesA
 *   g7netbind.exe /help          Print usage
 *
 * Privacy & Safety Guarantees:
 * - Never prints MAC addresses, IPv4/IPv6 addresses, gateway/DHCP/DNS IPs,
 *   adapter GUIDs, PnP instance paths, hostnames, SSIDs, secrets, or local paths.
 * - Fails closed (exit 2) if Apple PCI storage (PCI\VEN_106B) is exposed.
 * - Never bypasses Kernel Mode Code Signing (KMCS) or uses INSTALLFLAG_FORCE.
 */
#ifndef G7NETBIND_HOST_E2E
#define WINVER       0x0600
#define _WIN32_WINNT 0x0600
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <iphlpapi.h>
#endif

#ifndef ERROR_SUCCESS
#define ERROR_SUCCESS 0L
#endif
#ifndef ERROR_BUFFER_OVERFLOW
#define ERROR_BUFFER_OVERFLOW 111u
#endif
#ifndef ERROR_NO_DATA
#define ERROR_NO_DATA 232u
#endif
#ifndef DN_STARTED
#define DN_STARTED 0x00000008u
#endif
#ifndef DN_HAS_PROBLEM
#define DN_HAS_PROBLEM 0x00000400u
#endif
#ifndef MIB_IF_OPER_STATUS_CONNECTED
#define MIB_IF_OPER_STATUS_CONNECTED 4u
#endif
#ifndef MIB_IF_OPER_STATUS_OPERATIONAL
#define MIB_IF_OPER_STATUS_OPERATIONAL 5u
#endif
#ifndef MIB_IF_TYPE_ETHERNET
#define MIB_IF_TYPE_ETHERNET 6u
#endif

typedef BOOL (WINAPI *PFN_UPDATE_DRV_A)(HWND, LPCSTR, LPCSTR, DWORD, PBOOL);
typedef ULONG (WINAPI *PFN_GET_ADAPTERS_INFO)(PIP_ADAPTER_INFO, PULONG);
typedef DWORD (WINAPI *PFN_GET_IF_ENTRY)(PMIB_IFROW);
typedef DWORD (WINAPI *PFN_GET_PER_ADAPTER_INFO)(ULONG, PIP_PER_ADAPTER_INFO, PULONG);

typedef struct _G7B_RTL_OSVERW {
    DWORD dwOSVersionInfoSize;
    DWORD dwMajorVersion;
    DWORD dwMinorVersion;
    DWORD dwBuildNumber;
    DWORD dwPlatformId;
    WORD  szCSDVersion[128];
} G7B_RTL_OSVERW;
typedef LONG (WINAPI *PFN_RTL_GET_VERSION)(G7B_RTL_OSVERW *);

static void g7b_zero(void *dst, unsigned len);

static int
g7b_get_nt_version(DWORD *majOut, DWORD *minOut)
{
    OSVERSIONINFOA osv;
#ifdef G7NETBIND_HOST_E2E
    if (g7b_e2e_rtl_get_version(majOut, minOut)) {
        return 1;
    }
#else
    HMODULE hNt = GetModuleHandleA("ntdll.dll");
    if (hNt != NULL) {
        PFN_RTL_GET_VERSION fnRtl = (PFN_RTL_GET_VERSION)(void *)GetProcAddress(hNt, "RtlGetVersion");
        if (fnRtl != NULL) {
            G7B_RTL_OSVERW rv;
            g7b_zero(&rv, (unsigned)sizeof(rv));
            rv.dwOSVersionInfoSize = (DWORD)sizeof(rv);
            if (fnRtl(&rv) == 0L && rv.dwPlatformId == VER_PLATFORM_WIN32_NT) {
                *majOut = rv.dwMajorVersion;
                *minOut = rv.dwMinorVersion;
                return 1;
            }
        }
    }
#endif
    g7b_zero(&osv, (unsigned)sizeof(osv));
    osv.dwOSVersionInfoSize = (DWORD)sizeof(osv);
    if (!GetVersionExA(&osv) || osv.dwPlatformId != VER_PLATFORM_WIN32_NT) {
        return 0;
    }
    *majOut = osv.dwMajorVersion;
    *minOut = osv.dwMinorVersion;
    return 1;
}

static unsigned
g7b_strlen(const char *s)
{
    unsigned n = 0u;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static char
g7b_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static int
g7b_ieq(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        if (g7b_lower(*a) != g7b_lower(*b)) {
            return 0;
        }
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0') ? 1 : 0;
}

static int
g7b_icontains(const char *hay, const char *needle)
{
    unsigned i, j;
    unsigned nlen = g7b_strlen(needle);
    if (nlen == 0u) {
        return 1;
    }
    for (i = 0u; hay[i] != '\0'; ++i) {
        for (j = 0u; j < nlen; ++j) {
            if (hay[i + j] == '\0' || g7b_lower(hay[i + j]) != g7b_lower(needle[j])) {
                break;
            }
        }
        if (j == nlen) {
            return 1;
        }
    }
    return 0;
}

static void
g7b_zero(void *dst, unsigned len)
{
    volatile unsigned char *p = (volatile unsigned char *)dst;
    while (len > 0u) {
        *p++ = 0u;
        len--;
    }
}

static void
g7b_copy(char *dst, unsigned cap, const char *src)
{
    unsigned i = 0u;
    if (cap == 0u) {
        return;
    }
    while (src[i] != '\0' && i + 1u < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int
g7b_emit(const char *s)
{
    DWORD len = (DWORD)g7b_strlen(s);
#ifdef G7NETBIND_HOST_E2E
    return g7b_e2e_write_stdout(s, len);
#else
    DWORD done = 0u;
    return (WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, len, &done, NULL) && done == len) ? 1 : 0;
#endif
}

static int
g7b_emit_u32(DWORD v)
{
    char buf[16];
    unsigned pos = 0u;
    char rev[16];
    unsigned r = 0u;
    if (v == 0u) {
        return g7b_emit("0");
    }
    while (v > 0u && r < 12u) {
        rev[r++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (r > 0u) {
        buf[pos++] = rev[--r];
    }
    buf[pos] = '\0';
    return g7b_emit(buf);
}

static int
g7b_emit_hex8(DWORD v)
{
    static const char hex[] = "0123456789ABCDEF";
    char buf[11];
    unsigned i;
    buf[0] = '0';
    buf[1] = 'x';
    for (i = 0u; i < 8u; ++i) {
        buf[9u - i] = hex[v & 0xFu];
        v >>= 4;
    }
    buf[10] = '\0';
    return g7b_emit(buf);
}

static int
g7b_parse_ipv4(const char *s, DWORD *out)
{
    DWORD acc = 0u;
    unsigned oct;
    if (s == NULL || s[0] == '\0') {
        return 0;
    }
    for (oct = 0u; oct < 4u; ++oct) {
        unsigned val = 0u;
        unsigned digits = 0u;
        while (*s >= '0' && *s <= '9') {
            val = val * 10u + (unsigned)(*s - '0');
            if (val > 255u) {
                return 0;
            }
            s++;
            digits++;
        }
        if (digits == 0u) {
            return 0;
        }
        if (oct < 3u) {
            if (*s != '.') {
                return 0;
            }
            s++;
        } else if (*s != '\0') {
            return 0;
        }
        acc = (acc << 8) | val;
    }
    *out = acc;
    return 1;
}

static const char *
g7b_ipv4_scope(DWORD ip)
{
    DWORD a = (ip >> 24) & 0xFFu;
    DWORD b = (ip >> 16) & 0xFFu;
    if (ip == 0u) {
        return "NONE";
    }
    if (a == 10u) {
        return "RFC1918_10";
    }
    if (a == 172u && b >= 16u && b <= 31u) {
        return "RFC1918_172_16";
    }
    if (a == 192u && b == 168u) {
        return "RFC1918_192_168";
    }
    if (a == 100u && b >= 64u && b <= 127u) {
        return "CGNAT_100_64";
    }
    if (a == 169u && b == 254u) {
        return "APIPA_LINK_LOCAL";
    }
    if (a == 127u) {
        return "LOOPBACK";
    }
    return "PUBLIC_ROUTABLE";
}

static unsigned
g7b_prefix_len(DWORD mask)
{
    unsigned bits = 0u;
    while ((mask & 0x80000000u) != 0u) {
        bits++;
        mask <<= 1;
    }
    return bits;
}

static const char *
g7b_mac_class(const unsigned char mac[6], UINT len)
{
    unsigned i;
    int any = 0;
    if (len != 6u) {
        return "UNAVAILABLE";
    }
    if ((mac[0] & 0x01u) != 0u) {
        return "INVALID";
    }
    for (i = 0u; i < 6u; ++i) {
        if (mac[i] != 0u) {
            any = 1;
        }
    }
    if (!any) {
        return "INVALID";
    }
    return ((mac[0] & 0x02u) != 0u) ? "VALID_UNICAST_LOCAL" : "VALID_UNICAST_GLOBAL";
}

typedef struct _G7B_PCI_STATE {
    int   appleExposed;
    int   pcnetFound;
    int   pcnetExactSubsys;
    int   e1000Found;
    DWORD status;
    DWORD problem;
    char  service[64];
    char  driverKey[128];
    char  hwid[96];
} G7B_PCI_STATE;

static int
g7b_scan_pci(G7B_PCI_STATE *st)
{
    HDEVINFO set;
    SP_DEVINFO_DATA dev;
    DWORD idx = 0u;
    char hwids[1024];

    g7b_zero(st, (unsigned)sizeof(*st));
    set = SetupDiGetClassDevsA(NULL, "PCI", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) {
        return 0;
    }

    dev.cbSize = (DWORD)sizeof(dev);
    while (SetupDiEnumDeviceInfo(set, idx++, &dev)) {
        DWORD regType = 0u;
        DWORD bytes = 0u;
        const char *p;
        int isPcnet = 0;
        int exactSub = 0;

        g7b_zero(hwids, (unsigned)sizeof(hwids));
        if (!SetupDiGetDeviceRegistryPropertyA(
                set, &dev, SPDRP_HARDWAREID, &regType,
                (BYTE *)hwids, (DWORD)(sizeof(hwids) - 2u), &bytes)) {
            continue;
        }

        for (p = hwids; *p != '\0'; p += g7b_strlen(p) + 1u) {
            if (g7b_icontains(p, "VEN_106B")) {
                st->appleExposed = 1;
            }
            if (g7b_icontains(p, "VEN_8086&DEV_100E")) {
                st->e1000Found = 1;
            }
            if (g7b_icontains(p, "VEN_1022&DEV_2000")) {
                isPcnet = 1;
                if (g7b_icontains(p, "SUBSYS_20001022&REV_02")) {
                    exactSub = 1;
                    g7b_copy(st->hwid, (unsigned)sizeof(st->hwid), p);
                } else if (st->hwid[0] == '\0') {
                    g7b_copy(st->hwid, (unsigned)sizeof(st->hwid), p);
                }
            }
        }

        if (isPcnet && !st->pcnetFound) {
            ULONG dnStatus = 0u, dnProblem = 0u;
            st->pcnetFound = 1;
            st->pcnetExactSubsys = exactSub;
            if (CM_Get_DevNode_Status(&dnStatus, &dnProblem, dev.DevInst, 0u) == CR_SUCCESS) {
                st->status = (DWORD)dnStatus;
                st->problem = ((dnStatus & DN_HAS_PROBLEM) != 0u) ? (DWORD)dnProblem : 0u;
            } else {
                st->problem = 0xFFFFFFFFu;
            }
            bytes = 0u;
            if (!SetupDiGetDeviceRegistryPropertyA(
                    set, &dev, SPDRP_SERVICE, &regType,
                    (BYTE *)st->service, (DWORD)(sizeof(st->service) - 1u), &bytes)) {
                st->service[0] = '\0';
            }
            bytes = 0u;
            if (!SetupDiGetDeviceRegistryPropertyA(
                    set, &dev, SPDRP_DRIVER, &regType,
                    (BYTE *)st->driverKey, (DWORD)(sizeof(st->driverKey) - 1u), &bytes)) {
                st->driverKey[0] = '\0';
            }
        }
    }

    SetupDiDestroyDeviceInfoList(set);
    return 1;
}

static int
g7b_read_netcfg_guid(const char *driverKey, char *guidOut, unsigned guidCap)
{
    char regPath[256];
    const char *prefix = "SYSTEM\\CurrentControlSet\\Control\\Class\\";
    unsigned pLen = g7b_strlen(prefix);
    unsigned dLen = g7b_strlen(driverKey);
    HKEY hKey = NULL;
    DWORD type = 0u;
    DWORD sz = guidCap - 1u;

    guidOut[0] = '\0';
    if (dLen == 0u || pLen + dLen + 1u >= sizeof(regPath)) {
        return 0;
    }
    g7b_copy(regPath, (unsigned)sizeof(regPath), prefix);
    g7b_copy(regPath + pLen, (unsigned)(sizeof(regPath) - pLen), driverKey);

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, regPath, 0u, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return 0;
    }
    if (RegQueryValueExA(hKey, "NetCfgInstanceId", NULL, &type, (BYTE *)guidOut, &sz) != ERROR_SUCCESS ||
        type != REG_SZ) {
        RegCloseKey(hKey);
        guidOut[0] = '\0';
        return 0;
    }
    guidOut[guidCap - 1u] = '\0';
    RegCloseKey(hKey);
    return (guidOut[0] != '\0') ? 1 : 0;
}

static int
g7b_inspect_ip_and_link(
    const char *netGuid,
    const char **macClassOut,
    const char **linkStateOut,
    const char **dhcpStateOut,
    const char **ipv4ScopeOut,
    unsigned *prefixLenOut,
    int *hasGwOut,
    int *hasDhcpSrvOut,
    int *hasDnsOut,
    int *readyOut)
{
    HMODULE hIp = NULL;
    PFN_GET_ADAPTERS_INFO fnGetAdapters = NULL;
    PFN_GET_IF_ENTRY fnGetIf = NULL;
    PFN_GET_PER_ADAPTER_INFO fnGetPer = NULL;
    ULONG sz = 0u;
    ULONG rc;
    PIP_ADAPTER_INFO buf = NULL;
    PIP_ADAPTER_INFO cur;

    *macClassOut = "UNAVAILABLE";
    *linkStateOut = "UNKNOWN";
    *dhcpStateOut = "UNKNOWN";
    *ipv4ScopeOut = "NONE";
    *prefixLenOut = 0u;
    *hasGwOut = 0;
    *hasDhcpSrvOut = 0;
    *hasDnsOut = 0;
    *readyOut = 0;

    if (netGuid == NULL || netGuid[0] == '\0') {
        return 0;
    }

#ifdef G7NETBIND_HOST_E2E
    fnGetAdapters = g7b_e2e_get_adapters_info;
    fnGetIf = g7b_e2e_get_if_entry;
    fnGetPer = g7b_e2e_get_per_adapter_info;
#else
    hIp = LoadLibraryA("iphlpapi.dll");
    if (hIp == NULL) {
        return 0;
    }
    fnGetAdapters = (PFN_GET_ADAPTERS_INFO)(void *)GetProcAddress(hIp, "GetAdaptersInfo");
    fnGetIf = (PFN_GET_IF_ENTRY)(void *)GetProcAddress(hIp, "GetIfEntry");
    fnGetPer = (PFN_GET_PER_ADAPTER_INFO)(void *)GetProcAddress(hIp, "GetPerAdapterInfo");
#endif
    if (fnGetAdapters == NULL) {
        if (hIp != NULL) FreeLibrary(hIp);
        return 0;
    }

    rc = fnGetAdapters(NULL, &sz);
    if (rc == ERROR_NO_DATA || sz == 0u || sz > (1024u * 1024u)) {
        if (hIp != NULL) FreeLibrary(hIp);
        return 0;
    }
    if (rc != ERROR_BUFFER_OVERFLOW) {
        if (hIp != NULL) FreeLibrary(hIp);
        return 0;
    }

    buf = (PIP_ADAPTER_INFO)HeapAlloc(GetProcessHeap(), 0u, sz);
    if (buf == NULL) {
        if (hIp != NULL) FreeLibrary(hIp);
        return 0;
    }

    if (fnGetAdapters(buf, &sz) == ERROR_SUCCESS) {
        for (cur = buf; cur != NULL; cur = cur->Next) {
            if (cur->Type == MIB_IF_TYPE_ETHERNET && g7b_ieq(cur->AdapterName, netGuid)) {
                DWORD ip = 0u, mask = 0u, gw = 0u, srv = 0u;
                const char *scope;
                int linkUp = 0;

                *macClassOut = g7b_mac_class(cur->Address, cur->AddressLength);

                if (fnGetIf != NULL) {
                    MIB_IFROW row;
                    g7b_zero(&row, (unsigned)sizeof(row));
                    row.dwIndex = cur->Index;
                    if (fnGetIf(&row) == ERROR_SUCCESS) {
                        if (row.dwOperStatus == MIB_IF_OPER_STATUS_OPERATIONAL ||
                            row.dwOperStatus == MIB_IF_OPER_STATUS_CONNECTED) {
                            *linkStateOut = "UP";
                            linkUp = 1;
                        } else {
                            *linkStateOut = "DOWN";
                        }
                    }
                }

                if (g7b_parse_ipv4(cur->IpAddressList.IpAddress.String, &ip)) {
                    scope = g7b_ipv4_scope(ip);
                    *ipv4ScopeOut = scope;
                    if (g7b_parse_ipv4(cur->IpAddressList.IpMask.String, &mask)) {
                        *prefixLenOut = g7b_prefix_len(mask);
                    }
                } else {
                    scope = "NONE";
                }

                if (g7b_parse_ipv4(cur->GatewayList.IpAddress.String, &gw) && gw != 0u) {
                    *hasGwOut = 1;
                }
                if (g7b_parse_ipv4(cur->DhcpServer.IpAddress.String, &srv) && srv != 0u) {
                    *hasDhcpSrvOut = 1;
                }

                if (fnGetPer != NULL) {
                    ULONG psz = 0u;
                    if (fnGetPer(cur->Index, NULL, &psz) == ERROR_BUFFER_OVERFLOW &&
                        psz > 0u && psz <= 65536u) {
                        PIP_PER_ADAPTER_INFO pinfo = (PIP_PER_ADAPTER_INFO)HeapAlloc(GetProcessHeap(), 0u, psz);
                        if (pinfo != NULL) {
                            DWORD dns = 0u;
                            if (fnGetPer(cur->Index, pinfo, &psz) == ERROR_SUCCESS &&
                                g7b_parse_ipv4(pinfo->DnsServerList.IpAddress.String, &dns) &&
                                dns != 0u) {
                                *hasDnsOut = 1;
                            }
                            HeapFree(GetProcessHeap(), 0u, pinfo);
                        }
                    }
                }

                if (cur->DhcpEnabled == 0u) {
                    *dhcpStateOut = (ip != 0u && !g7b_ieq(scope, "APIPA_LINK_LOCAL")) ? "STATIC" : "STATIC_UNCONFIGURED";
                } else if (ip == 0u) {
                    *dhcpStateOut = "UNLEASED";
                } else if (g7b_ieq(scope, "APIPA_LINK_LOCAL")) {
                    *dhcpStateOut = "APIPA_FALLBACK";
                } else {
                    *dhcpStateOut = "LEASE_ACTIVE";
                }

                if (linkUp && ip != 0u && !g7b_ieq(scope, "APIPA_LINK_LOCAL") && !g7b_ieq(scope, "LOOPBACK")) {
                    *readyOut = 1;
                }
                break;
            }
        }
    }

    HeapFree(GetProcessHeap(), 0u, buf);
    if (hIp != NULL) {
        FreeLibrary(hIp);
    }
    return 1;
}

static int
g7b_run_bind(const char *hwid, const char *infPath, DWORD *errOut, int *rebootOut)
{
    char fullPath[512];
    DWORD attrs;
    HMODULE hNewDev = NULL;
    PFN_UPDATE_DRV_A fnUpdate = NULL;
    BOOL reboot = FALSE;
    BOOL ok;

    *errOut = 0u;
    *rebootOut = 0;

    if (infPath == NULL || infPath[0] == '\0') {
        *errOut = 87u; /* ERROR_INVALID_PARAMETER */
        return 0;
    }

    attrs = GetFileAttributesA(infPath);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
        *errOut = 2u; /* ERROR_FILE_NOT_FOUND */
        return 0;
    }

    g7b_zero(fullPath, (unsigned)sizeof(fullPath));
    if (GetFullPathNameA(infPath, (DWORD)(sizeof(fullPath) - 1u), fullPath, NULL) == 0u) {
        *errOut = GetLastError();
        return 0;
    }

#ifdef G7NETBIND_HOST_E2E
    fnUpdate = g7b_e2e_update_driver;
#else
    hNewDev = LoadLibraryA("newdev.dll");
    if (hNewDev == NULL) {
        *errOut = GetLastError();
        return 0;
    }
    fnUpdate = (PFN_UPDATE_DRV_A)(void *)GetProcAddress(hNewDev, "UpdateDriverForPlugAndPlayDevicesA");
#endif
    if (fnUpdate == NULL) {
        *errOut = 127u; /* ERROR_PROC_NOT_FOUND */
        if (hNewDev != NULL) FreeLibrary(hNewDev);
        return 0;
    }

    /* Flags = 0: standard Windows PnP install, zero INSTALLFLAG_FORCE or KMCS bypass */
    ok = fnUpdate(NULL, hwid, fullPath, 0u, &reboot);
    if (!ok) {
        *errOut = GetLastError();
    }
    if (reboot) {
        *rebootOut = 1;
    }
    if (hNewDev != NULL) {
        FreeLibrary(hNewDev);
    }
    return ok ? 1 : 0;
}

static int
g7b_parse_args(const char *cmd, int *modeOut, char *infOut, unsigned infCap)
{
    const char *p = cmd;
    int inQuote = 0;

    *modeOut = 0; /* 0=status, 1=bind, 2=help */
    infOut[0] = '\0';

    /* Skip executable token */
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '"') {
        p++;
        while (*p != '\0' && *p != '"') p++;
        if (*p == '"') p++;
    } else {
        while (*p != '\0' && *p != ' ' && *p != '\t') p++;
    }

    while (*p != '\0') {
        char tok[512];
        unsigned tlen = 0u;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0') break;
        inQuote = 0;
        while (*p != '\0') {
            if (*p == '"') {
                inQuote = !inQuote;
                p++;
                continue;
            }
            if (!inQuote && (*p == ' ' || *p == '\t')) {
                break;
            }
            if (tlen + 1u < sizeof(tok)) {
                tok[tlen++] = *p;
            }
            p++;
        }
        tok[tlen] = '\0';

        if (g7b_ieq(tok, "/help") || g7b_ieq(tok, "/h") || g7b_ieq(tok, "/?") || g7b_ieq(tok, "-h")) {
            *modeOut = 2;
            return 1;
        } else if (g7b_ieq(tok, "/status")) {
            *modeOut = 0;
        } else if (g7b_ieq(tok, "/bind")) {
            *modeOut = 1;
        } else if (*modeOut == 1 && infOut[0] == '\0') {
            g7b_copy(infOut, infCap, tok);
        } else {
            return 0;
        }
    }

    if (*modeOut == 1 && infOut[0] == '\0') {
        return 0;
    }
    return 1;
}

static int
g7b_main(const char *cmdLine)
{
    DWORD osMaj = 0u, osMin = 0u;
    G7B_PCI_STATE pci;
    int mode = 0;
    char infPath[512];
    char netGuid[96];
    const char *macClass = "UNAVAILABLE";
    const char *linkState = "UNKNOWN";
    const char *dhcpState = "UNKNOWN";
    const char *ipv4Scope = "NONE";
    unsigned prefixLen = 0u;
    int hasGw = 0, hasDhcpSrv = 0, hasDns = 0, ready = 0;
    int boundG7 = 0;

    if (!g7b_parse_args(cmdLine, &mode, infPath, (unsigned)sizeof(infPath))) {
        g7b_emit("ERROR=INVALID_ARGUMENTS\r\n");
        return 2;
    }

    if (mode == 2) {
        g7b_emit("Glass7 PCnet Adapter Binding & DHCP Validator (NT 6.0-6.3 x64)\r\n"
                 "Usage:\r\n"
                 "  g7netbind.exe [/status]\r\n"
                 "  g7netbind.exe /bind <path-to-g7net.inf>\r\n");
        return 0;
    }

    if (!g7b_get_nt_version(&osMaj, &osMin) || osMaj != 6u || osMin > 3u) {
        g7b_emit("TARGET_OS_CHECK=UNSUPPORTED\r\n");
        return 2;
    }

    if (!g7b_emit("OS_NT_VERSION=6.") || !g7b_emit_u32(osMin) || !g7b_emit("\r\n")) {
        return 2;
    }

    if (!g7b_scan_pci(&pci)) {
        g7b_emit("PCI_SCAN=FAILED\r\n");
        return 2;
    }

    if (pci.appleExposed) {
        g7b_emit("MAC_STORAGE_GUARD=FAIL_APPLE_PCI_EXPOSED\r\n");
        return 2;
    }
    g7b_emit("MAC_STORAGE_GUARD=PASS\r\n");

    if (!pci.pcnetFound) {
        g7b_emit("PCNET_PRESENT=NO\r\n");
        g7b_emit(pci.e1000Found ? "ALT_NIC_PRESENT=E1000_8086_100E\r\n" : "ALT_NIC_PRESENT=NONE\r\n");
        g7b_emit("NET_STATE=NO_PCNET_ADAPTER\r\n");
        return 1;
    }

    g7b_emit("PCNET_PRESENT=YES\r\n");
    g7b_emit(pci.pcnetExactSubsys ? "PCNET_ID=1022_2000_SUBSYS_20001022_REV02\r\n"
                                  : "PCNET_ID=1022_2000_GENERIC\r\n");

    if (mode == 1) {
        DWORD bindErr = 0u;
        int reboot = 0;
        const char *bindHwid = pci.pcnetExactSubsys
            ? "PCI\\VEN_1022&DEV_2000&SUBSYS_20001022&REV_02"
            : "PCI\\VEN_1022&DEV_2000";
        if (g7b_run_bind(bindHwid, infPath, &bindErr, &reboot)) {
            g7b_emit(reboot ? "BIND_STATUS=REBOOT_REQUIRED\r\n" : "BIND_STATUS=OK\r\n");
            /* Re-scan PCI after binding */
            (void)g7b_scan_pci(&pci);
        } else {
            g7b_emit("BIND_STATUS=FAILED\r\nBIND_WIN32_ERROR=");
            g7b_emit_hex8(bindErr);
            g7b_emit("\r\n");
            return 1;
        }
    }

    g7b_emit("PNP_STATUS=");
    g7b_emit_hex8(pci.status);
    g7b_emit("\r\nPNP_PROBLEM=");
    g7b_emit_u32(pci.problem);
    g7b_emit("\r\n");

    boundG7 = g7b_ieq(pci.service, "g7net");
    g7b_emit(boundG7 ? "DRIVER_SERVICE=G7NET\r\n"
                     : (pci.service[0] != '\0' ? "DRIVER_SERVICE=OTHER\r\n" : "DRIVER_SERVICE=UNBOUND\r\n"));

    if ((pci.status & DN_STARTED) != 0u && pci.problem == 0u &&
        g7b_read_netcfg_guid(pci.driverKey, netGuid, (unsigned)sizeof(netGuid))) {
        (void)g7b_inspect_ip_and_link(
            netGuid, &macClass, &linkState, &dhcpState, &ipv4Scope,
            &prefixLen, &hasGw, &hasDhcpSrv, &hasDns, &ready);
    }

    g7b_emit("MAC_CLASS="); g7b_emit(macClass); g7b_emit("\r\n");
    g7b_emit("LINK_STATE="); g7b_emit(linkState); g7b_emit("\r\n");
    g7b_emit("DHCP_STATE="); g7b_emit(dhcpState); g7b_emit("\r\n");
    g7b_emit("IPV4_SCOPE="); g7b_emit(ipv4Scope); g7b_emit("\r\n");
    g7b_emit("IPV4_PREFIX_LEN="); g7b_emit_u32(prefixLen); g7b_emit("\r\n");
    g7b_emit(hasGw ? "HAS_GATEWAY=YES\r\n" : "HAS_GATEWAY=NO\r\n");
    g7b_emit(hasDhcpSrv ? "HAS_DHCP_SERVER=YES\r\n" : "HAS_DHCP_SERVER=NO\r\n");
    g7b_emit(hasDns ? "HAS_DNS=YES\r\n" : "HAS_DNS=NO\r\n");

    if (boundG7 && (pci.status & DN_STARTED) != 0u && pci.problem == 0u && ready) {
        g7b_emit("NET_STATE=READY\r\n");
        return 0;
    }
    if (!boundG7) {
        g7b_emit("NET_STATE=DRIVER_NOT_BOUND\r\n");
    } else if (pci.problem != 0u || (pci.status & DN_STARTED) == 0u) {
        g7b_emit("NET_STATE=PNP_NOT_STARTED\r\n");
    } else if (!g7b_ieq(linkState, "UP")) {
        g7b_emit("NET_STATE=LINK_DOWN\r\n");
    } else {
        g7b_emit("NET_STATE=WAITING_FOR_DHCP\r\n");
    }
    return 1;
}

#ifndef G7NETBIND_HOST_E2E
void entry(void)
{
    int rc = g7b_main(GetCommandLineA());
    ExitProcess((UINT)rc);
}
#endif
