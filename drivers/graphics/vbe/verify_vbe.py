#!/usr/bin/env python3
"""Self-contained PE32+ AMD64 NT 6.0/6.1 static verifier for Glass7 G7VBE.SYS.

Validates:
1. Genuine PE32+ AMD64 NATIVE 6.0 binary headers, exact CheckSumMappedFile
   checksum, zero timestamp, non-empty DIR64 .reloc, valid .pdata UNWIND_INFO v1,
   zero W+X sections, zero CLR/TLS/DelayImport/Security directories, and NT 6.0
   DllCharacteristics (DYNAMIC_BASE | NX_COMPAT, no HIGH_ENTROPY_VA, no
   FORCE_INTEGRITY, no TSAWARE).
2. Strict VIDEOPRT.SYS-only import allowlist (zero NTOSKRNL, HAL, CRT, user-mode
   DLLs, DbgPrint, or ordinal-only imports).
3. Disassembly audit: zero FPU/MMX/SSE/AVX, zero chkstk, and zero raw Ring-0
   in/out instructions (all port I/O goes strictly through VideoPort* APIs).
4. Deterministic clean rebuild: byte-identical SHA-256 across an isolated rebuild.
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

VBE_DIR = Path(__file__).resolve().parent

IMAGE_FILE_MACHINE_AMD64 = 0x8664
PE32_PLUS_MAGIC = 0x020B
IMAGE_FILE_RELOCS_STRIPPED = 0x0001
IMAGE_SUBSYSTEM_NATIVE = 1

IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA = 0x0020
IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE = 0x0040
IMAGE_DLLCHARACTERISTICS_FORCE_INTEGRITY = 0x0080
IMAGE_DLLCHARACTERISTICS_NX_COMPAT = 0x0100
IMAGE_DLLCHARACTERISTICS_TERMINAL_SERVER_AWARE = 0x8000

IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_SCN_MEM_WRITE = 0x80000000

IMAGE_REL_BASED_ABSOLUTE = 0
IMAGE_REL_BASED_DIR64 = 10

DIR_IMPORT = 1
DIR_EXCEPTION = 3
DIR_SECURITY = 4
DIR_BASERELOC = 5
DIR_TLS = 9
DIR_DELAY_IMPORT = 13
DIR_CLR = 14

ALLOWED_IMPORTS = {
    "VIDEOPRT.SYS": {
        "VideoPortFreeDeviceBase",
        "VideoPortGetAccessRanges",
        "VideoPortGetBusData",
        "VideoPortGetDeviceBase",
        "VideoPortInitialize",
        "VideoPortMapMemory",
        "VideoPortMoveMemory",
        "VideoPortReadPortUchar",
        "VideoPortReadPortUshort",
        "VideoPortReadRegisterUshort",
        "VideoPortSetRegistryParameters",
        "VideoPortUnmapMemory",
        "VideoPortWritePortUchar",
        "VideoPortWritePortUshort",
        "VideoPortWriteRegisterUshort",
        "VideoPortZeroMemory",
    }
}

FORBIDDEN_SIMD_FPU_RE = re.compile(
    r"\b(xmm\d+|ymm\d+|zmm\d+|mm[0-7]|st\(\d+\)|"
    r"movap[sd]|movup[sd]|movdqa|movdqu|movs[sd]|pxor|por|pand|emms|"
    r"fld[a-z0-9]*|fst[a-z0-9]*|fadd[a-z0-9]*|fmul[a-z0-9]*|fdiv[a-z0-9]*|"
    r"___chkstk_ms|__chkstk)\b",
    re.IGNORECASE,
)

FORBIDDEN_RAW_PORTIO_RE = re.compile(
    r"^(in|out|inb|inw|inl|outb|outw|outl|insb|insw|insl|outsb|outsw|outsl)\b",
    re.IGNORECASE,
)


def require(cond: bool, msg: str) -> None:
    if not cond:
        raise SystemExit(f"G7VBE VERIFY FAILED: {msg}")


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def compute_pe_checksum(data: bytes, checksum_offset: int) -> int:
    n = len(data)
    padded = data + (b"\x00" if (n & 1) else b"")
    arr = array.array("H")
    arr.frombytes(padded)
    if sys.byteorder != "little":
        arr.byteswap()
    chk_idx = checksum_offset // 2
    acc = 0
    for idx, word in enumerate(arr):
        if idx == chk_idx or idx == chk_idx + 1:
            continue
        acc += word
        acc = (acc & 0xFFFF) + (acc >> 16)
    acc = (acc & 0xFFFF) + (acc >> 16)
    return (acc + n) & 0xFFFFFFFF


def rva_to_off(sections: list[dict], rva: int) -> int | None:
    for s in sections:
        span = max(s["virtual_size"], s["raw_size"])
        if s["virtual_address"] <= rva < s["virtual_address"] + span:
            delta = rva - s["virtual_address"]
            if delta < s["raw_size"]:
                return s["raw_offset"] + delta
            return None
    return None


def read_cstr(data: bytes, off: int) -> str:
    end = data.find(b"\x00", off)
    require(end != -1, f"unterminated C string at offset 0x{off:x}")
    return data[off:end].decode("ascii")


def audit_pe32p(path: Path, objdump64: str) -> dict:
    require(path.is_file(), f"missing binary: {path}")
    data = path.read_bytes()
    require(len(data) >= 0x100 and data[:2] == b"MZ", "invalid DOS header")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    require(pe_off + 24 + 240 <= len(data), "truncated PE header")
    require(data[pe_off : pe_off + 4] == b"PE\x00\x00", "missing PE signature")

    (
        machine,
        num_sections,
        timestamp,
        _sym_ptr,
        _num_syms,
        opt_size,
        characteristics,
    ) = struct.unpack_from("<HHIIIHH", data, pe_off + 4)

    require(machine == IMAGE_FILE_MACHINE_AMD64, f"machine 0x{machine:04x} != AMD64")
    require(timestamp == 0, f"non-zero timestamp {timestamp}")
    require(
        (characteristics & IMAGE_FILE_RELOCS_STRIPPED) == 0,
        "IMAGE_FILE_RELOCS_STRIPPED must not be set",
    )

    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    require(magic == PE32_PLUS_MAGIC, f"magic 0x{magic:04x} != PE32+")

    entry_rva = struct.unpack_from("<I", data, opt_off + 16)[0]
    image_base = struct.unpack_from("<Q", data, opt_off + 24)[0]
    sec_align, file_align = struct.unpack_from("<II", data, opt_off + 32)
    os_maj, os_min = struct.unpack_from("<HH", data, opt_off + 40)
    sub_maj, sub_min = struct.unpack_from("<HH", data, opt_off + 48)
    _size_of_image, _size_of_headers, stored_checksum = struct.unpack_from("<III", data, opt_off + 56)
    subsystem, dll_chars = struct.unpack_from("<HH", data, opt_off + 68)
    num_dirs = struct.unpack_from("<I", data, opt_off + 108)[0]

    require(sec_align == 0x1000, f"SectionAlignment 0x{sec_align:x} != 0x1000")
    require(file_align == 0x200, f"FileAlignment 0x{file_align:x} != 0x200")
    require((os_maj, os_min) == (6, 0), f"OS version {os_maj}.{os_min} != 6.0")
    require((sub_maj, sub_min) == (6, 0), f"Subsystem version {sub_maj}.{sub_min} != 6.0")
    require(subsystem == IMAGE_SUBSYSTEM_NATIVE, f"Subsystem {subsystem} != NATIVE")

    expected_dll = IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE | IMAGE_DLLCHARACTERISTICS_NX_COMPAT
    require(dll_chars == expected_dll, f"DllCharacteristics 0x{dll_chars:04x} != 0x{expected_dll:04x}")

    computed_checksum = compute_pe_checksum(data, opt_off + 64)
    require(stored_checksum != 0, "PE CheckSum is zero")
    require(
        stored_checksum == computed_checksum,
        f"PE CheckSum mismatch stored=0x{stored_checksum:08x} computed=0x{computed_checksum:08x}",
    )

    require(num_dirs >= 16, f"NumberOfRvaAndSizes {num_dirs} < 16")
    dirs = [struct.unpack_from("<II", data, opt_off + 112 + i * 8) for i in range(16)]
    for idx, label in [
        (DIR_SECURITY, "Security"),
        (DIR_TLS, "TLS"),
        (DIR_DELAY_IMPORT, "DelayImport"),
        (DIR_CLR, "CLR"),
    ]:
        require(dirs[idx][0] == 0 and dirs[idx][1] == 0, f"unexpected {label} directory")

    sec_off = opt_off + opt_size
    sections: list[dict] = []
    entry_sec = None
    for i in range(num_sections):
        raw_name, vsz, va, rsz, roff, _, _, _, _, ch = struct.unpack_from(
            "<8sIIIIIIHHI", data, sec_off + i * 40
        )
        name = raw_name.rstrip(b"\x00").decode("ascii", errors="replace")
        require(
            not ((ch & IMAGE_SCN_MEM_WRITE) and (ch & IMAGE_SCN_MEM_EXECUTE)),
            f"section {name} is W+X",
        )
        sections.append(
            {
                "name": name,
                "virtual_size": vsz,
                "virtual_address": va,
                "raw_size": rsz,
                "raw_offset": roff,
                "characteristics": ch,
            }
        )
        if va <= entry_rva < va + max(vsz, rsz):
            entry_sec = name
    require(entry_sec == ".text", f"entry RVA 0x{entry_rva:x} in {entry_sec}, expected .text")

    # Audit imports
    imp_rva, imp_sz = dirs[DIR_IMPORT]
    require(imp_rva != 0 and imp_sz >= 20, "missing import directory")
    imp_off = rva_to_off(sections, imp_rva)
    require(imp_off is not None, "unmapped import directory")

    found_imports: dict[str, list[str]] = {}
    cur = imp_off
    while cur + 20 <= len(data):
        ilt_rva, _ts, _fwd, name_rva, iat_rva = struct.unpack_from("<IIIII", data, cur)
        cur += 20
        if ilt_rva == 0 and name_rva == 0 and iat_rva == 0:
            break
        name_off = rva_to_off(sections, name_rva)
        require(name_off is not None, "unmapped import DLL name")
        dll_name = read_cstr(data, name_off).upper()
        require(dll_name in ALLOWED_IMPORTS, f"disallowed import module: {dll_name}")

        thunk_rva = ilt_rva if ilt_rva != 0 else iat_rva
        thunk_off = rva_to_off(sections, thunk_rva)
        require(thunk_off is not None, f"unmapped thunk table for {dll_name}")

        funcs: list[str] = []
        while thunk_off + 8 <= len(data):
            val = struct.unpack_from("<Q", data, thunk_off)[0]
            thunk_off += 8
            if val == 0:
                break
            require((val & (1 << 63)) == 0, f"ordinal-only import in {dll_name}")
            hint_off = rva_to_off(sections, int(val & 0x7FFFFFFF))
            require(hint_off is not None, f"unmapped import hint/name in {dll_name}")
            fn_name = read_cstr(data, hint_off + 2)
            require(fn_name in ALLOWED_IMPORTS[dll_name], f"disallowed import {dll_name}!{fn_name}")
            funcs.append(fn_name)
        found_imports[dll_name] = sorted(funcs)

    require(list(found_imports.keys()) == ["VIDEOPRT.SYS"], f"unexpected import modules: {found_imports}")
    require("VideoPortInitialize" in found_imports["VIDEOPRT.SYS"], "missing VideoPortInitialize import")

    # Audit DIR64 base relocations
    rel_rva, rel_sz = dirs[DIR_BASERELOC]
    require(rel_rva != 0 and rel_sz >= 8, "missing base relocation directory")
    rel_off = rva_to_off(sections, rel_rva)
    require(rel_off is not None, "unmapped base relocation directory")
    dir64_count = 0
    pos = 0
    while pos + 8 <= rel_sz:
        _page_rva, blk_sz = struct.unpack_from("<II", data, rel_off + pos)
        if blk_sz == 0:
            break
        require(blk_sz >= 8 and pos + blk_sz <= rel_sz, "malformed .reloc block")
        entries = (blk_sz - 8) // 2
        for e in range(entries):
            ent = struct.unpack_from("<H", data, rel_off + pos + 8 + e * 2)[0]
            rtype = ent >> 12
            if rtype == IMAGE_REL_BASED_DIR64:
                dir64_count += 1
            else:
                require(rtype == IMAGE_REL_BASED_ABSOLUTE, f"unexpected reloc type {rtype}")
        pos += blk_sz
    require(dir64_count > 0, "no DIR64 base relocations found")

    # Audit .pdata / UNWIND_INFO v1
    exc_rva, exc_sz = dirs[DIR_EXCEPTION]
    require(exc_rva != 0 and exc_sz >= 12 and (exc_sz % 12) == 0, "missing/malformed .pdata")
    exc_off = rva_to_off(sections, exc_rva)
    require(exc_off is not None, "unmapped .pdata")
    pdata_entries = exc_sz // 12
    for i in range(pdata_entries):
        begin_rva, end_rva, unwind_rva = struct.unpack_from("<III", data, exc_off + i * 12)
        require(begin_rva < end_rva, f"invalid .pdata range 0x{begin_rva:x}..0x{end_rva:x}")
        u_off = rva_to_off(sections, unwind_rva)
        require(u_off is not None, f"unmapped UNWIND_INFO RVA 0x{unwind_rva:x}")
        ver_flags = data[u_off]
        require((ver_flags & 0x07) == 1, f"UNWIND_INFO version {(ver_flags & 0x07)} != 1")

    # Audit disassembly (zero FPU/MMX/SSE/AVX, zero chkstk, zero raw in/out)
    dis = subprocess.run(
        [objdump64, "-d", "-M", "intel", str(path)],
        capture_output=True,
        text=True,
        check=True,
    )
    for line in dis.stdout.splitlines():
        m = re.match(r"^\s*[0-9a-f]+:\s+(?:[0-9a-f]{2}\s+)+(\S+.*)$", line)
        if not m:
            continue
        insn = m.group(1).strip()
        require(FORBIDDEN_SIMD_FPU_RE.search(insn) is None, f"forbidden Ring-0 FPU/SIMD/chkstk insn: {insn}")
        require(FORBIDDEN_RAW_PORTIO_RE.match(insn) is None, f"forbidden raw port I/O insn: {insn}")

    return {
        "path": str(path),
        "size": len(data),
        "sha256": sha256_file(path),
        "image_base": f"0x{image_base:x}",
        "entry_rva": f"0x{entry_rva:x}",
        "checksum": f"0x{stored_checksum:08x}",
        "dir64_relocs": dir64_count,
        "pdata_entries": pdata_entries,
        "imports": found_imports,
        "sections": [s["name"] for s in sections],
    }


def verify_obj_no_crt(obj_path: Path, nm64: str) -> list[str]:
    require(obj_path.is_file(), f"missing object file: {obj_path}")
    out = subprocess.run([nm64, "-u", str(obj_path)], capture_output=True, text=True, check=True)
    undefs = []
    for line in out.stdout.splitlines():
        parts = line.strip().split()
        if len(parts) >= 2 and parts[0] == "U":
            sym = parts[1]
            require(
                sym.startswith("__imp_VideoPort") or sym.startswith("VideoPort"),
                f"unexpected unresolved symbol in miniport.o: {sym}",
            )
            undefs.append(sym)
    return sorted(undefs)


def verify_deterministic_rebuild(sys_path: Path, cc64: str, dlltool64: str) -> str:
    orig_hash = sha256_file(sys_path)
    with tempfile.TemporaryDirectory(prefix="g7vbe-repro-") as td:
        out_dir = Path(td)
        subprocess.run(
            [
                "make",
                "-C",
                str(VBE_DIR),
                f"OUT={out_dir}",
                f"CC64={cc64}",
                f"DLLTOOL64={dlltool64}",
                "all",
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        rebuilt_hash = sha256_file(out_dir / "G7VBE.SYS")
    require(
        orig_hash == rebuilt_hash,
        f"non-deterministic build: orig={orig_hash} rebuilt={rebuilt_hash}",
    )
    return rebuilt_hash


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify Glass7 G7VBE.SYS PE32+ binary")
    ap.add_argument("--sys", required=True, type=Path)
    ap.add_argument("--obj", required=True, type=Path)
    ap.add_argument("--cc64", default="x86_64-w64-mingw32-gcc")
    ap.add_argument("--dlltool64", default="x86_64-w64-mingw32-dlltool")
    ap.add_argument("--objdump64", default="x86_64-w64-mingw32-objdump")
    ap.add_argument("--nm64", default="x86_64-w64-mingw32-nm")
    ap.add_argument("--report", type=Path, default=None)
    args = ap.parse_args()

    pe_info = audit_pe32p(args.sys, args.objdump64)
    obj_undefs = verify_obj_no_crt(args.obj, args.nm64)
    repro_hash = verify_deterministic_rebuild(args.sys, args.cc64, args.dlltool64)

    report = {
        "status": "PASS",
        "binary": pe_info,
        "object_undefined_symbols": obj_undefs,
        "deterministic_rebuild_sha256": repro_hash,
    }
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(
        f"G7VBE VERIFY PASS: {args.sys} "
        f"size={pe_info['size']} checksum={pe_info['checksum']} "
        f"sha256={pe_info['sha256'][:16]}... "
        f"imports={len(pe_info['imports']['VIDEOPRT.SYS'])} "
        f"relocs={pe_info['dir64_relocs']} pdata={pe_info['pdata_entries']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
