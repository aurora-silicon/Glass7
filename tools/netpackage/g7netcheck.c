/* SPDX-License-Identifier: MIT */
/*
 * Glass7 Full TCP/IP & Networking End-to-End Guest Probe (g7netcheck.exe)
 *
 * Standalone freestanding Win64 C11 console probe (zero CRT / zero UCRT;
 * imports strictly inbox Vista+ KERNEL32.dll, WS2_32.dll, IPHLPAPI.DLL)
 * targeting Windows Vista SP2 (NT 6.0), Windows 7 SP1 (NT 6.1), and
 * Windows 8.1 x64 (NT 6.3).
 *
 * Verifies all 6 layers of full desktop networking:
 *   1. NDIS Ethernet adapter presence, link UP, valid MAC class, DHCP lease
 *   2. ARP resolution of virtual gateway / default router (SendARP)
 *   3. ICMP Echo round-trip & payload integrity (IcmpSendEcho)
 *   4. RFC 1035 UDP DNS query & A-record verification (default: glass7.local)
 *   5. HTTP/1.1 GET /health against 10.0.2.2:8080
 *   6. Multi-KB full-duplex TCP stream echo + IEEE CRC-32 + throughput
 *
 * Privacy Guarantee (per Glass7/AGENTS.md):
 *   - NEVER logs raw MAC addresses, raw IPv4/IPv6 addresses, adapter GUIDs,
 *     SSIDs, hostnames, DNS server IPs, or local filesystem paths.
 *   - Reports only coarse classifications (MAC class, IPv4 RFC scope, prefix
 *     length), pass/fail statuses, timings, byte counts, and CRC-32 digests.
 */

#ifndef WINVER
#define WINVER       0x0600
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <stdint.h>

/* ------------------------------------------------------------------------- */
/* Dynamic Win32 / IP Helper Declarations (Vista NT 6.0+ Baseline)           */
/* ------------------------------------------------------------------------- */

typedef struct _G7C_RTL_OSVERW {
    DWORD dwOSVersionInfoSize;
    DWORD dwMajorVersion;
    DWORD dwMinorVersion;
    DWORD dwBuildNumber;
    DWORD dwPlatformId;
    WORD  szCSDVersion[128];
} G7C_RTL_OSVERW;

typedef LONG (WINAPI *PFN_RTL_GET_VERSION)(G7C_RTL_OSVERW *);

/* Explicit x64 ICMP_ECHO_REPLY layout compatible across Win 6.0 - 6.3 */
typedef struct _G7C_ICMP_ECHO_REPLY {
    ULONG  Address;
    ULONG  Status;
    ULONG  RoundTripTime;
    USHORT DataSize;
    USHORT Reserved;
    PVOID  Data;
    struct {
        UCHAR  Ttl;
        UCHAR  Tos;
        UCHAR  Flags;
        UCHAR  OptionsSize;
        PUCHAR OptionsData;
    } Options;
} G7C_ICMP_ECHO_REPLY;

typedef HANDLE (WINAPI *PFN_ICMP_CREATE_FILE)(VOID);
typedef BOOL   (WINAPI *PFN_ICMP_CLOSE_HANDLE)(HANDLE);
typedef DWORD  (WINAPI *PFN_ICMP_SEND_ECHO)(
    HANDLE, ULONG, LPVOID, WORD, LPVOID, LPVOID, DWORD, DWORD);
typedef DWORD  (WINAPI *PFN_SEND_ARP)(ULONG, ULONG, PVOID, PULONG);

/* ------------------------------------------------------------------------- */
/* Freestanding Memory, String, Heap & Console Output Helpers (Zero CRT)     */
/* ------------------------------------------------------------------------- */

static void g7c_zero(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    while (n > 0u) {
        *p++ = 0u;
        n--;
    }
}

static void g7c_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n > 0u) {
        *d++ = *s++;
        n--;
    }
}

static int g7c_memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (size_t i = 0u; i < n; ++i) {
        if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
    }
    return 0;
}

static size_t g7c_strlen(const char *s) {
    size_t n = 0u;
    while (s[n] != '\0') n++;
    return n;
}

static int g7c_streq(const char *a, const char *b) {
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) return 0;
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0');
}

static int g7c_contains(const char *hay, const char *needle) {
    size_t nlen = g7c_strlen(needle);
    if (nlen == 0u) return 1;
    for (size_t i = 0u; hay[i] != '\0'; ++i) {
        size_t j = 0u;
        while (j < nlen && hay[i + j] == needle[j]) j++;
        if (j == nlen) return 1;
    }
    return 0;
}

static void *g7c_alloc(size_t n) {
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n);
}

static void g7c_free(void *p) {
    if (p) (void)HeapFree(GetProcessHeap(), 0u, p);
}

static void g7c_emit(const char *s) {
    DWORD len = (DWORD)g7c_strlen(s);
    DWORD written = 0u;
    if (len > 0u) {
        (void)WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, len, &written, NULL);
    }
}

static void g7c_emit_u64(uint64_t v) {
    char rev[24];
    char buf[24];
    size_t r = 0u, p = 0u;
    if (v == 0ULL) {
        g7c_emit("0");
        return;
    }
    while (v > 0ULL && r < sizeof(rev)) {
        rev[r++] = (char)('0' + (v % 10ULL));
        v /= 10ULL;
    }
    while (r > 0u) buf[p++] = rev[--r];
    buf[p] = '\0';
    g7c_emit(buf);
}

static void g7c_emit_hex8(uint32_t v) {
    static const char hex[] = "0123456789ABCDEF";
    char buf[11];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 8; ++i) {
        buf[9 - i] = hex[v & 0xFu];
        v >>= 4;
    }
    buf[10] = '\0';
    g7c_emit(buf);
}

static void g7c_kv_str(const char *k, const char *v) {
    g7c_emit(k);
    g7c_emit("=");
    g7c_emit(v);
    g7c_emit("\r\n");
}

static void g7c_kv_u64(const char *k, uint64_t v) {
    g7c_emit(k);
    g7c_emit("=");
    g7c_emit_u64(v);
    g7c_emit("\r\n");
}

static void g7c_kv_hex8(const char *k, uint32_t v) {
    g7c_emit(k);
    g7c_emit("=");
    g7c_emit_hex8(v);
    g7c_emit("\r\n");
}

/* ------------------------------------------------------------------------- */
/* Privacy-Safe Classifiers, CRC-32 & Parsers                                */
/* ------------------------------------------------------------------------- */

static uint32_t g7c_crc32(const uint8_t *buf, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0u; i < len; ++i) {
        crc ^= buf[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return ~crc;
}

static int g7c_parse_u32(const char *s, uint32_t *out) {
    if (!s || !*s) return 0;
    uint64_t acc = 0ULL;
    while (*s >= '0' && *s <= '9') {
        acc = acc * 10ULL + (uint64_t)(*s - '0');
        if (acc > 0xFFFFFFFFULL) return 0;
        s++;
    }
    if (*s != '\0') return 0;
    *out = (uint32_t)acc;
    return 1;
}

static int g7c_parse_ipv4_host(const char *s, uint32_t *out) {
    if (!s || !*s) return 0;
    uint32_t acc = 0u;
    for (int oct = 0; oct < 4; ++oct) {
        unsigned val = 0u;
        int digits = 0;
        while (*s >= '0' && *s <= '9') {
            val = val * 10u + (unsigned)(*s - '0');
            if (val > 255u) return 0;
            s++;
            digits++;
        }
        if (digits == 0) return 0;
        if (oct < 3) {
            if (*s != '.') return 0;
            s++;
        } else if (*s != '\0') {
            return 0;
        }
        acc = (acc << 8) | val;
    }
    *out = acc;
    return 1;
}

static const char *g7c_ipv4_scope(uint32_t ip_host) {
    uint32_t a = (ip_host >> 24) & 0xFFu;
    uint32_t b = (ip_host >> 16) & 0xFFu;
    uint32_t c = (ip_host >> 8) & 0xFFu;
    if (ip_host == 0u) return "NONE";
    if (a == 10u && b == 0u && c == 2u) return "SYNTHETIC_NAT_10_0_2";
    if (a == 10u) return "RFC1918_10";
    if (a == 172u && b >= 16u && b <= 31u) return "RFC1918_172_16";
    if (a == 192u && b == 168u) return "RFC1918_192_168";
    if (a == 100u && b >= 64u && b <= 127u) return "CGNAT_100_64";
    if (a == 169u && b == 254u) return "APIPA_LINK_LOCAL";
    if (a == 127u) return "LOOPBACK";
    return "PUBLIC_ROUTABLE";
}

static unsigned g7c_prefix_len(uint32_t mask_host) {
    unsigned bits = 0u;
    while ((mask_host & 0x80000000u) != 0u) {
        bits++;
        mask_host <<= 1;
    }
    return bits;
}

static const char *g7c_mac_class(const uint8_t *mac, size_t len) {
    if (!mac || len != 6u) return "UNAVAILABLE";
    if ((mac[0] & 0x01u) != 0u) return "INVALID_MULTICAST";
    uint8_t acc = 0u;
    for (size_t i = 0u; i < 6u; ++i) acc |= mac[i];
    if (acc == 0u) return "INVALID_ZERO";
    return ((mac[0] & 0x02u) != 0u) ? "VALID_UNICAST_LOCAL" : "VALID_UNICAST_GLOBAL";
}

static uint64_t g7c_now_us(void) {
    LARGE_INTEGER freq, ctr;
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0 &&
        QueryPerformanceCounter(&ctr)) {
        return (uint64_t)((ctr.QuadPart * 1000000ULL) / (uint64_t)freq.QuadPart);
    }
    return (uint64_t)GetTickCount() * 1000ULL;
}

static void g7c_emit_os_version(void) {
    HMODULE hNt = GetModuleHandleA("ntdll.dll");
    if (hNt) {
        PFN_RTL_GET_VERSION fn = (PFN_RTL_GET_VERSION)(void *)GetProcAddress(hNt, "RtlGetVersion");
        if (fn) {
            G7C_RTL_OSVERW v;
            g7c_zero(&v, sizeof(v));
            v.dwOSVersionInfoSize = (DWORD)sizeof(v);
            if (fn(&v) == 0L) {
                g7c_emit("OS_NT_VERSION=");
                g7c_emit_u64(v.dwMajorVersion);
                g7c_emit(".");
                g7c_emit_u64(v.dwMinorVersion);
                g7c_emit(".");
                g7c_emit_u64(v.dwBuildNumber);
                g7c_emit("\r\n");
                return;
            }
        }
    }
    g7c_kv_str("OS_NT_VERSION", "UNKNOWN");
}

/* ------------------------------------------------------------------------- */
/* Stage 1: NDIS Ethernet Adapter Presence, Link UP & DHCP Lease             */
/* ------------------------------------------------------------------------- */

typedef struct {
    int         found;
    int         link_up;
    int         dhcp_active;
    int         has_gw;
    int         has_dns;
    uint32_t    ip_host;
    uint32_t    mask_host;
    uint32_t    gw_host;
    uint32_t    dns_host;
    const char *mac_class;
    const char *dhcp_state;
} adapter_check_t;

static int stage_adapter_check(adapter_check_t *out) {
    g7c_zero(out, sizeof(*out));
    out->mac_class = "UNAVAILABLE";
    out->dhcp_state = "UNKNOWN";

    ULONG sz = 0u;
    ULONG rc = GetAdaptersInfo(NULL, &sz);
    if (rc != ERROR_BUFFER_OVERFLOW || sz == 0u || sz > 2u * 1024u * 1024u) {
        g7c_kv_str("ADAPTER_PRESENT", "NO");
        g7c_kv_str("STAGE_ADAPTER", "FAIL");
        return 0;
    }

    PIP_ADAPTER_INFO list = (PIP_ADAPTER_INFO)g7c_alloc(sz);
    if (!list) {
        g7c_kv_str("ADAPTER_PRESENT", "NO");
        g7c_kv_str("STAGE_ADAPTER", "FAIL");
        return 0;
    }
    if (GetAdaptersInfo(list, &sz) != ERROR_SUCCESS) {
        g7c_free(list);
        g7c_kv_str("ADAPTER_PRESENT", "NO");
        g7c_kv_str("STAGE_ADAPTER", "FAIL");
        return 0;
    }

    int best_score = -1;
    for (PIP_ADAPTER_INFO cur = list; cur != NULL; cur = cur->Next) {
        if (cur->Type != MIB_IF_TYPE_ETHERNET) continue;

        MIB_IFROW row;
        g7c_zero(&row, sizeof(row));
        row.dwIndex = cur->Index;
        int up = 0;
        if (GetIfEntry(&row) == NO_ERROR) {
            if (row.dwOperStatus == MIB_IF_OPER_STATUS_OPERATIONAL ||
                row.dwOperStatus == MIB_IF_OPER_STATUS_CONNECTED) {
                up = 1;
            }
        }

        uint32_t ip = 0u, mask = 0u, gw = 0u, dns = 0u;
        (void)g7c_parse_ipv4_host(cur->IpAddressList.IpAddress.String, &ip);
        (void)g7c_parse_ipv4_host(cur->IpAddressList.IpMask.String, &mask);
        (void)g7c_parse_ipv4_host(cur->GatewayList.IpAddress.String, &gw);

        ULONG psz = 0u;
        if (GetPerAdapterInfo(cur->Index, NULL, &psz) == ERROR_BUFFER_OVERFLOW &&
            psz > 0u && psz <= 65536u) {
            PIP_PER_ADAPTER_INFO pi = (PIP_PER_ADAPTER_INFO)g7c_alloc(psz);
            if (pi) {
                if (GetPerAdapterInfo(cur->Index, pi, &psz) == ERROR_SUCCESS) {
                    (void)g7c_parse_ipv4_host(pi->DnsServerList.IpAddress.String, &dns);
                }
                g7c_free(pi);
            }
        }

        const char *scope = g7c_ipv4_scope(ip);
        int is_usable = (ip != 0u && !g7c_streq(scope, "APIPA_LINK_LOCAL") &&
                         !g7c_streq(scope, "LOOPBACK"));
        int score = 1 + (up ? 4 : 0) + (is_usable ? 8 : 0) +
                    (g7c_streq(scope, "SYNTHETIC_NAT_10_0_2") ? 16 : 0);

        if (score > best_score) {
            best_score = score;
            out->found     = 1;
            out->link_up   = up;
            out->ip_host   = ip;
            out->mask_host = mask;
            out->gw_host   = gw;
            out->dns_host  = dns;
            out->has_gw    = (gw != 0u);
            out->has_dns   = (dns != 0u);
            out->mac_class = g7c_mac_class(cur->Address, cur->AddressLength);

            if (cur->DhcpEnabled == 0u) {
                out->dhcp_state = is_usable ? "STATIC" : "STATIC_UNCONFIGURED";
                out->dhcp_active = is_usable;
            } else if (ip == 0u) {
                out->dhcp_state = "UNLEASED";
                out->dhcp_active = 0;
            } else if (g7c_streq(scope, "APIPA_LINK_LOCAL")) {
                out->dhcp_state = "APIPA_FALLBACK";
                out->dhcp_active = 0;
            } else {
                out->dhcp_state = "LEASE_ACTIVE";
                out->dhcp_active = 1;
            }
        }
    }

    g7c_free(list);

    g7c_kv_str("ADAPTER_PRESENT", out->found ? "YES" : "NO");
    g7c_kv_str("MAC_CLASS", out->mac_class);
    g7c_kv_str("LINK_STATE", out->link_up ? "UP" : "DOWN");
    g7c_kv_str("DHCP_STATE", out->dhcp_state);
    g7c_kv_str("IPV4_SCOPE", g7c_ipv4_scope(out->ip_host));
    g7c_kv_u64("IPV4_PREFIX_LEN", g7c_prefix_len(out->mask_host));
    g7c_kv_str("HAS_GATEWAY", out->has_gw ? "YES" : "NO");
    g7c_kv_str("HAS_DNS", out->has_dns ? "YES" : "NO");

    int ok = (out->found && out->link_up && out->dhcp_active);
    g7c_kv_str("STAGE_ADAPTER", ok ? "PASS" : "FAIL");
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Stage 2: ARP Reachability (SendARP)                                       */
/* ------------------------------------------------------------------------- */

static int stage_arp_check(HMODULE hIphlp, uint32_t target_ip_host) {
    PFN_SEND_ARP fnSendArp = hIphlp
        ? (PFN_SEND_ARP)(void *)GetProcAddress(hIphlp, "SendARP")
        : NULL;
    if (!fnSendArp) {
        g7c_kv_str("STAGE_ARP", "FAIL");
        return 0;
    }

    uint8_t mac[8];
    g7c_zero(mac, sizeof(mac));
    ULONG macLen = 6u;
    uint64_t t0 = g7c_now_us();
    DWORD rc = fnSendArp(htonl(target_ip_host), 0u, mac, &macLen);
    uint64_t dt_ms = (g7c_now_us() - t0) / 1000ULL;

    const char *mcls = (rc == NO_ERROR) ? g7c_mac_class(mac, macLen) : "UNAVAILABLE";
    int ok = (rc == NO_ERROR && macLen == 6u &&
              (g7c_streq(mcls, "VALID_UNICAST_LOCAL") ||
               g7c_streq(mcls, "VALID_UNICAST_GLOBAL")));
    g7c_zero(mac, sizeof(mac));

    g7c_kv_str("ARP_TARGET_SCOPE", g7c_ipv4_scope(target_ip_host));
    g7c_kv_str("ARP_MAC_CLASS", mcls);
    g7c_kv_u64("ARP_RTT_MS", dt_ms);
    g7c_kv_str("STAGE_ARP", ok ? "PASS" : "FAIL");
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Stage 3: ICMP Echo Reachability (IcmpSendEcho)                            */
/* ------------------------------------------------------------------------- */

static int stage_icmp_check(HMODULE hIphlp, uint32_t target_ip_host) {
    PFN_ICMP_CREATE_FILE  fnCreate = hIphlp ? (PFN_ICMP_CREATE_FILE)(void *)GetProcAddress(hIphlp, "IcmpCreateFile") : NULL;
    PFN_ICMP_SEND_ECHO    fnSend   = hIphlp ? (PFN_ICMP_SEND_ECHO)(void *)GetProcAddress(hIphlp, "IcmpSendEcho") : NULL;
    PFN_ICMP_CLOSE_HANDLE fnClose  = hIphlp ? (PFN_ICMP_CLOSE_HANDLE)(void *)GetProcAddress(hIphlp, "IcmpCloseHandle") : NULL;

    if (!fnCreate || !fnSend || !fnClose) {
        g7c_kv_str("STAGE_ICMP", "FAIL");
        return 0;
    }

    HANDLE hIcmp = fnCreate();
    if (hIcmp == INVALID_HANDLE_VALUE || hIcmp == NULL) {
        g7c_kv_str("STAGE_ICMP", "FAIL");
        return 0;
    }

    uint8_t send_data[32];
    for (size_t i = 0u; i < sizeof(send_data); ++i) {
        send_data[i] = (uint8_t)(0xA0u + i);
    }

    uint8_t reply_buf[sizeof(G7C_ICMP_ECHO_REPLY) + 64u];
    g7c_zero(reply_buf, sizeof(reply_buf));

    DWORD cnt = fnSend(hIcmp, htonl(target_ip_host),
                       send_data, (WORD)sizeof(send_data), NULL,
                       reply_buf, (DWORD)sizeof(reply_buf), 2000u);

    int ok = 0;
    uint64_t rtt = 0ULL;
    uint64_t status = 0xFFFFFFFFULL;
    if (cnt >= 1u) {
        const G7C_ICMP_ECHO_REPLY *rep = (const G7C_ICMP_ECHO_REPLY *)reply_buf;
        status = rep->Status;
        rtt    = rep->RoundTripTime;
        if (rep->Status == 0u && rep->DataSize == sizeof(send_data) &&
            rep->Data != NULL && g7c_memcmp(rep->Data, send_data, sizeof(send_data)) == 0) {
            ok = 1;
        }
    }

    fnClose(hIcmp);
    g7c_kv_u64("ICMP_RTT_MS", rtt);
    g7c_kv_u64("ICMP_WIN_STATUS", status);
    g7c_kv_str("STAGE_ICMP", ok ? "PASS" : "FAIL");
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Stage 4: Direct RFC 1035 UDP DNS Query                                    */
/* ------------------------------------------------------------------------- */

static int encode_dns_qname(const char *host, uint8_t *out, size_t cap, size_t *len_out) {
    size_t pos = 0u;
    const char *p = host;
    while (*p != '\0') {
        const char *dot = p;
        while (*dot != '\0' && *dot != '.') dot++;
        size_t lab = (size_t)(dot - p);
        if (lab == 0u || lab > 63u || pos + 1u + lab + 1u > cap) {
            return 0;
        }
        out[pos++] = (uint8_t)lab;
        g7c_memcpy(out + pos, p, lab);
        pos += lab;
        if (*dot == '\0') break;
        p = dot + 1;
    }
    if (pos + 1u > cap) return 0;
    out[pos++] = 0u;
    *len_out = pos;
    return 1;
}

static size_t skip_dns_name(const uint8_t *pkt, size_t pkt_len, size_t off) {
    size_t steps = 0u;
    while (off < pkt_len && steps < 128u) {
        uint8_t b = pkt[off];
        if (b == 0u) return off + 1u;
        if ((b & 0xC0u) == 0xC0u) {
            return (off + 2u <= pkt_len) ? (off + 2u) : pkt_len + 1u;
        }
        off += 1u + (size_t)b;
        steps++;
    }
    return pkt_len + 1u;
}

static int stage_dns_check(uint32_t dns_ip_host, const char *qhost) {
    uint8_t q[512];
    g7c_zero(q, sizeof(q));
    uint16_t txid = (uint16_t)((GetTickCount() ^ 0x4737u) & 0xFFFFu);
    if (txid == 0u) txid = 0x1234u;
    q[0] = (uint8_t)(txid >> 8);
    q[1] = (uint8_t)(txid & 0xFFu);
    q[2] = 0x01u; /* RD=1 */
    q[5] = 0x01u; /* QDCOUNT=1 */

    size_t qname_len = 0u;
    if (!encode_dns_qname(qhost, q + 12, sizeof(q) - 16u, &qname_len)) {
        g7c_kv_str("STAGE_DNS", "FAIL");
        return 0;
    }
    size_t qlen = 12u + qname_len;
    q[qlen++] = 0x00u; q[qlen++] = 0x01u; /* QTYPE = A */
    q[qlen++] = 0x00u; q[qlen++] = 0x01u; /* QCLASS = IN */

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        g7c_kv_str("STAGE_DNS", "FAIL");
        return 0;
    }
    DWORD timeout_ms = 3000u;
    (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout_ms, sizeof(timeout_ms));
    (void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout_ms, sizeof(timeout_ms));

    struct sockaddr_in sa;
    g7c_zero(&sa, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(53u);
    sa.sin_addr.s_addr = htonl(dns_ip_host);

    uint64_t t0 = g7c_now_us();
    int sent = sendto(s, (const char *)q, (int)qlen, 0, (struct sockaddr *)&sa, sizeof(sa));
    uint8_t resp[512];
    int got = (sent == (int)qlen) ? recvfrom(s, (char *)resp, (int)sizeof(resp), 0, NULL, NULL) : -1;
    uint64_t dt_ms = (g7c_now_us() - t0) / 1000ULL;
    closesocket(s);

    int ok = 0;
    uint32_t ans_ip = 0u;
    uint64_t rcode = 15ULL;
    uint64_t ancount = 0ULL;
    if (got >= 12) {
        uint16_t rxid  = (uint16_t)(((uint16_t)resp[0] << 8) | resp[1]);
        uint16_t flags = (uint16_t)(((uint16_t)resp[2] << 8) | resp[3]);
        uint16_t qdc   = (uint16_t)(((uint16_t)resp[4] << 8) | resp[5]);
        ancount        = (uint64_t)(((uint16_t)resp[6] << 8) | resp[7]);
        rcode          = (uint64_t)(flags & 0x0Fu);

        if (rxid == txid && (flags & 0x8000u) != 0u && rcode == 0ULL && ancount >= 1ULL) {
            size_t off = 12u;
            for (uint16_t i = 0u; i < qdc && off <= (size_t)got; ++i) {
                off = skip_dns_name(resp, (size_t)got, off);
                off += 4u;
            }
            for (uint64_t i = 0ULL; i < ancount && off + 10u <= (size_t)got; ++i) {
                off = skip_dns_name(resp, (size_t)got, off);
                if (off + 10u > (size_t)got) break;
                uint16_t rtype  = (uint16_t)(((uint16_t)resp[off] << 8) | resp[off + 1]);
                uint16_t rclass = (uint16_t)(((uint16_t)resp[off + 2] << 8) | resp[off + 3]);
                uint16_t rdlen  = (uint16_t)(((uint16_t)resp[off + 8] << 8) | resp[off + 9]);
                off += 10u;
                if (off + rdlen > (size_t)got) break;
                if (rtype == 1u && rclass == 1u && rdlen == 4u) {
                    ans_ip = ((uint32_t)resp[off] << 24) | ((uint32_t)resp[off + 1] << 16) |
                             ((uint32_t)resp[off + 2] << 8) | (uint32_t)resp[off + 3];
                    ok = (ans_ip != 0u);
                    break;
                }
                off += rdlen;
            }
        }
    }

    g7c_kv_str("DNS_SERVER_SCOPE", g7c_ipv4_scope(dns_ip_host));
    g7c_kv_u64("DNS_RCODE", rcode);
    g7c_kv_u64("DNS_ANSWERS", ancount);
    g7c_kv_str("DNS_ANSWER_SCOPE", g7c_ipv4_scope(ans_ip));
    g7c_kv_u64("DNS_RTT_MS", dt_ms);
    g7c_kv_str("STAGE_DNS", ok ? "PASS" : "FAIL");
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Stage 5: HTTP/1.1 GET /health Probe                                       */
/* ------------------------------------------------------------------------- */

static int stage_http_health(uint32_t target_ip_host, uint16_t port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        g7c_kv_str("STAGE_HTTP", "FAIL");
        return 0;
    }
    DWORD timeout_ms = 5000u;
    (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout_ms, sizeof(timeout_ms));
    (void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout_ms, sizeof(timeout_ms));

    struct sockaddr_in sa;
    g7c_zero(&sa, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = htonl(target_ip_host);

    uint64_t t0 = g7c_now_us();
    int ok = 0;
    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
        const char *req =
            "GET /health HTTP/1.1\r\n"
            "Host: glass7.local\r\n"
            "Connection: close\r\n\r\n";
        int rlen = (int)g7c_strlen(req);
        if (send(s, req, rlen, 0) == rlen) {
            char buf[512];
            size_t total = 0u;
            while (total + 1u < sizeof(buf)) {
                int n = recv(s, buf + total, (int)(sizeof(buf) - 1u - total), 0);
                if (n <= 0) break;
                total += (size_t)n;
            }
            buf[total] = '\0';
            if (g7c_contains(buf, "HTTP/1.1 200 OK") && g7c_contains(buf, "\r\n\r\nOK\n")) {
                ok = 1;
            }
        }
    }
    uint64_t dt_ms = (g7c_now_us() - t0) / 1000ULL;
    closesocket(s);

    g7c_kv_u64("HTTP_RTT_MS", dt_ms);
    g7c_kv_str("STAGE_HTTP", ok ? "PASS" : "FAIL");
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Stage 6: Multi-KB Full-Duplex TCP Echo Stream + CRC32 + Throughput        */
/* ------------------------------------------------------------------------- */

static int stage_tcp_echo(uint32_t target_ip_host, uint16_t port, uint32_t total_bytes) {
    uint8_t *tx = (uint8_t *)g7c_alloc(total_bytes);
    uint8_t *rx = (uint8_t *)g7c_alloc(total_bytes);
    if (!tx || !rx) {
        g7c_free(tx);
        g7c_free(rx);
        g7c_kv_str("STAGE_TCP_ECHO", "FAIL");
        return 0;
    }

    tx[0] = 'G'; tx[1] = '7'; tx[2] = 'N'; tx[3] = 'C';
    uint32_t prng = 0x13579BDFu;
    for (uint32_t i = 4u; i < total_bytes; ++i) {
        prng = prng * 1664525u + 1013904223u;
        tx[i] = (uint8_t)(prng >> 24);
    }
    uint32_t tx_crc = g7c_crc32(tx, total_bytes);

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        g7c_free(tx);
        g7c_free(rx);
        g7c_kv_str("STAGE_TCP_ECHO", "FAIL");
        return 0;
    }
    int one = 1;
    (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));

    struct sockaddr_in sa;
    g7c_zero(&sa, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = htonl(target_ip_host);

    uint64_t t0 = g7c_now_us();
    int ok = 0;
    uint32_t sent_off = 0u;
    uint32_t recv_off = 0u;

    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
        u_long nb = 1u;
        (void)ioctlsocket(s, FIONBIO, &nb);

        int shut_sent = 0;
        int eof_seen = 0;
        uint64_t deadline = t0 + 15000000ULL;

        while (!eof_seen && g7c_now_us() < deadline) {
            fd_set rfds, wfds;
            FD_ZERO(&rfds);
            FD_ZERO(&wfds);
            FD_SET(s, &rfds);
            if (sent_off < total_bytes) {
                FD_SET(s, &wfds);
            }
            struct timeval tv;
            tv.tv_sec = 0;
            tv.tv_usec = 100000;
            int sel = select(0, &rfds, (sent_off < total_bytes) ? &wfds : NULL, NULL, &tv);
            if (sel < 0) break;

            if (sent_off < total_bytes && FD_ISSET(s, &wfds)) {
                uint32_t chunk = total_bytes - sent_off;
                if (chunk > 8192u) chunk = 8192u;
                int n = send(s, (const char *)(tx + sent_off), (int)chunk, 0);
                if (n > 0) {
                    sent_off += (uint32_t)n;
                    if (sent_off == total_bytes && !shut_sent) {
                        (void)shutdown(s, SD_SEND);
                        shut_sent = 1;
                    }
                } else if (n < 0 && WSAGetLastError() != WSAEWOULDBLOCK) {
                    break;
                }
            }

            if (FD_ISSET(s, &rfds)) {
                uint32_t room = total_bytes - recv_off;
                char drain[256];
                int n = (room > 0u)
                    ? recv(s, (char *)(rx + recv_off), (int)(room > 8192u ? 8192u : room), 0)
                    : recv(s, drain, (int)sizeof(drain), 0);
                if (n > 0) {
                    if (room > 0u) recv_off += (uint32_t)n;
                } else if (n == 0) {
                    eof_seen = 1;
                } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
                    break;
                }
            }
        }

        if (sent_off == total_bytes && recv_off == total_bytes &&
            g7c_memcmp(tx, rx, total_bytes) == 0) {
            ok = 1;
        }
    }

    uint64_t dt_us = g7c_now_us() - t0;
    if (dt_us == 0ULL) dt_us = 1ULL;
    uint32_t rx_crc = (recv_off == total_bytes) ? g7c_crc32(rx, total_bytes) : 0u;
    uint64_t kbps = (((uint64_t)sent_off + (uint64_t)recv_off) * 1000ULL) / dt_us;

    closesocket(s);
    g7c_free(tx);
    g7c_free(rx);

    g7c_kv_u64("TCP_ECHO_TX_BYTES", sent_off);
    g7c_kv_u64("TCP_ECHO_RX_BYTES", recv_off);
    g7c_kv_hex8("TCP_ECHO_TX_CRC32", tx_crc);
    g7c_kv_hex8("TCP_ECHO_RX_CRC32", rx_crc);
    g7c_kv_str("TCP_ECHO_CRC_MATCH", (ok && tx_crc == rx_crc) ? "YES" : "NO");
    g7c_kv_u64("TCP_ECHO_MS", dt_us / 1000ULL);
    g7c_kv_u64("TCP_ECHO_KBPS", kbps);
    g7c_kv_str("STAGE_TCP_ECHO", ok ? "PASS" : "FAIL");
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Command-Line Tokenizer & Freestanding Win64 Entry Point                   */
/* ------------------------------------------------------------------------- */

static int next_token(const char **pp, char *out, size_t cap) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') { *pp = p; return 0; }
    size_t n = 0u;
    int in_q = 0;
    while (*p != '\0') {
        if (*p == '"') { in_q = !in_q; p++; continue; }
        if (!in_q && (*p == ' ' || *p == '\t')) break;
        if (n + 1u < cap) out[n++] = *p;
        p++;
    }
    out[n] = '\0';
    *pp = p;
    return 1;
}

void entry(void) {
    uint32_t target_ip = 0x0A000202u; /* 10.0.2.2 */
    uint32_t dns_ip    = 0x0A000203u; /* 10.0.2.3 */
    uint16_t port      = 8080u;
    uint32_t bytes     = 65536u;
    char     qhost[128];
    int      custom_target = 0;
    int      custom_dns    = 0;

    g7c_memcpy(qhost, "glass7.local", 13u);

    const char *cmd = GetCommandLineA();
    char tok[128];
    (void)next_token(&cmd, tok, sizeof(tok)); /* skip argv[0] */

    while (next_token(&cmd, tok, sizeof(tok))) {
        char val[128];
        if (g7c_streq(tok, "--help") || g7c_streq(tok, "/?") || g7c_streq(tok, "/h")) {
            g7c_emit("Glass7 Full Networking E2E Probe (NT 6.0-6.3 x64)\r\n"
                     "Usage: g7netcheck.exe [--target IPv4] [--dns IPv4] [--port N] [--bytes N] [--host NAME]\r\n");
            ExitProcess(0u);
        } else if (g7c_streq(tok, "--target") && next_token(&cmd, val, sizeof(val))) {
            if (!g7c_parse_ipv4_host(val, &target_ip)) ExitProcess(2u);
            custom_target = 1;
        } else if (g7c_streq(tok, "--dns") && next_token(&cmd, val, sizeof(val))) {
            if (!g7c_parse_ipv4_host(val, &dns_ip)) ExitProcess(2u);
            custom_dns = 1;
        } else if (g7c_streq(tok, "--port") && next_token(&cmd, val, sizeof(val))) {
            uint32_t v = 0u;
            if (!g7c_parse_u32(val, &v) || v == 0u || v > 65535u) ExitProcess(2u);
            port = (uint16_t)v;
        } else if (g7c_streq(tok, "--bytes") && next_token(&cmd, val, sizeof(val))) {
            uint32_t v = 0u;
            if (!g7c_parse_u32(val, &v) || v < 1024u || v > 262144u) ExitProcess(2u);
            bytes = v;
        } else if (g7c_streq(tok, "--host") && next_token(&cmd, val, sizeof(val))) {
            size_t len = g7c_strlen(val);
            if (len == 0u || len >= sizeof(qhost)) ExitProcess(2u);
            g7c_memcpy(qhost, val, len + 1u);
        } else {
            g7c_kv_str("ERROR", "INVALID_ARGUMENTS");
            ExitProcess(2u);
        }
    }

    g7c_emit_os_version();

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        g7c_kv_str("WSA_STARTUP", "FAIL");
        g7c_kv_str("OVERALL_STATUS", "FAIL");
        ExitProcess(1u);
    }

    HMODULE hIphlp = LoadLibraryA("iphlpapi.dll");
    adapter_check_t ac;
    int ok_adapt = stage_adapter_check(&ac);

    if (!custom_target && ac.has_gw) target_ip = ac.gw_host;
    if (!custom_dns && ac.has_dns)   dns_ip = ac.dns_host;

    int ok_arp  = stage_arp_check(hIphlp, target_ip);
    int ok_icmp = stage_icmp_check(hIphlp, target_ip);
    int ok_dns  = stage_dns_check(dns_ip, qhost);
    int ok_http = stage_http_health(target_ip, port);
    int ok_tcp  = stage_tcp_echo(target_ip, port, bytes);

    if (hIphlp) FreeLibrary(hIphlp);
    WSACleanup();

    int all_ok = (ok_adapt && ok_arp && ok_icmp && ok_dns && ok_http && ok_tcp);
    g7c_kv_str("OVERALL_STATUS", all_ok ? "PASS" : "FAIL");
    ExitProcess(all_ok ? 0u : 1u);
}
