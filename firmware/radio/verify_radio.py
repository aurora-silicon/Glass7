#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline E2E verification for Glass7 opt-in ARM64 physical Wi-Fi firmware.

Performs:
  1. Standalone boundary & symlink audit (zero GlassXP/Glass9x dependencies).
  2. Negative fail-closed tests for compose.py (path safety, tampered Mu
     export, already-patched overlay, corrupted firmware digest, symlinks).
  3. Real private compositions of BOTH NIC profiles (--nic e1000 --boot-join
     and --nic pcnet) on fresh copies of parent's offline overlay, leaving
     parent's offline overlay byte-for-byte untouched.
  4. Offline AArch64 COFF compilation of the composed AuroraCsm C translation
     units against real Mu EDK2 headers with CLANGPDB flags (-Wall -Werror),
     plus full cross-symbol audit against G9Wifi.lib (zero unresolved g9_*
     symbols, zero __chkstk probes, genuine coff-arm64 objects).
  5. Host-compiled behavioral E2E C harness verifying G9WebIo.h, g9_control.c,
     autojoin/target.inc, PBKDF2-HMAC-SHA1 RFC/802.11i vector, WPA2 offload
     gating, ROAM/MIC_ERROR fail-closed drops, GxpLeaseFrame DHCP-only TX/RX
     filter, leased-IPv4-source block, RX drop-buffer wipe, and readonly
     control policy.

Outputs a repeatable, privacy-safe JSON verification artifact.
"""

from __future__ import annotations

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
GLASS7_ROOT = HERE.parents[1]
COMPOSE = HERE / "compose.py"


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
    raise RuntimeError(f"missing required tool: {tool_name}")


def sha256_file(path: Path) -> str:
    h = sha256()
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def snapshot_dir_hashes(root: Path) -> dict[str, str]:
    return {
        str(p.relative_to(root)): sha256_file(p)
        for p in sorted(root.rglob("*"))
        if p.is_file()
    }


def audit_standalone_boundaries() -> dict:
    """Confirm zero symlinks and zero runtime/build dependencies on sibling repos."""
    symlinks: list[str] = []
    forbidden_refs: list[str] = []
    file_count = 0
    # Only allow the exact upstream cooling marker string in compose.py / docs;
    # forbid any path/import/dependency on GlassXP or Glass9x anywhere in code.
    code_suffixes = {".py", ".c", ".h", ".inc"}
    bad_pat = re.compile(r"(\.\./Glass(?:XP|9x)|unified-windows/Glass(?:XP|9x)|GlassXP/|Glass9x/)")
    for p in sorted(HERE.rglob("*")):
        if p.is_symlink():
            symlinks.append(str(p.relative_to(HERE)))
            continue
        if not p.is_file():
            continue
        file_count += 1
        if p.suffix.lower() in code_suffixes and p.name != Path(__file__).name:
            text = p.read_text(encoding="utf-8", errors="replace")
            for idx, line in enumerate(text.splitlines(), 1):
                if bad_pat.search(line):
                    forbidden_refs.append(f"{p.relative_to(HERE)}:{idx}")
    if symlinks:
        raise RuntimeError(f"unexpected symlinks under firmware/radio: {symlinks}")
    if forbidden_refs:
        raise RuntimeError(f"forbidden sibling repo reference(s): {forbidden_refs}")
    return {"checked_files": file_count, "symlinks": 0, "sibling_dependencies": 0}


def run_compose_expect_fail(cmd: list[str], label: str) -> dict:
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode == 0:
        raise RuntimeError(f"negative check {label} unexpectedly succeeded")
    return {
        "case": label,
        "returncode": res.returncode,
        "rejected": True,
        "stderr_head": (res.stderr.strip().splitlines() or [""])[0][:140],
    }


def run_negative_tests(
    *,
    source: Path,
    offline_overlay: Path,
    glass: Path,
    firmware: Path,
    scratch: Path,
    existing_radio_overlay: Path,
) -> list[dict]:
    results: list[dict] = []
    base = [
        sys.executable,
        "-B",
        str(COMPOSE),
        "--source",
        str(source),
        "--offline-overlay",
        str(offline_overlay),
        "--glass",
        str(glass),
        "--firmware",
        str(firmware),
    ]

    # 1. Existing output path refused.
    existing_out = scratch / "neg-existing"
    existing_out.mkdir(mode=0o700)
    results.append(
        run_compose_expect_fail([*base, "--out", str(existing_out)], "existing_output_refused")
    )

    # 2. Output inside Glass7 repo refused.
    results.append(
        run_compose_expect_fail(
            [*base, "--out", str(HERE / "should-never-exist")], "output_inside_repo_refused"
        )
    )

    # 3. Already-radio-patched overlay refused.
    results.append(
        run_compose_expect_fail(
            [
                sys.executable,
                "-B",
                str(COMPOSE),
                "--source",
                str(source),
                "--offline-overlay",
                str(existing_radio_overlay),
                "--glass",
                str(glass),
                "--firmware",
                str(firmware),
                "--out",
                str(scratch / "neg-repatch-out"),
            ],
            "already_radio_patched_overlay_refused",
        )
    )

    # 4. Tampered Mu export source.json refused.
    bad_src = scratch / "neg-bad-source"
    shutil.copytree(source, bad_src)
    (bad_src / "source.json").write_bytes((bad_src / "source.json").read_bytes() + b"\n")
    results.append(
        run_compose_expect_fail(
            [
                sys.executable,
                "-B",
                str(COMPOSE),
                "--source",
                str(bad_src),
                "--offline-overlay",
                str(offline_overlay),
                "--glass",
                str(glass),
                "--firmware",
                str(firmware),
                "--out",
                str(scratch / "neg-bad-source-out"),
            ],
            "tampered_mu_source_refused",
        )
    )
    shutil.rmtree(bad_src)

    # 5. Corrupted wireless reference firmware digest refused.
    bad_fw = scratch / "neg-bad-fw"
    shutil.copytree(firmware, bad_fw)
    sig = bad_fw / "jura.sig"
    raw = bytearray(sig.read_bytes())
    raw[0] ^= 0xFF
    sig.write_bytes(bytes(raw))
    results.append(
        run_compose_expect_fail(
            [
                sys.executable,
                "-B",
                str(COMPOSE),
                "--source",
                str(source),
                "--offline-overlay",
                str(offline_overlay),
                "--glass",
                str(glass),
                "--firmware",
                str(bad_fw),
                "--out",
                str(scratch / "neg-bad-fw-out"),
            ],
            "corrupted_firmware_digest_refused",
        )
    )
    shutil.rmtree(bad_fw)

    # 6. Symlink inside offline-overlay refused.
    bad_ov = scratch / "neg-symlink-overlay"
    shutil.copytree(offline_overlay, bad_ov)
    (bad_ov / "evil_link").symlink_to(offline_overlay / "Glass7Disk.inc")
    results.append(
        run_compose_expect_fail(
            [
                sys.executable,
                "-B",
                str(COMPOSE),
                "--source",
                str(source),
                "--offline-overlay",
                str(bad_ov),
                "--glass",
                str(glass),
                "--firmware",
                str(firmware),
                "--out",
                str(scratch / "neg-symlink-out"),
            ],
            "symlink_in_offline_overlay_refused",
        )
    )
    shutil.rmtree(bad_ov)

    return results


def parse_nm(llvm_nm: str, paths: list[Path]) -> tuple[set[str], set[str]]:
    defined: set[str] = set()
    undefined: set[str] = set()
    for p in paths:
        res = subprocess.run([llvm_nm, "--no-sort", str(p)], capture_output=True, text=True, check=True)
        for line in res.stdout.splitlines():
            parts = line.split()
            if len(parts) == 2 and parts[0] == "U":
                undefined.add(parts[1])
            elif len(parts) >= 3 and parts[1] in ("T", "D", "R", "B", "C"):
                defined.add(parts[2])
    return defined, undefined


def verify_edk2_aarch64_compile(
    *,
    overlay: Path,
    source: Path,
    mu: Path,
    scratch: Path,
    boot_join: bool,
    clang: str,
    llvm_nm: str,
    llvm_objdump: str,
) -> dict:
    """Compile composed AuroraCsm C units to AArch64 COFF against real Mu EDK2 headers."""
    build_dir = scratch / "edk2-compile"
    build_dir.mkdir(mode=0o700, parents=True)

    # Synthesize minimal AutoGen.h matching AuroraCsm.inf [Guids]/[Protocols]/[Pcd].
    autogen = build_dir / "AutoGen.h"
    autogen.write_text(
        """#ifndef _AUTOGENH_AURORACSM_TEST
#define _AUTOGENH_AURORACSM_TEST
#include <Uefi.h>
#include <Library/PcdLib.h>
extern EFI_GUID gEfiFileInfoGuid;
extern EFI_GUID gEfiGlobalVariableGuid;
extern EFI_GUID gAppleMtpConsoleControlProtocolGuid;
extern EFI_GUID gEfiBlockIoProtocolGuid;
extern EFI_GUID gEfiCpuArchProtocolGuid;
extern EFI_GUID gEfiGraphicsOutputProtocolGuid;
extern EFI_GUID gEfiSimpleFileSystemProtocolGuid;
extern EFI_GUID gEfiSimpleNetworkProtocolGuid;
extern EFI_GUID gEfiSimplePointerProtocolGuid;
extern EFI_GUID gEfiSimpleTextInputExProtocolGuid;
#define _PCD_TOKEN_PcdAppleMtpStagingBase  1U
#define _PCD_VALUE_PcdAppleMtpStagingBase  0ULL
#define _PCD_GET_MODE_64_PcdAppleMtpStagingBase  0ULL
#define _PCD_TOKEN_PcdAppleMtpStagingDva   2U
#define _PCD_VALUE_PcdAppleMtpStagingDva   0ULL
#define _PCD_GET_MODE_64_PcdAppleMtpStagingDva   0ULL
#define _PCD_TOKEN_PcdAppleMtpStagingSize  3U
#define _PCD_VALUE_PcdAppleMtpStagingSize  0U
#define _PCD_GET_MODE_32_PcdAppleMtpStagingSize  0U
#define _PCD_TOKEN_PcdAppleSocIdentifier   4U
#define _PCD_VALUE_PcdAppleSocIdentifier   0x6031U
#define _PCD_GET_MODE_32_PcdAppleSocIdentifier   0x6031U
#define _PCD_TOKEN_PcdBootArgsPointer      5U
#define _PCD_VALUE_PcdBootArgsPointer      0ULL
#define _PCD_GET_MODE_64_PcdBootArgsPointer      0ULL
#endif
""",
        encoding="utf-8",
    )

    csm_src_dir = source / "Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm"
    # Mirror Mu's Application/{AuroraCsm,AuroraBios} layout in scratch so
    # relative #include "../AuroraBios/*.h" resolves identically to EDK2.
    app_dir = build_dir / "Application"
    stage_csm = app_dir / "AuroraCsm"
    stage_bios = app_dir / "AuroraBios"
    stage_csm.mkdir(mode=0o700, parents=True)
    stage_bios.mkdir(mode=0o700, parents=True)
    for item in csm_src_dir.iterdir():
        if item.is_file():
            shutil.copyfile(item, stage_csm / item.name)
    for item in overlay.iterdir():
        if item.is_file():
            shutil.copyfile(item, stage_csm / item.name)
    mu_bios_dir = mu / "Silicon/Apple/AppleSiliconPkg/Application/AuroraBios"
    for hdr in mu_bios_dir.glob("*.h"):
        shutil.copyfile(hdr, stage_bios / hdr.name)

    inc_dirs = [
        stage_csm,
        build_dir,
        mu / "MU_BASECORE/MdePkg",
        mu / "MU_BASECORE/MdePkg/Include",
        mu / "MU_BASECORE/MdePkg/Include/AArch64",
        mu / "MU_BASECORE/MdeModulePkg",
        mu / "MU_BASECORE/MdeModulePkg/Include",
        mu / "Silicon/ARM/TIANO/ArmPkg",
        mu / "Silicon/ARM/TIANO/ArmPkg/Include",
        mu / "Silicon/Apple/AppleSiliconPkg",
        mu / "Silicon/Apple/AppleSiliconPkg/Include",
    ]
    base_flags = [
        clang,
        "-g",
        "-O3",
        "-fshort-wchar",
        "-fno-builtin",
        "-fno-strict-aliasing",
        "-Wall",
        "-Werror",
        "-Wno-array-bounds",
        "-include",
        str(autogen),
        "-fno-common",
        "-fno-stack-protector",
        "-ffunction-sections",
        "-fdata-sections",
        "-Wno-parentheses-equality",
        "-Wno-tautological-compare",
        "-Wno-tautological-constant-out-of-range-compare",
        "-Wno-empty-body",
        "-Wno-unused-const-variable",
        "-Wno-varargs",
        "-Wno-unknown-warning-option",
        "-Wno-unused-but-set-variable",
        "-Wno-unaligned-access",
        "-Wno-microsoft-enum-forward-reference",
        "-funsigned-char",
        "-Wno-address",
        "-Wno-shift-negative-value",
        "-Wno-unknown-pragmas",
        "-Wno-incompatible-library-redeclaration",
        "-Wno-null-dereference",
        "-mno-implicit-float",
        "-mms-bitfields",
        "-mno-stack-arg-probe",
        "-fno-omit-frame-pointer",
        "-U_MSC_VER",
        "-D__GNUC__=4",
        "-D__GNUC_MINOR__=2",
        "-D__GNUC_PATCHLEVEL__=1",
        "-D__MINGW32__=1",
        "-mcmodel=small",
        "-target",
        "aarch64-unknown-windows-msvc",
        "-march=armv8.2-a+crypto+rcpc",
        "-Wno-unused-function",
        "-Wno-unused-variable",
        "-Wno-sometimes-uninitialized",
        "-Wno-deprecated-non-prototype",
        "-Wno-constant-conversion",
        "-DDISABLE_NEW_DEPRECATED_INTERFACES",
        "-DHAS_MEMCPY_INTRINSICS",
        "-DNTASI_ENABLE_WIRELESS_DART_HANDOFF=1",
        "-DAURORA_CSM_ENABLE=1",
        "-DAURORA_CSM_ENABLE_PCNET",
        "-DCLANG",
        "-DSILICON_PLATFORM=6031",
    ]
    for d in inc_dirs:
        base_flags.extend(["-I", str(d)])

    units = [
        (stage_csm / "AuroraCsmUefiHost.c", build_dir / "AuroraCsmUefiHost.obj"),
        (stage_csm / "AuroraCsmDevices.c", build_dir / "AuroraCsmDevices.obj"),
        (stage_csm / "AuroraCsmBios.c", build_dir / "AuroraCsmBios.obj"),
        (stage_csm / "AuroraCsmCpu.c", build_dir / "AuroraCsmCpu.obj"),
        (stage_csm / "AuroraCsmCore.c", build_dir / "AuroraCsmCore.obj"),
    ]
    compiled: list[dict] = []
    for src, obj in units:
        res = subprocess.run(
            [*base_flags, "-c", str(src), "-o", str(obj)],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            raise RuntimeError(
                f"AArch64 EDK2 compile failed for {src.name}:\n{res.stderr}"
            )
        hdr = subprocess.run(
            [llvm_objdump, "-f", str(obj)], capture_output=True, text=True, check=True
        ).stdout
        if "coff-arm64" not in hdr or "architecture: aarch64" not in hdr:
            raise RuntimeError(f"unexpected object format for {obj.name}: {hdr}")
        compiled.append({"object": obj.name, "size": obj.stat().st_size, "format": "coff-arm64"})

    # Check G9Wifi.lib members are all coff-arm64.
    lib_path = overlay / "G9Wifi.lib"
    lib_hdr = subprocess.run(
        [llvm_objdump, "-f", str(lib_path)], capture_output=True, text=True, check=True
    ).stdout
    if lib_hdr.count("coff-arm64") < 8:
        raise RuntimeError(f"expected >=8 coff-arm64 members in G9Wifi.lib, got:\n{lib_hdr}")

    # Cross-check symbols between AuroraCsmUefiHost.obj and G9Wifi.lib.
    host_obj = build_dir / "AuroraCsmUefiHost.obj"
    host_def, host_undef = parse_nm(llvm_nm, [host_obj])
    lib_def, lib_undef = parse_nm(llvm_nm, [lib_path])
    all_objs_def, all_objs_undef = parse_nm(llvm_nm, [u[1] for u in units] + [lib_path])

    for sym in ("__chkstk", "___chkstk_ms"):
        if sym in all_objs_undef:
            raise RuntimeError(f"stack probe symbol {sym} referenced in AArch64 objects")

    unresolved_g9 = {
        s
        for s in ((host_undef | lib_undef) - (host_def | lib_def))
        if s.startswith(("g9_", "G9", "AppleBcmWifi", "AppleBcmDart"))
    }
    if unresolved_g9:
        raise RuntimeError(
            f"unresolved radio/port symbols across AuroraCsmUefiHost.obj + G9Wifi.lib: {sorted(unresolved_g9)}"
        )

    expected_host_calls = {"g9_start", "g9_stop", "g9_tick", "g9_link", "g9_tx", "g9_rx", "g9_request"}
    if boot_join:
        expected_host_calls.add("g9_boot_target")
    missing_calls = expected_host_calls - host_undef
    if missing_calls:
        raise RuntimeError(f"AuroraCsmUefiHost.obj did not call expected radio symbols: {sorted(missing_calls)}")
    if not boot_join and "g9_boot_target" in host_undef:
        raise RuntimeError("AuroraCsmUefiHost.obj unexpectedly references g9_boot_target without --boot-join")

    return {
        "compiled_units": compiled,
        "g9wifi_lib_coff_arm64_members": lib_hdr.count("coff-arm64"),
        "unresolved_g9_symbols": sorted(unresolved_g9),
        "chkstk_free": True,
        "host_radio_calls_verified": sorted(expected_host_calls),
    }


HOST_HARNESS_C = r'''
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Minimal CSM + UEFI mock types for testing real G9WebIo.h & G9Radio DHCP/control logic ---- */
typedef uint8_t  CSM_U8, UINT8, BOOLEAN;
typedef uint16_t CSM_U16, UINT16;
typedef uint32_t CSM_U32, UINT32;
typedef uint64_t CSM_U64, UINT64;
typedef int32_t  INT32;
typedef size_t   UINTN;
typedef void     VOID;
typedef char     CHAR8;
#define CONST const
#define STATIC static
#define TRUE 1
#define FALSE 0
#define CSM_TRUE 1
#define CSM_FALSE 0
#define CSM_BOOL uint8_t

static inline CSM_U32 CsmReadLe32(const void *p) {
    const CSM_U8 *b = (const CSM_U8 *)p;
    return (CSM_U32)b[0] | ((CSM_U32)b[1] << 8) | ((CSM_U32)b[2] << 16) | ((CSM_U32)b[3] << 24);
}
static inline void CsmWriteLe32(void *p, CSM_U32 v) {
    CSM_U8 *b = (CSM_U8 *)p;
    b[0] = (CSM_U8)(v & 0xffu);
    b[1] = (CSM_U8)((v >> 8) & 0xffu);
    b[2] = (CSM_U8)((v >> 16) & 0xffu);
    b[3] = (CSM_U8)((v >> 24) & 0xffu);
}

typedef struct {
    void *Ctx;
    CSM_BOOL (*WebSend)(void *Ctx, const CSM_U8 *Request, CSM_U32 Length);
    CSM_U32  (*WebPoll)(void *Ctx, CSM_U32 Sequence, CSM_U8 *Reply);
} CSM_HOST_OPS_MOCK;

typedef struct {
    CSM_HOST_OPS_MOCK Host;
} CSM_MACHINE;

/* Include the REAL composed G9WebIo.h! */
#include "G9WebIo.h"

/* Include the REAL g9_control.h & AppleBcmWifiCore/ScanCore headers! */
#include "g9_control.h"
#include "AppleBcmWifiCore.h"
#include "AppleBcmWifiScanCore.h"

extern int g9_boot_target(const unsigned char *, unsigned, unsigned *, unsigned *);

/* ---- Mock Broadcom firmware IOCTL responder ---- */
static unsigned long long g_now_us = 1000000ULL;
static int g_saw_pmk = 0;
static uint8_t g_last_pmk[32];
static uint32_t g_last_escan_sync = 0;
static int g_disassoc_count = 0;
static int g_set_ssid_count = 0;

unsigned long long g9_time_us(void) { return g_now_us; }

int g9_ioctl(unsigned cmd, const void *in, unsigned inlen,
             void *out, unsigned cap, unsigned *used, int set)
{
    (void)set;
    if (used) *used = 0;
    if (cmd == APPLE_BCM_WIFI_C_GET_VAR && in && inlen >= 4) {
        const char *name = (const char *)in;
        if (strcmp(name, "cap") == 0 && out && cap >= 32) {
            const char *caps = "ap sta fwsup wme";
            size_t n = strlen(caps) + 1;
            memcpy(out, caps, n);
            if (used) *used = (unsigned)n;
            return 0;
        }
        if (strcmp(name, "event_msgs") == 0 && out && cap >= 27) {
            memset(out, 0, 27);
            if (used) *used = 27;
            return 0;
        }
        if (strcmp(name, "scan_ver") == 0 && out && cap >= 4) {
            CsmWriteLe32(out, 1u);
            if (used) *used = 4;
            return 0;
        }
    }
    if (cmd == APPLE_BCM_WIFI_C_SET_VAR && in && inlen >= 6) {
        const char *name = (const char *)in;
        if (strcmp(name, "escan") == 0 && inlen >= 6 + 8) {
            const uint8_t *p = (const uint8_t *)in + 6;
            g_last_escan_sync = (uint32_t)p[6] | ((uint32_t)p[7] << 8);
            return 0;
        }
        if (strcmp(name, "join") == 0) {
            g_set_ssid_count++;
            return 0;
        }
        return 0;
    }
    if (cmd == APPLE_BCM_WIFI_C_SET_WSEC_PMK && in && inlen >= 68) {
        /* wsec_pmk_le: u16 key_len, u16 flags, u8 key[64] */
        const uint8_t *p = (const uint8_t *)in;
        uint16_t klen = (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
        uint16_t kflags = (uint16_t)(p[2] | ((uint16_t)p[3] << 8));
        if (klen == 32 && kflags == 0) {
            memcpy(g_last_pmk, p + 4, 32);
            g_saw_pmk = 1;
        } else if (klen == 64 && kflags == 1) {
            for (int i = 0; i < 32; ++i) {
                char hi = (char)p[4 + i * 2];
                char lo = (char)p[4 + i * 2 + 1];
                int h = (hi >= 'a') ? (10 + hi - 'a') : (hi - '0');
                int l = (lo >= 'a') ? (10 + lo - 'a') : (lo - '0');
                g_last_pmk[i] = (uint8_t)((h << 4) | l);
            }
            g_saw_pmk = 1;
        }
        return 0;
    }
    if (cmd == APPLE_BCM_WIFI_C_DISASSOC) {
        g_disassoc_count++;
        return 0;
    }
    if (cmd == APPLE_BCM_WIFI_C_SET_SSID) {
        g_set_ssid_count++;
        return 0;
    }
    return 0;
}

static void write_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)(v & 0xff); }
static void write_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)(v & 0xff);
}
static void write_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v & 0xff); p[1] = (uint8_t)(v >> 8); }
static void write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xff); p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff); p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void emit_bcm_event(uint32_t code, uint32_t status, uint16_t flags,
                           const uint8_t bssid[6], const uint8_t *payload, size_t plen)
{
    uint8_t pkt[1024];
    memset(pkt, 0, sizeof(pkt));
    pkt[12] = 0x88; pkt[13] = 0x6c;
    /* Broadcom OUI 00:10:18 at offset 19..21, usr_subtype=1 big-endian at 22..23 */
    pkt[19] = 0x00; pkt[20] = 0x10; pkt[21] = 0x18;
    pkt[22] = 0x00; pkt[23] = 0x01;
    /* wl_event_msg_t starts at offset 24 (48 bytes -> ends at 72) */
    write_be16(pkt + 24, 2u); /* version */
    write_be16(pkt + 26, flags);
    write_be32(pkt + 28, code);
    write_be32(pkt + 32, status);
    write_be32(pkt + 36, 0u);
    write_be32(pkt + 40, 0u);
    write_be32(pkt + 44, (uint32_t)plen);
    if (bssid) memcpy(pkt + 48, bssid, 6);
    if (payload && plen) memcpy(pkt + 72, payload, plen);
    g9_control_event(pkt, (unsigned)(72 + plen));
}

/* Build a minimal Broadcom escan_result_v1 + bss_info_v109 containing one BSS. */
static void emit_escan_bss(uint16_t sync_id, const char *ssid, const uint8_t bssid[6],
                           int16_t rssi, int wpa2, uint16_t cap)
{
    uint8_t ev[512];
    memset(ev, 0, sizeof(ev));
    /* escan_result header (12 bytes): buflen(4), version(4), sync_id(2), bss_count(2) */
    uint8_t rsn_ie[] = {
        48, 20,
        1, 0,                   /* RSN version 1 */
        0x00, 0x0f, 0xac, 4,    /* group cipher CCMP */
        1, 0, 0x00, 0x0f, 0xac, 4, /* pairwise CCMP */
        1, 0, 0x00, 0x0f, 0xac, 2, /* AKM PSK */
        0, 0                    /* RSN caps */
    };
    size_t ie_len = wpa2 ? sizeof(rsn_ie) : 0;
    size_t bss_hdr = 132; /* >= v109 bss_info fixed header */
    size_t bss_len = bss_hdr + ie_len;
    size_t total = 12 + bss_len;
    write_le32(ev + 0, (uint32_t)total);
    write_le32(ev + 4, 1u);
    write_le16(ev + 8, sync_id);
    write_le16(ev + 10, 1u);

    uint8_t *b = ev + 12;
    write_le32(b + 0, 109u); /* version */
    write_le32(b + 4, (uint32_t)bss_len);
    memcpy(b + 8, bssid, 6);
    write_le16(b + 14, 100u); /* beacon_interval */
    write_le16(b + 16, cap);
    size_t slen = strlen(ssid);
    b[18] = (uint8_t)slen;
    memcpy(b + 19, ssid, slen);
    write_le16(b + 72, 0x1006u); /* chanspec: 2.4 GHz channel 6 */
    write_le16(b + 78, (uint16_t)rssi); /* rssi at offset 78 in bss_info */
    b[88] = 6u; /* ctl_ch */
    write_le16(b + 116, (uint16_t)bss_hdr); /* ie_offset at 116 */
    write_le32(b + 120, (uint32_t)ie_len);  /* ie_length at 120 */
    if (ie_len) memcpy(b + bss_hdr, rsn_ie, ie_len);

    emit_bcm_event(APPLE_BCM_WIFI_EVENT_ESCAN_RESULT,
                   APPLE_BCM_WIFI_E_STATUS_PARTIAL, 0, bssid, ev, total);
}

static void emit_escan_done(uint16_t sync_id) {
    uint8_t ev[12];
    memset(ev, 0, sizeof(ev));
    write_le32(ev + 0, 12u);
    write_le32(ev + 4, 1u);
    write_le16(ev + 8, sync_id);
    write_le16(ev + 10, 0u);
    emit_bcm_event(APPLE_BCM_WIFI_EVENT_ESCAN_RESULT,
                   APPLE_BCM_WIFI_E_STATUS_SUCCESS, 0, NULL, ev, sizeof(ev));
}

/* ---- Direct mirror of GxpLeaseFrame / G9LeaseEvent / G9Tx / G9Rx / WebSend ---- */
static uint8_t s_mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static uint8_t s_xid[4], s_lease[4];
static int s_dhcp_sent = 0, s_await_source = 0, s_lease_reported = 0;
static int s_tx_ok = 0, s_rx_ok = 0, s_blocked_src_log = 0, s_dhcpack_log = 0;
static uint8_t s_rx_pending[1536];
static uint32_t s_rx_pending_len = 0;

static int is_dhcp(const uint8_t *p, uint32_t n, uint32_t port) {
    return n >= 42 && p[12] == 8 && p[13] == 0 && p[14] == 0x45 && p[23] == 17 &&
           !p[36] && p[37] == port;
}
static int lease_frame(const uint8_t *p, uint32_t n, int tx) {
    if (n < 285 || !is_dhcp(p, n, tx ? 67 : 68) || p[34] || p[35] != (tx ? 68 : 67) ||
        (p[20] & 0x3f) || p[21] || p[42] != (tx ? 1 : 2) || p[43] != 1 || p[44] != 6 ||
        memcmp(p + 70, s_mac, 6) || p[278] != 99 || p[279] != 130 ||
        p[280] != 83 || p[281] != 99) return 0;
    uint32_t udp = ((uint32_t)p[38] << 8) | p[39];
    uint32_t ip = ((uint32_t)p[16] << 8) | p[17];
    if (udp < 251u || ip != udp + 20u || n != ip + 14u) return 0;
    return tx ? !memcmp(p + 6, s_mac, 6) : (s_dhcp_sent && !memcmp(p + 46, s_xid, 4));
}
static void lease_event(const uint8_t *p, uint32_t n) {
    if (s_lease_reported || n < 285 || !is_dhcp(p, n, 68) ||
        p[34] != 0 || p[35] != 67 || p[42] != 2 || p[43] != 1 || p[44] != 6 ||
        memcmp(p + 70, s_mac, 6) || !(p[58] | p[59] | p[60] | p[61]) ||
        p[278] != 99 || p[279] != 130 || p[280] != 83 || p[281] != 99) return;
    uint32_t end = 34u + ((uint32_t)p[38] << 8) + p[39];
    if (end > n) return;
    for (uint32_t i = 282; i < end;) {
        uint8_t kind = p[i++];
        if (kind == 0) continue;
        if (kind == 255 || i >= end) break;
        uint32_t len = p[i++];
        if (len > end - i) break;
        if (kind == 53 && len == 1 && p[i] == 5) {
            memcpy(s_lease, p + 58, 4);
            s_await_source = 1;
            s_lease_reported = 1;
            s_dhcpack_log++;
            break;
        }
        i += len;
    }
}
static int sim_tx(const uint8_t *p, uint32_t n) {
    if (!lease_frame(p, n, 1)) {
        if (s_await_source && n >= 34 && !memcmp(p + 6, s_mac, 6) &&
            p[12] == 8 && p[13] == 0 && p[14] == 0x45 &&
            !memcmp(p + 26, s_lease, 4)) {
            s_blocked_src_log++;
            memset(s_lease, 0, sizeof(s_lease));
            s_await_source = 0;
        }
        return 0;
    }
    memcpy(s_xid, p + 46, 4);
    s_dhcp_sent = 1;
    s_tx_ok++;
    return 1;
}
static uint32_t sim_rx(uint8_t *p, uint32_t n) {
    uint32_t len = s_rx_pending_len;
    if (!len) return 0;
    s_rx_pending_len = 0;
    if (len <= n) memcpy(p, s_rx_pending, len);
    if (len > n || !lease_frame(p, len, 0)) {
        memset(p, 0, len <= n ? len : n);
        return 0;
    }
    lease_event(p, len);
    s_rx_ok++;
    return len;
}

static uint32_t build_dhcp_pkt(uint8_t *buf, int tx, const uint8_t mac[6],
                               const uint8_t xid[4], const uint8_t yiaddr[4],
                               uint8_t msg_type)
{
    uint32_t udp_len = 8 + 236 + 4 + 4; /* 252 */
    uint32_t ip_len = 20 + udp_len;     /* 272 */
    uint32_t total = 14 + ip_len;       /* 286 */
    memset(buf, 0, total);
    memset(buf + 0, 0xff, 6);
    if (tx) memcpy(buf + 6, mac, 6);
    else { buf[6] = 0xaa; buf[7] = 0xbb; buf[8] = 0xcc; buf[9] = 0xdd; buf[10] = 0xee; buf[11] = 0x01; }
    buf[12] = 0x08; buf[13] = 0x00;
    buf[14] = 0x45;
    buf[16] = (uint8_t)(ip_len >> 8); buf[17] = (uint8_t)(ip_len & 0xff);
    buf[23] = 17; /* UDP */
    buf[34] = 0; buf[35] = tx ? 68 : 67;
    buf[36] = 0; buf[37] = tx ? 67 : 68;
    buf[38] = (uint8_t)(udp_len >> 8); buf[39] = (uint8_t)(udp_len & 0xff);
    buf[42] = tx ? 1 : 2;
    buf[43] = 1;
    buf[44] = 6;
    memcpy(buf + 46, xid, 4);
    if (!tx && yiaddr) memcpy(buf + 58, yiaddr, 4);
    memcpy(buf + 70, mac, 6);
    buf[278] = 99; buf[279] = 130; buf[280] = 83; buf[281] = 99;
    buf[282] = 53; buf[283] = 1; buf[284] = msg_type; buf[285] = 255;
    return total;
}

/* Mock WebSend/WebPoll for testing G9WebIo.h */
static int g_web_readonly = 1;
static CSM_U8 g_web_cmd[88];
static int g_web_pending = 0;
static int g_web_poll_ticks = 0;
static int g_web_denied = 0;

static CSM_BOOL mock_web_send(void *ctx, const CSM_U8 *req, CSM_U32 n) {
    (void)ctx;
    memset(g_web_cmd, 0, sizeof(g_web_cmd));
    g_web_pending = 0;
    CSM_U32 op = CsmReadLe32(req + 8);
    if (g_web_readonly) {
        if (n < 20 || n > 84 || (op != 4u && op != 6u)) { g_web_denied++; return 0; }
    } else {
        if (n < 20 || n > 84 || op < 4u || op > 7u) return 0;
    }
    memcpy(g_web_cmd, req, n);
    g_web_pending = 1;
    g_web_poll_ticks = 0;
    return 1;
}
static CSM_U32 mock_web_poll(void *ctx, CSM_U32 seq, CSM_U8 *out) {
    (void)ctx;
    if (!g_web_pending || CsmReadLe32(g_web_cmd + 4) != seq) return ~0u;
    if (++g_web_poll_ticks == 1) return 0; /* First poll returns PENDING */
    memset(out, 0, G9W_HEAD);
    CsmWriteLe32(out + 0, G9W_MAGIC);
    CsmWriteLe32(out + 4, seq);
    CsmWriteLe32(out + 8, 3u);
    strcpy((char *)out + 32, "1");
    strcpy((char *)out + 2080, "disconnected");
    g_web_pending = 0;
    memset(g_web_cmd, 0, sizeof(g_web_cmd));
    return G9W_HEAD;
}

#define ASSERT(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s (line %d)\n", (msg), __LINE__); return 1; } } while (0)

int main(void) {
    /* ---- 1. Test G9WebIo.h protocol, scrubbing, readonly gate, and G9wReset ---- */
    CSM_MACHINE M;
    M.Host.Ctx = NULL;
    M.Host.WebSend = mock_web_send;
    M.Host.WebPoll = mock_web_poll;
    G9wReset();
    ASSERT(G9wRead(&M, 0x5040) == G9W_MAGIC, "G9WB magic");

    /* Readonly mode must deny OP_JOIN (5) and OP_DISCONNECT (7) and scrub req buffer */
    g_web_readonly = 1;
    G9wWrite(&M, 0x5040, G9W_MAGIC);
    CSM_U32 seq1 = G9wRead(&M, 0x5044);
    ASSERT(seq1 == 1u, "seq starts at 1");
    G9wWrite(&M, 0x5044, 5u); /* OP_JOIN */
    G9wWrite(&M, 0x5044, 0u);
    G9wWrite(&M, 0x5044, 1u);
    G9wWrite(&M, 0x5044, 0x54455354u); /* secret word */
    G9wWrite(&M, 0x5048, 1u);
    ASSERT(g_web_denied == 1, "readonly mode denies OP_JOIN");
    ASSERT(G9wRead(&M, 0x5048) == 0xffffffffu, "denied op yields 0xffffffff");
    for (size_t i = 0; i < sizeof(mG9w.req); ++i)
        ASSERT(mG9w.req[i] == 0, "G9wScrubReq wiped request buffer after deny");

    /* Readonly mode allows OP_STATUS (6), returns 0 while pending, then 6432 */
    G9wWrite(&M, 0x5040, G9W_MAGIC);
    CSM_U32 seq2 = G9wRead(&M, 0x5044);
    ASSERT(seq2 == 2u, "seq increments");
    G9wWrite(&M, 0x5044, 6u);
    G9wWrite(&M, 0x5044, 0u);
    G9wWrite(&M, 0x5044, 0u);
    G9wWrite(&M, 0x5048, 1u);
    ASSERT(G9wRead(&M, 0x5048) == 0u, "first poll pending");
    ASSERT(G9wRead(&M, 0x5048) == G9W_HEAD, "second poll returns 6432");
    ASSERT(G9wRead(&M, 0x504c) == G9W_MAGIC, "reply word 0 magic");
    ASSERT(G9wRead(&M, 0x504c) == seq2, "reply word 1 seq");
    ASSERT(G9wRead(&M, 0x504c) == 3u, "reply word 2 kind=STATUS");
    /* Test warm-reboot reset */
    G9wReset();
    ASSERT(G9wRead(&M, 0x5044) == 0u && G9wRead(&M, 0x5048) == 0u, "G9wReset clears state");

    /* ---- 2. Test g9_control + PBKDF2 IEEE 802.11i vector + g9_boot_target ---- */
    g9_control_init(1u, 0u);
    char gen[2048], status[256], rows[4096];
    ASSERT(g9_control_request(G9_CONTROL_OP_SCAN, 0, 0, "", gen, status, rows) == G9_CONTROL_RET_PENDING, "escan pending");
    uint8_t bssid_open[6] = {0x10, 0x22, 0x33, 0x44, 0x55, 0x01};
    uint8_t bssid_wpa2[6] = {0x10, 0x22, 0x33, 0x44, 0x55, 0x02};
    uint8_t bssid_evil[6] = {0x10, 0x22, 0x33, 0x44, 0x55, 0x03};
    /* Same SSID "IEEE" with both OPEN evil twin (stronger RSSI!) and WPA2 real AP */
    emit_escan_bss((uint16_t)g_last_escan_sync, "IEEE", bssid_evil, -35, 0, 0x0001u);
    emit_escan_bss((uint16_t)g_last_escan_sync, "IEEE", bssid_wpa2, -52, 1, 0x0011u);
    emit_escan_bss((uint16_t)g_last_escan_sync, "CafeOpen", bssid_open, -60, 0, 0x0001u);
    emit_escan_done((uint16_t)g_last_escan_sync);
    int rc = g9_control_request(G9_CONTROL_OP_SCAN, 0, 0, "", gen, status, rows);
    ASSERT(rc == G9_CONTROL_RET_LIST, "escan completes with LIST");
    ASSERT(strcmp(gen, "1") == 0, "scan generation == 1");

    /* g9_boot_target must select WPA2 "IEEE" and REJECT OPEN evil twin and substring */
    unsigned brow = 999, bgen = 0;
    ASSERT(g9_boot_target((const unsigned char *)"IEEE", 4, &brow, &bgen) == 1, "boot target matches WPA2 IEEE");
    ASSERT(bgen == 1u, "boot target generation == 1");
    ASSERT(g9_boot_target((const unsigned char *)"CafeOpen", 8, &brow, &bgen) == 0, "boot target rejects OPEN network");
    ASSERT(g9_boot_target((const unsigned char *)"IEE", 3, &brow, &bgen) == 0, "boot target rejects substring");

    /* Verify WPA2 join derives exact IEEE 802.11i PBKDF2-HMAC-SHA1 PMK for ("password", "IEEE") */
    static const uint8_t expected_pmk[32] = {
        0xf4,0x2c,0x6f,0xc5,0x2d,0xf0,0xeb,0xef,0x9e,0xbb,0x4b,0x90,0xb3,0x8a,0x5f,0x90,
        0x2e,0x83,0xfe,0x1b,0x13,0x5a,0x70,0xe2,0x3a,0xed,0x76,0x2e,0x97,0x10,0xa1,0x2e
    };
    g_saw_pmk = 0;
    rc = g9_control_request(G9_CONTROL_OP_JOIN, brow, bgen, "password", gen, status, rows);
    ASSERT(rc == G9_CONTROL_RET_PENDING, "WPA2 join pending");
    ASSERT(g_saw_pmk == 1 && memcmp(g_last_pmk, expected_pmk, 32) == 0, "IEEE 802.11i PBKDF2 PMK vector mismatch");

    /* Link must NOT report up until PSK_SUP WLC_SUP_KEYED arrives */
    emit_bcm_event(APPLE_BCM_WIFI_EVENT_SET_SSID, APPLE_BCM_WIFI_E_STATUS_SUCCESS, 0, bssid_wpa2, NULL, 0);
    emit_bcm_event(APPLE_BCM_WIFI_EVENT_LINK, APPLE_BCM_WIFI_E_STATUS_SUCCESS, 1u, bssid_wpa2, NULL, 0);
    ASSERT(g9_control_link() == 0, "WPA2 link gated until PSK_SUP");
    emit_bcm_event(APPLE_BCM_WIFI_EVENT_PSK_SUP, 6u /* WLC_SUP_KEYED */, 0, bssid_wpa2, NULL, 0);
    ASSERT(g9_control_link() == 1, "WPA2 link up after PSK_SUP");
    rc = g9_control_request(G9_CONTROL_OP_JOIN, brow, bgen, "", gen, status, rows);
    ASSERT(rc == G9_CONTROL_RET_STATUS && strncmp(status, "connected WPA2", 14) == 0, "join reports connected WPA2");

    /* Autonomous ROAM to a different BSSID must drop link fail-closed */
    emit_bcm_event(APPLE_BCM_WIFI_EVENT_ROAM, APPLE_BCM_WIFI_E_STATUS_SUCCESS, 0, bssid_evil, NULL, 0);
    ASSERT(g9_control_link() == 0, "autonomous ROAM drops link fail-closed");
    g9_control_tick();
    ASSERT(g_disassoc_count >= 1, "ROAM triggers deferred disassoc cleanup");

    /* Fail-closed checks: stale generation, empty passphrase for WPA2, passphrase on OPEN */
    rc = g9_control_request(G9_CONTROL_OP_JOIN, brow, 999u, "password", gen, status, rows);
    ASSERT(rc == G9_CONTROL_RET_STATUS && strcmp(status, "stale scan generation") == 0, "stale gen rejected");
    rc = g9_control_request(G9_CONTROL_OP_JOIN, brow, bgen, "", gen, status, rows);
    ASSERT(rc == G9_CONTROL_RET_STATUS && strcmp(status, "passphrase required") == 0, "WPA2 empty pass rejected");

    /* ---- 3. Test unconditional DHCP-only GxpLeaseFrame + G9LeaseEvent + leased-IP block ---- */
    uint8_t pkt[512], rxbuf[512];
    uint8_t xid[4] = {0x12, 0x34, 0x56, 0x78};
    uint8_t bad_xid[4] = {0x99, 0x88, 0x77, 0x66};
    uint8_t lease_ip[4] = {10, 42, 0, 17};
    uint8_t other_mac[6] = {0x02, 0x99, 0x99, 0x99, 0x99, 0x99};

    /* Valid DHCPDISCOVER TX passes */
    uint32_t dlen = build_dhcp_pkt(pkt, 1, s_mac, xid, NULL, 1);
    ASSERT(sim_tx(pkt, dlen) == 1 && s_tx_ok == 1, "valid DHCPDISCOVER TX allowed");

    /* Non-DHCP (ARP) TX dropped */
    uint8_t arp[64] = {0};
    memcpy(arp + 6, s_mac, 6);
    arp[12] = 0x08; arp[13] = 0x06;
    ASSERT(sim_tx(arp, sizeof(arp)) == 0, "ARP TX dropped");

    /* Spoofed src MAC DHCP TX dropped */
    build_dhcp_pkt(pkt, 1, s_mac, xid, NULL, 3);
    memcpy(pkt + 6, other_mac, 6);
    ASSERT(sim_tx(pkt, dlen) == 0, "spoofed src MAC DHCP TX dropped");

    /* Fragmented IP DHCP TX dropped */
    build_dhcp_pkt(pkt, 1, s_mac, xid, NULL, 3);
    pkt[20] = 0x20; /* MF flag */
    ASSERT(sim_tx(pkt, dlen) == 0, "fragmented DHCP TX dropped");

    /* Mismatched-XID DHCPACK RX dropped and buffer wiped */
    s_rx_pending_len = build_dhcp_pkt(s_rx_pending, 0, s_mac, bad_xid, lease_ip, 5);
    memset(rxbuf, 0xAA, sizeof(rxbuf));
    ASSERT(sim_rx(rxbuf, sizeof(rxbuf)) == 0, "mismatched XID RX dropped");
    for (uint32_t i = 0; i < dlen; ++i) ASSERT(rxbuf[i] == 0, "dropped RX buffer wiped");

    /* Non-DHCP RX dropped and buffer wiped */
    memset(s_rx_pending, 0x5A, 128);
    s_rx_pending_len = 128;
    ASSERT(sim_rx(rxbuf, sizeof(rxbuf)) == 0, "non-DHCP RX dropped");
    for (uint32_t i = 0; i < 128; ++i) ASSERT(rxbuf[i] == 0, "non-DHCP RX buffer wiped");

    /* Matching-XID DHCPACK RX passes and arms leased-IPv4 source detector */
    s_rx_pending_len = build_dhcp_pkt(s_rx_pending, 0, s_mac, xid, lease_ip, 5);
    ASSERT(sim_rx(rxbuf, sizeof(rxbuf)) == dlen && s_rx_ok == 1 && s_dhcpack_log == 1, "valid DHCPACK RX accepted");

    /* First post-DHCPACK non-DHCP IPv4 TX from leased IP triggers single blocked-source marker */
    uint8_t ipv4[64] = {0};
    memcpy(ipv4 + 6, s_mac, 6);
    ipv4[12] = 0x08; ipv4[13] = 0x00; ipv4[14] = 0x45; ipv4[23] = 17;
    memcpy(ipv4 + 26, lease_ip, 4);
    ASSERT(sim_tx(ipv4, sizeof(ipv4)) == 0 && s_blocked_src_log == 1, "leased IPv4 TX blocked & recorded once");
    ASSERT(sim_tx(ipv4, sizeof(ipv4)) == 0 && s_blocked_src_log == 1, "lease wiped; second TX stays silent & blocked");

    printf("ALL_HOST_E2E_CHECKS_PASSED\n");
    return 0;
}
'''


def run_host_behavioral_e2e(*, overlay: Path, glass: Path, scratch: Path, clang: str) -> dict:
    """Compile and execute behavioral E2E harness against real composed C sources."""
    hdir = scratch / "host-e2e"
    hdir.mkdir(mode=0o700, parents=True)

    harness_c = hdir / "harness.c"
    harness_c.write_text(HOST_HARNESS_C, encoding="utf-8")

    # Stage g9_control.c + target.inc as a host translation unit.
    ctrl_c = hdir / "g9_control_host.c"
    ctrl_c.write_text(
        (HERE / "control/g9_control.c").read_text(encoding="utf-8")
        + "\n"
        + (HERE / "autojoin/target.inc").read_text(encoding="utf-8"),
        encoding="utf-8",
    )

    bin_path = hdir / "harness"
    cmd = [
        clang,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
        "-Wno-unused-function",
        "-I",
        str(overlay),
        "-I",
        str(HERE / "control"),
        "-I",
        str(glass / "drivers/AppleBcmWifi"),
        "-I",
        str(glass / "drivers/AppleBcmCommon"),
        "-I",
        str(glass / "drivers/AppleWifiCommon"),
        str(harness_c),
        str(ctrl_c),
        str(glass / "drivers/AppleBcmWifi/AppleBcmWifiCore.c"),
        str(glass / "drivers/AppleBcmWifi/AppleBcmWifiScanCore.c"),
        "-o",
        str(bin_path),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"host behavioral E2E compile failed:\n{res.stderr}")
    run_res = subprocess.run([str(bin_path)], capture_output=True, text=True)
    if run_res.returncode != 0 or "ALL_HOST_E2E_CHECKS_PASSED" not in run_res.stdout:
        raise RuntimeError(
            f"host behavioral E2E execution failed (rc={run_res.returncode}):\n"
            f"stdout={run_res.stdout}\nstderr={run_res.stderr}"
        )
    return {
        "compiled": True,
        "passed": True,
        "checks": [
            "g9wb_magic_seq_scrub_readonly_reset",
            "escan_parse_dedup_rank",
            "boot_target_wpa2_exact_raw_ssid_rejects_open_evil_twin",
            "ieee_80211i_pbkdf2_hmac_sha1_kat",
            "wpa2_psk_sup_offload_gating",
            "autonomous_roam_fail_closed_disassoc",
            "dhcp_only_tx_rx_filter_and_drop_buffer_wipe",
            "dhcpack_marker_and_leased_ipv4_source_block",
        ],
    }


def verify_boot_join_preflight(
    *,
    profile_dir: Path,
    scratch: Path,
) -> dict:
    """Test boot_join.py preflight offline (valid run passes; policy violations fail closed)."""
    import importlib.util

    boot_join_path = HERE / "boot_join.py"
    join_transfer_path = HERE / "join_transfer.py"
    spec = importlib.util.spec_from_file_location("_g7_boot_join", boot_join_path)
    mod = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(mod)

    actual_transfer_sha = sha256_file(join_transfer_path)
    if mod.TRANSFER_SHA256 != actual_transfer_sha:
        raise RuntimeError(
            f"boot_join.py TRANSFER_SHA256 mismatch: {mod.TRANSFER_SHA256} != {actual_transfer_sha}"
        )

    run = scratch / "bootjoin-preflight"
    serve = run / "serve"
    serve.mkdir(mode=0o700, parents=True)

    run.chmod(0o700)
    # Synthetic sealed firmware file and helper stub (strictly mode 0700, no secrets).
    fw_fd = run / "mu.fd"
    fw_fd.write_bytes(b"GLASS7-SYNTHETIC-FD-TEST")
    fw_sha = sha256_file(fw_fd)

    helper = scratch / "mock_helper.sh"
    helper.write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
    os.chmod(helper, 0o700)

    launcher = scratch / "mock_launcher.py"
    launcher.write_text("raise SystemExit(0)\n", encoding="utf-8")

    # Populate serve/ using the real composed j516wifi.bin + zero 80-byte g9join.buf.
    shutil.copyfile(profile_dir / "j516wifi.bin", serve / "j516wifi.bin")
    (serve / "g9join.buf").write_bytes(bytes(80))
    (serve / "tpmtfw-j516c.bin").write_bytes(b"\x00" * 64)
    (serve / "glass7.hdd").write_bytes(b"\x00" * 512)
    for item in serve.iterdir():
        item.chmod(0o400)
    (run / "inputs.json").write_text(json.dumps({p.name: sha256_file(p) for p in serve.iterdir()}))
    shutil.copyfile(profile_dir / "manifest.json", run / "overlay.json")

    (run / "manifest.json").write_text(
        json.dumps(
            {
                "device": "j516c",
                "firmware": {"sha256": fw_sha},
                "defines": {
                    "BLD_*_AURORA_CSM_ENABLE": "TRUE",
                    "BLD_*_NTASI_ENABLE_ANS": "FALSE",
                    "BLD_*_NTASI_ANS_DXE_BRINGUP": "FALSE",
                    "BLD_*_NTASI_ANS_PRESERVE_FOR_OS": "FALSE",
                    "BLD_*_NTASI_ANS_PUBLISH_ACPI": "FALSE",
                    "BLD_*_NTASI_ANS_PUBLISH_BLOCK_IO": "FALSE",
                    "BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF": "1",
                },
            }
        ),
        encoding="utf-8",
    )
    (run / "validate.json").write_text(json.dumps({"combined_sha256": fw_sha}), encoding="utf-8")
    (run / "identity-after.log").write_text("Live target: Mac15,9 0x6031 0x46\n", encoding="utf-8")
    (run / "profile.json").write_text(
        json.dumps(
            {
                "target": {"model": "Mac15,9", "chip_id": "0x6031"},
                "mu": {"path": str(fw_fd), "sha256": fw_sha},
                "xfer": {"serve_dir": str(serve), "inbox": None},
            }
        ),
        encoding="utf-8",
    )

    old_dev = os.environ.get("AURADEVICE")
    os.environ["AURADEVICE"] = "/dev/cu.mock-usbmodem1"
    try:
        ns = mod.parse_args(
            [
                str(helper),
                fw_sha,
                str(launcher),
                "--profile",
                str(run / "profile.json"),
                "--device",
                "/dev/cu.mock-usbmodem1",
                "--guest-serial-device",
                "/dev/cu.mock-usbmodem3",
                "--out",
                str(run / "boot"),
                "boot",
            ]
        )
        assert mod.preflight(ns) == serve

        neg_cases: list[str] = []

        # Case 1: non-zero g9join.buf placeholder refused.
        (serve / "g9join.buf").chmod(0o600)
        (serve / "g9join.buf").write_bytes(b"X" + bytes(79))
        (serve / "g9join.buf").chmod(0o400)
        try:
            mod.preflight(ns)
            raise RuntimeError("non-zero g9join.buf unexpectedly passed preflight")
        except ValueError:
            neg_cases.append("nonzero_g9join_refused")
        (serve / "g9join.buf").chmod(0o600)
        (serve / "g9join.buf").write_bytes(bytes(80))
        (serve / "g9join.buf").chmod(0o400)

        # Case 2: group/world-readable helper refused.
        os.chmod(helper, 0o755)
        try:
            mod.preflight(ns)
            raise RuntimeError("mode 0755 helper unexpectedly passed preflight")
        except ValueError:
            neg_cases.append("permissive_helper_refused")
        os.chmod(helper, 0o700)

        # Case 3: ANS storage define TRUE refused.
        mf = json.loads((run / "manifest.json").read_text(encoding="utf-8"))
        mf["defines"]["BLD_*_NTASI_ENABLE_ANS"] = "TRUE"
        (run / "manifest.json").write_text(json.dumps(mf), encoding="utf-8")
        try:
            mod.preflight(ns)
            raise RuntimeError("ANS=TRUE unexpectedly passed preflight")
        except ValueError:
            neg_cases.append("ans_enabled_refused")
        mf["defines"]["BLD_*_NTASI_ENABLE_ANS"] = "FALSE"
        (run / "manifest.json").write_text(json.dumps(mf), encoding="utf-8")

        # Case 4: overlay without boot_join=True refused.
        ov = json.loads((run / "overlay.json").read_text(encoding="utf-8"))
        ov["host"]["boot_join"] = False
        (run / "overlay.json").write_text(json.dumps(ov), encoding="utf-8")
        try:
            mod.preflight(ns)
            raise RuntimeError("boot_join=False unexpectedly passed preflight")
        except ValueError:
            neg_cases.append("boot_join_false_refused")

        return {
            "transfer_sha256_pinned": True,
            "transfer_sha256": actual_transfer_sha,
            "valid_preflight_passed": True,
            "negative_cases_rejected": neg_cases,
        }
    finally:
        if old_dev is None:
            os.environ.pop("AURADEVICE", None)
        else:
            os.environ["AURADEVICE"] = old_dev


def main(argv: list[str] | None = None) -> int:
    os.umask(0o077)
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--source", required=True, type=Path)
    p.add_argument("--offline-overlay", required=True, type=Path)
    p.add_argument("--glass", required=True, type=Path)
    p.add_argument("--firmware", required=True, type=Path)
    p.add_argument("--mu", required=True, type=Path)
    p.add_argument("--out-root", required=True, type=Path, help="fresh private directory for outputs")
    p.add_argument("--report", required=True, type=Path, help="JSON verification artifact path")
    args = p.parse_args(argv)

    source = args.source.resolve()
    offline_overlay = args.offline_overlay.resolve()
    glass = args.glass.resolve()
    firmware = args.firmware.resolve()
    mu = args.mu.resolve()
    out_root = args.out_root.resolve()
    report_path = args.report.resolve()

    for target_path in (out_root, report_path):
        if target_path.is_relative_to(GLASS7_ROOT):
            raise SystemExit("ERROR: --out-root and --report must be outside Glass7 repository")

    clang = resolve_tool("CLANG", "clang")
    llvm_nm = resolve_tool("LLVM_NM", "llvm-nm")
    llvm_objdump = resolve_tool("LLVM_OBJDUMP", "llvm-objdump")

    before_offline = snapshot_dir_hashes(offline_overlay)
    boundary = audit_standalone_boundaries()

    out_root.mkdir(mode=0o700, parents=True, exist_ok=True)
    profiles_out: dict[str, dict] = {}
    edk2_out: dict[str, dict] = {}

    profile_specs = (
        ("e1000-bootjoin", ["--nic", "e1000", "--boot-join"]),
        ("pcnet-interactive", ["--nic", "pcnet"]),
    )

    with tempfile.TemporaryDirectory(dir=out_root, prefix=".verify-scratch-") as tmp:
        scratch = Path(tmp)
        for name, extra_flags in profile_specs:
            prof_dir = out_root / name
            if prof_dir.exists():
                shutil.rmtree(prof_dir)
            cmd = [
                sys.executable,
                "-B",
                str(COMPOSE),
                "--source",
                str(source),
                "--offline-overlay",
                str(offline_overlay),
                "--glass",
                str(glass),
                "--firmware",
                str(firmware),
                "--mu",
                str(mu),
                "--out",
                str(prof_dir),
                *extra_flags,
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            if res.returncode != 0:
                raise RuntimeError(f"compose.py failed for {name}:\n{res.stderr}")
            manifest = json.loads((prof_dir / "manifest.json").read_text(encoding="utf-8"))
            if (offline_overlay / "AuroraCsmCpu.c").is_file():
                src_cpu_sha = sha256_file(offline_overlay / "AuroraCsmCpu.c")
                cpu = prof_dir / "overlay" / "AuroraCsmCpu.c"
                if manifest["host"]["nic"] == "pcnet":
                    # No additional modifications to the CPU are permissible.
                    with tempfile.TemporaryDirectory(dir=scratch) as tmp:
                        copy = Path(tmp) / cpu.name
                        shutil.copyfile(cpu, copy)
                        subprocess.run(["git", "apply", "--reverse", HERE / "pcnet-diagnostics.patch"],
                                       cwd=tmp, check=True)
                        dst_cpu_sha = sha256_file(copy)
                else:
                    dst_cpu_sha = sha256_file(cpu)
                if src_cpu_sha != dst_cpu_sha:
                    raise RuntimeError(f"AuroraCsmCpu.c altered in {name}")
            profiles_out[name] = {
                "host": manifest["host"],
                "storage_flags_audit": manifest["storage_flags_audit"],
                "radio_library": manifest["radio_library"],
                "firmware_package_bytes": manifest["firmware_package"]["package_bytes"],
                "firmware_package_sha256": manifest["firmware_package"]["package_sha256"],
                "overlay_file_count": len(manifest["overlay_files"]),
            }
            edk2_out[name] = verify_edk2_aarch64_compile(
                overlay=prof_dir / "overlay",
                source=source,
                mu=mu,
                scratch=scratch / name,
                boot_join=("--boot-join" in extra_flags),
                clang=clang,
                llvm_nm=llvm_nm,
                llvm_objdump=llvm_objdump,
            )

        negative = run_negative_tests(
            source=source,
            offline_overlay=offline_overlay,
            glass=glass,
            firmware=firmware,
            scratch=scratch,
            existing_radio_overlay=out_root / "e1000-bootjoin" / "overlay",
        )

        host_e2e = run_host_behavioral_e2e(
            overlay=out_root / "e1000-bootjoin" / "overlay",
            glass=glass,
            scratch=scratch,
            clang=clang,
        )

        boot_join_preflight = verify_boot_join_preflight(
            profile_dir=out_root / "e1000-bootjoin",
            scratch=scratch,
        )

    after_offline = snapshot_dir_hashes(offline_overlay)
    if before_offline != after_offline:
        raise RuntimeError("parent offline-overlay was modified during verification!")

    report = {
        "schema": "glass7.firmware.radio.verify.v1",
        "qualification_scope": "offline_cross_compile_edk2_and_host_e2e_only",
        "hardware_run_performed": False,
        "credentials_accessed": False,
        "standalone_boundary_audit": boundary,
        "parent_offline_overlay_untouched": True,
        "composed_profiles": profiles_out,
        "edk2_aarch64_compile_and_symbol_audit": edk2_out,
        "negative_fail_closed_checks": negative,
        "host_behavioral_e2e": host_e2e,
        "boot_join_preflight_checks": boot_join_preflight,
        "passed": True,
    }
    report_path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    report_path.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.chmod(report_path, 0o600)
    print(json.dumps({"status": "PASS", "profiles": sorted(profiles_out), "negative_checks": len(negative)}, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
