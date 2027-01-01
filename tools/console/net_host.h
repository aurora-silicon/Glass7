/* SPDX-License-Identifier: MIT */
/*
 * Glass7 Host User-Space Ethernet L2/L3/L4 NAT & Gateway Engine (net_host)
 *
 * Self-contained C11 macOS/POSIX user-space virtual Ethernet switch and NAT
 * router for AuroraCsm's CSM_NET_HOST_OPS (PCnet / e1000). Requires zero root
 * privileges and zero vmnet entitlements.
 *
 * Virtual Subnet (QEMU/slirp-compatible RFC 1918 lab network):
 *   Network : 10.0.2.0/24  (netmask 255.255.255.0)
 *   Gateway : 10.0.2.2     (built-in local echo + HTTP/1.1 test endpoint :8080)
 *   DNS     : 10.0.2.3     (local synthetic names + optional host DNS proxy)
 *   Guest   : 10.0.2.15    (assigned via RFC 2131 DHCPv4 server)
 *
 * Safety & Isolation:
 *   - Opt-in host socket forwarding (`allow_host_sockets = 0` keeps 100%
 *     offline deterministic lab isolation).
 *   - Blocks guest NAT connections to host loopback (127.0.0.0/8),
 *     unspecified (0.0.0.0/8), link-local (169.254.0.0/16), multicast, and
 *     limited broadcast destinations.
 *   - Zero external dependencies beyond standard C11 + POSIX sockets.
 */
#ifndef GLASS7_NET_HOST_H
#define GLASS7_NET_HOST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define G7_NET_DEFAULT_SUBNET_IP   0x0A000200u /* 10.0.2.0 */
#define G7_NET_DEFAULT_NETMASK     0xFFFFFF00u /* 255.255.255.0 */
#define G7_NET_DEFAULT_GATEWAY_IP  0x0A000202u /* 10.0.2.2 */
#define G7_NET_DEFAULT_DNS_IP      0x0A000203u /* 10.0.2.3 */
#define G7_NET_DEFAULT_GUEST_IP    0x0A00020Fu /* 10.0.2.15 */
#define G7_NET_LOCAL_TEST_PORT     8080u

typedef struct g7_net_host g7_net_host_t;

typedef struct g7_net_host_config {
    uint32_t gateway_ip;         /* Host byte order; 0 -> 10.0.2.2 */
    uint32_t dns_ip;             /* Host byte order; 0 -> 10.0.2.3 */
    uint32_t guest_ip;           /* Host byte order; 0 -> 10.0.2.15 */
    uint32_t netmask;            /* Host byte order; 0 -> 255.255.255.0 */
    uint32_t upstream_dns_ip;    /* Optional host-order IPv4; 0 -> parse /etc/resolv.conf */
    uint16_t local_test_port;    /* Built-in 10.0.2.2 echo/HTTP port; 0 -> 8080 */
    uint8_t  gateway_mac[6];     /* All-zero -> 52:55:0A:00:02:02 */
    uint8_t  guest_mac[6];       /* All-zero -> 52:54:00:12:34:56 */
    int      allow_host_sockets; /* 0 = offline-only (local services only); 1 = POSIX NAT */
    int      link_up;            /* Initial link state: 0 = down, non-zero = up */
} g7_net_host_config_t;

typedef struct g7_net_host_stats {
    uint64_t tx_frames;
    uint64_t rx_frames;
    uint64_t tx_bytes;
    uint64_t rx_bytes;
    uint64_t dropped_malformed;
    uint64_t dropped_policy;
    uint64_t dropped_outq_full;
    uint64_t arp_replies;
    uint64_t dhcp_offers;
    uint64_t dhcp_acks;
    uint64_t icmp_replies;
    uint64_t dns_local_replies;
    uint64_t dns_upstream_queries;
    uint64_t udp_forwarded;
    uint64_t tcp_syns;
    uint64_t tcp_established;
    uint64_t tcp_resets;
    uint64_t tcp_retransmits;
    uint64_t tcp_local_echo_bytes;
    uint64_t tcp_local_http_requests;
    uint32_t active_tcp_flows;
    uint32_t active_udp_flows;
} g7_net_host_stats_t;

/* Populate config with safe default-offline lab values (10.0.2.0/24). */
void g7_net_host_default_config(g7_net_host_config_t *cfg);

/* Allocate and initialize a host NAT engine instance (NULL on error). */
g7_net_host_t *g7_net_host_create(const g7_net_host_config_t *cfg);

/* Close all active host sockets and release all memory. */
void g7_net_host_destroy(g7_net_host_t *nh);

/* Dynamically toggle simulated link carrier state. */
void g7_net_host_set_link(g7_net_host_t *nh, int link_up);

/* Advance timers, poll non-blocking host POSIX sockets, and flush TCP/UDP TX. */
void g7_net_host_poll(g7_net_host_t *nh);

/* Snapshot cumulative counters. */
void g7_net_host_get_stats(const g7_net_host_t *nh, g7_net_host_stats_t *out);

/*
 * Direct AuroraCsm CSM_NET_HOST_OPS callbacks:
 *   Ops.Net.Ctx       = nh;
 *   Ops.Net.NetTx     = g7_net_host_csm_tx;
 *   Ops.Net.NetRx     = g7_net_host_csm_rx;
 *   Ops.Net.NetLinkUp = g7_net_host_csm_link_up;
 *   Ops.Net.NetGetMac = g7_net_host_csm_get_mac;
 */
int      g7_net_host_csm_tx(void *ctx, const uint8_t *frame, uint32_t len);
uint32_t g7_net_host_csm_rx(void *ctx, uint8_t *out_frame, uint32_t max_len);
int      g7_net_host_csm_link_up(void *ctx);
void     g7_net_host_csm_get_mac(void *ctx, uint8_t out_mac[6]);

#ifdef __cplusplus
}
#endif

#endif /* GLASS7_NET_HOST_H */
