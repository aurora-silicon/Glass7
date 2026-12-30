#!/usr/bin/env python3
"""Self-contained PE32+ AMD64 NT 6.0-6.3 verifier for Glass7 kernel bridge.

Zero third-party dependencies and zero dependency on GlassXP/Glass9x.

Validates:
1. Genuine PE32+ AMD64 NT 6.0 headers for G7.SYS (NATIVE 6.0) and G7CTL.EXE
   (WINDOWS_CUI 6.0), exact CheckSumMappedFile checksum, zero timestamp,
   non-empty DIR64 .reloc, .pdata/.xdata UNWIND_INFO v1, zero W+X sections,
   zero CLR/TLS/DelayImport/Security directories, and NT 6.0 DllCharacteristics
   (DYNAMIC_BASE | NX_COMPAT, no HIGH_ENTROPY_VA, no FORCE_INTEGRITY, no TSAWARE
   on G7.SYS).
2. Strict NT 6.0 AMD64 import allowlists (zero CRT, zero user-mode DLLs or
   HAL.DLL in G7.SYS, zero ordinal-only imports) and zero external symbols in
   wifi_kernel.o and panel_kernel.o.
3. Disassembly audit: zero FPU/MMX/SSE/AVX or chkstk in G7.SYS; zero Ring-3
   port I/O instructions (in/out/ins/outs) in G7CTL.EXE.
4. Source independence: zero build/runtime references to GlassXP/Glass9x and
   zero graphics dependencies in drivers/bridge/.
5. Deterministic clean rebuild: byte-identical SHA-256 for G7.SYS & G7CTL.EXE.
"""

from __future__ import annotations

import argparse
import array
import hashlib
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

BRIDGE_DIR = Path(__file__).resolve().parent
GLASS7_ROOT = BRIDGE_DIR.parents[1]

IMAGE_FILE_MACHINE_AMD64 = 0x8664
PE32_PLUS_MAGIC = 0x020B

IMAGE_FILE_RELOCS_STRIPPED = 0x0001
IMAGE_SUBSYSTEM_NATIVE = 1
IMAGE_SUBSYSTEM_WINDOWS_CUI = 3

IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA = 0x0020
IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE = 0x0040
IMAGE_DLLCHARACTERISTICS_FORCE_INTEGRITY = 0x0080
IMAGE_DLLCHARACTERISTICS_NX_COMPAT = 0x0100
IMAGE_DLLCHARACTERISTICS_TERMINAL_SERVER_AWARE = 0x8000

IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_SCN_MEM_READ = 0x40000000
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

ALLOWED_G7_SYS_IMPORTS = {
    "NTOSKRNL.EXE": {
        "IoCreateDevice",
        "IoCreateSymbolicLink",
        "IoDeleteDevice",
        "IoDeleteSymbolicLink",
        "IofCompleteRequest",
        "KeInitializeMutex",
        "KeReleaseMutex",
        "KeWaitForSingleObject",
        "MmMapIoSpace",
        "MmUnmapIoSpace",
        "RtlGetVersion",
        "SeCaptureSubjectContext",
        "SeReleaseSubjectContext",
        "SeTokenIsAdmin",
    },
}

ALLOWED_G7CTL_EXE_IMPORTS = {
    "ADVAPI32.DLL": {
        "CloseServiceHandle",
        "ControlService",
        "CreateServiceA",
        "DeleteService",
        "OpenSCManagerA",
        "OpenServiceA",
        "QueryServiceConfigA",
        "QueryServiceStatus",
        "StartServiceA",
    },
    "KERNEL32.DLL": {
        "CloseHandle",
        "CopyFileA",
        "CreateFileA",
        "DeleteFileA",
        "DeviceIoControl",
        "ExitProcess",
        "GetCommandLineW",
        "GetLastError",
        "GetModuleFileNameA",
        "GetModuleHandleA",
        "GetProcAddress",
        "GetStdHandle",
        "GetSystemDirectoryA",
        "GetSystemInfo",
        "GetVersionExA",
        "LocalFree",
        "ReadFile",
        "SetFileAttributesA",
        "Sleep",
        "WriteFile",
        "lstrcatA",
        "lstrcmpA",
        "lstrcmpiA",
        "lstrcmpiW",
        "lstrlenA",
    },
    "SHELL32.DLL": {"CommandLineToArgvW"},
    "USER32.DLL": {"CharNextA", "wvsprintfA"},
}

FORBIDDEN_KERNEL_SIMD_FPU_RE = re.compile(
    r"\b(xmm\d+|ymm\d+|zmm\d+|mm[0-7]|st\(\d+\)|"
    r"movap[sd]|movup[sd]|movdqa|movdqu|movs[sd]|pxor|por|pand|emms|"
    r"fld[a-z0-9]*|fst[a-z0-9]*|fadd[a-z0-9]*|fmul[a-z0-9]*|fdiv[a-z0-9]*|"
    r"___chkstk_ms|__chkstk)\b",
    re.IGNORECASE,
)

FORBIDDEN_USER_PORT_IO_RE = re.compile(
    r"^(in|out|inb|inw|inl|outb|outw|outl|insb|insw|insl|outsb|outsw|outsl)\b",
    re.IGNORECASE,
)


def require(cond: bool, msg: str) -> None:
    if not cond:
        raise SystemExit(f"GLASS7 BRIDGE VERIFY FAILED: {msg}")


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def compute_pe_checksum(data: bytes, checksum_offset: int) -> int:
    """Compute exact Windows CheckSumMappedFile / MmLoadSystemImage PE checksum."""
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


def parse_and_audit_pe32p(
    path: Path,
    role: str,
    allowlist: dict[str, set[str]],
    objdump64: str,
) -> dict:
    require(path.is_file(), f"missing build artifact: {path}")
    data = path.read_bytes()
    require(len(data) >= 0x100 and data[:2] == b"MZ", f"{path.name}: invalid DOS header")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    require(pe_off + 24 + 240 <= len(data), f"{path.name}: truncated PE header")
    require(data[pe_off : pe_off + 4] == b"PE\x00\x00", f"{path.name}: missing PE signature")

    (
        machine,
        num_sections,
        timestamp,
        _sym_ptr,
        _num_syms,
        opt_size,
        characteristics,
    ) = struct.unpack_from("<HHIIIHH", data, pe_off + 4)

    require(machine == IMAGE_FILE_MACHINE_AMD64, f"{path.name}: machine 0x{machine:04x} != AMD64")
    require(timestamp == 0, f"{path.name}: non-zero timestamp {timestamp}")
    require(
        (characteristics & IMAGE_FILE_RELOCS_STRIPPED) == 0,
        f"{path.name}: IMAGE_FILE_RELOCS_STRIPPED set",
    )

    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    require(magic == PE32_PLUS_MAGIC, f"{path.name}: magic 0x{magic:04x} != PE32+ (0x020b)")

    entry_rva = struct.unpack_from("<I", data, opt_off + 16)[0]
    image_base = struct.unpack_from("<Q", data, opt_off + 24)[0]
    sec_align, file_align = struct.unpack_from("<II", data, opt_off + 32)
    os_maj, os_min = struct.unpack_from("<HH", data, opt_off + 40)
    sub_maj, sub_min = struct.unpack_from("<HH", data, opt_off + 48)
    size_of_image, size_of_headers, stored_checksum = struct.unpack_from("<III", data, opt_off + 56)
    subsystem, dll_chars = struct.unpack_from("<HH", data, opt_off + 68)
    num_dirs = struct.unpack_from("<I", data, opt_off + 108)[0]

    require(sec_align == 0x1000, f"{path.name}: SectionAlignment 0x{sec_align:x} != 0x1000")
    require(file_align == 0x200, f"{path.name}: FileAlignment 0x{file_align:x} != 0x200")
    require((os_maj, os_min) == (6, 0), f"{path.name}: OS version {os_maj}.{os_min} != 6.0")
    require((sub_maj, sub_min) == (6, 0), f"{path.name}: Subsystem version {sub_maj}.{sub_min} != 6.0")

    computed_checksum = compute_pe_checksum(data, opt_off + 64)
    require(stored_checksum != 0, f"{path.name}: CheckSum is zero")
    require(
        stored_checksum == computed_checksum,
        f"{path.name}: CheckSum mismatch stored=0x{stored_checksum:08x} computed=0x{computed_checksum:08x}",
    )

    if role == "sys":
        require(subsystem == IMAGE_SUBSYSTEM_NATIVE, f"{path.name}: Subsystem {subsystem} != NATIVE")
        expected_dll = IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE | IMAGE_DLLCHARACTERISTICS_NX_COMPAT
        require(
            dll_chars == expected_dll,
            f"{path.name}: DllCharacteristics 0x{dll_chars:04x} != 0x{expected_dll:04x}",
        )
    else:
        require(subsystem == IMAGE_SUBSYSTEM_WINDOWS_CUI, f"{path.name}: Subsystem {subsystem} != CUI")
        require(
            (dll_chars & IMAGE_DLLCHARACTERISTICS_NX_COMPAT) != 0,
            f"{path.name}: NX_COMPAT missing",
        )
        require(
            (dll_chars & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE) != 0,
            f"{path.name}: DYNAMIC_BASE missing",
        )
        require(
            (dll_chars & IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA) == 0,
            f"{path.name}: HIGH_ENTROPY_VA must be clear for Vista/7 NT 6.0 compatibility",
        )
        require(
            (dll_chars & IMAGE_DLLCHARACTERISTICS_FORCE_INTEGRITY) == 0,
            f"{path.name}: FORCE_INTEGRITY must remain clear",
        )

    require(num_dirs >= 16, f"{path.name}: NumberOfRvaAndSizes {num_dirs} < 16")
    dirs: list[tuple[int, int]] = []
    for i in range(16):
        rva, sz = struct.unpack_from("<II", data, opt_off + 112 + i * 8)
        dirs.append((rva, sz))

    for idx, label in [
        (DIR_SECURITY, "Security"),
        (DIR_TLS, "TLS"),
        (DIR_DELAY_IMPORT, "DelayImport"),
        (DIR_CLR, "CLR"),
    ]:
        require(dirs[idx][0] == 0 and dirs[idx][1] == 0, f"{path.name}: unexpected {label} directory")

    # Parse sections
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
            f"{path.name}: section {name} is both WRITABLE and EXECUTABLE",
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
            require(
                (ch & IMAGE_SCN_MEM_EXECUTE) != 0,
                f"{path.name}: entry point RVA 0x{entry_rva:x} in non-exec section {name}",
            )
    require(entry_sec is not None, f"{path.name}: entry point RVA 0x{entry_rva:x} outside all sections")

    # Parse & validate .reloc
    reloc_rva, reloc_sz = dirs[DIR_BASERELOC]
    require(reloc_rva != 0 and reloc_sz >= 8, f"{path.name}: missing or empty .reloc directory")
    reloc_off = rva_to_off(sections, reloc_rva)
    require(reloc_off is not None, f"{path.name}: .reloc RVA not mapped")
    reloc_counts: dict[str, int] = {}
    pos = 0
    while pos + 8 <= reloc_sz:
        page_rva, block_sz = struct.unpack_from("<II", data, reloc_off + pos)
        if block_sz == 0:
            break
        require(block_sz >= 8 and (block_sz & 1) == 0 and pos + block_sz <= reloc_sz,
                f"{path.name}: malformed .reloc block at +0x{pos:x}")
        count = (block_sz - 8) // 2
        for j in range(count):
            entry = struct.unpack_from("<H", data, reloc_off + pos + 8 + j * 2)[0]
            rtype = entry >> 12
            if rtype == IMAGE_REL_BASED_ABSOLUTE:
                reloc_counts["ABSOLUTE"] = reloc_counts.get("ABSOLUTE", 0) + 1
            elif rtype == IMAGE_REL_BASED_DIR64:
                reloc_counts["DIR64"] = reloc_counts.get("DIR64", 0) + 1
                target_rva = page_rva + (entry & 0x0FFF)
                require(rva_to_off(sections, target_rva) is not None,
                        f"{path.name}: DIR64 reloc target 0x{target_rva:x} unmapped")
            else:
                require(False, f"{path.name}: unexpected reloc type {rtype}")
        pos += block_sz
    require(reloc_counts.get("DIR64", 0) >= 1, f"{path.name}: expected >= 1 DIR64 base relocation")

    # Parse & validate .pdata / .xdata UNWIND_INFO v1
    exc_rva, exc_sz = dirs[DIR_EXCEPTION]
    require(exc_rva != 0 and exc_sz >= 12 and (exc_sz % 12) == 0,
            f"{path.name}: missing or misaligned .pdata exception directory")
    exc_off = rva_to_off(sections, exc_rva)
    require(exc_off is not None, f"{path.name}: .pdata RVA not mapped")
    pdata_entries = exc_sz // 12
    unwind_versions: set[int] = set()
    for i in range(pdata_entries):
        begin_rva, end_rva, unwind_rva = struct.unpack_from("<III", data, exc_off + i * 12)
        require(begin_rva < end_rva, f"{path.name}: invalid RUNTIME_FUNCTION[{i}] range")
        uoff = rva_to_off(sections, unwind_rva)
        require(uoff is not None, f"{path.name}: UNWIND_INFO[{i}] RVA 0x{unwind_rva:x} unmapped")
        ver_flags = data[uoff]
        ver = ver_flags & 0x07
        unwind_versions.add(ver)
    require(unwind_versions == {1}, f"{path.name}: expected UNWIND_INFO version 1 only, got {sorted(unwind_versions)}")

    # Parse & strictly check PE32+ import table
    imp_rva, imp_sz = dirs[DIR_IMPORT]
    require(imp_rva != 0 and imp_sz >= 20, f"{path.name}: missing import directory")
    imp_off = rva_to_off(sections, imp_rva)
    require(imp_off is not None, f"{path.name}: import directory RVA unmapped")
    actual_imports: dict[str, set[str]] = {}
    idx = 0
    while True:
        orig_first, _ts, _fwd, name_rva, first_thunk = struct.unpack_from(
            "<IIIII", data, imp_off + idx * 20
        )
        if orig_first == 0 and name_rva == 0 and first_thunk == 0:
            break
        mod_off = rva_to_off(sections, name_rva)
        require(mod_off is not None, f"{path.name}: import module name RVA unmapped")
        mod_name = read_cstr(data, mod_off).upper()
        if "." not in mod_name:
            mod_name += ".DLL"
        thunk_rva = orig_first if orig_first != 0 else first_thunk
        thunk_off = rva_to_off(sections, thunk_rva)
        require(thunk_off is not None, f"{path.name}: import thunk RVA unmapped for {mod_name}")
        tpos = 0
        while True:
            val = struct.unpack_from("<Q", data, thunk_off + tpos)[0]
            if val == 0:
                break
            require((val & (1 << 63)) == 0, f"{path.name}: forbidden ordinal import from {mod_name}")
            ibn_off = rva_to_off(sections, val & 0x7FFFFFFF)
            require(ibn_off is not None, f"{path.name}: import-by-name RVA unmapped")
            sym_name = read_cstr(data, ibn_off + 2)
            actual_imports.setdefault(mod_name, set()).add(sym_name)
            tpos += 8
        idx += 1

    extra_mods = set(actual_imports.keys()) - set(allowlist.keys())
    require(not extra_mods, f"{path.name}: unapproved imported module(s): {sorted(extra_mods)}")
    for mod, syms in actual_imports.items():
        disallowed = syms - allowlist[mod]
        require(not disallowed, f"{path.name}: unapproved import(s) from {mod}: {sorted(disallowed)}")

    # Disassembly audit
    dis = subprocess.check_output([objdump64, "-d", str(path)], text=True)
    bad_insns: list[str] = []
    for line in dis.splitlines():
        parts = line.split("\t")
        if len(parts) < 3:
            continue
        insn = parts[2].strip()
        if role == "sys":
            if FORBIDDEN_KERNEL_SIMD_FPU_RE.search(insn):
                bad_insns.append(insn)
        else:
            if FORBIDDEN_USER_PORT_IO_RE.match(insn):
                bad_insns.append(insn)
    if role == "sys":
        require(not bad_insns, f"{path.name}: forbidden FPU/MMX/SSE/AVX/chkstk insn(s): {bad_insns[:5]}")
    else:
        require(not bad_insns, f"{path.name}: forbidden Ring-3 port I/O insn(s): {bad_insns[:5]}")

    return {
        "file": path.name,
        "size_bytes": len(data),
        "sha256": sha256_file(path),
        "format": "PE32+",
        "machine": f"0x{machine:04x}",
        "os_version": f"{os_maj}.{os_min}",
        "subsystem": f"{'NATIVE' if role == 'sys' else 'WINDOWS_CUI'}:{sub_maj}.{sub_min}",
        "dll_characteristics": f"0x{dll_chars:04x}",
        "image_base": f"0x{image_base:016x}",
        "size_of_image": f"0x{size_of_image:x}",
        "size_of_headers": f"0x{size_of_headers:x}",
        "checksum": f"0x{stored_checksum:08x}",
        "checksum_valid": True,
        "timestamp": timestamp,
        "entry_section": entry_sec,
        "sections": [s["name"] for s in sections],
        "zero_wx_sections": True,
        "reloc_types": reloc_counts,
        "pdata_entries": pdata_entries,
        "unwind_versions": sorted(unwind_versions),
        "imports": {k: sorted(v) for k, v in sorted(actual_imports.items())},
        "disasm_audit": "PASS_ZERO_FPU_SSE_CHKSTK" if role == "sys" else "PASS_ZERO_RING3_PORT_IO",
    }


def check_helper_objects(nm64: str, obj_dir: Path) -> dict:
    results = {}
    for obj_name, expected_exports in [
        ("wifi_kernel.o", {"GxpWifi", "GxpWifiClose"}),
        ("panel_kernel.o", {"GxpPanelStatus", "GxpPanelStep", "GxpPanelClose"}),
    ]:
        obj_path = obj_dir / obj_name
        require(obj_path.is_file(), f"missing intermediate object: {obj_path}")
        undef = subprocess.check_output([nm64, "-u", str(obj_path)], text=True).strip()
        require(undef == "", f"{obj_name}: unexpected undefined symbols:\n{undef}")
        defined = set()
        for line in subprocess.check_output([nm64, "-g", "--defined-only", str(obj_path)], text=True).splitlines():
            parts = line.split()
            if len(parts) >= 3:
                defined.add(parts[2])
        missing = expected_exports - defined
        require(not missing, f"{obj_name}: missing expected exports: {sorted(missing)}")
        results[obj_name] = {"defined_exports": sorted(defined), "undefined_symbols": []}
    return results


def check_independence() -> dict:
    """Ensure owned Glass7 sources have zero build/runtime deps on GlassXP/9x or graphics."""
    checked_files = sorted(
        list((GLASS7_ROOT / "include").glob("*.h"))
        + [
            BRIDGE_DIR / "bridge.c",
            BRIDGE_DIR / "ctl.c",
            BRIDGE_DIR / "wifi_abi.h",
            BRIDGE_DIR / "wifi_kernel.h",
            BRIDGE_DIR / "wifi_kernel.c",
            BRIDGE_DIR / "panel_abi.h",
            BRIDGE_DIR / "panel_kernel.h",
            BRIDGE_DIR / "panel_kernel.c",
            BRIDGE_DIR / "Makefile",
        ]
    )
    forbidden_patterns = [
        (re.compile(r"\.\./\.\./\.\./Glass(XP|9x)", re.IGNORECASE), "cross-repo path"),
        (re.compile(r"gpu_kernel|gxp_gpu_abi|GxpGpu"), "graphics dependency"),
        (re.compile(r"\\\\\.\\\\GlassXP"), "GlassXP device path"),
        (re.compile(r"\\Device\\GlassXP|\\DosDevices\\GlassXP"), "GlassXP NT path"),
    ]
    for fpath in checked_files:
        text = fpath.read_text(encoding="utf-8")
        for pat, desc in forbidden_patterns:
            require(not pat.search(text), f"{fpath.name}: forbidden {desc} ({pat.pattern})")
    return {"status": "PASS", "checked_files": [p.name for p in checked_files]}


def check_peer_abi_headers(cc64: str) -> dict:
    """Compile peer-exposed ABI headers cleanly on AMD64 (and i686 WOW64 if installed)."""
    probe_src = (
        "#define _WIN32_WINNT 0x0600\n"
        "#define WINVER 0x0600\n"
        "#define WIN32_LEAN_AND_MEAN\n"
        "#include <windows.h>\n"
        '#include "include/gxp.h"\n'
        '#include "include/gxp_boards.h"\n'
        '#include "include/gxp_os.h"\n'
        '#include "drivers/bridge/wifi_abi.h"\n'
        '#include "drivers/bridge/panel_abi.h"\n'
        "int abi_ok(void) {\n"
        "  GXP_OS_INFO os; gxp_os_query(&os);\n"
        "  return (int)(sizeof(GXP_INFO) + sizeof(GXP_WIFI_REQ) + sizeof(GXP_WIFI_POLL_REPLY) +\n"
        "               sizeof(GXP_PANEL_STEP_REQ) + sizeof(GXP_PANEL_STATUS) +\n"
        "               (size_t)GxpBridgeBoard(0x6031u, 0x46u) + (size_t)gxp_os_is_supported_nt6(&os));\n"
        "}\n"
    )
    checked = []
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "abi_probe.c"
        src.write_text(probe_src, encoding="ascii")
        compilers = [("amd64", cc64)]
        cc32 = shutil.which("i686-w64-mingw32-gcc")
        if cc32:
            compilers.append(("x86_wow64", cc32))
        for label, compiler in compilers:
            obj = Path(tmp) / f"abi_{label}.o"
            subprocess.run(
                [
                    compiler,
                    "-std=c99",
                    "-Os",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-Wpedantic",
                    "-Wconversion",
                    "-Wshadow",
                    f"-I{GLASS7_ROOT}",
                    "-c",
                    str(src),
                    "-o",
                    str(obj),
                ],
                check=True,
            )
            checked.append(label)
    return {"status": "PASS", "targets": checked}


def check_deterministic_rebuild(expected_hashes: dict[str, str], cc64: str) -> dict:
    with tempfile.TemporaryDirectory() as tmp:
        tmp_out = Path(tmp) / "x64"
        subprocess.run(
            ["make", "-C", str(BRIDGE_DIR), f"CC64={cc64}", f"OUT={tmp_out}", "all"],
            check=True,
            stdout=subprocess.DEVNULL,
        )
        for name, exp in expected_hashes.items():
            got = sha256_file(tmp_out / name)
            require(got == exp, f"non-deterministic rebuild for {name}: {got} != {exp}")
    return {"status": "PASS", "verified_files": sorted(expected_hashes.keys())}


def main() -> None:
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--out-dir", type=Path, required=True)
    cli.add_argument("--obj-dir", type=Path, required=True)
    cli.add_argument("--cc64", default="x86_64-w64-mingw32-gcc")
    cli.add_argument("--objdump64", default="x86_64-w64-mingw32-objdump")
    cli.add_argument("--nm64", default="x86_64-w64-mingw32-nm")
    cli.add_argument("--report", type=Path)
    args = cli.parse_args()

    cc64_ver = subprocess.check_output([args.cc64, "--version"], text=True).splitlines()[0].strip()

    artifacts = {
        "G7.SYS": parse_and_audit_pe32p(
            args.out_dir / "G7.SYS", "sys", ALLOWED_G7_SYS_IMPORTS, args.objdump64
        ),
        "G7CTL.EXE": parse_and_audit_pe32p(
            args.out_dir / "G7CTL.EXE", "exe", ALLOWED_G7CTL_EXE_IMPORTS, args.objdump64
        ),
    }
    helpers = check_helper_objects(args.nm64, args.obj_dir)
    independence = check_independence()
    peer_abi = check_peer_abi_headers(args.cc64)
    determinism = check_deterministic_rebuild(
        {k: v["sha256"] for k, v in artifacts.items()}, args.cc64
    )

    report = {
        "project": "Glass7",
        "component": "drivers/bridge",
        "target_os": "Windows Vista / 7 / 8.1 x64 Workstation (NT 6.0-6.3 AMD64)",
        "target_hardware": "J516c (chip=0x6031, board=0x46) AuroraCsm GXP1/G9SM/G9TP/G9WB/DXP1",
        "device_path": "\\\\.\\Glass7",
        "service_name": "G7",
        "compiler_cc64": cc64_ver,
        "verification_scope": {
            "pe32_plus_nt60_headers": "PASS",
            "nt60_import_allowlists": "PASS",
            "helper_zero_external_imports": "PASS",
            "disasm_zero_fpu_sse_ring0": "PASS",
            "disasm_zero_port_io_ring3": "PASS",
            "peer_abi_headers_strict_c99": peer_abi["status"],
            "zero_glassxp_graphics_deps": independence["status"],
            "deterministic_rebuild": determinism["status"],
            "code_signing": "UNVERIFIED_HANDLED_BY_PARENT",
            "live_guest_load_and_j516c_hw": "UNVERIFIED_BUILD_HOST_ONLY",
        },
        "artifacts": artifacts,
        "helper_objects": helpers,
        "peer_abi": peer_abi,
        "independence": independence,
        "determinism": determinism,
    }

    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="ascii")

    print(json.dumps(report, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
