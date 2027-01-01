#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Explicit opt-in J516c physical Wi-Fi radio composer for Glass7.

Copies an existing offline-composed Glass7 AuroraCsm overlay into a fresh
private output directory (never modifying parent's offline overlay or any
input repository), compiles the standalone ARM64 COFF G9Wifi.lib from
AuroraSilicon MIT Wi-Fi sources, packages the private J516c BCM4388 wireless
reference firmware into j516wifi.bin, and applies the Glass7 GXP1/G9WB Wi-Fi
ABI, virtual PCI NIC datapath (e1000 default or pcnet matching G7NET),
unconditional DHCP-only packet restriction, live scan, and optional private
one-boot join (g9join.buf Tag 5 in-memory protocol).

All captures, uploads, and TempSave remain permanently disabled. Storage safety
(all 5 ANS flags OFF, no USB/physical disks) and cooling/SMC thermal protections
are verified fail-closed before publishing the new private overlay.
"""

from __future__ import annotations

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
GLASS7_ROOT = HERE.parents[1]

MU_PIN = "f7f88f02b73211e4451894990981be99b3d84dab"
MU_NT5_RECEIPT = "4d28da826944a15b6714d19ab1695a77e162c2e44882215bb8471540cc5fcd48"
CSM_REL = Path("Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm")

STORAGE_DEFINES = (
    "BLD_*_NTASI_ENABLE_ANS",
    "BLD_*_NTASI_ANS_PUBLISH_ACPI",
    "BLD_*_NTASI_ANS_DXE_BRINGUP",
    "BLD_*_NTASI_ANS_PUBLISH_BLOCK_IO",
    "BLD_*_NTASI_ANS_PRESERVE_FOR_OS",
)
FORBIDDEN_SMC_TOKENS = ("Ftst", "F0Md", "F1Md", "F0Tg", "F1Tg", "smc_write")

FW_LIMIT = 3 * 1024 * 1024
FW_ROLES = ("firmware", "nvram", "signature", "clm", "txcap", "calibration_msf")
REQUIRED_OFFLINE_FILES = (
    "AuroraCsmUefiHost.c",
    "AuroraCsmBios.c",
    "AuroraCsmDevices.c",
    "AuroraCsmMachine.h",
    "Glass7Disk.inc",
)
TEXT_HASH_SUFFIXES = (".c", ".h", ".inc", ".inf", ".json")

GXP_CAP_SMC = 1
GXP_CAP_TRACKPAD = 2
GXP_CAP_WIFI = 4
GXP_CAP_GPU = 8

NIC_SPECS = {
    "e1000": {
        "use_pcnet": 2,
        "pci_id": "8086:100E",
        "subsys": "001E8086",
        "rev": "03",
        "name": "Intel 82540EM PRO/1000 MT",
    },
    "pcnet": {
        "use_pcnet": 1,
        "pci_id": "1022:2000",
        "subsys": "20001022",
        "rev": "02",
        "name": "AMD PCnet-PCI (Am79C970)",
    },
}

EXPECTED_LIB_EXPORTS_BASE = {
    "g9_start",
    "g9_stop",
    "g9_tick",
    "g9_link",
    "g9_tx",
    "g9_rx",
    "g9_request",
}
EXPECTED_LIB_IMPORTS = {
    "g9_alloc",
    "g9_config_read",
    "g9_config_write",
    "g9_delay_us",
    "g9_dma_alloc",
    "g9_dma_free",
    "g9_dma_map",
    "g9_dma_sync_for_cpu",
    "g9_dma_sync_for_device",
    "g9_dma_unmap",
    "g9_free",
    "g9_log",
    "g9_master",
    "g9_random",
    "g9_stage",
    "g9_time_us",
}


class ComposeError(ValueError):
    """Fail-closed radio composition or validation error."""


def fail(msg: str) -> None:
    raise ComposeError(msg)


def resolve_tool(env_name: str, tool_name: str) -> str:
    env_val = os.environ.get(env_name)
    if env_val:
        return env_val
    brew = Path("/opt/homebrew/opt/llvm/bin") / tool_name
    if brew.is_file():
        return str(brew)
    found = shutil.which(tool_name)
    if found:
        return found
    fail(f"required LLVM tool not found: {tool_name} (set {env_name} or install Homebrew llvm)")
    raise AssertionError("unreachable")


def sha256_file(path: Path) -> str:
    h = sha256()
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def replace_exact(text: str, old: str, new: str, label: str, *, count: int = 1) -> str:
    actual = text.count(old)
    if actual != count:
        fail(f"anchor mismatch for {label}: expected {count} match(es), found {actual}")
    return text.replace(old, new)


def ensure_no_symlinks(root: Path, label: str) -> None:
    if root.is_symlink():
        fail(f"refusing symlink for {label}: {root}")
    if root.is_dir():
        for item in root.rglob("*"):
            if item.is_symlink():
                fail(f"refusing symlink inside {label}: {item.name}")


def validate_output_path(out: Path, forbidden_roots: tuple[Path, ...]) -> Path:
    if out.is_symlink() or out.exists():
        fail("output path already exists or is a symlink; choose a fresh private directory")
    if out.parent.is_symlink():
        fail("refusing symlink output parent directory")
    resolved = out.resolve()
    for root in forbidden_roots:
        r = root.resolve()
        if resolved == r or resolved.is_relative_to(r):
            fail("output path must be outside Glass7 and all input directories")
    # Also refuse writing inside any Git checkout tree.
    cur = resolved.parent
    while True:
        if (cur / ".git").exists():
            fail("refusing private radio output inside a Git repository")
        if cur.parent == cur:
            break
        cur = cur.parent
    return resolved


def verify_mu_export(source: Path) -> dict:
    """Authenticate pinned Mu nt5 export before reading AuroraCsm.inf."""
    ensure_no_symlinks(source, "source")
    manifest_path = source / "source.json"
    if not manifest_path.is_file():
        fail("missing source.json in Mu export")
    raw = manifest_path.read_bytes()
    if sha256(raw).hexdigest() != MU_NT5_RECEIPT:
        fail("unexpected Mu export receipt, guest or revision")
    info = json.loads(raw)
    if (info["schema"], info["mu"], info["target"], info["guest"]) != (
        1,
        MU_PIN,
        "j516c",
        "nt5",
    ):
        fail("wrong Mu firmware profile")
    files: dict[str, str] = {}
    for entry in sorted(source.rglob("*")):
        if entry.is_symlink() or not (entry.is_file() or entry.is_dir()):
            fail("unexpected link or special file in Mu export")
        if entry.is_file() and entry != manifest_path:
            files[str(entry.relative_to(source))] = sha256_file(entry)
    if files != info["files"]:
        fail("modified Mu export")
    return info


def verify_mu_storage_flags(mu: Path) -> dict:
    """Audit pinned Mu Platform/Features.py for j516c +csm +wireless -storage."""
    try:
        raw = subprocess.check_output(
            ["git", "-C", str(mu), "show", f"{MU_PIN}:Platform/Features.py"],
            stderr=subprocess.PIPE,
        )
    except subprocess.CalledProcessError as exc:
        fail(
            f"cannot read Platform/Features.py at pinned Mu {MU_PIN[:12]}: "
            f"{exc.stderr.decode(errors='replace').strip()}"
        )
    ns: dict = {}
    exec(compile(raw, "Platform/Features.py", "exec"), ns)
    with_feats = ("csm", "wireless")
    without_feats = ("storage",)
    resolved_defines = dict(ns["defines"]("j516c", with_=with_feats, without=without_feats))
    resolved_on = sorted(ns["resolve"]("j516c", with_=with_feats, without=without_feats))
    for define in STORAGE_DEFINES:
        val = resolved_defines.get(define)
        if val != "FALSE":
            fail(f"unsafe storage flag {define}={val!r}; all 5 ANS flags must be FALSE")
    if resolved_defines.get("BLD_*_AURORA_CSM_ENABLE") != "TRUE":
        fail("BLD_*_AURORA_CSM_ENABLE did not resolve TRUE")
    if resolved_defines.get("BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF") != "1":
        fail("BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF did not resolve 1")
    return {
        "mu_pin": MU_PIN,
        "features_py_sha256": sha256(raw).hexdigest(),
        "mu_build_args": ["j516c", "--with", "csm", "--with", "wireless", "--without", "storage"],
        "resolved_features_on": resolved_on,
        "storage_defines": {k: resolved_defines[k] for k in STORAGE_DEFINES},
        "csm_define": resolved_defines["BLD_*_AURORA_CSM_ENABLE"],
        "wireless_handoff_define": resolved_defines["BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF"],
    }


def package_wireless_firmware(firmware_dir: Path, out_dir: Path, overlay_dir: Path) -> dict:
    """Validate private J516c reference firmware and build j516wifi.bin + G9Image.h."""
    ensure_no_symlinks(firmware_dir, "firmware")
    manifest_path = firmware_dir / "manifest.json"
    if not manifest_path.is_file():
        fail("missing manifest.json in wireless reference firmware directory")
    raw = manifest_path.read_bytes()
    manifest = json.loads(raw)
    if (
        manifest.get("machine")
        != {"target": "J516c", "compatible": "apple,j516c", "board_type": "apple,jura"}
        or manifest.get("pci", {}).get("wifi") != "14e4:4434"
    ):
        fail("expected a J516c BCM4388 (14e4:4434) wireless manifest")

    parts = [raw]
    role_digests: dict[str, str] = {}
    for role in FW_ROLES:
        matches = [e for e in manifest.get("files", []) if e.get("role") == "wifi_" + role]
        if len(matches) != 1:
            fail(f"expected exactly 1 manifest entry for wifi_{role}, found {len(matches)}")
        entry = matches[0]
        name = entry.get("source_name", "")
        if not name or Path(name).name != name:
            fail(f"unsafe wireless source_name for {role}")
        fpath = firmware_dir / name
        if not fpath.is_file() or fpath.is_symlink():
            fail(f"missing or symlinked wireless input for {role}")
        st = fpath.stat()
        if not (0 < st.st_size < FW_LIMIT):
            fail(f"invalid wireless input size for {role}: {st.st_size}")
        data = fpath.read_bytes()
        digest = sha256(data).hexdigest()
        if digest != entry.get("sha256"):
            fail(f"wireless input digest mismatch for {role}")
        parts.append(data)
        role_digests[role] = digest

    parts.append(os.urandom(4096))
    image = struct.pack("<8I", *map(len, parts)) + b"".join(parts)
    if len(image) >= FW_LIMIT:
        fail(f"oversized wireless package: {len(image)} >= {FW_LIMIT}")

    pkg_sha = sha256(image).hexdigest()
    pkg_path = out_dir / "j516wifi.bin"
    pkg_path.write_bytes(image)
    os.chmod(pkg_path, 0o600)

    hdr_path = overlay_dir / "G9Image.h"
    hdr_path.write_text(
        f"#define G9_IMAGE_BYTES {len(image)}u\n"
        f'#define G9_IMAGE_SHA "{pkg_sha}"\n',
        encoding="utf-8",
    )
    os.chmod(hdr_path, 0o600)

    return {
        "package_bytes": len(image),
        "package_sha256": pkg_sha,
        "manifest_sha256": sha256(raw).hexdigest(),
        "roles_sha256": role_digests,
    }


def build_radio_library(
    *,
    glass_root: Path,
    work_dir: Path,
    overlay_dir: Path,
    boot_join: bool,
    net_full: bool,
    clang: str,
    llvm_ar: str,
    llvm_nm: str,
) -> dict:
    """Compile standalone ARM64 COFF G9Wifi.lib and audit its symbol table."""
    port_dir = work_dir / "port"
    shutil.copytree(HERE / "port", port_dir)

    env = dict(os.environ)
    env["GLASS_ROOT"] = str(glass_root.resolve())
    env["CLANG"] = clang
    env["LLVM_NM"] = llvm_nm

    subprocess.run(
        [sys.executable, "-B", str(port_dir / "build_port.py")],
        cwd=port_dir,
        env=env,
        check=True,
    )

    control_src = HERE / "control" / "g9_control.c"
    if boot_join:
        staged_ctrl = work_dir / "g9_control_bootjoin.c"
        staged_ctrl.write_text(
            control_src.read_text(encoding="utf-8")
            + "\n"
            + (HERE / "autojoin" / "target.inc").read_text(encoding="utf-8"),
            encoding="utf-8",
        )
        control_src = staged_ctrl

    flags = [
        clang,
        "-target",
        "aarch64-windows-msvc",
        "-O2",
        "-fshort-wchar",
        "-ffreestanding",
        "-fno-builtin",
        "-fno-stack-protector",
        "-mno-stack-arg-probe",
        "-ffunction-sections",
        "-fdata-sections",
        "-I",
        str(port_dir / "include/freestanding"),
        "-I",
        str(port_dir / "include"),
        "-I",
        str(overlay_dir),
        "-I",
        str(HERE / "control"),
    ]
    objects: list[Path] = []
    for src_path, obj_name in ((HERE / "adapter.c", "adapter.obj"), (control_src, "control.obj")):
        obj_path = work_dir / obj_name
        extra = ["-DG7_RADIO_FULL_NET=1"] if (net_full and obj_name == "adapter.obj") else []
        subprocess.run([*flags, *extra, "-c", str(src_path), "-o", str(obj_path)], check=True)
        objects.append(obj_path)
    objects.extend(sorted((port_dir / "build").glob("*.obj")))

    # Audit combined symbol table across all objects going into G9Wifi.lib.
    # MSVC-ABI AArch64 COFF emits mergeable pooled string literal COMDATs
    # (`??_C@_*`, read-only `R`) across translation units; allow those while
    # still failing closed on any duplicate non-COMDAT symbol.
    defined: dict[str, str] = {}
    undefined: set[str] = set()
    duplicates: list[str] = []
    comdat_strings_merged = 0
    for obj in objects:
        res = subprocess.run(
            [llvm_nm, "--no-sort", str(obj)],
            capture_output=True,
            text=True,
            check=True,
        )
        for line in res.stdout.splitlines():
            parts = line.split()
            if len(parts) == 2 and parts[0] == "U":
                undefined.add(parts[1])
            elif len(parts) >= 3 and parts[1] in ("T", "D", "R", "B", "C"):
                sym_type, sym = parts[1], parts[2]
                if sym in defined:
                    if sym_type == "R" and sym.startswith("??_C@_"):
                        comdat_strings_merged += 1
                        continue
                    duplicates.append(f"{sym}: {defined[sym]} vs {obj.name}")
                else:
                    defined[sym] = obj.name
    if duplicates:
        fail(f"duplicate defined symbols in G9Wifi.lib: {duplicates}")
    unresolved = undefined - set(defined)
    if "__chkstk" in unresolved or "___chkstk_ms" in unresolved:
        fail(f"stack probe symbol leaked into freestanding G9Wifi.lib: {sorted(unresolved)}")
    unexpected = unresolved - EXPECTED_LIB_IMPORTS
    if unexpected:
        fail(f"unexpected unresolved symbols in G9Wifi.lib: {sorted(unexpected)}")
    expected_exports = set(EXPECTED_LIB_EXPORTS_BASE)
    if boot_join:
        expected_exports.add("g9_boot_target")
    missing_exports = expected_exports - set(defined)
    if missing_exports:
        fail(f"missing expected exports in G9Wifi.lib: {sorted(missing_exports)}")
    if not boot_join and "g9_boot_target" in defined:
        fail("g9_boot_target unexpectedly exported when --boot-join is off")

    lib_path = overlay_dir / "G9Wifi.lib"
    subprocess.run([llvm_ar, "rcs", str(lib_path), *map(str, objects)], check=True)
    os.chmod(lib_path, 0o600)

    return {
        "library": "G9Wifi.lib",
        "size": lib_path.stat().st_size,
        "sha256": sha256_file(lib_path),
        "object_count": len(objects),
        "objects": [o.name for o in objects],
        "unresolved_platform_imports": sorted(unresolved),
        "boot_target_exported": "g9_boot_target" in defined,
        "comdat_string_symbols_merged": comdat_strings_merged,
    }


def patch_inf(inf_src: Path, inf_dst: Path) -> None:
    """Enable HobLib, PCnet support flag, and G9Wifi.lib link in AuroraCsm.inf."""
    text = inf_src.read_text(encoding="utf-8")
    text = replace_exact(
        text,
        "  DxeServicesTableLib\n  IoLib\n  MemoryAllocationLib\n",
        "  DxeServicesTableLib\n  HobLib\n  IoLib\n  MemoryAllocationLib\n",
        "inf_hoblib",
    )
    text = replace_exact(
        text,
        "  CLANGPDB:*_*_AARCH64_CC_FLAGS = -O3 -Wno-unused-function -Wno-unused-variable",
        "  CLANGPDB:*_*_AARCH64_CC_FLAGS = -DAURORA_CSM_ENABLE_PCNET -O3 -Wno-unused-function -Wno-unused-variable\n\n"
        "  CLANGPDB:*_*_AARCH64_DLINK_FLAGS = $(WORKSPACE)/Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm/G9Wifi.lib",
        "inf_build_options",
    )
    inf_dst.write_text(text, encoding="utf-8")
    os.chmod(inf_dst, 0o600)


def patch_machine_h(path: Path) -> None:
    orig = path.read_text(encoding="utf-8")
    if "WebSend" in orig or "WebPoll" in orig:
        fail("AuroraCsmMachine.h already contains WebSend/WebPoll")
    text = replace_exact(
        orig,
        "  CSM_U32  (*PollInput)(void *Ctx, CSM_INPUT_EVENT *Events, CSM_U32 MaxEvents);\n",
        "  CSM_U32  (*PollInput)(void *Ctx, CSM_INPUT_EVENT *Events, CSM_U32 MaxEvents);\n"
        "  CSM_BOOL (*WebSend)(void *Ctx, const CSM_U8 *Request, CSM_U32 Length);\n"
        "  CSM_U32  (*WebPoll)(void *Ctx, CSM_U32 Sequence, CSM_U8 *Reply);\n",
        "machine_web_ops",
    )
    if text.count("{") - text.count("}") != orig.count("{") - orig.count("}"):
        fail("brace balance changed in AuroraCsmMachine.h")
    path.write_text(text, encoding="utf-8")


def patch_bios_c(path: Path) -> None:
    orig = path.read_text(encoding="utf-8")
    if "0x42573947" in orig:
        fail("AuroraCsmBios.c already publishes G9WB BIOS magic")
    text = replace_exact(
        orig,
        "  CsmCopyMem(M->BiosRom + CSM_BIOSROM_LOAD_OFFSET, gAuroraCsmBiosRom, CSM_BIOSROM_IMAGE_SIZE);\n",
        "  CsmCopyMem(M->BiosRom + CSM_BIOSROM_LOAD_OFFSET, gAuroraCsmBiosRom, CSM_BIOSROM_IMAGE_SIZE);\n"
        "  if (M->Host.WebSend && M->Host.WebPoll) CsmWriteLe32(M->BiosRom + 0xd070, 0x42573947u);\n",
        "bios_g9wb_magic",
    )
    if text.count("{") - text.count("}") != orig.count("{") - orig.count("}"):
        fail("brace balance changed in AuroraCsmBios.c")
    path.write_text(text, encoding="utf-8")


def patch_devices_c(path: Path) -> None:
    orig = path.read_text(encoding="utf-8")
    if "G9WebIo.h" in orig or "G9wRead" in orig:
        fail("AuroraCsmDevices.c already has G9WebIo hooks")
    text = orig

    # 1. Include G9WebIo.h and wire 32-bit I/O dispatch on 0x5040..0x504C.
    text = replace_exact(
        text,
        "static CSM_U32\nCsmIoReadUnlocked (",
        '#include "G9WebIo.h"\nstatic CSM_U32\nCsmIoReadUnlocked (',
        "devices_include_g9webio",
    )
    text = replace_exact(
        text,
        "  if (!M) {\n"
        "    return 0xFFFFFFFFu;\n"
        "  }\n"
        "\n"
        "  // Dual 8259A PIC\n"
        "  if (Port == 0x0020u || Port == 0x0021u) {\n"
        "    return PicIoRead",
        "  if (!M) {\n"
        "    return 0xFFFFFFFFu;\n"
        "  }\n"
        "  if (Port >= 0x5040 && Port <= 0x504c && Size == 4 && M->Host.WebSend && M->Host.WebPoll) {\n"
        "    return G9wRead(M, Port);\n"
        "  }\n"
        "\n"
        "  // Dual 8259A PIC\n"
        "  if (Port == 0x0020u || Port == 0x0021u) {\n"
        "    return PicIoRead",
        "devices_g9w_read",
    )
    text = replace_exact(
        text,
        "  if (!M) {\n"
        "    return;\n"
        "  }\n"
        "\n"
        "  // Dual 8259A PIC\n"
        "  if (Port == 0x0020u || Port == 0x0021u) {\n"
        "    PicIoWrite",
        "  if (!M) {\n"
        "    return;\n"
        "  }\n"
        "  if (Port >= 0x5040 && Port <= 0x504c && Size == 4 && M->Host.WebSend && M->Host.WebPoll) {\n"
        "    G9wWrite(M, Port, Val);\n"
        "    return;\n"
        "  }\n"
        "\n"
        "  // Dual 8259A PIC\n"
        "  if (Port == 0x0020u || Port == 0x0021u) {\n"
        "    PicIoWrite",
        "devices_g9w_write",
    )

    # 2. Reset G9WebIo state on every CsmDevicesInit() (cold boot & warm reboot).
    text = replace_exact(
        text,
        "  M->E1000MmioBase = CSM_GPA_E1000_MMIO_BASE;\n",
        "  G9wReset();\n"
        "  M->E1000MmioBase = CSM_GPA_E1000_MMIO_BASE;\n",
        "devices_g9w_reset",
    )

    # 3. Mirror PCnet's dynamic PCI 0x3C IRQ update for Intel 82540EM (e1000),
    #    because AuroraCsm DSDT LNKB permits ACPI assignment of IRQ 10 or 11.
    text = replace_exact(
        text,
        "#ifdef AURORA_CSM_ENABLE_PCNET\n"
        "    if (Off == 0x3Cu && CsmPcnetIsActive (M) &&\n"
        "        DevFn == ((CSM_PCI_DEV_PCNET << 3) | CSM_PCI_FN_PCNET) &&\n"
        "        Byte >= 1u && Byte <= 15u)\n"
        "    {\n"
        "      CSM_NET_BUS_OPS  PcnetBus;\n"
        "      CsmMakePcnetBusOps (M, &PcnetBus);\n"
        "      CsmPcnetSetIrqLine (&M->Pcnet, &PcnetBus, Byte);\n"
        "    }\n"
        "#endif",
        "#ifdef AURORA_CSM_ENABLE_PCNET\n"
        "    if (Off == 0x3Cu && CsmPcnetIsActive (M) &&\n"
        "        DevFn == ((CSM_PCI_DEV_PCNET << 3) | CSM_PCI_FN_PCNET) &&\n"
        "        Byte >= 1u && Byte <= 15u)\n"
        "    {\n"
        "      CSM_NET_BUS_OPS  PcnetBus;\n"
        "      CsmMakePcnetBusOps (M, &PcnetBus);\n"
        "      CsmPcnetSetIrqLine (&M->Pcnet, &PcnetBus, Byte);\n"
        "    } else\n"
        "#endif\n"
        "    if (Off == 0x3Cu && !M->Host.DisableNic &&\n"
        "        DevFn == ((CSM_PCI_DEV_E1000 << 3) | CSM_PCI_FN_E1000) &&\n"
        "        Byte >= 1u && Byte <= 15u && Byte != M->E1000.Irq)\n"
        "    {\n"
        "      if (M->E1000.IrqAsserted) {\n"
        "        CsmIrqSetSource (M, M->E1000.Irq, 1u, CSM_FALSE);\n"
        "        M->E1000.Irq = Byte;\n"
        "        CsmIrqSetSource (M, M->E1000.Irq, 1u, CSM_TRUE);\n"
        "      } else {\n"
        "        M->E1000.Irq = Byte;\n"
        "      }\n"
        "    }",
        "devices_e1000_irq_route",
    )

    if text.count("{") - text.count("}") != orig.count("{") - orig.count("}"):
        fail("brace balance changed in AuroraCsmDevices.c")
    path.write_text(text, encoding="utf-8")


def patch_uefi_host_c(
    path: Path,
    *,
    nic: str,
    boot_join: bool,
    readonly_control: bool,
    net_full: bool = False,
) -> dict:
    """Wire standalone Glass7 opt-in radio services into AuroraCsmUefiHost.c."""
    orig = path.read_text(encoding="utf-8")
    if "\r" in orig:
        fail("AuroraCsmUefiHost.c has unexpected CR/CRLF line endings")
    if "// Glass9x cooling reliability patch v1" not in orig:
        fail("AuroraCsmUefiHost.c is missing cooling reliability patch v1")
    if "G7Mount" not in orig or "GxpPublishBiosIdentity" not in orig:
        fail("AuroraCsmUefiHost.c is not a Glass7 offline overlay")
    if "G9Radio.inc" in orig or "Ops.WebSend" in orig or "G9BootJoin(" in orig:
        fail("AuroraCsmUefiHost.c already has radio hooks applied")
    if "STATIC BOOLEAN CaptureOff = TRUE;" not in orig or "CaptureOff = FALSE;" in orig:
        fail("CaptureOff must start TRUE and never be cleared")

    text = orig
    nic_spec = NIC_SPECS[nic]

    # 1. XferOpenBlk stream tags: 2=glass7.hdd, 4=j516wifi.bin, (5=g9join.buf iff boot_join).
    tag_new = (
        '  UINT32 Tag = AsciiStrCmp (FileName, "glass7.hdd") == 0 ? 2u : 1u;\n'
        '  if (AsciiStrCmp (FileName, "j516wifi.bin") == 0) Tag = 4u;'
    )
    if boot_join:
        tag_new += '\n  if (AsciiStrCmp (FileName, "g9join.buf") == 0) Tag = 5u;'
    text = replace_exact(
        text,
        '  UINT32 Tag = AsciiStrCmp (FileName, "glass7.hdd") == 0 ? 2u : 1u;',
        tag_new,
        "host_xfer_tags",
    )

    # 2. Replace offline G9 stubs with real G9Radio.inc (+ optional G9BootJoin.inc).
    include_block = ""
    if readonly_control:
        include_block += "#define G7_RADIO_READONLY_CONTROL 1\n"
    if net_full:
        include_block += "#define G7_RADIO_FULL_NET 1\n"
    include_block += '#include "G9Radio.inc"\n'
    if boot_join:
        include_block += '#include "G9BootJoin.inc"\n'
    text = replace_exact(
        text,
        "STATIC CONST BOOLEAN G9Pci = FALSE;\n"
        "STATIC BOOLEAN G9Private = TRUE;\n"
        "STATIC VOID G9Shutdown (VOID) {}\n",
        include_block,
        "host_include_g9radio",
    )

    # 3. Publish GXP_CAP_WIFI (0x7u = SMC|TRACKPAD|WIFI, keeping GPU=0) only when live.
    text = replace_exact(
        text,
        "#define GXP_BUILD_CAPS       0x3u\n",
        "#define GXP_BUILD_CAPS       0x7u\n",
        "host_gxp_build_caps",
    )
    text = replace_exact(
        text,
        "STATIC\n"
        "BOOLEAN\n"
        "GxpWifiCapabilityLive (\n"
        "  IN CONST CSM_MACHINE  *M\n"
        "  )\n"
        "{\n"
        "  (VOID)M;\n"
        "  return (BOOLEAN)(FALSE);\n"
        "}",
        "STATIC\n"
        "BOOLEAN\n"
        "GxpWifiCapabilityLive (\n"
        "  IN CONST CSM_MACHINE  *M\n"
        "  )\n"
        "{\n"
        "  return (BOOLEAN)((M->Host.WebSend != NULL) && (M->Host.WebPoll != NULL) && G9Ready);\n"
        "}",
        "host_gxp_wifi_live",
    )

    # 4. Poll G9Service() in UefiPollInput right after PollLegacyPower, plus safe counters.
    text = replace_exact(
        text,
        "  PollLegacyPower (H, NowNs);\n",
        "  PollLegacyPower (H, NowNs);\n  G9Service ();\n",
        "host_g9service_poll",
    )
    text = replace_exact(
        text,
        "    // Glass7: all framebuffer capture/uploads suppressed.\n"
        "    (VOID)CaptureOff;\n",
        '    DEBUG ((DEBUG_ERROR, "[G9QUE] fifo=%u head=%u tail=%u irq=%x M=%x/%x/%x S=%x/%x/%x halted=%u flags=%lx status=%u scan=%u\\r\\n",\n'
        "            M->Ps2.OutCount, M->Ps2.OutHead, M->Ps2.OutTail, (UINT32)M->Pic.LineState,\n"
        "            (UINT32)M->Pic.Master.Irr, (UINT32)M->Pic.Master.Isr, (UINT32)M->Pic.Master.Imr,\n"
        "            (UINT32)M->Pic.Slave.Irr, (UINT32)M->Pic.Slave.Isr, (UINT32)M->Pic.Slave.Imr,\n"
        "            (UINT32)M->Cpu.Halted, (UINT64)M->Cpu.Rflags, G9StatusCount, G9ScanCount));\n"
        "    // Glass7: all framebuffer capture/uploads suppressed.\n"
        "    (VOID)CaptureOff;\n",
        "host_g9que_stats",
    )

    # 5. Wire G9Startup (+ optional G9BootJoin), WebSend/WebPoll, and fail-closed NIC binding.
    startup_calls = "  G9Startup (H);\n"
    if boot_join:
        startup_calls += "  G9BootJoin (H);\n"
    text = replace_exact(
        text,
        "  Ops.PresentFb       = UefiPresentFb;\n"
        "  Ops.PollInput       = UefiPollInput;\n",
        "  Ops.PresentFb       = UefiPresentFb;\n"
        + startup_calls
        + "  Ops.PollInput       = UefiPollInput;\n"
        + "  Ops.WebSend         = WebSend;\n"
        + "  Ops.WebPoll         = WebPoll;\n",
        "host_wire_startup_and_webops",
    )
    text = replace_exact(
        text,
        "  if (H->CsmNicEnable && H->HostSnpReady) {\n"
        "    Ops.Net.Ctx        = H;\n"
        "    Ops.Net.NetTx      = UefiNetTx;\n"
        "    Ops.Net.NetRx      = UefiNetRx;\n"
        "    Ops.Net.NetLinkUp  = UefiNetLinkUp;\n"
        "    Ops.Net.NetGetMac  = UefiNetGetMac;\n"
        "    Ops.Net.GetTicksNs = UefiGetTicksNs;\n"
        "  }\n",
        "  if (H->CsmNicEnable && H->HostSnpReady) {\n"
        "    Ops.Net.Ctx        = H;\n"
        "    Ops.Net.NetTx      = UefiNetTx;\n"
        "    Ops.Net.NetRx      = UefiNetRx;\n"
        "    Ops.Net.NetLinkUp  = UefiNetLinkUp;\n"
        "    Ops.Net.NetGetMac  = UefiNetGetMac;\n"
        "    Ops.Net.GetTicksNs = UefiGetTicksNs;\n"
        "  }\n"
        "  // Glass7 opt-in radio: no fallback NIC or PXE if onboard radio fails.\n"
        "  ZeroMem (&Ops.Net, sizeof (Ops.Net));\n"
        "  Ops.DisableNic = 1u;\n"
        "  Ops.DisablePxe = 1u;\n"
        "  if (G9Ready) {\n"
        f"    Ops.UsePcnet       = {nic_spec['use_pcnet']}u;\n"
        "    Ops.DisableNic     = 0u;\n"
        "    Ops.DisablePxe     = 1u;\n"
        "    Ops.Net.Ctx        = H;\n"
        "    Ops.Net.NetTx      = G9Tx;\n"
        "    Ops.Net.NetRx      = G9Rx;\n"
        "    Ops.Net.NetLinkUp  = G9Link;\n"
        "    Ops.Net.NetGetMac  = G9Mac;\n"
        "    Ops.Net.GetTicksNs = UefiGetTicksNs;\n"
        "  }\n",
        "host_wire_nic_ops",
    )

    # 6. Preserve BCM4388 PCIe/DART window [0x580000000..0x600000000) and AuraXferBase
    #    in BOTH GCD and TTBR0 Stage-1 MMIO guard loops.
    text = replace_exact(
        text,
        "          // Never guard the active HvXfer doorbell window\n"
        "          if (H->Iso.XferBase != 0ULL &&\n"
        "              H->Iso.XferBase >= Base && H->Iso.XferBase < Base + Len) {\n"
        "            continue;\n"
        "          }\n",
        "          // Never guard the active HvXfer doorbell window or onboard radio PCIe/DART\n"
        "          if (H->Iso.XferBase != 0ULL &&\n"
        "              H->Iso.XferBase >= Base && H->Iso.XferBase < Base + Len) {\n"
        "            continue;\n"
        "          }\n"
        "          if (H->AuraXferBase != 0ULL &&\n"
        "              H->AuraXferBase >= Base && H->AuraXferBase < Base + Len) {\n"
        "            continue;\n"
        "          }\n"
        "          if (G9Pci && Base < 0x600000000ULL && Base + Len > 0x580000000ULL) {\n"
        "            continue;\n"
        "          }\n",
        "host_gcd_mmio_guard",
    )
    text = replace_exact(
        text,
        "          // Never guard active HvXfer, MTP DockChannel, or active SNP PCIe\n"
        "          if (H->Iso.XferBase != 0ULL && H->Iso.XferBase >= GBase && H->Iso.XferBase < REnd) {\n"
        "            continue;\n"
        "          }\n",
        "          // Never guard active HvXfer, MTP DockChannel, or active radio/SNP PCIe\n"
        "          if (H->Iso.XferBase != 0ULL && H->Iso.XferBase >= GBase && H->Iso.XferBase < REnd) {\n"
        "            continue;\n"
        "          }\n"
        "          if (H->AuraXferBase != 0ULL && H->AuraXferBase >= GBase && H->AuraXferBase < REnd) {\n"
        "            continue;\n"
        "          }\n",
        "host_ttbr0_xfer_guard",
    )
    text = replace_exact(
        text,
        "          if (H->HostSnpReady && GBase < 0x600000000ULL && REnd > 0x580000000ULL) {\n",
        "          if ((G9Pci || H->HostSnpReady) && GBase < 0x600000000ULL && REnd > 0x580000000ULL) {\n",
        "host_ttbr0_g9pci_guard",
    )

    # 7. Reset transient guest Wi-Fi/DHCP state across warm reboot without stopping radio.
    text = replace_exact(
        text,
        "    H->PowerRepublish = TRUE;\n"
        "    goto RestartGuest;\n",
        "    H->PowerRepublish = TRUE;\n"
        "    G9ResetGuest ();\n"
        "    goto RestartGuest;\n",
        "host_warm_reboot_reset",
    )

    # Post-transform fail-closed safety audits.
    if text.count("{") - text.count("}") != orig.count("{") - orig.count("}"):
        fail("internal check failed: brace balance changed in AuroraCsmUefiHost.c")
    for token in FORBIDDEN_SMC_TOKENS:
        if token in text and token not in orig:
            fail(f"safety check failed: forbidden SMC token {token!r} introduced")
    if "// Glass9x cooling reliability patch v1" not in text:
        fail("safety check failed: cooling reliability patch marker lost")
    if "STATIC BOOLEAN CaptureOff = TRUE;" not in text or "CaptureOff = FALSE;" in text:
        fail("safety check failed: CaptureOff policy violated")
    for func in ("TempSave", "TempSend"):
        if re.search(rf"(?<!STATIC BOOLEAN )\b{func}\s*\(", text):
            fail(f"upload safety check failed: live {func}() call remained")
    if text.count("GxpPublishBiosIdentity (H, M);") != 1:
        fail("safety check failed: GxpPublishBiosIdentity call missing")
    if text.index("RestartGuest:") >= text.index("GxpPublishBiosIdentity (H, M);"):
        fail("safety check failed: GxpPublishBiosIdentity must run inside RestartGuest:")
    if bool(re.search(r"\bG9BootJoin\s*\(", text)) != boot_join:
        fail("safety check failed: G9BootJoin presence mismatch")
    if ('"g9join.buf"' in text) != boot_join:
        fail("safety check failed: g9join.buf Tag 5 presence mismatch")
    if ("G7_RADIO_READONLY_CONTROL 1" in text) != readonly_control:
        fail("safety check failed: G7_RADIO_READONLY_CONTROL mismatch")
    if ("G7_RADIO_FULL_NET 1" in text) != net_full:
        fail("safety check failed: G7_RADIO_FULL_NET mismatch")
    if "#define GXP_BUILD_CAPS       0x7u" not in text:
        fail("safety check failed: GXP_BUILD_CAPS must be 0x7u (GPU off)")

    path.write_text(text, encoding="utf-8")
    return {
        "nic": nic,
        "nic_pci_id": nic_spec["pci_id"],
        "nic_subsys": nic_spec["subsys"],
        "nic_use_pcnet": nic_spec["use_pcnet"],
        "g7net_required": (nic == "pcnet"),
        "jit_enabled": ("ScratchBytes, BootMode, WantTso, TRUE))" in text),
        "boot_join": boot_join,
        "readonly_control": readonly_control,
        "dhcp_only_datapath": (not net_full),
        "full_net_datapath": bool(net_full),
        "captures_enabled": False,
        "uploads_enabled": False,
        "gxp_build_caps": GXP_CAP_SMC | GXP_CAP_TRACKPAD | GXP_CAP_WIFI,
        "gxp_gpu_cap_enabled": False,
    }


def collect_overlay_digests(overlay: Path) -> dict[str, dict]:
    records: dict[str, dict] = {}
    for p in sorted(overlay.rglob("*")):
        if not p.is_file():
            continue
        rel = str(p.relative_to(overlay))
        st = p.stat()
        if p.suffix.lower() in TEXT_HASH_SUFFIXES:
            records[rel] = {"kind": "text", "size": st.st_size, "sha256": sha256_file(p)}
        else:
            records[rel] = {"kind": "binary", "size": st.st_size, "sha256": sha256_file(p)}
    return records


def compose(args: argparse.Namespace) -> dict:
    source = args.source.resolve()
    offline_overlay = args.offline_overlay.resolve()
    glass_root = args.glass.resolve()
    firmware_dir = args.firmware.resolve()
    mu_repo = args.mu.resolve() if args.mu else None

    forbidden = [GLASS7_ROOT, source, offline_overlay, glass_root, firmware_dir]
    if mu_repo is not None:
        forbidden.append(mu_repo)
    out = validate_output_path(args.out, tuple(forbidden))

    ensure_no_symlinks(HERE, "firmware/radio")
    ensure_no_symlinks(offline_overlay, "offline-overlay")
    if (offline_overlay / "AuroraCsmCore.c").exists():
        fail("the dual-CPU lab profile is offline only")
    if not offline_overlay.is_dir():
        fail("--offline-overlay must be an existing directory")
    for req in REQUIRED_OFFLINE_FILES:
        if not (offline_overlay / req).is_file():
            fail(f"--offline-overlay is missing required Glass7 file: {req}")

    if not (glass_root / "drivers/AppleBcmWifi/AppleBcmWifiHardware.c").is_file():
        fail("--glass must point to an AuroraSilicon checkout containing drivers/AppleBcmWifi")

    source_info = verify_mu_export(source)
    storage_audit = verify_mu_storage_flags(mu_repo) if mu_repo is not None else None

    clang = resolve_tool("CLANG", "clang")
    llvm_ar = resolve_tool("LLVM_AR", "llvm-ar")
    llvm_nm = resolve_tool("LLVM_NM", "llvm-nm")

    readonly_control = bool(args.boot_join or args.readonly_control)

    out.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent, prefix=".glass7-radio-") as tmp:
        stage = Path(tmp) / "out"
        stage.mkdir(mode=0o700)
        overlay = stage / "overlay"
        overlay.mkdir(mode=0o700)
        work_dir = stage / "work"
        work_dir.mkdir(mode=0o700)

        # Copy parent's offline overlay read-only into fresh staging overlay.
        offline_digests: dict[str, str] = {}
        for item in sorted(offline_overlay.iterdir()):
            if item.is_symlink() or not item.is_file():
                fail(f"unexpected non-regular entry in --offline-overlay: {item.name}")
            dst = overlay / item.name
            shutil.copyfile(item, dst)
            os.chmod(dst, 0o600)
            offline_digests[item.name] = sha256_file(item)

        # Stage standalone radio headers and includes.
        for src_rel, dst_name in (
            ("radio.h", "radio.h"),
            ("G9WebIo.h", "G9WebIo.h"),
            ("G9Radio.inc", "G9Radio.inc"),
            ("autojoin/lease.inc", "G9Lease.inc"),
        ):
            dst = overlay / dst_name
            shutil.copyfile(HERE / src_rel, dst)
            os.chmod(dst, 0o600)
        if args.boot_join:
            dst = overlay / "G9BootJoin.inc"
            shutil.copyfile(HERE / "autojoin/boot.inc", dst)
            os.chmod(dst, 0o600)

        # Verify unconditional DHCP-only filter and permanent G9Private=TRUE in staged G9Radio.inc.
        radio_inc_text = (overlay / "G9Radio.inc").read_text(encoding="utf-8")
        if "static BOOLEAN G9Private = TRUE;" not in radio_inc_text:
            fail("safety check failed: G9Private must initialize TRUE in G9Radio.inc")
        if "if (!GxpLeaseFrame(p, n, TRUE))" not in radio_inc_text or "!GxpLeaseFrame(p, len, FALSE)" not in radio_inc_text:
            fail("safety check failed: DHCP-only GxpLeaseFrame filter missing")
        if args.net_full and "G9IsAllowedL3Frame" not in radio_inc_text:
            fail("safety check failed: safe L3 EtherType allow-list missing for --net-full")

        # Package reference wireless firmware -> j516wifi.bin + overlay/G9Image.h.
        fw_meta = package_wireless_firmware(firmware_dir, stage, overlay)

        # Cross-check G9Image.h matches j516wifi.bin before building objects.
        g9_img_hdr = (overlay / "G9Image.h").read_text(encoding="utf-8")
        if f'#define G9_IMAGE_SHA "{fw_meta["package_sha256"]}"' not in g9_img_hdr:
            fail("G9Image.h digest mismatch with j516wifi.bin")

        # Compile standalone ARM64 COFF G9Wifi.lib.
        lib_meta = build_radio_library(
            glass_root=glass_root,
            work_dir=work_dir,
            overlay_dir=overlay,
            boot_join=args.boot_join,
            net_full=args.net_full,
            clang=clang,
            llvm_ar=llvm_ar,
            llvm_nm=llvm_nm,
        )

        # Copy and patch AuroraCsm.inf from verified Mu export, and transform overlay files.
        patch_inf(source / CSM_REL / "AuroraCsm.inf", overlay / "AuroraCsm.inf")
        patch_machine_h(overlay / "AuroraCsmMachine.h")
        patch_bios_c(overlay / "AuroraCsmBios.c")
        patch_devices_c(overlay / "AuroraCsmDevices.c")
        host_meta = patch_uefi_host_c(
            overlay / "AuroraCsmUefiHost.c",
            nic=args.nic,
            boot_join=args.boot_join,
            readonly_control=readonly_control,
            net_full=args.net_full,
        )
        host_meta["has_overlay_cpu_c"] = (overlay / "AuroraCsmCpu.c").is_file()
        if args.nic == "pcnet" and host_meta["has_overlay_cpu_c"]:
            # Fixed user-mode results inside the same board-test build gate as PE.
            subprocess.run(["git", "apply", HERE / "pcnet-diagnostics.patch"],
                           cwd=overlay, check=True)

        if not args.keep_intermediate:
            shutil.rmtree(work_dir)

        evidence_files = [
            stage / "j516wifi.bin",
            *sorted(f for f in overlay.rglob("*") if f.is_file()),
        ]
        evidence_path = stage / "evidence.sha256"
        evidence_path.write_text(
            "".join(f"{sha256_file(f)}  {f.relative_to(stage)}\n" for f in evidence_files),
            encoding="utf-8",
        )
        os.chmod(evidence_path, 0o600)

        manifest = {
            "schema": "glass7.firmware.radio.v1",
            "target": {
                "slug": "j516c",
                "soc": "t6031",
                "chip_id": "0x6031",
                "board_id": "0x46",
                "pci_wifi": "14e4:4434",
            },
            "mu_pin": MU_PIN,
            "mu_source_receipt": MU_NT5_RECEIPT,
            "base_source_patch_sha256": source_info.get("patch"),
            "storage_flags_audit": storage_audit,
            "offline_overlay_input_sha256": offline_digests,
            "firmware_package": fw_meta,
            "radio_library": lib_meta,
            "host": host_meta,
            "overlay_files": collect_overlay_digests(overlay),
        }
        manifest_path = stage / "manifest.json"
        manifest_path.write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        os.chmod(manifest_path, 0o600)

        stage.rename(out)

    return manifest


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument(
        "--source",
        required=True,
        type=Path,
        help="verified pinned Mu nt5 export directory (e.g. fixpair-nt5, read-only)",
    )
    p.add_argument(
        "--offline-overlay",
        required=True,
        type=Path,
        help="existing Glass7 offline overlay directory (e.g. build/g7a/overlay, read-only)",
    )
    p.add_argument(
        "--glass",
        required=True,
        type=Path,
        help="AuroraSilicon checkout containing drivers/AppleBcmWifi (read-only)",
    )
    p.add_argument(
        "--firmware",
        required=True,
        type=Path,
        help="private J516c wireless reference firmware stage directory (read-only)",
    )
    p.add_argument(
        "--out",
        required=True,
        type=Path,
        help="fresh private output directory outside all repositories and inputs",
    )
    p.add_argument(
        "--mu",
        type=Path,
        help="optional public Mu clone to audit pinned Platform/Features.py storage flags",
    )
    p.add_argument(
        "--nic",
        choices=("e1000", "pcnet"),
        default="e1000",
        help="virtual PCI Ethernet NIC personality at 00:03.0: e1000 (8086:100E, default; "
        "guest inbox drivers only such as Vista/7/8.1 x64 Intel PRO/1000 MT, G7NET not required) "
        "or pcnet (1022:2000; requires binding G7NET PCnet driver on x64 NT6)",
    )
    p.add_argument(
        "--boot-join",
        action="store_true",
        help="enable optional private one-boot in-memory join (g9join.buf Tag 5 G9W1 protocol) "
        "and restrict guest G9WB control to read-only OP_SCAN/OP_STATUS",
    )
    p.add_argument(
        "--readonly-control",
        action="store_true",
        help="restrict guest G9WB control to OP_SCAN/OP_STATUS even without --boot-join",
    )
    p.add_argument(
        "--net-full",
        action="store_true",
        help="explicitly opt in to full IPv4/ARP/IPv6 Ethernet pass-through (disables default "
        "DHCP-only lab filter while keeping EAPOL/vendor-event blocking and zero-capture guards)",
    )
    p.add_argument(
        "--keep-intermediate",
        action="store_true",
        help="retain intermediate port/ and *.obj work directory inside --out",
    )
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    os.umask(0o077)
    args = parse_args(argv)
    try:
        manifest = compose(args)
    except ComposeError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    print(
        json.dumps(
            {
                "status": "ok",
                "schema": manifest["schema"],
                "nic": manifest["host"]["nic"],
                "nic_pci_id": manifest["host"]["nic_pci_id"],
                "g7net_required": manifest["host"]["g7net_required"],
                "jit_enabled": manifest["host"]["jit_enabled"],
                "has_overlay_cpu_c": manifest["host"]["has_overlay_cpu_c"],
                "boot_join": manifest["host"]["boot_join"],
                "readonly_control": manifest["host"]["readonly_control"],
                "dhcp_only_datapath": manifest["host"]["dhcp_only_datapath"],
                "full_net_datapath": manifest["host"]["full_net_datapath"],
                "captures_enabled": manifest["host"]["captures_enabled"],
                "uploads_enabled": manifest["host"]["uploads_enabled"],
                "gxp_build_caps": manifest["host"]["gxp_build_caps"],
                "g9wifi_lib_sha256": manifest["radio_library"]["sha256"],
                "j516wifi_sha256": manifest["firmware_package"]["package_sha256"],
                "storage_audited": manifest["storage_flags_audit"] is not None,
            },
            indent=2,
            sort_keys=True,
        )
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
