#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Extract validated glass7.target.v2 board profiles from Apple Silicon ADTs.

Reads Gravity-style ADT dumps from an external adt-collection checkout (passed
strictly via --adt-dir), preferring the highest macOS release under live/ over
extracted/27.3/ (then highest extracted/), with optional --linux-dts-dir
enrichment for marketing model names, panel physical dimensions, and Wi-Fi
board-type metadata.

Zero external paths are hardcoded in this tool. Only explicitly qualified
hardware targets (currently j516c with a live ADT and verified board-id 0x46)
receive qualification="qualified"; all other boards emit "unverified".
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import sys
from typing import Any

REPRESENTATIVE_BOARDS: tuple[str, ...] = (
    "j313",
    "j316s",
    "j316c",
    "j413",
    "j414s",
    "j416c",
    "j504",
    "j514s",
    "j516c",
    "j604",
    "j614s",
    "j616c",
    "j813",
    "j716c",
    "j804",
)

STORAGE_DEFINES: tuple[str, ...] = (
    "BLD_*_NTASI_ENABLE_ANS",
    "BLD_*_NTASI_ANS_PUBLISH_ACPI",
    "BLD_*_NTASI_ANS_DXE_BRINGUP",
    "BLD_*_NTASI_ANS_PUBLISH_BLOCK_IO",
    "BLD_*_NTASI_ANS_PRESERVE_FOR_OS",
)

# Qualified targets backed by live Glass7 bare-metal verification.
QUALIFIED_BOARDS: dict[str, tuple[int, int]] = {
    "j516c": (0x6031, 0x46),
}

# Verified SoC architectural metadata matching AuroraSilicon agxw_profile.c.
SOC_ARCH: dict[str, dict[str, Any]] = {
    "t8103": {
        "chip_id": 0x8103,
        "pa_bits": 36,
        "dram_base": 0x800000000,
        "phys_limit": 1 << 36,
        "agxw_profile_id": "AGXW_PROFILE_J313",
        "backend_kind": "G14",
        "generation": 13,
        "variant": "G",
        "shader_chip": "G13G",
        "shader_isa": "AGX2",
        "needs_uat_clean": True,
        "uat_ias_bits": 39,
        "uat_oas_bits": 40,
    },
    "t6000": {
        "chip_id": 0x6000,
        "pa_bits": 42,
        "dram_base": 0x10000000000,
        "phys_limit": 1 << 42,
        "agxw_profile_id": "AGXW_PROFILE_T6000_V27",
        "backend_kind": "G14",
        "generation": 13,
        "variant": "S",
        "shader_chip": "G13S",
        "shader_isa": "AGX2",
        "needs_uat_clean": True,
        "uat_ias_bits": 39,
        "uat_oas_bits": 42,
    },
    "t6001": {
        "chip_id": 0x6001,
        "pa_bits": 42,
        "dram_base": 0x10000000000,
        "phys_limit": 1 << 42,
        "agxw_profile_id": "AGXW_PROFILE_T6001",
        "backend_kind": "G14",
        "generation": 13,
        "variant": "C",
        "shader_chip": "G13C",
        "shader_isa": "AGX2",
        "needs_uat_clean": True,
        "uat_ias_bits": 39,
        "uat_oas_bits": 42,
    },
    "t8112": {
        "chip_id": 0x8112,
        "pa_bits": 36,
        "dram_base": 0x800000000,
        "phys_limit": 1 << 36,
        "agxw_profile_id": "AGXW_PROFILE_T8112",
        "backend_kind": "G14",
        "generation": 14,
        "variant": "G",
        "shader_chip": "G14G",
        "shader_isa": "AGX2",
        "needs_uat_clean": True,
        "uat_ias_bits": 39,
        "uat_oas_bits": 40,
    },
    "t6020": {
        "chip_id": 0x6020,
        "pa_bits": 42,
        "dram_base": 0x10000000000,
        "phys_limit": 1 << 42,
        "agxw_profile_id": "AGXW_PROFILE_T6020",
        "backend_kind": "G14",
        "generation": 14,
        "variant": "S",
        "shader_chip": "G14S",
        "shader_isa": "AGX2",
        "needs_uat_clean": True,
        "uat_ias_bits": 39,
        "uat_oas_bits": 42,
    },
    "t6021": {
        "chip_id": 0x6021,
        "pa_bits": 42,
        "dram_base": 0x10000000000,
        "phys_limit": 1 << 42,
        "agxw_profile_id": "AGXW_PROFILE_T6021",
        "backend_kind": "G14",
        "generation": 14,
        "variant": "C",
        "shader_chip": "G14C",
        "shader_isa": "AGX2",
        "needs_uat_clean": True,
        "uat_ias_bits": 39,
        "uat_oas_bits": 42,
    },
    "t8122": {
        "chip_id": 0x8122,
        "pa_bits": 42,
        "dram_base": 0x10000000000,
        "phys_limit": 1 << 42,
        "agxw_profile_id": "AGXW_PROFILE_T8122",
        "backend_kind": "G15",
        "generation": 15,
        "variant": "G",
        "shader_chip": "G15G",
        "shader_isa": "AGX3B",
        "needs_uat_clean": True,
        "uat_ias_bits": 42,
        "uat_oas_bits": 42,
    },
    "t6030": {
        "chip_id": 0x6030,
        "pa_bits": 42,
        "dram_base": 0x10000000000,
        "phys_limit": 1 << 42,
        "agxw_profile_id": "AGXW_PROFILE_J514S",
        "backend_kind": "G15",
        "generation": 15,
        "variant": "S",
        "shader_chip": "G15S",
        "shader_isa": "AGX3B",
        "needs_uat_clean": True,
        "uat_ias_bits": 42,
        "uat_oas_bits": 42,
    },
    "t6031": {
        "chip_id": 0x6031,
        "pa_bits": 42,
        "dram_base": 0x10000000000,
        "phys_limit": 1 << 42,
        "agxw_profile_id": "AGXW_PROFILE_J516C",
        "backend_kind": "G15",
        "generation": 15,
        "variant": "C",
        "shader_chip": "G15C",
        "shader_isa": "AGX3B",
        "needs_uat_clean": True,
        "uat_ias_bits": 42,
        "uat_oas_bits": 42,
    },
    "t8132": {
        "chip_id": 0x8132,
        "pa_bits": 42,
        "dram_base": 0x10000000000,
        "phys_limit": 1 << 42,
        "agxw_profile_id": "AGXW_PROFILE_T8132",
        "backend_kind": "G15",
        "generation": 16,
        "variant": "G",
        "shader_chip": "G16G",
        "shader_isa": "AGX3B",
        "needs_uat_clean": True,
        "uat_ias_bits": 42,
        "uat_oas_bits": 42,
    },
    "t6040": {
        "chip_id": 0x6040,
        "pa_bits": 42,
        "dram_base": 0x10000000000,
        "phys_limit": 1 << 42,
        "agxw_profile_id": "AGXW_PROFILE_T6040",
        "backend_kind": "G16X",
        "generation": 16,
        "variant": "S",
        "shader_chip": "G16S",
        "shader_isa": "AGX3B",
        "needs_uat_clean": True,
        "uat_ias_bits": 42,
        "uat_oas_bits": 42,
    },
    "t6041": {
        "chip_id": 0x6041,
        "pa_bits": 42,
        "dram_base": 0x10000000000,
        "phys_limit": 1 << 42,
        "agxw_profile_id": "AGXW_PROFILE_T6041",
        "backend_kind": "G16X",
        "generation": 16,
        "variant": "C",
        "shader_chip": "G16C",
        "shader_isa": "AGX3B",
        "needs_uat_clean": True,
        "uat_ias_bits": 42,
        "uat_oas_bits": 42,
    },
    "t8142": {
        "chip_id": 0x8142,
        "pa_bits": 42,
        "dram_base": 0x10000000000,
        "phys_limit": 1 << 42,
        "agxw_profile_id": "AGXW_PROFILE_J813",
        "backend_kind": "AGX3_DUAL",
        "generation": 17,
        "variant": "G",
        "shader_chip": "G17G",
        "shader_isa": "AGX3B",
        "needs_uat_clean": False,
        "uat_ias_bits": 42,
        "uat_oas_bits": 42,
    },
    "t6050": {
        "chip_id": 0x6050,
        "pa_bits": 42,
        "dram_base": 0x10000000000,
        "phys_limit": 1 << 42,
        "agxw_profile_id": "AGXW_PROFILE_T6050_C",
        "backend_kind": "AGX3_DUAL",
        "generation": 17,
        "variant": "C",
        "shader_chip": "G17C",
        "shader_isa": "AGX3B",
        "needs_uat_clean": True,
        "uat_ias_bits": 42,
        "uat_oas_bits": 42,
    },
    "t8152": {
        "chip_id": 0x8152,
        "pa_bits": 42,
        "dram_base": 0x10000000000,
        "phys_limit": 1 << 42,
        "agxw_profile_id": "AGXW_PROFILE_J804",
        "backend_kind": "G18",
        "generation": 18,
        "variant": "G",
        "shader_chip": "G18G",
        "shader_isa": "AGX3B",
        "needs_uat_clean": False,
        "uat_ias_bits": 42,
        "uat_oas_bits": 42,
    },
}

# Verified native display geometry and fan topology for the 15 representative
# Apple Silicon laptop boards (panel dimensions are not carried in redacted ADTs).
BOARD_CHASSIS_META: dict[str, dict[str, Any]] = {
    "j313":  {"name": "Apple MacBook Air (M1, 2020)",                  "w": 2560, "h": 1600, "below_notch": 1600, "fans": 0, "fd": "J313MacBookAirMid2020_EFI.fd"},
    "j316s": {"name": "Apple MacBook Pro (16-inch, M1 Pro, 2021)",     "w": 3456, "h": 2234, "below_notch": 2160, "fans": 2, "fd": "MACBOOKPRO16LATE2021_EFI.fd"},
    "j316c": {"name": "Apple MacBook Pro (16-inch, M1 Max, 2021)",     "w": 3456, "h": 2234, "below_notch": 2160, "fans": 2, "fd": "MACBOOKPRO16MAXLATE2021_EFI.fd"},
    "j413":  {"name": "Apple MacBook Air (13-inch, M2, 2022)",         "w": 2560, "h": 1664, "below_notch": 1600, "fans": 0, "fd": "J413MACBOOKAIR13M2_EFI.fd"},
    "j414s": {"name": "Apple MacBook Pro (14-inch, M2 Pro, 2023)",     "w": 3024, "h": 1964, "below_notch": 1890, "fans": 2, "fd": "MACBOOKPROEARLY2023_EFI.fd"},
    "j416c": {"name": "Apple MacBook Pro (16-inch, M2 Max, 2023)",     "w": 3456, "h": 2234, "below_notch": 2160, "fans": 2, "fd": "MACBOOKPRO16MAX2023_EFI.fd"},
    "j504":  {"name": "Apple MacBook Pro (14-inch, M3, 2023)",         "w": 3024, "h": 1964, "below_notch": 1890, "fans": 1, "fd": "MACBOOKPRO14M3_EFI.fd"},
    "j514s": {"name": "Apple MacBook Pro (14-inch, M3 Pro, Nov 2023)", "w": 3024, "h": 1964, "below_notch": 1890, "fans": 2, "fd": "MACBOOKPRO14M3PRO_EFI.fd"},
    "j516c": {"name": "Apple MacBook Pro (16-inch, M3 Max, Nov 2023)", "w": 3456, "h": 2234, "below_notch": 2160, "fans": 2, "fd": "MACBOOKPRO16M3MAX_EFI.fd"},
    "j604":  {"name": "Apple MacBook Pro (14-inch, M4, 2024)",         "w": 3024, "h": 1964, "below_notch": 1890, "fans": 1, "fd": "MACBOOKPRO14M4_EFI.fd"},
    "j614s": {"name": "Apple MacBook Pro (14-inch, M4 Pro, 2024)",     "w": 3024, "h": 1964, "below_notch": 1890, "fans": 2, "fd": "MACBOOKPRO14M4PRO_EFI.fd"},
    "j616c": {"name": "Apple MacBook Pro (16-inch, M4 Max, 2024)",     "w": 3456, "h": 2234, "below_notch": 2160, "fans": 2, "fd": "MACBOOKPRO16M4MAX_EFI.fd"},
    "j813":  {"name": "Apple MacBook Air (13-inch, M5, 2026)",         "w": 2560, "h": 1664, "below_notch": 1600, "fans": 0, "fd": "J813MACBOOKAIR2026_EFI.fd"},
    "j716c": {"name": "Apple MacBook Pro (16-inch, M5 Max, 2026)",     "w": 3456, "h": 2234, "below_notch": 2160, "fans": 2, "fd": "MACBOOKPRO16M5MAX_EFI.fd"},
    "j804":  {"name": "Apple MacBook Pro (14-inch, M6, 2026)",         "w": 3024, "h": 1964, "below_notch": 1890, "fans": 1, "fd": "J804MACBOOKPRO2026_EFI.fd"},
}

# Board-specific Stage-1 TTBR0 MMIO guard quirks.
# CRITICAL: Never copy J516c's 0x400000000 guard onto M4 Pro/Max (j614s/j616c),
# where live disp0 begins at 0x400000000!
BOARD_MMIO_GUARD_QUIRKS: dict[str, list[dict[str, str]]] = {
    "j516c": [
        {
            "name": "j516c-unused-16gib-aperture",
            "base": "0x400000000",
            "size": "0x4000",
            "reason": (
                "J516c (t6031) leaves an unused device page at 16 GiB that causes "
                "L2C access faults during WinPE if left accessible; disp0 lives "
                "at 0x384000000 and sgx starts at 0x408000000."
            ),
        }
    ],
}


def hex_u64(val: int) -> str:
    return f"0x{val:x}"


def parse_version_key(ver: str) -> tuple[int, ...]:
    return tuple(int(tok) if tok.isdigit() else 0 for tok in ver.split("."))


def load_boards_tsv(adt_dir: Path) -> dict[str, str]:
    tsv_path = adt_dir / "tools" / "boards.tsv"
    if not tsv_path.is_file():
        raise FileNotFoundError(f"missing boards.tsv in --adt-dir: {tsv_path}")
    mapping: dict[str, str] = {}
    for line in tsv_path.read_text(encoding="utf-8").splitlines():
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        parts = s.split("\t")
        if len(parts) != 2:
            continue
        mapping[parts[0].strip()] = parts[1].strip()
    return mapping


def parse_adt(text: str) -> dict[str, Any]:
    """Parse Gravity-style ADT text dump including multi-line [Container: ...] values."""
    stack: list[dict[str, Any]] = []
    root: dict[str, Any] | None = None
    cur_key: str | None = None
    cur_lines: list[str] = []
    bracket_depth = 0

    def finish_prop() -> None:
        nonlocal cur_key, cur_lines, bracket_depth
        if cur_key is not None and stack:
            stack[-1]["props"][cur_key] = "\n".join(cur_lines)
        cur_key = None
        cur_lines = []
        bracket_depth = 0

    for raw_line in text.splitlines():
        s = raw_line.strip()
        if not s:
            continue
        if cur_key is not None:
            cur_lines.append(s)
            bracket_depth += s.count("[") - s.count("]")
            if bracket_depth <= 0:
                finish_prop()
            continue
        if s.endswith("{"):
            name = s[:-1].strip()
            node: dict[str, Any] = {
                "name": name,
                "props": {},
                "children": {},
                "children_list": [],
            }
            if stack:
                parent = stack[-1]
                parent["children"][name] = node
                parent["children_list"].append(node)
            else:
                root = node
            stack.append(node)
        elif s == "}":
            if stack:
                stack.pop()
        elif "=" in s and stack:
            k, v = s.split("=", 1)
            k = k.strip()
            v = v.strip()
            bd = v.count("[") - v.count("]")
            if bd > 0:
                cur_key = k
                cur_lines = [v]
                bracket_depth = bd
            else:
                stack[-1]["props"][k] = v

    finish_prop()
    if root is None:
        raise ValueError("ADT text did not contain a root device-tree node")
    return root


def parse_containers(val: str | None) -> list[dict[str, int]]:
    if not val or "Container:" not in val:
        return []
    out: list[dict[str, int]] = []
    for chunk in val.split("Container:")[1:]:
        entry: dict[str, int] = {}
        for m in re.finditer(r"(\w+)\s*=\s*(0x[0-9a-fA-F]+|\d+)", chunk):
            entry[m.group(1)] = int(m.group(2), 0)
        if entry:
            out.append(entry)
    return out


def parse_string_list(val: str | None) -> list[str]:
    if not val or val.startswith("zeroes(") or val.startswith("<<"):
        return []
    s = val.strip()
    if s.startswith("[") and s.endswith("]"):
        inner = s[1:-1].strip()
        if not inner:
            return []
        return [tok.strip() for tok in inner.split(", ") if tok.strip()]
    return [s]


def parse_int_prop(val: str | None) -> int | None:
    if not val:
        return None
    s = val.strip()
    if s.startswith("zeroes(") or s.startswith("<<"):
        return None
    if re.fullmatch(r"0x[0-9a-fA-F]+|\d+", s):
        return int(s, 0)
    return None


def translate_arm_io(ranges: list[dict[str, int]], bus_addr: int, size: int) -> int:
    for r in ranges:
        ba = r["bus_addr"]
        pa = r["parent_addr"]
        sz = r["size"]
        if ba <= bus_addr and bus_addr + size <= ba + sz:
            return pa + (bus_addr - ba)
    # Fallback: match range whose bus_addr <= bus_addr < bus_addr + size
    for r in ranges:
        ba = r["bus_addr"]
        pa = r["parent_addr"]
        sz = r["size"]
        if ba <= bus_addr < ba + sz:
            return pa + (bus_addr - ba)
    return bus_addr


def resolve_adt_paths(adt_dir: Path, slug: str, soc: str) -> tuple[Path, str, Path | None]:
    fname = f"{soc}-{slug}.txt"
    live_root = adt_dir / "live"
    ext_root = adt_dir / "extracted"

    live_candidates = (
        sorted(
            live_root.glob(f"*/{fname}"),
            key=lambda p: parse_version_key(p.parent.name),
            reverse=True,
        )
        if live_root.is_dir()
        else []
    )
    ext_273 = ext_root / "27.3" / fname
    ext_candidates = (
        sorted(
            ext_root.glob(f"*/{fname}"),
            key=lambda p: parse_version_key(p.parent.name),
            reverse=True,
        )
        if ext_root.is_dir()
        else []
    )
    ext_best = ext_273 if ext_273.is_file() else (ext_candidates[0] if ext_candidates else None)

    if live_candidates:
        return live_candidates[0], "live", ext_best
    if ext_best is not None:
        return ext_best, "extracted", ext_best
    raise FileNotFoundError(f"no live or extracted ADT found for {soc}-{slug} in {adt_dir}")


def walk_nodes(node: dict[str, Any], path: str = "") -> list[tuple[str, dict[str, Any]]]:
    cur_path = f"{path}/{node['name']}" if path else f"/{node['name']}"
    out = [(cur_path, node)]
    for child in node["children_list"]:
        out.extend(walk_nodes(child, cur_path))
    return out


def read_linux_dts_enrichment(
    linux_dts_dir: Path | None, slug: str, soc: str
) -> dict[str, Any]:
    info: dict[str, Any] = {
        "marketing_name": None,
        "width_mm": None,
        "height_mm": None,
        "dts_board_type": None,
        "dts_fan_mode_keys": [],
    }
    if linux_dts_dir is None:
        return info
    dts_path = linux_dts_dir / f"{soc}-{slug}.dts"
    if not dts_path.is_file():
        return info

    txt = dts_path.read_text(encoding="utf-8", errors="replace")
    m_model = re.search(r'^\s*model\s*=\s*"([^"]+)"\s*;', txt, re.M)
    if m_model:
        info["marketing_name"] = m_model.group(1)

    # Collect text of this .dts plus direct local #include files for panel/wifi enrichment
    texts = [txt]
    for inc in re.findall(r'#include\s+"([^"]+)"', txt):
        inc_p = linux_dts_dir / inc
        if inc_p.is_file():
            texts.append(inc_p.read_text(encoding="utf-8", errors="replace"))

    for body in texts:
        if info["width_mm"] is None:
            mw = re.search(r"\bwidth-mm\s*=\s*<(\d+)>", body)
            if mw:
                info["width_mm"] = int(mw.group(1))
        if info["height_mm"] is None:
            mh = re.search(r"\bheight-mm\s*=\s*<(\d+)>", body)
            if mh:
                info["height_mm"] = int(mh.group(1))
        if info["dts_board_type"] is None:
            mb = re.search(r'brcm,board-type\s*=\s*"([^"]+)"', body)
            if mb:
                info["dts_board_type"] = mb.group(1)
        for mf in re.findall(r'apple,fan-mode\s*=\s*"(F[0-3][Mm]d)"', body):
            if mf not in info["dts_fan_mode_keys"]:
                info["dts_fan_mode_keys"].append(mf)

    return info


def extract_board(
    adt_dir: Path,
    slug: str,
    *,
    linux_dts_dir: Path | None = None,
    boards_tsv: dict[str, str] | None = None,
) -> dict[str, Any]:
    tsv = boards_tsv if boards_tsv is not None else load_boards_tsv(adt_dir)
    if slug not in tsv:
        raise ValueError(f"board {slug!r} not found in tools/boards.tsv")
    soc = tsv[slug]
    if soc not in SOC_ARCH:
        raise ValueError(f"unsupported SoC {soc!r} for board {slug!r}")
    arch = SOC_ARCH[soc]

    primary_path, src_kind, ext_path = resolve_adt_paths(adt_dir, slug, soc)
    root = parse_adt(primary_path.read_text(encoding="utf-8", errors="replace"))
    ext_root = (
        root
        if ext_path is None or ext_path == primary_path
        else parse_adt(ext_path.read_text(encoding="utf-8", errors="replace"))
    )

    chosen = root["children"].get("chosen", {"props": {}})
    arm_io = root["children"].get("arm-io", {"props": {}, "children": {}, "children_list": []})
    cpus_node = root["children"].get("cpus", {"children_list": []})
    ext_cpus_node = ext_root["children"].get("cpus", {"children_list": []})

    # Identity & DRAM PA space
    raw_chip_id = parse_int_prop(chosen["props"].get("chip-id"))
    raw_board_id = parse_int_prop(chosen["props"].get("board-id"))
    raw_dram_base = parse_int_prop(chosen["props"].get("dram-base"))
    raw_disp_scale = parse_int_prop(chosen["props"].get("display-scale"))

    chip_id = arch["chip_id"]
    if raw_chip_id is not None and raw_chip_id != 0 and raw_chip_id != chip_id:
        raise ValueError(
            f"{slug}: live chosen/chip-id 0x{raw_chip_id:x} mismatches {soc} (0x{chip_id:x})"
        )

    board_id_verified = bool(src_kind == "live" and raw_board_id is not None and raw_board_id != 0)
    board_id = raw_board_id if board_id_verified else None

    dram_base = raw_dram_base if (raw_dram_base is not None and raw_dram_base != 0) else arch["dram_base"]
    if dram_base != arch["dram_base"]:
        raise ValueError(
            f"{slug}: chosen/dram-base 0x{dram_base:x} mismatches expected {soc} PA class 0x{arch['dram_base']:x}"
        )
    phys_limit = arch["phys_limit"]

    # CPU clusters
    clusters: dict[str, int] = {}
    for cpu_child in cpus_node["children_list"]:
        cid = parse_int_prop(cpu_child["props"].get("cluster-id"))
        key = str(cid if cid is not None else 0)
        clusters[key] = clusters.get(key, 0) + 1
    cpu_count = len(cpus_node["children_list"])
    ext_cpu_count = len(ext_cpus_node["children_list"]) or cpu_count
    sorted_clusters = dict(sorted(clusters.items(), key=lambda kv: int(kv[0])))
    e_cores = sorted_clusters.get("0", 0) if len(sorted_clusters) > 1 else 0
    p_cores = cpu_count - e_cores

    # /arm-io ranges and translated MMIO windows
    ranges = parse_containers(arm_io["props"].get("ranges"))
    if not ranges:
        raise ValueError(f"{slug}: missing /arm-io ranges in {primary_path.name}")
    range0 = ranges[0]

    def get_mmio_window(node_names: tuple[str, ...]) -> dict[str, str] | None:
        for nm in node_names:
            node = arm_io["children"].get(nm)
            if node is None:
                continue
            regs = parse_containers(node["props"].get("reg"))
            if not regs:
                continue
            r0 = regs[0]
            pa = translate_arm_io(ranges, r0["addr"], r0["size"])
            return {"node": f"/arm-io/{nm}", "base": hex_u64(pa), "size": hex_u64(r0["size"])}
        return None

    sgx_win = get_mmio_window(("sgx",))
    asc_win = get_mmio_window(("gfx-asc",))
    asc1_win = get_mmio_window(("gfx1-asc", "gfx-asc1"))
    disp0_win = get_mmio_window(("disp0",))
    dcp_win = get_mmio_window(("dcp", "dcp0"))
    ans_win = get_mmio_window(("ans", "ans2"))
    smc_win = get_mmio_window(("smc",))

    for label, win in (
        ("sgx", sgx_win),
        ("gfx-asc", asc_win),
        ("disp0", disp0_win),
        ("dcp", dcp_win),
        ("ans", ans_win),
        ("smc", smc_win),
    ):
        if win is None:
            raise ValueError(f"{slug}: missing required /arm-io/{label} MMIO window")

    extra_disp: list[dict[str, str]] = []
    for nm, node in arm_io["children"].items():
        if nm in ("disp0", "dcp", "dcp0"):
            continue
        if re.fullmatch(r"(?:dispext|dcpext)\d*", nm):
            regs = parse_containers(node["props"].get("reg"))
            if regs:
                r0 = regs[0]
                pa = translate_arm_io(ranges, r0["addr"], r0["size"])
                extra_disp.append({
                    "node": f"/arm-io/{nm}",
                    "base": hex_u64(pa),
                    "size": hex_u64(r0["size"]),
                })
    extra_disp.sort(key=lambda item: (int(item["base"], 16), item["node"]))

    # GPU / ASC wrapper / nub paths
    asc_node = arm_io["children"]["gfx-asc"]
    asc_compat = parse_string_list(asc_node["props"].get("compatible"))
    m_wrap = re.search(r"ascwrap-v(\d+)", " ".join(asc_compat))
    if not m_wrap:
        raise ValueError(f"{slug}: unable to parse ascwrap version from {asc_compat}")
    ascwrap_version = int(m_wrap.group(1))

    gfx_nubs = sorted(k for k in asc_node["children"].keys() if k.startswith("iop-gfx-nub"))
    if not gfx_nubs:
        raise ValueError(f"{slug}: missing iop-gfx-nub* under /arm-io/gfx-asc")
    gfx_nub_path = f"/arm-io/gfx-asc/{gfx_nubs[0]}"

    gfx1_nub_path: str | None = None
    if asc1_win is not None:
        asc1_node_name = asc1_win["node"].rsplit("/", 1)[-1]
        asc1_node = arm_io["children"][asc1_node_name]
        gfx1_nubs = sorted(k for k in asc1_node["children"].keys() if "nub" in k)
        if gfx1_nubs:
            gfx1_nub_path = f"/arm-io/{asc1_node_name}/{gfx1_nubs[0]}"

    # SMC / Thermal
    smc_node = arm_io["children"]["smc"]
    smc_compat_list = parse_string_list(smc_node["props"].get("compatible"))
    smc_compat = smc_compat_list[0] if smc_compat_list else "unknown"

    dts_info = read_linux_dts_enrichment(linux_dts_dir, slug, soc)
    chassis = BOARD_CHASSIS_META.get(
        slug,
        {
            "name": f"Apple Silicon Mac ({slug})",
            "w": 2560,
            "h": 1600,
            "below_notch": 1600,
            "fans": 1,
            "fd": f"{slug.upper()}_EFI.fd",
        },
    )
    fan_count = chassis["fans"]
    if fan_count == 0:
        smc_fan_mode_keys: list[str] = []
    elif soc == "t6050":
        # T6050 SMC spells the fan mode keys lowercase F0md/F1md (Linux macsmc-hwmon.c).
        smc_fan_mode_keys = [f"F{i}md" for i in range(fan_count)]
    else:
        smc_fan_mode_keys = [f"F{i}Md" for i in range(fan_count)]

    # Input / MTP transport
    has_dock_mtp = "dockchannel-mtp" in arm_io["children"]
    has_iop_mtp = "mtp" in arm_io["children"]
    spi_hid_bus: str | None = None
    for k, node in arm_io["children"].items():
        if k.startswith("spi"):
            for ck in node["children"]:
                if ck in ("ipd", "spi-hid", "topcase") or "hid" in ck:
                    spi_hid_bus = f"/arm-io/{k}/{ck}"
                    break
    if has_dock_mtp:
        mtp_transport = "dockchannel-mtp"
        boot_mtp = "rtkit-handoff"
    elif has_iop_mtp:
        mtp_transport = "iop-mtp"
        boot_mtp = "iop-handoff"
    else:
        mtp_transport = "spi-hid"
        boot_mtp = "spi-hid"

    # Audio controller & speaker amp discovery (always fail-closed amp_hw_unmute=False)
    if "iop-audio-controller" in arm_io["children"]:
        audio_kind = "iop-audio-controller"
        audio_ctrl_node = "/arm-io/iop-audio-controller"
    elif "mca0" in arm_io["children"]:
        audio_kind = "mca"
        audio_ctrl_node = "/arm-io/mca0"
    else:
        raise ValueError(f"{slug}: neither iop-audio-controller nor mca0 found under /arm-io")

    speaker_amp_nodes: list[str] = []
    codec_nodes: list[str] = []
    for npath, node in walk_nodes(arm_io, "/device-tree"):
        nm = node["name"]
        comp = " ".join(parse_string_list(node["props"].get("compatible"))).lower()
        if "speaker" in nm or any(t in comp for t in ("tas5770", "tas2764", "sn012776", "ssm3515")):
            if "audio-speaker" in nm or "amp" in nm or any(t in comp for t in ("tas5770", "tas2764", "sn012776")):
                speaker_amp_nodes.append(npath.replace("/device-tree", "", 1))
        if nm.startswith("audio-codec") or any(t in comp for t in ("cs42l83", "cs42l84")):
            codec_nodes.append(npath.replace("/device-tree", "", 1))
    speaker_amp_nodes = sorted(set(speaker_amp_nodes))
    codec_nodes = sorted(set(codec_nodes))

    # Wireless controller discovery (Broadcom vs Centauri / N1)
    wireless_nodes: list[str] = []
    wireless_kind = ""
    wireless_chip = ""
    wireless_bus = ""
    for k, node in arm_io["children"].items():
        if not k.startswith("apcie"):
            continue
        for ck, cnode in node["children"].items():
            for gck, gcnode in cnode["children"].items():
                if gck.startswith("centauri"):
                    wireless_kind = "centauri"
                    wireless_chip = "apple,centauri-n1"
                    wireless_bus = f"/arm-io/{k}/{ck}"
                    wireless_nodes.append(f"/arm-io/{k}/{ck}/{gck}")
                elif gck in ("wlan", "bluetooth-pcie"):
                    wireless_kind = "broadcom"
                    wireless_bus = f"/arm-io/{k}/{ck}"
                    wireless_nodes.append(f"/arm-io/{k}/{ck}/{gck}")
                    for c in parse_string_list(gcnode["props"].get("compatible")):
                        m_bcm = re.search(r"(bcm\d+[a-z0-9]*)", c)
                        if m_bcm:
                            wireless_chip = m_bcm.group(1)
                            break
    if not wireless_kind:
        raise ValueError(f"{slug}: unable to detect wireless controller under /arm-io/apcie*")
    if not wireless_chip:
        wireless_chip = "bcm-pcie" if wireless_kind == "broadcom" else "apple,centauri-n1"
    wireless_nodes.sort()

    # Fail-closed qualification gating: ONLY explicitly verified live boards qualify.
    qualified_id = QUALIFIED_BOARDS.get(slug)
    is_qualified = bool(
        qualified_id is not None
        and src_kind == "live"
        and board_id_verified
        and chip_id == qualified_id[0]
        and board_id == qualified_id[1]
    )
    qualification = "qualified" if is_qualified else "unverified"

    # Reserved memory placed strictly inside [dram_base, phys_limit).
    handoff_base = dram_base + 0x220000000 if arch["pa_bits"] == 42 else dram_base + 0x22000000
    reserved_memory = [
        {
            "name": "mu-boot-handoff",
            "base": hex_u64(handoff_base),
            "size": "0x404000",
        },
        {
            "name": "mu-uefi-workspace",
            "from_ram_top": "0x8000000",
            "size": "0x8000000",
        },
    ]

    model_str = root["props"].get("model", slug)
    compat_list = parse_string_list(root["props"].get("compatible")) or [f"{slug}AP", model_str, "AppleARM"]
    dt_tag = root["props"].get("device-tree-tag")
    if dt_tag and (dt_tag.startswith("zeroes(") or dt_tag.startswith("<<")):
        dt_tag = None

    rel_adt_path = primary_path.relative_to(adt_dir).as_posix()
    marketing_name = dts_info["marketing_name"] or chassis["name"]

    quirks_list = list(BOARD_MMIO_GUARD_QUIRKS.get(slug, []))
    has_16g_guard = any(
        int(q["base"], 16) == 0x400000000 for q in quirks_list
    )

    profile: dict[str, Any] = {
        "schema": "glass7.target.v2",
        "slug": slug,
        "soc": soc,
        "model": model_str,
        "chip_id": hex_u64(chip_id),
        "board_id": hex_u64(board_id) if board_id is not None else None,
        "compatible": compat_list,
        "marketing_name": marketing_name,
        "qualification": qualification,
        "adt_source": {
            "kind": src_kind,
            "version": primary_path.parent.name,
            "relative_path": rel_adt_path,
            "device_tree_tag": dt_tag,
            "live_available": src_kind == "live",
        },
        "identity": {
            "chip_id": hex_u64(chip_id),
            "board_id": hex_u64(board_id) if board_id is not None else None,
            "board_id_verified": board_id_verified,
            "pa_bits": arch["pa_bits"],
            "dram_base": hex_u64(dram_base),
            "phys_limit": hex_u64(phys_limit),
        },
        "mu": {
            "device": slug,
            "firmware_fd": chassis["fd"],
        },
        "cpu": {
            "count": cpu_count,
            "extracted_max_count": ext_cpu_count,
            "p_cores": p_cores,
            "e_cores": e_cores,
            "clusters": sorted_clusters,
            "expected_vcpus": cpu_count,
        },
        "mmio": {
            "arm_io_range0": {
                "node": "/arm-io",
                "base": hex_u64(range0["parent_addr"]),
                "size": hex_u64(range0["size"]),
            },
            "disp0_base": disp0_win["base"],
            "mmio_guard_0x400000000": has_16g_guard,
            "sgx": sgx_win,
            "asc": asc_win,
            "asc1": asc1_win,
            "disp0": disp0_win,
            "dcp": dcp_win,
            "ans": ans_win,
            "smc": smc_win,
            "extra_display_windows": extra_disp,
        },
        "mmio_guard_quirks": quirks_list,
        "gpu": {
            "agxw_profile_id": arch["agxw_profile_id"],
            "backend_kind": arch["backend_kind"],
            "generation": arch["generation"],
            "variant": arch["variant"],
            "shader_chip": arch["shader_chip"],
            "shader_isa": arch["shader_isa"],
            "dual_asc": asc1_win is not None,
            "ascwrap_version": ascwrap_version,
            "gfx_nub_path": gfx_nub_path,
            "gfx1_nub_path": gfx1_nub_path,
            "needs_uat_clean": arch["needs_uat_clean"],
            "uat_ias_bits": arch["uat_ias_bits"],
            "uat_oas_bits": arch["uat_oas_bits"],
        },
        "display": {
            "native_width": chassis["w"],
            "native_height": chassis["h"],
            "usable_height_below_notch": chassis["below_notch"],
            "scale": raw_disp_scale if (raw_disp_scale is not None and raw_disp_scale > 0) else 2,
            "max_fb_w": 8192,
            "max_fb_h": 4608,
            "width_mm": dts_info["width_mm"],
            "height_mm": dts_info["height_mm"],
        },
        "thermal": {
            "fan_count": fan_count,
            "smc_compatible": smc_compat,
            "smc_fan_mode_keys": smc_fan_mode_keys,
        },
        "input": {
            "mtp_transport": mtp_transport,
            "trackpad_transport": mtp_transport,
            "has_dockchannel_mtp": has_dock_mtp,
            "has_iop_mtp": has_iop_mtp,
            "spi_hid_bus": spi_hid_bus,
        },
        "audio": {
            "controller_kind": audio_kind,
            "controller_node": audio_ctrl_node,
            "speaker_amp_nodes": speaker_amp_nodes,
            "codec_nodes": codec_nodes,
            "amp_hw_unmute": False,
            "safety_profile": None,
        },
        "wireless": {
            "kind": wireless_kind,
            "chip": wireless_chip,
            "pcie_bus": wireless_bus,
            "nodes": wireless_nodes,
            "dts_board_type": dts_info["dts_board_type"],
        },
        "xfer": {
            "doorbell": hex_u64(range0["parent_addr"]),
            "window_bytes": 1048576,
        },
        "storage": {
            "volatile_ans_defines": {k: "FALSE" for k in STORAGE_DEFINES},
        },
        "reserved_memory": reserved_memory,
        "boot": {
            "framebuffer": "bgra-shadow",
            "guest_compatibility": "none",
            "usb": "passthrough-adt",
            "n1": "disabled",
            "pcie": "passthrough-handoff",
            "serial": "cdc",
            "mtp": boot_mtp,
            "cpufreq": "boot-dvfs",
            "unified_display": "direct-dcp-gpu",
            "tso": True,
            "gic_cpuif": "software",
            "nested_el2": True,
        },
    }
    return profile


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument(
        "--adt-dir",
        required=True,
        type=Path,
        help="read-only checkout of adt-collection containing tools/boards.tsv, live/, extracted/",
    )
    p.add_argument(
        "--linux-dts-dir",
        type=Path,
        default=None,
        help="optional read-only Linux arch/arm64/boot/dts/apple directory for enrichment",
    )
    p.add_argument(
        "--out-dir",
        required=True,
        type=Path,
        help="output directory where <slug>.json board profiles will be written",
    )
    p.add_argument(
        "--board",
        action="append",
        dest="boards",
        default=[],
        help="board slug to extract (repeatable, e.g. --board j516c --board j614s)",
    )
    p.add_argument(
        "--all-representative",
        action="store_true",
        help="extract all 15 representative M1-M6 boards",
    )
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    adt_dir = args.adt_dir.resolve()
    linux_dts_dir = args.linux_dts_dir.resolve() if args.linux_dts_dir else None
    out_dir = args.out_dir.resolve()

    if args.all_representative:
        selected = list(REPRESENTATIVE_BOARDS)
    elif args.boards:
        selected = list(dict.fromkeys(args.boards))
    else:
        print("ERROR: specify --all-representative or at least one --board <slug>", file=sys.stderr)
        return 2

    tsv = load_boards_tsv(adt_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    summary: list[dict[str, Any]] = []

    for slug in selected:
        profile = extract_board(adt_dir, slug, linux_dts_dir=linux_dts_dir, boards_tsv=tsv)
        dst = out_dir / f"{slug}.json"
        dst.write_text(json.dumps(profile, indent=2) + "\n", encoding="utf-8")
        summary.append({
            "slug": slug,
            "soc": profile["soc"],
            "source": profile["adt_source"]["relative_path"],
            "qualification": profile["qualification"],
            "dram_base": profile["identity"]["dram_base"],
            "doorbell": profile["xfer"]["doorbell"],
            "asc_size": profile["mmio"]["asc"]["size"],
        })

    print(json.dumps({"status": "ok", "count": len(summary), "boards": summary}, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
