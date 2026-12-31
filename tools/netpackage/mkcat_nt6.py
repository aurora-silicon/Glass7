#!/usr/bin/env python3
"""NT6 AMD64 (Windows Vista - 8.1 x64) PnP network package catalog & audit tool.

Zero third-party dependencies (Python 3 stdlib only).

Capabilities:
  1. stage-inf: Copies drivers/network/g7net.inf into a package staging directory,
     inserts `CatalogFile = g7net.cat` under [Version] with strict ASCII + CRLF,
     and enforces all NT 6.0-6.3 NDIS 6.0 PnP INF invariants.
  2. audit-sys: Validates PE32+ AMD64 NATIVE:6.0 header, CheckSumMappedFile PE
     checksum, .pdata/.reloc presence, zero W+X sections, Authenticode PE
     digests, and exact Windows Vista RTM (NT 6.0) HAL.DLL + NDIS.SYS import
     allow-list.
  3. generate: Emits a DER-encoded unsigned Microsoft Security Catalog (.cat)
     wrapping CertificateTrustList (1.3.6.1.4.1.311.10.1) for g7net.sys (PE SIP)
     and g7net.inf (Flat SIP), with NT 6.0-6.3 OS/OSAttr/HWID1/HWID2 attributes,
     plus an optional MakeCat .cdf definition file.
  4. verify: Performs complete offline cryptographic and structural verification
     of a signed PnP package (g7net.sys, g7net.inf, g7net.cat) against a pinned
     public test certificate using osslsigncode, openssl, and full DER ASN.1 CTL
     parsing.
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import uuid


# --- Microsoft Security Catalog / Authenticode OIDs & SIP GUIDs ---
OID_PKCS7_SIGNED_DATA = "1.2.840.113549.1.7.2"
OID_MS_CTL = "1.3.6.1.4.1.311.10.1"
OID_CATALOG_LIST = "1.3.6.1.4.1.311.12.1.1"
OID_CATALOG_LIST_MEMBER_V1 = "1.3.6.1.4.1.311.12.1.2"
OID_CATALOG_LIST_MEMBER_V2 = "1.3.6.1.4.1.311.12.1.3"
OID_CAT_NAMEVALUE = "1.3.6.1.4.1.311.12.2.1"
OID_CAT_MEMBERINFO = "1.3.6.1.4.1.311.12.2.2"
OID_SPC_INDIRECT_DATA = "1.3.6.1.4.1.311.2.1.4"
OID_SPC_PE_IMAGE_DATA = "1.3.6.1.4.1.311.2.1.15"
OID_SPC_SIPINFO = "1.3.6.1.4.1.311.2.1.30"
OID_SHA1 = "1.3.14.3.2.26"
OID_SHA256 = "2.16.840.1.101.3.4.2.1"

GUID_SIP_PE = "{C689AAB8-8E78-11D0-8C47-00C04FC295EE}"
GUID_SIP_FLAT = "{DE351A42-8E59-11D0-8C47-00C04FC295EE}"

CAT_ATTR_FLAGS_AUTH_STR = 0x10010001
NT6_X64_OS_STR = "VistaX64,7X64,8X64,6_3X64"
NT6_X64_OSATTR = "2:6.0,2:6.1,2:6.2,2:6.3"

ALLOWED_G7NET_SYS_IMPORTS = {
    "HAL.DLL": {
        "KeStallExecutionProcessor",
    },
    "NDIS.SYS": {
        "NdisAcquireSpinLock",
        "NdisAllocateMdl",
        "NdisAllocateMemoryWithTagPriority",
        "NdisAllocateNetBufferAndNetBufferList",
        "NdisAllocateNetBufferListPool",
        "NdisAllocateSpinLock",
        "NdisCloseConfiguration",
        "NdisDprAcquireSpinLock",
        "NdisDprReleaseSpinLock",
        "NdisFreeMdl",
        "NdisFreeMemory",
        "NdisFreeNetBufferList",
        "NdisFreeNetBufferListPool",
        "NdisFreeSpinLock",
        "NdisGetDataBuffer",
        "NdisMAllocateSharedMemory",
        "NdisMDeregisterInterruptEx",
        "NdisMDeregisterIoPortRange",
        "NdisMDeregisterMiniportDriver",
        "NdisMDeregisterScatterGatherDma",
        "NdisMFreeSharedMemory",
        "NdisMGetBusData",
        "NdisMIndicateReceiveNetBufferLists",
        "NdisMIndicateStatusEx",
        "NdisMMapIoSpace",
        "NdisMPauseComplete",
        "NdisMRegisterInterruptEx",
        "NdisMRegisterIoPortRange",
        "NdisMRegisterMiniportDriver",
        "NdisMRegisterScatterGatherDma",
        "NdisMSendNetBufferListsComplete",
        "NdisMSetMiniportAttributes",
        "NdisMSynchronizeWithInterruptEx",
        "NdisMUnmapIoSpace",
        "NdisOpenConfigurationEx",
        "NdisReadNetworkAddress",
        "NdisReleaseSpinLock",
    },
}


class NetPackageError(RuntimeError):
    """Raised when any package staging, catalog, or audit invariant fails."""


def require(cond: bool, msg: str) -> None:
    if not cond:
        raise NetPackageError(msg)


# =============================================================================
# Minimal Canonical DER Encoder & Decoder (stdlib only)
# =============================================================================

def der_len(n: int) -> bytes:
    if n < 0x80:
        return bytes([n])
    b = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(b)]) + b


def der_tlv(tag: int, body: bytes) -> bytes:
    return bytes([tag]) + der_len(len(body)) + body


def der_seq(*items: bytes) -> bytes:
    return der_tlv(0x30, b"".join(items))


def der_set_of(*items: bytes) -> bytes:
    return der_tlv(0x31, b"".join(sorted(items)))


def der_oid(dot_str: str) -> bytes:
    parts = [int(x) for x in dot_str.split(".")]
    require(len(parts) >= 2, f"invalid OID: {dot_str}")
    out = bytearray([parts[0] * 40 + parts[1]])
    for v in parts[2:]:
        if v == 0:
            out.append(0)
            continue
        enc = []
        while v:
            enc.append(v & 0x7F)
            v >>= 7
        enc.reverse()
        for i in range(len(enc) - 1):
            out.append(enc[i] | 0x80)
        out.append(enc[-1])
    return der_tlv(0x06, bytes(out))


def der_int(v: int) -> bytes:
    if v == 0:
        return der_tlv(0x02, b"\x00")
    nbytes = (v.bit_length() + 8) // 8
    return der_tlv(0x02, v.to_bytes(nbytes, "big", signed=True))


def der_octet(data: bytes) -> bytes:
    return der_tlv(0x04, data)


def der_null() -> bytes:
    return b"\x05\x00"


def der_bmpstr(text: str) -> bytes:
    return der_tlv(0x1E, text.encode("utf-16-be"))


def der_utctime(s: str) -> bytes:
    return der_tlv(0x17, s.encode("ascii"))


def der_bitstr(data: bytes, unused_bits: int = 0) -> bytes:
    return der_tlv(0x03, bytes([unused_bits]) + data)


def der_ctx(tag_num: int, body: bytes, constructed: bool = True) -> bytes:
    return der_tlv((0xA0 if constructed else 0x80) | tag_num, body)


def der_alg_id(oid_str: str, with_null: bool = True) -> bytes:
    return der_seq(der_oid(oid_str), der_null() if with_null else b"")


def der_attr(oid_str: str, *values: bytes) -> bytes:
    return der_seq(der_oid(oid_str), der_set_of(*values))


def der_cat_name_value(tag_name: str, value_text: str, flags: int = CAT_ATTR_FLAGS_AUTH_STR) -> bytes:
    val_bytes = (value_text + "\x00").encode("utf-16-le")
    return der_seq(der_bmpstr(tag_name), der_int(flags), der_octet(val_bytes))


# --- DER Decoder ---

def parse_tlv(buf: bytes, off: int = 0) -> tuple[int, bytes, int]:
    require(off < len(buf), f"DER truncated at offset {off}")
    tag = buf[off]
    off += 1
    require(off < len(buf), f"DER missing length at offset {off}")
    first = buf[off]
    off += 1
    if first < 0x80:
        length = first
    else:
        nlen = first & 0x7F
        require(nlen > 0 and off + nlen <= len(buf), f"DER invalid length encoding at {off}")
        length = int.from_bytes(buf[off:off + nlen], "big")
        off += nlen
    require(off + length <= len(buf), f"DER value extends past end (off={off}, len={length}, total={len(buf)})")
    return tag, buf[off:off + length], off + length


def parse_children(body: bytes) -> list[tuple[int, bytes]]:
    out = []
    off = 0
    while off < len(body):
        tag, val, off = parse_tlv(body, off)
        out.append((tag, val))
    return out


def decode_oid(raw: bytes) -> str:
    require(len(raw) >= 1, "empty OID bytes")
    parts = [raw[0] // 40, raw[0] % 40]
    val = 0
    for b in raw[1:]:
        val = (val << 7) | (b & 0x7F)
        if not (b & 0x80):
            parts.append(val)
            val = 0
    return ".".join(str(p) for p in parts)


def decode_int(raw: bytes) -> int:
    return int.from_bytes(raw, "big", signed=True)


def decode_bmpstr(raw: bytes) -> str:
    return raw.decode("utf-16-be")


def decode_utf16le_z(raw: bytes) -> str:
    text = raw.decode("utf-16-le")
    return text[:-1] if text.endswith("\x00") else text


# =============================================================================
# PE32+ AMD64 Inspection, Vista-RTM Import Audit, and Authenticode Digest
# =============================================================================

def compute_pe_checksum(data: bytes, checksum_off: int) -> int:
    csum = 0
    n = len(data)
    i = 0
    while i < n:
        if i == checksum_off or i == checksum_off + 2:
            word = 0
        elif i + 1 < n:
            word = data[i] | (data[i + 1] << 8)
        else:
            word = data[i]
        csum += word
        csum = (csum & 0xFFFF) + (csum >> 16)
        i += 2
    csum = (csum & 0xFFFF) + (csum >> 16)
    return (csum + n) & 0xFFFFFFFF


def compute_pe_authenticode_digest(data: bytes, alg: str) -> bytes:
    """Compute standard Microsoft Authenticode PE32+ digest (matches osslsigncode / WinVerifyTrust)."""
    require(len(data) >= 0x40 and data[0:2] == b"MZ", "not a PE file")
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    require(e_lfanew + 24 <= len(data) and data[e_lfanew:e_lfanew + 4] == b"PE\x00\x00", "invalid PE signature")
    coff_off = e_lfanew + 4
    num_sections = struct.unpack_from("<H", data, coff_off + 2)[0]
    opt_size = struct.unpack_from("<H", data, coff_off + 16)[0]
    opt_off = coff_off + 20
    magic = struct.unpack_from("<H", data, opt_off)[0]
    require(magic == 0x020B, f"not PE32+ (magic=0x{magic:04x})")
    size_of_headers = struct.unpack_from("<I", data, opt_off + 60)[0]
    checksum_off = opt_off + 64
    num_rva = struct.unpack_from("<I", data, opt_off + 108)[0]
    require(num_rva >= 5, "PE missing Certificate Table data directory entry")
    cert_dd_off = opt_off + 112 + 4 * 8
    cert_off, cert_size = struct.unpack_from("<II", data, cert_dd_off)

    sec_off = opt_off + opt_size
    sections = []
    for i in range(num_sections):
        so = sec_off + i * 40
        raw_size, raw_ptr = struct.unpack_from("<II", data, so + 16)
        if raw_size > 0:
            sections.append((raw_ptr, raw_size))
    sections.sort(key=lambda item: item[0])

    h = hashlib.new(alg)
    # 1. Headers excluding CheckSum (4 bytes) and Certificate Table entry (8 bytes)
    h.update(data[0:checksum_off])
    h.update(data[checksum_off + 4:cert_dd_off])
    h.update(data[cert_dd_off + 8:size_of_headers])

    # 2. Sections ordered by PointerToRawData
    sum_bytes = size_of_headers
    for raw_ptr, raw_size in sections:
        require(raw_ptr + raw_size <= len(data), f"section raw data out of bounds (ptr={raw_ptr}, size={raw_size})")
        h.update(data[raw_ptr:raw_ptr + raw_size])
        sum_bytes += raw_size

    # 3. Trailing overlay data excluding appended Certificate Table
    extra_end = len(data) - (cert_size if (cert_off > 0 and cert_size > 0) else 0)
    if cert_off > 0 and cert_size > 0:
        require(cert_off + cert_size == len(data), "Certificate Table is not at end of PE file")
    if extra_end > sum_bytes:
        h.update(data[sum_bytes:extra_end])

    return h.digest()


def audit_g7net_sys(sys_path: Path, require_signed: bool = False) -> dict:
    require(sys_path.is_file(), f"missing driver binary: {sys_path}")
    data = sys_path.read_bytes()
    require(len(data) >= 0x100 and data[0:2] == b"MZ", f"{sys_path.name}: not a PE file")

    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    require(e_lfanew + 24 <= len(data) and data[e_lfanew:e_lfanew + 4] == b"PE\x00\x00",
            f"{sys_path.name}: invalid PE signature")

    coff_off = e_lfanew + 4
    machine, num_sections, timestamp, _, _, opt_size, characteristics = struct.unpack_from("<HHIIIHH", data, coff_off)
    require(machine == 0x8664, f"{sys_path.name}: expected AMD64 (0x8664), got 0x{machine:04x}")
    opt_off = coff_off + 20
    require(opt_size >= 0xF0 and opt_off + opt_size <= len(data), f"{sys_path.name}: truncated optional header")

    magic = struct.unpack_from("<H", data, opt_off)[0]
    require(magic == 0x020B, f"{sys_path.name}: expected PE32+ (0x020B), got 0x{magic:04x}")

    major_os, minor_os = struct.unpack_from("<HH", data, opt_off + 40)
    major_sub, minor_sub = struct.unpack_from("<HH", data, opt_off + 48)
    size_of_image, size_of_headers = struct.unpack_from("<II", data, opt_off + 56)
    header_checksum = struct.unpack_from("<I", data, opt_off + 64)[0]
    subsystem, dll_chars = struct.unpack_from("<HH", data, opt_off + 68)
    num_rva = struct.unpack_from("<I", data, opt_off + 108)[0]

    require(subsystem == 1, f"{sys_path.name}: expected IMAGE_SUBSYSTEM_NATIVE (1), got {subsystem}")
    require((major_os, minor_os) == (6, 0), f"{sys_path.name}: expected OS 6.0, got {major_os}.{minor_os}")
    require((major_sub, minor_sub) == (6, 0), f"{sys_path.name}: expected Subsystem 6.0, got {major_sub}.{minor_sub}")
    require((dll_chars & 0x0140) == 0x0140, f"{sys_path.name}: missing DYNAMIC_BASE|NX_COMPAT (0x{dll_chars:04x})")
    require(size_of_image > 0, f"{sys_path.name}: SizeOfImage is zero")

    computed_csum = compute_pe_checksum(data, opt_off + 64)
    if require_signed:
        require(header_checksum != 0 and header_checksum == computed_csum,
                f"{sys_path.name}: invalid post-sign PE checksum (header=0x{header_checksum:08x}, computed=0x{computed_csum:08x})")

    dd_off = opt_off + 112
    def dd(idx: int) -> tuple[int, int]:
        if idx >= num_rva:
            return (0, 0)
        return struct.unpack_from("<II", data, dd_off + idx * 8)

    import_rva, import_size = dd(1)
    except_rva, except_size = dd(3)
    cert_off, cert_size = dd(4)
    reloc_rva, reloc_size = dd(5)

    require(except_rva > 0 and except_size > 0, f"{sys_path.name}: missing .pdata exception directory")
    require(reloc_rva > 0 and reloc_size > 0, f"{sys_path.name}: missing .reloc base relocation directory")
    if require_signed:
        require(cert_off > 0 and cert_size > 0 and cert_off + cert_size == len(data),
                f"{sys_path.name}: missing or out-of-bounds embedded Authenticode Certificate Table")

    sec_off = opt_off + opt_size
    sections = []
    for i in range(num_sections):
        so = sec_off + i * 40
        raw_name = data[so:so + 8].split(b"\x00", 1)[0].decode("ascii", errors="replace")
        vsize, vaddr, raw_size, raw_ptr = struct.unpack_from("<IIII", data, so + 8)
        s_chars = struct.unpack_from("<I", data, so + 36)[0]
        # IMAGE_SCN_MEM_EXECUTE (0x20000000) | IMAGE_SCN_MEM_WRITE (0x80000000)
        require((s_chars & 0xA0000000) != 0xA0000000,
                f"{sys_path.name}: section {raw_name} is writable and executable (W+X)")
        sections.append((raw_name, vaddr, vsize, raw_ptr, raw_size, s_chars))

    def rva_to_off(rva: int) -> int:
        for _, vaddr, vsize, raw_ptr, raw_size, _ in sections:
            span = max(vsize, raw_size)
            if vaddr <= rva < vaddr + span:
                off = raw_ptr + (rva - vaddr)
                require(off < len(data), f"{sys_path.name}: RVA 0x{rva:x} maps past EOF")
                return off
        raise NetPackageError(f"{sys_path.name}: RVA 0x{rva:x} not inside any PE section")

    def read_cstr(off: int) -> str:
        end = data.index(b"\x00", off)
        return data[off:end].decode("ascii")

    # Parse Import Directory and enforce Vista-RTM (NT 6.0) allow-list
    require(import_rva > 0 and import_size > 0, f"{sys_path.name}: missing import directory")
    imports: dict[str, list[str]] = {}
    desc_off = rva_to_off(import_rva)
    while True:
        orig_first, _, _, name_rva, first_thunk = struct.unpack_from("<IIIII", data, desc_off)
        desc_off += 20
        if orig_first == 0 and name_rva == 0 and first_thunk == 0:
            break
        dll = read_cstr(rva_to_off(name_rva)).upper()
        thunk_rva = orig_first or first_thunk
        thunk_off = rva_to_off(thunk_rva)
        syms: list[str] = []
        while True:
            entry = struct.unpack_from("<Q", data, thunk_off)[0]
            thunk_off += 8
            if entry == 0:
                break
            require((entry & (1 << 63)) == 0, f"{sys_path.name}: ordinal import forbidden ({dll})")
            sym = read_cstr(rva_to_off(entry & 0x7FFFFFFF) + 2)
            syms.append(sym)
        imports[dll] = sorted(syms)

    require(set(imports.keys()) == set(ALLOWED_G7NET_SYS_IMPORTS.keys()),
            f"{sys_path.name}: unexpected imported DLLs {sorted(imports.keys())} (allowed: {sorted(ALLOWED_G7NET_SYS_IMPORTS.keys())})")
    for dll, syms in imports.items():
        extra = set(syms) - ALLOWED_G7NET_SYS_IMPORTS[dll]
        require(not extra, f"{sys_path.name}: disallowed imports from {dll}: {sorted(extra)}")

    pe_sha1 = compute_pe_authenticode_digest(data, "sha1").hex().upper()
    pe_sha256 = compute_pe_authenticode_digest(data, "sha256").hex().upper()

    return {
        "file": sys_path.name,
        "size_bytes": len(data),
        "file_sha256": hashlib.sha256(data).hexdigest(),
        "authenticode_sha1": pe_sha1,
        "authenticode_sha256": pe_sha256,
        "machine": f"0x{machine:04x}",
        "magic": f"0x{magic:04x}",
        "os_version": f"{major_os}.{minor_os}",
        "subsystem_version": f"{major_sub}.{minor_sub}",
        "subsystem": "NATIVE",
        "dll_characteristics": f"0x{dll_chars:04x}",
        "header_checksum": f"0x{header_checksum:08x}",
        "computed_checksum": f"0x{computed_csum:08x}",
        "checksum_valid": header_checksum != 0 and header_checksum == computed_csum,
        "cert_table_offset": cert_off,
        "cert_table_size": cert_size,
        "pdata_size": except_size,
        "reloc_size": reloc_size,
        "import_counts": {k: len(v) for k, v in sorted(imports.items())},
        "vista_rtm_imports_ok": True,
    }


# =============================================================================
# NT 6.0-6.3 NDIS 6.0 INF Staging & Auditing
# =============================================================================

def parse_inf_sections(raw: bytes) -> dict[str, list[str]]:
    sec: dict[str, list[str]] = {}
    cur: list[str] | None = None
    for line in raw.decode("ascii").splitlines():
        line = line.split(";", 1)[0].strip()
        if not line:
            continue
        if line.startswith("[") and line.endswith("]"):
            cur = sec.setdefault(line[1:-1].strip().lower(), [])
        elif cur is not None:
            cur.append(line)
    return sec


def audit_inf(inf_path: Path, expected_catalog: str | None) -> dict:
    require(inf_path.is_file(), f"missing INF: {inf_path}")
    raw = inf_path.read_bytes()
    require(raw.isascii(), f"{inf_path.name}: INF must be pure ASCII")
    require(not re.search(rb"(?<!\r)\n|\r(?!\n)", raw), f"{inf_path.name}: INF must use strict CRLF line endings")

    sec = parse_inf_sections(raw)
    sec_l = {k: [x.lower() for x in v] for k, v in sec.items()}

    ver = sec_l.get("version", [])
    require(any(re.match(r'^signature\s*=\s*"\$windows nt\$"$', l) for l in ver), "INF missing Signature=$Windows NT$")
    require(any(re.match(r"^class\s*=\s*net$", l) for l in ver), "INF missing Class=Net")
    require(any(re.match(r"^classguid\s*=\s*\{4d36e972-e325-11ce-bfc1-08002be10318\}$", l) for l in ver),
            "INF wrong ClassGUID")
    require(any(l.startswith("driverver") for l in ver), "INF missing DriverVer")

    cat_matches = [
        m.group(1).strip()
        for l in sec.get("version", [])
        for m in [re.match(r"^CatalogFile(?:\.NTamd64)?\s*=\s*(\S+)$", l, re.I)]
        if m
    ]
    if expected_catalog is None:
        require(not cat_matches, "unsigned source INF unexpectedly declares CatalogFile")
        declared_catalog = None
    else:
        require(len(cat_matches) == 1 and cat_matches[0].lower() == expected_catalog.lower(),
                f"staged INF must declare CatalogFile = {expected_catalog} (found: {cat_matches})")
        declared_catalog = cat_matches[0]

    mfg = sec_l.get("manufacturer", [])
    require(len(mfg) == 1 and "ntamd64.6.0" in mfg[0], "INF [Manufacturer] must decorate with NTamd64.6.0")

    models_raw = sec.get("aurora.mfg.ntamd64.6.0", [])
    models = sec_l.get("aurora.mfg.ntamd64.6.0", [])
    require(len(models) == 2, f"INF expected 2 explicit PCnet models, found {len(models)}")
    hwids: list[str] = []
    for line in models_raw:
        parts = [p.strip() for p in line.split(",")]
        require(len(parts) >= 2, f"malformed model line in INF: {line}")
        hwids.append(parts[1])
    hwids_lower = [h.lower() for h in hwids]
    require("pci\\ven_1022&dev_2000&subsys_20001022&rev_02" in hwids_lower, "INF missing exact PCnet subsys HWID")
    require("pci\\ven_1022&dev_2000" in hwids_lower, "INF missing PCnet 1022:2000 HWID")

    all_lines = [l for lines in sec_l.values() for l in lines]
    require(not any("cc_0200" in l for l in all_lines), "INF must not match generic PCI\\CC_0200")
    require(not any("ven_8086" in l or "dev_100e" in l for l in all_lines), "INF must not hijack Intel 8086:100E")
    require(not any("%13%" in l for l in all_lines), "INF must use %12% (not Win10-only %13%) for NT 6.0-6.3")

    ddi = sec_l.get("g7net.ndi.ntamd64", [])
    require(sec_l.get("g7net.ndi.ntamd64.services"), "Missing matching AMD64 Services section")
    require(any(re.match(r"^characteristics\s*=\s*0x84$", l) for l in ddi), "INF Characteristics != 0x84")
    require(any(re.match(r"^bustype\s*=\s*5$", l) for l in ddi), "INF BusType != 5")
    require(any(re.match(r"^\*iftype\s*=\s*6$", l) for l in ddi), "INF missing *IfType = 6")
    require(any(re.match(r"^\*mediatype\s*=\s*0$", l) for l in ddi), "INF missing *MediaType = 0")
    require(any(re.match(r"^\*physicalmediatype\s*=\s*14$", l) for l in ddi), "INF missing *PhysicalMediaType = 14")

    reg = sec_l.get("g7net.reg", [])
    require(any("service" in l and '"g7net"' in l for l in reg), "INF missing Ndi\\Service = g7net")
    require(any("upperrange" in l and '"ndis5"' in l for l in reg), "INF missing UpperRange = ndis5")
    require(any("lowerrange" in l and '"ethernet"' in l for l in reg), "INF missing LowerRange = ethernet")

    svc = sec_l.get("g7net.service", [])
    require(any(re.match(r"^servicebinary\s*=\s*%12%\\g7net\.sys$", l) for l in svc), "INF ServiceBinary mismatch")
    require(any(re.match(r"^loadordergroup\s*=\s*ndis$", l) for l in svc), "INF LoadOrderGroup != NDIS")

    src_files = [
        line.split("=", 1)[0].strip()
        for line in sec.get("sourcedisksfiles", [])
        if "=" in line
    ]
    require(len(src_files) == 1 and src_files[0].lower() == "g7net.sys",
            f"INF [SourceDisksFiles] expected only g7net.sys, found {src_files}")

    return {
        "file": inf_path.name,
        "size_bytes": len(raw),
        "file_sha256": hashlib.sha256(raw).hexdigest(),
        "flat_sha1": hashlib.sha1(raw).hexdigest().upper(),
        "flat_sha256": hashlib.sha256(raw).hexdigest().upper(),
        "ascii_crlf": True,
        "catalog_file": declared_catalog,
        "source_disk_files": src_files,
        "hwids": hwids,
        "hwids_lower": hwids_lower,
        "ntamd64_6_0_decorated": True,
        "ndis6_mandatory_keywords": True,
    }


def stage_inf(src: Path, dst: Path, catalog_name: str) -> dict:
    # Audit untouched source INF first (allow either no CatalogFile or same CatalogFile if already staged)
    raw = src.read_bytes()
    require(raw.isascii(), f"{src}: source INF must be pure ASCII")
    require(not re.search(rb"(?<!\r)\n|\r(?!\n)", raw), f"{src}: source INF must use strict CRLF")

    lines = raw.decode("ascii").split("\r\n")
    out_lines: list[str] = []
    in_version = False
    inserted = False
    for line in lines:
        stripped = line.split(";", 1)[0].strip()
        if stripped.startswith("[") and stripped.endswith("]"):
            if in_version and not inserted:
                out_lines.append(f"CatalogFile = {catalog_name}")
                inserted = True
            in_version = stripped[1:-1].strip().lower() == "version"
            out_lines.append(line)
            continue
        if in_version and re.match(r"^CatalogFile(?:\.NTamd64)?\s*=", stripped, re.I):
            # Replace existing CatalogFile cleanly
            out_lines.append(f"CatalogFile = {catalog_name}")
            inserted = True
            continue
        out_lines.append(line)
        if in_version and not inserted and re.match(r"^DriverVer\s*=", stripped, re.I):
            out_lines.append(f"CatalogFile = {catalog_name}")
            inserted = True

    require(inserted, f"failed to insert CatalogFile into [Version] of {src}")
    staged_bytes = ("\r\n".join(out_lines)).encode("ascii")
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(staged_bytes)
    return audit_inf(dst, expected_catalog=catalog_name)


# =============================================================================
# Windows Security Catalog (.cat) Generator & MakeCat .cdf Emitter
# =============================================================================

def build_spc_pe_indirect(digest_bytes: bytes, hash_oid: str) -> bytes:
    # SpcPeImageData ::= SEQUENCE {
    #   flags BIT STRING (00),
    #   file [0] EXPLICIT [2] EXPLICIT [0] IMPLICIT "<<<Obsolete>>>" (UTF-16BE)
    # }
    spc_pe_data = der_seq(
        der_bitstr(b""),
        der_ctx(0, der_ctx(2, der_ctx(0, "<<<Obsolete>>>".encode("utf-16-be"), constructed=False))),
    )
    return der_seq(
        der_seq(der_oid(OID_SPC_PE_IMAGE_DATA), spc_pe_data),
        der_seq(der_alg_id(hash_oid), der_octet(digest_bytes)),
    )


def build_spc_flat_indirect(digest_bytes: bytes, hash_oid: str) -> bytes:
    # SpcSipInfo ::= SEQUENCE {
    #   dwVersion INTEGER (0x00010000),
    #   pgSubject OCTET STRING (16-byte LE GUID {DE351A42-8E59-11D0-8C47-00C04FC295EE}),
    #   dwReserved1..5 INTEGER (0)
    # }
    flat_guid_le = uuid.UUID(GUID_SIP_FLAT.strip("{}")).bytes_le
    spc_sip_info = der_seq(
        der_int(0x00010000),
        der_octet(flat_guid_le),
        der_int(0), der_int(0), der_int(0), der_int(0), der_int(0),
    )
    return der_seq(
        der_seq(der_oid(OID_SPC_SIPINFO), spc_sip_info),
        der_seq(der_alg_id(hash_oid), der_octet(digest_bytes)),
    )


def build_ctl_member(
    digest_bytes: bytes,
    spc_indirect: bytes,
    sip_guid: str,
    filename: str,
    cat_version: int,
    os_attr: str = NT6_X64_OSATTR,
) -> bytes:
    if cat_version == 1:
        # Catalog Version 1 uses UTF-16LE NUL-terminated uppercase hex digest as subjectIdentifier
        subj_id = (digest_bytes.hex().upper() + "\x00").encode("utf-16-le")
    else:
        # Catalog Version 2 uses raw SHA-256 digest bytes as subjectIdentifier
        subj_id = digest_bytes

    member_info = der_seq(der_bmpstr(sip_guid), der_int(0x200))
    attrs = der_set_of(
        der_attr(OID_SPC_INDIRECT_DATA, spc_indirect),
        der_attr(OID_CAT_MEMBERINFO, member_info),
        der_attr(OID_CAT_NAMEVALUE, der_cat_name_value("File", filename)),
        der_attr(OID_CAT_NAMEVALUE, der_cat_name_value("OSAttr", os_attr)),
    )
    return der_seq(der_octet(subj_id), attrs)


def write_makecat_cdf(cdf_path: Path, cat_name: str, cat_version: int, hwids_lower: list[str]) -> None:
    hash_alg = "SHA1" if cat_version == 1 else "SHA256"
    lines = [
        "[CatalogHeader]",
        f"Name={cat_name}",
        "ResultDir=.\\",
        "PublicVersion=0x0000001",
        f"CatalogVersion={cat_version}",
        f"HashAlgorithms={hash_alg}",
        "EncodingType=0x00010001",
        f"CATATTR1=0x10010001:OS:{NT6_X64_OS_STR}",
        f"CATATTR2=0x10010001:OSAttr:{NT6_X64_OSATTR}",
    ]
    idx = 3
    for h_idx, hwid in enumerate(hwids_lower, start=1):
        lines.append(f"CATATTR{idx}=0x10010001:HWID{h_idx}:{hwid}")
        idx += 1
    lines.extend([
        f"CATATTR{idx}=0x10010001:DRIVERS:g7net.inf",
        "",
        "[CatalogFiles]",
        "<hash>g7net.inf=g7net.inf",
        f"<hash>g7net.infATTR1=0x10010001:File:g7net.inf",
        f"<hash>g7net.infATTR2=0x10010001:OSAttr:{NT6_X64_OSATTR}",
        "<hash>g7net.sys=g7net.sys",
        f"<hash>g7net.sysATTR1=0x10010001:File:g7net.sys",
        f"<hash>g7net.sysATTR2=0x10010001:OSAttr:{NT6_X64_OSATTR}",
        "",
    ])
    cdf_path.parent.mkdir(parents=True, exist_ok=True)
    cdf_path.write_bytes(("\r\n".join(lines)).encode("ascii"))


def encode_catalog(members: list[bytes], list_id: bytes, effective_utc: str,
                   member_alg_oid: str, hwids_lower: list[str], inf_name: str,
                   os_names: str, os_attr: str) -> bytes:
    """Encode a driver package CTL with pre-encoded flat and PE members."""
    def cat_ext(name: str, val: str) -> bytes:
        return der_seq(der_oid(OID_CAT_NAMEVALUE), der_octet(der_cat_name_value(name, val)))

    ext_items = [
        cat_ext("OS", os_names),
        cat_ext("OSAttr", os_attr),
    ]
    for idx, hwid in enumerate(hwids_lower, start=1):
        ext_items.append(cat_ext(f"HWID{idx}", hwid))
    ext_items.append(cat_ext("DRIVERS", inf_name))

    # Win7 can enumerate an unsorted catalog but fail to find a member by
    # hash (SetupAPI 0xE000024B). Sort by subjectIdentifier, not the length
    # or the attributes of its enclosing DER sequence.
    def subject_id(member: bytes) -> bytes:
        _, body, _ = parse_tlv(member)
        tag, identifier, _ = parse_tlv(body)
        require(tag == 0x04, "catalog member has no subject identifier")
        return identifier

    ctl = der_seq(
        der_seq(der_oid(OID_CATALOG_LIST)),
        der_octet(list_id),
        der_utctime(effective_utc),
        der_alg_id(member_alg_oid),
        der_seq(*sorted(members, key=subject_id)),
        der_ctx(0, der_seq(*ext_items)),
    )

    return der_seq(
        der_oid(OID_PKCS7_SIGNED_DATA),
        der_ctx(0, der_seq(
            der_int(1),
            der_set_of(),
            der_seq(der_oid(OID_MS_CTL), der_ctx(0, ctl)),
            der_set_of(),
        )),
    )


def generate_unsigned_cat(
    package_dir: Path,
    out_cat: Path,
    cat_version: int = 1,
    effective_utc: str | None = None,
    cdf_out: Path | None = None,
) -> dict:
    require(cat_version in (1, 2), f"unsupported catalog version: {cat_version}")
    inf_path = package_dir / "g7net.inf"
    sys_path = package_dir / "g7net.sys"

    inf_info = audit_inf(inf_path, expected_catalog="g7net.cat")
    sys_info = audit_g7net_sys(sys_path, require_signed=False)

    hash_name = "sha1" if cat_version == 1 else "sha256"
    hash_oid = OID_SHA1 if cat_version == 1 else OID_SHA256
    member_alg_oid = OID_CATALOG_LIST_MEMBER_V1 if cat_version == 1 else OID_CATALOG_LIST_MEMBER_V2

    sys_digest = bytes.fromhex(sys_info[f"authenticode_{hash_name}"])
    inf_digest = bytes.fromhex(inf_info[f"flat_{hash_name}"])

    m_sys = build_ctl_member(
        digest_bytes=sys_digest,
        spc_indirect=build_spc_pe_indirect(sys_digest, hash_oid),
        sip_guid=GUID_SIP_PE,
        filename="g7net.sys",
        cat_version=cat_version,
    )
    m_inf = build_ctl_member(
        digest_bytes=inf_digest,
        spc_indirect=build_spc_flat_indirect(inf_digest, hash_oid),
        sip_guid=GUID_SIP_FLAT,
        filename="g7net.inf",
        cat_version=cat_version,
    )

    if effective_utc is None:
        effective_utc = datetime.now(timezone.utc).strftime("%y%m%d%H%M%SZ")
    require(bool(re.fullmatch(r"\d{12}Z", effective_utc)), f"invalid UTCTime: {effective_utc}")

    list_id = hashlib.sha256(
        b"Glass7-NT6-x64-CAT\x00" + bytes([cat_version]) + sys_digest + inf_digest
    ).digest()[:16]

    unsigned_pkcs7 = encode_catalog(
        [m_sys, m_inf], list_id, effective_utc, member_alg_oid, inf_info["hwids_lower"],
        "g7net.inf", NT6_X64_OS_STR, NT6_X64_OSATTR,
    )
    out_cat.parent.mkdir(parents=True, exist_ok=True)
    out_cat.write_bytes(unsigned_pkcs7)

    if cdf_out is not None:
        write_makecat_cdf(cdf_out, "g7net.cat", cat_version, inf_info["hwids_lower"])

    return {
        "catalog_version": cat_version,
        "member_hash_algorithm": hash_name.upper(),
        "effective_utc": effective_utc,
        "list_identifier_hex": list_id.hex().upper(),
        "os": NT6_X64_OS_STR,
        "os_attr": NT6_X64_OSATTR,
        "hwids": inf_info["hwids_lower"],
        "members": [
            {
                "file": "g7net.sys",
                "sip_guid": GUID_SIP_PE,
                "digest_algorithm": hash_name.upper(),
                "digest": sys_digest.hex().upper(),
            },
            {
                "file": "g7net.inf",
                "sip_guid": GUID_SIP_FLAT,
                "digest_algorithm": hash_name.upper(),
                "digest": inf_digest.hex().upper(),
            },
        ],
        "unsigned_cat_size_bytes": len(unsigned_pkcs7),
    }


# =============================================================================
# Full Offline Signed Catalog Parser & Package Verifier
# =============================================================================

def parse_signed_cat_ctl(cat_bytes: bytes) -> dict:
    tag, ci_body, end_off = parse_tlv(cat_bytes, 0)
    require(tag == 0x30 and end_off == len(cat_bytes), "CAT outer ContentInfo must be a single DER SEQUENCE")
    ci_items = parse_children(ci_body)
    require(len(ci_items) == 2 and ci_items[0][0] == 0x06 and ci_items[1][0] == 0xA0,
            "CAT malformed PKCS#7 ContentInfo")
    require(decode_oid(ci_items[0][1]) == OID_PKCS7_SIGNED_DATA, "CAT outer contentType is not PKCS#7 SignedData")

    sd_tag, sd_body, sd_end = parse_tlv(ci_items[1][1], 0)
    require(sd_tag == 0x30 and sd_end == len(ci_items[1][1]), "CAT malformed SignedData SEQUENCE")
    sd_items = parse_children(sd_body)
    require(len(sd_items) >= 4, "CAT SignedData missing required fields")
    require(sd_items[0][0] == 0x02 and decode_int(sd_items[0][1]) >= 1, "CAT invalid SignedData version")
    require(sd_items[1][0] == 0x31 and len(parse_children(sd_items[1][1])) >= 1,
            "CAT SignedData has empty digestAlgorithms (unsigned?)")

    # encapContentInfo
    eci_tag, eci_body = sd_items[2]
    require(eci_tag == 0x30, "CAT malformed encapContentInfo")
    eci_items = parse_children(eci_body)
    require(len(eci_items) == 2 and eci_items[0][0] == 0x06 and decode_oid(eci_items[0][1]) == OID_MS_CTL,
            "CAT encapContentInfo is not MS_CTL_OBJID (1.3.6.1.4.1.311.10.1)")
    require(eci_items[1][0] == 0xA0, "CAT missing [0] EXPLICIT CertificateTrustList")

    # Verify signerInfos is non-empty (last SET in SignedData)
    signer_sets = [body for t, body in sd_items[3:] if t == 0x31]
    require(len(signer_sets) >= 1 and len(parse_children(signer_sets[-1])) >= 1,
            "CAT SignedData has no SignerInfo entries (unsigned)")

    ctl_tag, ctl_body, ctl_end = parse_tlv(eci_items[1][1], 0)
    require(ctl_tag == 0x30 and ctl_end == len(eci_items[1][1]), "CAT malformed CertificateTrustList")
    ctl_items = parse_children(ctl_body)

    idx = 0
    # Optional version (INTEGER)
    if idx < len(ctl_items) and ctl_items[idx][0] == 0x02:
        idx += 1
    # subjectUsage (SEQUENCE OF OID)
    require(idx < len(ctl_items) and ctl_items[idx][0] == 0x30, "CTL missing subjectUsage")
    usage_oids = [decode_oid(v) for t, v in parse_children(ctl_items[idx][1]) if t == 0x06]
    require(OID_CATALOG_LIST in usage_oids, f"CTL subjectUsage missing szOID_CATALOG_LIST: {usage_oids}")
    idx += 1

    # Optional listIdentifier (OCTET STRING)
    list_id_hex = ""
    if idx < len(ctl_items) and ctl_items[idx][0] == 0x04:
        list_id_hex = ctl_items[idx][1].hex().upper()
        idx += 1
    # Optional sequenceNumber (INTEGER)
    if idx < len(ctl_items) and ctl_items[idx][0] == 0x02:
        idx += 1
    # ctlThisUpdate (UTCTime 0x17 or GeneralizedTime 0x18)
    require(idx < len(ctl_items) and ctl_items[idx][0] in (0x17, 0x18), "CTL missing effectiveDate")
    effective_utc = ctl_items[idx][1].decode("ascii")
    idx += 1
    # Optional ctlNextUpdate
    if idx < len(ctl_items) and ctl_items[idx][0] in (0x17, 0x18):
        idx += 1

    # subjectAlgorithm (SEQUENCE { OID, ... })
    require(idx < len(ctl_items) and ctl_items[idx][0] == 0x30, "CTL missing subjectAlgorithm")
    subj_alg_items = parse_children(ctl_items[idx][1])
    subj_alg_oid = decode_oid(subj_alg_items[0][1])
    require(subj_alg_oid in (OID_CATALOG_LIST_MEMBER_V1, OID_CATALOG_LIST_MEMBER_V2),
            f"CTL unexpected subjectAlgorithm OID: {subj_alg_oid}")
    cat_version = 1 if subj_alg_oid == OID_CATALOG_LIST_MEMBER_V1 else 2
    idx += 1

    # trustedSubjects (SEQUENCE OF CTLSubject)
    require(idx < len(ctl_items) and ctl_items[idx][0] == 0x30, "CTL missing trustedSubjects")
    members: list[dict] = []
    for st, sb in parse_children(ctl_items[idx][1]):
        require(st == 0x30, "CTLSubject must be SEQUENCE")
        s_parts = parse_children(sb)
        require(len(s_parts) == 2 and s_parts[0][0] == 0x04 and s_parts[1][0] == 0x31,
                "CTLSubject malformed")
        subj_id_raw = s_parts[0][1]
        subj_id_display = (
            decode_utf16le_z(subj_id_raw) if cat_version == 1 else subj_id_raw.hex().upper()
        )
        m_rec: dict = {
            "subject_identifier": subj_id_display,
            "name_values": {},
        }
        for at, ab in parse_children(s_parts[1][1]):
            require(at == 0x30, "CTLSubject Attribute must be SEQUENCE")
            a_parts = parse_children(ab)
            require(len(a_parts) == 2 and a_parts[0][0] == 0x06 and a_parts[1][0] == 0x31,
                    "CTLSubject Attribute malformed")
            a_oid = decode_oid(a_parts[0][1])
            vals = parse_children(a_parts[1][1])
            if a_oid == OID_SPC_INDIRECT_DATA:
                require(len(vals) == 1 and vals[0][0] == 0x30, "SPC_INDIRECT_DATA malformed")
                ind_parts = parse_children(vals[0][1])
                require(len(ind_parts) == 2 and ind_parts[0][0] == 0x30 and ind_parts[1][0] == 0x30,
                        "SpcIndirectDataContent malformed")
                data_parts = parse_children(ind_parts[0][1])
                m_rec["spc_data_oid"] = decode_oid(data_parts[0][1])
                if m_rec["spc_data_oid"] == OID_SPC_SIPINFO:
                    sip_parts = parse_children(data_parts[1][1])
                    require(len(sip_parts) >= 2 and sip_parts[1][0] == 0x04 and len(sip_parts[1][1]) == 16,
                            "SpcSipInfo missing 16-byte GUID")
                    m_rec["spc_sip_guid"] = "{" + str(uuid.UUID(bytes_le=sip_parts[1][1])).upper() + "}"
                di_parts = parse_children(ind_parts[1][1])
                alg_parts = parse_children(di_parts[0][1])
                d_oid = decode_oid(alg_parts[0][1])
                m_rec["digest_oid"] = d_oid
                m_rec["digest_algorithm"] = (
                    "SHA1" if d_oid == OID_SHA1 else ("SHA256" if d_oid == OID_SHA256 else d_oid)
                )
                m_rec["digest"] = di_parts[1][1].hex().upper()
            elif a_oid == OID_CAT_MEMBERINFO:
                require(len(vals) == 1 and vals[0][0] == 0x30, "CAT_MEMBERINFO malformed")
                mi_parts = parse_children(vals[0][1])
                m_rec["member_sip_guid"] = decode_bmpstr(mi_parts[0][1]).upper()
                m_rec["member_cert_version"] = decode_int(mi_parts[1][1])
            elif a_oid == OID_CAT_NAMEVALUE:
                for vt, vb in vals:
                    require(vt == 0x30, "CAT_NAMEVALUE malformed")
                    nv_parts = parse_children(vb)
                    nv_tag = decode_bmpstr(nv_parts[0][1])
                    nv_flags = decode_int(nv_parts[1][1])
                    nv_val = decode_utf16le_z(nv_parts[2][1])
                    m_rec["name_values"][nv_tag] = {"flags": f"0x{nv_flags:08x}", "value": nv_val}
        members.append(m_rec)
    idx += 1

    # ctlExtensions [0] EXPLICIT SEQUENCE OF Extension
    cat_attrs: dict[str, dict] = {}
    if idx < len(ctl_items) and ctl_items[idx][0] == 0xA0:
        ext_seq_tag, ext_seq_body, _ = parse_tlv(ctl_items[idx][1], 0)
        require(ext_seq_tag == 0x30, "ctlExtensions must be SEQUENCE OF Extension")
        for et, eb in parse_children(ext_seq_body):
            require(et == 0x30, "Extension must be SEQUENCE")
            e_parts = parse_children(eb)
            e_oid = decode_oid(e_parts[0][1])
            if e_oid == OID_CAT_NAMEVALUE:
                nv_octet = e_parts[-1][1]
                nv_tag_t, nv_body, _ = parse_tlv(nv_octet, 0)
                require(nv_tag_t == 0x30, "Extension CAT_NAMEVALUE must be SEQUENCE")
                nv_parts = parse_children(nv_body)
                nv_tag = decode_bmpstr(nv_parts[0][1])
                nv_flags = decode_int(nv_parts[1][1])
                nv_val = decode_utf16le_z(nv_parts[2][1])
                cat_attrs[nv_tag] = {"flags": f"0x{nv_flags:08x}", "value": nv_val}

    return {
        "catalog_version": cat_version,
        "subject_algorithm_oid": subj_alg_oid,
        "list_identifier_hex": list_id_hex,
        "effective_utc": effective_utc,
        "catalog_attributes": cat_attrs,
        "members": members,
    }


def run_osslsigncode_verify(
    osslsigncode_bin: str,
    target_file: Path,
    ca_pem: Path,
    leaf_sha256: str,
    catalog_file: Path | None = None,
    sig_index: int | None = None,
) -> dict:
    cmd = [
        osslsigncode_bin,
        "verify",
        "-in", str(target_file),
        "-CAfile", str(ca_pem),
        "-require-leaf-hash", f"sha256:{leaf_sha256.lower()}",
        "-ignore-cdp",
        "-ignore-crl",
        "-verbose",
    ]
    if catalog_file is not None:
        cmd.extend(["-c", str(catalog_file)])
    if sig_index is not None:
        cmd.extend(["-index", str(sig_index)])

    res = subprocess.run(cmd, capture_output=True, text=True)
    out = (res.stdout or "") + "\n" + (res.stderr or "")
    sig_ok = bool(re.search(r"Signature verification:\s*ok", out, re.I))
    succeeded = bool(re.search(r"^Succeeded\s*$", out, re.M))
    in_catalog = bool(re.search(r"File is signed in catalog:", out))
    cur_m = re.search(r"Current message digest\s*:\s*([0-9A-Fa-f]+)", out)
    calc_m = re.search(r"Calculated message digest\s*:\s*([0-9A-Fa-f]+)", out)
    alg_m = re.search(r"Message digest algorithm\s*:\s*(\S+)", out)

    errors = []
    if res.returncode != 0:
        errors.append(f"osslsigncode verify rc={res.returncode}")
    if not sig_ok:
        errors.append("missing 'Signature verification: ok'")
    if not succeeded:
        errors.append("missing 'Succeeded'")
    if catalog_file is not None:
        if not in_catalog:
            errors.append("missing 'File is signed in catalog:'")
        if not cur_m or not calc_m or cur_m.group(1).upper() != calc_m.group(1).upper():
            errors.append("catalog PE digest mismatch")

    require(not errors, f"osslsigncode verify failed ({target_file.name}): {'; '.join(errors)}\n{out.strip()}")
    return {
        "target": target_file.name,
        "catalog": catalog_file.name if catalog_file else None,
        "index": sig_index,
        "reported_algorithm": alg_m.group(1).upper() if alg_m else "",
        "current_digest": cur_m.group(1).upper() if cur_m else "",
        "calculated_digest": calc_m.group(1).upper() if calc_m else "",
        "file_signed_in_catalog": in_catalog,
        "signature_verification_ok": sig_ok,
        "passed": True,
    }


def verify_signed_package(
    package_dir: Path,
    cat_path: Path,
    ca_pem: Path,
    leaf_sha256: str,
    osslsigncode_bin: str,
    openssl_bin: str,
    expected_sys_sign_mode: str,
) -> dict:
    sys_path = package_dir / "g7net.sys"
    inf_path = package_dir / "g7net.inf"

    # 1. Audit g7net.sys PE32+, checksum, Vista-RTM imports, and embedded signature presence
    sys_audit = audit_g7net_sys(sys_path, require_signed=True)

    # 2. Audit g7net.inf strict ASCII/CRLF, CatalogFile=g7net.cat, NTamd64.6.0, PCnet-only HWIDs
    inf_audit = audit_inf(inf_path, expected_catalog=cat_path.name)

    # 3. Verify embedded PE signature(s) on g7net.sys
    expected_pe_indices = [0, 1] if expected_sys_sign_mode == "dual" else [0]
    sys_sig_checks = [
        run_osslsigncode_verify(osslsigncode_bin, sys_path, ca_pem, leaf_sha256, sig_index=idx)
        for idx in expected_pe_indices
    ]

    # 4. Verify signed g7net.cat PKCS#7 signature via osslsigncode AND openssl pkcs7
    cat_sig_check = run_osslsigncode_verify(osslsigncode_bin, cat_path, ca_pem, leaf_sha256)
    p7 = subprocess.run(
        [openssl_bin, "pkcs7", "-inform", "DER", "-in", str(cat_path), "-print_certs"],
        capture_output=True, text=True,
    )
    require(p7.returncode == 0 and "BEGIN CERTIFICATE" in p7.stdout,
            f"openssl pkcs7 failed to extract signer cert from {cat_path.name}: {p7.stderr}")
    x509_fp = subprocess.run(
        [openssl_bin, "x509", "-noout", "-fingerprint", "-sha256"],
        input=p7.stdout, capture_output=True, text=True,
    )
    require(x509_fp.returncode == 0, f"openssl x509 fingerprint failed: {x509_fp.stderr}")
    embedded_cat_cert_sha256 = re.sub(r"^.*=", "", x509_fp.stdout.strip()).replace(":", "").lower()
    require(embedded_cat_cert_sha256 == leaf_sha256.lower(),
            f"CAT embedded signer cert SHA-256 mismatch: {embedded_cat_cert_sha256} != {leaf_sha256.lower()}")

    # 5. Verify g7net.sys against g7net.cat via osslsigncode verify -c
    sys_in_cat_check = run_osslsigncode_verify(
        osslsigncode_bin, sys_path, ca_pem, leaf_sha256, catalog_file=cat_path
    )

    # 6. Full DER ASN.1 CTL inspection and member digest verification for BOTH g7net.sys and g7net.inf
    cat_bytes = cat_path.read_bytes()
    ctl = parse_signed_cat_ctl(cat_bytes)
    cat_ver = ctl["catalog_version"]
    alg_key = "sha1" if cat_ver == 1 else "sha256"

    # Check catalog-level attributes (OS, OSAttr, HWIDs)
    cat_attrs = ctl["catalog_attributes"]
    require("OS" in cat_attrs and "VistaX64" in cat_attrs["OS"]["value"]
            and "7X64" in cat_attrs["OS"]["value"]
            and "8X64" in cat_attrs["OS"]["value"]
            and "6_3X64" in cat_attrs["OS"]["value"],
            f"CAT missing NT 6.0-6.3 x64 OS attribute: {cat_attrs.get('OS')}")
    cat_hwids = {
        v["value"].lower()
        for k, v in cat_attrs.items()
        if k.upper().startswith("HWID")
    }
    require(set(inf_audit["hwids_lower"]).issubset(cat_hwids),
            f"CAT HWID attributes {sorted(cat_hwids)} missing INF HWIDs {inf_audit['hwids_lower']}")

    by_file: dict[str, dict] = {}
    for m in ctl["members"]:
        f_nv = m["name_values"].get("File", {}).get("value", "")
        require(f_nv, "CAT member missing File attribute")
        by_file[f_nv.lower()] = m

    require("g7net.sys" in by_file and "g7net.inf" in by_file,
            f"CAT missing required members (found: {sorted(by_file.keys())})")

    # Verify g7net.sys member entry
    m_sys = by_file["g7net.sys"]
    expected_sys_digest = sys_audit[f"authenticode_{alg_key}"]
    require(m_sys.get("digest") == expected_sys_digest,
            f"CAT g7net.sys digest mismatch: cat={m_sys.get('digest')} on_disk={expected_sys_digest}")
    require(m_sys.get("subject_identifier", "").upper() == expected_sys_digest,
            f"CAT g7net.sys subjectIdentifier mismatch")
    require(m_sys.get("spc_data_oid") == OID_SPC_PE_IMAGE_DATA,
            f"CAT g7net.sys SPC data OID mismatch: {m_sys.get('spc_data_oid')}")
    require(m_sys.get("member_sip_guid") == GUID_SIP_PE,
            f"CAT g7net.sys SIP GUID mismatch: {m_sys.get('member_sip_guid')}")
    sys_osattr = m_sys["name_values"].get("OSAttr", {}).get("value", "")
    for tok in ("2:6.0", "2:6.1", "2:6.2", "2:6.3"):
        require(tok in sys_osattr, f"CAT g7net.sys OSAttr missing {tok}: {sys_osattr}")

    # Verify g7net.inf member entry (flat file digest + Flat SIP GUID + OSAttr)
    m_inf = by_file["g7net.inf"]
    expected_inf_digest = inf_audit[f"flat_{alg_key}"]
    require(m_inf.get("digest") == expected_inf_digest,
            f"CAT g7net.inf digest mismatch: cat={m_inf.get('digest')} on_disk={expected_inf_digest}")
    require(m_inf.get("subject_identifier", "").upper() == expected_inf_digest,
            f"CAT g7net.inf subjectIdentifier mismatch")
    require(m_inf.get("spc_data_oid") == OID_SPC_SIPINFO,
            f"CAT g7net.inf SPC data OID mismatch: {m_inf.get('spc_data_oid')}")
    require(m_inf.get("spc_sip_guid") == GUID_SIP_FLAT,
            f"CAT g7net.inf SpcSipInfo GUID mismatch: {m_inf.get('spc_sip_guid')}")
    require(m_inf.get("member_sip_guid") == GUID_SIP_FLAT,
            f"CAT g7net.inf member SIP GUID mismatch: {m_inf.get('member_sip_guid')}")
    inf_osattr = m_inf["name_values"].get("OSAttr", {}).get("value", "")
    for tok in ("2:6.0", "2:6.1", "2:6.2", "2:6.3"):
        require(tok in inf_osattr, f"CAT g7net.inf OSAttr missing {tok}: {inf_osattr}")

    return {
        "verified": True,
        "sys_audit": sys_audit,
        "inf_audit": inf_audit,
        "sys_embedded_signatures": sys_sig_checks,
        "cat_signature": cat_sig_check,
        "cat_embedded_cert_sha256": embedded_cat_cert_sha256,
        "sys_verified_in_catalog": sys_in_cat_check,
        "cat_file_sha256": hashlib.sha256(cat_bytes).hexdigest(),
        "cat_size_bytes": len(cat_bytes),
        "ctl": ctl,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="Glass7 NT6 AMD64 PnP network package catalog & audit helper")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_inf = sub.add_parser("stage-inf")
    p_inf.add_argument("--src", required=True, type=Path)
    p_inf.add_argument("--dst", required=True, type=Path)
    p_inf.add_argument("--catalog", default="g7net.cat")

    p_sys = sub.add_parser("audit-sys")
    p_sys.add_argument("--sys", required=True, type=Path)
    p_sys.add_argument("--require-signed", action="store_true")

    p_gen = sub.add_parser("generate")
    p_gen.add_argument("--package-dir", required=True, type=Path)
    p_gen.add_argument("--out", required=True, type=Path)
    p_gen.add_argument("--cat-version", type=int, default=1, choices=(1, 2))
    p_gen.add_argument("--effective-utc", default=None)
    p_gen.add_argument("--cdf-out", type=Path, default=None)

    p_ver = sub.add_parser("verify")
    p_ver.add_argument("--package-dir", required=True, type=Path)
    p_ver.add_argument("--cat", required=True, type=Path)
    p_ver.add_argument("--ca-pem", required=True, type=Path)
    p_ver.add_argument("--leaf-sha256", required=True)
    p_ver.add_argument("--osslsigncode", required=True)
    p_ver.add_argument("--openssl", required=True)
    p_ver.add_argument("--sys-sign-mode", default="dual", choices=("dual", "sha256", "sha1"))

    args = parser.parse_args()
    try:
        if args.cmd == "stage-inf":
            res = stage_inf(args.src, args.dst, args.catalog)
        elif args.cmd == "audit-sys":
            res = audit_g7net_sys(args.sys, require_signed=args.require_signed)
        elif args.cmd == "generate":
            res = generate_unsigned_cat(
                package_dir=args.package_dir,
                out_cat=args.out,
                cat_version=args.cat_version,
                effective_utc=args.effective_utc,
                cdf_out=args.cdf_out,
            )
        elif args.cmd == "verify":
            res = verify_signed_package(
                package_dir=args.package_dir,
                cat_path=args.cat,
                ca_pem=args.ca_pem,
                leaf_sha256=args.leaf_sha256,
                osslsigncode_bin=args.osslsigncode,
                openssl_bin=args.openssl,
                expected_sys_sign_mode=args.sys_sign_mode,
            )
        else:
            raise NetPackageError(f"unknown command: {args.cmd}")
    except NetPackageError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    print(json.dumps(res, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
