#!/usr/bin/env python3
"""Self-contained PE32+ AMD64 NT 6.0/6.1 verifier for Glass7 G7DISP.DLL.

Zero third-party dependencies.

Validates:
1. Genuine PE32+ AMD64 NT 6.0 kernel session DLL headers for G7DISP.DLL:
   - Machine AMD64 (0x8664), Magic PE32+ (0x020B), IMAGE_FILE_DLL set,
     IMAGE_FILE_RELOCS_STRIPPED clear, zero timestamp.
   - Subsystem NATIVE (1), OS/Subsystem version 6.0, Alignment 0x1000/0x200.
   - Exact CheckSumMappedFile checksum (mandatory for MmLoadSystemImage).
   - DllCharacteristics == DYNAMIC_BASE | NX_COMPAT (no HIGH_ENTROPY_VA,
     no FORCE_INTEGRITY, no TERMINAL_SERVER_AWARE).
   - Zero W+X sections, zero Security/TLS/DelayImport/CLR directories.
   - Non-empty DIR64 .reloc and valid .pdata/.xdata UNWIND_INFO v1.
   - Export Directory exports exactly DrvEnableDriver at AddressOfEntryPoint.
2. Strict WIN32K.SYS-only import allowlist (zero CRT, zero NTOSKRNL/HAL/USER32/
   KERNEL32, zero ordinal-only imports).
3. Disassembly audit: zero FPU/MMX/SSE/AVX, zero __chkstk, zero Ring-3 I/O.
4. Mechanical ABI cross-check of xddm_abi.h struct sizes, offsets, and IOCTL
   codes against the installed MinGW-w64 wingdi.h, ntddvdeo.h, and winddi.h.
5. Deterministic clean rebuild: byte-identical SHA-256 across rebuilds.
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

DLL_DIR = Path(__file__).resolve().parent

IMAGE_FILE_MACHINE_AMD64 = 0x8664
PE32_PLUS_MAGIC = 0x020B

IMAGE_FILE_RELOCS_STRIPPED = 0x0001
IMAGE_FILE_EXECUTABLE_IMAGE = 0x0002
IMAGE_FILE_LARGE_ADDRESS_AWARE = 0x0020
IMAGE_FILE_DLL = 0x2000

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

DIR_EXPORT = 0
DIR_IMPORT = 1
DIR_EXCEPTION = 3
DIR_SECURITY = 4
DIR_BASERELOC = 5
DIR_TLS = 9
DIR_DELAY_IMPORT = 13
DIR_CLR = 14

ALLOWED_IMPORTS = {
    "WIN32K.SYS": {
        "CLIPOBJ_bEnum",
        "CLIPOBJ_cEnumStart",
        "EngAllocMem",
        "EngAssociateSurface",
        "EngBitBlt",
        "EngCopyBits",
        "EngCreateBitmap",
        "EngCreatePalette",
        "EngDeletePalette",
        "EngDeleteSurface",
        "EngDeviceIoControl",
        "EngFreeMem",
    },
}

FORBIDDEN_KERNEL_INSN_RE = re.compile(
    r"\b(xmm\d+|ymm\d+|zmm\d+|mm[0-7]|st\(\d+\)|"
    r"movap[sd]|movup[sd]|movdqa|movdqu|movs[sd]|pxor|por|pand|emms|"
    r"fld[a-z0-9]*|fst[a-z0-9]*|fadd[a-z0-9]*|fmul[a-z0-9]*|fdiv[a-z0-9]*|"
    r"___chkstk_ms|__chkstk)\b",
    re.IGNORECASE,
)


def require(cond: bool, msg: str) -> None:
    if not cond:
        raise SystemExit(f"G7DISP VERIFY FAILED: {msg}")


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


def audit_pe32p_dll(path: Path, objdump64: str) -> dict:
    require(path.is_file(), f"missing build artifact: {path}")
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
    require(timestamp == 0, f"non-zero PE timestamp {timestamp}")
    require((characteristics & IMAGE_FILE_RELOCS_STRIPPED) == 0, "RELOCS_STRIPPED must be clear")
    require((characteristics & IMAGE_FILE_EXECUTABLE_IMAGE) != 0, "EXECUTABLE_IMAGE must be set")
    require((characteristics & IMAGE_FILE_DLL) != 0, "IMAGE_FILE_DLL must be set")
    require((characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) != 0, "LARGE_ADDRESS_AWARE must be set")

    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    require(magic == PE32_PLUS_MAGIC, f"magic 0x{magic:04x} != PE32+")

    entry_rva = struct.unpack_from("<I", data, opt_off + 16)[0]
    image_base = struct.unpack_from("<Q", data, opt_off + 24)[0]
    sec_align, file_align = struct.unpack_from("<II", data, opt_off + 32)
    os_maj, os_min = struct.unpack_from("<HH", data, opt_off + 40)
    sub_maj, sub_min = struct.unpack_from("<HH", data, opt_off + 48)
    size_of_image, size_of_headers, stored_checksum = struct.unpack_from("<III", data, opt_off + 56)
    subsystem, dll_chars = struct.unpack_from("<HH", data, opt_off + 68)
    num_dirs = struct.unpack_from("<I", data, opt_off + 108)[0]

    require(sec_align == 0x1000, f"SectionAlignment 0x{sec_align:x} != 0x1000")
    require(file_align == 0x200, f"FileAlignment 0x{file_align:x} != 0x200")
    require((os_maj, os_min) == (6, 0), f"OS version {os_maj}.{os_min} != 6.0")
    require((sub_maj, sub_min) == (6, 0), f"Subsystem version {sub_maj}.{sub_min} != 6.0")
    require(subsystem == IMAGE_SUBSYSTEM_NATIVE, f"Subsystem {subsystem} != NATIVE (1)")

    expected_dll_chars = IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE | IMAGE_DLLCHARACTERISTICS_NX_COMPAT
    require(
        dll_chars == expected_dll_chars,
        f"DllCharacteristics 0x{dll_chars:04x} != 0x{expected_dll_chars:04x}",
    )

    computed_checksum = compute_pe_checksum(data, opt_off + 64)
    require(stored_checksum != 0, "PE CheckSum is zero")
    require(
        stored_checksum == computed_checksum,
        f"PE CheckSum mismatch stored=0x{stored_checksum:08x} computed=0x{computed_checksum:08x}",
    )

    require(num_dirs >= 16, f"NumberOfRvaAndSizes {num_dirs} < 16")
    dirs: list[tuple[int, int]] = []
    for i in range(16):
        dirs.append(struct.unpack_from("<II", data, opt_off + 112 + i * 8))

    for idx, label in [
        (DIR_SECURITY, "Security"),
        (DIR_TLS, "TLS"),
        (DIR_DELAY_IMPORT, "DelayImport"),
        (DIR_CLR, "CLR"),
    ]:
        require(dirs[idx] == (0, 0), f"unexpected {label} directory")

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
            require((ch & IMAGE_SCN_MEM_EXECUTE) != 0, f"entry RVA in non-exec section {name}")
    require(entry_sec is not None, f"entry RVA 0x{entry_rva:x} outside all sections")

    # Export Directory: must export DrvEnableDriver at AddressOfEntryPoint
    exp_rva, exp_sz = dirs[DIR_EXPORT]
    require(exp_rva != 0 and exp_sz >= 40, "missing Export Directory")
    exp_off = rva_to_off(sections, exp_rva)
    require(exp_off is not None, "Export Directory RVA unmapped")
    (
        _exp_flags,
        exp_ts,
        _exp_maj,
        _exp_min,
        exp_name_rva,
        exp_ord_base,
        num_funcs,
        num_names,
        addr_funcs_rva,
        addr_names_rva,
        addr_ords_rva,
    ) = struct.unpack_from("<IIHHIIIIIII", data, exp_off)
    require(exp_ts == 0, f"non-zero Export Directory timestamp {exp_ts}")
    exp_dll_name = read_cstr(data, rva_to_off(sections, exp_name_rva))
    require(exp_dll_name.upper() == "G7DISP.DLL", f"export DLL name '{exp_dll_name}' != G7DISP.DLL")
    require(num_funcs == 1 and num_names == 1, f"expected 1 export, got funcs={num_funcs} names={num_names}")
    fn_rva = struct.unpack_from("<I", data, rva_to_off(sections, addr_funcs_rva))[0]
    nm_rva = struct.unpack_from("<I", data, rva_to_off(sections, addr_names_rva))[0]
    ord_idx = struct.unpack_from("<H", data, rva_to_off(sections, addr_ords_rva))[0]
    exp_sym = read_cstr(data, rva_to_off(sections, nm_rva))
    require(ord_idx == 0, f"unexpected export ordinal index {ord_idx}")
    require(exp_sym == "DrvEnableDriver", f"unexpected export '{exp_sym}'")
    require(
        fn_rva == entry_rva,
        f"DrvEnableDriver export RVA 0x{fn_rva:x} != AddressOfEntryPoint 0x{entry_rva:x}",
    )

    # Base relocations (.reloc)
    reloc_rva, reloc_sz = dirs[DIR_BASERELOC]
    require(reloc_rva != 0 and reloc_sz >= 8, "missing or empty .reloc directory")
    reloc_off = rva_to_off(sections, reloc_rva)
    require(reloc_off is not None, ".reloc RVA unmapped")
    reloc_counts: dict[str, int] = {}
    pos = 0
    while pos + 8 <= reloc_sz:
        page_rva, block_sz = struct.unpack_from("<II", data, reloc_off + pos)
        if block_sz == 0:
            break
        require(block_sz >= 8 and (block_sz & 1) == 0 and pos + block_sz <= reloc_sz, "malformed .reloc block")
        for j in range((block_sz - 8) // 2):
            entry = struct.unpack_from("<H", data, reloc_off + pos + 8 + j * 2)[0]
            rtype = entry >> 12
            if rtype == IMAGE_REL_BASED_ABSOLUTE:
                reloc_counts["ABSOLUTE"] = reloc_counts.get("ABSOLUTE", 0) + 1
            elif rtype == IMAGE_REL_BASED_DIR64:
                reloc_counts["DIR64"] = reloc_counts.get("DIR64", 0) + 1
                target_rva = page_rva + (entry & 0x0FFF)
                require(rva_to_off(sections, target_rva) is not None, f"unmapped DIR64 reloc 0x{target_rva:x}")
            else:
                require(False, f"unexpected reloc type {rtype}")
        pos += block_sz
    require(reloc_counts.get("DIR64", 0) >= 13, f"expected >= 13 DIR64 relocs for DRVFN table, got {reloc_counts}")

    # Exception directory (.pdata / .xdata UNWIND_INFO v1)
    exc_rva, exc_sz = dirs[DIR_EXCEPTION]
    require(exc_rva != 0 and exc_sz >= 12 and (exc_sz % 12) == 0, "missing or misaligned .pdata")
    exc_off = rva_to_off(sections, exc_rva)
    require(exc_off is not None, ".pdata RVA unmapped")
    pdata_entries = exc_sz // 12
    unwind_versions: set[int] = set()
    for i in range(pdata_entries):
        begin_rva, end_rva, unwind_rva = struct.unpack_from("<III", data, exc_off + i * 12)
        require(begin_rva < end_rva, f"invalid RUNTIME_FUNCTION[{i}]")
        uoff = rva_to_off(sections, unwind_rva)
        require(uoff is not None, f"UNWIND_INFO[{i}] unmapped")
        unwind_versions.add(data[uoff] & 0x07)
    require(unwind_versions == {1}, f"expected UNWIND_INFO v1 only, got {sorted(unwind_versions)}")

    # Strict import directory check (WIN32K.SYS only)
    imp_rva, imp_sz = dirs[DIR_IMPORT]
    require(imp_rva != 0 and imp_sz >= 20, "missing Import Directory")
    imp_off = rva_to_off(sections, imp_rva)
    require(imp_off is not None, "Import Directory unmapped")
    actual_imports: dict[str, set[str]] = {}
    idx = 0
    while True:
        orig_first, _ts, _fwd, name_rva, first_thunk = struct.unpack_from(
            "<IIIII", data, imp_off + idx * 20
        )
        if orig_first == 0 and name_rva == 0 and first_thunk == 0:
            break
        mod_off = rva_to_off(sections, name_rva)
        require(mod_off is not None, "import module name RVA unmapped")
        mod_name = read_cstr(data, mod_off).upper()
        thunk_rva = orig_first if orig_first != 0 else first_thunk
        thunk_off = rva_to_off(sections, thunk_rva)
        require(thunk_off is not None, f"import thunk RVA unmapped for {mod_name}")
        tpos = 0
        while True:
            val = struct.unpack_from("<Q", data, thunk_off + tpos)[0]
            if val == 0:
                break
            require((val & (1 << 63)) == 0, f"forbidden ordinal import from {mod_name}")
            ibn_off = rva_to_off(sections, val & 0x7FFFFFFF)
            require(ibn_off is not None, "import-by-name RVA unmapped")
            sym_name = read_cstr(data, ibn_off + 2)
            actual_imports.setdefault(mod_name, set()).add(sym_name)
            tpos += 8
        idx += 1

    require(set(actual_imports.keys()) == set(ALLOWED_IMPORTS.keys()), f"unexpected import modules: {sorted(actual_imports.keys())}")
    for mod, syms in actual_imports.items():
        disallowed = syms - ALLOWED_IMPORTS[mod]
        require(not disallowed, f"disallowed imports from {mod}: {sorted(disallowed)}")

    # Disassembly audit: zero SIMD/FPU/chkstk
    dis = subprocess.check_output([objdump64, "-d", str(path)], text=True)
    bad_insns: list[str] = []
    for line in dis.splitlines():
        parts = line.split("\t")
        if len(parts) < 3:
            continue
        insn = parts[2].strip()
        if FORBIDDEN_KERNEL_INSN_RE.search(insn):
            bad_insns.append(insn)
    require(not bad_insns, f"forbidden kernel SIMD/FPU/chkstk insns: {bad_insns[:5]}")

    return {
        "file": path.name,
        "size_bytes": len(data),
        "sha256": sha256_file(path),
        "image_base": f"0x{image_base:x}",
        "size_of_image": f"0x{size_of_image:x}",
        "size_of_headers": f"0x{size_of_headers:x}",
        "entry_rva": f"0x{entry_rva:x}",
        "entry_section": entry_sec,
        "checksum": f"0x{stored_checksum:08x}",
        "dll_characteristics": f"0x{dll_chars:04x}",
        "export_dll_name": exp_dll_name,
        "exports": [exp_sym],
        "reloc_counts": reloc_counts,
        "pdata_entries": pdata_entries,
        "imports": {k: sorted(v) for k, v in actual_imports.items()},
        "sections": [s["name"] for s in sections],
    }


def cross_check_mingw_abi(cc64: str) -> dict:
    """Compile a compile-time cross-check asserting xddm_abi.h matches MinGW headers."""
    with tempfile.TemporaryDirectory(prefix="g7disp-abi-") as td:
        tdp = Path(td)
        # Provide minimal forward types only so MinGW winddi.h compiles cleanly
        (tdp / "ddrawint.h").write_text(
            "typedef void *PDD_SURFACE_LOCAL;\n"
            "typedef struct _DD_DIRECTDRAW_GLOBAL DD_DIRECTDRAW_GLOBAL;\n"
            "typedef struct _DD_SURFACE_LOCAL DD_SURFACE_LOCAL;\n"
            "typedef void *PDD_DIRECTDRAW_GLOBAL;\n"
            "typedef struct _DD_CALLBACKS DD_CALLBACKS;\n"
            "typedef struct _DD_SURFACECALLBACKS DD_SURFACECALLBACKS;\n"
            "typedef struct _DD_PALETTECALLBACKS DD_PALETTECALLBACKS;\n"
            "typedef struct _DD_HALINFO DD_HALINFO;\n"
            "typedef struct _VIDEOMEMORY VIDEOMEMORY;\n",
            encoding="ascii",
        )
        (tdp / "d3dnthal.h").write_text("/* stub for layout audit */\n", encoding="ascii")
        probe_c = tdp / "abi_check.c"
        probe_c.write_text(
            r"""
#define G7DISP_ABI_TYPES_ONLY 1
#include <stddef.h>
#include <windows.h>
#include <winioctl.h>
#include <winddi.h>
#include <ntddvdeo.h>
#include "xddm_abi.h"

#define CHK_SZ(A, B) _Static_assert(sizeof(A) == sizeof(B), "size mismatch: " #A " vs " #B)
#define CHK_OFF(A, FA, B, FB) _Static_assert(offsetof(A, FA) == offsetof(B, FB), "offset mismatch: " #A "." #FA)
#define CHK_VAL(A, B) _Static_assert((uint64_t)(A) == (uint64_t)(B), "value mismatch: " #A " vs " #B)

CHK_SZ(G7_POINTL, POINTL);
CHK_SZ(G7_SIZEL, SIZEL);
CHK_SZ(G7_RECTL, RECTL);
CHK_SZ(G7_DRVFN, DRVFN);
CHK_OFF(G7_DRVFN, iFunc, DRVFN, iFunc);
CHK_OFF(G7_DRVFN, pfn, DRVFN, pfn);
CHK_SZ(G7_DRVENABLEDATA, DRVENABLEDATA);
CHK_OFF(G7_DRVENABLEDATA, iDriverVersion, DRVENABLEDATA, iDriverVersion);
CHK_OFF(G7_DRVENABLEDATA, c, DRVENABLEDATA, c);
CHK_OFF(G7_DRVENABLEDATA, pdrvfn, DRVENABLEDATA, pdrvfn);
CHK_SZ(G7_LOGFONTW, LOGFONTW);
CHK_SZ(G7_DEVMODEW, DEVMODEW);
CHK_OFF(G7_DEVMODEW, dmFields, DEVMODEW, dmFields);
CHK_OFF(G7_DEVMODEW, dmLogPixels, DEVMODEW, dmLogPixels);
CHK_OFF(G7_DEVMODEW, dmBitsPerPel, DEVMODEW, dmBitsPerPel);
CHK_OFF(G7_DEVMODEW, dmPelsWidth, DEVMODEW, dmPelsWidth);
CHK_OFF(G7_DEVMODEW, dmPelsHeight, DEVMODEW, dmPelsHeight);
CHK_OFF(G7_DEVMODEW, dmDisplayFlags, DEVMODEW, dmDisplayFlags);
CHK_OFF(G7_DEVMODEW, dmDisplayFrequency, DEVMODEW, dmDisplayFrequency);
CHK_SZ(G7_COLORINFO, COLORINFO);
CHK_SZ(G7_GDIINFO, GDIINFO);
CHK_OFF(G7_GDIINFO, ciDevice, GDIINFO, ciDevice);
CHK_OFF(G7_GDIINFO, pHTPatA, GDIINFO, pHTPatA);
CHK_OFF(G7_GDIINFO, flShadeBlend, GDIINFO, flShadeBlend);
CHK_OFF(G7_GDIINFO, ulPhysicalPixelGamma, GDIINFO, ulPhysicalPixelGamma);
CHK_SZ(G7_DEVINFO, DEVINFO);
CHK_OFF(G7_DEVINFO, cFonts, DEVINFO, cFonts);
CHK_OFF(G7_DEVINFO, hpalDefault, DEVINFO, hpalDefault);
CHK_OFF(G7_DEVINFO, flGraphicsCaps2, DEVINFO, flGraphicsCaps2);
CHK_SZ(G7_SURFOBJ, SURFOBJ);
CHK_OFF(G7_SURFOBJ, sizlBitmap, SURFOBJ, sizlBitmap);
CHK_OFF(G7_SURFOBJ, pvBits, SURFOBJ, pvBits);
CHK_OFF(G7_SURFOBJ, pvScan0, SURFOBJ, pvScan0);
CHK_OFF(G7_SURFOBJ, lDelta, SURFOBJ, lDelta);
CHK_OFF(G7_SURFOBJ, iBitmapFormat, SURFOBJ, iBitmapFormat);
CHK_OFF(G7_SURFOBJ, iType, SURFOBJ, iType);
CHK_SZ(G7_CLIPOBJ, CLIPOBJ);
CHK_OFF(G7_CLIPOBJ, iDComplexity, CLIPOBJ, iDComplexity);
CHK_SZ(G7_BRUSHOBJ, BRUSHOBJ);
CHK_OFF(G7_BRUSHOBJ, pvRbrush, BRUSHOBJ, pvRbrush);
CHK_SZ(G7_XLATEOBJ, XLATEOBJ);
CHK_OFF(G7_XLATEOBJ, pulXlate, XLATEOBJ, pulXlate);
CHK_SZ(G7_VIDEO_NUM_MODES, VIDEO_NUM_MODES);
CHK_SZ(G7_VIDEO_MODE, VIDEO_MODE);
CHK_SZ(G7_VIDEO_MEMORY, VIDEO_MEMORY);
CHK_SZ(G7_VIDEO_MEMORY_INFORMATION, VIDEO_MEMORY_INFORMATION);
CHK_OFF(G7_VIDEO_MEMORY_INFORMATION, FrameBufferBase, VIDEO_MEMORY_INFORMATION, FrameBufferBase);
CHK_SZ(G7_VIDEO_MODE_INFORMATION, VIDEO_MODE_INFORMATION);

CHK_VAL(G7_IOCTL_VIDEO_QUERY_AVAIL_MODES, IOCTL_VIDEO_QUERY_AVAIL_MODES);
CHK_VAL(G7_IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES, IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES);
CHK_VAL(G7_IOCTL_VIDEO_QUERY_CURRENT_MODE, IOCTL_VIDEO_QUERY_CURRENT_MODE);
CHK_VAL(G7_IOCTL_VIDEO_SET_CURRENT_MODE, IOCTL_VIDEO_SET_CURRENT_MODE);
CHK_VAL(G7_IOCTL_VIDEO_RESET_DEVICE, IOCTL_VIDEO_RESET_DEVICE);
CHK_VAL(G7_IOCTL_VIDEO_MAP_VIDEO_MEMORY, IOCTL_VIDEO_MAP_VIDEO_MEMORY);
CHK_VAL(G7_IOCTL_VIDEO_UNMAP_VIDEO_MEMORY, IOCTL_VIDEO_UNMAP_VIDEO_MEMORY);
CHK_VAL(G7_DDI_DRIVER_VERSION_NT5_01_SP1, DDI_DRIVER_VERSION_NT5_01_SP1);
CHK_VAL(G7_GDI_DRIVER_VERSION, GDI_DRIVER_VERSION);
CHK_VAL(G7_HOOK_BITBLT, HOOK_BITBLT);
CHK_VAL(G7_HOOK_COPYBITS, HOOK_COPYBITS);
CHK_VAL(G7_SPS_DECLINE, SPS_DECLINE);
CHK_VAL(G7_PAL_BITFIELDS, PAL_BITFIELDS);
CHK_VAL(G7_GCAPS_NO64BITMEMACCESS, GCAPS_NO64BITMEMACCESS);
CHK_VAL(G7_INDEX_DrvEnablePDEV, INDEX_DrvEnablePDEV);
CHK_VAL(G7_INDEX_DrvCompletePDEV, INDEX_DrvCompletePDEV);
CHK_VAL(G7_INDEX_DrvDisablePDEV, INDEX_DrvDisablePDEV);
CHK_VAL(G7_INDEX_DrvEnableSurface, INDEX_DrvEnableSurface);
CHK_VAL(G7_INDEX_DrvDisableSurface, INDEX_DrvDisableSurface);
CHK_VAL(G7_INDEX_DrvAssertMode, INDEX_DrvAssertMode);
CHK_VAL(G7_INDEX_DrvResetPDEV, INDEX_DrvResetPDEV);
CHK_VAL(G7_INDEX_DrvDisableDriver, INDEX_DrvDisableDriver);
CHK_VAL(G7_INDEX_DrvBitBlt, INDEX_DrvBitBlt);
CHK_VAL(G7_INDEX_DrvCopyBits, INDEX_DrvCopyBits);
CHK_VAL(G7_INDEX_DrvSetPointerShape, INDEX_DrvSetPointerShape);
CHK_VAL(G7_INDEX_DrvMovePointer, INDEX_DrvMovePointer);
CHK_VAL(G7_INDEX_DrvGetModes, INDEX_DrvGetModes);

int abi_ok(void) { return 0; }
""",
            encoding="ascii",
        )
        res = subprocess.run(
            [
                cc64,
                "-std=gnu11",
                "-Os",
                "-D_AMD64_=1",
                "-D_WIN32_WINNT=0x0600",
                "-DWINVER=0x0600",
                "-DG7DISP_HOST_TEST",
                f"-I{tdp}",
                f"-I{DLL_DIR}",
                "-fsyntax-only",
                str(probe_c),
            ],
            capture_output=True,
            text=True,
        )
        require(res.returncode == 0, f"MinGW ABI cross-check failed:\n{res.stderr}")
    return {"status": "PASS", "verified_against": ["wingdi.h", "winddi.h", "ntddvdeo.h"]}


def check_deterministic_rebuild(dll_path: Path, cc64: str, dlltool64: str) -> dict:
    orig_sha = sha256_file(dll_path)
    with tempfile.TemporaryDirectory(prefix="g7disp-repro-") as td:
        tdp = Path(td)
        out_dll = tdp / "G7DISP.DLL"
        obj_dir = tdp / "obj"
        res = subprocess.run(
            [
                "make",
                "-C",
                str(DLL_DIR),
                f"CC64={cc64}",
                f"DLLTOOL64={dlltool64}",
                f"OUT={out_dll}",
                f"OBJ_DIR={obj_dir}",
                "all",
            ],
            capture_output=True,
            text=True,
        )
        require(res.returncode == 0, f"clean rebuild failed:\n{res.stdout}\n{res.stderr}")
        rebuilt_sha = sha256_file(out_dll)
        require(
            rebuilt_sha == orig_sha,
            f"non-deterministic build: orig={orig_sha} rebuilt={rebuilt_sha}",
        )
    return {"status": "PASS", "sha256": orig_sha}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dll", required=True, type=Path)
    ap.add_argument("--cc64", default="x86_64-w64-mingw32-gcc")
    ap.add_argument("--dlltool64", default="x86_64-w64-mingw32-dlltool")
    ap.add_argument("--objdump64", default="x86_64-w64-mingw32-objdump")
    ap.add_argument("--report", type=Path)
    args = ap.parse_args()

    pe_report = audit_pe32p_dll(args.dll, args.objdump64)
    abi_report = cross_check_mingw_abi(args.cc64)
    repro_report = check_deterministic_rebuild(args.dll, args.cc64, args.dlltool64)

    report = {
        "component": "G7DISP.DLL",
        "target": "NT 6.0/6.1 AMD64 XDDM Display Driver",
        "status": "PASS",
        "pe_audit": pe_report,
        "mingw_abi_crosscheck": abi_report,
        "deterministic_rebuild": repro_report,
    }
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(
        f"G7DISP VERIFY PASS: {pe_report['file']} ({pe_report['size_bytes']} bytes, "
        f"CheckSum={pe_report['checksum']}, Entry={pe_report['entry_rva']}, "
        f"SHA256={pe_report['sha256'][:16]}...)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
