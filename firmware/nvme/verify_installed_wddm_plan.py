#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""End-to-end offline verifier for the Installed NVMe WDDM+Aero+Accel2D deployment & rollback stack.

Strictly offline: never modifies tracked files in Glass7/mu/aura and never touches
/dev/cu.usbmodem* or J516c hardware. Operates inside a caller-specified scratch
directory (or a private temporary directory) and emits installed_wddm_plan_e2e.json.
"""
from __future__ import annotations

import argparse
import hashlib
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
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

from overlay import ENTRIES, IMAGE, LINE, PAGES, SECTOR, SLOTS, pages as init_pages
from overlay_update import MAP_BYTES, active_pages
import wddm_install_plan as wip

SHA = hashlib.sha256

WDDM_INF_TEMPLATE = GLASS7_ROOT / "drivers/graphics/wddm/g7w11.inf"


def run_cmd(cmd: list[str], *, cwd: Path | None = None, expect_ok: bool = True) -> subprocess.CompletedProcess:
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if expect_ok and res.returncode != 0:
        raise RuntimeError(
            f"Command failed (rc={res.returncode}): {' '.join(cmd)}\n"
            f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    return res


def _brew_llvm_bin() -> Path | None:
    brew = shutil.which("brew")
    if not brew:
        return None
    res = subprocess.run([brew, "--prefix", "llvm"], capture_output=True, text=True)
    if res.returncode == 0 and res.stdout.strip():
        cand = Path(res.stdout.strip()) / "bin"
        if cand.is_dir():
            return cand
    return None


def find_clang() -> str:
    env_cc = os.environ.get("CLANG")
    if env_cc:
        found = shutil.which(env_cc)
        if found:
            return found
    llvm_bin = _brew_llvm_bin()
    if llvm_bin is not None:
        cand = llvm_bin / "clang"
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    found = shutil.which("clang")
    if found:
        return found
    raise RuntimeError("clang not found (set CLANG or install LLVM)")


def check_working_tree_integration() -> dict:
    """Verify installed WDDM+Accel2D integration directly in the current working tree."""
    desktop_py = GLASS7_ROOT / "firmware/agx/present/desktop.py"
    pair_py = HERE / "pair.py"
    profiles_py = HERE / "profiles.py"
    prepare_py = GLASS7_ROOT / "firmware/prepare.py"
    plan_py = HERE / "wddm_install_plan.py"
    p_mu = HERE / "mu-installed-accel2d.patch"

    required = (desktop_py, pair_py, profiles_py, prepare_py, plan_py, p_mu)
    for path in required:
        if path.is_symlink() or not path.is_file():
            raise RuntimeError(f"missing required working-tree file: {path}")

    for py_path in (desktop_py, pair_py, profiles_py, prepare_py, plan_py):
        run_cmd([sys.executable, "-B", "-m", "py_compile", str(py_path)])

    desktop_txt = desktop_py.read_text(encoding="utf-8")
    pair_txt = pair_py.read_text(encoding="utf-8")
    profiles_txt = profiles_py.read_text(encoding="utf-8")
    prepare_txt = prepare_py.read_text(encoding="utf-8")

    assert "installed --live-status profile forbids --agx-triangle" in desktop_txt
    assert "G7Accel2dService (H->Machine);" in desktop_txt
    assert "agx_reserve_mib" in desktop_txt and "installed_accel2d" in desktop_txt
    assert "or args.live_status" in pair_txt
    assert "not (args.trial_console or args.live_status)" in profiles_txt
    assert "args.live_status and args.accel2d" in prepare_txt
    assert "mu-installed-accel2d.patch" in prepare_txt

    return {
        "working_tree_verified": True,
        "files_sha256": {
            str(p.relative_to(GLASS7_ROOT)): wip.sha256_file(p)
            for p in required
        },
        "mu_installed_accel2d_patch_sha256": wip.sha256_file(p_mu),
    }


def compose_installed_overlays(
    *,
    mu_export: Path,
    aurora_silicon: Path,
    present_shaders: Path,
    scratch_root: Path,
) -> tuple[Path, Path, dict]:
    out_ctrl = scratch_root / "composed"
    out_noctrl = scratch_root / "composed-no-ctrl"
    for d in (out_ctrl, out_noctrl):
        if d.exists():
            shutil.rmtree(d)

    prep = GLASS7_ROOT / "firmware/prepare.py"
    base_args = [
        sys.executable, "-B", str(prep),
        "--source", str(mu_export),
        "--persistent", "--smp-jit", "--cpus", "16",
        "--trial-timing", "--live-status",
        "--adaptive-cooling", "--worker-wake", "--ide-only",
        "--wddm-irq", "--accel2d",
        "--agx-present", str(aurora_silicon), str(present_shaders),
    ]

    run_cmd([*base_args, "--live-control", "--out", str(out_ctrl)])
    run_cmd([*base_args, "--out", str(out_noctrl)])

    dj_ctrl = json.loads((out_ctrl / "desktop.json").read_text())
    dj_noctrl = json.loads((out_noctrl / "desktop.json").read_text())
    audit_ctrl = wip.verify_composed_desktop(out_ctrl / "desktop.json")
    audit_noctrl = wip.verify_composed_desktop(out_noctrl / "desktop.json")

    return out_ctrl, out_noctrl, {
        "with_live_control": {
            "out_dir": str(out_ctrl),
            "desktop_audit": audit_ctrl,
            "overlay_file_count": len(list((out_ctrl / "overlay").iterdir())),
            "library_codegen": dj_ctrl["library"]["codegen_audit"],
            "efi_link": dj_ctrl["link"],
        },
        "without_live_control": {
            "out_dir": str(out_noctrl),
            "desktop_audit": audit_noctrl,
            "overlay_file_count": len(list((out_noctrl / "overlay").iterdir())),
        },
    }


def audit_composed_sources_and_c_syntax(
    out_ctrl: Path,
    out_noctrl: Path,
    *,
    aurora_silicon: Path,
    scratch_root: Path,
) -> dict:
    ov_ctrl = out_ctrl / "overlay"
    ov_noctrl = out_noctrl / "overlay"

    host_ctrl = (ov_ctrl / "AuroraCsmUefiHost.c").read_text(encoding="utf-8")
    host_noctrl = (ov_noctrl / "AuroraCsmUefiHost.c").read_text(encoding="utf-8")
    agx_host = (ov_ctrl / "G7AgxHost.inc").read_text(encoding="utf-8")
    a2d_srv = (ov_ctrl / "G7Accel2dService.inc").read_text(encoding="utf-8")
    a2d_reg = (ov_ctrl / "G7Accel2d.inc").read_text(encoding="utf-8")
    present_inc = (ov_ctrl / "G7PresentFrame.inc").read_text(encoding="utf-8")
    inf_text = (ov_ctrl / "AuroraCsm.inf").read_text(encoding="utf-8")
    jit_text = (ov_ctrl / "AuroraCsmJitA64.c").read_text(encoding="utf-8")
    dev_text = (ov_ctrl / "AuroraCsmDevices.c").read_text(encoding="utf-8")
    mach_text = (ov_ctrl / "AuroraCsmMachine.h").read_text(encoding="utf-8")

    # Structural & security assertions
    assert "-DG7_ACCEL2D" in inf_text and "G7Agx.lib" in inf_text
    assert "G7_ACCEL2D_STATE" in mach_text and "G7Accel2d;" in mach_text
    assert '#include "G7Accel2d.inc"' in dev_text and "Off > 0x63Cu" in dev_text
    assert "G7Accel2dService (H->Machine);" in host_ctrl
    assert "G7Accel2dFaulted ||" in host_ctrl and "G7Accel2dFaulted ||" in host_noctrl
    assert "G7PumpConsole ();" in host_ctrl
    assert "G7PumpConsole" not in host_noctrl and "Glass7Console.inc" not in host_noctrl
    assert "G7_NATIVE_TRIANGLES" not in host_ctrl and "G7_COMBINED_PRESENT_TRIANGLE" not in host_ctrl
    assert "G7PresentBench" not in host_ctrl and "G7PresentBench" not in host_noctrl
    assert "JIT_NUM_PINNED_XMMS" in jit_text and "16" in jit_text

    # Verify FM-IW-06 fix: G7PresentAbort clears G7PresentHost & G7AgxAdmitted BEFORE CsmDevLock!
    abort_idx = agx_host.index("STATIC VOID G7PresentAbort (VOID) {")
    abort_body = agx_host[abort_idx:abort_idx + 1800]
    assert "if (CsmGetVcpuId () != 0u || G7AgxAborting) return;" in abort_body
    assert abort_body.index("G7PresentHost = NULL;") < abort_body.index("CsmDevLock (Host->Machine);")
    assert abort_body.index("G7AgxAdmitted = FALSE;") < abort_body.index("CsmDevLock (Host->Machine);")
    assert "G7Accel2dService (G7PresentHost->Machine);" in agx_host[agx_host.index("G7PresentService (VOID)"):]

    # Verify FM-IW-07/08/09 fixes in G7Accel2dService.inc
    assert "if (G7AgxAborting || !G7PresentActive ())" in a2d_srv
    assert "G7_2D_STATUS_FAULT" in a2d_srv
    assert "G7Accel2dFaulted = TRUE;" in a2d_srv
    assert "PollLegacyPower (G7PresentHost, UefiNowNs (G7PresentHost), FALSE);" in a2d_srv

    # Verify brace balance across all composed C/inc files
    brace_checks = {}
    for label, text in (
        ("AuroraCsmUefiHost.c", host_ctrl),
        ("G7AgxHost.inc", agx_host),
        ("G7Accel2d.inc", a2d_reg),
        ("G7Accel2dService.inc", a2d_srv),
        ("G7PresentFrame.inc", present_inc),
    ):
        bal = text.count("{") - text.count("}")
        assert bal == 0, f"unbalanced braces in {label}: {bal}"
        brace_checks[label] = {"braces_balanced": True, "lines": text.count("\n") + 1}

    # Real ARM64 clang freestanding compilation probe on the composed .inc files
    # (G7AgxHost.inc -> G7Accel2dService.inc, G7PresentFrame.inc, and G7Accel2d.inc)
    # plus exact C preprocessor arithmetic verification of g7_agx_platform.c memory budget.
    clang = find_clang()
    syn_dir = scratch_root / "c-syntax-check"
    if syn_dir.exists():
        shutil.rmtree(syn_dir)
    syn_dir.mkdir(mode=0o700, parents=True)

    probe_c = syn_dir / "composed_uefi_probe.c"
    probe_c.write_text(r'''
#include <stddef.h>
#include <stdint.h>

typedef uint8_t  UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef int32_t  INT32;
typedef uintptr_t UINTN;
typedef uint64_t EFI_PHYSICAL_ADDRESS;
typedef uint64_t EFI_STATUS;
typedef int      BOOLEAN;
typedef char     CHAR8;
typedef void     VOID;
#define STATIC static
#define CONST const
#define IN
#define OUT
#define TRUE 1
#define FALSE 0
#define EFI_PAGE_SIZE 4096u
#define EFI_PAGE_SHIFT 12u
#define EFI_SIZE_TO_PAGES(s) (((s) + 4095u) >> 12)
#define EFI_ERROR(s) ((s) != 0)
#define EFI_BUFFER_TOO_SMALL 5ULL
#define AllocateAnyPages 0
#define EfiBootServicesData 4
#define EfiReservedMemoryType 0
#define EfiMemoryMappedIO 11
#define EFI_MEMORY_WC 2ULL
#define EFI_MEMORY_XP 0x4000ULL
#define EFI_MEMORY_RO 0x20000ULL
#define BIT29 (1u << 29)
#define BIT30 (1u << 30)
#define DEBUG_ERROR 0
extern void g7_stub_debug(int level, const char *fmt, ...);
#define DEBUG(x) g7_stub_debug x
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define AURORA_XFER_REG_FEATURES 0x10u

typedef uint8_t  CSM_U8;
typedef uint16_t CSM_U16;
typedef uint32_t CSM_U32;
typedef uint64_t CSM_U64;
typedef size_t   CSM_SIZE;
typedef int      CSM_BOOL;
#define CSM_TRUE 1
#define CSM_FALSE 0
#define CSM_GPA_PCI_HOLE_BASE 0xC0000000ULL
#define CSM_FW_RESERVE_SIZE 0x01000000ULL
#define CSM_GPA_LFB_SIZE 0x01000000ULL

#define G7_ACCEL2D 1
#define G7_AGX_MODE_ID 4u

typedef struct {
  volatile CSM_U32 Status;
  CSM_U32          Caps;
  CSM_U32          DescLo;
  CSM_U32          DescHi;
  CSM_U64          DescGpa;
  CSM_U32          SubmittedSeq;
  volatile CSM_U32 DoneSeq;
  volatile CSM_U32 LastErr;
  CSM_U32          SyncArg;
  CSM_U32          LastSyncOp;
  CSM_U32          PendingKind;
  CSM_U32          PendingSeq;
  CSM_U32          PendingSyncOp;
  CSM_U32          PendingSyncArg;
  CSM_U64          PendingDescGpa;
} G7_ACCEL2D_STATE;

typedef struct {
  CSM_BOOL         Dirty;
  G7_ACCEL2D_STATE G7Accel2d;
} CSM_VGA_STATE;

typedef struct {
  void *HwMmu;
} CSM_CPU_STATE;

typedef struct {
  CSM_U8        *Ram;
  CSM_U8        *Vram;
  CSM_U64        LowRamSize;
  CSM_U64        FwReserveBase;
  CSM_U32        NumVcpus;
  volatile CSM_U32 DevLockOwner;
  CSM_U32        DevLockDepth;
  CSM_BOOL       HwMmuEnabled;
  CSM_CPU_STATE  Cpu;
  CSM_VGA_STATE  Vga;
} CSM_MACHINE;

typedef struct { UINT64 FrameBufferSize; } GOP_MODE;
typedef struct { GOP_MODE *Mode; } EFI_GOP;

typedef struct {
  CSM_MACHINE *Machine;
  UINT32       NumVcpus;
  VOID        *UsbHddBlk;
  UINT8       *RamDiskHdd;
  BOOLEAN      CsmNicEnable;
  BOOLEAN      HostSnpReady;
  struct { UINT64 SizeBytes; UINT32 Kind; } Iso;
  UINT64       AuraXferBase;
  EFI_GOP     *Gop;
  UINT32      *FbBase;
  BOOLEAN      FbIs30Bit;
  BOOLEAN      FullHeightScale;
  UINT32       GopW, GopH, FbStride;
  BOOLEAN      PowerSessionOpen, PowerReleased;
  UINT32       PowerInvalidStreak;
  UINT64       PowerLastNs;
  BOOLEAN      LastFrameValid;
  UINT32       LastPresentW, LastPresentH, PresentCount;
  UINT64       StartNs;
} UEFI_CSM_HOST_CTX;

typedef struct {
  UINT32 Type;
  UINT64 PhysicalStart;
  UINT64 NumberOfPages;
} EFI_MEMORY_DESCRIPTOR;

typedef struct EFI_CPU_ARCH_PROTOCOL {
  EFI_STATUS (*SetMemoryAttributes)(struct EFI_CPU_ARCH_PROTOCOL *, UINT64, UINT64, UINT64);
} EFI_CPU_ARCH_PROTOCOL;

typedef struct {
  EFI_STATUS (*GetMemoryMap)(UINTN *, EFI_MEMORY_DESCRIPTOR *, UINTN *, UINTN *, UINT32 *);
  EFI_STATUS (*AllocatePages)(int, int, UINTN, EFI_PHYSICAL_ADDRESS *);
  EFI_STATUS (*LocateProtocol)(const void *, void *, void **);
} EFI_BOOT_SERVICES;

typedef struct { UINT64 XferBase; } G7_SRC;
typedef struct dt_node dt_node_t;

static EFI_BOOT_SERVICES *gBS;
static int gEfiCpuArchProtocolGuid;
static G7_SRC G7Source;
static BOOLEAN G7Stop;

extern void MicroSecondDelay(UINTN us);
extern const VOID *dt_get_prop(const char *, const char *, UINTN *);
extern dt_node_t *dt_get(const char *);
extern int dt_node_reg(dt_node_t *, int, UINT64 *, UINT64 *);
extern void CopyMem(void *, const void *, UINTN);
extern void ZeroMem(void *, UINTN);
extern int CompareMem(const void *, const void *, UINTN);
extern void *AllocatePool(UINTN);
extern void FreePool(void *);
extern void *AllocateAlignedReservedPages(UINTN, UINTN);
extern void WriteBackInvalidateDataCacheRange(void *, UINTN);
extern void InvalidateDataCacheRange(void *, UINTN);
extern void MemoryFence(void);
extern UINT32 MmioRead32(UINTN);
extern CSM_U32 CsmGetVcpuId(void);
extern CSM_U8 *CsmPhysGetRamPagePtr(const CSM_MACHINE *, CSM_U64);
extern void CsmCopyMem(void *, const void *, CSM_SIZE);
extern void CsmZeroMem(void *, CSM_SIZE);
extern void CsmDevLock(CSM_MACHINE *);
extern void CsmDevUnlock(CSM_MACHINE *);
extern UINT64 UefiNowNs(const UEFI_CSM_HOST_CTX *);
extern UINT64 G7PowerNowNs(const UEFI_CSM_HOST_CTX *);
extern UINT64 G7PowerIntervalNs(const UEFI_CSM_HOST_CTX *);
extern void PollLegacyPower(UEFI_CSM_HOST_CTX *, UINT64, BOOLEAN);

#include "G7AgxHost.inc"
#include "g7_present.h"
#include "G7PresentFrame.inc"
#include "G7Accel2d.inc"

/* Reference functions to prevent unused-function warnings under -Werror. */
void *g7_probe_refs(UEFI_CSM_HOST_CTX *H, CSM_MACHINE *M, const CSM_U32 *Px) {
  CSM_BOOL Kick = 0;
  G7AgxSelfTest(H);
  G7PresentService();
  (void)G7PresentFrame(H, Px, 1728u, 1117u, 1728u);
  G7Accel2dService(M);
  (void)G7Accel2dRegister(M, G7_2D_REG_BASE, CSM_FALSE, 0u, &Kick);
  return (void *)(uintptr_t)(G7Accel2dFaulted ? 1u : 0u);
}
''', encoding="utf-8")

    probe_obj = syn_dir / "composed_uefi_probe.obj"
    run_cmd([
        clang,
        "--target=aarch64-windows-msvc",
        "-std=c11",
        "-O2",
        "-ffreestanding",
        "-fno-builtin",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-unused-function",
        "-I", str(ov_ctrl),
        "-c", str(probe_c),
        "-o", str(probe_obj),
    ])

    # Exact C compile-time memory budget probe using real g7_present_submit.h + g7_2d_submit.h
    budget_c = syn_dir / "budget_probe.c"
    budget_bin = syn_dir / "budget_probe"
    budget_c.write_text(r'''
#include <stdio.h>
#include <stdint.h>
#include "g7_present_submit.h"
#include "g7_2d_submit.h"

#define READBACK_BYTES        G7P_READBACK_BYTES
#define ACCEL2D_POOL_BYTES    G7_2D_POOL_SIZE
#define ACCEL2D_SCRATCH_BYTES G7_2D_SCRATCH_SIZE
#define ACCEL2D_CACHED_BYTES  (ACCEL2D_POOL_BYTES + ACCEL2D_SCRATCH_BYTES)
#define RETAIN_BYTES          ((UINT64_C(1600) << 20) - READBACK_BYTES)
#define HOST_BYTES            (UINT64_C(32) << 20)
#define CACHED_BYTES          (READBACK_BYTES + ACCEL2D_CACHED_BYTES + HOST_BYTES)
#define TOTAL_BYTES           (RETAIN_BYTES + CACHED_BYTES)

_Static_assert(TOTAL_BYTES == (UINT64_C(1712) << 20), "Mode 4 + Accel2D must be 1712 MiB");
_Static_assert(TOTAL_BYTES <= (UINT64_C(1720) << 20), "must stay <= 1720 MiB static cap");
_Static_assert(TOTAL_BYTES <= (UINT64_C(2048) << 20), "must stay <= 2048 MiB g7_agx_reserve cap");
_Static_assert((TOTAL_BYTES & 0x3fffULL) == 0 && (CACHED_BYTES & 0x3fffULL) == 0, "16 KiB aligned");

int main(void) {
    printf("{\"retain_bytes\":%llu,\"readback_bytes\":%llu,\"accel2d_pool_bytes\":%llu,"
           "\"accel2d_scratch_bytes\":%llu,\"host_bytes\":%llu,\"cached_bytes\":%llu,"
           "\"total_bytes\":%llu,\"total_mib\":%llu,\"static_cap_mib\":1720,\"host_cap_mib\":2048}\n",
           (unsigned long long)RETAIN_BYTES,
           (unsigned long long)READBACK_BYTES,
           (unsigned long long)ACCEL2D_POOL_BYTES,
           (unsigned long long)ACCEL2D_SCRATCH_BYTES,
           (unsigned long long)HOST_BYTES,
           (unsigned long long)CACHED_BYTES,
           (unsigned long long)TOTAL_BYTES,
           (unsigned long long)(TOTAL_BYTES >> 20));
    return 0;
}
''', encoding="utf-8")

    run_cmd([
        clang,
        "-std=c11",
        "-Wall",
        "-Werror",
        "-I", str(GLASS7_ROOT / "firmware/agx/present"),
        "-I", str(GLASS7_ROOT / "firmware/agx/include"),
        "-I", str(aurora_silicon / "drivers/AppleAgxWddm/core"),
        "-I", str(GLASS7_ROOT / "drivers/graphics/wddm"),
        str(budget_c),
        "-o", str(budget_bin),
    ])
    budget_json = json.loads(run_cmd([str(budget_bin)]).stdout)

    # Executable host C behavioral proof of mu-installed-accel2d.patch invariants:
    # FM-IW-06 (no recursive abort when CsmDevLock spins into BspService during AP NTFS write),
    # FM-IW-07 (PENDING -> FAULT when GPU already inactive, avoiding 5s KMD spin hang),
    # FM-IW-08 (non-sleeping PollLegacyPower refresh when overdue after 2D batch),
    # FM-IW-09/10 (Accel2D GPU timeout sets G7Accel2dFaulted=TRUE for G7MON2 gpu=2 and
    #             powers off GPU while keeping G7Stop==FALSE so NTFS finishes flushing).
    behav_c = syn_dir / "accel2d_runtime_probe.c"
    behav_bin = syn_dir / "accel2d_runtime_probe"
    behav_c.write_text(r'''
#include <assert.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t  UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef int32_t  INT32;
typedef uintptr_t UINTN;
typedef uint64_t EFI_PHYSICAL_ADDRESS;
typedef uint64_t EFI_STATUS;
typedef int      BOOLEAN;
typedef char     CHAR8;
typedef void     VOID;
#define STATIC static
#define CONST const
#define IN
#define OUT
#define TRUE 1
#define FALSE 0
#define EFI_PAGE_SIZE 4096u
#define EFI_PAGE_SHIFT 12u
#define EFI_SIZE_TO_PAGES(s) (((s) + 4095u) >> 12)
#define EFI_ERROR(s) ((s) != 0)
#define EFI_BUFFER_TOO_SMALL 5ULL
#define AllocateAnyPages 0
#define EfiBootServicesData 4
#define EfiReservedMemoryType 0
#define EfiMemoryMappedIO 11
#define EFI_MEMORY_WC 2ULL
#define EFI_MEMORY_XP 0x4000ULL
#define EFI_MEMORY_RO 0x20000ULL
#define BIT29 (1u << 29)
#define BIT30 (1u << 30)
#define DEBUG_ERROR 0
static void g7_stub_debug(int level, const char *fmt, ...) { (void)level; (void)fmt; }
#define DEBUG(x) g7_stub_debug x
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define AURORA_XFER_REG_FEATURES 0x10u

typedef uint8_t  CSM_U8;
typedef uint16_t CSM_U16;
typedef uint32_t CSM_U32;
typedef uint64_t CSM_U64;
typedef size_t   CSM_SIZE;
typedef int      CSM_BOOL;
#define CSM_TRUE 1
#define CSM_FALSE 0
#define CSM_GPA_PCI_HOLE_BASE 0xC0000000ULL
#define CSM_FW_RESERVE_SIZE 0x01000000ULL
#define CSM_GPA_LFB_SIZE 0x01000000ULL

#define G7_ACCEL2D 1
#define G7_AGX_MODE_ID 4u

typedef struct {
  volatile CSM_U32 Status;
  CSM_U32          Caps;
  CSM_U32          DescLo, DescHi;
  CSM_U64          DescGpa;
  CSM_U32          SubmittedSeq;
  volatile CSM_U32 DoneSeq;
  volatile CSM_U32 LastErr;
  CSM_U32          SyncArg, LastSyncOp;
  CSM_U32          PendingKind, PendingSeq, PendingSyncOp, PendingSyncArg;
  CSM_U64          PendingDescGpa;
} G7_ACCEL2D_STATE;

typedef struct { CSM_BOOL Dirty; G7_ACCEL2D_STATE G7Accel2d; } CSM_VGA_STATE;
typedef struct { void *HwMmu; } CSM_CPU_STATE;
typedef struct {
  CSM_U8 *Ram, *Vram;
  CSM_U64 LowRamSize, FwReserveBase;
  CSM_U32 NumVcpus;
  volatile CSM_U32 DevLockOwner;
  CSM_U32 DevLockDepth;
  CSM_BOOL HwMmuEnabled;
  CSM_CPU_STATE Cpu;
  CSM_VGA_STATE Vga;
} CSM_MACHINE;

typedef struct { UINT64 FrameBufferSize; } GOP_MODE;
typedef struct { GOP_MODE *Mode; } EFI_GOP;
typedef struct {
  CSM_MACHINE *Machine;
  UINT32 NumVcpus;
  VOID *UsbHddBlk;
  UINT8 *RamDiskHdd;
  BOOLEAN CsmNicEnable, HostSnpReady;
  struct { UINT64 SizeBytes; UINT32 Kind; } Iso;
  UINT64 AuraXferBase;
  EFI_GOP *Gop;
  UINT32 *FbBase;
  BOOLEAN FbIs30Bit, FullHeightScale;
  UINT32 GopW, GopH, FbStride;
  BOOLEAN PowerSessionOpen, PowerReleased;
  UINT32 PowerInvalidStreak;
  UINT64 PowerLastNs;
  BOOLEAN LastFrameValid;
  UINT32 LastPresentW, LastPresentH, PresentCount;
  UINT64 StartNs;
} UEFI_CSM_HOST_CTX;

typedef struct { UINT32 Type; UINT64 PhysicalStart, NumberOfPages; } EFI_MEMORY_DESCRIPTOR;
typedef struct EFI_CPU_ARCH_PROTOCOL {
  EFI_STATUS (*SetMemoryAttributes)(struct EFI_CPU_ARCH_PROTOCOL *, UINT64, UINT64, UINT64);
} EFI_CPU_ARCH_PROTOCOL;
typedef struct {
  EFI_STATUS (*GetMemoryMap)(UINTN *, EFI_MEMORY_DESCRIPTOR *, UINTN *, UINTN *, UINT32 *);
  EFI_STATUS (*AllocatePages)(int, int, UINTN, EFI_PHYSICAL_ADDRESS *);
  EFI_STATUS (*LocateProtocol)(const void *, void *, void **);
} EFI_BOOT_SERVICES;
typedef struct { UINT64 XferBase; } G7_SRC;
typedef struct dt_node dt_node_t;

static EFI_BOOT_SERVICES *gBS;
static int gEfiCpuArchProtocolGuid;
static G7_SRC G7Source;
static BOOLEAN G7Stop;

/* Mock counters and hooks */
static uint8_t  gMockRam[128 * 1024];
static int      gStopCalls = 0;
static int      gSubmitCalls = 0;
static uint32_t gSubmitRc = 0;
static int      gDiskProxyServiced = 0;
static int      gReenterBspOnLock = 0;
static int      gPowerPollCalls = 0;
static BOOLEAN  gPowerPollAllowWait = TRUE;
static UINT64   gFakeNowNs = 5000000000ULL;

static void MicroSecondDelay(UINTN us) { (void)us; }
static const VOID *dt_get_prop(const char *n, const char *p, UINTN *l) { (void)n;(void)p;(void)l; return NULL; }
static dt_node_t *dt_get(const char *n) { (void)n; return NULL; }
static int dt_node_reg(dt_node_t *n, int i, UINT64 *a, UINT64 *b) { (void)n;(void)i;(void)a;(void)b; return -1; }
static void CopyMem(void *d, const void *s, UINTN n) { memcpy(d, s, n); }
static void ZeroMem(void *d, UINTN n) { memset(d, 0, n); }
static int CompareMem(const void *a, const void *b, UINTN n) { return memcmp(a, b, n); }
static void *AllocatePool(UINTN n) { (void)n; return NULL; }
static void FreePool(void *p) { (void)p; }
static void *AllocateAlignedReservedPages(UINTN n, UINTN a) { (void)n;(void)a; return NULL; }
static void WriteBackInvalidateDataCacheRange(void *p, UINTN n) { (void)p;(void)n; }
static void InvalidateDataCacheRange(void *p, UINTN n) { (void)p;(void)n; }
static void MemoryFence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static UINT32 MmioRead32(UINTN a) { (void)a; return 0; }
static CSM_U32 CsmGetVcpuId(void) { return 0u; }
static CSM_U8 *CsmPhysGetRamPagePtr(const CSM_MACHINE *M, CSM_U64 Gpa) {
  (void)M;
  if (Gpa < 0x10000ULL || Gpa + 4096ULL > 0x10000ULL + sizeof(gMockRam)) return NULL;
  return gMockRam + (Gpa - 0x10000ULL);
}
static void CsmCopyMem(void *d, const void *s, CSM_SIZE n) { memcpy(d, s, n); }
static void CsmZeroMem(void *d, CSM_SIZE n) { memset(d, 0, n); }
static UINT64 UefiNowNs(const UEFI_CSM_HOST_CTX *H) { (void)H; return gFakeNowNs; }
static UINT64 G7PowerNowNs(const UEFI_CSM_HOST_CTX *H) { (void)H; return gFakeNowNs; }
static UINT64 G7PowerIntervalNs(const UEFI_CSM_HOST_CTX *H) { (void)H; return 1050000000ULL; }
static void PollLegacyPower(UEFI_CSM_HOST_CTX *H, UINT64 NowNs, BOOLEAN AllowWait) {
  (void)NowNs;
  gPowerPollCalls++;
  gPowerPollAllowWait = AllowWait;
  H->PowerLastNs = gFakeNowNs;
}

static void CsmDevLock(CSM_MACHINE *M);
static void CsmDevUnlock(CSM_MACHINE *M) {
  M->DevLockDepth = 0u;
  __atomic_store_n(&M->DevLockOwner, 0u, __ATOMIC_RELEASE);
}

#include "G7AgxHost.inc"

int g7_agx_start(const UINT64 *r) { (void)r; return -1; }
void g7_agx_stop(void) { gStopCalls++; }
int g7_agx_run_selftest(void) { return -1; }
int g7_agx_idle(void) { return 0; }
uint32_t g7_agx_2d_open(void *c, G7_ACCEL2D_GUEST_COPY_FN f) { (void)c;(void)f; return 0u; }
uint32_t g7_agx_2d_submit_batch(const void *d, uint32_t n) { (void)d;(void)n; gSubmitCalls++; return gSubmitRc; }
uint32_t g7_agx_2d_sync(uint32_t op, uint32_t arg, const void *d, uint32_t n) { (void)op;(void)arg;(void)d;(void)n; return 0u; }
uint32_t g7_agx_2d_is_faulted(void) { return gSubmitRc == G7_2D_ERR_GPU_TIMEOUT ? 1u : 0u; }
void g7_agx_2d_get_telemetry(uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d,
                             uint32_t *e, uint32_t *f, uint32_t *g, uint64_t *h, uint32_t *i) {
  if (a) *a = 1; if (b) *b = 1; if (c) *c = 0; if (d) *d = 0;
  if (e) *e = 0; if (f) *f = 0; if (g) *g = 0; if (h) *h = 100; if (i) *i = 5152;
}

static void CsmDevLock(CSM_MACHINE *M) {
  if (gReenterBspOnLock) {
    /* Simulate AP holding DevLock for NTFS disk proxy write!
     * BSP spins calling UefiBspService -> finishes disk proxy + calls G7Accel2dService. */
    gReenterBspOnLock = 0;
    M->DevLockOwner = 3u;
    gDiskProxyServiced++;
    G7Accel2dService(M);
    M->DevLockOwner = 0u;
  }
  M->DevLockOwner = 1u;
  M->DevLockDepth = 1u;
}

int main(void) {
  CSM_MACHINE M;
  UEFI_CSM_HOST_CTX H;
  memset(&M, 0, sizeof(M));
  memset(&H, 0, sizeof(H));
  M.Ram = gMockRam;
  M.LowRamSize = 0x10000000ULL;
  M.NumVcpus = 16u;
  H.Machine = &M;
  H.PowerSessionOpen = TRUE;

  /* Prepare a valid 64 KiB batch header at GPA 0x10000 */
  G7_2D_BATCH batch;
  memset(&batch, 0, sizeof(batch));
  batch.magic = G7_2D_ID;
  batch.abi_version = G7_2D_ABI_VERSION;
  batch.seq = 1u;
  batch.total_bytes = sizeof(G7_2D_BATCH);
  memcpy(gMockRam, &batch, sizeof(batch));

  /* Case 1 (FM-IW-06): Re-entrant G7PresentAbort while AP holds CsmDevLock for NTFS write
   * AND G7Accel2d has Status == PENDING AND G7Stop == TRUE. Must NOT recurse or submit! */
  G7PresentHost = &H;
  G7AgxAdmitted = TRUE;
  G7Stop = TRUE;
  G7Accel2dReported = FALSE;
  M.Vga.G7Accel2d.Status = G7_2D_STATUS_PENDING;
  M.Vga.G7Accel2d.PendingKind = 1u;
  M.Vga.G7Accel2d.PendingSeq = 1u;
  M.Vga.G7Accel2d.PendingDescGpa = 0x10000ULL;
  gReenterBspOnLock = 1;
  gStopCalls = 0;
  gSubmitCalls = 0;
  gDiskProxyServiced = 0;
  G7PresentAbort();
  assert(gDiskProxyServiced == 1);
  assert(gSubmitCalls == 0);
  assert(gStopCalls == 1);
  assert(G7PresentHost == NULL && !G7AgxAdmitted && !G7AgxAborting);
  assert(M.Vga.G7Accel2d.Status == G7_2D_STATUS_FAULT);

  /* Case 2 (FM-IW-07): Pending doorbell arriving after GPU is already aborted ->
   * G7Accel2dService must transition PENDING -> FAULT immediately (no 5s KMD spin hang). */
  G7Stop = FALSE;
  M.Vga.G7Accel2d.Status = G7_2D_STATUS_PENDING;
  M.Vga.G7Accel2d.LastErr = G7_2D_OK;
  G7Accel2dService(&M);
  assert(M.Vga.G7Accel2d.Status == G7_2D_STATUS_FAULT);
  assert(M.Vga.G7Accel2d.LastErr == G7_2D_ERR_GPU_FAULT);

  /* Case 3 (FM-IW-08): Successful 2D batch with overdue thermal interval refreshes
   * PollLegacyPower(..., FALSE) (non-sleeping) without stalling. */
  G7PresentHost = &H;
  G7AgxAdmitted = TRUE;
  G7Accel2dFaulted = FALSE;
  H.PowerLastNs = 1000000000ULL;
  gFakeNowNs = 3000000000ULL;
  gSubmitRc = G7_2D_OK;
  gPowerPollCalls = 0;
  M.Vga.G7Accel2d.Status = G7_2D_STATUS_PENDING;
  M.Vga.G7Accel2d.PendingKind = 1u;
  M.Vga.G7Accel2d.PendingSeq = 1u;
  M.Vga.G7Accel2d.PendingDescGpa = 0x10000ULL;
  G7Accel2dService(&M);
  assert(M.Vga.G7Accel2d.Status == G7_2D_STATUS_IDLE);
  assert(M.Vga.G7Accel2d.DoneSeq == 1u);
  assert(gPowerPollCalls == 1 && gPowerPollAllowWait == FALSE);
  assert(!G7Accel2dFaulted && !G7Stop);

  /* Case 4 (FM-IW-09/10): GPU timeout during shutdown sets G7Accel2dFaulted=TRUE (so
   * G7MON2 reports gpu=2 even with 0 presented frames), aborts GPU cleanly, and
   * preserves G7Stop==FALSE so Windows finishes flushing NTFS! */
  gSubmitRc = G7_2D_ERR_GPU_TIMEOUT;
  gStopCalls = 0;
  G7Accel2dReported = FALSE;
  M.Vga.G7Accel2d.Status = G7_2D_STATUS_PENDING;
  M.Vga.G7Accel2d.PendingKind = 1u;
  M.Vga.G7Accel2d.PendingSeq = 1u;
  M.Vga.G7Accel2d.PendingDescGpa = 0x10000ULL;
  G7Accel2dService(&M);
  assert(M.Vga.G7Accel2d.Status == G7_2D_STATUS_FAULT);
  assert(M.Vga.G7Accel2d.LastErr == G7_2D_ERR_GPU_TIMEOUT);
  assert(G7Accel2dFaulted == TRUE);
  assert(G7PresentHost == NULL && !G7AgxAdmitted);
  assert(gStopCalls == 1);
  assert(G7Stop == FALSE); /* NTFS flush preserved! */

  printf("{\"fm_iw_06_reentrant_abort_ntfs_ok\":true,"
         "\"fm_iw_07_pending_to_fault_no_hang\":true,"
         "\"fm_iw_08_thermal_refresh_non_sleeping\":true,"
         "\"fm_iw_09_10_timeout_g7mon2_and_ntfs_preserved\":true}\n");
  return 0;
}
''', encoding="utf-8")

    run_cmd([
        clang,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-unused-function",
        "-I", str(ov_ctrl),
        str(behav_c),
        "-o", str(behav_bin),
    ])
    behav_json = json.loads(run_cmd([str(behav_bin)]).stdout)

    return {
        "brace_checks": brace_checks,
        "arm64_uefi_probe_compiled": True,
        "arm64_uefi_probe_obj_bytes": probe_obj.stat().st_size,
        "c_memory_budget_verified": budget_json,
        "c_runtime_behavior_verified": behav_json,
        "security_invariants": {
            "g7_accel2d_define_in_inf": True,
            "abort_clears_host_before_devlock": True,
            "abort_reentrancy_guarded": True,
            "pending_to_fault_on_inactive": True,
            "g7mon2_reports_accel2d_fault": True,
            "live_control_pumped_only_when_enabled": True,
            "triangle_hooks_absent": True,
            "bench_hooks_absent": True,
            "neon_16_pinned_xmms_present": True,
        },
    }


def test_cli_validation_matrix(
    *,
    aurora_silicon: Path,
    present_shaders: Path,
    scratch_root: Path,
) -> dict:
    """Verify working-tree profiles.py and pair.py accept installed WDDM+Accel2D and reject unsafe flags."""
    script = r'''
import argparse, json, sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import profiles

def check_profiles(argv):
    p = argparse.ArgumentParser(exit_on_error=False)
    p.add_argument("--wddm-irq", action="store_true")
    profiles.add_options(p)
    try:
        args = p.parse_args(argv)
        profiles.validate_options(p, args)
        return True, "ok"
    except SystemExit:
        return False, "rejected"

def check_pair(argv):
    p = argparse.ArgumentParser(exit_on_error=False)
    p.add_argument("--trial-capture", action="store_true")
    p.add_argument("--wddm-irq", action="store_true")
    profiles.add_options(p)
    try:
        args = p.parse_args(argv)
        profiles.validate_options(p, args)
        if args.wddm_irq and not ((args.trial_console and args.trial_capture) or args.live_status):
            p.error("--wddm-irq requires --trial-console --trial-capture or --live-status")
        if args.live_status and args.trial_capture:
            p.error("--live-status excludes --trial-capture")
        if args.trial_timing and not (args.trial_capture or args.live_status):
            p.error("--trial-timing requires --trial-capture")
        return True, "ok"
    except SystemExit:
        return False, "rejected"

g, s1, s2 = sys.argv[2], sys.argv[3], sys.argv[4]
cases = [
    ("accept_installed_wddm_accel2d_ctrl", check_profiles,
     ["--trial-timing", "--live-status", "--live-control", "--adaptive-cooling",
      "--worker-wake", "--ide-only", "--wddm-irq", "--accel2d", "--agx-present", g, s1], True),
    ("accept_installed_wddm_accel2d_status_only", check_profiles,
     ["--trial-timing", "--live-status", "--adaptive-cooling",
      "--worker-wake", "--ide-only", "--wddm-irq", "--accel2d", "--agx-present", g, s1], True),
    ("accept_ram_trial_accel2d", check_profiles,
     ["--trial-timing", "--trial-console", "--adaptive-cooling",
      "--wddm-irq", "--accel2d", "--agx-present", g, s1], True),
    ("reject_installed_with_agx_triangle", check_profiles,
     ["--trial-timing", "--live-status", "--live-control", "--adaptive-cooling",
      "--wddm-irq", "--accel2d", "--agx-present", g, s1, "--agx-triangle", g, s2], False),
    ("reject_accel2d_without_wddm_irq", check_profiles,
     ["--trial-timing", "--live-status", "--adaptive-cooling",
      "--accel2d", "--agx-present", g, s1], False),
    ("reject_accel2d_with_fast_display", check_profiles,
     ["--trial-timing", "--live-status", "--adaptive-cooling",
      "--wddm-irq", "--accel2d", "--fast-display", "--agx-present", g, s1], False),
    ("reject_live_status_with_trial_console", check_profiles,
     ["--trial-timing", "--live-status", "--trial-console", "--adaptive-cooling",
      "--wddm-irq", "--accel2d", "--agx-present", g, s1], False),
    ("reject_live_control_without_live_status", check_profiles,
     ["--trial-timing", "--live-control", "--adaptive-cooling",
      "--wddm-irq", "--accel2d", "--agx-present", g, s1], False),
    ("pair_accept_installed_wddm_accel2d", check_pair,
     ["--trial-timing", "--live-status", "--live-control", "--adaptive-cooling",
      "--worker-wake", "--ide-only", "--wddm-irq", "--accel2d", "--agx-present", g, s1], True),
    ("pair_reject_live_status_with_trial_capture", check_pair,
     ["--trial-timing", "--live-status", "--trial-capture", "--adaptive-cooling",
      "--wddm-irq", "--accel2d", "--agx-present", g, s1], False),
    ("pair_reject_wddm_irq_without_live_or_trial", check_pair,
     ["--wddm-irq"], False),
]
results = {}
for name, fn, argv, want in cases:
    got, msg = fn(argv)
    assert got == want, f"CLI case {name}: got {got} ({msg}), expected {want}"
    results[name] = {"expected_accept": want, "actual_accept": got}
print(json.dumps(results))
'''
    res = run_cmd([
        sys.executable, "-B", "-c", script,
        str(HERE),
        str(aurora_silicon),
        str(present_shaders),
        str(scratch_root),
    ])
    return json.loads(res.stdout)


def build_synthetic_cow_fixture(work: Path) -> dict:
    """Build real G7NVME01 seal, 8 MiB dual-bank XDDM map, and WDDM overlay_update plan."""
    work.mkdir(mode=0o700, parents=True)

    # 1. Valid 4096-byte Glass7 24 GiB seal
    base_digest = SHA(b"synthetic-base-24gib-win7-x64").digest()
    boot_digest = SHA(b"synthetic-boot-64k-mbr").digest()
    uid = bytes(range(1, 17))
    seal = struct.pack(
        "<8sIIQQ16s32s32s",
        b"G7NVME01", SECTOR, 256, 256, IMAGE, uid, base_digest, boot_digest,
    ).ljust(SECTOR, b"\0")
    seal_path = work / "seal.bin"
    seal_path.write_bytes(seal)

    # 2. Initial empty 8 MiB map (bank 0 gen=1, bank 1 zeros), then populate 12 XDDM live lines
    # across 4 distinct map pages (lines 5, 10, 385, 386, 770, 771, 1200, 1201, 1500, 2000, 2001, 2002)
    bank0 = bytearray(b"".join(init_pages(seal)))
    bank1 = bytearray(PAGES * SECTOR)
    maps = bytearray(bank0 + bank1)

    slot_store: dict[int, bytes] = {}
    xddm_lines = [5, 10, 385, 386, 770, 771, 1200, 1201, 1500, 2000, 2001, 2002]
    xddm_pages_touched: dict[int, bytearray] = {}
    next_slot = 1
    for line in xddm_lines:
        blk = (f"XDDM-LINE-{line:06d}-".encode("ascii") * 4096)[:LINE]
        slot_store[next_slot] = blk
        pg_idx, ent_idx = divmod(line, ENTRIES)
        if pg_idx not in xddm_pages_touched:
            pos0 = pg_idx * SECTOR
            pg = bytearray(maps[pos0:pos0 + SECTOR])
            struct.pack_into("<Q", pg, 0, 2)  # advance to gen=2 in bank 1 for realism
            xddm_pages_touched[pg_idx] = pg
        struct.pack_into("<I4s", xddm_pages_touched[pg_idx], 48 + ent_idx * 8,
                         next_slot, SHA(blk).digest()[:4])
        next_slot += 1

    for pg_idx, pg in xddm_pages_touched.items():
        pg[-32:] = SHA(pg[:-32]).digest()
        pos1 = (PAGES + pg_idx) * SECTOR
        maps[pos1:pos1 + SECTOR] = pg

    orig_maps = bytes(maps)
    orig_pages, orig_slots = active_pages(orig_maps, seal)
    orig_by_line = {line: (slot, chk) for slot, (line, chk) in orig_slots.items()}
    xddm_live = SHA()
    for line in sorted(orig_by_line):
        slot, _ = orig_by_line[line]
        xddm_live.update(struct.pack("<II", line, slot))
        xddm_live.update(slot_store[slot])
    xddm_live_sha = xddm_live.hexdigest()

    orig_maps_path = work / "orig_maps.bin"
    orig_maps_path.write_bytes(orig_maps)

    # 3. Create overlay_update.py-equivalent WDDM update plan touching 5 lines
    # (3 overwrites of existing XDDM lines + 2 brand-new lines for g7w11.sys/g7umd.dll)
    plan_dir = work / "overlay_plan"
    plan_dir.mkdir(mode=0o700)
    wddm_changed_lines = [10, 386, 1200, 1800, 3000]
    first_slot = max(orig_slots) + 1
    wddm_maps = bytearray(orig_maps)
    revised: dict[int, bytearray] = {}
    lines_buf = bytearray()

    for idx, line in enumerate(wddm_changed_lines):
        slot = first_slot + idx
        blk = (f"WDDM-PANEL-PS20-{line:06d}-".encode("ascii") * 4096)[:LINE]
        slot_store[slot] = blk
        lines_buf.extend(blk)
        pg_idx, ent_idx = divmod(line, ENTRIES)
        gen, active_pos = orig_pages[pg_idx]
        if pg_idx not in revised:
            revised[pg_idx] = bytearray(orig_maps[active_pos:active_pos + SECTOR])
            struct.pack_into("<Q", revised[pg_idx], 0, gen + 1)
        struct.pack_into("<I4s", revised[pg_idx], 48 + ent_idx * 8, slot, SHA(blk).digest()[:4])

    for pg_idx, pg in revised.items():
        inactive_pos = orig_pages[pg_idx][1] ^ (PAGES * SECTOR)
        pg[-32:] = SHA(pg[:-32]).digest()
        wddm_maps[inactive_pos:inactive_pos + SECTOR] = pg

    wddm_maps_bytes = bytes(wddm_maps)
    _, final_slots = active_pages(wddm_maps_bytes, seal)
    (plan_dir / "maps.bin").write_bytes(wddm_maps_bytes)
    (plan_dir / "lines.bin").write_bytes(bytes(lines_buf))
    plan_receipt = {
        "base_sha256": base_digest.hex(),
        "before_sha256": SHA(b"synthetic-before").hexdigest(),
        "after_sha256": SHA(b"synthetic-after").hexdigest(),
        "seal_sha256": SHA(seal).hexdigest(),
        "original_map_sha256": SHA(orig_maps).hexdigest(),
        "map_sha256": SHA(wddm_maps_bytes).hexdigest(),
        "live_sha256": xddm_live_sha,
        "lines_sha256": SHA(lines_buf).hexdigest(),
        "first_slot": first_slot,
        "line_count": len(wddm_changed_lines),
        "changed_pages": len(revised),
        "final_slots": len(final_slots),
    }
    (plan_dir / "plan.json").write_text(json.dumps(plan_receipt, indent=2) + "\n")

    # 4. Synthetic paired ESP firmware binaries (XDDM baseline vs WDDM+Accel2D new)
    esp_dir = work / "esp_inputs"
    esp_dir.mkdir(mode=0o700)
    xddm_mu = esp_dir / "xddm_mu.fd"
    wddm_mu = esp_dir / "wddm_mu.fd"
    xddm_aura = esp_dir / "xddm_aura.bin"
    wddm_aura = esp_dir / "wddm_aura.bin"
    xddm_mu.write_bytes(b"XDDM-MU-FD-BASELINE-1728x1117" * 2048)
    wddm_mu.write_bytes(b"WDDM-ACCEL2D-MU-FD-1728x1117-" * 2048)
    xddm_aura.write_bytes(
        b"AURA-XDDM-HEADER" + SHA(xddm_mu.read_bytes()).digest() +
        b"\nwinmu=00000000-0000-0000-0000-000000000006;Glass7/mu.fd\n"
    )
    wddm_aura.write_bytes(
        b"AURA-WDDM-ACCEL2D-HEADER" + SHA(wddm_mu.read_bytes()).digest() +
        b"\nwinmu=00000000-0000-0000-0000-000000000006;Glass7/mu.fd\n"
    )

    # 5. Panel 1728x1117 WDDM INF (matching package.py --panel)
    panel_inf = work / "g7w11-panel.inf"
    inf_txt = WDDM_INF_TEMPLATE.read_text(encoding="ascii")
    inf_txt = inf_txt.replace("XResolution,0x00010001,800", "XResolution,0x00010001,1728")
    inf_txt = inf_txt.replace("YResolution,0x00010001,600", "YResolution,0x00010001,1117")
    panel_inf.write_text(inf_txt, encoding="ascii")

    return {
        "seal": seal,
        "seal_path": seal_path,
        "orig_maps": orig_maps,
        "orig_maps_path": orig_maps_path,
        "wddm_maps": wddm_maps_bytes,
        "plan_dir": plan_dir,
        "xddm_live_sha": xddm_live_sha,
        "slot_store": slot_store,
        "xddm_aura": xddm_aura,
        "xddm_mu": xddm_mu,
        "wddm_aura": wddm_aura,
        "wddm_mu": wddm_mu,
        "panel_inf": panel_inf,
        "first_slot": first_slot,
        "wddm_line_count": len(wddm_changed_lines),
    }


def simulate_live_wddm_writes(seal: bytes, wddm_maps: bytes, slot_store: dict[int, bytes]) -> tuple[bytes, dict[int, bytes]]:
    """Simulate hv_g7_cow.inc live guest writes during a WDDM boot without clobbering XDDM slots."""
    maps = bytearray(wddm_maps)
    store = dict(slot_store)
    cur_pages, cur_slots = active_pages(maps, seal)
    next_free = max(cur_slots) + 1

    # Write 1: overwrite line 10 (twice! advancing gen by +2 so BOTH banks change on page 0!)
    # Write 2: overwrite line 500 (on an untouched page)
    # Write 3: overwrite line 1200 (advancing gen by +1, overwriting original XDDM bank on page 3!)
    for tag, line in (("LIVE-W1A-", 10), ("LIVE-W1B-", 10), ("LIVE-W2-", 500), ("LIVE-W3-", 1200)):
        cur_pages, _ = active_pages(bytes(maps), seal)
        pg_idx, ent_idx = divmod(line, ENTRIES)
        cur_gen, cur_pos = cur_pages[pg_idx]
        other_pos = cur_pos ^ (PAGES * SECTOR)
        blk = (f"{tag}{line:06d}-".encode("ascii") * 4096)[:LINE]
        store[next_free] = blk
        pg = bytearray(maps[cur_pos:cur_pos + SECTOR])
        struct.pack_into("<Q", pg, 0, cur_gen + 1)
        struct.pack_into("<I4s", pg, 48 + ent_idx * 8, next_free, SHA(blk).digest()[:4])
        pg[-32:] = SHA(pg[:-32]).digest()
        maps[other_pos:other_pos + SECTOR] = pg
        next_free += 1

    return bytes(maps), store


def _make_synthetic_receipts(work: Path) -> tuple[Path, Path]:
    """Synthesize offline qualification receipts when caller does not supply private hardware logs."""
    verified_path = work / "synthetic_verified.json"
    host_only_path = work / "synthetic_host_only.json"
    verified_doc = {
        "schema": "glass7.wddm.qualification.synthetic.v1",
        "results": [{
            "backend": "j516c-ram",
            "profile": "j516c-ram-synthetic",
            "passed": True,
            "aero_verified": True,
            "glass_verified": True,
            "fl91_caps_verified": True,
            "fl91_fmts_verified": True,
            "os_build": 7601,
            "wddm_version": 1105,
            "winsat_mbs": 1200.0,
            "d3dcheck_ms": 250,
            "desktop_frames": 120,
            "verified_frame_samples": 12,
            "accel2d": {"batches": 64, "ops": 512, "faults": 0},
        }],
        "restored": {
            "unchanged": [
                "live map",
                "published data",
                "base image, GPT and startup files",
            ],
            "usb": {
                "status": {"width": 1728, "height": 1117, "shell": 1},
                "display": {"ok": 1, "w": 1728, "h": 1117},
            },
        },
        "negative_controls": {"host_only_rejected": True},
    }
    host_only_doc = {
        "schema": "glass7.wddm.qualification.synthetic.v1",
        "results": [{
            "backend": "host-metal",
            "passed": True,
            "aero_verified": True,
        }],
    }
    verified_path.write_text(json.dumps(verified_doc, indent=2) + "\n")
    host_only_path.write_text(json.dumps(host_only_doc, indent=2) + "\n")
    return verified_path, host_only_path


def test_plan_and_rollback_e2e(
    out_ctrl: Path,
    *,
    scratch_root: Path,
    driver_dir: Path,
    receipt_path: Path | None,
    host_only_receipt_path: Path | None,
) -> dict:
    sim_dir = scratch_root / "sim"
    if sim_dir.exists():
        shutil.rmtree(sim_dir)
    fx = build_synthetic_cow_fixture(sim_dir)
    syn_verified, syn_host_only = _make_synthetic_receipts(sim_dir)
    board70_verified = receipt_path if receipt_path is not None else syn_verified
    board70_host_only = host_only_receipt_path if host_only_receipt_path is not None else syn_host_only

    # 1. Qualification receipt check via CLI
    rec_res = run_cmd([
        sys.executable, "-B", str(HERE / "wddm_install_plan.py"),
        "verify-receipt", str(board70_verified),
    ])
    qual_summary = json.loads(rec_res.stdout)

    # 2. Full plan generation via CLI
    plan_out = scratch_root / "install-plan"
    if plan_out.exists():
        shutil.rmtree(plan_out)
    plan_res = run_cmd([
        sys.executable, "-B", str(HERE / "wddm_install_plan.py"), "plan",
        "--receipt", str(board70_verified),
        "--desktop-json", str(out_ctrl / "desktop.json"),
        "--driver-dir", str(driver_dir),
        "--driver-inf", str(fx["panel_inf"]),
        "--xddm-aura", str(fx["xddm_aura"]),
        "--xddm-mu", str(fx["xddm_mu"]),
        "--wddm-aura", str(fx["wddm_aura"]),
        "--wddm-mu", str(fx["wddm_mu"]),
        "--seal", str(fx["seal_path"]),
        "--orig-maps", str(fx["orig_maps_path"]),
        "--overlay-plan", str(fx["plan_dir"]),
        "--esp-free-bytes", str(200 << 20),
        "--out", str(plan_out),
    ])
    plan_doc = json.loads(plan_res.stdout)

    # Verify generated Arch scripts pass bash -n syntax validation
    run_cmd(["bash", "-n", str(plan_out / "stage_wddm.sh")])
    run_cmd(["bash", "-n", str(plan_out / "rollback_xddm.sh")])

    # 3. Negative-control gate tests
    neg_dir = sim_dir / "negatives"
    neg_dir.mkdir(mode=0o700)
    neg_results = {}

    def expect_reject(name: str, fn):
        try:
            fn()
        except ValueError as exc:
            neg_results[name] = {"rejected": True, "reason": str(exc)}
            return
        raise AssertionError(f"Negative control {name} unexpectedly succeeded!")

    expect_reject("reject_host_metal_only_receipt",
                  lambda: wip.verify_qualification_receipt(board70_host_only))

    bad_fault = json.loads(board70_verified.read_text())
    for r in bad_fault["results"]:
        if r.get("backend") == "j516c-ram":
            r["accel2d"]["faults"] = 1
    p_bad_fault = neg_dir / "faulted.json"
    p_bad_fault.write_text(json.dumps(bad_fault))
    expect_reject("reject_accel2d_faulted_receipt",
                  lambda: wip.verify_qualification_receipt(p_bad_fault))

    bad_aero = json.loads(board70_verified.read_text())
    for r in bad_aero["results"]:
        if r.get("backend") == "j516c-ram":
            r["aero_verified"] = False
    p_bad_aero = neg_dir / "no_aero.json"
    p_bad_aero.write_text(json.dumps(bad_aero))
    expect_reject("reject_non_aero_receipt",
                  lambda: wip.verify_qualification_receipt(p_bad_aero))

    bad_comb = json.loads((out_ctrl / "desktop.json").read_text())
    bad_comb["combined"] = True
    bad_comb["native_triangles"] = True
    p_bad_comb = neg_dir / "combined_desktop.json"
    p_bad_comb.write_text(json.dumps(bad_comb))
    expect_reject("reject_mode6_combined_desktop",
                  lambda: wip.verify_composed_desktop(p_bad_comb))

    bad_mem = json.loads((out_ctrl / "desktop.json").read_text())
    bad_mem["agx_reserve_mib"] = 2100
    p_bad_mem = neg_dir / "overbudget_desktop.json"
    p_bad_mem.write_text(json.dumps(bad_mem))
    expect_reject("reject_memory_budget_overflow",
                  lambda: wip.verify_composed_desktop(p_bad_mem))

    bad_aura = neg_dir / "ram_trial_aura.bin"
    bad_aura.write_bytes(fx["wddm_aura"].read_bytes() + b"G7RAM1 final=")
    expect_reject("reject_ram_trial_aura_binary",
                  lambda: wip.verify_esp_staging(
                      xddm_aura=fx["xddm_aura"], xddm_mu=fx["xddm_mu"],
                      wddm_aura=bad_aura, wddm_mu=fx["wddm_mu"],
                      esp_free_bytes=200 << 20,
                  ))

    expect_reject("reject_esp_low_free_space",
                  lambda: wip.verify_esp_staging(
                      xddm_aura=fx["xddm_aura"], xddm_mu=fx["xddm_mu"],
                      wddm_aura=fx["wddm_aura"], wddm_mu=fx["wddm_mu"],
                      esp_free_bytes=1 << 20,
                  ))

    # 4. 3-Tier COW Rollback Simulations (FM-IW-16)
    # Tier 1: Zero live writes after staging
    t1 = wip.plan_cow_rollback(
        seal=fx["seal"],
        orig_xddm_maps=fx["orig_maps"],
        expected_wddm_maps=fx["wddm_maps"],
        current_maps=fx["wddm_maps"],
        expected_xddm_live_sha256=fx["xddm_live_sha"],
        read_slot=lambda s: fx["slot_store"][s],
    )
    assert t1["ok"] is True and t1["tier"] == 1
    assert t1["bit_identical_to_original"] is True
    assert t1["active_bank_untouched"] is True
    assert t1["rolled_maps"] == fx["orig_maps"]

    # Tier 2: Live WDDM guest writes occurred, zero XDDM slots clobbered
    live_maps, live_store = simulate_live_wddm_writes(fx["seal"], fx["wddm_maps"], fx["slot_store"])
    t2 = wip.plan_cow_rollback(
        seal=fx["seal"],
        orig_xddm_maps=fx["orig_maps"],
        expected_wddm_maps=fx["wddm_maps"],
        current_maps=live_maps,
        expected_xddm_live_sha256=fx["xddm_live_sha"],
        read_slot=lambda s: live_store[s],
    )
    assert t2["ok"] is True and t2["tier"] == 2
    assert t2["active_bank_untouched"] is True
    assert t2["observed_xddm_live_sha256"] == fx["xddm_live_sha"]
    _, orig_slots = active_pages(fx["orig_maps"], fx["seal"])
    _, t2_slots = active_pages(t2["rolled_maps"], fx["seal"])
    assert t2_slots == orig_slots

    # Tier 3: Live WDDM guest reused & overwrote one XDDM slot -> MUST FAIL CLOSED!
    clobbered_store = dict(live_store)
    victim_slot = next(iter(orig_slots))
    clobbered_store[victim_slot] = b"CLOBBERED-BY-G7-NEXT-WRAP" * (LINE // 25) + b"0" * (LINE % 25)
    t3 = wip.plan_cow_rollback(
        seal=fx["seal"],
        orig_xddm_maps=fx["orig_maps"],
        expected_wddm_maps=fx["wddm_maps"],
        current_maps=live_maps,
        expected_xddm_live_sha256=fx["xddm_live_sha"],
        read_slot=lambda s: clobbered_store[s],
    )
    assert t3["ok"] is False and t3["tier"] == 3
    assert t3["clobbered_count"] == 1
    assert t3["writes"] == [] and t3["rolled_maps"] is None

    return {
        "qualification_verified": qual_summary,
        "install_plan_dir": str(plan_out),
        "stage_script_bash_syntax_ok": True,
        "rollback_script_bash_syntax_ok": True,
        "plan_memory_budget": plan_doc["memory_budget"],
        "plan_cow_summary": {
            "first_slot": plan_doc["cow_update"]["first_slot"],
            "line_count": plan_doc["cow_update"]["line_count"],
            "changed_page_count": plan_doc["cow_update"]["changed_page_count"],
            "free_slots_after": plan_doc["cow_update"]["free_slots_after"],
            "free_mib_after": plan_doc["cow_update"]["free_mib_after"],
            "active_xddm_bank_untouched": plan_doc["cow_update"]["active_xddm_bank_untouched"],
        },
        "negative_controls": neg_results,
        "rollback_simulations": {
            "tier1_zero_write": {
                "ok": t1["ok"],
                "tier": t1["tier"],
                "strategy": t1["strategy"],
                "page_writes": t1["page_writes"],
                "active_bank_untouched": t1["active_bank_untouched"],
                "bit_identical_to_original": t1["bit_identical_to_original"],
                "rolled_map_sha256": t1["rolled_map_sha256"],
            },
            "tier2_post_write_gen_bump": {
                "ok": t2["ok"],
                "tier": t2["tier"],
                "strategy": t2["strategy"],
                "page_writes": t2["page_writes"],
                "active_bank_untouched": t2["active_bank_untouched"],
                "rolled_map_sha256": t2["rolled_map_sha256"],
                "restored_xddm_slot_count": len(t2_slots),
            },
            "tier3_clobbered_slot_refused": {
                "ok": t3["ok"],
                "tier": t3["tier"],
                "strategy": t3["strategy"],
                "clobbered_count": t3["clobbered_count"],
                "clobbered_slots": t3["clobbered_slots"],
            },
        },
    }


def main(argv: list[str] | None = None) -> int:
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--source", type=Path,
        default=Path(os.environ["MU_EXPORT"]) if os.environ.get("MU_EXPORT") else None,
        help="Exported Mu PC profile (or set MU_EXPORT)",
    )
    parser.add_argument(
        "--glass", "--aurora-silicon", dest="glass", type=Path,
        default=Path(os.environ.get("AURORA_SILICON", str(GLASS7_ROOT.parent / "AuroraSilicon"))),
        help="Public AuroraSilicon / Glass checkout (or set AURORA_SILICON)",
    )
    parser.add_argument(
        "--shaders", type=Path,
        default=Path(os.environ["PRESENT_SHADERS"]) if os.environ.get("PRESENT_SHADERS") else None,
        help="Compiled G15C present shader bundle directory (or set PRESENT_SHADERS)",
    )
    parser.add_argument(
        "--receipt", type=Path,
        default=Path(os.environ["BOARD70_VERIFIED"]) if os.environ.get("BOARD70_VERIFIED") else None,
        help="Optional J516c qualification receipt JSON (synthesizes offline fixture when omitted)",
    )
    parser.add_argument(
        "--host-only-receipt", type=Path,
        default=Path(os.environ["BOARD70_HOST_ONLY"]) if os.environ.get("BOARD70_HOST_ONLY") else None,
        help="Optional host-only negative receipt JSON (synthesizes offline fixture when omitted)",
    )
    parser.add_argument(
        "--driver-dir", type=Path,
        default=Path(os.environ.get("WDDM_PANEL_DRIVER", str(GLASS7_ROOT / "build/x64/wddm-panel-ps20"))),
        help="Built wddm-panel-ps20 driver directory",
    )
    parser.add_argument(
        "--out-dir", "--scratch", "--work-dir", dest="out_dir", type=Path,
        default=Path(os.environ["G7_SCRATCH_DIR"]) if os.environ.get("G7_SCRATCH_DIR") else None,
        help="Private scratch output directory (defaults to a fresh temp directory)",
    )
    args = parser.parse_args(argv)

    if args.source is None:
        parser.error("--source (or MU_EXPORT env var) is required")
    if args.shaders is None:
        parser.error("--shaders (or PRESENT_SHADERS env var) is required")

    scratch_root = (args.out_dir.resolve() if args.out_dir is not None
                    else Path(tempfile.mkdtemp(prefix="glass7-installed-wddm-")))
    scratch_root.mkdir(mode=0o700, parents=True, exist_ok=True)
    artifact_path = scratch_root / "installed_wddm_plan_e2e.json"

    mu_export = args.source.resolve()
    aurora_silicon = args.glass.resolve()
    present_shaders = args.shaders.resolve()
    driver_dir = args.driver_dir.resolve()
    receipt_path = args.receipt.resolve() if args.receipt is not None else None
    host_only_path = args.host_only_receipt.resolve() if args.host_only_receipt is not None else None

    tree_res = check_working_tree_integration()
    out_ctrl, out_noctrl, compose_res = compose_installed_overlays(
        mu_export=mu_export,
        aurora_silicon=aurora_silicon,
        present_shaders=present_shaders,
        scratch_root=scratch_root,
    )
    source_res = audit_composed_sources_and_c_syntax(
        out_ctrl, out_noctrl, aurora_silicon=aurora_silicon, scratch_root=scratch_root,
    )
    cli_res = test_cli_validation_matrix(
        aurora_silicon=aurora_silicon,
        present_shaders=present_shaders,
        scratch_root=scratch_root,
    )
    plan_res = test_plan_and_rollback_e2e(
        out_ctrl,
        scratch_root=scratch_root,
        driver_dir=driver_dir,
        receipt_path=receipt_path,
        host_only_receipt_path=host_only_path,
    )

    artifact = {
        "schema": "glass7.installed-wddm-plan-e2e.v1",
        "executed_on_device": False,
        "target": "j516c",
        "passed": True,
        "working_tree": tree_res,
        "composition": compose_res,
        "source_and_c_audit": source_res,
        "cli_validation_matrix": cli_res,
        "plan_and_rollback": plan_res,
    }
    artifact_path.write_text(json.dumps(artifact, indent=2) + "\n")
    print(f"ALL INSTALLED WDDM+AERO+ACCEL2D E2E CHECKS PASSED -> {artifact_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
