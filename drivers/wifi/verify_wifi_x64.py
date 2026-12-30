#!/usr/bin/env python3
"""Self-contained PE32+ AMD64 verifier for Glass7 G7WIFI.EXE (NT 6.0-6.3 x64).

Zero sibling-repository dependencies and zero third-party packages.
Verifies:
1. Genuine PE32+ AMD64 Windows GUI subsystem 6.0, OS version 6.0, zero PE
   timestamp, valid CheckSumMappedFile checksum, DYNAMIC_BASE + NX_COMPAT,
   zero HIGH_ENTROPY_VA, non-empty DIR64 .reloc, AMD64 .pdata with UNWIND_INFO
   version 1, zero W+X sections, and executable entry point.
2. Strict NT 6.0-6.3 x64 import allowlist across KERNEL32.dll, USER32.dll,
   GDI32.dll, SHELL32.dll, and IPHLPAPI.dll (zero CRT, zero ordinal imports).
3. Zero Ring-3 port I/O or privileged instructions in x64 disassembly.
4. Binary contains \\\\.\\Glass7 and zero GlassXP references; drivers/wifi
   sources and Makefile contain zero sibling repository dependencies.
5. Bit-for-bit deterministic SHA-256 rebuild check.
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

IMAGE_FILE_MACHINE_AMD64 = 0x8664
PE32_PLUS_MAGIC = 0x020B
IMAGE_SUBSYSTEM_WINDOWS_GUI = 2

IMAGE_DLLCHAR_HIGH_ENTROPY_VA = 0x0020
IMAGE_DLLCHAR_DYNAMIC_BASE = 0x0040
IMAGE_DLLCHAR_NX_COMPAT = 0x0100

IMAGE_SCN_CNT_CODE = 0x00000020
IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_SCN_MEM_WRITE = 0x80000000

DIR_IMPORT = 1
DIR_EXCEPTION = 3
DIR_BASERELOC = 5
DIR_TLS = 9
DIR_DELAY_IMPORT = 13
DIR_COM_DESCRIPTOR = 14

IMAGE_REL_BASED_ABSOLUTE = 0
IMAGE_REL_BASED_DIR64 = 10

# Strict NT 6.0-6.3 (Vista/Win7/Win8.1 x64) user-mode import allowlist.
ALLOWED_IMPORTS: dict[str, set[str]] = {
    "KERNEL32.DLL": {
        "AttachConsole",
        "CloseHandle",
        "CreateFileA",
        "CreateMutexA",
        "DeviceIoControl",
        "ExitProcess",
        "FreeConsole",
        "GetCommandLineA",
        "GetFileType",
        "GetLastError",
        "GetModuleHandleA",
        "GetProcessHeap",
        "GetStdHandle",
        "GetTickCount",
        "HeapAlloc",
        "HeapFree",
        "SetErrorMode",
        "Sleep",
        "WriteFile",
        "lstrcmpA",
        "lstrcpynA",
        "lstrlenA",
    },
    "GDI32.DLL": {
        "CreateBitmap",
        "CreateDIBSection",
        "CreateSolidBrush",
        "DeleteObject",
        "ExtTextOutA",
        "GetStockObject",
        "GetTextMetricsA",
        "SelectObject",
        "SetBkColor",
        "SetTextColor",
    },
    "USER32.DLL": {
        "AppendMenuA",
        "CreateIcon",
        "CreateIconIndirect",
        "CreatePopupMenu",
        "CreateWindowExA",
        "DefWindowProcA",
        "DestroyIcon",
        "DestroyMenu",
        "DestroyWindow",
        "DispatchMessageA",
        "DrawFocusRect",
        "EnableWindow",
        "FillRect",
        "FindWindowA",
        "FindWindowExA",
        "FrameRect",
        "GetClientRect",
        "GetCursorPos",
        "GetDC",
        "GetFocus",
        "GetMessageA",
        "GetSysColor",
        "GetSysColorBrush",
        "GetSystemMetrics",
        "GetWindowRect",
        "GetWindowTextA",
        "GetWindowTextLengthA",
        "InvalidateRect",
        "IsChild",
        "IsDialogMessageA",
        "IsIconic",
        "IsWindow",
        "IsWindowEnabled",
        "IsWindowVisible",
        "KillTimer",
        "LoadCursorA",
        "LoadIconA",
        "MessageBoxA",
        "MoveWindow",
        "PeekMessageA",
        "PostMessageA",
        "PostQuitMessage",
        "RegisterClassA",
        "RegisterWindowMessageA",
        "ReleaseDC",
        "SendMessageA",
        "SendMessageTimeoutA",
        "SetFocus",
        "SetForegroundWindow",
        "SetTimer",
        "SetWindowTextA",
        "ShowWindow",
        "SystemParametersInfoA",
        "TrackPopupMenu",
        "TranslateMessage",
        "UpdateWindow",
        "wsprintfA",
    },
    "SHELL32.DLL": {
        "Shell_NotifyIconA",
    },
    "IPHLPAPI.DLL": {
        "GetAdaptersInfo",
        "GetIfEntry",
        "GetPerAdapterInfo",
    },
}

FORBIDDEN_RING3_INSN_RE = re.compile(
    r"^(in|out|insb|insw|insl|insd|outsb|outsw|outsl|outsd|"
    r"cli|sti|hlt|lgdt|lidt|lldt|ltr|wrmsr|rdmsr|invlpg|wbinvd)\b",
    re.IGNORECASE,
)


def require(cond: bool, msg: str) -> None:
    if not cond:
        raise SystemExit(f"G7WIFI VERIFY FAILED: {msg}")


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
            shift = 8 if (pos & 1) else 0
            total -= padded[pos] << shift
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return (total + n) & 0xFFFFFFFF


def rva_to_off(rva: int, sections: list[dict], size_of_headers: int, file_len: int) -> int | None:
    if rva < size_of_headers and rva < file_len:
        return rva
    for sec in sections:
        span = max(sec["vsize"], sec["rsize"])
        if sec["vaddr"] <= rva < sec["vaddr"] + span:
            delta = rva - sec["vaddr"]
            if delta < sec["rsize"] and sec["roff"] + delta < file_len:
                return sec["roff"] + delta
            return None
    return None


def read_cstr(data: bytes, off: int) -> str:
    end = data.find(b"\x00", off, min(len(data), off + 512))
    require(end != -1, f"Unterminated string at offset 0x{off:x}")
    return data[off:end].decode("ascii")


def audit_pe(path: Path) -> dict:
    data = path.read_bytes()
    sha256 = hashlib.sha256(data).hexdigest()

    require(len(data) >= 0x40 and data[:2] == b"MZ", "Missing MZ header")
    lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    require(lfanew + 24 <= len(data) and data[lfanew : lfanew + 4] == b"PE\x00\x00", "Missing PE signature")

    machine, num_sec, timestamp, _, _, opt_sz, chars = struct.unpack_from("<HHIIIHH", data, lfanew + 4)
    require(machine == IMAGE_FILE_MACHINE_AMD64, f"Expected AMD64 (0x8664), got 0x{machine:04x}")
    require(timestamp == 0, f"Expected zero PE timestamp for determinism, got {timestamp}")

    opt_off = lfanew + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    require(magic == PE32_PLUS_MAGIC, f"Expected PE32+ (0x020B), got 0x{magic:04x}")

    entry_rva = struct.unpack_from("<I", data, opt_off + 16)[0]
    image_base = struct.unpack_from("<Q", data, opt_off + 24)[0]
    sec_align, file_align = struct.unpack_from("<II", data, opt_off + 32)
    os_maj, os_min, _, _, sub_maj, sub_min = struct.unpack_from("<HHHHHH", data, opt_off + 40)
    size_of_image, size_of_headers, stored_csum, subsys, dll_chars = struct.unpack_from("<IIIHH", data, opt_off + 56)
    num_rva = struct.unpack_from("<I", data, opt_off + 108)[0]
    dd_off = opt_off + 112

    require(subsys == IMAGE_SUBSYSTEM_WINDOWS_GUI, f"Expected WINDOWS_GUI (2), got {subsys}")
    require((os_maj, os_min) == (6, 0), f"Expected OS version 6.0, got {os_maj}.{os_min}")
    require((sub_maj, sub_min) == (6, 0), f"Expected Subsystem version 6.0, got {sub_maj}.{sub_min}")
    require((dll_chars & IMAGE_DLLCHAR_DYNAMIC_BASE) != 0, "Missing DYNAMIC_BASE")
    require((dll_chars & IMAGE_DLLCHAR_NX_COMPAT) != 0, "Missing NX_COMPAT")
    require((dll_chars & IMAGE_DLLCHAR_HIGH_ENTROPY_VA) == 0, "HIGH_ENTROPY_VA should be disabled for NT 6.0/6.1")

    computed_csum = compute_pe_checksum(data, opt_off + 64)
    require(stored_csum != 0 and stored_csum == computed_csum,
            f"PE CheckSum mismatch: stored=0x{stored_csum:08x}, computed=0x{computed_csum:08x}")

    dirs: list[tuple[int, int]] = []
    for i in range(min(num_rva, 16)):
        dirs.append(struct.unpack_from("<II", data, dd_off + i * 8))

    require(dirs[DIR_TLS][0] == 0 and dirs[DIR_TLS][1] == 0, "Unexpected TLS directory")
    require(dirs[DIR_DELAY_IMPORT][0] == 0 and dirs[DIR_DELAY_IMPORT][1] == 0, "Unexpected delay-import directory")
    require(dirs[DIR_COM_DESCRIPTOR][0] == 0 and dirs[DIR_COM_DESCRIPTOR][1] == 0, "Unexpected CLR header")

    sec_off = opt_off + opt_sz
    sections: list[dict] = []
    entry_exec = False
    for i in range(num_sec):
        off = sec_off + i * 40
        raw_name = data[off : off + 8]
        name = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="replace")
        vsize, vaddr, rsize, roff, _, _, _, _, schars = struct.unpack_from("<IIIIIIHHI", data, off + 8)
        require(not ((schars & IMAGE_SCN_MEM_WRITE) and (schars & IMAGE_SCN_MEM_EXECUTE)),
                f"Writable+executable section forbidden: {name}")
        span = max(vsize, rsize)
        if vaddr <= entry_rva < vaddr + span and (schars & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE)):
            entry_exec = True
        sections.append({"name": name, "vsize": vsize, "vaddr": vaddr, "rsize": rsize, "roff": roff, "chars": schars})
    require(entry_exec, "Entry point not in executable code section")

    # Verify imports against strict NT 6.0-6.3 x64 allowlist
    imp_rva, imp_sz = dirs[DIR_IMPORT]
    require(imp_rva != 0 and imp_sz >= 20, "Missing import directory")
    imp_off = rva_to_off(imp_rva, sections, size_of_headers, len(data))
    require(imp_off is not None, "Cannot map import directory")

    actual_imports: dict[str, set[str]] = {}
    cur = imp_off
    while cur + 20 <= len(data):
        ilt_rva, _, _, name_rva, iat_rva = struct.unpack_from("<IIIII", data, cur)
        cur += 20
        if ilt_rva == 0 and name_rva == 0 and iat_rva == 0:
            break
        name_off = rva_to_off(name_rva, sections, size_of_headers, len(data))
        require(name_off is not None, "Cannot map imported DLL name")
        dll = read_cstr(data, name_off).upper()
        if "." not in dll:
            dll += ".DLL"
        thunk_rva = ilt_rva if ilt_rva != 0 else iat_rva
        thunk_off = rva_to_off(thunk_rva, sections, size_of_headers, len(data))
        require(thunk_off is not None, f"Cannot map thunk table for {dll}")
        while thunk_off + 8 <= len(data):
            val = struct.unpack_from("<Q", data, thunk_off)[0]
            thunk_off += 8
            if val == 0:
                break
            require((val & (1 << 63)) == 0, f"Unexpected ordinal import from {dll}")
            hint_off = rva_to_off(val & 0x7FFFFFFF, sections, size_of_headers, len(data))
            require(hint_off is not None, f"Cannot map hint/name for {dll}")
            sym = read_cstr(data, hint_off + 2)
            actual_imports.setdefault(dll, set()).add(sym)

    extra_dlls = set(actual_imports.keys()) - set(ALLOWED_IMPORTS.keys())
    require(not extra_dlls, f"Unexpected imported DLL(s): {sorted(extra_dlls)}")
    for dll, syms in actual_imports.items():
        disallowed = syms - ALLOWED_IMPORTS[dll]
        require(not disallowed, f"Unapproved import(s) from {dll}: {sorted(disallowed)}")

    # Verify .reloc (DIR64 entries present for DYNAMIC_BASE)
    rel_rva, rel_sz = dirs[DIR_BASERELOC]
    require(rel_rva != 0 and rel_sz >= 8, "Missing .reloc directory required by DYNAMIC_BASE")
    rel_off = rva_to_off(rel_rva, sections, size_of_headers, len(data))
    require(rel_off is not None and rel_off + rel_sz <= len(data), "Cannot map .reloc directory")
    dir64_count = 0
    pos = rel_off
    rel_end = rel_off + rel_sz
    while pos + 8 <= rel_end:
        page_rva, blk_sz = struct.unpack_from("<II", data, pos)
        if blk_sz == 0 and page_rva == 0:
            break
        require(blk_sz >= 8 and pos + blk_sz <= rel_end and (blk_sz % 2) == 0, "Malformed .reloc block")
        for epos in range(pos + 8, pos + blk_sz, 2):
            entry = struct.unpack_from("<H", data, epos)[0]
            rtype = entry >> 12
            if rtype == IMAGE_REL_BASED_DIR64:
                dir64_count += 1
            else:
                require(rtype == IMAGE_REL_BASED_ABSOLUTE, f"Unexpected x64 reloc type {rtype}")
        pos += blk_sz
    require(dir64_count > 0, "Expected at least one DIR64 base relocation entry")

    # Verify AMD64 .pdata / UNWIND_INFO v1
    exc_rva, exc_sz = dirs[DIR_EXCEPTION]
    require(exc_rva != 0 and exc_sz >= 12 and (exc_sz % 12) == 0, "Missing or malformed .pdata Exception Directory")
    exc_off = rva_to_off(exc_rva, sections, size_of_headers, len(data))
    require(exc_off is not None and exc_off + exc_sz <= len(data), "Cannot map .pdata directory")
    pdata_entries = exc_sz // 12
    unwind_versions: set[int] = set()
    for i in range(pdata_entries):
        begin_rva, end_rva, uw_rva = struct.unpack_from("<III", data, exc_off + i * 12)
        require(begin_rva < end_rva, f"Invalid RUNTIME_FUNCTION range at entry {i}")
        uw_off = rva_to_off(uw_rva, sections, size_of_headers, len(data))
        require(uw_off is not None and uw_off + 4 <= len(data), f"Cannot map UNWIND_INFO at entry {i}")
        ver_flags = data[uw_off]
        unwind_versions.add(ver_flags & 0x7)
    require(unwind_versions == {1}, f"Expected UNWIND_INFO version [1], got {sorted(unwind_versions)}")

    # Binary device path & zero-GlassXP string audit
    require(b"\\\\.\\Glass7\x00" in data, "Binary missing \\\\.\\Glass7 device path")
    require(b"glassxp" not in data.lower(), "Binary must not contain GlassXP references")

    return {
        "file": path.name,
        "size_bytes": len(data),
        "sha256": sha256,
        "format": "PE32+",
        "machine": f"0x{machine:04x}",
        "os_version": f"{os_maj}.{os_min}",
        "subsystem": f"WINDOWS_GUI:{sub_maj}.{sub_min}",
        "image_base": f"0x{image_base:016x}",
        "section_alignment": f"0x{sec_align:x}",
        "file_alignment": f"0x{file_align:x}",
        "size_of_image": f"0x{size_of_image:x}",
        "dll_characteristics": f"0x{dll_chars:04x}",
        "timestamp": timestamp,
        "checksum": f"0x{stored_csum:08x}",
        "checksum_valid": True,
        "reloc_dir64_count": dir64_count,
        "pdata_entries": pdata_entries,
        "unwind_versions": sorted(unwind_versions),
        "imports": {dll: sorted(syms) for dll, syms in sorted(actual_imports.items())},
        "device_path_glass7": True,
        "zero_glassxp_strings": True,
    }


def audit_disasm(objdump: str, exe_path: Path) -> dict:
    dis = subprocess.check_output([objdump, "-d", str(exe_path)], text=True)
    bad: list[str] = []
    insn_count = 0
    for line in dis.splitlines():
        parts = line.split("\t")
        if len(parts) < 3:
            continue
        insn = parts[2].strip()
        if not insn:
            continue
        insn_count += 1
        if FORBIDDEN_RING3_INSN_RE.search(insn):
            bad.append(insn)
    require(insn_count > 100, f"Unexpectedly small disassembly ({insn_count} instructions)")
    require(not bad, f"Forbidden Ring-3 port I/O or privileged instruction(s): {bad[:5]}")
    return {
        "status": "PASS",
        "instructions_scanned": insn_count,
        "forbidden_instructions": 0,
    }


def audit_source_independence(wifi_dir: Path) -> dict:
    checked = []
    for p in sorted(wifi_dir.rglob("*")):
        if not p.is_file():
            continue
        if p.suffix not in {".c", ".h", ".py"} and p.name != "Makefile":
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        if p.name == "verify_wifi_x64.py":
            checked.append(str(p.relative_to(wifi_dir)))
            continue
        require("GlassXP" not in text and "glassxp" not in text.lower(),
                f"Sibling reference found in {p.relative_to(wifi_dir)}")
        checked.append(str(p.relative_to(wifi_dir)))
    return {
        "status": "PASS",
        "files_audited": checked,
    }


def audit_deterministic_rebuild(
    wifi_dir: Path,
    cc: str,
    gxp_incdir: str,
    wifi_abi_incdir: str,
    expected_sha256: str,
) -> dict:
    with tempfile.TemporaryDirectory() as tmp:
        tmp_out = Path(tmp) / "G7WIFI.EXE"
        subprocess.run(
            [
                "make",
                "-C",
                str(wifi_dir),
                f"CC={cc}",
                f"GXP_INCDIR={gxp_incdir}",
                f"WIFI_ABI_INCDIR={wifi_abi_incdir}",
                f"OUT={tmp_out}",
                "all",
            ],
            check=True,
            stdout=subprocess.DEVNULL,
        )
        got = hashlib.sha256(tmp_out.read_bytes()).hexdigest()
        require(got == expected_sha256, f"Non-deterministic rebuild: {got} != {expected_sha256}")
    return {"status": "PASS", "sha256": expected_sha256}


def main() -> None:
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--exe", type=Path, required=True)
    cli.add_argument("--cc", default="x86_64-w64-mingw32-gcc")
    cli.add_argument("--objdump", default="x86_64-w64-mingw32-objdump")
    cli.add_argument("--gxp-incdir", default="../../include")
    cli.add_argument("--wifi-abi-incdir", default="../bridge")
    cli.add_argument("--report", type=Path)
    args = cli.parse_args()

    wifi_dir = Path(__file__).resolve().parent
    cc_ver = subprocess.check_output([args.cc, "--version"], text=True).splitlines()[0].strip()

    pe_res = audit_pe(args.exe)
    dis_res = audit_disasm(args.objdump, args.exe)
    indep_res = audit_source_independence(wifi_dir)
    det_res = audit_deterministic_rebuild(
        wifi_dir, args.cc, args.gxp_incdir, args.wifi_abi_incdir, pe_res["sha256"]
    )

    report = {
        "target_os": "Windows NT 6.0-6.3 x64 (Vista SP2 / Win7 SP1 / Win8.1 AMD64)",
        "compiler": cc_ver,
        "verification_scope": {
            "cross_build_pe32_plus": "PASS",
            "nt60_import_allowlist": "PASS",
            "zero_ring3_port_io": dis_res["status"],
            "source_independence": indep_res["status"],
            "deterministic_rebuild": det_res["status"],
            "live_guest_boot_radio_dhcp": "UNVERIFIED_BUILD_HOST_ONLY",
        },
        "artifact": pe_res,
        "disassembly": dis_res,
        "independence": indep_res,
        "determinism": det_res,
    }

    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="ascii")

    print(json.dumps(report, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
