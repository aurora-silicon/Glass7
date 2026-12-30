#!/usr/bin/env python3
"""Standalone host E2E verifier for Glass7 NT 6.0-6.3 x64 NDIS 6.0 network driver.

Zero third-party dependencies and zero GlassXP/Glass9x dependencies.
Verifies:
1. PE32+ AMD64 binary structure for g7net.sys and g7netbind.exe:
   - Machine 0x8664, PE32+ magic 0x020B, OS/Subsystem 6.0, exact CheckSumMappedFile
   - Timestamp == 0, non-empty DIR64 .reloc, valid .pdata UNWIND_INFO v1, zero W+X
   - Strict Vista-RTM (NT 6.0) baseline NDIS.SYS + HAL.DLL import allow-list for
     g7net.sys (zero NTOSKRNL, zero DbgPrint, zero CRT, zero user-mode DLLs,
     zero NDIS 6.1+ exports)
   - Zero FPU/MMX/SSE/AVX instructions in Ring-0 g7net.sys disassembly
   - Zero Ring-3 port I/O instructions and strict Win32 import allow-list for
     g7netbind.exe
2. INF audit for g7net.inf (pure ASCII, CRLF-only, NTamd64.6.0, explicit PCnet
   1022:2000 IDs only, mandatory *IfType/*MediaType/*PhysicalMediaType, %12%,
   UpperRange=ndis5, LowerRange=ethernet, no missing CatalogFile).
3. Deterministic rebuild SHA-256 parity across clean scratch rebuild.
4. Host-emulated ASan/UBSan E2E execution of g7net.c against:
   (a) Self-contained Am79C970 PCnet-PCI + RFC 2131 DHCP wire-level emulator
   (b) Real Mu AuroraCsmPcnetImpl.h firmware implementation (when present in workspace)
5. Host-emulated ASan/UBSan E2E execution of g7netbind.c (NT 6.0-6.3, binding,
   DHCP validation, Apple PCI 106B fail-closed guard, PII leakage torture test).
"""

from __future__ import annotations

import argparse
import array
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

DIR = Path(__file__).resolve().parent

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

ALLOWED_G7NETBIND_EXE_IMPORTS = {
    "ADVAPI32.DLL": {
        "RegCloseKey",
        "RegOpenKeyExA",
        "RegQueryValueExA",
    },
    "KERNEL32.DLL": {
        "ExitProcess",
        "FreeLibrary",
        "GetCommandLineA",
        "GetFileAttributesA",
        "GetFullPathNameA",
        "GetLastError",
        "GetModuleHandleA",
        "GetProcAddress",
        "GetProcessHeap",
        "GetStdHandle",
        "GetVersionExA",
        "HeapAlloc",
        "HeapFree",
        "LoadLibraryA",
        "WriteFile",
    },
    "SETUPAPI.DLL": {
        "CM_Get_DevNode_Status",
        "SetupDiDestroyDeviceInfoList",
        "SetupDiEnumDeviceInfo",
        "SetupDiGetClassDevsA",
        "SetupDiGetDeviceRegistryPropertyA",
    },
}

FORBIDDEN_RING0_SIMD_FPU_RE = re.compile(
    r"\b(xmm\d+|ymm\d+|zmm\d+|mm[0-7]|st\(\d+\)|"
    r"movap[sd]|movup[sd]|movdqa|movdqu|movs[sd]|pxor|por|pand|emms|"
    r"fld[a-z0-9]*|fst[a-z0-9]*|fadd[a-z0-9]*|fmul[a-z0-9]*|fdiv[a-z0-9]*)\b",
    re.IGNORECASE,
)

FORBIDDEN_RING3_PORTIO_RE = re.compile(
    r"^(in[bwl]?|out[bwl]?|ins[bwd]?|outs[bwd]?)\b",
    re.IGNORECASE,
)


def require(cond: bool, msg: str) -> None:
    if not cond:
        raise SystemExit(f"G7NET VERIFY FAILED: {msg}")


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


def rva_to_off(rva: int, sections: list[tuple[str, int, int, int, int, int]], hdr_sz: int, flen: int) -> int | None:
    if rva < hdr_sz and rva < flen:
        return rva
    for _, vsz, vaddr, rsz, roff, _ in sections:
        span = max(vsz, rsz)
        if span > 0 and vaddr <= rva < vaddr + span:
            delta = rva - vaddr
            if delta < rsz and roff + delta < flen:
                return roff + delta
            return None
    return None


def read_cstr(data: bytes, off: int) -> str:
    end = data.find(b"\x00", off)
    require(end != -1, f"Unterminated string at offset 0x{off:x}")
    return data[off:end].decode("ascii")


def audit_pe32_plus(
    path: Path,
    *,
    is_sys: bool,
    allowlist: dict[str, set[str]],
    objdump64: str,
) -> dict:
    require(path.is_file(), f"Missing output: {path}")
    data = path.read_bytes()
    require(len(data) >= 0x100 and data[:2] == b"MZ", f"{path.name}: invalid MZ header")
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    require(data[e_lfanew : e_lfanew + 4] == b"PE\x00\x00", f"{path.name}: missing PE signature")

    machine, nsec, timestamp, _, _, opt_sz, chars = struct.unpack_from("<HHIIIHH", data, e_lfanew + 4)
    require(machine == 0x8664, f"{path.name}: machine 0x{machine:04x} != 0x8664 (AMD64)")
    require(timestamp == 0, f"{path.name}: non-zero PE timestamp {timestamp}")

    opt = e_lfanew + 24
    magic = struct.unpack_from("<H", data, opt)[0]
    require(magic == 0x020B, f"{path.name}: magic 0x{magic:04x} != 0x020B (PE32+)")

    entry_rva = struct.unpack_from("<I", data, opt + 16)[0]
    image_base = struct.unpack_from("<Q", data, opt + 24)[0]
    sec_align, file_align = struct.unpack_from("<II", data, opt + 32)
    os_maj, os_min, _, _, sub_maj, sub_min = struct.unpack_from("<HHHHHH", data, opt + 40)
    img_sz, hdr_sz, stored_csum, subsys, dll_chars = struct.unpack_from("<IIIHH", data, opt + 56)
    num_dirs = struct.unpack_from("<I", data, opt + 108)[0]

    calc_csum = compute_pe_checksum(data, opt + 64)
    require(stored_csum != 0 and stored_csum == calc_csum,
            f"{path.name}: invalid PE checksum stored=0x{stored_csum:08x} calc=0x{calc_csum:08x}")
    require((os_maj, os_min) == (6, 0), f"{path.name}: OS version {(os_maj, os_min)} != (6, 0)")
    require((sub_maj, sub_min) == (6, 0), f"{path.name}: SubsystemVersion {(sub_maj, sub_min)} != (6, 0)")
    require(sec_align == 0x1000 and file_align == 0x200,
            f"{path.name}: unexpected alignments sec=0x{sec_align:x} file=0x{file_align:x}")

    if is_sys:
        require(subsys == 1, f"{path.name}: Subsystem {subsys} != 1 (NATIVE)")
        require(image_base == 0x140000000, f"{path.name}: ImageBase 0x{image_base:x} != 0x140000000")
        require((dll_chars & 0x0080) == 0, f"{path.name}: FORCE_INTEGRITY must not be set on unsigned build")
        require((dll_chars & 0x0140) == 0x0140, f"{path.name}: expected DYNAMIC_BASE|NX_COMPAT (0x0140)")
        require((chars & 0x0001) == 0, f"{path.name}: relocations must not be stripped")
    else:
        require(subsys == 3, f"{path.name}: Subsystem {subsys} != 3 (WINDOWS_CUI)")

    dirs = [struct.unpack_from("<II", data, opt + 112 + i * 8) for i in range(min(num_dirs, 16))]
    sec_off = opt + opt_sz
    sections = []
    wx_sections = []
    entry_exec = False
    for i in range(nsec):
        o = sec_off + i * 40
        name = data[o : o + 8].split(b"\x00", 1)[0].decode("ascii", errors="replace")
        vsz, vaddr, rsz, roff, _, _, _, _, schars = struct.unpack_from("<IIIIIIHHI", data, o + 8)
        sections.append((name, vsz, vaddr, rsz, roff, schars))
        if (schars & 0x80000000) and (schars & 0x20000000):
            wx_sections.append(name)
        span = max(vsz, rsz)
        if vaddr <= entry_rva < vaddr + span and (schars & 0x20000000):
            entry_exec = True

    require(not wx_sections, f"{path.name}: forbidden W+X sections: {wx_sections}")
    require(entry_exec, f"{path.name}: entry point 0x{entry_rva:x} not inside executable section")

    # Verify .pdata UNWIND_INFO v1
    exc_rva, exc_sz = dirs[3] if len(dirs) > 3 else (0, 0)
    require(exc_rva != 0 and exc_sz > 0 and (exc_sz % 12) == 0,
            f"{path.name}: missing or misaligned .pdata exception directory")
    exc_off = rva_to_off(exc_rva, sections, hdr_sz, len(data))
    require(exc_off is not None, f"{path.name}: cannot map .pdata")
    unwind_versions = set()
    pdata_count = exc_sz // 12
    for i in range(pdata_count):
        begin_rva, end_rva, unw_rva = struct.unpack_from("<III", data, exc_off + i * 12)
        require(begin_rva < end_rva, f"{path.name}: invalid RUNTIME_FUNCTION [{begin_rva:x}, {end_rva:x})")
        unw_off = rva_to_off(unw_rva, sections, hdr_sz, len(data))
        require(unw_off is not None, f"{path.name}: cannot map UNWIND_INFO at RVA 0x{unw_rva:x}")
        ver = data[unw_off] & 0x07
        unwind_versions.add(ver)
    require(unwind_versions == {1}, f"{path.name}: unexpected UNWIND_INFO versions {sorted(unwind_versions)}")

    # Verify .reloc (DIR64) for kernel driver
    reloc_counts: dict[str, int] = {}
    rel_rva, rel_sz = dirs[5] if len(dirs) > 5 else (0, 0)
    if is_sys:
        require(rel_rva != 0 and rel_sz >= 8, f"{path.name}: missing .reloc directory")
        rel_off = rva_to_off(rel_rva, sections, hdr_sz, len(data))
        require(rel_off is not None, f"{path.name}: cannot map .reloc")
        cur = rel_off
        end = rel_off + rel_sz
        while cur + 8 <= end:
            page_rva, blk_sz = struct.unpack_from("<II", data, cur)
            if blk_sz == 0 and page_rva == 0:
                break
            require(blk_sz >= 8 and (blk_sz % 2) == 0 and cur + blk_sz <= end,
                    f"{path.name}: malformed relocation block size {blk_sz}")
            for pos in range(cur + 8, cur + blk_sz, 2):
                ent = struct.unpack_from("<H", data, pos)[0]
                rtype = ent >> 12
                rname = {0: "ABSOLUTE", 10: "DIR64"}.get(rtype, f"TYPE_{rtype}")
                require(rtype in (0, 10), f"{path.name}: unexpected AMD64 reloc type {rname}")
                reloc_counts[rname] = reloc_counts.get(rname, 0) + 1
            cur += blk_sz
        require(reloc_counts.get("DIR64", 0) >= 1, f"{path.name}: expected >= 1 DIR64 relocation")

    # Verify imports against strict allow-list
    imp_rva, imp_sz = dirs[1] if len(dirs) > 1 else (0, 0)
    require(imp_rva != 0 and imp_sz >= 20, f"{path.name}: missing import directory")
    imp_off = rva_to_off(imp_rva, sections, hdr_sz, len(data))
    require(imp_off is not None, f"{path.name}: cannot map import directory")
    imports: dict[str, set[str]] = {}
    cur = imp_off
    while cur + 20 <= len(data):
        ilt_rva, _, _, name_rva, iat_rva = struct.unpack_from("<IIIII", data, cur)
        if ilt_rva == 0 and name_rva == 0 and iat_rva == 0:
            break
        mod_off = rva_to_off(name_rva, sections, hdr_sz, len(data))
        require(mod_off is not None, f"{path.name}: cannot map import module name")
        mod = read_cstr(data, mod_off).upper()
        if "." not in mod:
            mod += ".DLL"
        thunk_rva = ilt_rva if ilt_rva != 0 else iat_rva
        thunk_off = rva_to_off(thunk_rva, sections, hdr_sz, len(data))
        require(thunk_off is not None, f"{path.name}: cannot map thunk table for {mod}")
        while thunk_off + 8 <= len(data):
            val = struct.unpack_from("<Q", data, thunk_off)[0]
            if val == 0:
                break
            require((val & (1 << 63)) == 0, f"{path.name}: unexpected ordinal import from {mod}")
            hint_off = rva_to_off(val & 0x7FFFFFFF, sections, hdr_sz, len(data))
            require(hint_off is not None, f"{path.name}: cannot map import name for {mod}")
            sym = read_cstr(data, hint_off + 2)
            imports.setdefault(mod, set()).add(sym)
            thunk_off += 8
        cur += 20

    extra_mods = set(imports.keys()) - set(allowlist.keys())
    require(not extra_mods, f"{path.name}: unexpected imported module(s): {sorted(extra_mods)}")
    for mod, syms in imports.items():
        bad = syms - allowlist[mod]
        require(not bad, f"{path.name}: unapproved import(s) from {mod}: {sorted(bad)}")

    # Verify disassembly constraints
    dis = subprocess.check_output([objdump64, "-d", str(path)], text=True)
    bad_insns = []
    for line in dis.splitlines():
        parts = line.split("\t")
        if len(parts) < 3:
            continue
        insn = parts[2].strip()
        if is_sys and FORBIDDEN_RING0_SIMD_FPU_RE.search(insn):
            bad_insns.append(insn)
        if not is_sys and FORBIDDEN_RING3_PORTIO_RE.search(insn):
            bad_insns.append(insn)
    require(not bad_insns, f"{path.name}: forbidden instruction(s) in disassembly: {bad_insns[:5]}")

    return {
        "file": path.name,
        "size_bytes": len(data),
        "sha256": sha256_file(path),
        "format": "PE32+",
        "machine": "0x8664",
        "os_version": f"{os_maj}.{os_min}",
        "subsystem": f"{'NATIVE' if subsys == 1 else 'WINDOWS_CUI'}:{sub_maj}.{sub_min}",
        "checksum": f"0x{stored_csum:08x}",
        "checksum_valid": True,
        "dll_characteristics": f"0x{dll_chars:04x}",
        "pdata_entries": pdata_count,
        "unwind_versions": sorted(unwind_versions),
        "reloc_types": reloc_counts,
        "imports": {k: sorted(v) for k, v in sorted(imports.items())},
        "disasm_check": "ZERO_FPU_SSE" if is_sys else "ZERO_RING3_PORT_IO",
    }


def parse_inf(raw: bytes) -> dict[str, list[str]]:
    sec: dict[str, list[str]] = {}
    cur = None
    for line in raw.decode("ascii").splitlines():
        line = line.split(";", 1)[0].strip()
        if not line:
            continue
        if line.startswith("[") and line.endswith("]"):
            cur = sec.setdefault(line[1:-1].strip().lower(), [])
        elif cur is not None:
            cur.append(line.lower())
    return sec


def audit_inf(src: Path, staged: Path) -> dict:
    raw = src.read_bytes()
    require(raw == staged.read_bytes(), f"{staged} differs from {src}")
    require(raw.isascii(), "g7net.inf must be pure ASCII")
    require(not re.search(rb"(?<!\r)\n|\r(?!\n)", raw), "g7net.inf must use strict CRLF line endings")

    sec = parse_inf(raw)
    ver = sec.get("version", [])
    require(any(re.match(r'^signature\s*=\s*"\$windows nt\$"$', l) for l in ver), "missing Signature=$Windows NT$")
    require(any(re.match(r"^class\s*=\s*net$", l) for l in ver), "missing Class=Net")
    require(any(re.match(r"^classguid\s*=\s*\{4d36e972-e325-11ce-bfc1-08002be10318\}$", l) for l in ver),
            "wrong ClassGUID")
    require(any(l.startswith("driverver") for l in ver), "missing DriverVer")
    require(not any(l.startswith("catalogfile") for l in ver),
            "unsigned local INF must not declare nonexistent CatalogFile")

    mfg = sec.get("manufacturer", [])
    require(len(mfg) == 1 and "ntamd64.6.0" in mfg[0], "[Manufacturer] must decorate with NTamd64.6.0")

    models = sec.get("aurora.mfg.ntamd64.6.0", [])
    require(len(models) == 2, f"expected 2 explicit PCnet models, found {len(models)}")
    require(any("pci\\ven_1022&dev_2000&subsys_20001022&rev_02" in m for m in models), "missing exact PCnet subsys ID")
    require(any(m.endswith("pci\\ven_1022&dev_2000") for m in models), "missing PCnet 1022:2000 ID")
    all_lines = [l for lines in sec.values() for l in lines]
    require(not any("cc_0200" in l for l in all_lines), "must not match generic PCI\\CC_0200")
    require(not any("ven_8086" in l or "dev_100e" in l for l in all_lines),
            "must not hijack inbox Intel 8086:100E")
    require(not any("%13%" in l for l in all_lines), "must use %12% (not Win10-only %13%) for NT 6.0-6.3")

    ddi = sec.get("g7net.ndi.ntamd64", [])
    require(sec.get("g7net.ndi.ntamd64.services"), "Missing matching AMD64 Services section")
    require(any(re.match(r"^characteristics\s*=\s*0x84$", l) for l in ddi), "Characteristics != 0x84")
    require(any(re.match(r"^bustype\s*=\s*5$", l) for l in ddi), "BusType != 5")
    require(any(re.match(r"^\*iftype\s*=\s*6$", l) for l in ddi), "missing mandatory NDIS 6.0 *IfType = 6")
    require(any(re.match(r"^\*mediatype\s*=\s*0$", l) for l in ddi), "missing mandatory NDIS 6.0 *MediaType = 0")
    require(any(re.match(r"^\*physicalmediatype\s*=\s*14$", l) for l in ddi),
            "missing mandatory NDIS 6.0 *PhysicalMediaType = 14")

    reg = sec.get("g7net.reg", [])
    require(any('service' in l and '"g7net"' in l for l in reg), "missing Ndi\\Service = g7net")
    require(any('upperrange' in l and '"ndis5"' in l for l in reg), "missing UpperRange = ndis5")
    require(any('lowerrange' in l and '"ethernet"' in l for l in reg), "missing LowerRange = ethernet")

    svc = sec.get("g7net.service", [])
    require(any(re.match(r"^servicebinary\s*=\s*%12%\\g7net\.sys$", l) for l in svc), "ServiceBinary mismatch")
    require(any(re.match(r"^loadordergroup\s*=\s*ndis$", l) for l in svc), "LoadOrderGroup != NDIS")

    return {
        "file": staged.name,
        "size_bytes": len(raw),
        "sha256": sha256_file(staged),
        "ascii_crlf": "PASS",
        "ntamd64_6_0_decorated": "PASS",
        "ndis6_mandatory_keywords": "PASS",
        "matched_hwids": [
            "PCI\\VEN_1022&DEV_2000&SUBSYS_20001022&REV_02",
            "PCI\\VEN_1022&DEV_2000",
        ],
    }


def check_deterministic_rebuild(cc64: str, expected_hashes: dict[str, str]) -> dict:
    with tempfile.TemporaryDirectory() as tmp:
        tmp_out = Path(tmp) / "x64"
        subprocess.run(
            ["make", "-C", str(DIR), f"CC64={cc64}", f"OUT_DIR={tmp_out}", "all"],
            check=True,
            stdout=subprocess.DEVNULL,
        )
        for name, exp in expected_hashes.items():
            got = sha256_file(tmp_out / name)
            require(got == exp, f"Non-deterministic rebuild for {name}: {got} != {exp}")
    return {"status": "PASS", "verified_files": sorted(expected_hashes.keys())}


# =============================================================================
# Host-emulated ASan/UBSan E2E harness for g7net.c (supports both built-in
# PCnet model and Mu's real AuroraCsmPcnetImpl.h!)
# =============================================================================

G7NET_E2E_HARNESS_C = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- Minimal NT 6.0 / NDIS 6.0 Host ABI Shim ---------------- */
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
typedef union {
    struct { ULONG LowPart; LONG HighPart; };
    int64_t QuadPart;
} PHYSICAL_ADDRESS, NDIS_PHYSICAL_ADDRESS, *PNDIS_PHYSICAL_ADDRESS;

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
typedef enum { Internal = 0, Isa, Eisa, MicroChannel, TurboChannel, PCIBus, PCMCIABus } INTERFACE_TYPE;
typedef enum { NdisInterfaceInternal = 0, NdisInterfacePci = 5 } NDIS_INTERFACE_TYPE;
typedef enum { NdisMedium802_3 = 0 } NDIS_MEDIUM;
typedef enum { NdisPhysicalMediumUnspecified = 0, NdisPhysicalMedium802_3 = 14 } NDIS_PHYSICAL_MEDIUM;
typedef enum { NdisHardwareStatusReady = 0 } NDIS_HARDWARE_STATUS;
typedef enum { NdisMediaStateConnected = 0, NdisMediaStateDisconnected = 1 } NDIS_MEDIA_STATE;
typedef enum { MediaConnectStateUnknown = 0, MediaConnectStateConnected = 1, MediaConnectStateDisconnected = 2 } NDIS_MEDIA_CONNECT_STATE;
typedef enum { MediaDuplexStateUnknown = 0, MediaDuplexStateHalf = 1, MediaDuplexStateFull = 2 } NDIS_MEDIA_DUPLEX_STATE;
typedef enum { NdisPauseFunctionsUnsupported = 0 } NDIS_SUPPORTED_PAUSE_FUNCTIONS;
typedef enum { NET_IF_ACCESS_BROADCAST = 2 } NET_IF_ACCESS_TYPE;
typedef enum { NET_IF_DIRECTION_SENDRECEIVE = 0 } NET_IF_DIRECTION_TYPE;
typedef enum { NET_IF_CONNECTION_DEDICATED = 1 } NET_IF_CONNECTION_TYPE;
typedef enum { NdisInterruptModerationNotSupported = 1 } NDIS_INTERRUPT_MODERATION;
typedef enum {
    NdisRequestQueryInformation = 0,
    NdisRequestSetInformation = 1,
    NdisRequestQueryStatistics = 2,
    NdisRequestMethod = 12
} NDIS_REQUEST_TYPE;
typedef enum { NDIS_CONNECT_LINE_BASED = 1, NDIS_CONNECT_MESSAGE_BASED = 2 } NDIS_INTERRUPT_TYPE;
typedef enum { NdisHaltDeviceDisabled = 0, NdisHaltDeviceSurpriseRemoved = 3 } NDIS_HALT_ACTION;
typedef enum { NdisShutdownPowerOff = 0, NdisShutdownBugCheck = 1 } NDIS_SHUTDOWN_ACTION;
typedef enum { NdisDevicePnPEventQueryRemoved = 0, NdisDevicePnPEventSurpriseRemoved = 2 } NDIS_DEVICE_PNP_EVENT;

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

#define NDIS_OBJECT_TYPE_DEFAULT                                     0x80u
#define NDIS_OBJECT_TYPE_SG_DMA_DESCRIPTION                          0x83u
#define NDIS_OBJECT_TYPE_MINIPORT_INTERRUPT                          0x84u
#define NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS             0x8Au
#define NDIS_OBJECT_TYPE_STATUS_INDICATION                           0x98u
#define NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES    0x9Eu
#define NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES         0x9Fu
#define NDIS_OBJECT_TYPE_CONFIGURATION_OBJECT                        0xA9u

#define NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_1              1u
#define NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1     1u
#define NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_1          1u
#define NDIS_MINIPORT_INTERRUPT_REVISION_1                           1u
#define NDIS_SG_DMA_DESCRIPTION_REVISION_1                           1u
#define NDIS_STATUS_INDICATION_REVISION_1                            1u
#define NDIS_CONFIGURATION_OBJECT_REVISION_1                         1u
#define NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1                   1u
#define NDIS_LINK_STATE_REVISION_1                                   1u
#define NDIS_STATISTICS_INFO_REVISION_1                              1u
#define NDIS_INTERRUPT_MODERATION_PARAMETERS_REVISION_1              1u

#define NDIS_MINIPORT_ATTRIBUTES_HARDWARE_DEVICE                     0x00000001u
#define NDIS_MINIPORT_ATTRIBUTES_SURPRISE_REMOVE_OK                  0x00000004u
#define NDIS_MINIPORT_ATTRIBUTES_BUS_MASTER                          0x00000040u
#define NDIS_SEND_FLAGS_DISPATCH_LEVEL                               0x00000001u
#define NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL                      0x00000001u
#define NDIS_RECEIVE_FLAGS_DISPATCH_LEVEL                            0x00000001u
#define NDIS_RECEIVE_FLAGS_RESOURCES                                 0x00000002u
#define NDIS_RETURN_FLAGS_DISPATCH_LEVEL                             0x00000001u
#define NDIS_TEST_SEND_AT_DISPATCH_LEVEL(_f)   (((_f) & 1u) != 0u)
#define NDIS_TEST_RETURN_AT_DISPATCH_LEVEL(_f) (((_f) & 1u) != 0u)

#define NDIS_PACKET_TYPE_DIRECTED       0x00000001u
#define NDIS_PACKET_TYPE_MULTICAST      0x00000002u
#define NDIS_PACKET_TYPE_ALL_MULTICAST  0x00000004u
#define NDIS_PACKET_TYPE_BROADCAST      0x00000008u
#define NDIS_PACKET_TYPE_PROMISCUOUS    0x00000020u

#define NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA  0x00000001u
#define NDIS_MAC_OPTION_TRANSFERS_NOT_PEND   0x00000004u
#define NDIS_MAC_OPTION_NO_LOOPBACK          0x00000008u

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
#define OID_GEN_PHYSICAL_MEDIUM_EX      0x00010213u
#define OID_GEN_XMIT_OK                 0x00020101u
#define OID_GEN_RCV_OK                  0x00020102u
#define OID_GEN_XMIT_ERROR              0x00020103u
#define OID_GEN_RCV_ERROR               0x00020104u
#define OID_GEN_RCV_NO_BUFFER           0x00020105u
#define OID_GEN_STATISTICS              0x00020106u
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
    ULONG64 XmitLinkSpeed;
    ULONG64 RcvLinkSpeed;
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
typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG Flags;
    NDIS_INTERRUPT_MODERATION InterruptModeration;
} NDIS_INTERRUPT_MODERATION_PARAMETERS;

#define NDIS_SIZEOF_LINK_STATE_REVISION_1 sizeof(NDIS_LINK_STATE)
#define NDIS_SIZEOF_LINK_PARAMETERS_REVISION_1 36u
#define NDIS_SIZEOF_STATISTICS_INFO_REVISION_1 sizeof(NDIS_STATISTICS_INFO)
#define NDIS_SIZEOF_INTERRUPT_MODERATION_PARAMETERS_REVISION_1 sizeof(NDIS_INTERRUPT_MODERATION_PARAMETERS)

typedef struct _MDL {
    struct _MDL *Next;
    PUCHAR Buf;
    ULONG  ByteCount;
    ULONG  ByteOffset;
} MDL, *PMDL;

typedef struct _NDIS_SPIN_LOCK { ULONG Locked; } NDIS_SPIN_LOCK, *PNDIS_SPIN_LOCK;

typedef struct {
    UCHAR Type;
    UCHAR ShareDisposition;
    USHORT Flags;
    union {
        struct { PHYSICAL_ADDRESS Start; ULONG Length; } Port;
        struct { PHYSICAL_ADDRESS Start; ULONG Length; } Memory;
        struct { ULONG Level; ULONG Vector; ULONG64 Affinity; } Interrupt;
    } u;
} CM_PARTIAL_RESOURCE_DESCRIPTOR, *PCM_PARTIAL_RESOURCE_DESCRIPTOR;

typedef struct {
    USHORT Version;
    USHORT Revision;
    ULONG  Count;
    CM_PARTIAL_RESOURCE_DESCRIPTOR PartialDescriptors[8];
} NDIS_RESOURCE_LIST, *PNDIS_RESOURCE_LIST;

typedef struct _NET_BUFFER NET_BUFFER, *PNET_BUFFER;
typedef struct _NET_BUFFER_LIST NET_BUFFER_LIST, *PNET_BUFFER_LIST;

struct _NET_BUFFER {
    PNET_BUFFER Next;
    PMDL        CurrentMdl;
    ULONG       CurrentMdlOffset;
    ULONG       DataLength;
    PMDL        MdlChain;
    ULONG       DataOffset;
};

struct _NET_BUFFER_LIST {
    PNET_BUFFER_LIST Next;
    PNET_BUFFER      FirstNetBuffer;
    PVOID            MiniportReserved[2];
    NDIS_HANDLE      SourceHandle;
    NDIS_STATUS      Status;
};

#define NET_BUFFER_NEXT_NB(_nb)            ((_nb)->Next)
#define NET_BUFFER_FIRST_MDL(_nb)          ((_nb)->MdlChain)
#define NET_BUFFER_DATA_LENGTH(_nb)        ((_nb)->DataLength)
#define NET_BUFFER_DATA_OFFSET(_nb)        ((_nb)->DataOffset)
#define NET_BUFFER_CURRENT_MDL(_nb)        ((_nb)->CurrentMdl)
#define NET_BUFFER_CURRENT_MDL_OFFSET(_nb) ((_nb)->CurrentMdlOffset)
#define NET_BUFFER_LIST_NEXT_NBL(_nbl)     ((_nbl)->Next)
#define NET_BUFFER_LIST_FIRST_NB(_nbl)     ((_nbl)->FirstNetBuffer)
#define NET_BUFFER_LIST_STATUS(_nbl)       ((_nbl)->Status)

typedef struct {
    NDIS_OBJECT_HEADER Header;
    UCHAR ProtocolId;
    BOOLEAN fAllocateNetBuffer;
    USHORT ContextSize;
    ULONG PoolTag;
    ULONG DataSize;
} NET_BUFFER_LIST_POOL_PARAMETERS, *PNET_BUFFER_LIST_POOL_PARAMETERS;
#define NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1 sizeof(NET_BUFFER_LIST_POOL_PARAMETERS)

typedef struct _NDIS_OID_REQUEST {
    NDIS_OBJECT_HEADER Header;
    NDIS_REQUEST_TYPE  RequestType;
    NDIS_PORT_NUMBER   PortNumber;
    UINT Timeout;
    PVOID RequestId;
    NDIS_HANDLE RequestHandle;
    union {
        NDIS_OID Oid;
        struct { NDIS_OID Oid; PVOID InformationBuffer; UINT InformationBufferLength; UINT BytesWritten; UINT BytesNeeded; } QUERY_INFORMATION;
        struct { NDIS_OID Oid; PVOID InformationBuffer; UINT InformationBufferLength; UINT BytesRead; UINT BytesNeeded; } SET_INFORMATION;
    } DATA;
} NDIS_OID_REQUEST, *PNDIS_OID_REQUEST;

typedef struct {
    NDIS_OBJECT_HEADER Header;
    NDIS_HANDLE SourceHandle;
    NDIS_PORT_NUMBER PortNumber;
    NDIS_STATUS StatusCode;
    ULONG Flags;
    NDIS_HANDLE DestinationHandle;
    PVOID RequestId;
    PVOID StatusBuffer;
    ULONG StatusBufferSize;
    GUID Guid;
    PVOID NdisReserved[4];
} NDIS_STATUS_INDICATION, *PNDIS_STATUS_INDICATION;
#define NDIS_SIZEOF_STATUS_INDICATION_REVISION_1 sizeof(NDIS_STATUS_INDICATION)

typedef struct {
    NDIS_OBJECT_HEADER Header;
    NDIS_HANDLE NdisHandle;
    ULONG Flags;
} NDIS_CONFIGURATION_OBJECT, *PNDIS_CONFIGURATION_OBJECT;
#define NDIS_SIZEOF_CONFIGURATION_OBJECT_REVISION_1 sizeof(NDIS_CONFIGURATION_OBJECT)

typedef struct {
    NDIS_OBJECT_HEADER Header;
    NDIS_PORT_NUMBER PortNumber;
    NDIS_DEVICE_PNP_EVENT DevicePnPEvent;
    PVOID InformationBuffer;
    ULONG InformationBufferLength;
} NET_DEVICE_PNP_EVENT, *PNET_DEVICE_PNP_EVENT;

typedef struct { NDIS_OBJECT_HEADER Header; ULONG Flags; ULONG PauseReason; } NDIS_MINIPORT_PAUSE_PARAMETERS, *PNDIS_MINIPORT_PAUSE_PARAMETERS;
typedef struct { NDIS_OBJECT_HEADER Header; PVOID RestartAttributes; ULONG Flags; } NDIS_MINIPORT_RESTART_PARAMETERS, *PNDIS_MINIPORT_RESTART_PARAMETERS;

typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG Flags;
    PNDIS_RESOURCE_LIST AllocatedResources;
    NDIS_HANDLE IMDeviceInstanceContext;
    NDIS_HANDLE MiniportAddDeviceContext;
    NET_IFINDEX IfIndex;
    NET_LUID NetLuid;
    PVOID DefaultPortAuthStates;
    PVOID PciDeviceCustomProperties;
} NDIS_MINIPORT_INIT_PARAMETERS, *PNDIS_MINIPORT_INIT_PARAMETERS;

typedef struct {
    NDIS_OBJECT_HEADER Header;
    NDIS_HANDLE MiniportAdapterContext;
    ULONG AttributeFlags;
    UINT CheckForHangTimeInSeconds;
    NDIS_INTERFACE_TYPE InterfaceType;
} NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
#define NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1 sizeof(NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES)

typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG Flags;
    NDIS_MEDIUM MediaType;
    NDIS_PHYSICAL_MEDIUM PhysicalMediumType;
    ULONG MtuSize;
    ULONG64 MaxXmitLinkSpeed, XmitLinkSpeed, MaxRcvLinkSpeed, RcvLinkSpeed;
    NDIS_MEDIA_CONNECT_STATE MediaConnectState;
    NDIS_MEDIA_DUPLEX_STATE  MediaDuplexState;
    ULONG LookaheadSize;
    PVOID PowerManagementCapabilities;
    ULONG MacOptions, SupportedPacketFilters, MaxMulticastListSize;
    USHORT MacAddressLength;
    UCHAR PermanentMacAddress[NDIS_MAX_PHYS_ADDRESS_LENGTH];
    UCHAR CurrentMacAddress[NDIS_MAX_PHYS_ADDRESS_LENGTH];
    PVOID RecvScaleCapabilities;
    NET_IF_ACCESS_TYPE AccessType;
    NET_IF_DIRECTION_TYPE DirectionType;
    NET_IF_CONNECTION_TYPE ConnectionType;
    NET_IFTYPE IfType;
    BOOLEAN IfConnectorPresent;
    ULONG SupportedStatistics, SupportedPauseFunctions, DataBackFillSize, ContextBackFillSize;
    PNDIS_OID SupportedOidList;
    ULONG SupportedOidListLength, AutoNegotiationFlags;
} NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
#define NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_1 sizeof(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES)

typedef union {
    NDIS_OBJECT_HEADER Header;
    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES RegistrationAttributes;
    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES GeneralAttributes;
} NDIS_MINIPORT_ADAPTER_ATTRIBUTES, *PNDIS_MINIPORT_ADAPTER_ATTRIBUTES;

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
    NDIS_OBJECT_HEADER Header;
    UCHAR MajorNdisVersion, MinorNdisVersion, MajorDriverVersion, MinorDriverVersion;
    ULONG Flags;
    SET_OPTIONS_HANDLER SetOptionsHandler;
    MINIPORT_INITIALIZE_HANDLER InitializeHandlerEx;
    MINIPORT_HALT_HANDLER HaltHandlerEx;
    MINIPORT_DRIVER_UNLOAD UnloadHandler;
    MINIPORT_PAUSE_HANDLER PauseHandler;
    MINIPORT_RESTART_HANDLER RestartHandler;
    MINIPORT_OID_REQUEST_HANDLER OidRequestHandler;
    MINIPORT_SEND_NET_BUFFER_LISTS_HANDLER SendNetBufferListsHandler;
    MINIPORT_RETURN_NET_BUFFER_LISTS_HANDLER ReturnNetBufferListsHandler;
    MINIPORT_CANCEL_SEND_HANDLER CancelSendHandler;
    MINIPORT_CHECK_FOR_HANG_HANDLER CheckForHangHandlerEx;
    MINIPORT_RESET_HANDLER ResetHandlerEx;
    MINIPORT_DEVICE_PNP_EVENT_NOTIFY_HANDLER DevicePnPEventNotifyHandler;
    MINIPORT_SHUTDOWN_HANDLER ShutdownHandlerEx;
    MINIPORT_CANCEL_OID_REQUEST_HANDLER CancelOidRequestHandler;
} NDIS_MINIPORT_DRIVER_CHARACTERISTICS, *PNDIS_MINIPORT_DRIVER_CHARACTERISTICS;
#define NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_1 sizeof(NDIS_MINIPORT_DRIVER_CHARACTERISTICS)

typedef struct {
    NDIS_OBJECT_HEADER Header;
    MINIPORT_ISR_HANDLER InterruptHandler;
    MINIPORT_INTERRUPT_DPC_HANDLER InterruptDpcHandler;
    MINIPORT_DISABLE_INTERRUPT_HANDLER DisableInterruptHandler;
    MINIPORT_ENABLE_INTERRUPT_HANDLER EnableInterruptHandler;
    BOOLEAN MsiSupported, MsiSyncWithAllMessages;
    PVOID MessageInterruptHandler, MessageInterruptDpcHandler;
    PVOID DisableMessageInterruptHandler, EnableMessageInterruptHandler;
    NDIS_INTERRUPT_TYPE InterruptType;
    PVOID MessageInfoTable;
} NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS, *PNDIS_MINIPORT_INTERRUPT_CHARACTERISTICS;
#define NDIS_SIZEOF_MINIPORT_INTERRUPT_CHARACTERISTICS_REVISION_1 sizeof(NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS)

typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG Flags, MaximumPhysicalMapping;
    MINIPORT_PROCESS_SG_LIST_HANDLER ProcessSGListHandler;
    MINIPORT_ALLOCATE_SHARED_MEM_COMPLETE_HANDLER SharedMemAllocateCompleteHandler;
    ULONG ScatterGatherListSize;
} NDIS_SG_DMA_DESCRIPTION, *PNDIS_SG_DMA_DESCRIPTION;
#define NDIS_SIZEOF_SG_DMA_DESCRIPTION_REVISION_1 sizeof(NDIS_SG_DMA_DESCRIPTION)

/* ---------------- Simulated Guest RAM + PCnet Hardware + DHCP Server ---------------- */

#define SIM_RAM_BASE 0x00100000u
#define SIM_RAM_SIZE (2u * 1024u * 1024u)
static uint8_t g_sim_ram[SIM_RAM_SIZE];

static const uint8_t SIM_CLIENT_MAC[6] = { 0xACu, 0xDEu, 0x48u, 0x11u, 0x22u, 0x33u };
static const uint8_t SIM_SERVER_MAC[6] = { 0x02u, 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0xEEu };

/* Simulated host wire-level DHCP/ARP peer */
typedef struct {
    int      link_up;
    uint32_t tx_count;
    uint32_t dhcp_discover_seen;
    uint32_t dhcp_request_seen;
    uint32_t arp_req_seen;
    uint32_t last_xid;
    uint8_t  rx_q[16][1600];
    uint32_t rx_len[16];
    uint32_t rx_head, rx_tail, rx_cnt;
} SimWirePeer;

static SimWirePeer g_peer;

static void peer_push_rx(const uint8_t *frame, uint32_t len) {
    assert(g_peer.rx_cnt < 16u);
    memcpy(g_peer.rx_q[g_peer.rx_tail], frame, len);
    g_peer.rx_len[g_peer.rx_tail] = len;
    g_peer.rx_tail = (g_peer.rx_tail + 1u) % 16u;
    g_peer.rx_cnt++;
}

static void peer_send_dhcp_reply(uint8_t msg_type, uint32_t xid, const uint8_t client_mac[6]) {
    uint8_t f[342];
    memset(f, 0, sizeof(f));
    /* Ethernet II broadcast (tests broadcast RX for DHCP) */
    memset(f + 0, 0xFF, 6);
    memcpy(f + 6, SIM_SERVER_MAC, 6);
    f[12] = 0x08; f[13] = 0x00;
    /* Minimal IPv4 + UDP 67->68 + BOOTP/DHCP */
    uint8_t *ip = f + 14;
    ip[0] = 0x45; ip[2] = (328 >> 8); ip[3] = (328 & 0xFF);
    ip[8] = 64; ip[9] = 17; /* UDP */
    ip[12] = 10; ip[13] = 0; ip[14] = 2; ip[15] = 2;
    ip[16] = 255; ip[17] = 255; ip[18] = 255; ip[19] = 255;
    uint8_t *udp = ip + 20;
    udp[0] = 0; udp[1] = 67; udp[2] = 0; udp[3] = 68;
    udp[4] = (308 >> 8); udp[5] = (308 & 0xFF);
    uint8_t *dhcp = udp + 8;
    dhcp[0] = 2; dhcp[1] = 1; dhcp[2] = 6;
    dhcp[4] = (uint8_t)(xid >> 24); dhcp[5] = (uint8_t)(xid >> 16);
    dhcp[6] = (uint8_t)(xid >> 8);  dhcp[7] = (uint8_t)(xid);
    /* yiaddr = 10.0.2.15 */
    dhcp[16] = 10; dhcp[17] = 0; dhcp[18] = 2; dhcp[19] = 15;
    /* siaddr = 10.0.2.2 */
    dhcp[20] = 10; dhcp[21] = 0; dhcp[22] = 2; dhcp[23] = 2;
    memcpy(dhcp + 28, client_mac, 6);
    /* Magic cookie */
    dhcp[236] = 99; dhcp[237] = 130; dhcp[238] = 83; dhcp[239] = 99;
    dhcp[240] = 53; dhcp[241] = 1; dhcp[242] = msg_type; /* 2=OFFER, 5=ACK */
    dhcp[243] = 1;  dhcp[244] = 4; dhcp[245] = 255; dhcp[246] = 255; dhcp[247] = 255; dhcp[248] = 0;
    dhcp[249] = 3;  dhcp[250] = 4; dhcp[251] = 10; dhcp[252] = 0; dhcp[253] = 2; dhcp[254] = 2;
    dhcp[255] = 255;
    peer_push_rx(f, sizeof(f));
}

static int peer_on_tx(const uint8_t *frame, uint32_t len) {
    g_peer.tx_count++;
    if (len >= 14u + 20u + 8u + 244u &&
        frame[12] == 0x08u && frame[13] == 0x00u && frame[23] == 17u &&
        frame[36] == 0u && frame[37] == 67u) {
        const uint8_t *dhcp = frame + 42;
        uint32_t xid = ((uint32_t)dhcp[4] << 24) | ((uint32_t)dhcp[5] << 16) |
                       ((uint32_t)dhcp[6] << 8)  | (uint32_t)dhcp[7];
        g_peer.last_xid = xid;
        if (dhcp[240] == 53u && dhcp[242] == 1u) {
            g_peer.dhcp_discover_seen++;
            peer_send_dhcp_reply(2u, xid, dhcp + 28);
        } else if (dhcp[240] == 53u && dhcp[242] == 3u) {
            g_peer.dhcp_request_seen++;
            peer_send_dhcp_reply(5u, xid, dhcp + 28);
        }
    } else if (len >= 42u && frame[12] == 0x08u && frame[13] == 0x06u && frame[21] == 1u) {
        g_peer.arp_req_seen++;
        uint8_t rep[60];
        memset(rep, 0, sizeof(rep));
        memcpy(rep + 0, frame + 6, 6);
        memcpy(rep + 6, SIM_SERVER_MAC, 6);
        rep[12] = 0x08; rep[13] = 0x06;
        rep[15] = 1; rep[16] = 0x08; rep[18] = 6; rep[19] = 4; rep[21] = 2;
        memcpy(rep + 22, SIM_SERVER_MAC, 6);
        memcpy(rep + 28, frame + 38, 4);
        memcpy(rep + 32, frame + 6, 6);
        memcpy(rep + 38, frame + 28, 4);
        peer_push_rx(rep, sizeof(rep));
    }
    return 1;
}

static int g_irq_line = 0;

#ifdef USE_REAL_MU_PCNET
#define AURORA_CSM_ENABLE_PCNET 1
#define AURORA_CSM_HOST 1
#include "AuroraCsmPcnetImpl.h"
static CSM_PCNET_STATE g_mu_pcnet;

static CSM_BOOL mu_net_tx(void *c, const CSM_U8 *f, CSM_U32 l) { (void)c; return peer_on_tx(f, l) ? CSM_TRUE : CSM_FALSE; }
static CSM_U32 mu_net_rx(void *c, CSM_U8 *out, CSM_U32 max) {
    (void)c;
    if (g_peer.rx_cnt == 0u) return 0u;
    uint32_t l = g_peer.rx_len[g_peer.rx_head];
    if (l > max) l = max;
    memcpy(out, g_peer.rx_q[g_peer.rx_head], l);
    g_peer.rx_head = (g_peer.rx_head + 1u) % 16u;
    g_peer.rx_cnt--;
    return l;
}
static CSM_BOOL mu_net_link(void *c) { (void)c; return g_peer.link_up ? CSM_TRUE : CSM_FALSE; }
static void mu_net_mac(void *c, CSM_U8 mac[6]) { (void)c; memcpy(mac, SIM_CLIENT_MAC, 6); }
static CSM_BOOL mu_dma_rd(void *c, CSM_U64 pa, CSM_U32 sz, void *out) {
    (void)c;
    if (pa < SIM_RAM_BASE || pa + sz > SIM_RAM_BASE + SIM_RAM_SIZE) return CSM_FALSE;
    memcpy(out, g_sim_ram + (pa - SIM_RAM_BASE), sz);
    return CSM_TRUE;
}
static CSM_BOOL mu_dma_wr(void *c, CSM_U64 pa, CSM_U32 sz, const void *in) {
    (void)c;
    if (pa < SIM_RAM_BASE || pa + sz > SIM_RAM_BASE + SIM_RAM_SIZE) return CSM_FALSE;
    memcpy(g_sim_ram + (pa - SIM_RAM_BASE), in, sz);
    return CSM_TRUE;
}
static void mu_set_irq(void *c, CSM_U8 irq, CSM_BOOL lvl) { (void)c; (void)irq; g_irq_line = lvl ? 1 : 0; }
static CSM_NET_HOST_OPS g_mu_net_ops = { NULL, mu_net_tx, mu_net_rx, mu_net_link, mu_net_mac, NULL };
static CSM_NET_BUS_OPS  g_mu_bus_ops = { NULL, mu_dma_rd, mu_dma_wr, mu_set_irq };

static void hw_init(void) { g_irq_line = 0; CsmPcnetInit(&g_mu_pcnet, &g_mu_net_ops, 11u); }
static uint32_t hw_io_rd(uint16_t off, uint32_t sz) { return CsmPcnetIoRead(&g_mu_pcnet, &g_mu_net_ops, &g_mu_bus_ops, off, sz); }
static void hw_io_wr(uint16_t off, uint32_t sz, uint32_t val) { CsmPcnetIoWrite(&g_mu_pcnet, &g_mu_net_ops, &g_mu_bus_ops, off, sz, val); }
static void hw_tick(void) { (void)CsmPcnetTick(&g_mu_pcnet, &g_mu_net_ops, &g_mu_bus_ops); }
static void hw_inject_rx(const uint8_t *f, uint32_t l) { assert(CsmPcnetInjectRx(&g_mu_pcnet, f, l)); }
#else
/* Self-contained faithful Am79C970 PCnet-PCI model matching AuroraCsmPcnetImpl.h */
typedef struct {
    uint8_t  aprom[16], padr[6], ladrf[8];
    uint16_t rap, csr[128], bcr[32], mode;
    uint32_t rx_base, tx_base, rx_len, tx_len, rx_cur, tx_cur;
    int      dwio, init_done;
} SimPcnet;
static SimPcnet g_pcnet;

static uint32_t eth_fcs(const uint8_t *d, uint32_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; ++i) {
        c ^= d[i];
        for (int b = 0; b < 8; ++b) c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
    }
    return ~c;
}
static uint32_t ladrf_hash(const uint8_t a[6]) {
    uint32_t c = 0xFFFFFFFFu;
    for (int i = 0; i < 6; ++i) {
        uint8_t v = a[i];
        for (int b = 0; b < 8; ++b) {
            uint32_t bit = ((c >> 31) ^ (v & 1u)) & 1u;
            c <<= 1;
            if (bit) c ^= 0x04C11DB7u;
            v >>= 1;
        }
    }
    return (c >> 26) & 0x3Fu;
}
static int dma_rd(uint32_t pa, uint32_t sz, void *out) {
    if (pa < SIM_RAM_BASE || (uint64_t)pa + sz > SIM_RAM_BASE + SIM_RAM_SIZE) return 0;
    memcpy(out, g_sim_ram + (pa - SIM_RAM_BASE), sz);
    return 1;
}
static int dma_wr(uint32_t pa, uint32_t sz, const void *in) {
    if (pa < SIM_RAM_BASE || (uint64_t)pa + sz > SIM_RAM_BASE + SIM_RAM_SIZE) return 0;
    memcpy(g_sim_ram + (pa - SIM_RAM_BASE), in, sz);
    return 1;
}
static void sim_update_irq(void) {
    uint16_t c0 = g_pcnet.csr[0], c3 = g_pcnet.csr[3];
    int intr = ((c0 & 0x0100u) && !(c3 & 0x0100u)) ||
               ((c0 & 0x0200u) && !(c3 & 0x0200u)) ||
               ((c0 & 0x0400u) && !(c3 & 0x0400u)) ||
               ((c0 & 0x0800u) && !(c3 & 0x0800u));
    c0 &= (uint16_t)~0x0080u;
    if (intr) c0 |= 0x0080u;
    g_pcnet.csr[0] = c0;
    g_irq_line = (intr && (c0 & 0x0040u)) ? 1 : 0;
}
static void sim_soft_reset(int keep_dwio) {
    int dw = keep_dwio ? g_pcnet.dwio : 0;
    memset(&g_pcnet, 0, sizeof(g_pcnet));
    g_pcnet.dwio = dw;
    memcpy(g_pcnet.aprom, SIM_CLIENT_MAC, 6);
    g_pcnet.aprom[14] = 'W'; g_pcnet.aprom[15] = 'W';
    g_pcnet.csr[0] = 0x0004u;
    g_pcnet.csr[88] = 0x3003u;
    g_pcnet.bcr[4] = 0x00C0u;
    g_irq_line = 0;
}
static void hw_init(void) { sim_soft_reset(0); }
static void sim_tx_drain(void) {
    if (!(g_pcnet.csr[0] & 0x0010u) || g_pcnet.tx_len == 0u) return;
    int any = 0;
    for (uint32_t s = 0; s < g_pcnet.tx_len; ++s) {
        uint32_t d[4];
        uint32_t da = g_pcnet.tx_base + g_pcnet.tx_cur * 16u;
        if (!dma_rd(da, 16u, d)) break;
        if (!(d[1] & 0x80000000u)) break;
        uint32_t low = d[1] & 0x0FFFu;
        uint32_t blen = low ? ((4096u - low) & 0x0FFFu) : 4096u;
        uint8_t buf[2048];
        assert(blen <= sizeof(buf) && dma_rd(d[0], blen, buf));
        peer_on_tx(buf, blen);
        d[1] &= ~0xDC000000u;
        d[2] = 0u;
        assert(dma_wr(da + 4u, 8u, &d[1]));
        g_pcnet.tx_cur = (g_pcnet.tx_cur + 1u) % g_pcnet.tx_len;
        any = 1;
    }
    if (any) g_pcnet.csr[0] |= 0x0200u;
}
static int sim_accept(const uint8_t *f, uint32_t n) {
    if (n < 14u) return 0;
    if (g_pcnet.mode & 0x8000u) return 1;
    if (f[0]==0xFF && f[1]==0xFF && f[2]==0xFF && f[3]==0xFF && f[4]==0xFF && f[5]==0xFF)
        return (g_pcnet.mode & 0x4000u) == 0u;
    if (f[0] & 1u) {
        uint32_t h = ladrf_hash(f);
        return ((g_pcnet.ladrf[h >> 3] >> (h & 7u)) & 1u) != 0u;
    }
    return memcmp(f, g_pcnet.padr, 6) == 0;
}
static void hw_tick(void) {
    sim_tx_drain();
    if (!(g_pcnet.csr[0] & 0x0020u) || g_pcnet.rx_len == 0u) { sim_update_irq(); return; }
    while (g_peer.rx_cnt > 0u) {
        uint32_t d[4];
        uint32_t da = g_pcnet.rx_base + g_pcnet.rx_cur * 16u;
        if (!dma_rd(da, 16u, d) || !(d[1] & 0x80000000u)) break;
        uint8_t wire[1600];
        uint32_t len = g_peer.rx_len[g_peer.rx_head];
        memcpy(wire, g_peer.rx_q[g_peer.rx_head], len);
        g_peer.rx_head = (g_peer.rx_head + 1u) % 16u;
        g_peer.rx_cnt--;
        if (!sim_accept(wire, len)) continue;
        if (len < 60u) { memset(wire + len, 0, 60u - len); len = 60u; }
        uint32_t fcs = eth_fcs(wire, len);
        memcpy(wire + len, &fcs, 4);
        len += 4u;
        assert(dma_wr(d[0], len, wire));
        d[1] = (d[1] & ~0xFF000000u) | 0x03000000u;
        d[2] = len & 0x0FFFu;
        assert(dma_wr(da + 4u, 8u, &d[1]));
        g_pcnet.rx_cur = (g_pcnet.rx_cur + 1u) % g_pcnet.rx_len;
        g_pcnet.csr[0] |= 0x0400u;
    }
    sim_update_irq();
}
static void hw_inject_rx(const uint8_t *f, uint32_t l) { peer_push_rx(f, l); }
static uint32_t hw_io_rd(uint16_t off, uint32_t sz) {
    off &= 0x1Fu;
    if (off < 0x10u) {
        uint32_t v = 0;
        for (uint32_t i = 0; i < sz && off + i < 16u; ++i) v |= (uint32_t)g_pcnet.aprom[off + i] << (i * 8u);
        return v;
    }
    if (!g_pcnet.dwio) {
        if (off == 0x14u) { sim_soft_reset(0); return 0u; }
        return 0xFFFFFFFFu;
    }
    if (off == 0x18u) { sim_soft_reset(1); return 0u; }
    if (off == 0x14u) return g_pcnet.rap;
    if (off == 0x10u) return g_pcnet.csr[g_pcnet.rap & 0x7Fu];
    if (off == 0x1Cu) {
        uint16_t r = g_pcnet.rap & 0x1Fu;
        if (r == 4u) {
            uint16_t v = g_pcnet.bcr[4] & 0x7FFFu;
            if (g_peer.link_up && (v & 0x0040u)) v |= 0x8000u;
            return v;
        }
        return g_pcnet.bcr[r];
    }
    return 0xFFFFFFFFu;
}
static void hw_io_wr(uint16_t off, uint32_t sz, uint32_t val) {
    off &= 0x1Fu;
    if (off < 0x10u) return;
    if (!g_pcnet.dwio && off == 0x10u && sz == 4u) g_pcnet.dwio = 1;
    if (!g_pcnet.dwio) return;
    if (off == 0x14u) { g_pcnet.rap = (uint16_t)(val & 0x7Fu); return; }
    if (off == 0x1Cu) {
        uint16_t r = g_pcnet.rap & 0x1Fu;
        if (r == 20u) {
            uint16_t sw = (uint16_t)(val & 0xFFu);
            g_pcnet.bcr[20] = (uint16_t)((val & 0x02FFu) | ((sw == 2u || sw == 3u) ? 0x0100u : 0u));
            g_pcnet.csr[58] = g_pcnet.bcr[20];
        } else g_pcnet.bcr[r] = (uint16_t)val;
        return;
    }
    if (off == 0x10u) {
        uint16_t r = g_pcnet.rap & 0x7Fu;
        uint16_t v = (uint16_t)val;
        if (r == 0u) {
            if (v & 0x0004u) { g_pcnet.csr[0] = 0x0004u; sim_update_irq(); return; }
            g_pcnet.csr[0] &= (uint16_t)~(v & 0x7F00u);
            if (v & 0x0040u) g_pcnet.csr[0] |= 0x0040u; else g_pcnet.csr[0] &= (uint16_t)~0x0040u;
            if ((v & 0x0001u) && !(g_pcnet.csr[0] & 0x0001u)) {
                uint32_t iadr = (((uint32_t)g_pcnet.csr[2] << 16) | g_pcnet.csr[1]) & 0xFFFFFFFCu;
                uint8_t ib[28];
                if (dma_rd(iadr, 28u, ib)) {
                    memcpy(&g_pcnet.mode, ib + 0, 2);
                    g_pcnet.rx_len = 1u << ((ib[2] >> 4) & 0xFu);
                    g_pcnet.tx_len = 1u << ((ib[3] >> 4) & 0xFu);
                    memcpy(g_pcnet.padr, ib + 4, 6);
                    memcpy(g_pcnet.ladrf, ib + 12, 8);
                    memcpy(&g_pcnet.rx_base, ib + 20, 4);
                    memcpy(&g_pcnet.tx_base, ib + 24, 4);
                    g_pcnet.rx_cur = g_pcnet.tx_cur = 0u;
                    g_pcnet.init_done = 1;
                    g_pcnet.csr[0] = (uint16_t)((g_pcnet.csr[0] & ~0x0004u) | 0x0101u);
                } else g_pcnet.csr[0] |= 0x0804u;
            }
            if ((v & 0x0002u) && g_pcnet.init_done) g_pcnet.csr[0] = (uint16_t)((g_pcnet.csr[0] & ~0x0004u) | 0x0032u);
            if ((v & 0x0008u) && (g_pcnet.csr[0] & 0x0010u)) sim_tx_drain();
            sim_update_irq();
        } else if (r >= 8u && r <= 11u) {
            g_pcnet.csr[r] = v;
            g_pcnet.ladrf[(r - 8u) * 2u] = (uint8_t)(v & 0xFFu);
            g_pcnet.ladrf[(r - 8u) * 2u + 1u] = (uint8_t)(v >> 8);
        } else if (r == 15u) {
            g_pcnet.csr[15] = v; g_pcnet.mode = v;
        } else {
            g_pcnet.csr[r] = v;
        }
    }
}
#endif

/* ---------------- NDIS 6.0 Mock Runtime Hooks ---------------- */

static uint8_t  g_pci_cfg[64];
static uint32_t g_dma_phys_override_hi = 0u;
static uint32_t g_dma_phys_override_lo = SIM_RAM_BASE;
static int      g_cfg_override_mac = 0;
static uint8_t  g_cfg_mac[6];
static int      g_alloc_count = 0;
static int      g_mdl_count = 0;
static int      g_nbl_count = 0;
static int      g_pool_count = 0;
static int      g_dma_reg_count = 0;
static int      g_shared_mem_count = 0;
static int      g_irq_reg_count = 0;
static int      g_io_reg_count = 0;
static int      g_mmio_reg_count = 0;
static int      g_spinlock_count = 0;
static int      g_driver_reg_count = 0;
static int      g_pause_complete_count = 0;
static int      g_link_ind_count = 0;
static NDIS_MEDIA_CONNECT_STATE g_last_link_state = MediaConnectStateUnknown;
static ULONG64  g_last_link_speed = 0ULL;

static NDIS_MINIPORT_DRIVER_CHARACTERISTICS g_drv_chars;
static NDIS_HANDLE g_adapter_ctx = NULL;
static NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES g_gen_attrs;
static NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS g_intr_chars;
static NDIS_HANDLE g_intr_ctx = NULL;
static int g_hold_rx_nbls = 0;
static PNET_BUFFER_LIST g_held_rx_head = NULL;
static uint32_t g_rx_indicated_count = 0u;
static uint8_t  g_last_rx_frame[1600];
static uint32_t g_last_rx_len = 0u;
static uint32_t g_tx_completed_count = 0u;
static NDIS_STATUS g_last_tx_status = NDIS_STATUS_SUCCESS;

static UCHAR READ_PORT_UCHAR(PUCHAR p)   { return (UCHAR)hw_io_rd((uint16_t)(uintptr_t)p, 1u); }
static USHORT READ_PORT_USHORT(PUSHORT p){ return (USHORT)hw_io_rd((uint16_t)(uintptr_t)p, 2u); }
static ULONG READ_PORT_ULONG(PULONG p)   { return (ULONG)hw_io_rd((uint16_t)(uintptr_t)p, 4u); }
static VOID WRITE_PORT_ULONG(PULONG p, ULONG v) { hw_io_wr((uint16_t)(uintptr_t)p, 4u, v); }
static VOID KeStallExecutionProcessor(ULONG us) { (void)us; }

static NDIS_STATUS NdisMRegisterMiniportDriver(PDRIVER_OBJECT d, PUNICODE_STRING r, NDIS_HANDLE ctx,
    PNDIS_MINIPORT_DRIVER_CHARACTERISTICS c, PNDIS_HANDLE out) {
    (void)d; (void)r; (void)ctx;
    assert(c->Header.Type == NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS);
    assert(c->Header.Revision == 1u);
    assert(c->Header.Size == NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_1);
    assert(c->MajorNdisVersion == 6u && c->MinorNdisVersion == 0u);
    g_drv_chars = *c;
    *out = (NDIS_HANDLE)(uintptr_t)0xD001u;
    g_driver_reg_count++;
    return NDIS_STATUS_SUCCESS;
}
static VOID NdisMDeregisterMiniportDriver(NDIS_HANDLE h) { assert(h != NULL); g_driver_reg_count--; }

static NDIS_STATUS NdisMSetMiniportAttributes(NDIS_HANDLE h, PNDIS_MINIPORT_ADAPTER_ATTRIBUTES attr) {
    (void)h;
    if (attr->Header.Type == NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES) {
        assert(attr->Header.Revision == 1u);
        g_adapter_ctx = attr->RegistrationAttributes.MiniportAdapterContext;
        assert(attr->RegistrationAttributes.InterfaceType == NdisInterfacePci);
        return NDIS_STATUS_SUCCESS;
    }
    if (attr->Header.Type == NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES) {
        assert(attr->Header.Revision == 1u);
        g_gen_attrs = attr->GeneralAttributes;
        assert(g_gen_attrs.MediaType == NdisMedium802_3);
        assert(g_gen_attrs.PhysicalMediumType == NdisPhysicalMedium802_3);
        assert(g_gen_attrs.IfType == IF_TYPE_ETHERNET_CSMACD);
        return NDIS_STATUS_SUCCESS;
    }
    return NDIS_STATUS_INVALID_DATA;
}
static ULONG NdisMGetBusData(NDIS_HANDLE h, ULONG sp, ULONG off, PVOID buf, ULONG len) {
    (void)h; assert(sp == PCI_WHICHSPACE_CONFIG);
    if (off + len > sizeof(g_pci_cfg)) return 0u;
    memcpy(buf, g_pci_cfg + off, len);
    return len;
}
static NDIS_STATUS NdisMRegisterIoPortRange(PVOID *out, NDIS_HANDLE h, UINT start, UINT len) {
    (void)h; (void)len; *out = (PVOID)(uintptr_t)start; g_io_reg_count++; return NDIS_STATUS_SUCCESS;
}
static VOID NdisMDeregisterIoPortRange(NDIS_HANDLE h, UINT s, UINT l, PVOID p) {
    (void)h; (void)s; (void)l; (void)p; g_io_reg_count--;
}
/* MMIO test uses a small shadow buffer only for negative/routing tests */
static uint8_t g_mmio_bar[32];
static NDIS_STATUS NdisMMapIoSpace(PVOID *va, NDIS_HANDLE h, NDIS_PHYSICAL_ADDRESS pa, UINT len) {
    (void)h; (void)pa; assert(len >= 32u);
    memcpy(g_mmio_bar, SIM_CLIENT_MAC, 6);
    *va = g_mmio_bar;
    g_mmio_reg_count++;
    return NDIS_STATUS_SUCCESS;
}
static VOID NdisMUnmapIoSpace(NDIS_HANDLE h, PVOID va, UINT len) { (void)h; (void)va; (void)len; g_mmio_reg_count--; }
static NDIS_STATUS NdisMRegisterScatterGatherDma(NDIS_HANDLE h, PNDIS_SG_DMA_DESCRIPTION d, PNDIS_HANDLE out) {
    (void)h;
    assert(d->Header.Type == NDIS_OBJECT_TYPE_SG_DMA_DESCRIPTION && d->Header.Revision == 1u);
    assert(d->Flags == 0u); /* Must enforce 32-bit DMA! */
    assert(d->ProcessSGListHandler != NULL);
    *out = (NDIS_HANDLE)(uintptr_t)0xD002u;
    g_dma_reg_count++;
    return NDIS_STATUS_SUCCESS;
}
static VOID NdisMDeregisterScatterGatherDma(NDIS_HANDLE h) { assert(h != NULL); g_dma_reg_count--; }
static VOID NdisMAllocateSharedMemory(NDIS_HANDLE h, ULONG len, BOOLEAN c, PVOID *va, PNDIS_PHYSICAL_ADDRESS pa) {
    (void)h; (void)c;
    assert(len <= SIM_RAM_SIZE);
    *va = g_sim_ram;
    pa->HighPart = (LONG)g_dma_phys_override_hi;
    pa->LowPart = g_dma_phys_override_lo;
    g_shared_mem_count++;
}
static VOID NdisMFreeSharedMemory(NDIS_HANDLE h, ULONG len, BOOLEAN c, PVOID va, NDIS_PHYSICAL_ADDRESS pa) {
    (void)h; (void)len; (void)c; (void)va; (void)pa; g_shared_mem_count--;
}
static NDIS_STATUS NdisMRegisterInterruptEx(NDIS_HANDLE h, NDIS_HANDLE ctx, PNDIS_MINIPORT_INTERRUPT_CHARACTERISTICS c, PNDIS_HANDLE out) {
    (void)h;
    assert(c->Header.Type == NDIS_OBJECT_TYPE_MINIPORT_INTERRUPT && c->Header.Revision == 1u);
    assert(c->MsiSupported == FALSE);
    g_intr_chars = *c;
    g_intr_ctx = ctx;
    *out = (NDIS_HANDLE)(uintptr_t)0xD003u;
    g_irq_reg_count++;
    return NDIS_STATUS_SUCCESS;
}
static VOID NdisMDeregisterInterruptEx(NDIS_HANDLE h) { assert(h != NULL); g_irq_reg_count--; }
static BOOLEAN NdisMSynchronizeWithInterruptEx(NDIS_HANDLE h, ULONG m, MINIPORT_SYNCHRONIZE_INTERRUPT_HANDLER fn, PVOID ctx) {
    (void)h; (void)m; return fn(ctx);
}
static PVOID NdisAllocateMemoryWithTagPriority(NDIS_HANDLE h, UINT len, ULONG tag, EX_POOL_PRIORITY p) {
    (void)h; (void)tag; (void)p; g_alloc_count++; return calloc(1u, len);
}
static VOID NdisFreeMemory(PVOID p, UINT len, UINT flags) { (void)len; (void)flags; g_alloc_count--; free(p); }
static NDIS_HANDLE NdisAllocateNetBufferListPool(NDIS_HANDLE h, PNET_BUFFER_LIST_POOL_PARAMETERS pp) {
    (void)h;
    assert(pp->Header.Type == NDIS_OBJECT_TYPE_DEFAULT && pp->Header.Revision == 1u);
    assert(pp->fAllocateNetBuffer == TRUE && pp->DataSize == 0u);
    g_pool_count++;
    return (NDIS_HANDLE)(uintptr_t)0xD004u;
}
static VOID NdisFreeNetBufferListPool(NDIS_HANDLE h) { assert(h != NULL); g_pool_count--; }
static PMDL NdisAllocateMdl(NDIS_HANDLE h, PVOID va, UINT len) {
    (void)h;
    PMDL m = (PMDL)calloc(1u, sizeof(MDL));
    m->Buf = (PUCHAR)va; m->ByteCount = len;
    g_mdl_count++;
    return m;
}
static VOID NdisFreeMdl(PMDL m) { g_mdl_count--; free(m); }
static PNET_BUFFER_LIST NdisAllocateNetBufferAndNetBufferList(NDIS_HANDLE pool, USHORT cs, USHORT cb, PMDL mdl, ULONG off, SIZE_T len) {
    (void)pool; (void)cs; (void)cb;
    PNET_BUFFER_LIST nbl = (PNET_BUFFER_LIST)calloc(1u, sizeof(NET_BUFFER_LIST));
    PNET_BUFFER nb = (PNET_BUFFER)calloc(1u, sizeof(NET_BUFFER));
    nb->MdlChain = mdl; nb->CurrentMdl = mdl; nb->DataOffset = off; nb->DataLength = (ULONG)len;
    nbl->FirstNetBuffer = nb;
    g_nbl_count++;
    return nbl;
}
static VOID NdisFreeNetBufferList(PNET_BUFFER_LIST nbl) {
    free(nbl->FirstNetBuffer);
    free(nbl);
    g_nbl_count--;
}
static PVOID NdisGetDataBuffer(PNET_BUFFER nb, ULONG need, PVOID storage, UINT am, UINT ao) {
    (void)am; (void)ao;
    if (nb->DataLength < need) return NULL;
    /* Single contiguous MDL returns MDL pointer directly (tests ptr != dst copy!) */
    if (nb->CurrentMdl != NULL && nb->CurrentMdl->Next == NULL &&
        nb->CurrentMdl->ByteCount >= nb->CurrentMdlOffset + need) {
        return nb->CurrentMdl->Buf + nb->CurrentMdlOffset;
    }
    /* Multi-MDL chain copies into storage */
    if (storage == NULL) return NULL;
    uint8_t *out = (uint8_t *)storage;
    ULONG rem = need;
    PMDL m = nb->CurrentMdl;
    ULONG off = nb->CurrentMdlOffset;
    while (m != NULL && rem > 0u) {
        ULONG avail = (m->ByteCount > off) ? (m->ByteCount - off) : 0u;
        ULONG take = (avail < rem) ? avail : rem;
        memcpy(out, m->Buf + off, take);
        out += take;
        rem -= take;
        off = 0u;
        m = m->Next;
    }
    return (rem == 0u) ? storage : NULL;
}
static VOID NdisMIndicateReceiveNetBufferLists(NDIS_HANDLE h, PNET_BUFFER_LIST nbls, NDIS_PORT_NUMBER p, ULONG cnt, ULONG flags) {
    (void)h; (void)p;
    ULONG seen = 0u;
    PNET_BUFFER_LIST cur = nbls;
    while (cur != NULL) {
        PNET_BUFFER nb = cur->FirstNetBuffer;
        assert(nb != NULL && nb->CurrentMdl != NULL);
        assert(nb->DataLength >= 14u && nb->DataLength <= 1514u);
        assert(nb->CurrentMdl->ByteCount == nb->DataLength);
        memcpy(g_last_rx_frame, nb->CurrentMdl->Buf + nb->CurrentMdlOffset, nb->DataLength);
        g_last_rx_len = nb->DataLength;
        g_rx_indicated_count++;
        seen++;
        cur = cur->Next;
    }
    assert(seen == cnt);
    if ((flags & NDIS_RECEIVE_FLAGS_RESOURCES) != 0u) {
        return;
    }
    if (g_hold_rx_nbls) {
        /* Append to held list so Pause async completion can be tested */
        if (g_held_rx_head == NULL) {
            g_held_rx_head = nbls;
        } else {
            PNET_BUFFER_LIST t = g_held_rx_head;
            while (t->Next != NULL) t = t->Next;
            t->Next = nbls;
        }
    } else {
        g_drv_chars.ReturnNetBufferListsHandler(g_adapter_ctx, nbls, NDIS_RETURN_FLAGS_DISPATCH_LEVEL);
    }
}
static VOID NdisMSendNetBufferListsComplete(NDIS_HANDLE h, PNET_BUFFER_LIST nbls, ULONG flags) {
    (void)h; (void)flags;
    for (PNET_BUFFER_LIST c = nbls; c != NULL; c = c->Next) {
        g_tx_completed_count++;
        g_last_tx_status = c->Status;
    }
}
static VOID NdisMIndicateStatusEx(NDIS_HANDLE h, PNDIS_STATUS_INDICATION ind) {
    (void)h;
    assert(ind->Header.Type == NDIS_OBJECT_TYPE_STATUS_INDICATION && ind->Header.Revision == 1u);
    if (ind->StatusCode == NDIS_STATUS_LINK_STATE) {
        NDIS_LINK_STATE *ls = (NDIS_LINK_STATE *)ind->StatusBuffer;
        assert(ind->StatusBufferSize == sizeof(NDIS_LINK_STATE));
        g_link_ind_count++;
        g_last_link_state = ls->MediaConnectState;
        g_last_link_speed = ls->XmitLinkSpeed;
    }
}
static VOID NdisMPauseComplete(NDIS_HANDLE h) { (void)h; g_pause_complete_count++; }
static NDIS_STATUS NdisOpenConfigurationEx(PNDIS_CONFIGURATION_OBJECT o, PNDIS_HANDLE out) {
    assert(o->Header.Type == NDIS_OBJECT_TYPE_CONFIGURATION_OBJECT && o->Header.Revision == 1u);
    *out = (NDIS_HANDLE)(uintptr_t)0xD005u;
    return NDIS_STATUS_SUCCESS;
}
static VOID NdisCloseConfiguration(NDIS_HANDLE h) { assert(h != NULL); }
static VOID NdisReadNetworkAddress(PNDIS_STATUS st, PVOID *addr, PUINT len, NDIS_HANDLE h) {
    (void)h;
    if (g_cfg_override_mac) {
        *st = NDIS_STATUS_SUCCESS; *addr = g_cfg_mac; *len = 6u;
    } else {
        *st = NDIS_STATUS_FAILURE; *addr = NULL; *len = 0u;
    }
}
static VOID NdisAllocateSpinLock(PNDIS_SPIN_LOCK l) { l->Locked = 0u; g_spinlock_count++; }
static VOID NdisFreeSpinLock(PNDIS_SPIN_LOCK l) { assert(l->Locked == 0u); g_spinlock_count--; }
static VOID NdisAcquireSpinLock(PNDIS_SPIN_LOCK l) { assert(l->Locked == 0u); l->Locked = 1u; }
static VOID NdisReleaseSpinLock(PNDIS_SPIN_LOCK l) { assert(l->Locked == 1u); l->Locked = 0u; }
static VOID NdisDprAcquireSpinLock(PNDIS_SPIN_LOCK l) { assert(l->Locked == 0u); l->Locked = 1u; }
static VOID NdisDprReleaseSpinLock(PNDIS_SPIN_LOCK l) { assert(l->Locked == 1u); l->Locked = 0u; }

#define G7NET_HOST_E2E 1
#include "g7net.c"

/* ---------------- Test Helpers & Scenarios ---------------- */

static void set_valid_pcnet_pci(void) {
    memset(g_pci_cfg, 0, sizeof(g_pci_cfg));
    g_pci_cfg[0] = 0x22; g_pci_cfg[1] = 0x10; /* VEN 1022 */
    g_pci_cfg[2] = 0x00; g_pci_cfg[3] = 0x20; /* DEV 2000 */
    g_pci_cfg[4] = 0x07;                      /* IO|Mem|BM */
    g_pci_cfg[8] = 0x02;                      /* REV 02 */
    g_pci_cfg[10] = 0x00; g_pci_cfg[11] = 0x02; /* Ethernet 02/00 */
    g_pci_cfg[14] = 0x00;                     /* Type 0 */
    g_pci_cfg[0x2C] = 0x22; g_pci_cfg[0x2D] = 0x10;
    g_pci_cfg[0x2E] = 0x00; g_pci_cfg[0x2F] = 0x20;
    g_pci_cfg[0x3C] = 11u; g_pci_cfg[0x3D] = 1u;
}

static void make_io_resources(NDIS_RESOURCE_LIST *rl) {
    memset(rl, 0, sizeof(*rl));
    rl->Count = 2u;
    rl->PartialDescriptors[0].Type = CmResourceTypePort;
    rl->PartialDescriptors[0].u.Port.Start.LowPart = 0xC080u;
    rl->PartialDescriptors[0].u.Port.Length = 32u;
    rl->PartialDescriptors[1].Type = CmResourceTypeInterrupt;
    rl->PartialDescriptors[1].u.Interrupt.Level = 11u;
    rl->PartialDescriptors[1].u.Interrupt.Vector = 11u;
}

static void service_irq_if_asserted(void) {
    if (!g_irq_line) return;
    BOOLEAN qDpc = FALSE;
    ULONG target = 0u;
    BOOLEAN claimed = g_intr_chars.InterruptHandler(g_intr_ctx, &qDpc, &target);
    assert(claimed == TRUE);
    assert(g_irq_line == 0);
    if (qDpc) {
        g_intr_chars.InterruptDpcHandler(g_intr_ctx, NULL, NULL, NULL);
    }
}

static void assert_zero_leaks(void) {
    assert(g_alloc_count == 0);
    assert(g_mdl_count == 0);
    assert(g_nbl_count == 0);
    assert(g_pool_count == 0);
    assert(g_dma_reg_count == 0);
    assert(g_shared_mem_count == 0);
    assert(g_irq_reg_count == 0);
    assert(g_io_reg_count == 0);
    assert(g_mmio_reg_count == 0);
    assert(g_spinlock_count == 0);
}

static void build_dhcp_pkt(uint8_t *buf, uint8_t msg_type, uint32_t xid) {
    memset(buf, 0, 342);
    memset(buf + 0, 0xFF, 6);
    memcpy(buf + 6, SIM_CLIENT_MAC, 6);
    buf[12] = 0x08; buf[13] = 0x00;
    uint8_t *ip = buf + 14;
    ip[0] = 0x45; ip[2] = (328 >> 8); ip[3] = (328 & 0xFF);
    ip[8] = 64; ip[9] = 17;
    ip[16] = 255; ip[17] = 255; ip[18] = 255; ip[19] = 255;
    uint8_t *udp = ip + 20;
    udp[0] = 0; udp[1] = 68; udp[2] = 0; udp[3] = 67;
    udp[4] = (308 >> 8); udp[5] = (308 & 0xFF);
    uint8_t *dhcp = udp + 8;
    dhcp[0] = 1; dhcp[1] = 1; dhcp[2] = 6;
    dhcp[4] = (uint8_t)(xid >> 24); dhcp[5] = (uint8_t)(xid >> 16);
    dhcp[6] = (uint8_t)(xid >> 8);  dhcp[7] = (uint8_t)(xid);
    memcpy(dhcp + 28, SIM_CLIENT_MAC, 6);
    dhcp[236] = 99; dhcp[237] = 130; dhcp[238] = 83; dhcp[239] = 99;
    dhcp[240] = 53; dhcp[241] = 1; dhcp[242] = msg_type;
    dhcp[243] = 255;
}

static NDIS_STATUS query_oid(NDIS_OID oid, void *buf, UINT len, UINT *written, UINT *needed) {
    NDIS_OID_REQUEST req;
    memset(&req, 0, sizeof(req));
    req.RequestType = NdisRequestQueryInformation;
    req.DATA.QUERY_INFORMATION.Oid = oid;
    req.DATA.QUERY_INFORMATION.InformationBuffer = buf;
    req.DATA.QUERY_INFORMATION.InformationBufferLength = len;
    NDIS_STATUS st = g_drv_chars.OidRequestHandler(g_adapter_ctx, &req);
    if (written) *written = req.DATA.QUERY_INFORMATION.BytesWritten;
    if (needed) *needed = req.DATA.QUERY_INFORMATION.BytesNeeded;
    return st;
}

static NDIS_STATUS set_oid(NDIS_OID oid, void *buf, UINT len) {
    NDIS_OID_REQUEST req;
    memset(&req, 0, sizeof(req));
    req.RequestType = NdisRequestSetInformation;
    req.DATA.SET_INFORMATION.Oid = oid;
    req.DATA.SET_INFORMATION.InformationBuffer = buf;
    req.DATA.SET_INFORMATION.InformationBufferLength = len;
    return g_drv_chars.OidRequestHandler(g_adapter_ctx, &req);
}

int main(void) {
    NDIS_RESOURCE_LIST rl;
    NDIS_MINIPORT_INIT_PARAMETERS ip;
    NDIS_MINIPORT_RESTART_PARAMETERS rp;
    NDIS_MINIPORT_PAUSE_PARAMETERS pp;
    NDIS_HANDLE hAdapt = (NDIS_HANDLE)(uintptr_t)0xA001u;

    /* S01: DriverEntry & Unload */
    assert(DriverEntry((PDRIVER_OBJECT)0x1, (PUNICODE_STRING)0x2) == STATUS_SUCCESS);
    assert(g_driver_reg_count == 1);

    /* S02: PCI Identity Gate rejects Intel e1000, Apple 106B, bridge header, missing IRQ */
    make_io_resources(&rl);
    memset(&ip, 0, sizeof(ip));
    ip.AllocatedResources = &rl;

    set_valid_pcnet_pci();
    g_pci_cfg[0] = 0x86; g_pci_cfg[1] = 0x80; g_pci_cfg[2] = 0x0E; g_pci_cfg[3] = 0x10;
    assert(g_drv_chars.InitializeHandlerEx(hAdapt, NULL, &ip) == NDIS_STATUS_ADAPTER_NOT_FOUND);
    assert_zero_leaks();

    set_valid_pcnet_pci();
    g_pci_cfg[0] = 0x6B; g_pci_cfg[1] = 0x10;
    assert(g_drv_chars.InitializeHandlerEx(hAdapt, NULL, &ip) == NDIS_STATUS_ADAPTER_NOT_FOUND);
    assert_zero_leaks();

    set_valid_pcnet_pci();
    g_pci_cfg[14] = 0x01; /* Type 1 PCI bridge */
    assert(g_drv_chars.InitializeHandlerEx(hAdapt, NULL, &ip) == NDIS_STATUS_ADAPTER_NOT_FOUND);
    assert_zero_leaks();

    set_valid_pcnet_pci();
    rl.Count = 1u; /* Missing IRQ */
    assert(g_drv_chars.InitializeHandlerEx(hAdapt, NULL, &ip) == NDIS_STATUS_ADAPTER_NOT_FOUND);
    assert_zero_leaks();

    /* S03: 32-bit DMA Ceiling Enforcement (>= 4 GiB rejected cleanly) */
    set_valid_pcnet_pci();
    make_io_resources(&rl);
    memset(&g_peer, 0, sizeof(g_peer));
    g_peer.link_up = 0;
    hw_init();
    g_dma_phys_override_hi = 1u; /* > 4 GiB! */
    assert(g_drv_chars.InitializeHandlerEx(hAdapt, NULL, &ip) == NDIS_STATUS_RESOURCES);
    assert_zero_leaks();
    g_dma_phys_override_hi = 0u;
    g_dma_phys_override_lo = SIM_RAM_BASE;

    /* S04: Full Init (starts Paused with Wi-Fi link initially DOWN) + Restart */
    hw_init();
    assert(g_drv_chars.InitializeHandlerEx(hAdapt, NULL, &ip) == NDIS_STATUS_SUCCESS);
    assert(g_gen_attrs.MediaConnectState == MediaConnectStateDisconnected);
    assert(memcmp(g_gen_attrs.PermanentMacAddress, SIM_CLIENT_MAC, 6) == 0);
    /* Shared IRQ foreign check while no PCnet interrupt pending */
    {
        BOOLEAN q = TRUE; ULONG t = 99u;
        assert(g_intr_chars.InterruptHandler(g_intr_ctx, &q, &t) == FALSE);
        assert(q == FALSE);
    }
    /* Sends while Paused must complete immediately with NDIS_STATUS_PAUSED */
    {
        uint8_t dummy[60]; memset(dummy, 0xAA, sizeof(dummy));
        MDL m = { NULL, dummy, 60u, 0u };
        NET_BUFFER nb = { NULL, &m, 0u, 60u, &m, 0u };
        NET_BUFFER_LIST nbl; memset(&nbl, 0, sizeof(nbl)); nbl.FirstNetBuffer = &nb;
        g_tx_completed_count = 0u;
        g_drv_chars.SendNetBufferListsHandler(g_adapter_ctx, &nbl, 0u, 0u);
        assert(g_tx_completed_count == 1u && g_last_tx_status == NDIS_STATUS_PAUSED);
    }

    memset(&rp, 0, sizeof(rp));
    assert(g_drv_chars.RestartHandler(g_adapter_ctx, &rp) == NDIS_STATUS_SUCCESS);

    /* S05: Dynamic Apple Wi-Fi Link UP transition (MediaSense) via CheckForHang */
    g_link_ind_count = 0;
    g_peer.link_up = 1;
    assert(g_drv_chars.CheckForHangHandlerEx(g_adapter_ctx) == FALSE);
    assert(g_link_ind_count == 1);
    assert(g_last_link_state == MediaConnectStateConnected);
    assert(g_last_link_speed == 100000000ULL);

    /* S06: Full wire-level DHCP DORA (DISCOVER -> OFFER -> REQUEST -> ACK) + ARP */
    {
        uint8_t pkt[342];
        build_dhcp_pkt(pkt, 1u, 0x12345678u); /* DISCOVER */
        MDL m = { NULL, pkt, sizeof(pkt), 0u };
        NET_BUFFER nb = { NULL, &m, 0u, sizeof(pkt), &m, 0u };
        NET_BUFFER_LIST nbl; memset(&nbl, 0, sizeof(nbl)); nbl.FirstNetBuffer = &nb;

        g_tx_completed_count = 0u;
        g_rx_indicated_count = 0u;
        g_drv_chars.SendNetBufferListsHandler(g_adapter_ctx, &nbl, 0u, NDIS_SEND_FLAGS_DISPATCH_LEVEL);
        hw_tick();
        service_irq_if_asserted();
        assert(g_peer.dhcp_discover_seen == 1u);
        assert(g_tx_completed_count == 1u && g_last_tx_status == NDIS_STATUS_SUCCESS);
        assert(g_rx_indicated_count == 1u);
        assert(g_last_rx_len == 342u);          /* 4-byte FCS cleanly stripped! */
        assert(g_last_rx_frame[42 + 242] == 2u); /* DHCPOFFER received! */

        build_dhcp_pkt(pkt, 3u, 0x12345678u); /* REQUEST */
        nbl.Next = NULL; nbl.Status = 0;
        g_drv_chars.SendNetBufferListsHandler(g_adapter_ctx, &nbl, 0u, 0u);
        hw_tick();
        service_irq_if_asserted();
        assert(g_peer.dhcp_request_seen == 1u);
        assert(g_tx_completed_count == 2u && g_last_tx_status == NDIS_STATUS_SUCCESS);
        assert(g_rx_indicated_count == 2u);
        assert(g_last_rx_len == 342u);
        assert(g_last_rx_frame[42 + 242] == 5u); /* DHCPACK received! */
        assert(g_last_rx_frame[42 + 16] == 10u && g_last_rx_frame[42 + 19] == 15u);
    }

    /* S07: Multi-NB NBL + fragmented multi-MDL NB + short <60B zero-pad */
    {
        uint8_t frag1[20], frag2[22], shortf[28];
        memset(frag1, 0, sizeof(frag1)); memset(frag2, 0, sizeof(frag2)); memset(shortf, 0, sizeof(shortf));
        /* ARP request split across 2 MDLs */
        memset(frag1, 0xFF, 6); memcpy(frag1 + 6, SIM_CLIENT_MAC, 6);
        frag1[12] = 0x08; frag1[13] = 0x06; frag1[15] = 1; frag1[16] = 0x08; frag1[18] = 6; frag1[19] = 4;
        frag2[1] = 1; /* ARP request */
        memcpy(frag2 + 2, SIM_CLIENT_MAC, 6);
        frag2[8] = 10; frag2[9] = 0; frag2[10] = 2; frag2[11] = 15;
        frag2[18] = 10; frag2[19] = 0; frag2[20] = 2; frag2[21] = 2;
        memcpy(shortf, SIM_SERVER_MAC, 6); memcpy(shortf + 6, SIM_CLIENT_MAC, 6);
        shortf[12] = 0x88; shortf[13] = 0xB5;

        MDL m2 = { NULL, frag2, sizeof(frag2), 0u };
        MDL m1 = { &m2, frag1, sizeof(frag1), 0u };
        MDL ms = { NULL, shortf, sizeof(shortf), 0u };
        NET_BUFFER nb2 = { NULL, &ms, 0u, sizeof(shortf), &ms, 0u };
        NET_BUFFER nb1 = { &nb2, &m1, 0u, sizeof(frag1) + sizeof(frag2), &m1, 0u };
        NET_BUFFER_LIST nbl; memset(&nbl, 0, sizeof(nbl)); nbl.FirstNetBuffer = &nb1;

        uint32_t prev_tx = g_tx_completed_count;
        uint32_t prev_rx = g_rx_indicated_count;
        g_drv_chars.SendNetBufferListsHandler(g_adapter_ctx, &nbl, 0u, 0u);
        hw_tick();
        service_irq_if_asserted();
        assert(g_peer.arp_req_seen == 1u);
        assert(g_tx_completed_count == prev_tx + 1u); /* Completed ONCE after both NBs finished! */
        assert(g_rx_indicated_count == prev_rx + 1u); /* Unicast ARP reply received! */
        assert(g_last_rx_frame[12] == 0x08u && g_last_rx_frame[13] == 0x06u && g_last_rx_frame[21] == 2u);
    }

    /* S08: OIDs (Statistics, LinkState, InterruptModeration, Multicast LADRF, BufferTooShort, Unsupported) */
    {
        NDIS_STATISTICS_INFO st; UINT w = 0u, n = 0u;
        assert(query_oid(OID_GEN_STATISTICS, &st, sizeof(st), &w, &n) == NDIS_STATUS_SUCCESS);
        assert(w == sizeof(st));
        assert(st.ifHCOutBroadcastPkts >= 3u);
        assert(st.ifHCInBroadcastPkts >= 2u);
        assert(st.ifHCInUcastPkts >= 1u);

        NDIS_LINK_STATE ls;
        assert(query_oid(OID_GEN_LINK_STATE, &ls, sizeof(ls), &w, &n) == NDIS_STATUS_SUCCESS);
        assert(ls.MediaConnectState == MediaConnectStateConnected && ls.XmitLinkSpeed == 100000000ULL);

        NDIS_INTERRUPT_MODERATION_PARAMETERS im;
        assert(query_oid(OID_GEN_INTERRUPT_MODERATION, &im, sizeof(im), &w, &n) == NDIS_STATUS_SUCCESS);
        assert(im.InterruptModeration == NdisInterruptModerationNotSupported);

        ULONG tiny = 0u;
        assert(query_oid(OID_GEN_STATISTICS, &tiny, sizeof(tiny), &w, &n) == NDIS_STATUS_BUFFER_TOO_SHORT);
        assert(n == sizeof(NDIS_STATISTICS_INFO));
        assert(query_oid(0xDEADBEEFu, &tiny, sizeof(tiny), &w, &n) == NDIS_STATUS_NOT_SUPPORTED);

        /* Multicast LADRF filtering */
        uint8_t mcast[6] = { 0x01u, 0x00u, 0x5Eu, 0x00u, 0x00u, 0xFBu }; /* mDNS */
        ULONG pf = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_BROADCAST | NDIS_PACKET_TYPE_MULTICAST;
        assert(set_oid(OID_GEN_CURRENT_PACKET_FILTER, &pf, sizeof(pf)) == NDIS_STATUS_SUCCESS);
        assert(set_oid(OID_802_3_MULTICAST_LIST, mcast, sizeof(mcast)) == NDIS_STATUS_SUCCESS);

        uint8_t mframe[60]; memset(mframe, 0, sizeof(mframe));
        memcpy(mframe, mcast, 6); memcpy(mframe + 6, SIM_SERVER_MAC, 6);
        mframe[12] = 0x08; mframe[13] = 0x00;
        uint32_t prev_rx = g_rx_indicated_count;
        hw_inject_rx(mframe, sizeof(mframe));
        hw_tick();
        service_irq_if_asserted();
        assert(g_rx_indicated_count == prev_rx + 1u);
    }

    /* S09: Async MiniportPause (held RX NBL -> PENDING -> NdisMPauseComplete on Return) + Restart */
    {
        uint8_t uframe[60]; memset(uframe, 0, sizeof(uframe));
        memcpy(uframe, SIM_CLIENT_MAC, 6); memcpy(uframe + 6, SIM_SERVER_MAC, 6);
        uframe[12] = 0x08; uframe[13] = 0x00;
        g_hold_rx_nbls = 1;
        g_held_rx_head = NULL;
        hw_inject_rx(uframe, sizeof(uframe));
        hw_tick();
        service_irq_if_asserted();
        assert(g_held_rx_head != NULL);

        memset(&pp, 0, sizeof(pp));
        g_pause_complete_count = 0;
        assert(g_drv_chars.PauseHandler(g_adapter_ctx, &pp) == NDIS_STATUS_PENDING);
        assert(g_pause_complete_count == 0);

        g_hold_rx_nbls = 0;
        g_drv_chars.ReturnNetBufferListsHandler(g_adapter_ctx, g_held_rx_head, 0u);
        g_held_rx_head = NULL;
        assert(g_pause_complete_count == 1);

        assert(g_drv_chars.RestartHandler(g_adapter_ctx, &rp) == NDIS_STATUS_SUCCESS);
    }

    /* S10: MiniportResetEx + Link DOWN MediaSense + SurpriseRemove + Shutdown + Halt (zero leaks) */
    {
        BOOLEAN addrReset = TRUE;
        assert(g_drv_chars.ResetHandlerEx(g_adapter_ctx, &addrReset) == NDIS_STATUS_SUCCESS);
        assert(addrReset == FALSE);

        g_peer.link_up = 0;
        int prev_ind = g_link_ind_count;
        assert(g_drv_chars.CheckForHangHandlerEx(g_adapter_ctx) == FALSE);
        assert(g_link_ind_count == prev_ind + 1 && g_last_link_state == MediaConnectStateDisconnected);

        NET_DEVICE_PNP_EVENT ev; memset(&ev, 0, sizeof(ev));
        ev.DevicePnPEvent = NdisDevicePnPEventSurpriseRemoved;
        g_drv_chars.DevicePnPEventNotifyHandler(g_adapter_ctx, &ev);
        g_drv_chars.ShutdownHandlerEx(g_adapter_ctx, NdisShutdownPowerOff);
        g_drv_chars.HaltHandlerEx(g_adapter_ctx, NdisHaltDeviceSurpriseRemoved);
        assert_zero_leaks();
    }

    /* S11: DriverUnload */
    g_drv_chars.UnloadHandler((PDRIVER_OBJECT)0x1);
    assert(g_driver_reg_count == 0);

#ifdef USE_REAL_MU_PCNET
    printf("PASS_G7NET_E2E_MU_PCNET scenarios=11 tx=%u rx=%u dhcp_disc=%u dhcp_req=%u arp=%u\n",
           g_peer.tx_count, g_rx_indicated_count, g_peer.dhcp_discover_seen,
           g_peer.dhcp_request_seen, g_peer.arp_req_seen);
#else
    printf("PASS_G7NET_E2E_STANDALONE scenarios=11 tx=%u rx=%u dhcp_disc=%u dhcp_req=%u arp=%u\n",
           g_peer.tx_count, g_rx_indicated_count, g_peer.dhcp_discover_seen,
           g_peer.dhcp_request_seen, g_peer.arp_req_seen);
#endif
    return 0;
}
'''

G7NETBIND_E2E_HARNESS_C = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t   BYTE;
typedef uint16_t  WORD;
typedef uint32_t  DWORD, ULONG, *PULONG, UINT;
typedef int32_t   LONG;
typedef int       BOOL, *PBOOL;
typedef void     *HANDLE, *HKEY, *HDEVINFO, *HMODULE;
typedef const char *LPCSTR;
typedef void     *HWND;

#define WINAPI
#define TRUE 1
#define FALSE 0
#define INVALID_HANDLE_VALUE ((HANDLE)(uintptr_t)-1)
#define INVALID_FILE_ATTRIBUTES 0xFFFFFFFFu
#define FILE_ATTRIBUTE_DIRECTORY 0x10u
#define DIGCF_ALLCLASSES 0x04u
#define DIGCF_PRESENT    0x02u
#define SPDRP_HARDWAREID 1u
#define SPDRP_SERVICE    4u
#define SPDRP_DRIVER     9u
#define CR_SUCCESS       0u
#define KEY_READ         0x20019u
#define REG_SZ           1u
#define HKEY_LOCAL_MACHINE ((HKEY)(uintptr_t)0x80000002u)
#define VER_PLATFORM_WIN32_NT 2u

typedef struct { DWORD cbSize; DWORD DevInst; } SP_DEVINFO_DATA;
typedef struct {
    DWORD dwOSVersionInfoSize, dwMajorVersion, dwMinorVersion, dwBuildNumber, dwPlatformId;
    char szCSDVersion[128];
} OSVERSIONINFOA;
typedef struct { char String[16]; } IP_ADDRESS_STRING;
typedef struct _IP_ADDR_STRING { struct _IP_ADDR_STRING *Next; IP_ADDRESS_STRING IpAddress, IpMask; DWORD Context; } IP_ADDR_STRING;
typedef struct _IP_ADAPTER_INFO {
    struct _IP_ADAPTER_INFO *Next;
    char AdapterName[260];
    UINT AddressLength;
    BYTE Address[8];
    DWORD Index;
    UINT Type;
    UINT DhcpEnabled;
    IP_ADDR_STRING IpAddressList, GatewayList, DhcpServer;
} IP_ADAPTER_INFO, *PIP_ADAPTER_INFO;
typedef struct { DWORD dwIndex, dwOperStatus; } MIB_IFROW, *PMIB_IFROW;
typedef struct { IP_ADDR_STRING DnsServerList; } IP_PER_ADAPTER_INFO, *PIP_PER_ADAPTER_INFO;

static char g_out[16384];
static DWORD g_out_len = 0u;
static DWORD g_os_maj = 6u, g_os_min = 1u;
static int g_apple = 0, g_pcnet = 1, g_bound = 0, g_started = 0, g_bind_calls = 0;
static DWORD g_problem = 28u;
static int g_link_up = 0;
static char g_ip[16] = "0.0.0.0", g_mask[16] = "0.0.0.0", g_gw[16] = "", g_dhcp[16] = "", g_dns[16] = "";
static const char SECRET_GUID[] = "{DEADBEEF-9999-4444-8888-AABBCCDDEEFF}";
static const BYTE SECRET_MAC[6] = { 0xACu, 0xDEu, 0x48u, 0xAAu, 0xBBu, 0xCCu };

static int g7b_e2e_write_stdout(const char *s, DWORD n) {
    assert(g_out_len + n < sizeof(g_out));
    memcpy(g_out + g_out_len, s, n);
    g_out_len += n;
    g_out[g_out_len] = '\0';
    return 1;
}
static int g7b_e2e_rtl_get_version(DWORD *maj, DWORD *min) { *maj = g_os_maj; *min = g_os_min; return 1; }
static BOOL GetVersionExA(OSVERSIONINFOA *v) { v->dwPlatformId = 2u; v->dwMajorVersion = g_os_maj; v->dwMinorVersion = g_os_min; return TRUE; }
static HANDLE GetProcessHeap(void) { return (HANDLE)1; }
static void *HeapAlloc(HANDLE h, DWORD f, size_t n) { (void)h; (void)f; return calloc(1, n); }
static BOOL HeapFree(HANDLE h, DWORD f, void *p) { (void)h; (void)f; free(p); return TRUE; }
static BOOL FreeLibrary(HMODULE m) { (void)m; return TRUE; }
static DWORD GetLastError(void) { return 0u; }
static DWORD GetFileAttributesA(LPCSTR p) { return (p && strstr(p, "g7net.inf")) ? 0x20u : INVALID_FILE_ATTRIBUTES; }
static DWORD GetFullPathNameA(LPCSTR p, DWORD n, char *o, char **f) { (void)f; snprintf(o, n, "C:\\SecretUserDir\\g7net.inf"); (void)p; return (DWORD)strlen(o); }
static HDEVINFO SetupDiGetClassDevsA(void *a, LPCSTR b, HWND c, DWORD d) { (void)a;(void)b;(void)c;(void)d; return (HDEVINFO)1; }
static BOOL SetupDiDestroyDeviceInfoList(HDEVINFO s) { (void)s; return TRUE; }
static BOOL SetupDiEnumDeviceInfo(HDEVINFO s, DWORD idx, SP_DEVINFO_DATA *d) {
    (void)s;
    if (idx == 0u && g_apple) { d->DevInst = 1u; return TRUE; }
    if (idx == (DWORD)g_apple && g_pcnet) { d->DevInst = 2u; return TRUE; }
    return FALSE;
}
static BOOL SetupDiGetDeviceRegistryPropertyA(HDEVINFO s, SP_DEVINFO_DATA *d, DWORD p, DWORD *t, BYTE *b, DWORD sz, DWORD *req) {
    (void)s; (void)t; (void)req;
    memset(b, 0, sz);
    if (d->DevInst == 1u && p == SPDRP_HARDWAREID) {
        memcpy(b, "PCI\\VEN_106B&DEV_2005\0", 23); return TRUE;
    }
    if (d->DevInst == 2u) {
        if (p == SPDRP_HARDWAREID) {
            memcpy(b, "PCI\\VEN_1022&DEV_2000&SUBSYS_20001022&REV_02\0PCI\\VEN_1022&DEV_2000\0", 68);
            return TRUE;
        }
        if (p == SPDRP_SERVICE && g_bound) { strcpy((char *)b, "g7net"); return TRUE; }
        if (p == SPDRP_DRIVER && g_bound) { strcpy((char *)b, "{4d36e972-e325-11ce-bfc1-08002be10318}\\0007"); return TRUE; }
    }
    return FALSE;
}
static DWORD CM_Get_DevNode_Status(ULONG *st, ULONG *pr, DWORD inst, ULONG fl) {
    (void)inst; (void)fl;
    *st = g_started ? 0x00000008u : 0x00000400u;
    *pr = g_started ? 0u : g_problem;
    return CR_SUCCESS;
}
static LONG RegOpenKeyExA(HKEY r, LPCSTR s, DWORD o, DWORD a, HKEY *out) { (void)r;(void)s;(void)o;(void)a; *out = (HKEY)2; return 0L; }
static LONG RegCloseKey(HKEY k) { (void)k; return 0L; }
static LONG RegQueryValueExA(HKEY k, LPCSTR n, DWORD *r, DWORD *t, BYTE *d, DWORD *sz) {
    (void)k;(void)n;(void)r; *t = REG_SZ; strcpy((char *)d, SECRET_GUID); *sz = (DWORD)strlen(SECRET_GUID) + 1u; return 0L;
}
static ULONG g7b_e2e_get_adapters_info(PIP_ADAPTER_INFO buf, PULONG sz) {
    if (*sz < sizeof(IP_ADAPTER_INFO)) { *sz = (ULONG)sizeof(IP_ADAPTER_INFO); return 111u; }
    memset(buf, 0, sizeof(*buf));
    strcpy(buf->AdapterName, SECRET_GUID);
    buf->AddressLength = 6u; memcpy(buf->Address, SECRET_MAC, 6);
    buf->Index = 7u; buf->Type = 6u; buf->DhcpEnabled = 1u;
    strcpy(buf->IpAddressList.IpAddress.String, g_ip);
    strcpy(buf->IpAddressList.IpMask.String, g_mask);
    strcpy(buf->GatewayList.IpAddress.String, g_gw);
    strcpy(buf->DhcpServer.IpAddress.String, g_dhcp);
    return 0u;
}
static DWORD g7b_e2e_get_if_entry(PMIB_IFROW row) {
    row->dwOperStatus = g_link_up ? 5u : 2u;
    return 0u;
}
static DWORD g7b_e2e_get_per_adapter_info(ULONG idx, PIP_PER_ADAPTER_INFO b, PULONG sz) {
    (void)idx;
    if (*sz < sizeof(IP_PER_ADAPTER_INFO)) { *sz = (ULONG)sizeof(IP_PER_ADAPTER_INFO); return 111u; }
    memset(b, 0, sizeof(*b));
    strcpy(b->DnsServerList.IpAddress.String, g_dns);
    return 0u;
}
static BOOL g7b_e2e_update_driver(HWND w, LPCSTR hwid, LPCSTR inf, DWORD flags, PBOOL reboot) {
    (void)w; (void)inf;
    assert(flags == 0u); /* Must never pass INSTALLFLAG_FORCE */
    assert(strstr(hwid, "VEN_1022&DEV_2000") != NULL);
    g_bind_calls++;
    g_bound = 1; g_started = 1; g_problem = 0u;
    *reboot = FALSE;
    return TRUE;
}

#define G7NETBIND_HOST_E2E 1
#include "g7netbind.c"

static void assert_no_pii(void) {
    const char *bad[] = {
        "AC:DE", "AC-DE", "ACDE", "DEADBEEF", "AABBCC", "192.168.", "10.0.",
        "169.254.", "SecretUserDir", "g7net.inf", "8.8.8.8", NULL
    };
    for (int i = 0; bad[i]; ++i) {
        if (strstr(g_out, bad[i]) != NULL) {
            fprintf(stderr, "PII LEAK DETECTED (%s) in:\n%s\n", bad[i], g_out);
            abort();
        }
    }
}

static void reset_out(void) { g_out_len = 0u; g_out[0] = '\0'; }

int main(void) {
    /* 1. Vista/Win7/Win8.1 OS check & unbound -> /bind -> READY DHCP */
    g_os_maj = 6u; g_os_min = 3u; /* Windows 8.1 */
    g_apple = 0; g_pcnet = 1; g_bound = 0; g_started = 0; g_problem = 28u;
    g_link_up = 1; strcpy(g_ip, "192.168.50.25"); strcpy(g_mask, "255.255.255.0");
    strcpy(g_gw, "192.168.50.1"); strcpy(g_dhcp, "192.168.50.1"); strcpy(g_dns, "8.8.8.8");

    reset_out();
    assert(g7b_main("g7netbind.exe /status") == 1);
    assert(strstr(g_out, "OS_NT_VERSION=6.3\r\n") != NULL);
    assert(strstr(g_out, "NET_STATE=DRIVER_NOT_BOUND\r\n") != NULL);
    assert_no_pii();

    reset_out();
    assert(g7b_main("g7netbind.exe /bind C:\\SecretUserDir\\g7net.inf") == 0);
    assert(g_bind_calls == 1);
    assert(strstr(g_out, "BIND_STATUS=OK\r\n") != NULL);
    assert(strstr(g_out, "DRIVER_SERVICE=G7NET\r\n") != NULL);
    assert(strstr(g_out, "MAC_CLASS=VALID_UNICAST_GLOBAL\r\n") != NULL);
    assert(strstr(g_out, "DHCP_STATE=LEASE_ACTIVE\r\n") != NULL);
    assert(strstr(g_out, "IPV4_SCOPE=RFC1918_192_168\r\n") != NULL);
    assert(strstr(g_out, "IPV4_PREFIX_LEN=24\r\n") != NULL);
    assert(strstr(g_out, "NET_STATE=READY\r\n") != NULL);
    assert_no_pii();

    /* 2. APIPA fallback is NOT ready */
    strcpy(g_ip, "169.254.12.34"); strcpy(g_mask, "255.255.0.0"); g_gw[0] = '\0'; g_dhcp[0] = '\0';
    reset_out();
    assert(g7b_main("g7netbind.exe") == 1);
    assert(strstr(g_out, "DHCP_STATE=APIPA_FALLBACK\r\n") != NULL);
    assert(strstr(g_out, "IPV4_SCOPE=APIPA_LINK_LOCAL\r\n") != NULL);
    assert(strstr(g_out, "NET_STATE=WAITING_FOR_DHCP\r\n") != NULL);
    assert_no_pii();

    /* 3. Link down */
    g_link_up = 0;
    reset_out();
    assert(g7b_main("g7netbind.exe") == 1);
    assert(strstr(g_out, "LINK_STATE=DOWN\r\n") != NULL);
    assert(strstr(g_out, "NET_STATE=LINK_DOWN\r\n") != NULL);
    assert_no_pii();

    /* 4. Apple PCI 106B storage exposure fails closed with exit 2 */
    g_apple = 1;
    reset_out();
    assert(g7b_main("g7netbind.exe /bind C:\\SecretUserDir\\g7net.inf") == 2);
    assert(g_bind_calls == 1); /* Refused before calling UpdateDriver! */
    assert(strstr(g_out, "MAC_STORAGE_GUARD=FAIL_APPLE_PCI_EXPOSED\r\n") != NULL);
    assert_no_pii();

    /* 5. Unsupported OS (NT 5.2 XP x64) rejected with exit 2 */
    g_apple = 0; g_os_maj = 5u; g_os_min = 2u;
    reset_out();
    assert(g7b_main("g7netbind.exe") == 2);
    assert(strstr(g_out, "TARGET_OS_CHECK=UNSUPPORTED\r\n") != NULL);
    assert_no_pii();

    printf("PASS_G7NETBIND_E2E scenarios=5 pii_scrub=PASS\n");
    return 0;
}
'''


def run_host_e2e(host_cc: str) -> dict:
    results: dict[str, dict] = {}
    with tempfile.TemporaryDirectory() as tmp:
        td = Path(tmp)

        # 1. Standalone PCnet E2E against g7net.c (ASan + UBSan)
        src1 = td / "g7net_e2e.c"
        bin1 = td / "g7net_e2e"
        src1.write_text(G7NET_E2E_HARNESS_C, encoding="utf-8")
        subprocess.run(
            [host_cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
             "-Wno-unused-function", "-fsanitize=address,undefined",
             "-I", str(DIR), str(src1), "-o", str(bin1)],
            check=True,
        )
        out1 = subprocess.check_output([str(bin1)], text=True).strip()
        require("PASS_G7NET_E2E_STANDALONE" in out1, f"Unexpected standalone E2E output: {out1}")
        results["g7net_standalone_pcnet_e2e"] = {"status": "PASS", "summary": out1}

        # 2. Optional live cross-check against real Mu AuroraCsmPcnetImpl.h if present in workspace
        mu_csm = DIR.parents[2] / "mu" / "Silicon" / "Apple" / "AppleSiliconPkg" / "Application" / "AuroraCsm"
        if (mu_csm / "AuroraCsmPcnetImpl.h").is_file():
            bin_mu = td / "g7net_mu_e2e"
            subprocess.run(
                [host_cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                 "-Wno-unused-function", "-fsanitize=address,undefined",
                 "-DUSE_REAL_MU_PCNET=1", "-I", str(DIR), "-I", str(mu_csm),
                 str(src1), "-o", str(bin_mu)],
                check=True,
            )
            out_mu = subprocess.check_output([str(bin_mu)], text=True).strip()
            require("PASS_G7NET_E2E_MU_PCNET" in out_mu, f"Unexpected Mu PCnet E2E output: {out_mu}")
            results["g7net_real_mu_auroracsm_pcnet_e2e"] = {"status": "PASS", "summary": out_mu}
        else:
            results["g7net_real_mu_auroracsm_pcnet_e2e"] = {"status": "SKIPPED_NO_LOCAL_MU_TREE"}

        # 3. g7netbind.c E2E + PII scrub torture test (ASan + UBSan)
        src2 = td / "g7netbind_e2e.c"
        bin2 = td / "g7netbind_e2e"
        src2.write_text(G7NETBIND_E2E_HARNESS_C, encoding="utf-8")
        subprocess.run(
            [host_cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
             "-Wno-unused-function", "-fsanitize=address,undefined",
             "-I", str(DIR), str(src2), "-o", str(bin2)],
            check=True,
        )
        out2 = subprocess.check_output([str(bin2)], text=True).strip()
        require("PASS_G7NETBIND_E2E" in out2, f"Unexpected g7netbind E2E output: {out2}")
        results["g7netbind_e2e_pii_scrub"] = {"status": "PASS", "summary": out2}

    return results


def main() -> None:
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--out-dir", type=Path, required=True)
    cli.add_argument("--cc64", default="x86_64-w64-mingw32-gcc")
    cli.add_argument("--objdump64", default="x86_64-w64-mingw32-objdump")
    cli.add_argument("--host-cc", default="cc")
    cli.add_argument("--audit-only", action="store_true")
    cli.add_argument("--report", type=Path)
    args = cli.parse_args()

    out_dir = args.out_dir
    cc64_ver = subprocess.check_output([args.cc64, "--version"], text=True).splitlines()[0].strip()

    sys_audit = audit_pe32_plus(
        out_dir / "g7net.sys", is_sys=True, allowlist=ALLOWED_G7NET_SYS_IMPORTS, objdump64=args.objdump64
    )
    bind_audit = audit_pe32_plus(
        out_dir / "g7netbind.exe", is_sys=False, allowlist=ALLOWED_G7NETBIND_EXE_IMPORTS, objdump64=args.objdump64
    )
    inf_audit = audit_inf(DIR / "g7net.inf", out_dir / "g7net.inf")
    det = check_deterministic_rebuild(
        args.cc64,
        {
            "g7net.sys": sys_audit["sha256"],
            "g7net.inf": inf_audit["sha256"],
            "g7netbind.exe": bind_audit["sha256"],
        },
    )

    host_e2e = {} if args.audit_only else run_host_e2e(args.host_cc)

    report = {
        "component": "Glass7 NT 6.0-6.3 x64 NDIS 6.0 Network Driver (g7net)",
        "target_oses": [
            "Windows Vista x64 (NT 6.0)",
            "Windows 7 x64 (NT 6.1)",
            "Windows 8.1 x64 (NT 6.3)",
        ],
        "hardware_backing": "Mu/Aura NT desktop firmware AuroraCsm AMD PCnet-PCI (PCI\\VEN_1022&DEV_2000&SUBSYS_20001022&REV_02) -> Apple built-in Wi-Fi (G9Tx/G9Rx/G9Link/G9Mac)",
        "compiler": cc64_ver,
        "verification_scope": {
            "cross_build_pe32_plus": "PASS",
            "nt60_import_allowlist": "PASS",
            "ring0_zero_fpu_sse": "PASS",
            "inf_ntamd64_6_0_audit": "PASS",
            "deterministic_rebuild": det["status"],
            "host_emulated_e2e": "PASS" if host_e2e else "SKIPPED_AUDIT_ONLY",
            "on_guest_live_boot_bind_dhcp": "UNVERIFIED_BUILD_HOST_ONLY",
        },
        "artifacts": {
            "g7net.sys": sys_audit,
            "g7net.inf": inf_audit,
            "g7netbind.exe": bind_audit,
        },
        "determinism": det,
        "host_e2e": host_e2e,
    }

    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="ascii")

    print(json.dumps(report, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
