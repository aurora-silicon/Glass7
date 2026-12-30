/*
 * Read-only, privacy-safe IPv4 DHCP status inspector for Glass7 (NT 6.0-6.3 x64).
 *
 * Security & privacy invariants:
 * - Strictly read-only: never calls IpReleaseAddress / IpRenewAddress, never
 *   modifies registry, network configuration, or disk.
 * - Never retains or emits IPv4 addresses, subnet masks, gateways, DHCP server
 *   IPs, DNS server IPs, MAC addresses, adapter GUIDs, descriptions, or hostnames.
 * - Inspects Ethernet (6) and IEEE 802.11 (71) IPv4 adapters only, ignoring
 *   loopback (24) and NT 6.x virtual tunnel interfaces (ISATAP/Teredo/6to4).
 */
#ifndef GLASS7_WIFI_DHCP_STATUS_H
#define GLASS7_WIFI_DHCP_STATUS_H

enum g7_dhcp_verdict {
    G7_DHCP_UNAVAILABLE = 0,
    G7_DHCP_NO_ADAPTER,
    G7_DHCP_LINK_DOWN,
    G7_DHCP_NO_LEASE,
    G7_DHCP_APIPA,
    G7_DHCP_STATIC,
    G7_DHCP_LEASED
};

typedef struct {
    int api_ok;
    int verdict;
    int adapter_count;
    int link_up_count;
    int dhcp_enabled_count;
    int dhcp_leased_count;
    int apipa_count;
    int static_count;
    int gateway_count;
    int dns_count;
} G7DhcpSummary;

void dhcp_query_status(G7DhcpSummary *out);
const char *dhcp_verdict_code(int verdict);
void dhcp_format_gui_text(const G7DhcpSummary *s, char *buf, int cap);

#endif /* GLASS7_WIFI_DHCP_STATUS_H */
