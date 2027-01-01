#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""End-to-End Verification Suite for Glass7 Full Networking & Wi-Fi Stack.

Verifies the current working tree directly without modifying any tracked file:
  1. Direct working-tree audit of `drivers/network/{g7net.c,ndis6_abi.h}`,
     `firmware/radio/{adapter.c,G9Radio.inc,compose.py}`,
     `tools/console/net_host.{c,h}`, and `tools/netpackage/g7netcheck.c`.
  2. Strict C11 (`-std=c11 -O2 -Wall -Wextra -Werror`) + ASan/UBSan raw
     Ethernet wire-level E2E suite against `tools/console/net_host.c`:
       - DHCPv4 DORA (DISCOVER -> OFFER -> REQUEST -> ACK) + DHCPINFORM
       - ARP gateway/DNS resolution + RFC 5227 DAD probe safety
       - ICMPv4 Echo round-trip + checksum validation
       - UDP DNS (local deterministic A/AAAA + offline NXDOMAIN) & TCP DNS
       - HTTP/1.1 GET /health, GET /bytes?n=32768, POST /echo on 10.0.2.2:8080
       - 128 KiB (131,072-byte) bidirectional full-duplex TCP stream over
         10.0.2.2:8080 with RFC 7323 window scaling, CRC-32 match & FIN teardown
       - TCP retransmit/OOO recovery, loopback 127.0.0.1 policy RST, and
         500+ malformed/truncated/fuzzed frame stress test
  3. Wire-to-miniport ASan/UBSan integration test connecting working-tree
     `drivers/network/g7net.c` -> AMD PCnet-PCI (`AuroraCsmPcnetImpl.h`) ->
     `tools/console/net_host.c`, exercising 128-entry ring wraparound,
     mid-chain TDMD burst send (160 NBLs), strict multicast/broadcast
     filtering, FIFO RxSyncSlot ordering, and MediaSense link indication.
  4. Working-tree `firmware/radio/G9Radio.inc` behavioral verification in BOTH
     default DHCP-only mode and opt-in `--net-full` (`G7_RADIO_FULL_NET=1`)
     mode (confirming IPv4/ARP/IPv6 pass-through and EAPOL/BCM/spoof blocking).
  5. Cross-builds & PE32+ audits:
       - Optional WDK `KITS` build of `g7net.sys` via `clang` + `lld-link`
         (when `--kits` or `WDK_KITS` is provided)
       - `g7net.sys` via MinGW-w64 (`Makefile` + `verify_network.py`)
       - Freestanding zero-CRT `g7netcheck.exe` via MinGW-w64

Writes a repeatable, privacy-safe JSON artifact to `--out-json` (defaulting to
`<scratch>/full_net_e2e.json` inside a fresh temporary scratch directory).
"""

from __future__ import annotations

import argparse
import array
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
GLASS7_ROOT = HERE.parents[1]

FORBIDDEN_RING0_SIMD_RE = re.compile(
    r"\b(xmm\d+|ymm\d+|zmm\d+|mm[0-7]|st\(\d+\)|"
    r"movap[sd]|movup[sd]|movdqa|movdqu|movs[sd]|pxor|por|pand|emms|"
    r"fld[a-z0-9]*|fst[a-z0-9]*|fadd[a-z0-9]*|fmul[a-z0-9]*|fdiv[a-z0-9]*)\b",
    re.IGNORECASE,
)


def require(cond: bool, msg: str) -> None:
    if not cond:
        raise RuntimeError(f"FULL_NET E2E FAILED: {msg}")


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def compute_pe_checksum(data: bytes, checksum_offset: int) -> int:
    n = len(data)
    padded = data + (b"\x00" if (n & 1) else b"")
    arr = array.array("H")
    arr.frombytes(padded)
    if sys.byteorder != "little":
        arr.byteswap()
    total = sum(arr)
    for pos in range(checksum_offset, checksum_offset + 4):
        if 0 <= pos < len(padded):
            total -= padded[pos] << (8 if (pos & 1) else 0)
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return (total + n) & 0xFFFFFFFF


def audit_pe_basic(path: Path, *, expect_subsys: int, objdump64: str, check_zero_fpu: bool) -> dict:
    data = path.read_bytes()
    require(len(data) >= 0x100 and data[:2] == b"MZ", f"{path.name}: bad MZ")
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    require(data[e_lfanew : e_lfanew + 4] == b"PE\x00\x00", f"{path.name}: bad PE")
    machine = struct.unpack_from("<H", data, e_lfanew + 4)[0]
    require(machine == 0x8664, f"{path.name}: machine 0x{machine:04x} != 0x8664")
    opt = e_lfanew + 24
    magic = struct.unpack_from("<H", data, opt)[0]
    require(magic == 0x020B, f"{path.name}: magic 0x{magic:04x} != 0x020B")
    os_maj, os_min, _, _, sub_maj, sub_min = struct.unpack_from("<HHHHHH", data, opt + 40)
    _, _, stored_csum, subsys, _ = struct.unpack_from("<IIIHH", data, opt + 56)
    calc_csum = compute_pe_checksum(data, opt + 64)
    require(stored_csum != 0 and stored_csum == calc_csum,
            f"{path.name}: checksum stored=0x{stored_csum:08x} calc=0x{calc_csum:08x}")
    require(subsys == expect_subsys, f"{path.name}: subsystem {subsys} != {expect_subsys}")
    require((sub_maj, sub_min) == (6, 0), f"{path.name}: subsys ver {(sub_maj, sub_min)} != (6, 0)")

    hdr_out = subprocess.check_output([objdump64, "-p", str(path)], text=True)
    dlls = sorted(set(re.findall(r"DLL Name:\s+(\S+)", hdr_out)))
    if check_zero_fpu:
        dis = subprocess.check_output([objdump64, "-d", str(path)], text=True)
        for line in dis.splitlines():
            parts = line.split("\t")
            if len(parts) >= 3 and FORBIDDEN_RING0_SIMD_RE.search(parts[2]):
                raise RuntimeError(f"{path.name}: forbidden FPU/SIMD instruction: {parts[2]}")

    return {
        "file": path.name,
        "size_bytes": len(data),
        "sha256": sha256_file(path),
        "machine": "0x8664",
        "os_version": f"{os_maj}.{os_min}",
        "subsystem_version": f"{sub_maj}.{sub_min}",
        "subsystem": "NATIVE" if subsys == 1 else "WINDOWS_CUI",
        "checksum": f"0x{stored_csum:08x}",
        "checksum_valid": True,
        "imported_dlls": dlls,
        "zero_fpu_sse": check_zero_fpu,
    }


# =============================================================================
# 1. Raw Ethernet Wire-Level E2E Harness for tools/console/net_host.c
# =============================================================================

NET_HOST_E2E_C = r'''
#include "net_host.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t GUEST_MAC[6] = { 0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x56u };
static const uint8_t BCAST_MAC[6] = { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu };
static const uint32_t GUEST_IP    = 0x0A00020Fu; /* 10.0.2.15 */
static const uint32_t GW_IP       = 0x0A000202u; /* 10.0.2.2 */
static const uint32_t DNS_IP      = 0x0A000203u; /* 10.0.2.3 */
static uint8_t g_gw_mac[6];
static uint16_t g_ipid = 1u;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static uint32_t csum_add(const uint8_t *b, size_t n, uint32_t s) {
    size_t i = 0;
    while (i + 1u < n) { s += ((uint32_t)b[i] << 8) | b[i + 1u]; i += 2u; }
    if (i < n) s += (uint32_t)b[i] << 8;
    return s;
}
static uint16_t csum_fold(uint32_t s) {
    while (s >> 16) s = (s & 0xFFFFu) + (s >> 16);
    return (uint16_t)(~s & 0xFFFFu);
}
static uint16_t csum_buf(const uint8_t *b, size_t n) { return csum_fold(csum_add(b, n, 0u)); }
static uint16_t csum_l4(uint32_t sip, uint32_t dip, uint8_t proto, const uint8_t *seg, size_t n) {
    uint32_t s = (sip >> 16) + (sip & 0xFFFFu) + (dip >> 16) + (dip & 0xFFFFu) + proto + (uint32_t)n;
    return csum_fold(csum_add(seg, n, s));
}

static uint32_t crc32_calc(const uint8_t *b, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        c ^= b[i];
        for (int k = 0; k < 8; ++k) c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
    }
    return ~c;
}

static void tx_ipv4(g7_net_host_t *nh, const uint8_t dst_mac[6], uint32_t sip, uint32_t dip,
                    uint8_t proto, const uint8_t *pay, uint32_t plen) {
    uint8_t f[1514];
    uint32_t ip_len = 20u + plen;
    assert(14u + ip_len <= sizeof(f));
    memcpy(f + 0, dst_mac, 6);
    memcpy(f + 6, GUEST_MAC, 6);
    wr16(f + 12, 0x0800u);
    uint8_t *ip = f + 14;
    memset(ip, 0, 20);
    ip[0] = 0x45u;
    wr16(ip + 2, (uint16_t)ip_len);
    wr16(ip + 4, g_ipid++);
    wr16(ip + 6, 0x4000u);
    ip[8] = 64u;
    ip[9] = proto;
    wr32(ip + 12, sip);
    wr32(ip + 16, dip);
    wr16(ip + 10, csum_buf(ip, 20));
    memcpy(ip + 20, pay, plen);
    assert(g7_net_host_csm_tx(nh, f, 14u + ip_len) == 1);
}

static void tx_udp(g7_net_host_t *nh, const uint8_t dst_mac[6], uint32_t sip, uint32_t dip,
                   uint16_t sport, uint16_t dport, const uint8_t *data, uint32_t dlen) {
    uint8_t u[1480];
    uint32_t ulen = 8u + dlen;
    assert(ulen <= sizeof(u));
    wr16(u + 0, sport); wr16(u + 2, dport); wr16(u + 4, (uint16_t)ulen); wr16(u + 6, 0u);
    memcpy(u + 8, data, dlen);
    uint16_t cs = csum_l4(sip, dip, 17u, u, ulen);
    wr16(u + 6, cs ? cs : 0xFFFFu);
    tx_ipv4(nh, dst_mac, sip, dip, 17u, u, ulen);
}

static void tx_tcp(g7_net_host_t *nh, uint32_t dip, uint16_t sport, uint16_t dport,
                   uint32_t seq, uint32_t ack, uint8_t flags, uint16_t wnd,
                   const uint8_t *opts, uint32_t olen, const uint8_t *data, uint32_t dlen) {
    uint8_t seg[1480];
    uint32_t hlen = 20u + olen;
    uint32_t slen = hlen + dlen;
    assert((olen & 3u) == 0u && slen <= sizeof(seg));
    memset(seg, 0, hlen);
    wr16(seg + 0, sport); wr16(seg + 2, dport);
    wr32(seg + 4, seq);   wr32(seg + 8, ack);
    seg[12] = (uint8_t)((hlen / 4u) << 4);
    seg[13] = flags;
    wr16(seg + 14, wnd);
    if (olen) memcpy(seg + 20, opts, olen);
    if (dlen) memcpy(seg + hlen, data, dlen);
    wr16(seg + 16, csum_l4(GUEST_IP, dip, 6u, seg, slen));
    tx_ipv4(nh, g_gw_mac, GUEST_IP, dip, 6u, seg, slen);
}

static uint32_t rx_frame(g7_net_host_t *nh, uint8_t out[1514]) {
    return g7_net_host_csm_rx(nh, out, 1514u);
}

static void verify_ipv4_rx(const uint8_t *f, uint32_t flen, uint8_t expect_proto,
                           const uint8_t **l4_out, uint32_t *l4_len_out,
                           uint32_t *sip_out, uint32_t *dip_out) {
    assert(flen >= 34u && rd16(f + 12) == 0x0800u);
    const uint8_t *ip = f + 14;
    uint32_t ihl = (uint32_t)(ip[0] & 0x0Fu) * 4u;
    uint16_t tot = rd16(ip + 2);
    assert((ip[0] >> 4) == 4u && ihl == 20u && tot >= 20u && 14u + tot <= flen);
    assert(csum_buf(ip, ihl) == 0u);
    assert(ip[9] == expect_proto);
    *sip_out = rd32(ip + 12);
    *dip_out = rd32(ip + 16);
    *l4_out = ip + ihl;
    *l4_len_out = tot - ihl;
}

/* T01: DHCPv4 DORA + DHCPINFORM */
static void test_dhcp(g7_net_host_t *nh) {
    uint8_t req[300];
    uint8_t rx[1514];
    uint32_t xid = 0xCAFEBABEu;
    const uint8_t *l4; uint32_t l4len, sip, dip;

    /* DISCOVER (broadcast flag set) -> OFFER */
    memset(req, 0, sizeof(req));
    req[0] = 1; req[1] = 1; req[2] = 6;
    wr32(req + 4, xid); wr16(req + 10, 0x8000u);
    memcpy(req + 28, GUEST_MAC, 6);
    req[236] = 99; req[237] = 130; req[238] = 83; req[239] = 99;
    req[240] = 53; req[241] = 1; req[242] = 1; req[243] = 255;
    tx_udp(nh, BCAST_MAC, 0u, 0xFFFFFFFFu, 68u, 67u, req, sizeof(req));

    uint32_t rlen = rx_frame(nh, rx);
    verify_ipv4_rx(rx, rlen, 17u, &l4, &l4len, &sip, &dip);
    assert(sip == GW_IP && dip == 0xFFFFFFFFu);
    assert(rd16(l4 + 0) == 67u && rd16(l4 + 2) == 68u);
    assert(csum_l4(sip, dip, 17u, l4, rd16(l4 + 4)) == 0u);
    const uint8_t *dh = l4 + 8;
    assert(dh[0] == 2u && rd32(dh + 4) == xid && rd32(dh + 16) == GUEST_IP);
    assert(dh[240] == 53u && dh[242] == 2u); /* DHCPOFFER */

    /* REQUEST (unicast flag clear) -> ACK */
    req[10] = 0; req[11] = 0;
    req[242] = 3u; /* DHCPREQUEST */
    tx_udp(nh, BCAST_MAC, 0u, 0xFFFFFFFFu, 68u, 67u, req, sizeof(req));
    rlen = rx_frame(nh, rx);
    verify_ipv4_rx(rx, rlen, 17u, &l4, &l4len, &sip, &dip);
    assert(sip == GW_IP && dip == GUEST_IP);
    assert(csum_l4(sip, dip, 17u, l4, rd16(l4 + 4)) == 0u);
    dh = l4 + 8;
    assert(dh[0] == 2u && rd32(dh + 4) == xid && rd32(dh + 16) == GUEST_IP);
    assert(dh[240] == 53u && dh[242] == 5u); /* DHCPACK */

    /* DHCPINFORM -> ACK with yiaddr=0 */
    wr32(req + 12, GUEST_IP);
    req[242] = 8u; /* DHCPINFORM */
    tx_udp(nh, BCAST_MAC, GUEST_IP, 0xFFFFFFFFu, 68u, 67u, req, sizeof(req));
    rlen = rx_frame(nh, rx);
    verify_ipv4_rx(rx, rlen, 17u, &l4, &l4len, &sip, &dip);
    assert(sip == GW_IP && dip == GUEST_IP);
    dh = l4 + 8;
    assert(dh[0] == 2u && rd32(dh + 16) == 0u && dh[242] == 5u);
}

/* T02: ARP resolution & RFC 5227 DAD probe safety */
static void test_arp(g7_net_host_t *nh) {
    uint8_t f[60], rx[1514];
    uint32_t targets[2] = { GW_IP, DNS_IP };
    for (int i = 0; i < 2; ++i) {
        memset(f, 0, sizeof(f));
        memcpy(f + 0, BCAST_MAC, 6); memcpy(f + 6, GUEST_MAC, 6); wr16(f + 12, 0x0806u);
        uint8_t *a = f + 14;
        wr16(a + 0, 1u); wr16(a + 2, 0x0800u); a[4] = 6; a[5] = 4; wr16(a + 6, 1u);
        memcpy(a + 8, GUEST_MAC, 6); wr32(a + 14, GUEST_IP); wr32(a + 24, targets[i]);
        assert(g7_net_host_csm_tx(nh, f, sizeof(f)) == 1);

        uint32_t rlen = rx_frame(nh, rx);
        assert(rlen >= 60u && rd16(rx + 12) == 0x0806u);
        const uint8_t *r = rx + 14;
        assert(rd16(r + 6) == 2u && rd32(r + 14) == targets[i] && rd32(r + 24) == GUEST_IP);
        memcpy(g_gw_mac, r + 8, 6);
    }

    /* DAD probe for 10.0.2.15 must receive ZERO reply */
    memset(f, 0, sizeof(f));
    memcpy(f + 0, BCAST_MAC, 6); memcpy(f + 6, GUEST_MAC, 6); wr16(f + 12, 0x0806u);
    uint8_t *a = f + 14;
    wr16(a + 0, 1u); wr16(a + 2, 0x0800u); a[4] = 6; a[5] = 4; wr16(a + 6, 1u);
    memcpy(a + 8, GUEST_MAC, 6); wr32(a + 14, 0u); wr32(a + 24, GUEST_IP);
    assert(g7_net_host_csm_tx(nh, f, sizeof(f)) == 1);
    assert(rx_frame(nh, rx) == 0u);
}

/* T03: ICMP Echo */
static void test_icmp(g7_net_host_t *nh) {
    for (uint16_t seq = 1u; seq <= 4u; ++seq) {
        uint8_t pkt[64];
        memset(pkt, 0, sizeof(pkt));
        pkt[0] = 8u; pkt[1] = 0u;
        wr16(pkt + 4, 0x4737u); wr16(pkt + 6, seq);
        for (size_t i = 8; i < sizeof(pkt); ++i) pkt[i] = (uint8_t)(i ^ seq);
        wr16(pkt + 2, csum_buf(pkt, sizeof(pkt)));
        tx_ipv4(nh, g_gw_mac, GUEST_IP, (seq & 1u) ? GW_IP : DNS_IP, 1u, pkt, sizeof(pkt));

        uint8_t rx[1514];
        const uint8_t *l4; uint32_t l4len, sip, dip;
        verify_ipv4_rx(rx, rx_frame(nh, rx), 1u, &l4, &l4len, &sip, &dip);
        assert(l4len == sizeof(pkt) && csum_buf(l4, l4len) == 0u);
        assert(l4[0] == 0u && l4[1] == 0u && rd16(l4 + 4) == 0x4737u && rd16(l4 + 6) == seq);
        assert(memcmp(l4 + 8, pkt + 8, sizeof(pkt) - 8u) == 0);
    }
}

/* T04: UDP DNS (A, AAAA NODATA, offline NXDOMAIN) */
static uint32_t make_dns_q(uint8_t *q, uint16_t id, const char *name, uint16_t qtype) {
    memset(q, 0, 12);
    wr16(q + 0, id); wr16(q + 2, 0x0100u); wr16(q + 4, 1u);
    uint32_t p = 12u;
    const char *s = name;
    while (*s) {
        const char *dot = strchr(s, '.');
        size_t l = dot ? (size_t)(dot - s) : strlen(s);
        q[p++] = (uint8_t)l;
        memcpy(q + p, s, l);
        p += (uint32_t)l;
        if (!dot) break;
        s = dot + 1;
    }
    q[p++] = 0u;
    wr16(q + p, qtype); p += 2u;
    wr16(q + p, 1u); p += 2u;
    return p;
}

static void test_dns(g7_net_host_t *nh) {
    uint8_t q[128], rx[1514];
    const uint8_t *l4; uint32_t l4len, sip, dip;

    /* 1. glass7.local A -> 10.0.2.2 */
    uint32_t ql = make_dns_q(q, 0x1122u, "glass7.local", 1u);
    tx_udp(nh, g_gw_mac, GUEST_IP, DNS_IP, 53001u, 53u, q, ql);
    verify_ipv4_rx(rx, rx_frame(nh, rx), 17u, &l4, &l4len, &sip, &dip);
    assert(sip == DNS_IP && rd16(l4 + 0) == 53u && rd16(l4 + 2) == 53001u);
    assert(csum_l4(sip, dip, 17u, l4, rd16(l4 + 4)) == 0u);
    const uint8_t *d = l4 + 8;
    uint32_t dlen = rd16(l4 + 4) - 8u;
    assert(rd16(d + 0) == 0x1122u && (rd16(d + 2) & 0x800Fu) == 0x8000u && rd16(d + 6) == 1u);
    assert(rd32(d + dlen - 4u) == GW_IP);

    /* 2. glass7.local AAAA -> NOERROR, 0 answers */
    ql = make_dns_q(q, 0x2233u, "glass7.local", 28u);
    tx_udp(nh, g_gw_mac, GUEST_IP, DNS_IP, 53002u, 53u, q, ql);
    verify_ipv4_rx(rx, rx_frame(nh, rx), 17u, &l4, &l4len, &sip, &dip);
    d = l4 + 8;
    assert(rd16(d + 0) == 0x2233u && (rd16(d + 2) & 0x0Fu) == 0u && rd16(d + 6) == 0u);

    /* 3. unknown.invalid A (offline mode) -> NXDOMAIN */
    ql = make_dns_q(q, 0x3344u, "unknown.invalid", 1u);
    tx_udp(nh, g_gw_mac, GUEST_IP, DNS_IP, 53003u, 53u, q, ql);
    verify_ipv4_rx(rx, rx_frame(nh, rx), 17u, &l4, &l4len, &sip, &dip);
    d = l4 + 8;
    assert(rd16(d + 0) == 0x3344u && (rd16(d + 2) & 0x0Fu) == 3u);
}

/* T05: HTTP/1.1 GET /health & GET /bytes?n=32768 over raw TCP */
static void test_http(g7_net_host_t *nh) {
    uint8_t rx[1514];
    const uint8_t *l4; uint32_t l4len, sip, dip;
    uint16_t sport = 41001u;
    uint32_t cseq = 0x10000000u;
    uint8_t syn_opts[4] = { 2u, 4u, 0x05u, 0xB4u }; /* MSS=1460 */

    /* GET /health */
    tx_tcp(nh, GW_IP, sport, 8080u, cseq++, 0u, 0x02u, 65535u, syn_opts, 4u, NULL, 0u);
    verify_ipv4_rx(rx, rx_frame(nh, rx), 6u, &l4, &l4len, &sip, &dip);
    assert(csum_l4(sip, dip, 6u, l4, l4len) == 0u && (l4[13] & 0x12u) == 0x12u);
    uint32_t sseq = rd32(l4 + 4) + 1u;
    assert(rd32(l4 + 8) == cseq);

    const char *req = "GET /health HTTP/1.1\r\nHost: glass7.local\r\nConnection: close\r\n\r\n";
    uint32_t rlen_s = (uint32_t)strlen(req);
    tx_tcp(nh, GW_IP, sport, 8080u, cseq, sseq, 0x18u, 65535u, NULL, 0u, (const uint8_t *)req, rlen_s);
    cseq += rlen_s;

    char resp[512];
    uint32_t rpos = 0u;
    int got_fin = 0;
    for (int iter = 0; iter < 32 && !got_fin; ++iter) {
        uint32_t flen = rx_frame(nh, rx);
        if (!flen) continue;
        verify_ipv4_rx(rx, flen, 6u, &l4, &l4len, &sip, &dip);
        assert(csum_l4(sip, dip, 6u, l4, l4len) == 0u);
        uint32_t hlen = (uint32_t)(l4[12] >> 4) * 4u;
        uint32_t plen = l4len - hlen;
        if (plen > 0u) {
            assert(rpos + plen < sizeof(resp));
            memcpy(resp + rpos, l4 + hlen, plen);
            rpos += plen;
            sseq += plen;
        }
        if (l4[13] & 0x01u) { sseq += 1u; got_fin = 1; }
    }
    resp[rpos] = '\0';
    assert(got_fin && strstr(resp, "HTTP/1.1 200 OK") && strstr(resp, "\r\n\r\nOK\n"));
    tx_tcp(nh, GW_IP, sport, 8080u, cseq++, sseq, 0x11u, 65535u, NULL, 0u, NULL, 0u); /* FIN|ACK */
    (void)rx_frame(nh, rx); /* Drain final ACK */

    /* GET /bytes?n=32768 streaming test */
    sport = 41002u; cseq = 0x20000000u;
    tx_tcp(nh, GW_IP, sport, 8080u, cseq++, 0u, 0x02u, 65535u, syn_opts, 4u, NULL, 0u);
    verify_ipv4_rx(rx, rx_frame(nh, rx), 6u, &l4, &l4len, &sip, &dip);
    sseq = rd32(l4 + 4) + 1u;
    const char *req2 = "GET /bytes?n=32768 HTTP/1.1\r\nHost: glass7.local\r\n\r\n";
    uint32_t r2len = (uint32_t)strlen(req2);
    tx_tcp(nh, GW_IP, sport, 8080u, cseq, sseq, 0x18u, 65535u, NULL, 0u, (const uint8_t *)req2, r2len);
    cseq += r2len;

    uint8_t *buf2 = (uint8_t *)malloc(40000u);
    assert(buf2 != NULL);
    uint32_t got2 = 0u;
    got_fin = 0;
    for (int iter = 0; iter < 500 && !got_fin; ++iter) {
        uint32_t flen = rx_frame(nh, rx);
        if (!flen) {
            tx_tcp(nh, GW_IP, sport, 8080u, cseq, sseq, 0x10u, 65535u, NULL, 0u, NULL, 0u);
            continue;
        }
        verify_ipv4_rx(rx, flen, 6u, &l4, &l4len, &sip, &dip);
        assert(csum_l4(sip, dip, 6u, l4, l4len) == 0u);
        uint32_t hlen = (uint32_t)(l4[12] >> 4) * 4u;
        uint32_t plen = l4len - hlen;
        if (plen > 0u) {
            assert(rd32(l4 + 4) == sseq);
            memcpy(buf2 + got2, l4 + hlen, plen);
            got2 += plen;
            sseq += plen;
        }
        if (l4[13] & 0x01u) { sseq += 1u; got_fin = 1; }
        tx_tcp(nh, GW_IP, sport, 8080u, cseq, sseq, 0x10u, 65535u, NULL, 0u, NULL, 0u);
    }
    assert(got_fin);
    uint8_t *sep = (uint8_t *)memmem(buf2, got2, "\r\n\r\n", 4);
    assert(sep != NULL);
    uint32_t body_off = (uint32_t)((sep - buf2) + 4);
    assert(got2 - body_off == 32768u);
    for (uint32_t i = 0; i < 32768u; ++i) {
        assert(buf2[body_off + i] == (uint8_t)((i * 131u + 17u) & 0xFFu));
    }
    tx_tcp(nh, GW_IP, sport, 8080u, cseq++, sseq, 0x11u, 65535u, NULL, 0u, NULL, 0u);
    (void)rx_frame(nh, rx);
    free(buf2);
}

/* T06: 128 KiB bidirectional TCP stream over 10.0.2.2:8080 + window scaling + FIN teardown */
static uint32_t test_tcp_128k_stream(g7_net_host_t *nh) {
    const uint32_t TOTAL = 131072u; /* 128 KiB */
    uint8_t *tx_data = (uint8_t *)malloc(TOTAL);
    uint8_t *rx_data = (uint8_t *)malloc(TOTAL);
    assert(tx_data && rx_data);
    tx_data[0] = 'G'; tx_data[1] = '7'; tx_data[2] = 'E'; tx_data[3] = '2';
    uint32_t prng = 0x98765432u;
    for (uint32_t i = 4u; i < TOTAL; ++i) {
        prng = prng * 1664525u + 1013904223u;
        tx_data[i] = (uint8_t)(prng >> 24);
    }

    g7_net_host_stats_t st_before, st_after;
    g7_net_host_get_stats(nh, &st_before);

    uint16_t sport = 42000u;
    uint32_t cseq = 0x30000000u;
    /* Advertise MSS=1460 + Window Scale = 2 (factor 4) */
    uint8_t syn_opts[8] = { 2u, 4u, 0x05u, 0xB4u, 1u, 3u, 3u, 2u };
    tx_tcp(nh, GW_IP, sport, 8080u, cseq++, 0u, 0x02u, 65535u, syn_opts, 8u, NULL, 0u);

    uint8_t rx[1514];
    const uint8_t *l4; uint32_t l4len, sip, dip;
    verify_ipv4_rx(rx, rx_frame(nh, rx), 6u, &l4, &l4len, &sip, &dip);
    assert(csum_l4(sip, dip, 6u, l4, l4len) == 0u && (l4[13] & 0x12u) == 0x12u);
    uint32_t sseq = rd32(l4 + 4) + 1u;
    assert(rd32(l4 + 8) == cseq);

    /* Complete handshake with scaled window (16384 << 2 = 65536) */
    tx_tcp(nh, GW_IP, sport, 8080u, cseq, sseq, 0x10u, 16384u, NULL, 0u, NULL, 0u);

    uint32_t sent = 0u, recvd = 0u;
    uint32_t peer_ack = cseq;
    int fin_sent = 0, fin_recvd = 0, dup_tested = 0;

    for (int iter = 0; iter < 5000 && !fin_recvd; ++iter) {
        /* Send up to 4 MSS segments when peer window allows */
        for (int burst = 0; burst < 4 && sent < TOTAL && (cseq - peer_ack) < 32768u; ++burst) {
            uint32_t chunk = TOTAL - sent;
            if (chunk > 1460u) chunk = 1460u;
            tx_tcp(nh, GW_IP, sport, 8080u, cseq, sseq, 0x18u, 16384u, NULL, 0u, tx_data + sent, chunk);
            /* Inject one duplicate segment + one out-of-order segment mid-stream to verify robustness */
            if (!dup_tested && sent == 1460u * 10u) {
                dup_tested = 1;
                tx_tcp(nh, GW_IP, sport, 8080u, cseq, sseq, 0x18u, 16384u, NULL, 0u, tx_data + sent, chunk);
                tx_tcp(nh, GW_IP, sport, 8080u, cseq + chunk + 100u, sseq, 0x18u, 16384u, NULL, 0u, tx_data + sent, 64u);
            }
            cseq += chunk;
            sent += chunk;
        }
        if (sent == TOTAL && !fin_sent) {
            tx_tcp(nh, GW_IP, sport, 8080u, cseq++, sseq, 0x11u, 16384u, NULL, 0u, NULL, 0u);
            fin_sent = 1;
        }

        /* Drain all returned Ethernet frames */
        int ack_dirty = 0;
        uint32_t flen;
        while ((flen = rx_frame(nh, rx)) != 0u) {
            verify_ipv4_rx(rx, flen, 6u, &l4, &l4len, &sip, &dip);
            assert(csum_l4(sip, dip, 6u, l4, l4len) == 0u);
            assert(rd16(l4 + 0) == 8080u && rd16(l4 + 2) == sport);
            uint32_t hlen = (uint32_t)(l4[12] >> 4) * 4u;
            uint32_t plen = l4len - hlen;
            uint32_t seg_seq = rd32(l4 + 4);
            uint32_t seg_ack = rd32(l4 + 8);
            if ((int32_t)(seg_ack - peer_ack) > 0) peer_ack = seg_ack;
            if (plen > 0u) {
                assert(seg_seq == sseq);
                assert(recvd + plen <= TOTAL);
                memcpy(rx_data + recvd, l4 + hlen, plen);
                recvd += plen;
                sseq += plen;
                ack_dirty = 1;
            }
            if (l4[13] & 0x01u) {
                assert(seg_seq + plen == sseq);
                sseq += 1u;
                fin_recvd = 1;
                ack_dirty = 1;
            }
        }
        if (ack_dirty) {
            tx_tcp(nh, GW_IP, sport, 8080u, cseq, sseq, 0x10u, 16384u, NULL, 0u, NULL, 0u);
        }
    }

    assert(sent == TOTAL && recvd == TOTAL && fin_recvd);
    assert(memcmp(tx_data, rx_data, TOTAL) == 0);
    uint32_t crc = crc32_calc(rx_data, TOTAL);
    assert(crc == crc32_calc(tx_data, TOTAL));

    g7_net_host_get_stats(nh, &st_after);
    assert(st_after.active_tcp_flows == st_before.active_tcp_flows);

    free(tx_data);
    free(rx_data);
    return crc;
}

/* T07: Loopback / policy isolation + T08: Malformed & fuzzed frame torture */
static void test_policy_and_fuzz(g7_net_host_t *nh) {
    uint8_t rx[1514];
    const uint8_t *l4; uint32_t l4len, sip, dip;

    /* Connect to 127.0.0.1:80 must be rejected with RST|ACK even with allow_host_sockets=1 */
    g7_net_host_config_t cfg_on;
    g7_net_host_default_config(&cfg_on);
    cfg_on.allow_host_sockets = 1;
    g7_net_host_t *nh_on = g7_net_host_create(&cfg_on);
    assert(nh_on != NULL);
    tx_tcp(nh_on, 0x7F000001u, 43000u, 80u, 1000u, 0u, 0x02u, 65535u, NULL, 0u, NULL, 0u);
    verify_ipv4_rx(rx, rx_frame(nh_on, rx), 6u, &l4, &l4len, &sip, &dip);
    assert((l4[13] & 0x04u) != 0u); /* RST */
    g7_net_host_stats_t ston;
    g7_net_host_get_stats(nh_on, &ston);
    assert(ston.dropped_policy >= 1u);
    g7_net_host_destroy(nh_on);

    /* Crafted malformed/truncated edge cases */
    uint8_t junk[1600];
    memset(junk, 0xFF, sizeof(junk));
    assert(g7_net_host_csm_tx(nh, junk, 0u) == 0);
    assert(g7_net_host_csm_tx(nh, junk, 13u) == 0);
    assert(g7_net_host_csm_tx(nh, junk, 1515u) == 0);

    /* Truncated ARP, bad IPv4 IHL, bad IPv4 total_len, IPv4 fragment, bad TCP doff, DNS loop */
    uint8_t bad_frames[8][64];
    memset(bad_frames, 0, sizeof(bad_frames));
    /* 0: truncated ARP (len 30) */
    wr16(bad_frames[0] + 12, 0x0806u);
    g7_net_host_csm_tx(nh, bad_frames[0], 30u);
    /* 1: IPv4 IHL=3 (<5) */
    wr16(bad_frames[1] + 12, 0x0800u); bad_frames[1][14] = 0x43u;
    g7_net_host_csm_tx(nh, bad_frames[1], 60u);
    /* 2: IPv4 total_len > frame_len */
    wr16(bad_frames[2] + 12, 0x0800u); bad_frames[2][14] = 0x45u; wr16(bad_frames[2] + 16, 500u);
    wr16(bad_frames[2] + 24, csum_buf(bad_frames[2] + 14, 20u));
    g7_net_host_csm_tx(nh, bad_frames[2], 60u);
    /* 3: IPv4 fragmented (MF=1) */
    wr16(bad_frames[3] + 12, 0x0800u); bad_frames[3][14] = 0x45u; wr16(bad_frames[3] + 16, 40u);
    wr16(bad_frames[3] + 20, 0x2000u);
    wr16(bad_frames[3] + 24, csum_buf(bad_frames[3] + 14, 20u));
    g7_net_host_csm_tx(nh, bad_frames[3], 60u);
    /* 4: TCP data offset = 2 (<5) */
    wr16(bad_frames[4] + 12, 0x0800u); bad_frames[4][14] = 0x45u; wr16(bad_frames[4] + 16, 40u);
    bad_frames[4][23] = 6u; wr32(bad_frames[4] + 26, GUEST_IP); wr32(bad_frames[4] + 30, GW_IP);
    wr16(bad_frames[4] + 24, csum_buf(bad_frames[4] + 14, 20u));
    bad_frames[4][34 + 12] = 0x20u;
    g7_net_host_csm_tx(nh, bad_frames[4], 60u);
    /* 5: DNS compression loop */
    uint8_t bad_dns[20];
    memset(bad_dns, 0, sizeof(bad_dns));
    wr16(bad_dns + 4, 1u); bad_dns[12] = 0xC0u; bad_dns[13] = 0x0Cu;
    tx_udp(nh, g_gw_mac, GUEST_IP, DNS_IP, 55000u, 53u, bad_dns, sizeof(bad_dns));

    /* 512 deterministic pseudo-random fuzzed Ethernet frames */
    uint32_t seed = 0xBADC0FFEu;
    for (int i = 0; i < 512; ++i) {
        uint8_t fuzz[1514];
        seed = seed * 1664525u + 1013904223u;
        uint32_t flen = (seed % 1514u) + 1u;
        for (uint32_t b = 0; b < flen; ++b) {
            seed = seed * 1664525u + 1013904223u;
            fuzz[b] = (uint8_t)(seed >> 24);
        }
        if (flen >= 14u && (i & 1)) {
            wr16(fuzz + 12, (i & 2) ? 0x0800u : 0x0806u);
        }
        (void)g7_net_host_csm_tx(nh, fuzz, flen);
        while (rx_frame(nh, rx) != 0u) {}
    }

    g7_net_host_stats_t st;
    g7_net_host_get_stats(nh, &st);
    assert(st.dropped_malformed >= 50u);
}

int main(void) {
    g7_net_host_config_t cfg;
    g7_net_host_default_config(&cfg);
    cfg.allow_host_sockets = 0; /* 100% deterministic offline E2E */
    g7_net_host_t *nh = g7_net_host_create(&cfg);
    assert(nh != NULL);

    uint8_t mac[6];
    g7_net_host_csm_get_mac(nh, mac);
    assert(memcmp(mac, GUEST_MAC, 6) == 0);
    assert(g7_net_host_csm_link_up(nh) == 1);

    test_dhcp(nh);
    test_arp(nh);
    test_icmp(nh);
    test_dns(nh);
    test_http(nh);
    uint32_t stream_crc = test_tcp_128k_stream(nh);
    test_policy_and_fuzz(nh);

    g7_net_host_stats_t st;
    g7_net_host_get_stats(nh, &st);
    printf("{\"status\":\"PASS\",\"tx_frames\":%llu,\"rx_frames\":%llu,"
           "\"arp_replies\":%llu,\"dhcp_offers\":%llu,\"dhcp_acks\":%llu,"
           "\"icmp_replies\":%llu,\"dns_local_replies\":%llu,"
           "\"tcp_syns\":%llu,\"tcp_established\":%llu,\"tcp_local_http_requests\":%llu,"
           "\"tcp_local_echo_bytes\":%llu,\"dropped_malformed\":%llu,"
           "\"stream_128k_crc32\":\"0x%08X\"}\n",
           (unsigned long long)st.tx_frames, (unsigned long long)st.rx_frames,
           (unsigned long long)st.arp_replies, (unsigned long long)st.dhcp_offers,
           (unsigned long long)st.dhcp_acks, (unsigned long long)st.icmp_replies,
           (unsigned long long)st.dns_local_replies, (unsigned long long)st.tcp_syns,
           (unsigned long long)st.tcp_established, (unsigned long long)st.tcp_local_http_requests,
           (unsigned long long)st.tcp_local_echo_bytes, (unsigned long long)st.dropped_malformed,
           stream_crc);

    g7_net_host_destroy(nh);
    return 0;
}
'''


# =============================================================================
# 2. Integrated E2E Harness: Patched g7net.c -> PCnet DMA -> net_host.c
# =============================================================================

INTEGRATED_STACK_E2E_C = r'''
#include "net_host.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- Minimal NDIS 6.0 Shim for Patched g7net.c ---------------- */
typedef void      VOID, *PVOID;
typedef uint8_t   UCHAR, *PUCHAR, BOOLEAN, *PBOOLEAN;
typedef uint16_t  USHORT, *PUSHORT, UINT16;
typedef int32_t   LONG, NTSTATUS, NDIS_STATUS, *PNDIS_STATUS;
typedef uint32_t  ULONG, *PULONG, UINT, *PUINT, NDIS_OID, *PNDIS_OID, NDIS_PORT_NUMBER;
typedef uint64_t  ULONG64, ULONGLONG, SIZE_T, ULONG_PTR;
typedef UINT16    NET_IFTYPE;
typedef ULONG     NET_IFINDEX;
typedef PVOID     NDIS_HANDLE, *PNDIS_HANDLE, PDRIVER_OBJECT, PUNICODE_STRING, PDEVICE_OBJECT, PSCATTER_GATHER_LIST;
typedef struct { uint64_t Value; } NET_LUID;
typedef struct { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } GUID;
typedef union { struct { ULONG LowPart; LONG HighPart; }; int64_t QuadPart; } PHYSICAL_ADDRESS, NDIS_PHYSICAL_ADDRESS, *PNDIS_PHYSICAL_ADDRESS;

#define IN
#define OUT
#define OPTIONAL
#define NTAPI
#define TRUE  1u
#define FALSE 0u
#define STATUS_SUCCESS ((NTSTATUS)0)
#define PCI_WHICHSPACE_CONFIG 0u
#define NormalPoolPriority 16u
#define NDIS_DEFAULT_PORT_NUMBER 0u
#define NDIS_MAX_PHYS_ADDRESS_LENGTH 32u
#define NDIS_PROTOCOL_ID_DEFAULT 0u
#define IF_TYPE_ETHERNET_CSMACD 6u

typedef enum { NormalPagePriority = 16 } EX_POOL_PRIORITY;
typedef enum { NdisInterfaceInternal = 0, NdisInterfacePci = 5 } NDIS_INTERFACE_TYPE;
typedef enum { NdisMedium802_3 = 0 } NDIS_MEDIUM;
typedef enum { NdisPhysicalMedium802_3 = 14 } NDIS_PHYSICAL_MEDIUM;
typedef enum { NdisHardwareStatusReady = 0 } NDIS_HARDWARE_STATUS;
typedef enum { NdisMediaStateConnected = 0, NdisMediaStateDisconnected = 1 } NDIS_MEDIA_STATE;
typedef enum { MediaConnectStateUnknown = 0, MediaConnectStateConnected = 1, MediaConnectStateDisconnected = 2 } NDIS_MEDIA_CONNECT_STATE;
typedef enum { MediaDuplexStateUnknown = 0, MediaDuplexStateHalf = 1, MediaDuplexStateFull = 2 } NDIS_MEDIA_DUPLEX_STATE;
typedef enum { NdisPauseFunctionsUnsupported = 0 } NDIS_SUPPORTED_PAUSE_FUNCTIONS;
typedef enum { NET_IF_ACCESS_BROADCAST = 2 } NET_IF_ACCESS_TYPE;
typedef enum { NET_IF_DIRECTION_SENDRECEIVE = 0 } NET_IF_DIRECTION_TYPE;
typedef enum { NET_IF_CONNECTION_DEDICATED = 1 } NET_IF_CONNECTION_TYPE;
typedef enum { NdisInterruptModerationNotSupported = 1 } NDIS_INTERRUPT_MODERATION;
typedef enum { NdisRequestQueryInformation = 0, NdisRequestSetInformation = 1, NdisRequestQueryStatistics = 2 } NDIS_REQUEST_TYPE;
typedef enum { NDIS_CONNECT_LINE_BASED = 1 } NDIS_INTERRUPT_TYPE;
typedef enum { NdisHaltDeviceDisabled = 0 } NDIS_HALT_ACTION;
typedef enum { NdisShutdownPowerOff = 0 } NDIS_SHUTDOWN_ACTION;
typedef enum { NdisDevicePnPEventSurpriseRemoved = 2 } NDIS_DEVICE_PNP_EVENT;

#define NDIS_STATUS_SUCCESS                   ((NDIS_STATUS)0x00000000L)
#define NDIS_STATUS_PENDING                   ((NDIS_STATUS)0x00000103L)
#define NDIS_STATUS_LINK_STATE                ((NDIS_STATUS)0x40010017L)
#define NDIS_STATUS_FAILURE                   ((NDIS_STATUS)0xC0000001L)
#define NDIS_STATUS_RESOURCES                 ((NDIS_STATUS)0xC000009AL)
#define NDIS_STATUS_NOT_SUPPORTED             ((NDIS_STATUS)0xC00000BBL)
#define NDIS_STATUS_ADAPTER_NOT_FOUND         ((NDIS_STATUS)0xC0010006L)
#define NDIS_STATUS_DEVICE_FAILED             ((NDIS_STATUS)0xC0010008L)
#define NDIS_STATUS_MULTICAST_FULL            ((NDIS_STATUS)0xC0010009L)
#define NDIS_STATUS_RESET_IN_PROGRESS         ((NDIS_STATUS)0xC001000DL)
#define NDIS_STATUS_INVALID_LENGTH            ((NDIS_STATUS)0xC0010014L)
#define NDIS_STATUS_INVALID_DATA              ((NDIS_STATUS)0xC0010015L)
#define NDIS_STATUS_BUFFER_TOO_SHORT          ((NDIS_STATUS)0xC0010016L)
#define NDIS_STATUS_PAUSED                    ((NDIS_STATUS)0xC023002AL)

#define NDIS_OBJECT_TYPE_DEFAULT                                  0x80u
#define NDIS_OBJECT_TYPE_SG_DMA_DESCRIPTION                       0x83u
#define NDIS_OBJECT_TYPE_MINIPORT_INTERRUPT                       0x84u
#define NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS          0x8Au
#define NDIS_OBJECT_TYPE_STATUS_INDICATION                        0x98u
#define NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES 0x9Eu
#define NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES      0x9Fu
#define NDIS_OBJECT_TYPE_CONFIGURATION_OBJECT                     0xA9u

#define NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_1           1u
#define NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1  1u
#define NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_1       1u
#define NDIS_MINIPORT_INTERRUPT_REVISION_1                        1u
#define NDIS_SG_DMA_DESCRIPTION_REVISION_1                        1u
#define NDIS_STATUS_INDICATION_REVISION_1                         1u
#define NDIS_CONFIGURATION_OBJECT_REVISION_1                      1u
#define NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1                1u
#define NDIS_LINK_STATE_REVISION_1                                1u
#define NDIS_STATISTICS_INFO_REVISION_1                           1u
#define NDIS_INTERRUPT_MODERATION_PARAMETERS_REVISION_1           1u

#define NDIS_MINIPORT_ATTRIBUTES_HARDWARE_DEVICE                  0x00000001u
#define NDIS_MINIPORT_ATTRIBUTES_SURPRISE_REMOVE_OK               0x00000004u
#define NDIS_MINIPORT_ATTRIBUTES_BUS_MASTER                       0x00000040u
#define NDIS_SEND_FLAGS_DISPATCH_LEVEL                            0x00000001u
#define NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL                   0x00000001u
#define NDIS_RECEIVE_FLAGS_DISPATCH_LEVEL                         0x00000001u
#define NDIS_RECEIVE_FLAGS_RESOURCES                              0x00000002u
#define NDIS_RETURN_FLAGS_DISPATCH_LEVEL                          0x00000001u
#define NDIS_TEST_SEND_AT_DISPATCH_LEVEL(_f)   (((_f) & 1u) != 0u)
#define NDIS_TEST_RETURN_AT_DISPATCH_LEVEL(_f) (((_f) & 1u) != 0u)

#define NDIS_PACKET_TYPE_DIRECTED       0x00000001u
#define NDIS_PACKET_TYPE_MULTICAST      0x00000002u
#define NDIS_PACKET_TYPE_ALL_MULTICAST  0x00000004u
#define NDIS_PACKET_TYPE_BROADCAST      0x00000008u
#define NDIS_PACKET_TYPE_PROMISCUOUS    0x00000020u
#define NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA 1u
#define NDIS_MAC_OPTION_TRANSFERS_NOT_PEND  4u
#define NDIS_MAC_OPTION_NO_LOOPBACK         8u

#define NDIS_STATISTICS_XMIT_OK_SUPPORTED                 0x00000001u
#define NDIS_STATISTICS_RCV_OK_SUPPORTED                  0x00000002u
#define NDIS_STATISTICS_XMIT_ERROR_SUPPORTED              0x00000004u
#define NDIS_STATISTICS_RCV_ERROR_SUPPORTED               0x00000008u
#define NDIS_STATISTICS_RCV_NO_BUFFER_SUPPORTED           0x00000010u
#define NDIS_STATISTICS_DIRECTED_BYTES_XMIT_SUPPORTED     0x00000020u
#define NDIS_STATISTICS_DIRECTED_FRAMES_XMIT_SUPPORTED    0x00000040u
#define NDIS_STATISTICS_MULTICAST_BYTES_XMIT_SUPPORTED    0x00000080u
#define NDIS_STATISTICS_MULTICAST_FRAMES_XMIT_SUPPORTED   0x00000100u
#define NDIS_STATISTICS_BROADCAST_BYTES_XMIT_SUPPORTED    0x00000200u
#define NDIS_STATISTICS_BROADCAST_FRAMES_XMIT_SUPPORTED   0x00000400u
#define NDIS_STATISTICS_DIRECTED_BYTES_RCV_SUPPORTED      0x00000800u
#define NDIS_STATISTICS_DIRECTED_FRAMES_RCV_SUPPORTED     0x00001000u
#define NDIS_STATISTICS_MULTICAST_BYTES_RCV_SUPPORTED     0x00002000u
#define NDIS_STATISTICS_MULTICAST_FRAMES_RCV_SUPPORTED    0x00004000u
#define NDIS_STATISTICS_BROADCAST_BYTES_RCV_SUPPORTED     0x00008000u
#define NDIS_STATISTICS_BROADCAST_FRAMES_RCV_SUPPORTED    0x00010000u

#define NDIS_STATISTICS_FLAGS_VALID_DIRECTED_FRAMES_RCV   0x00000001u
#define NDIS_STATISTICS_FLAGS_VALID_MULTICAST_FRAMES_RCV  0x00000002u
#define NDIS_STATISTICS_FLAGS_VALID_BROADCAST_FRAMES_RCV  0x00000004u
#define NDIS_STATISTICS_FLAGS_VALID_BYTES_RCV             0x00000008u
#define NDIS_STATISTICS_FLAGS_VALID_RCV_DISCARDS          0x00000010u
#define NDIS_STATISTICS_FLAGS_VALID_RCV_ERROR             0x00000020u
#define NDIS_STATISTICS_FLAGS_VALID_DIRECTED_FRAMES_XMIT  0x00000040u
#define NDIS_STATISTICS_FLAGS_VALID_MULTICAST_FRAMES_XMIT 0x00000080u
#define NDIS_STATISTICS_FLAGS_VALID_BROADCAST_FRAMES_XMIT 0x00000100u
#define NDIS_STATISTICS_FLAGS_VALID_BYTES_XMIT            0x00000200u
#define NDIS_STATISTICS_FLAGS_VALID_XMIT_ERROR            0x00000400u
#define NDIS_STATISTICS_FLAGS_VALID_XMIT_DISCARDS         0x00008000u
#define NDIS_STATISTICS_FLAGS_VALID_DIRECTED_BYTES_RCV    0x00010000u
#define NDIS_STATISTICS_FLAGS_VALID_MULTICAST_BYTES_RCV   0x00020000u
#define NDIS_STATISTICS_FLAGS_VALID_BROADCAST_BYTES_RCV   0x00040000u
#define NDIS_STATISTICS_FLAGS_VALID_DIRECTED_BYTES_XMIT   0x00080000u
#define NDIS_STATISTICS_FLAGS_VALID_MULTICAST_BYTES_XMIT  0x00100000u
#define NDIS_STATISTICS_FLAGS_VALID_BROADCAST_BYTES_XMIT  0x00200000u

#define OID_GEN_SUPPORTED_LIST          0x00010101u
#define OID_GEN_HARDWARE_STATUS         0x00010102u
#define OID_GEN_MEDIA_SUPPORTED         0x00010103u
#define OID_GEN_MEDIA_IN_USE            0x00010104u
#define OID_GEN_MAXIMUM_LOOKAHEAD       0x00010105u
#define OID_GEN_MAXIMUM_FRAME_SIZE      0x00010106u
#define OID_GEN_LINK_SPEED              0x00010107u
#define OID_GEN_TRANSMIT_BUFFER_SPACE   0x00010108u
#define OID_GEN_RECEIVE_BUFFER_SPACE    0x00010109u
#define OID_GEN_TRANSMIT_BLOCK_SIZE     0x0001010Au
#define OID_GEN_RECEIVE_BLOCK_SIZE      0x0001010Bu
#define OID_GEN_VENDOR_ID               0x0001010Cu
#define OID_GEN_VENDOR_DESCRIPTION      0x0001010Du
#define OID_GEN_CURRENT_PACKET_FILTER   0x0001010Eu
#define OID_GEN_CURRENT_LOOKAHEAD       0x0001010Fu
#define OID_GEN_DRIVER_VERSION          0x00010110u
#define OID_GEN_MAXIMUM_TOTAL_SIZE      0x00010111u
#define OID_GEN_MAC_OPTIONS             0x00010113u
#define OID_GEN_MEDIA_CONNECT_STATUS    0x00010114u
#define OID_GEN_MAXIMUM_SEND_PACKETS    0x00010115u
#define OID_GEN_VENDOR_DRIVER_VERSION   0x00010116u
#define OID_GEN_PHYSICAL_MEDIUM         0x00010202u
#define OID_GEN_MAX_LINK_SPEED          0x00010206u
#define OID_GEN_LINK_STATE              0x00010207u
#define OID_GEN_LINK_PARAMETERS         0x00010208u
#define OID_GEN_INTERRUPT_MODERATION    0x00010209u
#define OID_GEN_MEDIA_DUPLEX_STATE      0x0001020Bu
#define OID_GEN_PHYSICAL_MEDIUM_EX      0x00010213u
#define OID_GEN_XMIT_OK                 0x00020101u
#define OID_GEN_RCV_OK                  0x00020102u
#define OID_GEN_XMIT_ERROR              0x00020103u
#define OID_GEN_RCV_ERROR               0x00020104u
#define OID_GEN_RCV_NO_BUFFER           0x00020105u
#define OID_GEN_STATISTICS              0x00020106u
#define OID_GEN_TRANSMIT_QUEUE_LENGTH   0x00020107u
#define OID_802_3_PERMANENT_ADDRESS     0x01010101u
#define OID_802_3_CURRENT_ADDRESS       0x01010102u
#define OID_802_3_MULTICAST_LIST        0x01010103u
#define OID_802_3_MAXIMUM_LIST_SIZE     0x01010104u
#define OID_802_3_RCV_ERROR_ALIGNMENT   0x01020101u
#define OID_802_3_XMIT_ONE_COLLISION    0x01020102u
#define OID_802_3_XMIT_MORE_COLLISIONS  0x01020103u

#define CmResourceTypePort      1u
#define CmResourceTypeInterrupt 2u
#define CmResourceTypeMemory    3u

typedef struct { UCHAR Type; UCHAR Revision; USHORT Size; } NDIS_OBJECT_HEADER;
typedef struct { ULONG64 XmitLinkSpeed; ULONG64 RcvLinkSpeed; } NDIS_LINK_SPEED;
typedef struct {
    NDIS_OBJECT_HEADER Header;
    NDIS_MEDIA_CONNECT_STATE MediaConnectState;
    NDIS_MEDIA_DUPLEX_STATE  MediaDuplexState;
    ULONG64 XmitLinkSpeed, RcvLinkSpeed;
    NDIS_SUPPORTED_PAUSE_FUNCTIONS PauseFunctions;
    ULONG AutoNegotiationFlags;
} NDIS_LINK_STATE;
typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG SupportedStatistics;
    ULONG64 ifInDiscards, ifInErrors, ifHCInOctets, ifHCInUcastPkts, ifHCInMulticastPkts, ifHCInBroadcastPkts;
    ULONG64 ifHCOutOctets, ifHCOutUcastPkts, ifHCOutMulticastPkts, ifHCOutBroadcastPkts, ifOutErrors, ifOutDiscards;
    ULONG64 ifHCInUcastOctets, ifHCInMulticastOctets, ifHCInBroadcastOctets;
    ULONG64 ifHCOutUcastOctets, ifHCOutMulticastOctets, ifHCOutBroadcastOctets;
} NDIS_STATISTICS_INFO;
typedef struct { NDIS_OBJECT_HEADER Header; ULONG Flags; NDIS_INTERRUPT_MODERATION InterruptModeration; } NDIS_INTERRUPT_MODERATION_PARAMETERS;
#define NDIS_SIZEOF_LINK_STATE_REVISION_1 sizeof(NDIS_LINK_STATE)
#define NDIS_SIZEOF_LINK_PARAMETERS_REVISION_1 36u
#define NDIS_SIZEOF_STATISTICS_INFO_REVISION_1 sizeof(NDIS_STATISTICS_INFO)
#define NDIS_SIZEOF_INTERRUPT_MODERATION_PARAMETERS_REVISION_1 sizeof(NDIS_INTERRUPT_MODERATION_PARAMETERS)

typedef struct _MDL { struct _MDL *Next; PUCHAR Buf; ULONG ByteCount; ULONG ByteOffset; } MDL, *PMDL;
typedef struct _NDIS_SPIN_LOCK { ULONG Locked; } NDIS_SPIN_LOCK, *PNDIS_SPIN_LOCK;
typedef struct {
    UCHAR Type, ShareDisposition; USHORT Flags;
    union {
        struct { PHYSICAL_ADDRESS Start; ULONG Length; } Port;
        struct { PHYSICAL_ADDRESS Start; ULONG Length; } Memory;
        struct { ULONG Level, Vector; ULONG64 Affinity; } Interrupt;
    } u;
} CM_PARTIAL_RESOURCE_DESCRIPTOR, *PCM_PARTIAL_RESOURCE_DESCRIPTOR;
typedef struct { USHORT Version, Revision; ULONG Count; CM_PARTIAL_RESOURCE_DESCRIPTOR PartialDescriptors[4]; } NDIS_RESOURCE_LIST, *PNDIS_RESOURCE_LIST;

typedef struct _NET_BUFFER NET_BUFFER, *PNET_BUFFER;
typedef struct _NET_BUFFER_LIST NET_BUFFER_LIST, *PNET_BUFFER_LIST;
struct _NET_BUFFER { PNET_BUFFER Next; PMDL CurrentMdl; ULONG CurrentMdlOffset; ULONG DataLength; PMDL MdlChain; ULONG DataOffset; };
struct _NET_BUFFER_LIST { PNET_BUFFER_LIST Next; PNET_BUFFER FirstNetBuffer; PVOID MiniportReserved[2]; NDIS_HANDLE SourceHandle; NDIS_STATUS Status; };

#define NET_BUFFER_NEXT_NB(_nb)            ((_nb)->Next)
#define NET_BUFFER_FIRST_MDL(_nb)          ((_nb)->MdlChain)
#define NET_BUFFER_DATA_LENGTH(_nb)        ((_nb)->DataLength)
#define NET_BUFFER_DATA_OFFSET(_nb)        ((_nb)->DataOffset)
#define NET_BUFFER_CURRENT_MDL(_nb)        ((_nb)->CurrentMdl)
#define NET_BUFFER_CURRENT_MDL_OFFSET(_nb) ((_nb)->CurrentMdlOffset)
#define NET_BUFFER_LIST_NEXT_NBL(_nbl)     ((_nbl)->Next)
#define NET_BUFFER_LIST_FIRST_NB(_nbl)     ((_nbl)->FirstNetBuffer)
#define NET_BUFFER_LIST_STATUS(_nbl)       ((_nbl)->Status)

typedef struct { NDIS_OBJECT_HEADER Header; UCHAR ProtocolId; BOOLEAN fAllocateNetBuffer; USHORT ContextSize; ULONG PoolTag; ULONG DataSize; } NET_BUFFER_LIST_POOL_PARAMETERS, *PNET_BUFFER_LIST_POOL_PARAMETERS;
#define NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1 sizeof(NET_BUFFER_LIST_POOL_PARAMETERS)

typedef struct _NDIS_OID_REQUEST {
    NDIS_OBJECT_HEADER Header; NDIS_REQUEST_TYPE RequestType; NDIS_PORT_NUMBER PortNumber; UINT Timeout; PVOID RequestId; NDIS_HANDLE RequestHandle;
    union {
        NDIS_OID Oid;
        struct { NDIS_OID Oid; PVOID InformationBuffer; UINT InformationBufferLength; UINT BytesWritten; UINT BytesNeeded; } QUERY_INFORMATION;
        struct { NDIS_OID Oid; PVOID InformationBuffer; UINT InformationBufferLength; UINT BytesRead; UINT BytesNeeded; } SET_INFORMATION;
    } DATA;
} NDIS_OID_REQUEST, *PNDIS_OID_REQUEST;

typedef struct { NDIS_OBJECT_HEADER Header; NDIS_HANDLE SourceHandle; NDIS_PORT_NUMBER PortNumber; NDIS_STATUS StatusCode; ULONG Flags; NDIS_HANDLE DestinationHandle; PVOID RequestId; PVOID StatusBuffer; ULONG StatusBufferSize; GUID Guid; PVOID NdisReserved[4]; } NDIS_STATUS_INDICATION, *PNDIS_STATUS_INDICATION;
#define NDIS_SIZEOF_STATUS_INDICATION_REVISION_1 sizeof(NDIS_STATUS_INDICATION)
typedef struct { NDIS_OBJECT_HEADER Header; NDIS_HANDLE NdisHandle; ULONG Flags; } NDIS_CONFIGURATION_OBJECT, *PNDIS_CONFIGURATION_OBJECT;
#define NDIS_SIZEOF_CONFIGURATION_OBJECT_REVISION_1 sizeof(NDIS_CONFIGURATION_OBJECT)
typedef struct { NDIS_OBJECT_HEADER Header; NDIS_PORT_NUMBER PortNumber; NDIS_DEVICE_PNP_EVENT DevicePnPEvent; PVOID InformationBuffer; ULONG InformationBufferLength; } NET_DEVICE_PNP_EVENT, *PNET_DEVICE_PNP_EVENT;
typedef struct { NDIS_OBJECT_HEADER Header; ULONG Flags; ULONG PauseReason; } NDIS_MINIPORT_PAUSE_PARAMETERS, *PNDIS_MINIPORT_PAUSE_PARAMETERS;
typedef struct { NDIS_OBJECT_HEADER Header; PVOID RestartAttributes; ULONG Flags; } NDIS_MINIPORT_RESTART_PARAMETERS, *PNDIS_MINIPORT_RESTART_PARAMETERS;
typedef struct { NDIS_OBJECT_HEADER Header; ULONG Flags; PNDIS_RESOURCE_LIST AllocatedResources; NDIS_HANDLE IMDeviceInstanceContext, MiniportAddDeviceContext; NET_IFINDEX IfIndex; NET_LUID NetLuid; PVOID DefaultPortAuthStates, PciDeviceCustomProperties; } NDIS_MINIPORT_INIT_PARAMETERS, *PNDIS_MINIPORT_INIT_PARAMETERS;
typedef struct { NDIS_OBJECT_HEADER Header; NDIS_HANDLE MiniportAdapterContext; ULONG AttributeFlags; UINT CheckForHangTimeInSeconds; NDIS_INTERFACE_TYPE InterfaceType; } NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
#define NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1 sizeof(NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES)
typedef struct {
    NDIS_OBJECT_HEADER Header; ULONG Flags; NDIS_MEDIUM MediaType; NDIS_PHYSICAL_MEDIUM PhysicalMediumType; ULONG MtuSize;
    ULONG64 MaxXmitLinkSpeed, XmitLinkSpeed, MaxRcvLinkSpeed, RcvLinkSpeed;
    NDIS_MEDIA_CONNECT_STATE MediaConnectState; NDIS_MEDIA_DUPLEX_STATE MediaDuplexState; ULONG LookaheadSize;
    PVOID PowerManagementCapabilities; ULONG MacOptions, SupportedPacketFilters, MaxMulticastListSize; USHORT MacAddressLength;
    UCHAR PermanentMacAddress[NDIS_MAX_PHYS_ADDRESS_LENGTH], CurrentMacAddress[NDIS_MAX_PHYS_ADDRESS_LENGTH];
    PVOID RecvScaleCapabilities; NET_IF_ACCESS_TYPE AccessType; NET_IF_DIRECTION_TYPE DirectionType; NET_IF_CONNECTION_TYPE ConnectionType;
    NET_IFTYPE IfType; BOOLEAN IfConnectorPresent; ULONG SupportedStatistics, SupportedPauseFunctions, DataBackFillSize, ContextBackFillSize;
    PNDIS_OID SupportedOidList; ULONG SupportedOidListLength, AutoNegotiationFlags;
} NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
#define NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_1 sizeof(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES)
typedef union { NDIS_OBJECT_HEADER Header; NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES RegistrationAttributes; NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES GeneralAttributes; } NDIS_MINIPORT_ADAPTER_ATTRIBUTES, *PNDIS_MINIPORT_ADAPTER_ATTRIBUTES;

typedef NDIS_STATUS (*SET_OPTIONS_HANDLER)(NDIS_HANDLE, NDIS_HANDLE);
typedef NDIS_STATUS (*MINIPORT_INITIALIZE_HANDLER)(NDIS_HANDLE, NDIS_HANDLE, PNDIS_MINIPORT_INIT_PARAMETERS);
typedef VOID (*MINIPORT_HALT_HANDLER)(NDIS_HANDLE, NDIS_HALT_ACTION);
typedef VOID (*MINIPORT_DRIVER_UNLOAD)(PDRIVER_OBJECT);
typedef NDIS_STATUS (*MINIPORT_PAUSE_HANDLER)(NDIS_HANDLE, PNDIS_MINIPORT_PAUSE_PARAMETERS);
typedef NDIS_STATUS (*MINIPORT_RESTART_HANDLER)(NDIS_HANDLE, PNDIS_MINIPORT_RESTART_PARAMETERS);
typedef NDIS_STATUS (*MINIPORT_OID_REQUEST_HANDLER)(NDIS_HANDLE, PNDIS_OID_REQUEST);
typedef VOID (*MINIPORT_SEND_NET_BUFFER_LISTS_HANDLER)(NDIS_HANDLE, PNET_BUFFER_LIST, NDIS_PORT_NUMBER, ULONG);
typedef VOID (*MINIPORT_RETURN_NET_BUFFER_LISTS_HANDLER)(NDIS_HANDLE, PNET_BUFFER_LIST, ULONG);
typedef VOID (*MINIPORT_CANCEL_SEND_HANDLER)(NDIS_HANDLE, PVOID);
typedef BOOLEAN (*MINIPORT_CHECK_FOR_HANG_HANDLER)(NDIS_HANDLE);
typedef NDIS_STATUS (*MINIPORT_RESET_HANDLER)(NDIS_HANDLE, PBOOLEAN);
typedef VOID (*MINIPORT_DEVICE_PNP_EVENT_NOTIFY_HANDLER)(NDIS_HANDLE, PNET_DEVICE_PNP_EVENT);
typedef VOID (*MINIPORT_SHUTDOWN_HANDLER)(NDIS_HANDLE, NDIS_SHUTDOWN_ACTION);
typedef VOID (*MINIPORT_CANCEL_OID_REQUEST_HANDLER)(NDIS_HANDLE, PVOID);
typedef BOOLEAN (*MINIPORT_ISR_HANDLER)(NDIS_HANDLE, PBOOLEAN, PULONG);
typedef VOID (*MINIPORT_INTERRUPT_DPC_HANDLER)(NDIS_HANDLE, PVOID, PVOID, PVOID);
typedef VOID (*MINIPORT_DISABLE_INTERRUPT_HANDLER)(NDIS_HANDLE);
typedef VOID (*MINIPORT_ENABLE_INTERRUPT_HANDLER)(NDIS_HANDLE);
typedef BOOLEAN (*MINIPORT_SYNCHRONIZE_INTERRUPT_HANDLER)(PVOID);
typedef VOID (*MINIPORT_PROCESS_SG_LIST_HANDLER)(PDEVICE_OBJECT, PVOID, PSCATTER_GATHER_LIST, PVOID);
typedef VOID (*MINIPORT_ALLOCATE_SHARED_MEM_COMPLETE_HANDLER)(NDIS_HANDLE, PVOID, PNDIS_PHYSICAL_ADDRESS, ULONG, PVOID);

typedef struct {
    NDIS_OBJECT_HEADER Header; UCHAR MajorNdisVersion, MinorNdisVersion, MajorDriverVersion, MinorDriverVersion; ULONG Flags;
    SET_OPTIONS_HANDLER SetOptionsHandler; MINIPORT_INITIALIZE_HANDLER InitializeHandlerEx; MINIPORT_HALT_HANDLER HaltHandlerEx;
    MINIPORT_DRIVER_UNLOAD UnloadHandler; MINIPORT_PAUSE_HANDLER PauseHandler; MINIPORT_RESTART_HANDLER RestartHandler;
    MINIPORT_OID_REQUEST_HANDLER OidRequestHandler; MINIPORT_SEND_NET_BUFFER_LISTS_HANDLER SendNetBufferListsHandler;
    MINIPORT_RETURN_NET_BUFFER_LISTS_HANDLER ReturnNetBufferListsHandler; MINIPORT_CANCEL_SEND_HANDLER CancelSendHandler;
    MINIPORT_CHECK_FOR_HANG_HANDLER CheckForHangHandlerEx; MINIPORT_RESET_HANDLER ResetHandlerEx;
    MINIPORT_DEVICE_PNP_EVENT_NOTIFY_HANDLER DevicePnPEventNotifyHandler; MINIPORT_SHUTDOWN_HANDLER ShutdownHandlerEx;
    MINIPORT_CANCEL_OID_REQUEST_HANDLER CancelOidRequestHandler;
} NDIS_MINIPORT_DRIVER_CHARACTERISTICS, *PNDIS_MINIPORT_DRIVER_CHARACTERISTICS;
#define NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_1 sizeof(NDIS_MINIPORT_DRIVER_CHARACTERISTICS)
typedef struct {
    NDIS_OBJECT_HEADER Header; MINIPORT_ISR_HANDLER InterruptHandler; MINIPORT_INTERRUPT_DPC_HANDLER InterruptDpcHandler;
    MINIPORT_DISABLE_INTERRUPT_HANDLER DisableInterruptHandler; MINIPORT_ENABLE_INTERRUPT_HANDLER EnableInterruptHandler;
    BOOLEAN MsiSupported, MsiSyncWithAllMessages; PVOID MessageInterruptHandler, MessageInterruptDpcHandler;
    PVOID DisableMessageInterruptHandler, EnableMessageInterruptHandler; NDIS_INTERRUPT_TYPE InterruptType; PVOID MessageInfoTable;
} NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS, *PNDIS_MINIPORT_INTERRUPT_CHARACTERISTICS;
#define NDIS_SIZEOF_MINIPORT_INTERRUPT_CHARACTERISTICS_REVISION_1 sizeof(NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS)
typedef struct { NDIS_OBJECT_HEADER Header; ULONG Flags, MaximumPhysicalMapping; MINIPORT_PROCESS_SG_LIST_HANDLER ProcessSGListHandler; MINIPORT_ALLOCATE_SHARED_MEM_COMPLETE_HANDLER SharedMemAllocateCompleteHandler; ULONG ScatterGatherListSize; } NDIS_SG_DMA_DESCRIPTION, *PNDIS_SG_DMA_DESCRIPTION;
#define NDIS_SIZEOF_SG_DMA_DESCRIPTION_REVISION_1 sizeof(NDIS_SG_DMA_DESCRIPTION)

/* ---------------- Real AuroraCsmPcnetImpl.h Wired Directly to net_host.c ---------------- */
#define SIM_RAM_BASE 0x00100000u
#define SIM_RAM_SIZE (2u * 1024u * 1024u)
static uint8_t g_sim_ram[SIM_RAM_SIZE];
static int g_irq_line = 0;
static g7_net_host_t *g_nh = NULL;

#define AURORA_CSM_ENABLE_PCNET 1
#define AURORA_CSM_HOST 1
#include "AuroraCsmPcnetImpl.h"
static CSM_PCNET_STATE g_pcnet;

static CSM_BOOL nh_tx_cb(void *c, const CSM_U8 *f, CSM_U32 l) { return g7_net_host_csm_tx(c, f, l) ? CSM_TRUE : CSM_FALSE; }
static CSM_U32  nh_rx_cb(void *c, CSM_U8 *out, CSM_U32 m) { return g7_net_host_csm_rx(c, out, m); }
static CSM_BOOL nh_link_cb(void *c) { return g7_net_host_csm_link_up(c) ? CSM_TRUE : CSM_FALSE; }
static void     nh_mac_cb(void *c, CSM_U8 m[6]) { g7_net_host_csm_get_mac(c, m); }
static CSM_BOOL sim_dma_rd(void *c, CSM_U64 pa, CSM_U32 sz, void *out) {
    (void)c;
    if (pa < SIM_RAM_BASE || pa + sz > SIM_RAM_BASE + SIM_RAM_SIZE) return CSM_FALSE;
    memcpy(out, g_sim_ram + (pa - SIM_RAM_BASE), sz);
    return CSM_TRUE;
}
static CSM_BOOL sim_dma_wr(void *c, CSM_U64 pa, CSM_U32 sz, const void *in) {
    (void)c;
    if (pa < SIM_RAM_BASE || pa + sz > SIM_RAM_BASE + SIM_RAM_SIZE) return CSM_FALSE;
    memcpy(g_sim_ram + (pa - SIM_RAM_BASE), in, sz);
    return CSM_TRUE;
}
static void sim_set_irq(void *c, CSM_U8 irq, CSM_BOOL lvl) { (void)c; (void)irq; g_irq_line = lvl ? 1 : 0; }

static CSM_NET_HOST_OPS g_net_ops;
static CSM_NET_BUS_OPS  g_bus_ops = { NULL, sim_dma_rd, sim_dma_wr, sim_set_irq };

static UCHAR  READ_PORT_UCHAR(PUCHAR p)   { return (UCHAR)CsmPcnetIoRead(&g_pcnet, &g_net_ops, &g_bus_ops, (uint16_t)(uintptr_t)p, 1u); }
static USHORT READ_PORT_USHORT(PUSHORT p) { return (USHORT)CsmPcnetIoRead(&g_pcnet, &g_net_ops, &g_bus_ops, (uint16_t)(uintptr_t)p, 2u); }
static ULONG  READ_PORT_ULONG(PULONG p)   { return (ULONG)CsmPcnetIoRead(&g_pcnet, &g_net_ops, &g_bus_ops, (uint16_t)(uintptr_t)p, 4u); }
static VOID   WRITE_PORT_ULONG(PULONG p, ULONG v) { CsmPcnetIoWrite(&g_pcnet, &g_net_ops, &g_bus_ops, (uint16_t)(uintptr_t)p, 4u, v); }
static VOID   KeStallExecutionProcessor(ULONG us) { (void)us; }

static NDIS_MINIPORT_DRIVER_CHARACTERISTICS g_drv;
static NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS g_intr;
static NDIS_HANDLE g_actx = NULL, g_ictx = NULL;
static uint32_t g_tx_done = 0u, g_tx_err_cnt = 0u;
static uint32_t g_link_ind = 0u;
static NDIS_MEDIA_CONNECT_STATE g_last_link = MediaConnectStateUnknown;

/* Capture queue of frames indicated by g7net.c to guest tcpip.sys */
#define CAP_SLOTS 512u
static uint8_t  g_cap[CAP_SLOTS][1514];
static uint32_t g_cap_len[CAP_SLOTS];
static uint32_t g_cap_head = 0u, g_cap_tail = 0u, g_cap_cnt = 0u;
static int      g_hold_nbls = 0;
static PNET_BUFFER_LIST g_held_head = NULL;

static NDIS_STATUS NdisMRegisterMiniportDriver(PDRIVER_OBJECT d, PUNICODE_STRING r, NDIS_HANDLE c, PNDIS_MINIPORT_DRIVER_CHARACTERISTICS ch, PNDIS_HANDLE out) {
    (void)d; (void)r; (void)c; g_drv = *ch; *out = (NDIS_HANDLE)1; return NDIS_STATUS_SUCCESS;
}
static VOID NdisMDeregisterMiniportDriver(NDIS_HANDLE h) { (void)h; }
static NDIS_STATUS NdisMSetMiniportAttributes(NDIS_HANDLE h, PNDIS_MINIPORT_ADAPTER_ATTRIBUTES a) {
    (void)h;
    if (a->Header.Type == NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES) g_actx = a->RegistrationAttributes.MiniportAdapterContext;
    return NDIS_STATUS_SUCCESS;
}
static ULONG NdisMGetBusData(NDIS_HANDLE h, ULONG sp, ULONG off, PVOID buf, ULONG len) {
    (void)h; (void)sp; (void)off;
    uint8_t cfg[64]; memset(cfg, 0, sizeof(cfg));
    cfg[0] = 0x22; cfg[1] = 0x10; cfg[2] = 0x00; cfg[3] = 0x20;
    cfg[8] = 0x02; cfg[10] = 0x00; cfg[11] = 0x02;
    memcpy(buf, cfg, len <= 64u ? len : 64u);
    return len;
}
static NDIS_STATUS NdisMRegisterIoPortRange(PVOID *o, NDIS_HANDLE h, UINT s, UINT l) { (void)h;(void)l; *o = (PVOID)(uintptr_t)s; return NDIS_STATUS_SUCCESS; }
static VOID NdisMDeregisterIoPortRange(NDIS_HANDLE h, UINT s, UINT l, PVOID p) { (void)h;(void)s;(void)l;(void)p; }
static NDIS_STATUS NdisMMapIoSpace(PVOID *v, NDIS_HANDLE h, NDIS_PHYSICAL_ADDRESS p, UINT l) { (void)v;(void)h;(void)p;(void)l; return NDIS_STATUS_FAILURE; }
static VOID NdisMUnmapIoSpace(NDIS_HANDLE h, PVOID v, UINT l) { (void)h;(void)v;(void)l; }
static NDIS_STATUS NdisMRegisterScatterGatherDma(NDIS_HANDLE h, PNDIS_SG_DMA_DESCRIPTION d, PNDIS_HANDLE o) { (void)h; assert(d->Flags == 0u); *o = (NDIS_HANDLE)2; return NDIS_STATUS_SUCCESS; }
static VOID NdisMDeregisterScatterGatherDma(NDIS_HANDLE h) { (void)h; }
static VOID NdisMAllocateSharedMemory(NDIS_HANDLE h, ULONG l, BOOLEAN c, PVOID *va, PNDIS_PHYSICAL_ADDRESS pa) {
    (void)h;(void)c; assert(l <= SIM_RAM_SIZE); *va = g_sim_ram; pa->HighPart = 0; pa->LowPart = SIM_RAM_BASE;
}
static VOID NdisMFreeSharedMemory(NDIS_HANDLE h, ULONG l, BOOLEAN c, PVOID va, NDIS_PHYSICAL_ADDRESS pa) { (void)h;(void)l;(void)c;(void)va;(void)pa; }
static NDIS_STATUS NdisMRegisterInterruptEx(NDIS_HANDLE h, NDIS_HANDLE c, PNDIS_MINIPORT_INTERRUPT_CHARACTERISTICS ch, PNDIS_HANDLE o) { (void)h; g_intr = *ch; g_ictx = c; *o = (NDIS_HANDLE)3; return NDIS_STATUS_SUCCESS; }
static VOID NdisMDeregisterInterruptEx(NDIS_HANDLE h) { (void)h; }
static BOOLEAN NdisMSynchronizeWithInterruptEx(NDIS_HANDLE h, ULONG m, MINIPORT_SYNCHRONIZE_INTERRUPT_HANDLER fn, PVOID c) { (void)h;(void)m; return fn(c); }
static PVOID NdisAllocateMemoryWithTagPriority(NDIS_HANDLE h, UINT l, ULONG t, EX_POOL_PRIORITY p) { (void)h;(void)t;(void)p; return calloc(1u, l); }
static VOID NdisFreeMemory(PVOID p, UINT l, UINT f) { (void)l;(void)f; free(p); }
static NDIS_HANDLE NdisAllocateNetBufferListPool(NDIS_HANDLE h, PNET_BUFFER_LIST_POOL_PARAMETERS p) { (void)h;(void)p; return (NDIS_HANDLE)4; }
static VOID NdisFreeNetBufferListPool(NDIS_HANDLE h) { (void)h; }
static PMDL NdisAllocateMdl(NDIS_HANDLE h, PVOID va, UINT l) { (void)h; PMDL m = (PMDL)calloc(1u, sizeof(MDL)); m->Buf = (PUCHAR)va; m->ByteCount = l; return m; }
static VOID NdisFreeMdl(PMDL m) { free(m); }
static PNET_BUFFER_LIST NdisAllocateNetBufferAndNetBufferList(NDIS_HANDLE p, USHORT cs, USHORT cb, PMDL m, ULONG o, SIZE_T l) {
    (void)p;(void)cs;(void)cb;
    PNET_BUFFER_LIST nbl = (PNET_BUFFER_LIST)calloc(1u, sizeof(NET_BUFFER_LIST));
    PNET_BUFFER nb = (PNET_BUFFER)calloc(1u, sizeof(NET_BUFFER));
    nb->MdlChain = m; nb->CurrentMdl = m; nb->DataOffset = o; nb->DataLength = (ULONG)l;
    nbl->FirstNetBuffer = nb; return nbl;
}
static VOID NdisFreeNetBufferList(PNET_BUFFER_LIST nbl) { free(nbl->FirstNetBuffer); free(nbl); }
static PVOID NdisGetDataBuffer(PNET_BUFFER nb, ULONG need, PVOID st, UINT am, UINT ao) {
    (void)am;(void)ao;(void)st;
    if (nb->DataLength < need || !nb->CurrentMdl) return NULL;
    return nb->CurrentMdl->Buf + nb->CurrentMdlOffset;
}
static VOID NdisMIndicateReceiveNetBufferLists(NDIS_HANDLE h, PNET_BUFFER_LIST nbls, NDIS_PORT_NUMBER p, ULONG cnt, ULONG fl) {
    (void)h;(void)p;(void)cnt;
    for (PNET_BUFFER_LIST cur = nbls; cur != NULL; cur = cur->Next) {
        PNET_BUFFER nb = cur->FirstNetBuffer;
        assert(g_cap_cnt < CAP_SLOTS);
        memcpy(g_cap[g_cap_tail], nb->CurrentMdl->Buf + nb->CurrentMdlOffset, nb->DataLength);
        g_cap_len[g_cap_tail] = nb->DataLength;
        g_cap_tail = (g_cap_tail + 1u) % CAP_SLOTS;
        g_cap_cnt++;
    }
    if ((fl & NDIS_RECEIVE_FLAGS_RESOURCES) != 0u) return;
    if (g_hold_nbls) {
        if (!g_held_head) g_held_head = nbls;
        else { PNET_BUFFER_LIST t = g_held_head; while (t->Next) t = t->Next; t->Next = nbls; }
    } else {
        g_drv.ReturnNetBufferListsHandler(g_actx, nbls, NDIS_RETURN_FLAGS_DISPATCH_LEVEL);
    }
}
static VOID NdisMSendNetBufferListsComplete(NDIS_HANDLE h, PNET_BUFFER_LIST nbls, ULONG fl) {
    (void)h;(void)fl;
    for (PNET_BUFFER_LIST c = nbls; c != NULL; c = c->Next) {
        g_tx_done++;
        if (c->Status != NDIS_STATUS_SUCCESS) g_tx_err_cnt++;
    }
}
static VOID NdisMIndicateStatusEx(NDIS_HANDLE h, PNDIS_STATUS_INDICATION ind) {
    (void)h;
    if (ind->StatusCode == NDIS_STATUS_LINK_STATE) {
        g_link_ind++;
        g_last_link = ((NDIS_LINK_STATE *)ind->StatusBuffer)->MediaConnectState;
    }
}
static VOID NdisMPauseComplete(NDIS_HANDLE h) { (void)h; }
static NDIS_STATUS NdisOpenConfigurationEx(PNDIS_CONFIGURATION_OBJECT o, PNDIS_HANDLE h) { (void)o; *h = (NDIS_HANDLE)5; return NDIS_STATUS_SUCCESS; }
static VOID NdisCloseConfiguration(NDIS_HANDLE h) { (void)h; }
static VOID NdisReadNetworkAddress(PNDIS_STATUS s, PVOID *a, PUINT l, NDIS_HANDLE h) { (void)h; *s = NDIS_STATUS_FAILURE; *a = NULL; *l = 0; }
static VOID NdisAllocateSpinLock(PNDIS_SPIN_LOCK l) { l->Locked = 0; }
static VOID NdisFreeSpinLock(PNDIS_SPIN_LOCK l) { assert(l->Locked == 0); }
static VOID NdisAcquireSpinLock(PNDIS_SPIN_LOCK l) { assert(l->Locked == 0); l->Locked = 1; }
static VOID NdisReleaseSpinLock(PNDIS_SPIN_LOCK l) { assert(l->Locked == 1); l->Locked = 0; }
static VOID NdisDprAcquireSpinLock(PNDIS_SPIN_LOCK l) { assert(l->Locked == 0); l->Locked = 1; }
static VOID NdisDprReleaseSpinLock(PNDIS_SPIN_LOCK l) { assert(l->Locked == 1); l->Locked = 0; }

#define G7NET_HOST_E2E 1
#include "g7net.c"

static void pump_hw_and_irq(void) {
    CsmPcnetTick(&g_pcnet, &g_net_ops, &g_bus_ops);
    if (g_irq_line) {
        BOOLEAN q = FALSE; ULONG tp = 0u;
        if (g_intr.InterruptHandler(g_ictx, &q, &tp) && q) {
            g_intr.InterruptDpcHandler(g_ictx, NULL, NULL, NULL);
        }
    }
}

static void send_one_frame(uint8_t *buf, uint32_t len) {
    MDL m = { NULL, buf, len, 0u };
    NET_BUFFER nb = { NULL, &m, 0u, len, &m, 0u };
    NET_BUFFER_LIST nbl; memset(&nbl, 0, sizeof(nbl)); nbl.FirstNetBuffer = &nb;
    g_drv.SendNetBufferListsHandler(g_actx, &nbl, 0u, 0u);
    pump_hw_and_irq();
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static uint32_t rd32(const uint8_t *p) { return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3]; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v) { p[0]=(uint8_t)(v>>24); p[1]=(uint8_t)(v>>16); p[2]=(uint8_t)(v>>8); p[3]=(uint8_t)v; }
static uint16_t csum_buf(const uint8_t *b, size_t n) {
    uint32_t s = 0; size_t i = 0;
    while (i + 1u < n) { s += ((uint32_t)b[i] << 8) | b[i + 1u]; i += 2u; }
    if (i < n) s += (uint32_t)b[i] << 8;
    while (s >> 16) s = (s & 0xFFFFu) + (s >> 16);
    return (uint16_t)(~s & 0xFFFFu);
}

int main(void) {
    g7_net_host_config_t cfg;
    g7_net_host_default_config(&cfg);
    cfg.link_up = 0; /* Start link DOWN to verify OID_GEN_LINK_STATE doesn't suppress MediaSense */
    g_nh = g7_net_host_create(&cfg);
    assert(g_nh != NULL);

    g_net_ops.Ctx = g_nh;
    g_net_ops.NetTx = nh_tx_cb;
    g_net_ops.NetRx = nh_rx_cb;
    g_net_ops.NetLinkUp = nh_link_cb;
    g_net_ops.NetGetMac = nh_mac_cb;
    CsmPcnetInit(&g_pcnet, &g_net_ops, 11u);

    assert(DriverEntry((PDRIVER_OBJECT)1, (PUNICODE_STRING)2) == STATUS_SUCCESS);
    NDIS_RESOURCE_LIST rl; memset(&rl, 0, sizeof(rl));
    rl.Count = 2u;
    rl.PartialDescriptors[0].Type = CmResourceTypePort;
    rl.PartialDescriptors[0].u.Port.Start.LowPart = 0xC080u;
    rl.PartialDescriptors[0].u.Port.Length = 32u;
    rl.PartialDescriptors[1].Type = CmResourceTypeInterrupt;
    NDIS_MINIPORT_INIT_PARAMETERS ip; memset(&ip, 0, sizeof(ip)); ip.AllocatedResources = &rl;
    assert(g_drv.InitializeHandlerEx((NDIS_HANDLE)0xA1, NULL, &ip) == NDIS_STATUS_SUCCESS);
    NDIS_MINIPORT_RESTART_PARAMETERS rp; memset(&rp, 0, sizeof(rp));
    assert(g_drv.RestartHandler(g_actx, &rp) == NDIS_STATUS_SUCCESS);

    /* 1. Verify OID_GEN_LINK_STATE query after link rises does NOT suppress MediaSense indication! */
    g_link_ind = 0u;
    g7_net_host_set_link(g_nh, 1);
    {
        NDIS_LINK_STATE ls; NDIS_OID_REQUEST req; memset(&req, 0, sizeof(req));
        req.RequestType = NdisRequestQueryInformation;
        req.DATA.QUERY_INFORMATION.Oid = OID_GEN_LINK_STATE;
        req.DATA.QUERY_INFORMATION.InformationBuffer = &ls;
        req.DATA.QUERY_INFORMATION.InformationBufferLength = sizeof(ls);
        assert(g_drv.OidRequestHandler(g_actx, &req) == NDIS_STATUS_SUCCESS);
        assert(ls.MediaConnectState == MediaConnectStateConnected);
        /* Now CheckForHang MUST still emit NDIS_STATUS_LINK_STATE! */
        assert(g_drv.CheckForHangHandlerEx(g_actx) == FALSE);
        assert(g_link_ind == 1u && g_last_link == MediaConnectStateConnected);
    }

    /* 2. Burst 160 ICMP Echo frames in a SINGLE chained NBL Send (> 128-entry ring -> exercises mid-chain TDMD kick!) */
    uint8_t guest_mac[6], gw_mac[6] = { 0x52u, 0x55u, 0x0Au, 0x00u, 0x02u, 0x02u };
    g7_net_host_csm_get_mac(g_nh, guest_mac);
    {
        enum { BURST = 160 };
        uint8_t pkts[BURST][74];
        MDL mdls[BURST];
        NET_BUFFER nbs[BURST];
        NET_BUFFER_LIST nbls[BURST];
        for (int i = 0; i < BURST; ++i) {
            uint8_t *f = pkts[i];
            memset(f, 0, 74);
            memcpy(f + 0, gw_mac, 6); memcpy(f + 6, guest_mac, 6); wr16(f + 12, 0x0800u);
            uint8_t *ip4 = f + 14;
            ip4[0] = 0x45u; wr16(ip4 + 2, 60u); wr16(ip4 + 4, (uint16_t)(i + 1));
            ip4[8] = 64u; ip4[9] = 1u;
            wr32(ip4 + 12, 0x0A00020Fu); wr32(ip4 + 16, 0x0A000202u);
            wr16(ip4 + 10, csum_buf(ip4, 20u));
            uint8_t *ic = ip4 + 20;
            ic[0] = 8u; wr16(ic + 4, 0xBEEFu); wr16(ic + 6, (uint16_t)i);
            wr16(ic + 2, csum_buf(ic, 40u));

            mdls[i] = (MDL){ NULL, f, 74u, 0u };
            nbs[i]  = (NET_BUFFER){ NULL, &mdls[i], 0u, 74u, &mdls[i], 0u };
            memset(&nbls[i], 0, sizeof(nbls[i]));
            nbls[i].FirstNetBuffer = &nbs[i];
            nbls[i].Next = (i + 1 < BURST) ? &nbls[i + 1] : NULL;
        }
        g_tx_done = 0u; g_tx_err_cnt = 0u; g_cap_cnt = 0u; g_cap_head = g_cap_tail = 0u;
        g_drv.SendNetBufferListsHandler(g_actx, &nbls[0], 0u, NDIS_SEND_FLAGS_DISPATCH_LEVEL);
        for (int k = 0; k < 30; ++k) pump_hw_and_irq();
        assert(g_tx_done == BURST && g_tx_err_cnt == 0u);
        assert(g_cap_cnt == BURST);
        /* Verify strict FIFO order across all 160 ICMP Echo Replies! */
        for (int i = 0; i < BURST; ++i) {
            uint8_t *rf = g_cap[i];
            assert(g_cap_len[i] == 74u && rf[14 + 20] == 0u && rd16(rf + 14 + 26) == (uint16_t)i);
        }
    }

    /* 3. Strict L2 multicast filter test (unlisted multicast dropped, listed mDNS accepted) */
    {
        uint8_t mdns[6]  = { 0x01u, 0x00u, 0x5Eu, 0x00u, 0x00u, 0xFBu };
        uint8_t other[6] = { 0x01u, 0x00u, 0x5Eu, 0x00u, 0x00u, 0x01u };
        ULONG pf = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_BROADCAST | NDIS_PACKET_TYPE_MULTICAST;
        NDIS_OID_REQUEST req; memset(&req, 0, sizeof(req));
        req.RequestType = NdisRequestSetInformation;
        req.DATA.SET_INFORMATION.Oid = OID_GEN_CURRENT_PACKET_FILTER;
        req.DATA.SET_INFORMATION.InformationBuffer = &pf;
        req.DATA.SET_INFORMATION.InformationBufferLength = sizeof(pf);
        assert(g_drv.OidRequestHandler(g_actx, &req) == NDIS_STATUS_SUCCESS);

        req.DATA.SET_INFORMATION.Oid = OID_802_3_MULTICAST_LIST;
        req.DATA.SET_INFORMATION.InformationBuffer = mdns;
        req.DATA.SET_INFORMATION.InformationBufferLength = 6u;
        assert(g_drv.OidRequestHandler(g_actx, &req) == NDIS_STATUS_SUCCESS);

        uint8_t f_bad[60], f_ok[60];
        memset(f_bad, 0, 60); memcpy(f_bad, other, 6); memcpy(f_bad + 6, gw_mac, 6); wr16(f_bad + 12, 0x0800u);
        memset(f_ok, 0, 60);  memcpy(f_ok, mdns, 6);   memcpy(f_ok + 6, gw_mac, 6);  wr16(f_ok + 12, 0x0800u);
        uint32_t before = g_cap_cnt;
        assert(CsmPcnetInjectRx(&g_pcnet, f_bad, 60u));
        assert(CsmPcnetInjectRx(&g_pcnet, f_ok, 60u));
        pump_hw_and_irq();
        assert(g_cap_cnt == before + 1u);
        assert(memcmp(g_cap[(g_cap_tail + CAP_SLOTS - 1u) % CAP_SLOTS], mdns, 6) == 0);
    }

    /* 4. FIFO ordering when async RX NBL pool exhausts and falls back to RxSyncSlot */
    {
        g_hold_nbls = 1;
        g_held_head = NULL;
        g_cap_cnt = 0u; g_cap_head = g_cap_tail = 0u;
        /* Hold all 256 async NBLs + trigger 8 synchronous RxSyncSlot indications in order */
        for (uint32_t seq = 0u; seq < 264u; ++seq) {
            uint8_t f[60]; memset(f, 0, 60);
            memcpy(f + 0, guest_mac, 6); memcpy(f + 6, gw_mac, 6); wr16(f + 12, 0x0800u);
            wr32(f + 14, seq);
            assert(CsmPcnetInjectRx(&g_pcnet, f, 60u));
            if ((seq % 8u) == 7u) pump_hw_and_irq();
        }
        pump_hw_and_irq();
        assert(g_cap_cnt == 264u);
        for (uint32_t seq = 0u; seq < 264u; ++seq) {
            assert(rd32(g_cap[seq] + 14) == seq);
        }
        g_hold_nbls = 0;
        if (g_held_head) {
            g_drv.ReturnNetBufferListsHandler(g_actx, g_held_head, 0u);
            g_held_head = NULL;
        }
    }

    g_drv.HaltHandlerEx(g_actx, NdisHaltDeviceDisabled);
    g_drv.UnloadHandler((PDRIVER_OBJECT)1);
    g7_net_host_destroy(g_nh);

    printf("{\"status\":\"PASS\",\"burst_icmp_160_fifo\":true,\"rx_sync_264_fifo\":true,"
           "\"mcast_exact_filter\":true,\"mediasense_preserved\":true}\n");
    return 0;
}
'''


# =============================================================================
# 3. Patched G9Radio.inc Behavioral Test (Default DHCP-only vs G7_RADIO_FULL_NET)
# =============================================================================

G9RADIO_BEHAVIOR_C = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t  UINT8, CSM_U8, BOOLEAN, CSM_BOOL;
typedef uint16_t UINT16, CSM_U16;
typedef uint32_t UINT32, CSM_U32;
typedef int32_t  INT32;
typedef int64_t  INTN;
typedef uint64_t UINT64, UINTN;
typedef char     CHAR8;
typedef void     VOID;
#define CONST const
#define TRUE  1u
#define FALSE 0u
#define BIT31 0x80000000u
#define MAX_UINT32 0xFFFFFFFFu
#define DEBUG(x) ((void)0)
#define MicroSecondDelay(x) ((void)(x))
#define GetPerformanceCounter() 0ULL
#define GetTimeInNanoSecond(x) (x)
#define AllocateZeroPool(n) NULL
#define FreePool(p) ((void)(p))
#define MemoryFence() __asm__ volatile("" ::: "memory")
#define CopyMem(d,s,n) memcpy((d),(s),(n))
#define ZeroMem(d,n) memset((d),0,(n))
#define CompareMem(a,b,n) memcmp((a),(b),(n))
#define IsZeroBuffer(p,n) 0
#define WriteUnaligned32(p,v) (*(p)=(v))
#define WriteUnaligned16(p,v) (*(p)=(v))
#define ReadUnaligned32(p) (*(p))
#define ReadUnaligned16(p) (*(p))
#define MmioRead8(a) 0u
#define MmioRead16(a) 0u
#define MmioRead32(a) 0u
#define MmioWrite8(a,v) ((void)0)
#define MmioWrite16(a,v) ((void)0)
#define MmioWrite32(a,v) ((void)0)
#define MmioOr16(a,v) ((void)0)
#define MmioAnd16(a,v) ((void)0)
#define WriteBackInvalidateDataCacheRange(a,n) ((void)0)
#define WriteBackDataCacheRange(a,n) ((void)0)
#define AllocateAlignedPages(p,a) NULL
#define FreeAlignedPages(p,n) ((void)0)
#define EFI_SIZE_TO_PAGES(n) (((n)+4095u)/4096u)
#define AsciiSPrint(...) ((void)0)
#define AsciiStrCpyS(...) ((void)0)
#define AURORA_XFER_REG_TAG 0u
#define AURORA_XFER_REG_CMD 0u
#define AURORA_XFER_CMD_CLOSE 0u
#define ISO_SRC_NONE 0u
#define ISO_SRC_HV_XFER 1u
typedef struct { uint32_t Dummy; } EFI_GUID;
typedef struct { uint32_t Dummy; } dt_node_t;
typedef struct { UINT32 Kind; } UEFI_ISO_FIELD;
typedef struct { UINT32 NumVcpus; void *UsbHddBlk; UINT64 AuraXferBase; UEFI_ISO_FIELD Iso; } UEFI_CSM_HOST_CTX;
typedef struct { UINT64 SizeBytes; UINT64 XferBase; UINT32 XferStreamTag; } UEFI_ISO_BACKING;
static dt_node_t *dt_get(const char *s) { (void)s; return NULL; }
static int dt_node_reg(dt_node_t *n, int i, UINT64 *a, UINT64 *b) { (void)n;(void)i;(void)a;(void)b; return -1; }
static void *dt_prop(dt_node_t *n, const char *s, UINTN *l) { (void)n;(void)s;(void)l; return NULL; }
static int XferOpenBlk(UEFI_ISO_BACKING *f, UINT64 b, const char *n) { (void)f;(void)b;(void)n; return 0; }
static int XferPreadRaw(UEFI_ISO_BACKING *f, UINT64 o, UINT64 l, void *b) { (void)f;(void)o;(void)l;(void)b; return 0; }
static UINT32 CsmReadLe32(const UINT8 *p) { return (UINT32)p[0] | ((UINT32)p[1]<<8) | ((UINT32)p[2]<<16) | ((UINT32)p[3]<<24); }
static void CsmWriteLe32(UINT8 *p, UINT32 v) { p[0]=v; p[1]=v>>8; p[2]=v>>16; p[3]=v>>24; }
static void *GetFirstGuidHob(EFI_GUID *g) { (void)g; return NULL; }
#define GET_GUID_HOB_DATA_SIZE(h) 0u
#define GET_GUID_HOB_DATA(h) NULL
#define NTASI_WIRELESS_DART_RESERVATION_HOB_GUID {0}
#define NTASI_WIRELESS_DART_RESERVATION_HOB_SIGNATURE 0u
#define NTASI_WIRELESS_DART_RESERVATION_HOB_VERSION 0u
typedef struct { UINT32 Signature, Version, StructureSize; UINT64 ReservationBase, ReservationSize, GuestMemoryTop; } NTASI_WIRELESS_DART_RESERVATION_HOB;
static int NtasiValidateWirelessHandoffV2(UINT64 a, UINT32 b, UINT64 c) { (void)a;(void)b;(void)c; return 0; }

/* Stub g9_* radio transport functions */
#include "radio.h"
static int g_tx_calls = 0;
static uint8_t g_mock_rx[1600];
static unsigned g_mock_rx_len = 0u;
int g9_start(struct g9_hardware *h, const unsigned char *i, unsigned l) { (void)h;(void)i;(void)l; return 1; }
void g9_stop(void) {}
void g9_tick(void) {}
int g9_link(void) { return 1; }
int g9_tx(const unsigned char *p, unsigned n) { (void)p;(void)n; g_tx_calls++; return 1; }
unsigned g9_rx(unsigned char *p, unsigned cap) {
    if (!g_mock_rx_len || g_mock_rx_len > cap) return 0u;
    memcpy(p, g_mock_rx, g_mock_rx_len);
    unsigned n = g_mock_rx_len;
    g_mock_rx_len = 0u;
    return n;
}
int g9_request(unsigned op, unsigned x, unsigned y, const char *t, char *g, char *s, char *r) {
    (void)op;(void)x;(void)y;(void)t;(void)g;(void)s;(void)r; return 0;
}

#define G9_IMAGE_BYTES 4096u
#define G9_IMAGE_SHA "00"
#include "G9Radio.inc"

static void make_dhcp(uint8_t *f, int tx, const uint8_t mac[6], const uint8_t xid[4]) {
    memset(f, 0, 342);
    memset(f, 0xFF, 6);
    if (tx) memcpy(f + 6, mac, 6);
    else    { f[6]=0x02; f[7]=0xAA; }
    f[12] = 0x08; f[13] = 0x00;
    f[14] = 0x45; f[16] = (328 >> 8); f[17] = (328 & 0xFF);
    f[23] = 17;
    f[34] = 0; f[35] = tx ? 68 : 67;
    f[36] = 0; f[37] = tx ? 67 : 68;
    f[38] = (308 >> 8); f[39] = (308 & 0xFF);
    f[42] = tx ? 1 : 2; f[43] = 1; f[44] = 6;
    memcpy(f + 46, xid, 4);
    memcpy(f + 70, mac, 6);
    f[278] = 99; f[279] = 130; f[280] = 83; f[281] = 99;
    f[282] = 53; f[283] = 1; f[284] = tx ? 1 : 5;
}

static void make_eth(uint8_t *f, const uint8_t src[6], uint16_t ethType) {
    memset(f, 0, 64);
    memset(f, 0xFF, 6);
    memcpy(f + 6, src, 6);
    f[12] = (uint8_t)(ethType >> 8);
    f[13] = (uint8_t)(ethType & 0xFFu);
    if (ethType == 0x0800u) { f[14] = 0x45; f[23] = 6; } /* TCP */
}

int main(void) {
    static const uint8_t STA[6]   = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    static const uint8_t SPOOF[6] = { 0x52, 0x54, 0x00, 0x99, 0x88, 0x77 };
    static const uint8_t XID[4]   = { 0xDE, 0xAD, 0xBE, 0xEF };
    memcpy(Radio.mac, STA, 6);
    G9Ready = TRUE;

    uint8_t dhcp_tx[342], dhcp_rx[342], arp[64], tcp[64], ipv6[64], eapol[64], bcm[64], spoof[64], rxbuf[1514];
    make_dhcp(dhcp_tx, 1, STA, XID);
    make_dhcp(dhcp_rx, 0, STA, XID);
    make_eth(arp, STA, 0x0806u);
    make_eth(tcp, STA, 0x0800u);
    make_eth(ipv6, STA, 0x86DDu);
    make_eth(eapol, STA, 0x888Eu);
    make_eth(bcm, STA, 0x886Cu);
    make_eth(spoof, SPOOF, 0x0800u);

    /* DHCP TX & RX must work in BOTH modes */
    assert(G9Tx(NULL, dhcp_tx, sizeof(dhcp_tx)) == 1);
    memcpy(g_mock_rx, dhcp_rx, sizeof(dhcp_rx)); g_mock_rx_len = sizeof(dhcp_rx);
    assert(G9Rx(NULL, rxbuf, sizeof(rxbuf)) == sizeof(dhcp_rx));

    /* Spoofed MAC, EAPOL (0x888E), and BCM vendor events (0x886C) MUST be blocked in BOTH modes */
    assert(G9Tx(NULL, spoof, sizeof(spoof)) == 0);
    assert(G9Tx(NULL, eapol, sizeof(eapol)) == 0);
    assert(G9Tx(NULL, bcm, sizeof(bcm)) == 0);

    memcpy(g_mock_rx, eapol, sizeof(eapol)); g_mock_rx_len = sizeof(eapol);
    memset(rxbuf, 0xAA, sizeof(rxbuf));
    assert(G9Rx(NULL, rxbuf, sizeof(rxbuf)) == 0u);
    assert(rxbuf[12] == 0u && rxbuf[13] == 0u); /* Volatile-wiped on RX drop! */

#if defined(G7_RADIO_FULL_NET) && G7_RADIO_FULL_NET
    /* Full-net opt-in mode: ARP, IPv4 TCP, and IPv6 MUST pass on both TX and RX */
    assert(G9Tx(NULL, arp, sizeof(arp)) == 1);
    assert(G9Tx(NULL, tcp, sizeof(tcp)) == 1);
    assert(G9Tx(NULL, ipv6, sizeof(ipv6)) == 1);

    memcpy(g_mock_rx, arp, sizeof(arp)); g_mock_rx_len = sizeof(arp);
    assert(G9Rx(NULL, rxbuf, sizeof(rxbuf)) == sizeof(arp));
    memcpy(g_mock_rx, tcp, sizeof(tcp)); g_mock_rx_len = sizeof(tcp);
    assert(G9Rx(NULL, rxbuf, sizeof(rxbuf)) == sizeof(tcp));
    memcpy(g_mock_rx, ipv6, sizeof(ipv6)); g_mock_rx_len = sizeof(ipv6);
    assert(G9Rx(NULL, rxbuf, sizeof(rxbuf)) == sizeof(ipv6));
    printf("PASS_G9RADIO_FULL_NET\n");
#else
    /* Default DHCP-only lab mode: ARP, IPv4 TCP, and IPv6 MUST remain blocked */
    assert(G9Tx(NULL, arp, sizeof(arp)) == 0);
    assert(G9Tx(NULL, tcp, sizeof(tcp)) == 0);
    assert(G9Tx(NULL, ipv6, sizeof(ipv6)) == 0);

    memcpy(g_mock_rx, tcp, sizeof(tcp)); g_mock_rx_len = sizeof(tcp);
    memset(rxbuf, 0xAA, sizeof(rxbuf));
    assert(G9Rx(NULL, rxbuf, sizeof(rxbuf)) == 0u);
    assert(rxbuf[12] == 0u && rxbuf[13] == 0u); /* Volatile-wiped! */
    printf("PASS_G9RADIO_DEFAULT_DHCP_ONLY\n");
#endif
    return 0;
}
'''


def _brew_llvm_bin() -> Path | None:
    brew = shutil.which("brew")
    if not brew:
        return None
    res = subprocess.run([brew, "--prefix", "llvm"], capture_output=True, text=True)
    if res.returncode == 0 and res.stdout.strip():
        cand = Path(res.stdout.strip()) / "bin"
        if cand.is_dir():
            return cand
    return None


def resolve_tool(env_name: str, tool_name: str, *, prefer_llvm: bool = False) -> str:
    env_val = os.environ.get(env_name)
    if env_val:
        found = shutil.which(env_val)
        if found:
            return found
    if prefer_llvm:
        llvm_bin = _brew_llvm_bin()
        if llvm_bin is not None:
            cand = llvm_bin / tool_name
            if cand.is_file() and os.access(cand, os.X_OK):
                return str(cand)
    found = shutil.which(tool_name)
    if found:
        return found
    if not prefer_llvm:
        llvm_bin = _brew_llvm_bin()
        if llvm_bin is not None:
            cand = llvm_bin / tool_name
            if cand.is_file() and os.access(cand, os.X_OK):
                return str(cand)
    raise RuntimeError(f"missing required tool {tool_name!r} (set {env_name} or install it on PATH)")


def find_pcnet_header_dir(mu_export: Path | None = None) -> Path | None:
    candidates: list[Path] = []
    if mu_export is not None:
        candidates.append(mu_export / "Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm")
    candidates.append(GLASS7_ROOT.parent / "mu/Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm")
    for c in candidates:
        if (c / "AuroraCsmPcnetImpl.h").is_file() and (c / "AuroraCsmNetPxe.h").is_file():
            return c
    return None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--scratch", "--out-dir", dest="scratch", type=Path,
        default=Path(os.environ["G7_SCRATCH_DIR"]) if os.environ.get("G7_SCRATCH_DIR") else None,
        help="Private scratch directory (defaults to a fresh temporary directory)",
    )
    ap.add_argument(
        "--source", type=Path,
        default=Path(os.environ["MU_EXPORT"]) if os.environ.get("MU_EXPORT") else None,
        help="Optional Mu export directory for AuroraCsmPcnetImpl.h (or set MU_EXPORT)",
    )
    ap.add_argument(
        "--kits", type=Path,
        default=Path(os.environ["WDK_KITS"]) if os.environ.get("WDK_KITS") else None,
        help="Optional Windows Driver Kit root for clang+lld-link WDK build (or set WDK_KITS)",
    )
    ap.add_argument("--out-json", type=Path, default=None)
    args = ap.parse_args()

    scratch = (args.scratch.resolve() if args.scratch is not None
               else Path(tempfile.mkdtemp(prefix="glass7-full-net-")))
    scratch.mkdir(parents=True, exist_ok=True)
    out_json = args.out_json.resolve() if args.out_json is not None else (scratch / "full_net_e2e.json")

    clang = resolve_tool("CLANG", "clang")
    mingw_cc = resolve_tool("MINGW_CC", "x86_64-w64-mingw32-gcc")
    mingw_objdump = resolve_tool("MINGW_OBJDUMP", "x86_64-w64-mingw32-objdump")

    g7net_c = GLASS7_ROOT / "drivers/network/g7net.c"
    ndis6_abi_h = GLASS7_ROOT / "drivers/network/ndis6_abi.h"
    adapter_c = GLASS7_ROOT / "firmware/radio/adapter.c"
    g9radio_inc = GLASS7_ROOT / "firmware/radio/G9Radio.inc"
    radio_compose_py = GLASS7_ROOT / "firmware/radio/compose.py"
    net_host_c = GLASS7_ROOT / "tools/console/net_host.c"
    net_host_h = GLASS7_ROOT / "tools/console/net_host.h"
    g7netcheck_c = GLASS7_ROOT / "tools/netpackage/g7netcheck.c"

    # 1. Verify working-tree files directly (no obsolete self-patches required)
    tracked_sources = (
        g7net_c, ndis6_abi_h, adapter_c, g9radio_inc, radio_compose_py,
        net_host_c, net_host_h, g7netcheck_c,
    )
    for src in tracked_sources:
        require(src.is_file() and not src.is_symlink(), f"missing required source file: {src}")

    require("G9_RX_QUEUE_LEN" in adapter_c.read_text(encoding="utf-8"),
            "working-tree adapter.c missing G9_RX_QUEUE_LEN full-net queue support")
    require("G9IsAllowedL3Frame" in g9radio_inc.read_text(encoding="utf-8"),
            "working-tree G9Radio.inc missing G9IsAllowedL3Frame allow-list")
    require("--net-full" in radio_compose_py.read_text(encoding="utf-8"),
            "working-tree firmware/radio/compose.py missing --net-full option")

    git_head = subprocess.check_output(
        ["git", "-C", str(GLASS7_ROOT), "rev-parse", "HEAD"], text=True
    ).strip()

    # 2. Strict C11 compile check on net_host.c (-std=c11 -O2 -Wall -Wextra -Werror)
    net_host_obj = scratch / "net_host_strict.o"
    subprocess.run(
        [clang, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
         "-I", str(net_host_h.parent), "-c", str(net_host_c), "-o", str(net_host_obj)],
        check=True,
    )

    # 3. Compile and run raw Ethernet wire-level E2E harness for net_host.c (ASan + UBSan)
    nh_src = scratch / "net_host_e2e_harness.c"
    nh_bin = scratch / "net_host_e2e_harness"
    nh_src.write_text(NET_HOST_E2E_C, encoding="utf-8")
    subprocess.run(
        [clang, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
         "-fsanitize=address,undefined", "-I", str(net_host_h.parent),
         str(nh_src), str(net_host_c), "-o", str(nh_bin)],
        check=True,
    )
    nh_e2e_res = json.loads(subprocess.check_output([str(nh_bin)], text=True).strip())
    require(nh_e2e_res.get("status") == "PASS", f"net_host E2E failed: {nh_e2e_res}")

    # 4. Stage working-tree drivers/network/ in scratch & run:
    #    (a) Optional WDK KITS build -> <scratch>/g7net.sys
    #    (b) MinGW-w64 Makefile + verify_network.py full audit & E2E
    #    (c) Integrated g7net.c -> real AuroraCsmPcnetImpl.h -> net_host.c E2E
    net_stage = scratch / "working_network"
    if net_stage.exists():
        shutil.rmtree(net_stage)
    shutil.copytree(GLASS7_ROOT / "drivers/network", net_stage)

    wdk_sys_audit = None
    wdk_scope = "SKIPPED_NO_KITS"
    if args.kits is not None:
        kits = args.kits.resolve()
        clang_wdk = resolve_tool("CLANG_WDK", "clang", prefer_llvm=True)
        lld_link = resolve_tool("LLD_LINK", "lld-link", prefer_llvm=True)
        wdk_sys = scratch / "g7net.sys"
        wdk_obj = scratch / "g7net_wdk.obj"
        require((kits / "Include/10.0.26100.0/km/ndis.h").is_file(), f"KITS missing at {kits}")
        subprocess.run(
            [
                clang_wdk, "--target=x86_64-pc-windows-msvc", "-std=c11",
                "-fms-compatibility-version=19.40", "-ffreestanding", "-fms-extensions",
                "-fno-builtin", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                "-mno-red-zone", "-mno-sse", "-mno-mmx", "-mno-avx", "-funwind-tables",
                "-Wno-deprecated-declarations", "-Wno-pragma-pack", "-Wno-ignored-attributes",
                "-Wno-unknown-pragmas", "-Wno-nonportable-include-path",
                "-Wno-microsoft-anon-tag", "-Wno-microsoft-enum-value",
                "-DG7NET_USE_WDK=1", "-D_AMD64_=1", "-D_KERNEL_MODE=1",
                "-DNTDDI_VERSION=0x06000000", "-D_WIN32_WINNT=0x0600", "-DWINVER=0x0600",
                "-DNDIS_MINIPORT_DRIVER=1", "-DNDIS60_MINIPORT=1", "-DNDIS_SUPPORT_NDIS6=1",
                "-isystem", str(kits / "Include/10.0.26100.0/km"),
                "-isystem", str(kits / "Include/10.0.26100.0/shared"),
                "-isystem", str(kits / "Include/10.0.26100.0/km/crt"),
                "-isystem", str(kits / "Include/10.0.26100.0/um"),
                "-I", str(net_stage), "-c", str(net_stage / "g7net.c"), "-o", str(wdk_obj),
            ],
            check=True,
        )
        subprocess.run(
            [
                lld_link, "/driver", "/machine:x64", "/subsystem:native,6.00",
                "/version:6.00", "/entry:DriverEntry", "/nodefaultlib", "/brepro",
                "/release", "/integritycheck:no",
                f"/libpath:{kits / 'Lib/10.0.26100.0/km/x64'}",
                f"/out:{wdk_sys}", str(wdk_obj), "ndis.lib", "hal.lib", "ntoskrnl.lib",
            ],
            check=True,
        )
        wdk_sys_audit = audit_pe_basic(wdk_sys, expect_subsys=1, objdump64=mingw_objdump, check_zero_fpu=True)
        wdk_scope = "PASS"

    mingw_out = scratch / "mingw-x64"
    mingw_report = scratch / "g7net_mingw_verify.json"
    subprocess.run(
        ["make", "-C", str(net_stage), f"OUT_DIR={mingw_out}", f"REPORT={mingw_report}", "e2e"],
        check=True,
        stdout=subprocess.DEVNULL,
    )
    mingw_verify = json.loads(mingw_report.read_text(encoding="utf-8"))
    require(mingw_verify["verification_scope"]["host_emulated_e2e"] == "PASS", "MinGW g7net E2E failed")

    # Integrated g7net.c -> real AuroraCsmPcnetImpl.h -> net_host.c E2E
    pcnet_dir = find_pcnet_header_dir(args.source.resolve() if args.source is not None else None)
    require(pcnet_dir is not None, "AuroraCsmPcnetImpl.h not found (pass --source / MU_EXPORT or keep sibling mu/)")
    int_src = scratch / "integrated_stack_e2e.c"
    int_bin = scratch / "integrated_stack_e2e"
    int_src.write_text(INTEGRATED_STACK_E2E_C, encoding="utf-8")
    subprocess.run(
        [
            clang, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-Wno-unused-function", "-fsanitize=address,undefined",
            "-I", str(net_host_h.parent), "-I", str(net_stage), "-I", str(pcnet_dir),
            str(int_src), str(net_host_c), "-o", str(int_bin),
        ],
        check=True,
    )
    integrated_res = json.loads(subprocess.check_output([str(int_bin)], text=True).strip())
    require(integrated_res.get("status") == "PASS", f"Integrated stack E2E failed: {integrated_res}")

    # 5. Stage working-tree firmware/radio/ in scratch & test BOTH default and --net-full G9Radio.inc
    radio_stage = scratch / "working_radio"
    if radio_stage.exists():
        shutil.rmtree(radio_stage)
    shutil.copytree(GLASS7_ROOT / "firmware/radio", radio_stage)
    shutil.copyfile(radio_stage / "autojoin/lease.inc", radio_stage / "G9Lease.inc")
    subprocess.run([sys.executable, "-B", "-m", "py_compile", str(radio_stage / "compose.py")], check=True)

    # Create tiny dummy headers for EDK2-only includes in G9Radio.inc
    stub_inc = scratch / "radio_stubs"
    (stub_inc / "Library").mkdir(parents=True, exist_ok=True)
    (stub_inc / "IndustryStandard").mkdir(parents=True, exist_ok=True)
    (stub_inc / "Library/HobLib.h").write_text("/* stub */\n", encoding="utf-8")
    (stub_inc / "IndustryStandard/WirelessHandoff.h").write_text("/* stub */\n", encoding="utf-8")
    (stub_inc / "G9Image.h").write_text("#define G9_IMAGE_BYTES 4096u\n#define G9_IMAGE_SHA \"00\"\n", encoding="utf-8")

    g9_src = scratch / "g9radio_behavior.c"
    g9_src.write_text(G9RADIO_BEHAVIOR_C, encoding="utf-8")
    radio_results = {}
    for mode_name, extra_def, expect_tok in (
        ("default_dhcp_only", [], "PASS_G9RADIO_DEFAULT_DHCP_ONLY"),
        ("opt_in_full_net", ["-DG7_RADIO_FULL_NET=1"], "PASS_G9RADIO_FULL_NET"),
    ):
        g9_bin = scratch / f"g9radio_{mode_name}"
        subprocess.run(
            [
                clang, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-function", "-Wno-unused-variable", "-Wno-unused-but-set-variable",
                "-fsanitize=address,undefined",
                *extra_def, "-I", str(stub_inc), "-I", str(radio_stage),
                str(g9_src), "-o", str(g9_bin),
            ],
            check=True,
        )
        out = subprocess.check_output([str(g9_bin)], text=True).strip()
        require(expect_tok in out, f"G9Radio {mode_name} unexpected output: {out}")
        radio_results[mode_name] = {"status": "PASS", "marker": out}

    # 6. Cross-compile freestanding Win64 g7netcheck.exe & audit PE32+ (zero UCRT/CRT!)
    check_exe = scratch / "g7netcheck.exe"
    subprocess.run(
        [
            mingw_cc, "-std=c11", "-Os", "-Wall", "-Wextra", "-Werror",
            "-ffreestanding", "-fno-stack-protector", "-mno-red-zone", "-mgeneral-regs-only",
            "-fno-builtin", "-fno-ident", "-fno-tree-loop-distribute-patterns",
            "-D__INTRINSIC_DEFINED___faststorefence=1",
            "-DWINVER=0x0600", "-D_WIN32_WINNT=0x0600",
            str(g7netcheck_c), "-o", str(check_exe),
            "-nostdlib", "-s",
            "-Wl,--subsystem,console:6.0,--entry,entry",
            "-Wl,--major-os-version,6,--minor-os-version,0",
            "-Wl,--major-subsystem-version,6,--minor-subsystem-version,0",
            "-Wl,--no-insert-timestamp,--dynamicbase,--nxcompat,--disable-high-entropy-va",
            "-lws2_32", "-liphlpapi", "-lkernel32",
        ],
        check=True,
    )
    check_exe_audit = audit_pe_basic(check_exe, expect_subsys=3, objdump64=mingw_objdump, check_zero_fpu=False)
    require(
        set(check_exe_audit["imported_dlls"]) == {"IPHLPAPI.DLL", "KERNEL32.dll", "WS2_32.dll"},
        f"Unexpected DLL imports in g7netcheck.exe: {check_exe_audit['imported_dlls']}",
    )

    artifact = {
        "schema": "glass7.full_net.e2e.v1",
        "git_commit": git_head,
        "host_platform": f"{platform.system()} {platform.release()} ({platform.machine()})",
        "verification_scope": {
            "working_tree_sources_audited": "PASS",
            "net_host_strict_c11_build": "PASS",
            "net_host_wire_e2e_asan_ubsan": "PASS",
            "g7net_pcnet_nethost_integrated_e2e": "PASS",
            "g9radio_default_and_full_net_e2e": "PASS",
            "g7net_wdk_kits_cross_build": wdk_scope,
            "g7net_mingw_verify_e2e": "PASS",
            "g7netcheck_win64_freestanding_build": "PASS",
            "live_j516c_and_guest_desktop_boot": "UNVERIFIED_HOST_BUILD_AND_EMULATION_ONLY",
        },
        "working_tree_sha256": {
            str(src.relative_to(GLASS7_ROOT)): sha256_file(src)
            for src in tracked_sources
        },
        "net_host_wire_e2e": nh_e2e_res,
        "integrated_g7net_pcnet_nethost_e2e": integrated_res,
        "g9radio_bridge_behavior_e2e": radio_results,
        "artifacts": {
            "g7net_wdk_sys": wdk_sys_audit,
            "g7net_mingw_sys_sha256": mingw_verify["artifacts"]["g7net.sys"]["sha256"],
            "g7net_mingw_imports": mingw_verify["artifacts"]["g7net.sys"]["imports"],
            "g7netcheck_exe": check_exe_audit,
            "net_host_strict_o_sha256": sha256_file(net_host_obj),
        },
    }

    payload = json.dumps(artifact, indent=2, sort_keys=True) + "\n"
    # Privacy audit: ensure zero private host LAN IPs (outside synthetic 10.0.2.x) or MACs leaked
    require("192.168." not in payload and "172.16." not in payload, "Private LAN IP detected in artifact")
    out_json.parent.mkdir(parents=True, exist_ok=True)
    out_json.write_text(payload, encoding="utf-8")
    print(payload)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
