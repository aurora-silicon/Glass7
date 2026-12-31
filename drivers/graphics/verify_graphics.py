#!/usr/bin/env python3
r"""Self-contained PE32+ NT 6.0-6.3 static & determinism verifier for Glass7 G7GFX.EXE.

Zero third-party dependencies and zero dependency on GlassXP/Glass9x.

Audits:
1. Genuine PE32+ AMD64 NT 6.0 headers (machine 0x8664, magic 0x020B, timestamp 0,
   OS/Subsystem 6.0 WINDOWS_CUI, DYNAMIC_BASE|NX_COMPAT, HIGH_ENTROPY_VA clear,
   FORCE_INTEGRITY clear, exact CheckSumMappedFile checksum, zero W+X sections,
   zero Security/TLS/DelayImport/CLR directories).
2. Non-empty DIR64 .reloc and valid .pdata/.xdata UNWIND_INFO version 1.
3. Embedded .rsrc RT_MANIFEST (NT 6.x compatibility <supportedOS> GUIDs, amd64,
   asInvoker, dpiAware=true/pm, zero Win10/11 GUID) and RT_VERSION (VS_FIXEDFILEINFO
   VOS_NT_WINDOWS32, VFT_APP, G7GFX.EXE).
4. Strict Windows Vista SP2 (NT 6.0) AMD64 named import allowlist across
   KERNEL32.dll, USER32.dll, GDI32.dll, and ADVAPI32.dll (zero CRT/UCRT,
   zero Win7+/Win8+ APIs, zero ordinal imports).
5. Disassembly & binary scan: zero Ring-3 port I/O, zero privileged ops, zero
   __chkstk_ms, zero BIOS physical addresses, exact \\.\Glass7 path, zero
   GlassXP/Glass9x references, and zero fake GPU identity strings.
6. Source-tree independence and deterministic clean dual-build SHA-256.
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
import xml.etree.ElementTree as ET

GFX_DIR = Path(__file__).resolve().parent

IMAGE_FILE_MACHINE_AMD64 = 0x8664
PE32_PLUS_MAGIC = 0x020B
IMAGE_FILE_RELOCS_STRIPPED = 0x0001
IMAGE_SUBSYSTEM_WINDOWS_CUI = 3

IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA = 0x0020
IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE = 0x0040
IMAGE_DLLCHARACTERISTICS_FORCE_INTEGRITY = 0x0080
IMAGE_DLLCHARACTERISTICS_NX_COMPAT = 0x0100

IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_SCN_MEM_WRITE = 0x80000000

IMAGE_REL_BASED_ABSOLUTE = 0
IMAGE_REL_BASED_DIR64 = 10

DIR_IMPORT = 1
DIR_RESOURCE = 2
DIR_EXCEPTION = 3
DIR_SECURITY = 4
DIR_BASERELOC = 5
DIR_TLS = 9
DIR_DELAY_IMPORT = 13
DIR_CLR = 14

RT_VERSION = 16
RT_MANIFEST = 24

# Strict Windows Vista SP2 (NT 6.0) AMD64 static named export allowlist.
VISTA_SP2_X64_ALLOWLIST = {
    "KERNEL32.DLL": {
        "CloseHandle",
        "CreateFileA",
        "DeviceIoControl",
        "ExitProcess",
        "FlushConsoleInputBuffer",
        "FlushFileBuffers",
        "GetCommandLineA",
        "GetConsoleMode",
        "GetCurrentThreadId",
        "GetFileAttributesA",
        "GetLastError",
        "GetModuleHandleA",
        "GetProcAddress",
        "GetStdHandle",
        "GetSystemDirectoryA",
        "GetSystemInfo",
        "GetTickCount64",
        "GetVersionExA",
        "PeekConsoleInputA",
        "ReadConsoleInputA",
        "SetConsoleCtrlHandler",
        "SetLastError",
        "Sleep",
        "WriteFile",
    },
    "USER32.DLL": {
        "ChangeDisplaySettingsExA",
        "CloseDesktop",
        "CreateWindowExA",
        "DefWindowProcA",
        "DestroyWindow",
        "DispatchMessageA",
        "EnumDisplayDevicesA",
        "EnumDisplaySettingsA",
        "FillRect",
        "GetClientRect",
        "GetCursorPos",
        "GetDC",
        "GetSystemMetrics",
        "GetThreadDesktop",
        "GetUserObjectInformationA",
        "GetWindowRect",
        "OpenInputDesktop",
        "PeekMessageA",
        "RegisterClassA",
        "ReleaseDC",
        "SetCursorPos",
        "SetWindowPos",
        "ShowWindow",
        "TranslateMessage",
        "UnregisterClassA",
        "UpdateWindow",
    },
    "GDI32.DLL": {
        "BitBlt",
        "CreateSolidBrush",
        "DeleteObject",
        "GdiFlush",
        "GetDeviceCaps",
        "GetPixel",
        "PtVisible",
        "SetPixel",
    },
    "ADVAPI32.DLL": {
        "RegCloseKey",
        "RegEnumKeyExA",
        "RegOpenKeyExA",
        "RegQueryValueExA",
    },
}

EXPECTED_OS_GUIDS = {
    "{e2011457-1546-43c5-a5fe-008deee3d3f0}",  # Vista (6.0)
    "{35138b9a-5d96-4fbd-8e2d-a2440225f93a}",  # Windows 7 (6.1)
    "{4a2f28e3-53b9-4441-ba9c-d69d4a4a6e38}",  # Windows 8 (6.2)
    "{1f676c76-80e1-4239-95bb-83d0f6d0da78}",  # Windows 8.1 (6.3)
}

FORBIDDEN_INSN_RE = re.compile(
    r"^(in|out|inb|inw|inl|outb|outw|outl|insb|insw|insl|outsb|outsw|outsl|"
    r"cli|sti|hlt|rdmsr|wrmsr|lgdt|lidt|lldt|ltr|invlpg|sysret|swapgs)\b|"
    r"\b(___chkstk_ms|__chkstk)\b",
    re.IGNORECASE,
)

BIOS_PHYS_ADDRS = (
    0x000FD000,
    0x000FD040,
    0x000FD070,
    0x000FD080,
    0x000FE000,
)

FORBIDDEN_BINARY_STRINGS = (
    b"\\\\.\\GlassXP",
    b"GlassXP",
    b"Glass9x",
    b"Apple M3 Max",
    b"M3 Max",
    b"G15C",
    b"GeForce",
    b"Radeon",
    b"Intel HD",
    b"0x47396031",
)


def require(cond: bool, msg: str) -> None:
    if not cond:
        raise SystemExit(f"GLASS7 GRAPHICS VERIFY FAILED: {msg}")


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def compute_pe_checksum(data: bytes, checksum_offset: int) -> int:
    n = len(data)
    if n == 0:
        return 0
    padded = data + (b"\x00" if (n & 1) else b"")
    arr = array.array("H")
    arr.frombytes(padded)
    if sys.byteorder != "little":
        arr.byteswap()
    chk_word_idx = checksum_offset // 2
    acc = 0
    for idx, word in enumerate(arr):
        if idx == chk_word_idx or idx == chk_word_idx + 1:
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


def extract_resources(data: bytes, sections: list[dict], rsrc_rva: int) -> dict[tuple[int, int], bytes]:
    """Extract (type_id, resource_id) -> raw bytes from PE .rsrc tree."""
    base_off = rva_to_off(sections, rsrc_rva)
    require(base_off is not None, ".rsrc RVA not mapped")
    found: dict[tuple[int, int], bytes] = {}

    def walk(dir_off: int, path: list[int]) -> None:
        _, _, _, _, n_named, n_id = struct.unpack_from("<IIHHHH", data, dir_off)
        total = n_named + n_id
        for i in range(total):
            name_or_id, off_to_data = struct.unpack_from("<II", data, dir_off + 16 + i * 8)
            is_dir = (off_to_data & 0x80000000) != 0
            rel = off_to_data & 0x7FFFFFFF
            if is_dir:
                walk(base_off + rel, path + [name_or_id])
            else:
                entry_off = base_off + rel
                d_rva, d_sz, _, _ = struct.unpack_from("<IIII", data, entry_off)
                raw_off = rva_to_off(sections, d_rva)
                require(raw_off is not None and raw_off + d_sz <= len(data), "resource data out of bounds")
                if len(path) >= 2:
                    found[(path[0], path[1])] = data[raw_off : raw_off + d_sz]

    walk(base_off, [])
    return found


def audit_manifest(raw: bytes) -> dict:
    text = raw.decode("utf-8").strip("\x00\r\n ")
    root = ET.fromstring(text)
    ns_asm1 = "{urn:schemas-microsoft-com:asm.v1}"
    ns_asm3 = "{urn:schemas-microsoft-com:asm.v3}"
    ns_compat1 = "{urn:schemas-microsoft-com:compatibility.v1}"
    ns_smi = "{http://schemas.microsoft.com/SMI/2005/WindowsSettings}"

    ident = root.find(f"{ns_asm1}assemblyIdentity")
    require(ident is not None, "RT_MANIFEST missing assemblyIdentity")
    require(ident.attrib.get("processorArchitecture") == "amd64", "manifest arch != amd64")

    req_exec = root.find(f".//{ns_asm3}requestedExecutionLevel")
    require(req_exec is not None, "RT_MANIFEST missing requestedExecutionLevel")
    require(req_exec.attrib.get("level") == "asInvoker", "manifest execution level != asInvoker")
    require(req_exec.attrib.get("uiAccess") == "false", "manifest uiAccess != false")

    guids = {
        el.attrib.get("Id", "").lower()
        for el in root.findall(f".//{ns_compat1}supportedOS")
    }
    require(guids == EXPECTED_OS_GUIDS, f"manifest supportedOS GUID mismatch: {sorted(guids)}")

    dpi_el = root.find(f".//{ns_smi}dpiAware")
    require(dpi_el is not None and (dpi_el.text or "").strip().lower() == "true/pm",
            "RT_MANIFEST missing <dpiAware>true/pm</dpiAware>")

    return {
        "arch": "amd64",
        "execution_level": "asInvoker",
        "dpi_aware": True,
        "supported_os_guids": sorted(guids),
    }


def audit_version_resource(raw: bytes) -> dict:
    sig_pos = raw.find(struct.pack("<I", 0xFEEF04BD))
    require(sig_pos != -1 and sig_pos + 52 <= len(raw), "RT_VERSION missing VS_FIXEDFILEINFO")
    (
        _sig,
        _struc_ver,
        file_ver_ms,
        file_ver_ls,
        _prod_ver_ms,
        _prod_ver_ls,
        _flags_mask,
        _flags,
        file_os,
        file_type,
    ) = struct.unpack_from("<IIIIIIIIII", raw, sig_pos)
    require(file_os == 0x00040004, f"RT_VERSION FileOS 0x{file_os:08x} != VOS_NT_WINDOWS32")
    require(file_type == 1, f"RT_VERSION FileType {file_type} != VFT_APP")
    require("G7GFX.EXE".encode("utf-16-le") in raw, "RT_VERSION missing OriginalFilename G7GFX.EXE")
    ver = f"{file_ver_ms >> 16}.{file_ver_ms & 0xFFFF}.{file_ver_ls >> 16}.{file_ver_ls & 0xFFFF}"
    return {"file_version": ver, "file_os": "VOS_NT_WINDOWS32", "file_type": "VFT_APP"}


def audit_pe32_plus(exe_path: Path, objdump: str) -> dict:
    require(exe_path.is_file(), f"missing build artifact: {exe_path}")
    data = exe_path.read_bytes()
    require(len(data) >= 0x100 and data[:2] == b"MZ", f"{exe_path.name}: invalid DOS header")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    require(pe_off + 24 + 240 <= len(data), f"{exe_path.name}: truncated PE header")
    require(data[pe_off : pe_off + 4] == b"PE\x00\x00", f"{exe_path.name}: missing PE signature")

    machine, num_sections, timestamp, _, _, opt_size, characteristics = struct.unpack_from(
        "<HHIIIHH", data, pe_off + 4
    )
    require(machine == IMAGE_FILE_MACHINE_AMD64, f"machine 0x{machine:04x} != AMD64")
    require(timestamp == 0, f"non-zero PE timestamp {timestamp}")
    require((characteristics & IMAGE_FILE_RELOCS_STRIPPED) == 0, "RELOCS_STRIPPED set")

    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    require(magic == PE32_PLUS_MAGIC, f"magic 0x{magic:04x} != PE32+")
    entry_rva = struct.unpack_from("<I", data, opt_off + 16)[0]
    sec_align, file_align = struct.unpack_from("<II", data, opt_off + 32)
    os_maj, os_min = struct.unpack_from("<HH", data, opt_off + 40)
    sub_maj, sub_min = struct.unpack_from("<HH", data, opt_off + 48)
    size_of_image, size_of_headers, stored_checksum = struct.unpack_from("<III", data, opt_off + 56)
    subsystem, dll_chars = struct.unpack_from("<HH", data, opt_off + 68)
    num_dirs = struct.unpack_from("<I", data, opt_off + 108)[0]

    require(sec_align == 0x1000 and file_align == 0x200, "unexpected PE alignment")
    require((os_maj, os_min) == (6, 0), f"OS version {os_maj}.{os_min} != 6.0")
    require((sub_maj, sub_min) == (6, 0), f"Subsystem version {sub_maj}.{sub_min} != 6.0")
    require(subsystem == IMAGE_SUBSYSTEM_WINDOWS_CUI, f"Subsystem {subsystem} != WINDOWS_CUI")
    require((dll_chars & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE) != 0, "DYNAMIC_BASE missing")
    require((dll_chars & IMAGE_DLLCHARACTERISTICS_NX_COMPAT) != 0, "NX_COMPAT missing")
    require((dll_chars & IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA) == 0, "HIGH_ENTROPY_VA must be clear")
    require((dll_chars & IMAGE_DLLCHARACTERISTICS_FORCE_INTEGRITY) == 0, "FORCE_INTEGRITY must be clear")

    computed_checksum = compute_pe_checksum(data, opt_off + 64)
    require(stored_checksum != 0 and stored_checksum == computed_checksum,
            f"CheckSum invalid stored=0x{stored_checksum:08x} computed=0x{computed_checksum:08x}")

    require(num_dirs >= 16, "fewer than 16 data directories")
    dirs = [struct.unpack_from("<II", data, opt_off + 112 + i * 8) for i in range(16)]
    for idx, label in [
        (DIR_SECURITY, "Security"),
        (DIR_TLS, "TLS"),
        (DIR_DELAY_IMPORT, "DelayImport"),
        (DIR_CLR, "CLR"),
    ]:
        require(dirs[idx] == (0, 0), f"unexpected {label} directory")

    sec_off = opt_off + opt_size
    sections = []
    entry_sec = None
    for i in range(num_sections):
        raw_name, vsz, va, rsz, roff, _, _, _, _, ch = struct.unpack_from(
            "<8sIIIIIIHHI", data, sec_off + i * 40
        )
        name = raw_name.rstrip(b"\x00").decode("ascii", errors="replace")
        require(not ((ch & IMAGE_SCN_MEM_WRITE) and (ch & IMAGE_SCN_MEM_EXECUTE)),
                f"section {name} is W+X")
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
            require((ch & IMAGE_SCN_MEM_EXECUTE) != 0, f"entry RVA in non-exec section {name}")
    require(entry_sec is not None, "entry RVA outside all sections")

    # .reloc validation
    reloc_rva, reloc_sz = dirs[DIR_BASERELOC]
    require(reloc_rva != 0 and reloc_sz >= 8, "missing .reloc directory")
    reloc_off = rva_to_off(sections, reloc_rva)
    require(reloc_off is not None, ".reloc unmapped")
    reloc_counts: dict[str, int] = {}
    pos = 0
    while pos + 8 <= reloc_sz:
        page_rva, block_sz = struct.unpack_from("<II", data, reloc_off + pos)
        if block_sz == 0:
            break
        require(block_sz >= 8 and (block_sz & 1) == 0 and pos + block_sz <= reloc_sz, "malformed .reloc")
        for j in range((block_sz - 8) // 2):
            entry = struct.unpack_from("<H", data, reloc_off + pos + 8 + j * 2)[0]
            rtype = entry >> 12
            if rtype == IMAGE_REL_BASED_ABSOLUTE:
                reloc_counts["ABSOLUTE"] = reloc_counts.get("ABSOLUTE", 0) + 1
            elif rtype == IMAGE_REL_BASED_DIR64:
                reloc_counts["DIR64"] = reloc_counts.get("DIR64", 0) + 1
                require(rva_to_off(sections, page_rva + (entry & 0x0FFF)) is not None, "DIR64 target unmapped")
            else:
                require(False, f"unexpected reloc type {rtype}")
        pos += block_sz
    require(reloc_counts.get("DIR64", 0) >= 1, "expected >= 1 DIR64 relocation")

    # .pdata / UNWIND_INFO v1 validation
    exc_rva, exc_sz = dirs[DIR_EXCEPTION]
    require(exc_rva != 0 and exc_sz >= 12 and (exc_sz % 12) == 0, "missing/misaligned .pdata")
    exc_off = rva_to_off(sections, exc_rva)
    require(exc_off is not None, ".pdata unmapped")
    unwind_versions = set()
    for i in range(exc_sz // 12):
        b_rva, e_rva, u_rva = struct.unpack_from("<III", data, exc_off + i * 12)
        require(b_rva < e_rva, f"invalid RUNTIME_FUNCTION[{i}]")
        u_off = rva_to_off(sections, u_rva)
        require(u_off is not None, f"UNWIND_INFO[{i}] unmapped")
        unwind_versions.add(data[u_off] & 0x07)
    require(unwind_versions == {1}, f"expected UNWIND_INFO v1 only, got {sorted(unwind_versions)}")

    # .rsrc manifest & version validation
    rsrc_rva, rsrc_sz = dirs[DIR_RESOURCE]
    require(rsrc_rva != 0 and rsrc_sz > 0, "missing .rsrc directory")
    resources = extract_resources(data, sections, rsrc_rva)
    require((RT_MANIFEST, 1) in resources, "missing RT_MANIFEST (24/1)")
    require((RT_VERSION, 1) in resources, "missing RT_VERSION (16/1)")
    manifest_info = audit_manifest(resources[(RT_MANIFEST, 1)])
    version_info = audit_version_resource(resources[(RT_VERSION, 1)])

    # Import table audit
    imp_rva, imp_sz = dirs[DIR_IMPORT]
    require(imp_rva != 0 and imp_sz >= 20, "missing import directory")
    imp_off = rva_to_off(sections, imp_rva)
    require(imp_off is not None, "import directory unmapped")
    actual_imports: dict[str, set[str]] = {}
    idx = 0
    while True:
        oft, _, _, name_rva, ft = struct.unpack_from("<IIIII", data, imp_off + idx * 20)
        if oft == 0 and name_rva == 0 and ft == 0:
            break
        mod_off = rva_to_off(sections, name_rva)
        require(mod_off is not None, "import module name unmapped")
        mod_name = read_cstr(data, mod_off).upper()
        if "." not in mod_name:
            mod_name += ".DLL"
        thunk_off = rva_to_off(sections, oft if oft != 0 else ft)
        require(thunk_off is not None, f"import thunk unmapped for {mod_name}")
        tpos = 0
        while True:
            val = struct.unpack_from("<Q", data, thunk_off + tpos)[0]
            if val == 0:
                break
            require((val & (1 << 63)) == 0, f"forbidden ordinal import from {mod_name}")
            ibn_off = rva_to_off(sections, val & 0x7FFFFFFF)
            require(ibn_off is not None, "import-by-name unmapped")
            actual_imports.setdefault(mod_name, set()).add(read_cstr(data, ibn_off + 2))
            tpos += 8
        idx += 1

    extra_mods = set(actual_imports.keys()) - set(VISTA_SP2_X64_ALLOWLIST.keys())
    require(not extra_mods, f"unapproved DLL imports: {sorted(extra_mods)}")
    for mod, syms in actual_imports.items():
        extra_syms = syms - VISTA_SP2_X64_ALLOWLIST[mod]
        require(not extra_syms, f"unapproved symbols from {mod}: {sorted(extra_syms)}")

    # Disassembly scan
    dis = subprocess.check_output([objdump, "-d", str(exe_path)], text=True)
    bad_insns = []
    for line in dis.splitlines():
        parts = line.split("\t")
        if len(parts) < 3:
            continue
        insn = parts[2].strip()
        if FORBIDDEN_INSN_RE.search(insn):
            bad_insns.append(insn)
    require(not bad_insns, f"forbidden instructions in disassembly: {bad_insns[:5]}")

    # Raw binary string & physical address scans
    require(b"\\\\.\\Glass7\x00" in data, "expected exact \\\\.\\Glass7 path in binary")
    for bad_s in FORBIDDEN_BINARY_STRINGS:
        require(bad_s not in data, f"forbidden string present in binary: {bad_s!r}")
    for addr in BIOS_PHYS_ADDRS:
        require(struct.pack("<I", addr) not in data, f"forbidden BIOS physical address 0x{addr:08x}")

    return {
        "file": exe_path.name,
        "size_bytes": len(data),
        "sha256": sha256_file(exe_path),
        "format": "PE32+",
        "machine": f"0x{machine:04x}",
        "os_version": f"{os_maj}.{os_min}",
        "subsystem": f"WINDOWS_CUI:{sub_maj}.{sub_min}",
        "dll_characteristics": f"0x{dll_chars:04x}",
        "size_of_image": f"0x{size_of_image:x}",
        "size_of_headers": f"0x{size_of_headers:x}",
        "checksum": f"0x{stored_checksum:08x}",
        "checksum_valid": True,
        "timestamp": timestamp,
        "entry_section": entry_sec,
        "sections": [s["name"] for s in sections],
        "zero_wx_sections": True,
        "reloc_types": reloc_counts,
        "pdata_entries": exc_sz // 12,
        "unwind_versions": sorted(unwind_versions),
        "manifest": manifest_info,
        "version_resource": version_info,
        "import_count": sum(len(v) for v in actual_imports.values()),
        "imports": {k: sorted(v) for k, v in sorted(actual_imports.items())},
        "disasm_audit": "PASS_ZERO_PORT_IO_PRIV_CHKSTK",
        "binary_scan": "PASS_GLASS7_ONLY_NO_FAKE_GPU_NO_BIOS_ADDR",
    }


def check_source_independence() -> dict:
    checked = [
        GFX_DIR / "g7gfx.c",
        GFX_DIR / "g7gfx_abi.h",
        GFX_DIR / "g7gfx.manifest",
        GFX_DIR / "g7gfx.rc",
        GFX_DIR / "Makefile",
    ]
    forbidden = [
        (re.compile(r"\.\./\.\./\.\./Glass(XP|9x)", re.IGNORECASE), "cross-repo path"),
        (re.compile(r"\\\\\.\\\\GlassXP"), "GlassXP device path"),
        (re.compile(r"Apple M3 Max|G9_T6031|0x47396031"), "hardcoded/fake GPU identity"),
    ]
    for p in checked:
        txt = p.read_text(encoding="utf-8")
        for pat, desc in forbidden:
            require(not pat.search(txt), f"{p.name}: forbidden {desc}")
    return {"status": "PASS", "checked_files": [p.name for p in checked]}


def check_deterministic_rebuild(
    expected_sha: str, cc: str, windres: str, gxp_incdir: str, bridge_incdir: str
) -> dict:
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "G7GFX.EXE"
        subprocess.run(
            [
                "make",
                "-C",
                str(GFX_DIR),
                f"CC={cc}",
                f"WINDRES={windres}",
                f"GXP_INCDIR={gxp_incdir}",
                f"BRIDGE_INCDIR={bridge_incdir}",
                f"OUT={out}",
                "all",
            ],
            check=True,
            stdout=subprocess.DEVNULL,
        )
        got = sha256_file(out)
        require(got == expected_sha, f"non-deterministic rebuild: {got} != {expected_sha}")
    return {"status": "PASS", "sha256": got}


def main() -> None:
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--exe", type=Path, required=True)
    cli.add_argument("--cc", default="x86_64-w64-mingw32-gcc")
    cli.add_argument("--windres", default="x86_64-w64-mingw32-windres")
    cli.add_argument("--objdump", default="x86_64-w64-mingw32-objdump")
    cli.add_argument("--gxp-incdir", default="../../include")
    cli.add_argument("--bridge-incdir", default="../bridge")
    cli.add_argument("--report", type=Path)
    args = cli.parse_args()

    cc_ver = subprocess.check_output([args.cc, "--version"], text=True).splitlines()[0].strip()
    try:
        git_head = subprocess.check_output(
            ["git", "-C", str(GFX_DIR), "rev-parse", "HEAD"],
            text=True,
            stderr=subprocess.DEVNULL,
        ).strip()
    except Exception:
        git_head = "UNKNOWN"
    pe = audit_pe32_plus(args.exe, args.objdump)
    indep = check_source_independence()
    det = check_deterministic_rebuild(
        pe["sha256"], args.cc, args.windres, args.gxp_incdir, args.bridge_incdir
    )

    report = {
        "project": "Glass7",
        "component": "drivers/graphics",
        "git_head": git_head,
        "target_os": "Windows Vista SP2 / 7 SP1 / 8.1 x64 Workstation (NT 6.0-6.3 AMD64)",
        "compiler": cc_ver,
        "verification_scope": {
            "pe32_plus_nt60_headers": "PASS",
            "vista_sp2_named_import_allowlist": "PASS",
            "manifest_vista_to_win81_dpi_aware": "PASS",
            "version_resource_nt": "PASS",
            "disasm_zero_ring3_port_io_priv_chkstk": "PASS",
            "no_fake_gpu_identity_or_bios_addr": "PASS",
            "source_tree_independence": indep["status"],
            "deterministic_dual_build": det["status"],
            "on_device_j516c_and_guest_runs": "UNVERIFIED_BUILD_HOST_ONLY",
        },
        "artifact": pe,
        "independence": indep,
        "determinism": det,
    }

    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="ascii")

    print(json.dumps(report, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
