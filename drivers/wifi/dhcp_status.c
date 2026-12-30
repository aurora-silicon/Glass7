/*
 * Read-only, privacy-safe IPv4 DHCP status inspector for Glass7 (NT 6.0-6.3 x64).
 * Uses inbox IPHLPAPI.dll exports present across Vista, Win7, and Win8.1 x64:
 *   GetAdaptersInfo, GetIfEntry, GetPerAdapterInfo.
 */
#ifndef G7_WIFI_HOST_TEST
#ifndef WINVER
#define WINVER 0x0600
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif
#include <windows.h>
#include <iphlpapi.h>
#include "dhcp_status.h"

#ifndef MIB_IF_TYPE_ETHERNET
#define MIB_IF_TYPE_ETHERNET 6u
#endif
#ifndef IF_TYPE_IEEE80211
#define IF_TYPE_IEEE80211 71u
#endif
#ifndef IF_OPER_STATUS_CONNECTED
#define IF_OPER_STATUS_CONNECTED 4u
#endif
#ifndef IF_OPER_STATUS_OPERATIONAL
#define IF_OPER_STATUS_OPERATIONAL 5u
#endif

#define DHCP_MAX_ALLOC_BYTES (256u * 1024u)
#define DHCP_MAX_RETRIES     3

enum ipv4_addr_scope {
    IPV4_SCOPE_NONE = 0,
    IPV4_SCOPE_LOOPBACK,
    IPV4_SCOPE_APIPA,
    IPV4_SCOPE_CONFIGURED
};

/* Kept in .bss to keep Ring-3 stack frames tiny (< 4 KiB, zero ___chkstk_ms). */
static MIB_IFROW g_if_row;

static void dhcp_secure_zero(void *ptr, unsigned int len) {
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len > 0u) {
        *p++ = 0u;
        --len;
    }
}

static void dhcp_str_copy(char *dst, int cap, const char *src) {
    int i = 0;
    if (!dst || cap <= 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    while (i < cap - 1 && src[i]) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

/*
 * Parse a dotted IPv4 string strictly into 4 octets in host byte order.
 * Returns 1 on valid dotted quad, 0 otherwise. Never retains or emits the IP.
 */
static int parse_ipv4_u32(const char *s, DWORD *out_ip) {
    DWORD ip = 0u;
    int part;

    if (!s || !out_ip) return 0;
    for (part = 0; part < 4; ++part) {
        unsigned int val = 0u;
        int digits = 0;
        while (*s >= '0' && *s <= '9') {
            val = val * 10u + (unsigned int)(*s - '0');
            if (val > 255u) return 0;
            ++digits;
            ++s;
        }
        if (digits == 0 || digits > 3) return 0;
        ip = (ip << 8) | (DWORD)val;
        if (part < 3) {
            if (*s != '.') return 0;
            ++s;
        }
    }
    if (*s != '\0') return 0;
    *out_ip = ip;
    return 1;
}

static int classify_ipv4_scope(DWORD ip) {
    unsigned int o1 = (unsigned int)((ip >> 24) & 0xFFu);
    unsigned int o2 = (unsigned int)((ip >> 16) & 0xFFu);

    if (ip == 0u || ip == 0xFFFFFFFFu) return IPV4_SCOPE_NONE;
    if (o1 == 0u || o1 >= 224u) return IPV4_SCOPE_NONE;
    if (o1 == 127u) return IPV4_SCOPE_LOOPBACK;
    if (o1 == 169u && o2 == 254u) return IPV4_SCOPE_APIPA;
    return IPV4_SCOPE_CONFIGURED;
}

static int ip_list_has_unicast(const IP_ADDR_STRING *head) {
    const IP_ADDR_STRING *cur = head;
    int guard = 0;
    while (cur && guard < 64) {
        DWORD ip = 0u;
        if (parse_ipv4_u32(cur->IpAddress.String, &ip)) {
            int sc = classify_ipv4_scope(ip);
            if (sc == IPV4_SCOPE_CONFIGURED || sc == IPV4_SCOPE_APIPA) {
                return 1;
            }
        }
        cur = cur->Next;
        ++guard;
    }
    return 0;
}

static int query_adapter_has_dns(ULONG if_index) {
    HANDLE heap = GetProcessHeap();
    ULONG sz = 0u;
    DWORD rc;
    int attempt;
    int has_dns = 0;

    if (!heap) return 0;

    rc = GetPerAdapterInfo(if_index, NULL, &sz);
    if (rc != ERROR_BUFFER_OVERFLOW || sz == 0u || sz > DHCP_MAX_ALLOC_BYTES) {
        return 0;
    }

    for (attempt = 0; attempt < DHCP_MAX_RETRIES; ++attempt) {
        PIP_PER_ADAPTER_INFO info;
        if (sz == 0u || sz > DHCP_MAX_ALLOC_BYTES) return 0;
        info = (PIP_PER_ADAPTER_INFO)HeapAlloc(heap, HEAP_ZERO_MEMORY, (SIZE_T)sz);
        if (!info) return 0;
        rc = GetPerAdapterInfo(if_index, info, &sz);
        if (rc == ERROR_SUCCESS) {
            has_dns = ip_list_has_unicast(&info->DnsServerList);
            dhcp_secure_zero(info, (unsigned int)sz);
            HeapFree(heap, 0u, info);
            return has_dns;
        }
        dhcp_secure_zero(info, (unsigned int)sz);
        HeapFree(heap, 0u, info);
        if (rc != ERROR_BUFFER_OVERFLOW) return 0;
    }
    return 0;
}

void dhcp_query_status(G7DhcpSummary *out) {
    HANDLE heap;
    ULONG sz = 0u;
    ULONG alloc_sz = 0u;
    PIP_ADAPTER_INFO buf = NULL;
    PIP_ADAPTER_INFO cur;
    DWORD rc;
    int attempt;
    int adapter_guard = 0;

    if (!out) return;
    dhcp_secure_zero(out, (unsigned int)sizeof(*out));
    out->verdict = G7_DHCP_UNAVAILABLE;

    heap = GetProcessHeap();
    if (!heap) return;

    rc = GetAdaptersInfo(NULL, &sz);
    if (rc == ERROR_NO_DATA) {
        out->api_ok = 1;
        out->verdict = G7_DHCP_NO_ADAPTER;
        return;
    }
    if (rc != ERROR_BUFFER_OVERFLOW || sz == 0u || sz > DHCP_MAX_ALLOC_BYTES) {
        return;
    }

    for (attempt = 0; attempt < DHCP_MAX_RETRIES; ++attempt) {
        if (sz == 0u || sz > DHCP_MAX_ALLOC_BYTES) return;
        alloc_sz = sz;
        buf = (PIP_ADAPTER_INFO)HeapAlloc(heap, HEAP_ZERO_MEMORY, (SIZE_T)alloc_sz);
        if (!buf) return;
        rc = GetAdaptersInfo(buf, &sz);
        if (rc == ERROR_SUCCESS) {
            break;
        }
        dhcp_secure_zero(buf, (unsigned int)alloc_sz);
        HeapFree(heap, 0u, buf);
        buf = NULL;
        if (rc == ERROR_NO_DATA) {
            out->api_ok = 1;
            out->verdict = G7_DHCP_NO_ADAPTER;
            return;
        }
        if (rc != ERROR_BUFFER_OVERFLOW) {
            return;
        }
    }

    if (!buf) return;

    out->api_ok = 1;

    for (cur = buf; cur != NULL && adapter_guard < 128; cur = cur->Next, ++adapter_guard) {
        const IP_ADDR_STRING *as;
        int best_scope = IPV4_SCOPE_NONE;
        int has_gw = 0;
        int has_dhcp_srv = 0;
        int has_lease_window = 0;
        int link_up = 0;
        int if_ok = 0;
        int ip_guard = 0;
        DWORD srv_ip = 0u;

        /* Inspect Ethernet and IEEE 802.11 adapters only; skip loopback & tunnels. */
        if (cur->Type != MIB_IF_TYPE_ETHERNET && cur->Type != IF_TYPE_IEEE80211) {
            continue;
        }

        ++out->adapter_count;
        if (cur->DhcpEnabled != 0u) {
            ++out->dhcp_enabled_count;
        }

        /* Classify IPv4 scope strictly in memory without storing any address. */
        for (as = &cur->IpAddressList; as != NULL && ip_guard < 64; as = as->Next, ++ip_guard) {
            DWORD ip = 0u;
            if (parse_ipv4_u32(as->IpAddress.String, &ip)) {
                int sc = classify_ipv4_scope(ip);
                if (sc == IPV4_SCOPE_CONFIGURED) {
                    best_scope = IPV4_SCOPE_CONFIGURED;
                } else if (sc == IPV4_SCOPE_APIPA && best_scope != IPV4_SCOPE_CONFIGURED) {
                    best_scope = IPV4_SCOPE_APIPA;
                }
            }
        }

        /* Query operational link status via MIB_IFROW. */
        dhcp_secure_zero(&g_if_row, (unsigned int)sizeof(g_if_row));
        g_if_row.dwIndex = cur->Index;
        if (GetIfEntry(&g_if_row) == NO_ERROR) {
            if_ok = 1;
            link_up = (g_if_row.dwAdminStatus == 1u &&
                       (g_if_row.dwOperStatus == IF_OPER_STATUS_OPERATIONAL ||
                        g_if_row.dwOperStatus == IF_OPER_STATUS_CONNECTED))
                          ? 1
                          : 0;
        }
        dhcp_secure_zero(&g_if_row, (unsigned int)sizeof(g_if_row));

        if (!if_ok) {
            link_up = (best_scope == IPV4_SCOPE_CONFIGURED || best_scope == IPV4_SCOPE_APIPA) ? 1 : 0;
        }

        if (!link_up) {
            continue;
        }

        ++out->link_up_count;

        has_gw = ip_list_has_unicast(&cur->GatewayList);
        if (has_gw) {
            ++out->gateway_count;
        }

        if (query_adapter_has_dns(cur->Index)) {
            ++out->dns_count;
        }

        if (parse_ipv4_u32(cur->DhcpServer.IpAddress.String, &srv_ip) &&
            classify_ipv4_scope(srv_ip) == IPV4_SCOPE_CONFIGURED) {
            has_dhcp_srv = 1;
        }
        if (cur->LeaseObtained > 0 && cur->LeaseExpires > cur->LeaseObtained) {
            has_lease_window = 1;
        }

        if (cur->DhcpEnabled != 0u) {
            if (best_scope == IPV4_SCOPE_APIPA) {
                ++out->apipa_count;
            } else if (best_scope == IPV4_SCOPE_CONFIGURED) {
                if (has_dhcp_srv || has_lease_window) {
                    ++out->dhcp_leased_count;
                } else {
                    /* Alternate/static fallback while DHCP enabled */
                    ++out->static_count;
                }
            }
        } else {
            if (best_scope == IPV4_SCOPE_CONFIGURED) {
                ++out->static_count;
            } else if (best_scope == IPV4_SCOPE_APIPA) {
                ++out->apipa_count;
            }
        }
    }

    /* Scrub all adapter/IP/MAC/GUID bytes before freeing. */
    dhcp_secure_zero(buf, (unsigned int)alloc_sz);
    HeapFree(heap, 0u, buf);

    if (out->adapter_count == 0) {
        out->verdict = G7_DHCP_NO_ADAPTER;
    } else if (out->dhcp_leased_count > 0) {
        out->verdict = G7_DHCP_LEASED;
    } else if (out->static_count > 0) {
        out->verdict = G7_DHCP_STATIC;
    } else if (out->apipa_count > 0) {
        out->verdict = G7_DHCP_APIPA;
    } else if (out->link_up_count == 0) {
        out->verdict = G7_DHCP_LINK_DOWN;
    } else {
        out->verdict = G7_DHCP_NO_LEASE;
    }
}

const char *dhcp_verdict_code(int verdict) {
    switch (verdict) {
    case G7_DHCP_LEASED:      return "LEASED";
    case G7_DHCP_STATIC:      return "STATIC";
    case G7_DHCP_APIPA:       return "APIPA";
    case G7_DHCP_NO_LEASE:    return "NO_LEASE";
    case G7_DHCP_LINK_DOWN:   return "LINK_DOWN";
    case G7_DHCP_NO_ADAPTER:  return "NO_ADAPTER";
    default:                  return "UNAVAILABLE";
    }
}

void dhcp_format_gui_text(const G7DhcpSummary *s, char *buf, int cap) {
    if (!buf || cap <= 0) return;
    if (!s || !s->api_ok) {
        dhcp_str_copy(buf, cap, "DHCP: Status unavailable");
        return;
    }
    switch (s->verdict) {
    case G7_DHCP_LEASED:
        if (s->gateway_count > 0 && s->dns_count > 0) {
            dhcp_str_copy(buf, cap, "DHCP: Active lease (gateway, DNS ready)");
        } else if (s->gateway_count > 0) {
            dhcp_str_copy(buf, cap, "DHCP: Active lease (gateway ready, no DNS)");
        } else {
            dhcp_str_copy(buf, cap, "DHCP: Active lease (no default gateway)");
        }
        break;
    case G7_DHCP_STATIC:
        if (s->gateway_count > 0) {
            dhcp_str_copy(buf, cap, "DHCP: Static IPv4 configured (gateway ready)");
        } else {
            dhcp_str_copy(buf, cap, "DHCP: Static IPv4 configured");
        }
        break;
    case G7_DHCP_APIPA:
        dhcp_str_copy(buf, cap, "DHCP: APIPA fallback (no DHCP lease)");
        break;
    case G7_DHCP_NO_LEASE:
        dhcp_str_copy(buf, cap, "DHCP: No IPv4 lease yet");
        break;
    case G7_DHCP_LINK_DOWN:
        dhcp_str_copy(buf, cap, "DHCP: Network adapter link down");
        break;
    case G7_DHCP_NO_ADAPTER:
        dhcp_str_copy(buf, cap, "DHCP: No Ethernet/Wi-Fi adapter detected");
        break;
    default:
        dhcp_str_copy(buf, cap, "DHCP: Status unavailable");
        break;
    }
}
