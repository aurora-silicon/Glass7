/* SPDX-License-Identifier: MIT */
/*
 * Glass7 Host User-Space Ethernet L2/L3/L4 NAT & Gateway Engine (net_host.c)
 *
 * Self-contained C11 POSIX implementation of:
 *   - Ethernet II framing with strict bounds/header validation
 *   - RFC 826 ARP responder (DAD-safe: never claims guest IP)
 *   - RFC 2131 DHCPv4 server (DISCOVER/OFFER/REQUEST/ACK/INFORM)
 *   - RFC 792 ICMPv4 Echo responder for gateway/DNS virtual IPs
 *   - RFC 1035 DNS responder (local deterministic .local records + opt-in
 *     non-blocking upstream UDP/53 forwarding parsed from /etc/resolv.conf)
 *   - Non-blocking POSIX UDP NAT proxy (32 flows)
 *   - Full RFC 793/1323 TCP NAT state machine (64 flows, 64 KiB circular
 *     buffers, MSS & Window Scale negotiation, Go-Back-N RTO retransmit,
 *     non-blocking host POSIX TCP sockets with loopback/link-local isolation)
 *   - Built-in deterministic offline TCP endpoint on 10.0.2.2:8080 supporting
 *     both raw streaming bidirectional echo AND HTTP/1.1 (/health, /bytes, /echo)
 */

#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "net_host.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------------- */
/* Constants & Wire Protocol Definitions                                     */
/* ------------------------------------------------------------------------- */

#define ETH_HDR_LEN         14u
#define ETH_MIN_FRAME       60u
#define ETH_MAX_FRAME       1514u
#define ETH_TYPE_IPV4       0x0800u
#define ETH_TYPE_ARP        0x0806u

#define IP_PROTO_ICMP       1u
#define IP_PROTO_TCP        6u
#define IP_PROTO_UDP        17u

#define TCP_FLAG_FIN        0x01u
#define TCP_FLAG_SYN        0x02u
#define TCP_FLAG_RST        0x04u
#define TCP_FLAG_PSH        0x08u
#define TCP_FLAG_ACK        0x10u

#define G7_NET_OUTQ_SLOTS   256u
#define G7_NET_MAX_UDP      32u
#define G7_NET_MAX_TCP      64u
#define G7_NET_TCP_BUF_SZ   65536u
#define G7_NET_TCP_BUF_MASK (G7_NET_TCP_BUF_SZ - 1u)
#define G7_NET_TCP_MSS      1460u
#define G7_NET_UDP_IDLE_MS  30000ULL
#define G7_NET_TCP_IDLE_MS  120000ULL
#define G7_NET_TCP_TW_MS    2000ULL
#define G7_NET_TCP_RTO_MIN  250ULL
#define G7_NET_TCP_RTO_MAX  4000ULL

static const uint8_t kDefaultGwMac[6]    = { 0x52u, 0x55u, 0x0Au, 0x00u, 0x02u, 0x02u };
static const uint8_t kDefaultGuestMac[6] = { 0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x56u };
static const uint8_t kBcastMac[6]        = { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu };
static const uint8_t kDhcpCookie[4]      = { 99u, 130u, 83u, 99u };

/* ------------------------------------------------------------------------- */
/* Internal State Structures                                                 */
/* ------------------------------------------------------------------------- */

typedef struct {
    int      in_use;
    int      fd;
    int      is_dns_proxy;
    uint32_t guest_ip;
    uint16_t guest_port;
    uint32_t remote_ip;   /* Virtual destination seen by guest (e.g. 10.0.2.3 for DNS) */
    uint16_t remote_port;
    uint32_t host_dst_ip; /* Actual host socket destination IP */
    uint16_t host_dst_port;
    uint64_t last_active_ms;
} udp_flow_t;

typedef enum {
    TCP_ST_FREE = 0,
    TCP_ST_SYN_CONNECTING,
    TCP_ST_SYN_RCVD,
    TCP_ST_ESTABLISHED,
    TCP_ST_CLOSE_WAIT,
    TCP_ST_FIN_WAIT_1,
    TCP_ST_FIN_WAIT_2,
    TCP_ST_LAST_ACK,
    TCP_ST_TIME_WAIT
} tcp_state_t;

typedef enum {
    LOCAL_NONE = 0,
    LOCAL_TEST_AUTO,
    LOCAL_TEST_ECHO,
    LOCAL_TEST_HTTP,
    LOCAL_DNS_TCP
} local_mode_t;

typedef struct {
    tcp_state_t  state;
    local_mode_t local_mode;
    int          fd;

    uint32_t     guest_ip;
    uint16_t     guest_port;
    uint32_t     remote_ip;
    uint16_t     remote_port;

    uint32_t     snd_una;
    uint32_t     snd_nxt;
    uint32_t     rcv_nxt;
    uint32_t     peer_wnd;
    uint16_t     peer_mss;
    uint8_t      peer_wscale;
    uint8_t      use_wscale;

    uint8_t      guest_fin;
    uint8_t      host_eof;
    uint8_t      host_shut_wr;
    uint8_t      fin_queued;
    uint8_t      fin_sent;
    uint8_t      fin_acked;
    uint8_t      zero_wnd_advertised;

    uint64_t     last_active_ms;
    uint64_t     rto_deadline_ms;
    uint64_t     rto_ms;
    uint32_t     retransmit_count;

    /* Local HTTP/1.1 test server state for 10.0.2.2:8080 */
    uint8_t      http_req_done;
    uint8_t      http_is_post_echo;
    uint32_t     http_body_rem;
    uint32_t     http_body_pos;

    /* 64 KiB host->guest (tx_buf) and guest->host (rx_buf) ring buffers */
    uint32_t     tx_head;
    uint32_t     tx_len;
    uint32_t     tx_sent;
    uint8_t      tx_buf[G7_NET_TCP_BUF_SZ];

    uint32_t     rx_head;
    uint32_t     rx_len;
    uint8_t      rx_buf[G7_NET_TCP_BUF_SZ];
} tcp_flow_t;

struct g7_net_host {
    g7_net_host_config_t cfg;
    uint8_t              gw_mac[6];
    uint8_t              guest_mac[6];
    int                  link_up;
    uint16_t             ip_id_seq;
    uint32_t             isn_counter;
    uint32_t             upstream_dns_ip;

    /* Outbound Ethernet frame ring (host -> guest NetRx) */
    uint8_t              out_q[G7_NET_OUTQ_SLOTS][ETH_MAX_FRAME];
    uint16_t             out_len[G7_NET_OUTQ_SLOTS];
    uint32_t             out_head;
    uint32_t             out_tail;
    uint32_t             out_count;

    udp_flow_t           udp_flows[G7_NET_MAX_UDP];
    tcp_flow_t           tcp_flows[G7_NET_MAX_TCP];
    g7_net_host_stats_t  stats;
};

/* ------------------------------------------------------------------------- */
/* Portable Byte-Order, Time & Checksum Helpers                              */
/* ------------------------------------------------------------------------- */

static uint16_t rd_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static void wr_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static uint64_t now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0ULL;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int mac_is_valid_unicast(const uint8_t mac[6]) {
    uint8_t acc = 0u;
    if ((mac[0] & 0x01u) != 0u) {
        return 0;
    }
    for (size_t i = 0; i < 6; ++i) {
        acc |= mac[i];
    }
    return acc != 0u;
}

static uint32_t csum_add(const uint8_t *buf, size_t len, uint32_t sum) {
    size_t i = 0;
    while (i + 1u < len) {
        sum += ((uint32_t)buf[i] << 8) | (uint32_t)buf[i + 1u];
        i += 2u;
    }
    if (i < len) {
        sum += (uint32_t)buf[i] << 8;
    }
    return sum;
}

static uint16_t csum_fold(uint32_t sum) {
    while ((sum >> 16) != 0u) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return (uint16_t)(~sum & 0xFFFFu);
}

static uint16_t csum_buf(const uint8_t *buf, size_t len) {
    return csum_fold(csum_add(buf, len, 0u));
}

static uint16_t csum_l4(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                        const uint8_t *seg, size_t len) {
    uint32_t sum = 0u;
    sum += (src_ip >> 16) & 0xFFFFu;
    sum += src_ip & 0xFFFFu;
    sum += (dst_ip >> 16) & 0xFFFFu;
    sum += dst_ip & 0xFFFFu;
    sum += (uint32_t)proto;
    sum += (uint32_t)len;
    sum = csum_add(seg, len, sum);
    return csum_fold(sum);
}

static int ip_is_forbidden_nat_dst(uint32_t ip) {
    uint32_t a = (ip >> 24) & 0xFFu;
    uint32_t b = (ip >> 16) & 0xFFu;
    if (a == 0u) return 1;                    /* 0.0.0.0/8 */
    if (a == 127u) return 1;                  /* 127.0.0.0/8 host loopback */
    if (a == 169u && b == 254u) return 1;     /* 169.254.0.0/16 link-local */
    if (a >= 224u) return 1;                  /* multicast & broadcast/reserved */
    return 0;
}

static int set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void set_nosigpipe(int fd) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void)fd;
#endif
}

static uint32_t parse_resolv_conf_dns(void) {
    FILE *f = fopen("/etc/resolv.conf", "r");
    if (!f) {
        return 0u;
    }
    char line[256];
    uint32_t found = 0u;
    while (fgets(line, (int)sizeof(line), f) != NULL) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "nameserver", 10) != 0) continue;
        p += 10;
        if (*p != ' ' && *p != '\t') continue;
        while (*p == ' ' || *p == '\t') p++;
        char *end = p;
        while ((*end >= '0' && *end <= '9') || *end == '.') end++;
        *end = '\0';
        struct in_addr ina;
        if (inet_pton(AF_INET, p, &ina) == 1) {
            uint32_t ip = ntohl(ina.s_addr);
            if (ip != 0u && ((ip >> 24) & 0xFFu) != 127u) {
                found = ip;
                break;
            }
        }
    }
    fclose(f);
    return found;
}

/* ------------------------------------------------------------------------- */
/* Outbound Ethernet Frame Queue (Host -> Guest)                             */
/* ------------------------------------------------------------------------- */

static int outq_push(g7_net_host_t *nh, const uint8_t *frame, uint32_t len) {
    if (!nh || !frame || len < ETH_HDR_LEN || len > ETH_MAX_FRAME) {
        return 0;
    }
    if (nh->out_count >= G7_NET_OUTQ_SLOTS) {
        nh->stats.dropped_outq_full++;
        return 0;
    }
    uint8_t *dst = nh->out_q[nh->out_tail];
    memcpy(dst, frame, len);
    if (len < ETH_MIN_FRAME) {
        memset(dst + len, 0, ETH_MIN_FRAME - len);
        len = ETH_MIN_FRAME;
    }
    nh->out_len[nh->out_tail] = (uint16_t)len;
    nh->out_tail = (nh->out_tail + 1u) % G7_NET_OUTQ_SLOTS;
    nh->out_count++;
    return 1;
}

static int send_ipv4(g7_net_host_t *nh, const uint8_t dst_mac[6],
                     uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                     const uint8_t *payload, uint32_t payload_len) {
    uint8_t frame[ETH_MAX_FRAME];
    uint32_t ip_len = 20u + payload_len;
    uint32_t total = ETH_HDR_LEN + ip_len;
    if (total > ETH_MAX_FRAME) {
        return 0;
    }
    memcpy(frame + 0, dst_mac, 6);
    memcpy(frame + 6, nh->gw_mac, 6);
    wr_be16(frame + 12, ETH_TYPE_IPV4);

    uint8_t *ip = frame + ETH_HDR_LEN;
    memset(ip, 0, 20);
    ip[0] = 0x45u;
    ip[1] = 0x00u;
    wr_be16(ip + 2, (uint16_t)ip_len);
    wr_be16(ip + 4, ++nh->ip_id_seq);
    wr_be16(ip + 6, 0x4000u); /* DF */
    ip[8] = 64u;
    ip[9] = proto;
    wr_be32(ip + 12, src_ip);
    wr_be32(ip + 16, dst_ip);
    wr_be16(ip + 10, csum_buf(ip, 20));

    if (payload_len > 0u) {
        memcpy(ip + 20, payload, payload_len);
    }
    return outq_push(nh, frame, total);
}

static int send_udp(g7_net_host_t *nh, const uint8_t dst_mac[6],
                    uint32_t src_ip, uint32_t dst_ip,
                    uint16_t src_port, uint16_t dst_port,
                    const uint8_t *data, uint32_t data_len) {
    uint8_t seg[ETH_MAX_FRAME - ETH_HDR_LEN - 20u];
    uint32_t udp_len = 8u + data_len;
    if (udp_len > sizeof(seg)) {
        return 0;
    }
    wr_be16(seg + 0, src_port);
    wr_be16(seg + 2, dst_port);
    wr_be16(seg + 4, (uint16_t)udp_len);
    wr_be16(seg + 6, 0u);
    if (data_len > 0u) {
        memcpy(seg + 8, data, data_len);
    }
    uint16_t csum = csum_l4(src_ip, dst_ip, IP_PROTO_UDP, seg, udp_len);
    wr_be16(seg + 6, (csum == 0u) ? 0xFFFFu : csum);
    return send_ipv4(nh, dst_mac, src_ip, dst_ip, IP_PROTO_UDP, seg, udp_len);
}

/* ------------------------------------------------------------------------- */
/* ARP Responder (RFC 826 + RFC 5227 DAD Safe)                               */
/* ------------------------------------------------------------------------- */

static void handle_arp(g7_net_host_t *nh, const uint8_t *frame, uint32_t len) {
    if (len < ETH_HDR_LEN + 28u) {
        nh->stats.dropped_malformed++;
        return;
    }
    const uint8_t *arp = frame + ETH_HDR_LEN;
    uint16_t htype = rd_be16(arp + 0);
    uint16_t ptype = rd_be16(arp + 2);
    uint8_t  hlen  = arp[4];
    uint8_t  plen  = arp[5];
    uint16_t oper  = rd_be16(arp + 6);
    if (htype != 1u || ptype != ETH_TYPE_IPV4 || hlen != 6u || plen != 4u) {
        nh->stats.dropped_malformed++;
        return;
    }

    const uint8_t *sha = arp + 8;
    uint32_t spa = rd_be32(arp + 14);
    uint32_t tpa = rd_be32(arp + 24);

    if (spa == nh->cfg.guest_ip && mac_is_valid_unicast(sha)) {
        memcpy(nh->guest_mac, sha, 6);
    }

    if (oper != 1u) {
        return;
    }

    /* Never respond to DAD probes targeting the guest IP itself. */
    if (tpa == nh->cfg.guest_ip) {
        return;
    }

    if (tpa == nh->cfg.gateway_ip || tpa == nh->cfg.dns_ip) {
        uint8_t rep[ETH_MIN_FRAME];
        memset(rep, 0, sizeof(rep));
        memcpy(rep + 0, sha, 6);
        memcpy(rep + 6, nh->gw_mac, 6);
        wr_be16(rep + 12, ETH_TYPE_ARP);

        uint8_t *r = rep + ETH_HDR_LEN;
        wr_be16(r + 0, 1u);
        wr_be16(r + 2, ETH_TYPE_IPV4);
        r[4] = 6u;
        r[5] = 4u;
        wr_be16(r + 6, 2u); /* REPLY */
        memcpy(r + 8, nh->gw_mac, 6);
        wr_be32(r + 14, tpa);
        memcpy(r + 18, sha, 6);
        wr_be32(r + 24, spa);

        if (outq_push(nh, rep, sizeof(rep))) {
            nh->stats.arp_replies++;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* DHCPv4 Server (RFC 2131: DISCOVER / OFFER / REQUEST / ACK / INFORM)       */
/* ------------------------------------------------------------------------- */

static void handle_dhcp(g7_net_host_t *nh, const uint8_t *src_mac,
                        const uint8_t *payload, uint32_t len) {
    if (len < 240u) {
        nh->stats.dropped_malformed++;
        return;
    }
    if (payload[0] != 1u || payload[1] != 1u || payload[2] != 6u) {
        nh->stats.dropped_malformed++;
        return;
    }
    if (memcmp(payload + 236, kDhcpCookie, 4) != 0) {
        nh->stats.dropped_malformed++;
        return;
    }

    uint32_t xid    = rd_be32(payload + 4);
    uint16_t flags  = rd_be16(payload + 10);
    uint32_t ciaddr = rd_be32(payload + 12);
    const uint8_t *chaddr = payload + 28;

    if (mac_is_valid_unicast(chaddr)) {
        memcpy(nh->guest_mac, chaddr, 6);
    }

    uint8_t msg_type = 0u;
    uint32_t off = 240u;
    while (off < len) {
        uint8_t opt = payload[off++];
        if (opt == 0u) continue;
        if (opt == 255u) break;
        if (off >= len) break;
        uint8_t olen = payload[off++];
        if (olen > len - off) break;
        if (opt == 53u && olen == 1u) {
            msg_type = payload[off];
        }
        off += olen;
    }

    uint8_t reply_type = 0u;
    int is_inform = 0;
    if (msg_type == 1u) {
        reply_type = 2u; /* DHCPOFFER */
    } else if (msg_type == 3u) {
        reply_type = 5u; /* DHCPACK */
    } else if (msg_type == 8u) {
        reply_type = 5u; /* DHCPACK for INFORM */
        is_inform = 1;
    } else {
        return;
    }

    uint8_t resp[312];
    memset(resp, 0, sizeof(resp));
    resp[0] = 2u; /* BOOTREPLY */
    resp[1] = 1u; /* Ethernet */
    resp[2] = 6u;
    wr_be32(resp + 4, xid);
    wr_be16(resp + 10, flags);
    wr_be32(resp + 12, is_inform ? ciaddr : 0u);
    wr_be32(resp + 16, is_inform ? 0u : nh->cfg.guest_ip);
    wr_be32(resp + 20, nh->cfg.gateway_ip);
    memcpy(resp + 28, chaddr, 6);
    memcpy(resp + 236, kDhcpCookie, 4);

    uint32_t p = 240u;
    /* Option 53: DHCP Message Type */
    resp[p++] = 53u; resp[p++] = 1u; resp[p++] = reply_type;
    /* Option 54: Server Identifier */
    resp[p++] = 54u; resp[p++] = 4u; wr_be32(resp + p, nh->cfg.gateway_ip); p += 4u;
    if (!is_inform) {
        /* Option 51: Lease Time (86400s) */
        resp[p++] = 51u; resp[p++] = 4u; wr_be32(resp + p, 86400u); p += 4u;
    }
    /* Option 1: Subnet Mask */
    resp[p++] = 1u; resp[p++] = 4u; wr_be32(resp + p, nh->cfg.netmask); p += 4u;
    /* Option 3: Router */
    resp[p++] = 3u; resp[p++] = 4u; wr_be32(resp + p, nh->cfg.gateway_ip); p += 4u;
    /* Option 6: DNS Server */
    resp[p++] = 6u; resp[p++] = 4u; wr_be32(resp + p, nh->cfg.dns_ip); p += 4u;
    /* Option 26: Interface MTU (1500) */
    resp[p++] = 26u; resp[p++] = 2u; wr_be16(resp + p, 1500u); p += 2u;
    /* Option 255: End */
    resp[p++] = 255u;

    /* Minimum standard DHCP frame size (300B BOOTP body) */
    uint32_t out_len = (p < 300u) ? 300u : p;

    const uint8_t *dst_mac = kBcastMac;
    uint32_t dst_ip = 0xFFFFFFFFu;
    if (is_inform && ciaddr != 0u) {
        dst_mac = src_mac;
        dst_ip = ciaddr;
    } else if ((flags & 0x8000u) == 0u) {
        dst_mac = chaddr;
        dst_ip = (ciaddr != 0u) ? ciaddr : nh->cfg.guest_ip;
    }

    if (send_udp(nh, dst_mac, nh->cfg.gateway_ip, dst_ip, 67u, 68u, resp, out_len)) {
        if (reply_type == 2u) {
            nh->stats.dhcp_offers++;
        } else {
            nh->stats.dhcp_acks++;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* ICMPv4 Echo Responder (RFC 792)                                           */
/* ------------------------------------------------------------------------- */

static void handle_icmp(g7_net_host_t *nh, const uint8_t *src_mac,
                        uint32_t src_ip, uint32_t dst_ip,
                        const uint8_t *icmp, uint32_t len) {
    if (len < 8u || len > ETH_MAX_FRAME - ETH_HDR_LEN - 20u) {
        nh->stats.dropped_malformed++;
        return;
    }
    if (csum_buf(icmp, len) != 0u) {
        nh->stats.dropped_malformed++;
        return;
    }
    /* Echo Request (type 8, code 0) targeting gateway or virtual DNS */
    if (icmp[0] == 8u && icmp[1] == 0u &&
        (dst_ip == nh->cfg.gateway_ip || dst_ip == nh->cfg.dns_ip)) {
        uint8_t rep[ETH_MAX_FRAME - ETH_HDR_LEN - 20u];
        memcpy(rep, icmp, len);
        rep[0] = 0u; /* Echo Reply */
        rep[1] = 0u;
        rep[2] = 0u;
        rep[3] = 0u;
        wr_be16(rep + 2, csum_buf(rep, len));
        if (send_ipv4(nh, src_mac, dst_ip, src_ip, IP_PROTO_ICMP, rep, len)) {
            nh->stats.icmp_replies++;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* DNS Local Resolver (RFC 1035) + Non-Blocking Upstream UDP Proxy           */
/* ------------------------------------------------------------------------- */

static char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

/* Returns >0 response length if handled locally, 0 if should forward upstream, -1 malformed. */
static int build_local_dns_reply(g7_net_host_t *nh, const uint8_t *req, uint32_t req_len,
                                 uint8_t *out, uint32_t out_cap, int force_nxdomain) {
    if (req_len < 12u || out_cap < 512u) {
        return -1;
    }
    uint16_t flags   = rd_be16(req + 2);
    uint16_t qdcount = rd_be16(req + 4);
    if ((flags & 0x8000u) != 0u || qdcount != 1u) {
        return -1;
    }

    char qname[256];
    uint32_t qpos = 0u;
    uint32_t off = 12u;
    while (off < req_len) {
        uint8_t lab = req[off++];
        if (lab == 0u) break;
        if ((lab & 0xC0u) != 0u || lab > 63u || lab > req_len - off) {
            return -1;
        }
        if (qpos > 0u) {
            if (qpos + 1u >= sizeof(qname)) return -1;
            qname[qpos++] = '.';
        }
        if (qpos + lab >= sizeof(qname)) return -1;
        for (uint8_t i = 0u; i < lab; ++i) {
            qname[qpos++] = ascii_lower((char)req[off++]);
        }
    }
    qname[qpos] = '\0';
    if (off + 4u > req_len) {
        return -1;
    }
    uint32_t q_end = off + 4u;
    uint16_t qtype  = rd_be16(req + off);
    uint16_t qclass = rd_be16(req + off + 2u);

    uint32_t resolved_ip = 0u;
    int matched = 0;
    if (strcmp(qname, "gateway.local") == 0 ||
        strcmp(qname, "glass7.local") == 0 ||
        strcmp(qname, "echo.local") == 0 ||
        strcmp(qname, "test.glass7.local") == 0) {
        resolved_ip = nh->cfg.gateway_ip;
        matched = 1;
    } else if (strcmp(qname, "dns.local") == 0) {
        resolved_ip = nh->cfg.dns_ip;
        matched = 1;
    } else if (strcmp(qname, "guest.local") == 0) {
        resolved_ip = nh->cfg.guest_ip;
        matched = 1;
    }

    if (!matched && !force_nxdomain) {
        return 0; /* Forward to upstream DNS */
    }

    if (q_end + 16u > out_cap) {
        return -1;
    }
    memcpy(out, req, q_end);
    /* QR=1, AA=1 (if local), RD=preserved, RA=1 */
    uint16_t rflags = (uint16_t)(0x8080u | (flags & 0x0100u));
    if (matched) {
        rflags |= 0x0400u; /* AA */
    } else {
        rflags |= 0x0003u; /* NXDOMAIN */
    }
    wr_be16(out + 2, rflags);
    wr_be16(out + 4, 1u); /* QDCOUNT */
    wr_be16(out + 8, 0u); /* NSCOUNT */
    wr_be16(out + 10, 0u); /* ARCOUNT */

    uint32_t pos = q_end;
    if (matched && qtype == 1u && qclass == 1u) {
        wr_be16(out + 6, 1u); /* ANCOUNT = 1 */
        out[pos++] = 0xC0u;
        out[pos++] = 0x0Cu; /* Pointer to QNAME at offset 12 */
        wr_be16(out + pos, 1u); pos += 2u;  /* TYPE A */
        wr_be16(out + pos, 1u); pos += 2u;  /* CLASS IN */
        wr_be32(out + pos, 60u); pos += 4u; /* TTL 60s */
        wr_be16(out + pos, 4u); pos += 2u;  /* RDLENGTH */
        wr_be32(out + pos, resolved_ip); pos += 4u;
    } else {
        wr_be16(out + 6, 0u); /* ANCOUNT = 0 (NODATA for AAAA, or NXDOMAIN) */
    }

    nh->stats.dns_local_replies++;
    return (int)pos;
}

/* ------------------------------------------------------------------------- */
/* Non-Blocking POSIX UDP NAT Proxy                                          */
/* ------------------------------------------------------------------------- */

static void udp_flow_close(udp_flow_t *u) {
    if (u->in_use) {
        if (u->fd >= 0) {
            close(u->fd);
            u->fd = -1;
        }
        u->in_use = 0;
    }
}

static udp_flow_t *udp_flow_get_or_alloc(g7_net_host_t *nh,
                                         uint32_t guest_ip, uint16_t guest_port,
                                         uint32_t remote_ip, uint16_t remote_port,
                                         uint32_t host_dst_ip, uint16_t host_dst_port,
                                         int is_dns_proxy, uint64_t now) {
    udp_flow_t *free_slot = NULL;
    udp_flow_t *oldest = NULL;

    for (uint32_t i = 0; i < G7_NET_MAX_UDP; ++i) {
        udp_flow_t *u = &nh->udp_flows[i];
        if (u->in_use) {
            if (u->guest_ip == guest_ip && u->guest_port == guest_port &&
                u->remote_ip == remote_ip && u->remote_port == remote_port) {
                u->last_active_ms = now;
                return u;
            }
            if (!oldest || u->last_active_ms < oldest->last_active_ms) {
                oldest = u;
            }
        } else if (!free_slot) {
            free_slot = u;
        }
    }

    udp_flow_t *slot = free_slot ? free_slot : oldest;
    if (!slot) return NULL;
    if (slot->in_use) {
        udp_flow_close(slot);
    }

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return NULL;
    }
    if (set_nonblock(fd) != 0) {
        close(fd);
        return NULL;
    }
    set_nosigpipe(fd);

    memset(slot, 0, sizeof(*slot));
    slot->in_use         = 1;
    slot->fd             = fd;
    slot->is_dns_proxy   = is_dns_proxy;
    slot->guest_ip       = guest_ip;
    slot->guest_port     = guest_port;
    slot->remote_ip      = remote_ip;
    slot->remote_port    = remote_port;
    slot->host_dst_ip    = host_dst_ip;
    slot->host_dst_port  = host_dst_port;
    slot->last_active_ms = now;
    return slot;
}

static void handle_udp(g7_net_host_t *nh, const uint8_t *src_mac,
                       uint32_t src_ip, uint32_t dst_ip,
                       const uint8_t *udp, uint32_t ip_payload_len) {
    if (ip_payload_len < 8u) {
        nh->stats.dropped_malformed++;
        return;
    }
    uint16_t src_port = rd_be16(udp + 0);
    uint16_t dst_port = rd_be16(udp + 2);
    uint16_t udp_len  = rd_be16(udp + 4);
    uint16_t udp_csum = rd_be16(udp + 6);

    if (udp_len < 8u || udp_len > ip_payload_len) {
        nh->stats.dropped_malformed++;
        return;
    }
    if (udp_csum != 0u && csum_l4(src_ip, dst_ip, IP_PROTO_UDP, udp, udp_len) != 0u) {
        nh->stats.dropped_malformed++;
        return;
    }

    const uint8_t *data = udp + 8;
    uint32_t data_len = (uint32_t)(udp_len - 8u);

    /* DHCPv4 server */
    if (src_port == 68u && dst_port == 67u) {
        handle_dhcp(nh, src_mac, data, data_len);
        return;
    }

    /* DNS server at virtual DNS IP (10.0.2.3:53) */
    if (dst_ip == nh->cfg.dns_ip && dst_port == 53u) {
        uint8_t dns_resp[512];
        int force_nx = (!nh->cfg.allow_host_sockets || nh->upstream_dns_ip == 0u);
        int rlen = build_local_dns_reply(nh, data, data_len, dns_resp,
                                         (uint32_t)sizeof(dns_resp), force_nx);
        if (rlen > 0) {
            (void)send_udp(nh, src_mac, nh->cfg.dns_ip, src_ip, 53u, src_port,
                           dns_resp, (uint32_t)rlen);
            return;
        }
        if (rlen < 0) {
            nh->stats.dropped_malformed++;
            return;
        }
        /* Forward to upstream host DNS via non-blocking POSIX UDP socket */
        uint64_t now = now_ms();
        udp_flow_t *u = udp_flow_get_or_alloc(nh, src_ip, src_port,
                                              nh->cfg.dns_ip, 53u,
                                              nh->upstream_dns_ip, 53u, 1, now);
        if (u) {
            struct sockaddr_in sa;
            memset(&sa, 0, sizeof(sa));
            sa.sin_family = AF_INET;
            sa.sin_port = htons(53u);
            sa.sin_addr.s_addr = htonl(nh->upstream_dns_ip);
            if (sendto(u->fd, data, data_len, 0, (struct sockaddr *)&sa, sizeof(sa)) >= 0) {
                nh->stats.dns_upstream_queries++;
            }
        }
        return;
    }

    /* General UDP NAT forwarding (strictly opt-in & isolated) */
    if (!nh->cfg.allow_host_sockets) {
        nh->stats.dropped_policy++;
        return;
    }
    if (dst_ip == nh->cfg.gateway_ip || dst_ip == nh->cfg.dns_ip ||
        ip_is_forbidden_nat_dst(dst_ip) || src_port == 0u || dst_port == 0u) {
        nh->stats.dropped_policy++;
        return;
    }

    uint64_t now = now_ms();
    udp_flow_t *u = udp_flow_get_or_alloc(nh, src_ip, src_port,
                                          dst_ip, dst_port,
                                          dst_ip, dst_port, 0, now);
    if (!u) {
        return;
    }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(dst_port);
    sa.sin_addr.s_addr = htonl(dst_ip);
    if (sendto(u->fd, data, data_len, 0, (struct sockaddr *)&sa, sizeof(sa)) >= 0) {
        nh->stats.udp_forwarded++;
    }
}

/* ------------------------------------------------------------------------- */
/* TCP Ring Buffer & Segment Emission Helpers                                */
/* ------------------------------------------------------------------------- */

static uint32_t ring_write(uint8_t *buf, uint32_t head, uint32_t *len,
                           const uint8_t *src, uint32_t n) {
    uint32_t space = G7_NET_TCP_BUF_SZ - *len;
    if (n > space) n = space;
    uint32_t tail = (head + *len) & G7_NET_TCP_BUF_MASK;
    uint32_t first = G7_NET_TCP_BUF_SZ - tail;
    if (first > n) first = n;
    if (first > 0u) memcpy(buf + tail, src, first);
    if (n > first) memcpy(buf, src + first, n - first);
    *len += n;
    return n;
}

static void ring_peek(const uint8_t *buf, uint32_t head, uint32_t offset,
                      uint8_t *dst, uint32_t n) {
    uint32_t pos = (head + offset) & G7_NET_TCP_BUF_MASK;
    uint32_t first = G7_NET_TCP_BUF_SZ - pos;
    if (first > n) first = n;
    if (first > 0u) memcpy(dst, buf + pos, first);
    if (n > first) memcpy(dst + first, buf, n - first);
}

static uint32_t ring_consume(uint32_t *head, uint32_t *len, uint32_t n) {
    if (n > *len) n = *len;
    *head = (*head + n) & G7_NET_TCP_BUF_MASK;
    *len -= n;
    return n;
}

static uint16_t tcp_advertised_wnd(const tcp_flow_t *f) {
    uint32_t space = G7_NET_TCP_BUF_SZ - f->rx_len;
    if (space > 65535u) space = 65535u;
    return (uint16_t)space;
}

static int tcp_send_raw(g7_net_host_t *nh,
                        uint32_t src_ip, uint32_t dst_ip,
                        uint16_t src_port, uint16_t dst_port,
                        uint32_t seq, uint32_t ack, uint8_t flags,
                        uint16_t wnd, const uint8_t *opts, uint32_t opts_len,
                        const uint8_t *data, uint32_t data_len) {
    uint8_t seg[ETH_MAX_FRAME - ETH_HDR_LEN - 20u];
    uint32_t hdr_len = 20u + opts_len;
    uint32_t seg_len = hdr_len + data_len;
    if ((opts_len & 3u) != 0u || hdr_len > 60u || seg_len > sizeof(seg)) {
        return 0;
    }

    memset(seg, 0, hdr_len);
    wr_be16(seg + 0, src_port);
    wr_be16(seg + 2, dst_port);
    wr_be32(seg + 4, seq);
    wr_be32(seg + 8, ack);
    seg[12] = (uint8_t)((hdr_len / 4u) << 4);
    seg[13] = flags;
    wr_be16(seg + 14, wnd);
    if (opts_len > 0u) {
        memcpy(seg + 20, opts, opts_len);
    }
    if (data_len > 0u) {
        memcpy(seg + hdr_len, data, data_len);
    }
    wr_be16(seg + 16, csum_l4(src_ip, dst_ip, IP_PROTO_TCP, seg, seg_len));
    return send_ipv4(nh, nh->guest_mac, src_ip, dst_ip, IP_PROTO_TCP, seg, seg_len);
}

static int tcp_send_synack(g7_net_host_t *nh, tcp_flow_t *f) {
    uint8_t opts[8];
    uint32_t olen = 4u;
    /* Option 2: MSS = 1460 */
    opts[0] = 2u; opts[1] = 4u; wr_be16(opts + 2, G7_NET_TCP_MSS);
    if (f->use_wscale) {
        /* NOP + Option 3: Window Scale = 0 (we advertise <= 65535 unshifted) */
        opts[4] = 1u; opts[5] = 3u; opts[6] = 3u; opts[7] = 0u;
        olen = 8u;
    }
    return tcp_send_raw(nh, f->remote_ip, f->guest_ip, f->remote_port, f->guest_port,
                        f->snd_una, f->rcv_nxt, (uint8_t)(TCP_FLAG_SYN | TCP_FLAG_ACK),
                        tcp_advertised_wnd(f), opts, olen, NULL, 0u);
}

static void tcp_send_ack(g7_net_host_t *nh, tcp_flow_t *f) {
    uint16_t wnd = tcp_advertised_wnd(f);
    f->zero_wnd_advertised = (wnd == 0u) ? 1u : 0u;
    (void)tcp_send_raw(nh, f->remote_ip, f->guest_ip, f->remote_port, f->guest_port,
                       f->snd_nxt, f->rcv_nxt, TCP_FLAG_ACK, wnd, NULL, 0u, NULL, 0u);
}

static void tcp_flow_free(tcp_flow_t *f) {
    if (f->fd >= 0) {
        close(f->fd);
        f->fd = -1;
    }
    f->state = TCP_ST_FREE;
    f->local_mode = LOCAL_NONE;
}

static void tcp_send_rst_for_flow(g7_net_host_t *nh, tcp_flow_t *f) {
    (void)tcp_send_raw(nh, f->remote_ip, f->guest_ip, f->remote_port, f->guest_port,
                       f->snd_nxt, f->rcv_nxt, (uint8_t)(TCP_FLAG_RST | TCP_FLAG_ACK),
                       0u, NULL, 0u, NULL, 0u);
    nh->stats.tcp_resets++;
    tcp_flow_free(f);
}

/* ------------------------------------------------------------------------- */
/* Built-in Local Deterministic Test Endpoint (10.0.2.2:8080 & 10.0.2.3:53)  */
/* ------------------------------------------------------------------------- */

static uint8_t deterministic_byte(uint32_t idx) {
    return (uint8_t)((idx * 131u + 17u) & 0xFFu);
}

static void tcp_pump_local_http(g7_net_host_t *nh, tcp_flow_t *f) {
    if (!f->http_req_done) {
        if (f->rx_len == 0u) return;
        uint32_t scan_len = (f->rx_len < 4096u) ? f->rx_len : 4096u;
        uint8_t req[4097];
        ring_peek(f->rx_buf, f->rx_head, 0u, req, scan_len);
        req[scan_len] = '\0';

        const char *hdr_end = strstr((const char *)req, "\r\n\r\n");
        if (!hdr_end) {
            if (scan_len >= 4096u || f->guest_fin) {
                /* Not a valid HTTP request -> fall back to raw echo */
                f->local_mode = LOCAL_TEST_ECHO;
            }
            return;
        }
        uint32_t hdr_bytes = (uint32_t)((const uint8_t *)hdr_end - req) + 4u;
        ring_consume(&f->rx_head, &f->rx_len, hdr_bytes);
        f->http_req_done = 1u;
        nh->stats.tcp_local_http_requests++;

        char resp_hdr[256];
        if (strncmp((const char *)req, "GET /health", 11) == 0) {
            const char *body = "OK\n";
            int n = snprintf(resp_hdr, sizeof(resp_hdr),
                             "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                             "Content-Length: 3\r\nConnection: close\r\n\r\n%s", body);
            if (n > 0) {
                (void)ring_write(f->tx_buf, f->tx_head, &f->tx_len,
                                 (const uint8_t *)resp_hdr, (uint32_t)n);
            }
            f->fin_queued = 1u;
            return;
        }
        if (strncmp((const char *)req, "GET /bytes", 10) == 0) {
            uint32_t want = 4096u;
            const char *q = strstr((const char *)req, "?n=");
            if (q && q < hdr_end) {
                unsigned long v = strtoul(q + 3, NULL, 10);
                if (v > 262144UL) v = 262144UL;
                want = (uint32_t)v;
            }
            int n = snprintf(resp_hdr, sizeof(resp_hdr),
                             "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                             "Content-Length: %u\r\nConnection: close\r\n\r\n", want);
            if (n > 0) {
                (void)ring_write(f->tx_buf, f->tx_head, &f->tx_len,
                                 (const uint8_t *)resp_hdr, (uint32_t)n);
            }
            f->http_body_rem = want;
            f->http_body_pos = 0u;
            f->http_is_post_echo = 0u;
        } else if (strncmp((const char *)req, "POST /echo", 10) == 0) {
            uint32_t clen = 0u;
            const char *cl = strstr((const char *)req, "Content-Length:");
            if (!cl) cl = strstr((const char *)req, "content-length:");
            if (cl && cl < hdr_end) {
                unsigned long v = strtoul(cl + 15, NULL, 10);
                if (v > 262144UL) v = 262144UL;
                clen = (uint32_t)v;
            }
            int n = snprintf(resp_hdr, sizeof(resp_hdr),
                             "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                             "Content-Length: %u\r\nConnection: close\r\n\r\n", clen);
            if (n > 0) {
                (void)ring_write(f->tx_buf, f->tx_head, &f->tx_len,
                                 (const uint8_t *)resp_hdr, (uint32_t)n);
            }
            f->http_body_rem = clen;
            f->http_is_post_echo = 1u;
        } else {
            const char *body = "NOT FOUND\n";
            int n = snprintf(resp_hdr, sizeof(resp_hdr),
                             "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\n"
                             "Content-Length: 10\r\nConnection: close\r\n\r\n%s", body);
            if (n > 0) {
                (void)ring_write(f->tx_buf, f->tx_head, &f->tx_len,
                                 (const uint8_t *)resp_hdr, (uint32_t)n);
            }
            f->fin_queued = 1u;
            return;
        }
    }

    /* Stream deterministic GET /bytes or POST /echo body into tx_buf */
    if (f->http_is_post_echo) {
        while (f->http_body_rem > 0u && f->rx_len > 0u && f->tx_len < G7_NET_TCP_BUF_SZ) {
            uint32_t avail = G7_NET_TCP_BUF_SZ - f->tx_len;
            uint32_t chunk = f->rx_len;
            if (chunk > f->http_body_rem) chunk = f->http_body_rem;
            if (chunk > avail) chunk = avail;
            if (chunk > 2048u) chunk = 2048u;
            uint8_t tmp[2048];
            ring_peek(f->rx_buf, f->rx_head, 0u, tmp, chunk);
            ring_consume(&f->rx_head, &f->rx_len, chunk);
            (void)ring_write(f->tx_buf, f->tx_head, &f->tx_len, tmp, chunk);
            f->http_body_rem -= chunk;
            nh->stats.tcp_local_echo_bytes += chunk;
        }
        if (f->http_body_rem == 0u || (f->guest_fin && f->rx_len == 0u)) {
            f->fin_queued = 1u;
        }
    } else {
        while (f->http_body_rem > 0u && f->tx_len < G7_NET_TCP_BUF_SZ) {
            uint32_t avail = G7_NET_TCP_BUF_SZ - f->tx_len;
            uint32_t chunk = f->http_body_rem;
            if (chunk > avail) chunk = avail;
            if (chunk > 2048u) chunk = 2048u;
            uint8_t tmp[2048];
            for (uint32_t i = 0u; i < chunk; ++i) {
                tmp[i] = deterministic_byte(f->http_body_pos++);
            }
            (void)ring_write(f->tx_buf, f->tx_head, &f->tx_len, tmp, chunk);
            f->http_body_rem -= chunk;
        }
        if (f->http_body_rem == 0u) {
            f->fin_queued = 1u;
        }
    }
}

static void tcp_pump_local_service(g7_net_host_t *nh, tcp_flow_t *f) {
    if (f->local_mode == LOCAL_TEST_AUTO) {
        if (f->rx_len >= 4u || (f->guest_fin && f->rx_len > 0u)) {
            uint8_t head[4] = {0, 0, 0, 0};
            uint32_t n = (f->rx_len < 4u) ? f->rx_len : 4u;
            ring_peek(f->rx_buf, f->rx_head, 0u, head, n);
            if (n == 4u && (memcmp(head, "GET ", 4) == 0 ||
                            memcmp(head, "POST", 4) == 0 ||
                            memcmp(head, "HEAD", 4) == 0)) {
                f->local_mode = LOCAL_TEST_HTTP;
            } else {
                f->local_mode = LOCAL_TEST_ECHO;
            }
        } else if (f->guest_fin && f->rx_len == 0u) {
            f->fin_queued = 1u;
            return;
        } else {
            return;
        }
    }

    if (f->local_mode == LOCAL_TEST_HTTP) {
        tcp_pump_local_http(nh, f);
        return;
    }

    if (f->local_mode == LOCAL_TEST_ECHO) {
        while (f->rx_len > 0u && f->tx_len < G7_NET_TCP_BUF_SZ) {
            uint32_t avail = G7_NET_TCP_BUF_SZ - f->tx_len;
            uint32_t chunk = (f->rx_len < avail) ? f->rx_len : avail;
            if (chunk > 4096u) chunk = 4096u;
            uint8_t tmp[4096];
            ring_peek(f->rx_buf, f->rx_head, 0u, tmp, chunk);
            ring_consume(&f->rx_head, &f->rx_len, chunk);
            (void)ring_write(f->tx_buf, f->tx_head, &f->tx_len, tmp, chunk);
            nh->stats.tcp_local_echo_bytes += chunk;
        }
        if (f->guest_fin && f->rx_len == 0u) {
            f->fin_queued = 1u;
        }
        return;
    }

    if (f->local_mode == LOCAL_DNS_TCP) {
        while (f->rx_len >= 2u) {
            uint8_t len_b[2];
            ring_peek(f->rx_buf, f->rx_head, 0u, len_b, 2u);
            uint16_t mlen = rd_be16(len_b);
            if (mlen < 12u || mlen > 512u) {
                f->fin_queued = 1u;
                return;
            }
            if (f->rx_len < (uint32_t)mlen + 2u) {
                break;
            }
            uint8_t req[514];
            ring_peek(f->rx_buf, f->rx_head, 2u, req, mlen);
            ring_consume(&f->rx_head, &f->rx_len, (uint32_t)mlen + 2u);
            uint8_t resp[514];
            int rlen = build_local_dns_reply(nh, req, mlen, resp + 2, 512u, 1);
            if (rlen > 0) {
                wr_be16(resp, (uint16_t)rlen);
                (void)ring_write(f->tx_buf, f->tx_head, &f->tx_len, resp, (uint32_t)rlen + 2u);
            }
        }
        if (f->guest_fin && f->rx_len == 0u) {
            f->fin_queued = 1u;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* TCP Outbound Flush (Host -> Guest Segments + FIN)                         */
/* ------------------------------------------------------------------------- */

static int tcp_flush_tx(g7_net_host_t *nh, tcp_flow_t *f, uint64_t now) {
    int sent_any = 0;
    if (f->state != TCP_ST_ESTABLISHED && f->state != TCP_ST_CLOSE_WAIT &&
        f->state != TCP_ST_FIN_WAIT_1 && f->state != TCP_ST_LAST_ACK) {
        return 0;
    }

    uint32_t seg_budget = 16u;
    while (seg_budget > 0u && f->tx_sent < f->tx_len &&
           nh->out_count + 2u < G7_NET_OUTQ_SLOTS) {
        uint32_t in_flight = f->tx_sent + (uint32_t)f->fin_sent;
        if (in_flight >= f->peer_wnd) {
            break;
        }
        uint32_t wnd_room = f->peer_wnd - in_flight;
        uint32_t unsent   = f->tx_len - f->tx_sent;
        uint32_t chunk    = unsent;
        if (chunk > wnd_room) chunk = wnd_room;
        if (chunk > f->peer_mss) chunk = f->peer_mss;
        if (chunk == 0u) break;

        uint8_t data[G7_NET_TCP_MSS];
        ring_peek(f->tx_buf, f->tx_head, f->tx_sent, data, chunk);

        uint8_t flags = TCP_FLAG_ACK;
        if (f->tx_sent + chunk == f->tx_len) {
            flags |= TCP_FLAG_PSH;
        }
        /* Piggyback FIN if this is the final byte and FIN is queued */
        uint8_t send_fin_now = 0u;
        if (f->fin_queued && !f->fin_sent && !f->fin_acked &&
            (f->tx_sent + chunk == f->tx_len)) {
            flags |= TCP_FLAG_FIN;
            send_fin_now = 1u;
        }

        uint16_t wnd = tcp_advertised_wnd(f);
        if (!tcp_send_raw(nh, f->remote_ip, f->guest_ip, f->remote_port, f->guest_port,
                          f->snd_nxt, f->rcv_nxt, flags, wnd, NULL, 0u, data, chunk)) {
            break;
        }
        f->zero_wnd_advertised = (wnd == 0u) ? 1u : 0u;
        f->tx_sent += chunk;
        f->snd_nxt += chunk;
        if (send_fin_now) {
            f->fin_sent = 1u;
            f->snd_nxt += 1u;
            if (f->state == TCP_ST_ESTABLISHED) {
                f->state = TCP_ST_FIN_WAIT_1;
            } else if (f->state == TCP_ST_CLOSE_WAIT) {
                f->state = TCP_ST_LAST_ACK;
            }
        }
        if (f->rto_deadline_ms == 0ULL) {
            f->rto_deadline_ms = now + f->rto_ms;
        }
        f->last_active_ms = now;
        sent_any = 1;
        seg_budget--;
    }

    /* Emit standalone FIN if all payload bytes are sent and FIN still queued */
    if (f->fin_queued && !f->fin_sent && !f->fin_acked &&
        f->tx_sent == f->tx_len && nh->out_count + 1u < G7_NET_OUTQ_SLOTS) {
        uint16_t wnd = tcp_advertised_wnd(f);
        if (tcp_send_raw(nh, f->remote_ip, f->guest_ip, f->remote_port, f->guest_port,
                         f->snd_nxt, f->rcv_nxt, (uint8_t)(TCP_FLAG_FIN | TCP_FLAG_ACK),
                         wnd, NULL, 0u, NULL, 0u)) {
            f->zero_wnd_advertised = (wnd == 0u) ? 1u : 0u;
            f->fin_sent = 1u;
            f->snd_nxt += 1u;
            if (f->state == TCP_ST_ESTABLISHED) {
                f->state = TCP_ST_FIN_WAIT_1;
            } else if (f->state == TCP_ST_CLOSE_WAIT) {
                f->state = TCP_ST_LAST_ACK;
            }
            if (f->rto_deadline_ms == 0ULL) {
                f->rto_deadline_ms = now + f->rto_ms;
            }
            f->last_active_ms = now;
            sent_any = 1;
        }
    }

    return sent_any;
}

static void tcp_push_host_socket(g7_net_host_t *nh, tcp_flow_t *f) {
    if (f->local_mode != LOCAL_NONE || f->fd < 0) return;

    while (f->rx_len > 0u) {
        uint32_t first = G7_NET_TCP_BUF_SZ - f->rx_head;
        uint32_t chunk = (f->rx_len < first) ? f->rx_len : first;
        ssize_t n = send(f->fd, f->rx_buf + f->rx_head, chunk, 0);
        if (n > 0) {
            ring_consume(&f->rx_head, &f->rx_len, (uint32_t)n);
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            break;
        } else {
            tcp_send_rst_for_flow(nh, f);
            return;
        }
    }

    if (f->guest_fin && f->rx_len == 0u && !f->host_shut_wr) {
        (void)shutdown(f->fd, SHUT_WR);
        f->host_shut_wr = 1u;
    }
}

/* ------------------------------------------------------------------------- */
/* Inbound TCP Segment Handler (Guest -> Host)                               */
/* ------------------------------------------------------------------------- */

static tcp_flow_t *tcp_find_flow(g7_net_host_t *nh,
                                 uint32_t guest_ip, uint16_t guest_port,
                                 uint32_t remote_ip, uint16_t remote_port) {
    for (uint32_t i = 0; i < G7_NET_MAX_TCP; ++i) {
        tcp_flow_t *f = &nh->tcp_flows[i];
        if (f->state != TCP_ST_FREE &&
            f->guest_ip == guest_ip && f->guest_port == guest_port &&
            f->remote_ip == remote_ip && f->remote_port == remote_port) {
            return f;
        }
    }
    return NULL;
}

static tcp_flow_t *tcp_alloc_flow(g7_net_host_t *nh) {
    tcp_flow_t *tw_slot = NULL;
    for (uint32_t i = 0; i < G7_NET_MAX_TCP; ++i) {
        if (nh->tcp_flows[i].state == TCP_ST_FREE) {
            return &nh->tcp_flows[i];
        }
        if (nh->tcp_flows[i].state == TCP_ST_TIME_WAIT && !tw_slot) {
            tw_slot = &nh->tcp_flows[i];
        }
    }
    if (tw_slot) {
        tcp_flow_free(tw_slot);
    }
    return tw_slot;
}

static void tcp_parse_syn_options(const uint8_t *opts, uint32_t opts_len,
                                  uint16_t *mss_out, uint8_t *wscale_out,
                                  uint8_t *has_wscale_out) {
    *mss_out = G7_NET_TCP_MSS;
    *wscale_out = 0u;
    *has_wscale_out = 0u;

    uint32_t i = 0u;
    while (i < opts_len) {
        uint8_t kind = opts[i];
        if (kind == 0u) break;
        if (kind == 1u) { i++; continue; }
        if (i + 1u >= opts_len) break;
        uint8_t olen = opts[i + 1u];
        if (olen < 2u || olen > opts_len - i) break;
        if (kind == 2u && olen == 4u) {
            uint16_t mss = rd_be16(opts + i + 2u);
            if (mss < 536u) mss = 536u;
            if (mss > G7_NET_TCP_MSS) mss = G7_NET_TCP_MSS;
            *mss_out = mss;
        } else if (kind == 3u && olen == 3u) {
            uint8_t ws = opts[i + 2u];
            if (ws > 14u) ws = 14u;
            *wscale_out = ws;
            *has_wscale_out = 1u;
        }
        i += olen;
    }
}

static void handle_tcp(g7_net_host_t *nh, uint32_t src_ip, uint32_t dst_ip,
                       const uint8_t *tcp, uint32_t tcp_len) {
    if (tcp_len < 20u) {
        nh->stats.dropped_malformed++;
        return;
    }
    uint32_t hdr_len = (uint32_t)((tcp[12] >> 4) & 0x0Fu) * 4u;
    if (hdr_len < 20u || hdr_len > tcp_len) {
        nh->stats.dropped_malformed++;
        return;
    }
    if (csum_l4(src_ip, dst_ip, IP_PROTO_TCP, tcp, tcp_len) != 0u) {
        nh->stats.dropped_malformed++;
        return;
    }

    uint16_t src_port = rd_be16(tcp + 0);
    uint16_t dst_port = rd_be16(tcp + 2);
    uint32_t seq      = rd_be32(tcp + 4);
    uint32_t ack      = rd_be32(tcp + 8);
    uint8_t  flags    = tcp[13];
    uint16_t raw_wnd  = rd_be16(tcp + 14);
    const uint8_t *data = tcp + hdr_len;
    uint32_t data_len = tcp_len - hdr_len;
    uint64_t now = now_ms();

    tcp_flow_t *f = tcp_find_flow(nh, src_ip, src_port, dst_ip, dst_port);

    /* Fresh SYN connection request */
    if ((flags & TCP_FLAG_SYN) != 0u && (flags & TCP_FLAG_ACK) == 0u) {
        nh->stats.tcp_syns++;

        if (f != NULL) {
            if (f->state == TCP_ST_SYN_RCVD && seq + 1u == f->rcv_nxt) {
                /* Retransmitted SYN -> resend SYN-ACK */
                (void)tcp_send_synack(nh, f);
                f->last_active_ms = now;
                return;
            }
            if (f->state == TCP_ST_TIME_WAIT) {
                tcp_flow_free(f);
                f = NULL;
            } else {
                return;
            }
        }

        local_mode_t lmode = LOCAL_NONE;
        if (dst_ip == nh->cfg.gateway_ip && dst_port == nh->cfg.local_test_port) {
            lmode = LOCAL_TEST_AUTO;
        } else if (dst_ip == nh->cfg.dns_ip && dst_port == 53u) {
            lmode = LOCAL_DNS_TCP;
        } else if (!nh->cfg.allow_host_sockets || dst_ip == nh->cfg.gateway_ip ||
                   dst_ip == nh->cfg.dns_ip || ip_is_forbidden_nat_dst(dst_ip) ||
                   src_port == 0u || dst_port == 0u) {
            nh->stats.dropped_policy++;
            (void)tcp_send_raw(nh, dst_ip, src_ip, dst_port, src_port,
                               0u, seq + 1u, (uint8_t)(TCP_FLAG_RST | TCP_FLAG_ACK),
                               0u, NULL, 0u, NULL, 0u);
            nh->stats.tcp_resets++;
            return;
        }

        f = tcp_alloc_flow(nh);
        if (!f) {
            (void)tcp_send_raw(nh, dst_ip, src_ip, dst_port, src_port,
                               0u, seq + 1u, (uint8_t)(TCP_FLAG_RST | TCP_FLAG_ACK),
                               0u, NULL, 0u, NULL, 0u);
            nh->stats.tcp_resets++;
            return;
        }

        memset(f, 0, sizeof(*f));
        f->fd = -1;
        f->local_mode  = lmode;
        f->guest_ip    = src_ip;
        f->guest_port  = src_port;
        f->remote_ip   = dst_ip;
        f->remote_port = dst_port;

        uint16_t mss = G7_NET_TCP_MSS;
        uint8_t ws = 0u, has_ws = 0u;
        if (hdr_len > 20u) {
            tcp_parse_syn_options(tcp + 20, hdr_len - 20u, &mss, &ws, &has_ws);
        }
        f->peer_mss    = mss;
        f->peer_wscale = ws;
        f->use_wscale  = has_ws;
        f->peer_wnd    = (uint32_t)raw_wnd; /* SYN window is never scaled (RFC 7323) */

        nh->isn_counter += 0x01010101u + (uint32_t)(now & 0xFFFFu);
        f->snd_una         = nh->isn_counter;
        f->snd_nxt         = f->snd_una + 1u;
        f->rcv_nxt         = seq + 1u;
        f->rto_ms          = G7_NET_TCP_RTO_MIN;
        f->rto_deadline_ms = now + f->rto_ms;
        f->last_active_ms  = now;

        if (lmode != LOCAL_NONE) {
            f->state = TCP_ST_SYN_RCVD;
            (void)tcp_send_synack(nh, f);
            return;
        }

        /* Non-blocking POSIX TCP socket connect */
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0 || set_nonblock(fd) != 0) {
            if (fd >= 0) close(fd);
            tcp_flow_free(f);
            (void)tcp_send_raw(nh, dst_ip, src_ip, dst_port, src_port,
                               0u, seq + 1u, (uint8_t)(TCP_FLAG_RST | TCP_FLAG_ACK),
                               0u, NULL, 0u, NULL, 0u);
            nh->stats.tcp_resets++;
            return;
        }
        set_nosigpipe(fd);
        int one = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(dst_port);
        sa.sin_addr.s_addr = htonl(dst_ip);
        int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
        if (rc == 0) {
            f->fd = fd;
            f->state = TCP_ST_SYN_RCVD;
            (void)tcp_send_synack(nh, f);
        } else if (errno == EINPROGRESS) {
            f->fd = fd;
            f->state = TCP_ST_SYN_CONNECTING;
        } else {
            close(fd);
            tcp_flow_free(f);
            (void)tcp_send_raw(nh, dst_ip, src_ip, dst_port, src_port,
                               0u, seq + 1u, (uint8_t)(TCP_FLAG_RST | TCP_FLAG_ACK),
                               0u, NULL, 0u, NULL, 0u);
            nh->stats.tcp_resets++;
        }
        return;
    }

    /* Unknown flow */
    if (!f) {
        if ((flags & TCP_FLAG_RST) == 0u) {
            uint32_t rst_seq = ((flags & TCP_FLAG_ACK) != 0u) ? ack : 0u;
            uint8_t  rst_flg = ((flags & TCP_FLAG_ACK) != 0u)
                               ? TCP_FLAG_RST
                               : (uint8_t)(TCP_FLAG_RST | TCP_FLAG_ACK);
            uint32_t rst_ack = seq + data_len + (((flags & TCP_FLAG_FIN) != 0u) ? 1u : 0u);
            (void)tcp_send_raw(nh, dst_ip, src_ip, dst_port, src_port,
                               rst_seq, rst_ack, rst_flg, 0u, NULL, 0u, NULL, 0u);
            nh->stats.tcp_resets++;
        }
        return;
    }

    f->last_active_ms = now;

    /* RST from guest tears down immediately */
    if ((flags & TCP_FLAG_RST) != 0u) {
        tcp_flow_free(f);
        return;
    }

    if (f->state == TCP_ST_SYN_CONNECTING) {
        return;
    }

    /* Update peer advertised receive window (scaled after SYN if negotiated) */
    if ((flags & TCP_FLAG_ACK) != 0u) {
        uint32_t scaled = (uint32_t)raw_wnd;
        if (f->use_wscale) {
            scaled <<= f->peer_wscale;
        }
        if (scaled > 1048576u) scaled = 1048576u;
        f->peer_wnd = scaled;
    }

    /* Handshake completion in SYN_RCVD */
    if (f->state == TCP_ST_SYN_RCVD) {
        if ((flags & TCP_FLAG_ACK) != 0u && ack == f->snd_nxt) {
            f->snd_una = f->snd_nxt;
            f->rto_deadline_ms = 0ULL;
            f->rto_ms = G7_NET_TCP_RTO_MIN;
            f->retransmit_count = 0u;
            f->state = TCP_ST_ESTABLISHED;
            nh->stats.tcp_established++;
        } else {
            return;
        }
    }

    /* Process ACK advancing snd_una */
    if ((flags & TCP_FLAG_ACK) != 0u &&
        (f->state == TCP_ST_ESTABLISHED || f->state == TCP_ST_CLOSE_WAIT ||
         f->state == TCP_ST_FIN_WAIT_1 || f->state == TCP_ST_LAST_ACK)) {
        uint32_t max_ack = f->tx_sent + (uint32_t)f->fin_sent;
        uint32_t delta   = (uint32_t)(ack - f->snd_una);
        if (delta > 0u && delta <= max_ack) {
            uint32_t data_acked = (delta <= f->tx_sent) ? delta : f->tx_sent;
            uint32_t fin_acked  = (delta > f->tx_sent) ? 1u : 0u;
            ring_consume(&f->tx_head, &f->tx_len, data_acked);
            f->tx_sent -= data_acked;
            f->snd_una += delta;
            if (fin_acked) {
                f->fin_sent  = 0u;
                f->fin_acked = 1u;
            }
            f->rto_ms = G7_NET_TCP_RTO_MIN;
            f->retransmit_count = 0u;
            if (f->tx_sent > 0u || f->fin_sent) {
                f->rto_deadline_ms = now + f->rto_ms;
            } else {
                f->rto_deadline_ms = 0ULL;
            }

            if (fin_acked) {
                if (f->state == TCP_ST_FIN_WAIT_1) {
                    f->state = TCP_ST_FIN_WAIT_2;
                } else if (f->state == TCP_ST_LAST_ACK) {
                    tcp_flow_free(f);
                    return;
                }
            }
        }
    }

    /* Process inbound payload data */
    int need_ack = 0;
    if (data_len > 0u &&
        (f->state == TCP_ST_ESTABLISHED || f->state == TCP_ST_FIN_WAIT_1 ||
         f->state == TCP_ST_FIN_WAIT_2)) {
        int32_t diff = (int32_t)(seq - f->rcv_nxt);
        if (diff <= 0) {
            uint32_t overlap = (uint32_t)(-diff);
            if (overlap < data_len) {
                const uint8_t *fresh = data + overlap;
                uint32_t fresh_len   = data_len - overlap;
                uint32_t took = ring_write(f->rx_buf, f->rx_head, &f->rx_len, fresh, fresh_len);
                f->rcv_nxt += took;
                need_ack = 1;
            } else {
                /* Duplicate retransmission -> re-ACK */
                need_ack = 1;
            }
        } else {
            /* Out-of-order segment -> send duplicate ACK for rcv_nxt */
            need_ack = 1;
        }
    }

    /* Process guest FIN when sequence matches rcv_nxt */
    if ((flags & TCP_FLAG_FIN) != 0u && !f->guest_fin) {
        uint32_t fin_seq = seq + data_len;
        if (fin_seq == f->rcv_nxt) {
            f->rcv_nxt += 1u;
            f->guest_fin = 1u;
            need_ack = 1;
            if (f->state == TCP_ST_ESTABLISHED) {
                f->state = TCP_ST_CLOSE_WAIT;
            } else if (f->state == TCP_ST_FIN_WAIT_1) {
                /* Simultaneous close: wait for ACK of our FIN */
                f->state = TCP_ST_LAST_ACK;
            } else if (f->state == TCP_ST_FIN_WAIT_2) {
                f->state = TCP_ST_TIME_WAIT;
                f->last_active_ms = now;
            }
        }
    }

    /* Pump local service or host socket, then flush outbound segments */
    if (f->local_mode != LOCAL_NONE) {
        tcp_pump_local_service(nh, f);
    } else {
        tcp_push_host_socket(nh, f);
        if (f->state == TCP_ST_FREE) {
            return;
        }
    }

    int flushed = tcp_flush_tx(nh, f, now);
    if (need_ack && !flushed) {
        tcp_send_ack(nh, f);
    }
}

/* ------------------------------------------------------------------------- */
/* IPv4 Demultiplexer                                                        */
/* ------------------------------------------------------------------------- */

static void handle_ipv4(g7_net_host_t *nh, const uint8_t *frame, uint32_t len) {
    if (len < ETH_HDR_LEN + 20u) {
        nh->stats.dropped_malformed++;
        return;
    }
    const uint8_t *ip = frame + ETH_HDR_LEN;
    uint8_t ver = (uint8_t)(ip[0] >> 4);
    uint32_t ihl = (uint32_t)(ip[0] & 0x0Fu) * 4u;
    if (ver != 4u || ihl < 20u || ETH_HDR_LEN + ihl > len) {
        nh->stats.dropped_malformed++;
        return;
    }
    uint16_t total_len = rd_be16(ip + 2);
    if (total_len < ihl || ETH_HDR_LEN + (uint32_t)total_len > len) {
        nh->stats.dropped_malformed++;
        return;
    }
    if (csum_buf(ip, ihl) != 0u) {
        nh->stats.dropped_malformed++;
        return;
    }
    /* Reject fragmented IPv4 packets safely */
    uint16_t frag = rd_be16(ip + 6);
    if ((frag & 0x3FFFu) != 0u) {
        nh->stats.dropped_malformed++;
        return;
    }

    uint8_t  proto  = ip[9];
    uint32_t src_ip = rd_be32(ip + 12);
    uint32_t dst_ip = rd_be32(ip + 16);
    const uint8_t *src_mac = frame + 6;
    const uint8_t *payload = ip + ihl;
    uint32_t payload_len   = (uint32_t)total_len - ihl;

    if (src_ip == nh->cfg.guest_ip && mac_is_valid_unicast(src_mac)) {
        memcpy(nh->guest_mac, src_mac, 6);
    }

    switch (proto) {
    case IP_PROTO_ICMP:
        handle_icmp(nh, src_mac, src_ip, dst_ip, payload, payload_len);
        break;
    case IP_PROTO_UDP:
        handle_udp(nh, src_mac, src_ip, dst_ip, payload, payload_len);
        break;
    case IP_PROTO_TCP:
        handle_tcp(nh, src_ip, dst_ip, payload, payload_len);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------------- */
/* Non-Blocking Socket Polling & Timers                                      */
/* ------------------------------------------------------------------------- */

void g7_net_host_poll(g7_net_host_t *nh) {
    if (!nh || !nh->link_up) {
        return;
    }
    uint64_t now = now_ms();

    /* 1. Build pollfd table for active POSIX UDP and TCP sockets */
    struct pollfd pfds[G7_NET_MAX_UDP + G7_NET_MAX_TCP];
    uint8_t       pkind[G7_NET_MAX_UDP + G7_NET_MAX_TCP]; /* 0=UDP, 1=TCP */
    uint8_t       pidx[G7_NET_MAX_UDP + G7_NET_MAX_TCP];
    nfds_t        npfds = 0;

    for (uint32_t i = 0; i < G7_NET_MAX_UDP; ++i) {
        udp_flow_t *u = &nh->udp_flows[i];
        if (!u->in_use) continue;
        if (now - u->last_active_ms > G7_NET_UDP_IDLE_MS) {
            udp_flow_close(u);
            continue;
        }
        if (u->fd >= 0) {
            pfds[npfds].fd = u->fd;
            pfds[npfds].events = POLLIN;
            pfds[npfds].revents = 0;
            pkind[npfds] = 0u;
            pidx[npfds] = (uint8_t)i;
            npfds++;
        }
    }

    for (uint32_t i = 0; i < G7_NET_MAX_TCP; ++i) {
        tcp_flow_t *f = &nh->tcp_flows[i];
        if (f->state == TCP_ST_FREE) continue;

        if (f->state == TCP_ST_TIME_WAIT) {
            if (now - f->last_active_ms >= G7_NET_TCP_TW_MS) {
                tcp_flow_free(f);
            }
            continue;
        }
        if (now - f->last_active_ms > G7_NET_TCP_IDLE_MS) {
            tcp_send_rst_for_flow(nh, f);
            continue;
        }

        if (f->local_mode == LOCAL_NONE && f->fd >= 0) {
            short ev = 0;
            if (f->state == TCP_ST_SYN_CONNECTING) {
                ev = POLLOUT;
            } else {
                if (!f->host_eof && f->tx_len < G7_NET_TCP_BUF_SZ) {
                    ev |= POLLIN;
                }
                if (f->rx_len > 0u) {
                    ev |= POLLOUT;
                }
            }
            if (ev != 0) {
                pfds[npfds].fd = f->fd;
                pfds[npfds].events = ev;
                pfds[npfds].revents = 0;
                pkind[npfds] = 1u;
                pidx[npfds] = (uint8_t)i;
                npfds++;
            }
        }
    }

    if (npfds > 0) {
        int ready = poll(pfds, npfds, 0);
        if (ready > 0) {
            for (nfds_t k = 0; k < npfds; ++k) {
                short rev = pfds[k].revents;
                if (rev == 0) continue;

                if (pkind[k] == 0u) {
                    udp_flow_t *u = &nh->udp_flows[pidx[k]];
                    if (!u->in_use || u->fd < 0) continue;
                    if ((rev & POLLIN) != 0) {
                        uint8_t buf[1472];
                        struct sockaddr_in from;
                        socklen_t flen = sizeof(from);
                        ssize_t n = recvfrom(u->fd, buf, sizeof(buf), 0,
                                             (struct sockaddr *)&from, &flen);
                        if (n > 0) {
                            u->last_active_ms = now;
                            (void)send_udp(nh, nh->guest_mac,
                                           u->remote_ip, u->guest_ip,
                                           u->remote_port, u->guest_port,
                                           buf, (uint32_t)n);
                        }
                    }
                    if ((rev & (POLLERR | POLLNVAL)) != 0) {
                        udp_flow_close(u);
                    }
                } else {
                    tcp_flow_t *f = &nh->tcp_flows[pidx[k]];
                    if (f->state == TCP_ST_FREE || f->fd < 0) continue;

                    if (f->state == TCP_ST_SYN_CONNECTING) {
                        int err = 0;
                        socklen_t elen = sizeof(err);
                        if (getsockopt(f->fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
                            tcp_send_rst_for_flow(nh, f);
                        } else {
                            f->state = TCP_ST_SYN_RCVD;
                            f->last_active_ms = now;
                            f->rto_deadline_ms = now + f->rto_ms;
                            (void)tcp_send_synack(nh, f);
                        }
                        continue;
                    }

                    if ((rev & POLLOUT) != 0 && f->rx_len > 0u) {
                        uint32_t old_rx = f->rx_len;
                        tcp_push_host_socket(nh, f);
                        if (f->state == TCP_ST_FREE) continue;
                        if (f->zero_wnd_advertised && f->rx_len < old_rx &&
                            (G7_NET_TCP_BUF_SZ - f->rx_len) >= G7_NET_TCP_MSS) {
                            tcp_send_ack(nh, f);
                        }
                    }

                    if ((rev & (POLLIN | POLLHUP)) != 0 && !f->host_eof &&
                        f->tx_len < G7_NET_TCP_BUF_SZ) {
                        uint32_t space = G7_NET_TCP_BUF_SZ - f->tx_len;
                        uint8_t tmp[4096];
                        uint32_t want = (space < sizeof(tmp)) ? space : (uint32_t)sizeof(tmp);
                        ssize_t n = recv(f->fd, tmp, want, 0);
                        if (n > 0) {
                            (void)ring_write(f->tx_buf, f->tx_head, &f->tx_len, tmp, (uint32_t)n);
                            f->last_active_ms = now;
                        } else if (n == 0) {
                            f->host_eof = 1u;
                            f->fin_queued = 1u;
                            f->last_active_ms = now;
                        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                            tcp_send_rst_for_flow(nh, f);
                            continue;
                        }
                    }

                    if ((rev & (POLLERR | POLLNVAL)) != 0) {
                        tcp_send_rst_for_flow(nh, f);
                        continue;
                    }
                }
            }
        }
    }

    /* 2. Pump local endpoints, check TCP RTO retransmits, and flush TX buffers */
    for (uint32_t i = 0; i < G7_NET_MAX_TCP; ++i) {
        tcp_flow_t *f = &nh->tcp_flows[i];
        if (f->state == TCP_ST_FREE || f->state == TCP_ST_SYN_CONNECTING ||
            f->state == TCP_ST_TIME_WAIT) {
            continue;
        }

        if (f->local_mode != LOCAL_NONE) {
            uint32_t old_rx = f->rx_len;
            tcp_pump_local_service(nh, f);
            if (f->zero_wnd_advertised && f->rx_len < old_rx &&
                (G7_NET_TCP_BUF_SZ - f->rx_len) >= G7_NET_TCP_MSS) {
                tcp_send_ack(nh, f);
            }
        }

        /* Retransmission timeout check */
        if (f->rto_deadline_ms != 0ULL && now >= f->rto_deadline_ms) {
            f->retransmit_count++;
            if (f->retransmit_count > 8u) {
                tcp_send_rst_for_flow(nh, f);
                continue;
            }
            f->rto_ms *= 2u;
            if (f->rto_ms > G7_NET_TCP_RTO_MAX) f->rto_ms = G7_NET_TCP_RTO_MAX;
            f->rto_deadline_ms = now + f->rto_ms;
            nh->stats.tcp_retransmits++;

            if (f->state == TCP_ST_SYN_RCVD) {
                (void)tcp_send_synack(nh, f);
                continue;
            }
            /* Rewind unacked window to snd_una (Go-Back-N retransmit) */
            f->tx_sent = 0u;
            f->fin_sent = 0u;
            f->snd_nxt = f->snd_una;
        }

        (void)tcp_flush_tx(nh, f, now);
    }
}

/* ------------------------------------------------------------------------- */
/* Public Lifecycle & CSM_NET_HOST_OPS Callbacks                             */
/* ------------------------------------------------------------------------- */

void g7_net_host_default_config(g7_net_host_config_t *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->gateway_ip         = G7_NET_DEFAULT_GATEWAY_IP;
    cfg->dns_ip             = G7_NET_DEFAULT_DNS_IP;
    cfg->guest_ip           = G7_NET_DEFAULT_GUEST_IP;
    cfg->netmask            = G7_NET_DEFAULT_NETMASK;
    cfg->upstream_dns_ip    = 0u;
    cfg->local_test_port    = G7_NET_LOCAL_TEST_PORT;
    memcpy(cfg->gateway_mac, kDefaultGwMac, 6);
    memcpy(cfg->guest_mac, kDefaultGuestMac, 6);
    cfg->allow_host_sockets = 0; /* Safe offline default */
    cfg->link_up            = 1;
}

g7_net_host_t *g7_net_host_create(const g7_net_host_config_t *cfg) {
    g7_net_host_t *nh = (g7_net_host_t *)calloc(1u, sizeof(g7_net_host_t));
    if (!nh) {
        return NULL;
    }

    g7_net_host_default_config(&nh->cfg);
    if (cfg) {
        if (cfg->gateway_ip != 0u)      nh->cfg.gateway_ip = cfg->gateway_ip;
        if (cfg->dns_ip != 0u)          nh->cfg.dns_ip = cfg->dns_ip;
        if (cfg->guest_ip != 0u)        nh->cfg.guest_ip = cfg->guest_ip;
        if (cfg->netmask != 0u)         nh->cfg.netmask = cfg->netmask;
        if (cfg->upstream_dns_ip != 0u) nh->cfg.upstream_dns_ip = cfg->upstream_dns_ip;
        if (cfg->local_test_port != 0u) nh->cfg.local_test_port = cfg->local_test_port;
        if (mac_is_valid_unicast(cfg->gateway_mac)) {
            memcpy(nh->cfg.gateway_mac, cfg->gateway_mac, 6);
        }
        if (mac_is_valid_unicast(cfg->guest_mac)) {
            memcpy(nh->cfg.guest_mac, cfg->guest_mac, 6);
        }
        nh->cfg.allow_host_sockets = cfg->allow_host_sockets ? 1 : 0;
        nh->cfg.link_up            = cfg->link_up ? 1 : 0;
    }

    memcpy(nh->gw_mac, nh->cfg.gateway_mac, 6);
    memcpy(nh->guest_mac, nh->cfg.guest_mac, 6);
    nh->link_up = nh->cfg.link_up;
    nh->isn_counter = 0x47370001u;

    for (uint32_t i = 0; i < G7_NET_MAX_UDP; ++i) nh->udp_flows[i].fd = -1;
    for (uint32_t i = 0; i < G7_NET_MAX_TCP; ++i) nh->tcp_flows[i].fd = -1;

    if (nh->cfg.allow_host_sockets) {
        nh->upstream_dns_ip = (nh->cfg.upstream_dns_ip != 0u)
                              ? nh->cfg.upstream_dns_ip
                              : parse_resolv_conf_dns();
    }
    return nh;
}

void g7_net_host_destroy(g7_net_host_t *nh) {
    if (!nh) return;
    for (uint32_t i = 0; i < G7_NET_MAX_UDP; ++i) {
        udp_flow_close(&nh->udp_flows[i]);
    }
    for (uint32_t i = 0; i < G7_NET_MAX_TCP; ++i) {
        tcp_flow_free(&nh->tcp_flows[i]);
    }
    free(nh);
}

void g7_net_host_set_link(g7_net_host_t *nh, int link_up) {
    if (!nh) return;
    nh->link_up = link_up ? 1 : 0;
}

void g7_net_host_get_stats(const g7_net_host_t *nh, g7_net_host_stats_t *out) {
    if (!nh || !out) return;
    *out = nh->stats;
    uint32_t atcp = 0u, audp = 0u;
    for (uint32_t i = 0; i < G7_NET_MAX_TCP; ++i) {
        if (nh->tcp_flows[i].state != TCP_ST_FREE) atcp++;
    }
    for (uint32_t i = 0; i < G7_NET_MAX_UDP; ++i) {
        if (nh->udp_flows[i].in_use) audp++;
    }
    out->active_tcp_flows = atcp;
    out->active_udp_flows = audp;
}

int g7_net_host_csm_tx(void *ctx, const uint8_t *frame, uint32_t len) {
    g7_net_host_t *nh = (g7_net_host_t *)ctx;
    if (!nh || !nh->link_up || !frame) {
        return 0;
    }
    if (len < ETH_HDR_LEN || len > ETH_MAX_FRAME) {
        nh->stats.dropped_malformed++;
        return 0;
    }

    nh->stats.tx_frames++;
    nh->stats.tx_bytes += len;

    uint16_t ethertype = rd_be16(frame + 12);
    if (ethertype == ETH_TYPE_ARP) {
        handle_arp(nh, frame, len);
    } else if (ethertype == ETH_TYPE_IPV4) {
        handle_ipv4(nh, frame, len);
    }
    return 1;
}

uint32_t g7_net_host_csm_rx(void *ctx, uint8_t *out_frame, uint32_t max_len) {
    g7_net_host_t *nh = (g7_net_host_t *)ctx;
    if (!nh || !nh->link_up || !out_frame || max_len < ETH_HDR_LEN) {
        return 0u;
    }

    g7_net_host_poll(nh);
    if (nh->out_count == 0u) {
        return 0u;
    }

    uint32_t len = nh->out_len[nh->out_head];
    if (len > max_len) {
        len = max_len;
    }
    memcpy(out_frame, nh->out_q[nh->out_head], len);
    nh->out_head = (nh->out_head + 1u) % G7_NET_OUTQ_SLOTS;
    nh->out_count--;

    nh->stats.rx_frames++;
    nh->stats.rx_bytes += len;
    return len;
}

int g7_net_host_csm_link_up(void *ctx) {
    g7_net_host_t *nh = (g7_net_host_t *)ctx;
    return (nh && nh->link_up) ? 1 : 0;
}

void g7_net_host_csm_get_mac(void *ctx, uint8_t out_mac[6]) {
    g7_net_host_t *nh = (g7_net_host_t *)ctx;
    if (!out_mac) return;
    if (nh) {
        memcpy(out_mac, nh->guest_mac, 6);
    } else {
        memcpy(out_mac, kDefaultGuestMac, 6);
    }
}
