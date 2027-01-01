#!/usr/bin/env python3
"""End-to-end verification harness for Glass7 USB xHCI/UHCI/BOT, Native ACPI
Brightness/Backlight/Battery, ACPI S3 Sleep/Resume, and g7power_wmi.exe.

Runs entirely on the build host (never touches J516c hardware or tracked repo state):
1. Composes a scratch prepare.py (--smp-jit --cpus 16) overlay into
   `<out-dir>/overlay` and applies BOTH usb-xhci-uhci.patch and
   acpi-brightness-sleep.patch cleanly (also verifies 1-vCPU overlay application).
2. Recompiles patched AuroraCsmDsdt.asl with iasl (0 errors, 0 warnings) and
   confirms byte-for-byte identity with gAuroraCsmDsdtAml[] in AuroraCsmDsdtAml.h.
3. Builds and runs a host C E2E harness against the REAL patched AuroraCsm
   sources exercising:
     a) UHCI (IRQ 10) & xHCI (IRQ 11) PCI enumeration, zero IRQ collision,
        dynamic IRQ/INTx sync, UHCI Frame List/QH/TD DMA + USB 1.1 HID enum,
        xHCI USB HID Tablet (Port 1) + Keyboard (Port 2) + USB 3.0 BOT Mass
        Storage (Port 3) SCSI INQUIRY / READ FORMAT CAPACITIES /
        READ CAPACITY(10) / READ(10) / WRITE(10) + OOB LBA & RO negative controls.
     b) Real ACPI table generation (RSDP/RSDT/XSDT/FADT/FACS/DSDT/MADT/HPET),
        checksum validation, and iasl -d disassembly verification of _DOD, _BCL,
        _BCM, _BQC, PNP0C0A (_STA/_BIF/_BST), ACPI0003 (_PSR), KBL0, PNP0C02
        I/O reservation, _S3_, _PTS/_WAK, and consistent _PRT IRQ routing.
     c) Brightness/DXP1/KbdBacklight/G9SM round-trips, Display Idle blanking,
        16-CPU SMP PM1a_CNT S3 suspend/resume (Real-Mode CS:IP wake, AP park,
        HW-MMU/JIT flush, PCI/IOAPIC/RAM preservation, WAK_STS), plus negative
        controls (invalid brightness >100, invalid kbd BL >255, missing/OOB
        FACS waking vector, absent J516c S2R prerequisites, host hook refusal).
4. Cross-compiles drivers/smc/g7power_wmi.c -> `<out-dir>/g7power_wmi.exe`
   with -Wall -Wextra -Werror, audits PE32+ AMD64 NT 6.0 headers and zero Ring-3
   port I/O, and executes host behavioral E2E tests across CLI modes & failures.
5. Emits verifiable artifact `<out-dir>/usb_power_e2e.json`.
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
import time

FIRMWARE_DIR = Path(__file__).resolve().parent
GLASS7_ROOT = FIRMWARE_DIR.parent

USB_PATCH = FIRMWARE_DIR / "usb-xhci-uhci.patch"
ACPI_PATCH = FIRMWARE_DIR / "acpi-brightness-sleep.patch"
WMI_SRC = GLASS7_ROOT / "drivers/smc/g7power_wmi.c"
FAILURE_MODES_MD = FIRMWARE_DIR / "USB_POWER_FAILURE_MODES.md"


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


def resolve_tool(env_name: str, tool_name: str, *, prefer_llvm: bool = False) -> Path:
    env_val = os.environ.get(env_name)
    if env_val:
        found = shutil.which(env_val)
        if found:
            return Path(found)
    if prefer_llvm:
        llvm_bin = _brew_llvm_bin()
        if llvm_bin is not None:
            cand = llvm_bin / tool_name
            if cand.is_file() and os.access(cand, os.X_OK):
                return cand
    found = shutil.which(tool_name)
    if found:
        return Path(found)
    if not prefer_llvm:
        llvm_bin = _brew_llvm_bin()
        if llvm_bin is not None:
            cand = llvm_bin / tool_name
            if cand.is_file() and os.access(cand, os.X_OK):
                return cand
    raise RuntimeError(f"missing required tool {tool_name!r} (set {env_name} or install it on PATH)")


def require(cond: bool, msg: str) -> None:
    if not cond:
        raise RuntimeError(f"VERIFY FAILED: {msg}")


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(cmd: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(
            f"Command failed (rc={res.returncode}): {' '.join(cmd)}\n"
            f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    return res


def compose_and_patch(*, mu_export: Path, scratch: Path, overlay_dir: Path, iasl: Path) -> dict:
    mu_csm = mu_export / "Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm"
    scratch.mkdir(parents=True, exist_ok=True)
    prep_out = scratch / "prep_smp16"
    prep_up = scratch / "prep_up"
    for d in (prep_out, prep_up, overlay_dir):
        if d.exists():
            shutil.rmtree(d)

    run([
        sys.executable, "-B", str(FIRMWARE_DIR / "prepare.py"),
        "--source", str(mu_export),
        "--out", str(prep_out),
        "--smp-jit", "--cpus", "16",
    ])
    shutil.copytree(prep_out / "overlay", overlay_dir)

    # Copy remaining AuroraCsm sources from mu_export needed for patches & host build
    for src in mu_csm.iterdir():
        if src.is_file() and src.suffix in (".c", ".h", ".asl"):
            dst = overlay_dir / src.name
            if not dst.exists():
                shutil.copyfile(src, dst)

    # Apply BOTH patches cleanly onto the composed SMP16 overlay
    run(["git", "apply", "--whitespace=nowarn", str(USB_PATCH)], cwd=overlay_dir)
    run(["git", "apply", "--whitespace=nowarn", str(ACPI_PATCH)], cwd=overlay_dir)

    # Verify CsmUsbEnable toggle & physical ExternalUsbBoot isolation in patched UefiHost.c
    uefi_host = (overlay_dir / "AuroraCsmUefiHost.c").read_text()
    require("#define G7_ENABLE_USB 1u" in uefi_host, "G7_ENABLE_USB toggle missing")
    require("H->CsmUsbEnable = (G7_ENABLE_USB != 0u);" in uefi_host, "CsmUsbEnable assignment missing")
    require("H->ExternalUsbBoot = H->CsmUsbEnable = FALSE;" in uefi_host, "ExternalUsbBoot fail-closed missing")
    require("UefiQueryJ516cS2rPrereq" in uefi_host, "J516c S2R prereq check missing")

    # Also verify BOTH patches apply cleanly to a 1-vCPU prepare.py overlay
    run([
        sys.executable, "-B", str(FIRMWARE_DIR / "prepare.py"),
        "--source", str(mu_export),
        "--out", str(prep_up),
    ])
    up_ov = prep_up / "overlay"
    for extra in ("AuroraCsmAudioUsb.h", "AuroraCsmAudioUsb.c", "AuroraCsmAcpi.c",
                  "AuroraCsmCore.c", "AuroraCsmDsdt.asl", "AuroraCsmDsdtAml.h"):
        if not (up_ov / extra).exists():
            shutil.copyfile(mu_csm / extra, up_ov / extra)
    run(["git", "apply", "--whitespace=nowarn", str(USB_PATCH)], cwd=up_ov)
    run(["git", "apply", "--whitespace=nowarn", str(ACPI_PATCH)], cwd=up_ov)

    # Recompile patched AuroraCsmDsdt.asl with iasl and verify byte-exact AML match
    asl_prefix = scratch / "recompiled_dsdt"
    res = run([str(iasl), "-p", str(asl_prefix), str(overlay_dir / "AuroraCsmDsdt.asl")], cwd=overlay_dir)
    require("0 Errors, 0 Warnings" in res.stdout, f"iasl warnings/errors:\n{res.stdout}")
    recompiled_aml = Path(f"{asl_prefix}.aml").read_bytes()

    aml_h = (overlay_dir / "AuroraCsmDsdtAml.h").read_text()
    hex_bytes = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", aml_h)]
    require(bytes(hex_bytes) == recompiled_aml, "AuroraCsmDsdtAml.h does not match iasl-compiled AuroraCsmDsdt.asl")

    return {
        "smp16_overlay_applied": True,
        "up_overlay_applied": True,
        "dsdt_iasl_zero_errors_warnings": True,
        "dsdt_aml_bytes": len(recompiled_aml),
        "dsdt_aml_sha256": hashlib.sha256(recompiled_aml).hexdigest(),
        "usb_patch_sha256": sha256_file(USB_PATCH),
        "acpi_patch_sha256": sha256_file(ACPI_PATCH),
    }


HOST_HARNESS_C = r'''
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "AuroraCsmMachine.h"

/* Minimal host stubs for AArch64-only JIT / EL1 HW-MMU hooks with call counters */
static CSM_U32 gJitInvCount = 0u;
static CSM_U32 gHwMmuFlushCount = 0u;

CSM_SIZE CsmJitContextBytes(void) { return 64u; }
CSM_BOOL CsmJitInit(CSM_MACHINE *M, CSM_SIZE Bytes) { (void)M; (void)Bytes; return CSM_TRUE; }
CSM_BOOL CsmJitInitForVcpu(CSM_MACHINE *M, CSM_U32 V, CSM_SIZE Bytes) { (void)M; (void)V; (void)Bytes; return CSM_TRUE; }
void CsmJitDestroy(CSM_MACHINE *M) { (void)M; }
void CsmJitDestroyForVcpu(CSM_MACHINE *M, CSM_U32 V) { (void)M; (void)V; }
void CsmJitInvalidateAll(CSM_MACHINE *M) { (void)M; gJitInvCount++; }
void CsmJitInvalidatePage(CSM_MACHINE *M, CSM_U64 P) { (void)M; (void)P; }
CSM_U32 CsmJitRunBurst(CSM_MACHINE *M, CSM_U32 MaxInsns) { (void)M; (void)MaxInsns; return 0u; }
void CsmHwMmuFlushAll(CSM_CPU_STATE *Cpu) { (void)Cpu; gHwMmuFlushCount++; }
void CsmHwMmuFlushNonGlobal(CSM_CPU_STATE *Cpu) { (void)Cpu; }
void CsmHwMmuFlushPage(CSM_CPU_STATE *Cpu, CSM_U64 Va) { (void)Cpu; (void)Va; }
void CsmHwMmuOnMarkCodePage(CSM_CPU_STATE *Cpu, CSM_U64 Pa) { (void)Cpu; (void)Pa; }

#define CHECK(cond, msg) do { \
  if (!(cond)) { \
    fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
    return 1; \
  } \
} while (0)

typedef struct {
  CSM_U64 NowNs;
  CSM_U32 BrightCalls;
  CSM_U32 LastBrightPct;
  CSM_U32 LastBrightNits;
  CSM_U32 KblCalls;
  CSM_U32 LastKblLevel;
  CSM_U32 LastKblOn;
  CSM_U32 LastKblOff;
  CSM_U32 BlankCalls;
  CSM_BOOL LastBlank;
  CSM_U32 SuspendCalls;
  CSM_U32 LastWakeVec;
  CSM_U32 SuspendReturnCode;
  CSM_U32 EventSeq[16]; /* 1=blank_on, 2=suspend, 3=blank_off */
  CSM_U32 EventLen;
} TEST_HOST_CTX;

static CSM_U64 TestGetTicksNs(void *Ctx) {
  return ((TEST_HOST_CTX *)Ctx)->NowNs;
}
static void TestSetBrightness(void *Ctx, CSM_U32 Pct, CSM_U32 Nits) {
  TEST_HOST_CTX *H = (TEST_HOST_CTX *)Ctx;
  H->BrightCalls++;
  H->LastBrightPct  = Pct;
  H->LastBrightNits = Nits;
}
static void TestSetKbdBl(void *Ctx, CSM_U32 Level, CSM_U32 OnC, CSM_U32 OffC) {
  TEST_HOST_CTX *H = (TEST_HOST_CTX *)Ctx;
  H->KblCalls++;
  H->LastKblLevel = Level;
  H->LastKblOn    = OnC;
  H->LastKblOff   = OffC;
}
static void TestSetDisplayBlank(void *Ctx, CSM_BOOL Blank) {
  TEST_HOST_CTX *H = (TEST_HOST_CTX *)Ctx;
  H->BlankCalls++;
  H->LastBlank = Blank;
  if (H->EventLen < 16u) {
    H->EventSeq[H->EventLen++] = Blank ? 1u : 3u;
  }
}
static CSM_U32 TestSuspendS3(void *Ctx, CSM_U32 WakingVec) {
  TEST_HOST_CTX *H = (TEST_HOST_CTX *)Ctx;
  H->SuspendCalls++;
  H->LastWakeVec = WakingVec;
  if (H->EventLen < 16u) {
    H->EventSeq[H->EventLen++] = 2u;
  }
  return H->SuspendReturnCode;
}

static CSM_U32 PciRead32(CSM_MACHINE *M, CSM_U8 Dev, CSM_U8 Fn, CSM_U8 Reg) {
  CSM_U32 Addr = 0x80000000u | ((CSM_U32)Dev << 11) | ((CSM_U32)Fn << 8) | (Reg & 0xFCu);
  CsmIoWrite(M, 0x0CF8u, 4u, Addr);
  return CsmIoRead(M, 0x0CFCu, 4u);
}

static void PciWrite8(CSM_MACHINE *M, CSM_U8 Dev, CSM_U8 Fn, CSM_U8 Reg, CSM_U8 Val) {
  CSM_U32 Addr = 0x80000000u | ((CSM_U32)Dev << 11) | ((CSM_U32)Fn << 8) | (Reg & 0xFCu);
  CsmIoWrite(M, 0x0CF8u, 4u, Addr);
  CsmIoWrite(M, (CSM_U16)(0x0CFCu + (Reg & 3u)), 1u, Val);
}

static CSM_U8 AcpiSum(const CSM_U8 *P, CSM_SIZE N) {
  CSM_U8 S = 0u;
  for (CSM_SIZE i = 0; i < N; i++) S = (CSM_U8)(S + P[i]);
  return S;
}

/* xHCI helper: write a 16-byte TRB into guest RAM */
static void WriteTrb(CSM_MACHINE *M, CSM_U64 Gpa, CSM_U64 Param, CSM_U32 Status, CSM_U32 Ctrl) {
  CSM_U8 Buf[16];
  CsmWriteLe64(Buf + 0, Param);
  CsmWriteLe32(Buf + 8, Status);
  CsmWriteLe32(Buf + 12, Ctrl);
  CsmPhysWrite(M, Gpa, 16u, Buf);
}

static void ReadTrb(CSM_MACHINE *M, CSM_U64 Gpa, CSM_U64 *Param, CSM_U32 *Status, CSM_U32 *Ctrl) {
  CSM_U8 Buf[16];
  CsmPhysRead(M, Gpa, 16u, Buf);
  *Param  = CsmReadLe64(Buf + 0);
  *Status = CsmReadLe32(Buf + 8);
  *Ctrl   = CsmReadLe32(Buf + 12);
}

static CSM_U32 XhciMmioRd32(CSM_MACHINE *M, CSM_U32 Off) {
  CSM_U8 B[4];
  CsmPhysRead(M, M->XhciMmioBase + Off, 4u, B);
  return CsmReadLe32(B);
}
static void XhciMmioWr32(CSM_MACHINE *M, CSM_U32 Off, CSM_U32 Val) {
  CSM_U8 B[4];
  CsmWriteLe32(B, Val);
  CsmPhysWrite(M, M->XhciMmioBase + Off, 4u, B);
}
static void XhciMmioWr64(CSM_MACHINE *M, CSM_U32 Off, CSM_U64 Val) {
  CSM_U8 B[8];
  CsmWriteLe64(B, Val);
  CsmPhysWrite(M, M->XhciMmioBase + Off, 8u, B);
}

/* Helper: issue xHCI Command TRB and pop Event Ring entry */
static CSM_U32 XhciRunCmd(CSM_MACHINE *M, CSM_U64 *CmdPtr, CSM_U64 *EvtPtr,
                          CSM_U64 Param, CSM_U32 Ctrl, CSM_U32 *SlotOut) {
  WriteTrb(M, *CmdPtr, Param, 0u, Ctrl | 1u);
  *CmdPtr += 16ULL;
  XhciMmioWr32(M, 0x2000u, 0u);  /* Doorbell 0 = Command Ring */
  CSM_U64 EvP = 0; CSM_U32 EvS = 0, EvC = 0;
  ReadTrb(M, *EvtPtr, &EvP, &EvS, &EvC);
  *EvtPtr += 16ULL;
  if (SlotOut) *SlotOut = (EvC >> 24) & 0xFFu;
  return (EvS >> 24) & 0xFFu;
}

/* Helper: issue xHCI EP0 Control IN transfer (Setup -> Data IN -> Status OUT) */
static CSM_U32 XhciCtrlIn(CSM_MACHINE *M, CSM_U32 SlotId, CSM_U64 *Ep0Ptr, CSM_U64 *EvtPtr,
                          const CSM_U8 Setup[8], CSM_U64 DataGpa, CSM_U32 DataLen, CSM_U32 *RemOut) {
  CSM_U64 Setup64 = CsmReadLe64(Setup);
  WriteTrb(M, *Ep0Ptr, Setup64, 8u, (2u << 10) | (1u << 6) | 1u); /* SETUP, IDT=1 */
  *Ep0Ptr += 16ULL;
  if (DataLen > 0u) {
    WriteTrb(M, *Ep0Ptr, DataGpa, DataLen, (1u << 16) | (3u << 10) | (1u << 5) | (1u << 2) | 1u); /* DATA IN, IOC|ISP */
    *Ep0Ptr += 16ULL;
  }
  WriteTrb(M, *Ep0Ptr, 0ULL, 0u, (4u << 10) | (1u << 5) | 1u); /* STATUS OUT, IOC */
  *Ep0Ptr += 16ULL;
  XhciMmioWr32(M, 0x2000u + SlotId * 4u, 1u); /* Doorbell SlotId, DCI 1 (EP0) */

  CSM_U64 EvP = 0; CSM_U32 EvS = 0, EvC = 0;
  CSM_U32 DataCc = 1u;
  if (DataLen > 0u) {
    ReadTrb(M, *EvtPtr, &EvP, &EvS, &EvC);
    *EvtPtr += 16ULL;
    DataCc = (EvS >> 24) & 0xFFu;
    if (RemOut) *RemOut = EvS & 0xFFFFFFu;
  }
  ReadTrb(M, *EvtPtr, &EvP, &EvS, &EvC); /* Status event */
  *EvtPtr += 16ULL;
  return DataCc;
}

/* Helper: issue USB BOT CBW on EP2 OUT (DCI 4) */
static void BotSendCbw(CSM_MACHINE *M, CSM_U32 SlotId, CSM_U64 *OutPtr, CSM_U64 *EvtPtr,
                       CSM_U64 CbwGpa, CSM_U32 Sig, CSM_U32 Tag, CSM_U32 XferLen,
                       CSM_U8 Flags, const CSM_U8 *Cdb, CSM_U8 CdbLen) {
  CSM_U8 Cbw[31];
  memset(Cbw, 0, sizeof(Cbw));
  CsmWriteLe32(Cbw + 0, Sig);
  CsmWriteLe32(Cbw + 4, Tag);
  CsmWriteLe32(Cbw + 8, XferLen);
  Cbw[12] = Flags;
  Cbw[13] = 0u; /* LUN 0 */
  Cbw[14] = CdbLen;
  memcpy(Cbw + 15, Cdb, CdbLen);
  CsmPhysWrite(M, CbwGpa, 31u, Cbw);

  WriteTrb(M, *OutPtr, CbwGpa, 31u, (1u << 10) | (1u << 5) | 1u); /* NORMAL, IOC */
  *OutPtr += 16ULL;
  XhciMmioWr32(M, 0x2000u + SlotId * 4u, 4u); /* Doorbell DCI 4 = EP2 OUT */

  CSM_U64 EvP = 0; CSM_U32 EvS = 0, EvC = 0;
  ReadTrb(M, *EvtPtr, &EvP, &EvS, &EvC);
  *EvtPtr += 16ULL;
}

static CSM_U32 BotRecvInTrb(CSM_MACHINE *M, CSM_U32 SlotId, CSM_U64 *InPtr, CSM_U64 *EvtPtr,
                            CSM_U64 BufGpa, CSM_U32 Len, CSM_U32 *RemOut) {
  WriteTrb(M, *InPtr, BufGpa, Len, (1u << 10) | (1u << 5) | (1u << 2) | 1u); /* NORMAL, IOC|ISP */
  *InPtr += 16ULL;
  XhciMmioWr32(M, 0x2000u + SlotId * 4u, 3u); /* Doorbell DCI 3 = EP1 IN */

  CSM_U64 EvP = 0; CSM_U32 EvS = 0, EvC = 0;
  ReadTrb(M, *EvtPtr, &EvP, &EvS, &EvC);
  *EvtPtr += 16ULL;
  if (RemOut) *RemOut = EvS & 0xFFFFFFu;
  return (EvS >> 24) & 0xFFu;
}

static void BotSendOutTrb(CSM_MACHINE *M, CSM_U32 SlotId, CSM_U64 *OutPtr, CSM_U64 *EvtPtr,
                          CSM_U64 BufGpa, CSM_U32 Len) {
  WriteTrb(M, *OutPtr, BufGpa, Len, (1u << 10) | (1u << 5) | 1u);
  *OutPtr += 16ULL;
  XhciMmioWr32(M, 0x2000u + SlotId * 4u, 4u);
  CSM_U64 EvP = 0; CSM_U32 EvS = 0, EvC = 0;
  ReadTrb(M, *EvtPtr, &EvP, &EvS, &EvC);
  *EvtPtr += 16ULL;
}

/* Publish a valid (or deliberately odd-seqlock torn) G9SM v1 block at BiosRom + 0xD000 */
static void PublishG9sm(CSM_MACHINE *M, CSM_U32 Seq, CSM_U16 Valid,
                        CSM_U8 Batt, CSM_U8 Ac, CSM_U8 Chg, CSM_S16 Btmp) {
  CSM_U8 *B = M->BiosRom + CSM_BIOS_POWER_OFFSET;
  memset(B, 0, 32u);
  CsmWriteLe32(B + 0, 0x4D533947u);
  B[4] = 1u; B[5] = 32u;
  CsmWriteLe16(B + 6, Valid);
  CsmWriteLe32(B + 8, Seq);
  B[12] = Batt; B[13] = Ac; B[14] = Chg; B[15] = 1u;
  CsmWriteLe16(B + 16, 485u);
  CsmWriteLe16(B + 18, (CSM_U16)Btmp);
  CsmWriteLe16(B + 20, 2100u);
  CsmWriteLe16(B + 22, 2100u);
  CsmWriteLe16(B + 24, 5800u);
  CsmWriteLe16(B + 26, 5800u);
  CsmWriteLe32(B + 28, 0u);
}

int main(int argc, char **argv) {
  const char *DsdtOutPath = (argc > 1) ? argv[1] : "live_dsdt.aml";
  const CSM_U64 RamBytes     = 32ULL * 1024ULL * 1024ULL;
  const CSM_SIZE ScratchSize = 64u * 1024u * 1024u;

  CSM_U8 *Ram     = (CSM_U8 *)calloc(1, (size_t)RamBytes);
  CSM_U8 *Vram    = (CSM_U8 *)calloc(1, (size_t)CSM_GPA_LFB_SIZE);
  CSM_U8 *Scratch = (CSM_U8 *)calloc(1, ScratchSize);
  CSM_MACHINE *M  = (CSM_MACHINE *)calloc(1, sizeof(CSM_MACHINE));
  CHECK(Ram && Vram && Scratch && M, "alloc guest buffers");

  TEST_HOST_CTX HostCtx;
  memset(&HostCtx, 0, sizeof(HostCtx));
  HostCtx.NowNs = 1000000000ULL;

  CSM_HOST_OPS Ops;
  memset(&Ops, 0, sizeof(Ops));
  Ops.Ctx                = &HostCtx;
  Ops.GetTicksNs         = TestGetTicksNs;
  Ops.SetPanelBrightness = TestSetBrightness;
  Ops.SetKbdBacklight    = TestSetKbdBl;
  Ops.SetDisplayBlank    = TestSetDisplayBlank;
  Ops.SuspendS3          = TestSuspendS3;
  Ops.NumVcpus           = 16u;
  Ops.DisableUsb         = 0u; /* USB enabled! */
  Ops.DisableNic         = 1u;
  Ops.DisableAudio       = 0u;

  /* Initialize machine (BootMode Legacy BIOS will fail boot media check,
   * which is expected since no ISO/HDD is attached; CPU/Devices/ACPI/SMBIOS/APs
   * are fully initialized before media boot). */
  (void)CsmMachineInit(M, &Ops, Ram, RamBytes, Vram, Scratch, ScratchSize,
                       CSM_BOOT_LEGACY_BIOS, CSM_FALSE, CSM_FALSE);
  CHECK(M->NumVcpus == 16u && M->ApVcpus != NULL, "16 vCPUs initialized");
  CHECK(M->AcpiRsdpGpa == CSM_GPA_RSDP_BASE, "RSDP GPA");
  CHECK(M->AcpiFacsGpa != 0ULL, "FACS GPA saved in CSM_MACHINE");

  /* =========================================================================
   * SUITE A: USB UHCI + xHCI + HID Tablet/Keyboard + BOT Mass Storage
   * ========================================================================= */

  /* A1: PCI enumeration & IRQ collision elimination */
  {
    CSM_U32 IsaId   = PciRead32(M, 0x01, 0, 0x00);
    CSM_U32 Pirq    = PciRead32(M, 0x01, 0, 0x60);
    CSM_U32 UhciId  = PciRead32(M, 0x01, 2, 0x00);
    CSM_U32 UhciBar = PciRead32(M, 0x01, 2, 0x20);
    CSM_U32 UhciIrq = PciRead32(M, 0x01, 2, 0x3C);
    CSM_U32 XhciId  = PciRead32(M, 0x05, 0, 0x00);
    CSM_U32 XhciBar = PciRead32(M, 0x05, 0, 0x10);
    CSM_U32 XhciIrq = PciRead32(M, 0x05, 0, 0x3C);
    CSM_U32 AhciIrq = PciRead32(M, 0x1F, 2, 0x3C);

    CHECK(IsaId == 0x70008086u, "PIIX3 ISA bridge 8086:7000");
    CHECK((Pirq & 0xFFu) == 11u && ((Pirq >> 8) & 0xFFu) == 10u &&
          ((Pirq >> 16) & 0xFFu) == 11u && ((Pirq >> 24) & 0xFFu) == 10u,
          "PIRQ A=11 B=10 C=11 D=10");
    CHECK(UhciId == 0x70208086u, "UHCI 8086:7020");
    CHECK(UhciBar == (CSM_PIO_UHCI_BASE | 1u), "UHCI BAR4 0xC041");
    CHECK((UhciIrq & 0xFFu) == 10u && ((UhciIrq >> 8) & 0xFFu) == 4u, "UHCI IRQ 10 INTD#");
    CHECK(XhciId == 0x000D1B36u, "xHCI 1B36:000D");
    CHECK(XhciBar == (CSM_U32)CSM_GPA_XHCI_MMIO_BASE, "xHCI BAR0 0xFEBA4000");
    CHECK((XhciIrq & 0xFFu) == 11u && ((XhciIrq >> 8) & 0xFFu) == 1u, "xHCI IRQ 11 INTA#");
    CHECK((AhciIrq & 0xFFu) == 11u, "AHCI IRQ 11");
    CHECK(M->Uhci.Irq == 10u && M->Xhci.Irq == 11u && M->Uhci.Irq != M->Xhci.Irq,
          "UHCI (10) and xHCI (11) IRQs disjoint");
  }

  /* A2: UHCI Frame List / QH / TD DMA + USB 1.1 HID enumeration + IRQ 10 */
  {
    CSM_U16 B = M->UhciIoBase;
    CsmIoWrite(M, B + 0x00u, 2u, 0x0002u); /* HCRESET */
    CSM_U16 Psc1 = (CSM_U16)CsmIoRead(M, B + 0x10u, 2u);
    CHECK((Psc1 & 0x0083u) == 0x0083u, "UHCI Port 1 attached (CCS|CSC|0x80)");

    /* Port Reset 1 -> 0 enables Port 1 (PE | PEDC) */
    CsmIoWrite(M, B + 0x10u, 2u, 0x0202u); /* PR=1, W1C CSC */
    CsmIoWrite(M, B + 0x10u, 2u, 0x0000u); /* PR=0 */
    Psc1 = (CSM_U16)CsmIoRead(M, B + 0x10u, 2u);
    CHECK((Psc1 & 0x000Du) == 0x000Du, "UHCI Port 1 enabled after reset (CCS|PE|PEDC)");

    /* Place UHCI Frame List @ 0x00200000, QH @ 0x00201000, TDs @ 0x00202000, Bufs @ 0x00203000 */
    const CSM_U32 FlBase  = 0x00200000u;
    const CSM_U32 QhAddr  = 0x00201000u;
    const CSM_U32 Td0     = 0x00202000u;
    const CSM_U32 Td1     = 0x00202020u;
    const CSM_U32 Td2     = 0x00202040u;
    const CSM_U32 SetupPa = 0x00203000u;
    const CSM_U32 DataPa  = 0x00203100u;

    for (CSM_U32 i = 0; i < 1024u; i++) {
      CSM_U8 E[4]; CsmWriteLe32(E, QhAddr | 2u); /* Q=1 (QH), T=0 */
      CsmPhysWrite(M, FlBase + i * 4u, 4u, E);
    }

    /* Transaction 1: GET_DESCRIPTOR(Device) at addr 0 */
    CSM_U8 SetupGetDev[8] = { 0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 18, 0 };
    CsmPhysWrite(M, SetupPa, 8u, SetupGetDev);
    CSM_U8 Qh[8], Td[16];
    CsmWriteLe32(Qh + 0, 1u);   /* HeadLink = T */
    CsmWriteLe32(Qh + 4, Td0);  /* ElemLink = Td0 */
    CsmPhysWrite(M, QhAddr, 8u, Qh);

    /* TD0: SETUP 8B */
    CsmWriteLe32(Td + 0, Td1);
    CsmWriteLe32(Td + 4, (1u << 23)); /* Active */
    CsmWriteLe32(Td + 8, (7u << 21) | 0x2Du); /* MaxLen=7 (8B), EP0, Addr 0, SETUP */
    CsmWriteLe32(Td + 12, SetupPa);
    CsmPhysWrite(M, Td0, 16u, Td);
    /* TD1: IN 18B */
    CsmWriteLe32(Td + 0, Td2);
    CsmWriteLe32(Td + 4, (1u << 23));
    CsmWriteLe32(Td + 8, (17u << 21) | (1u << 19) | 0x69u); /* 18B IN */
    CsmWriteLe32(Td + 12, DataPa);
    CsmPhysWrite(M, Td1, 16u, Td);
    /* TD2: OUT ZLP, IOC=1 */
    CsmWriteLe32(Td + 0, 1u);
    CsmWriteLe32(Td + 4, (1u << 23) | (1u << 24)); /* Active | IOC */
    CsmWriteLe32(Td + 8, (0x7FFu << 21) | (1u << 19) | 0xE1u);
    CsmWriteLe32(Td + 12, 0u);
    CsmPhysWrite(M, Td2, 16u, Td);

    CsmIoWrite(M, B + 0x08u, 4u, FlBase);
    CsmIoWrite(M, B + 0x06u, 2u, 0u);
    CsmIoWrite(M, B + 0x04u, 2u, 0x000Fu); /* USBINTR enable all */
    CsmIoWrite(M, B + 0x00u, 2u, 0x0001u); /* USBCMD RS=1 */

    HostCtx.NowNs += 2000000ULL; /* +2 ms */
    CsmDevicesTick(M, HostCtx.NowNs);

    CSM_U8 DevDesc[18];
    CsmPhysRead(M, DataPa, 18u, DevDesc);
    CHECK(DevDesc[0] == 18u && DevDesc[1] == 0x01u &&
          CsmReadLe16(DevDesc + 2) == 0x0110u &&
          CsmReadLe16(DevDesc + 8) == 0x0627u &&
          CsmReadLe16(DevDesc + 10) == 0x0001u,
          "UHCI GET_DESCRIPTOR(Device) valid USB 1.1 HID Tablet");
    CHECK((CsmIoRead(M, B + 0x02u, 2u) & 0x0001u) != 0u, "UHCI USBINT latched");
    CHECK((M->IrqSrcMask[10] & (1u << 3)) != 0u, "UHCI asserted IRQ 10 source 3");
    CHECK((M->IrqSrcMask[11] & (1u << 3)) == 0u, "UHCI did NOT touch IRQ 11");
    CHECK((PciRead32(M, 0x01, 2, 0x04) & (1u << 19)) != 0u, "UHCI PCI Status INT_STS bit 3 set");

    /* Test PCI INTx Disable suppresses IRQ 10 line, then re-enables cleanly */
    PciWrite8(M, 0x01, 2, 0x05u, 0x04u); /* INTx Disable = 1 */
    CHECK((M->IrqSrcMask[10] & (1u << 3)) == 0u, "UHCI INTx Disable suppressed IRQ 10");
    PciWrite8(M, 0x01, 2, 0x05u, 0x00u); /* INTx Disable = 0 */
    CHECK((M->IrqSrcMask[10] & (1u << 3)) != 0u, "UHCI INTx re-enable restored IRQ 10");

    /* Test dynamic PCI IRQ line reassignment doesn't leak old IRQ line */
    PciWrite8(M, 0x01, 2, 0x3Cu, 11u);
    CHECK((M->IrqSrcMask[10] & (1u << 3)) == 0u, "UHCI old IRQ 10 deasserted on migration");
    CHECK((M->IrqSrcMask[11] & (1u << 3)) != 0u, "UHCI new IRQ 11 asserted on migration");
    PciWrite8(M, 0x01, 2, 0x3Cu, 10u);
    CHECK((M->IrqSrcMask[11] & (1u << 3)) == 0u && (M->IrqSrcMask[10] & (1u << 3)) != 0u,
          "UHCI restored cleanly to IRQ 10");

    /* Clear USBSTS W1C -> IRQ 10 clears */
    CsmIoWrite(M, B + 0x02u, 2u, 0x001Fu);
    CHECK((M->IrqSrcMask[10] & (1u << 3)) == 0u, "UHCI IRQ 10 cleared after W1C");

    /* Negative UHCI check: unattached address 7 yields CRC/TimeOut (bit 18) + USBERRINT */
    CsmWriteLe32(Qh + 4, Td0);
    CsmPhysWrite(M, QhAddr, 8u, Qh);
    CsmWriteLe32(Td + 0, 1u);
    CsmWriteLe32(Td + 4, (1u << 23));
    CsmWriteLe32(Td + 8, (7u << 21) | (7u << 8) | 0x2Du);
    CsmWriteLe32(Td + 12, SetupPa);
    CsmPhysWrite(M, Td0, 16u, Td);
    HostCtx.NowNs += 2000000ULL;
    CsmDevicesTick(M, HostCtx.NowNs);
    CsmPhysRead(M, Td0, 16u, Td);
    CSM_U32 TdSts = CsmReadLe32(Td + 4);
    CHECK((TdSts & (1u << 23)) == 0u && (TdSts & (1u << 18)) != 0u, "UHCI unattached addr -> CRC/TimeOut");
    CsmIoWrite(M, B + 0x02u, 2u, 0x001Fu);
    CsmIoWrite(M, B + 0x00u, 2u, 0x0000u); /* Stop UHCI */
  }

  /* A3 & A4: xHCI Controller + HID Tablet (Port 1) + HID Keyboard (Port 2) + BOT MSC (Port 3) */
  CSM_U8 *UsbDiskBuf = (CSM_U8 *)calloc(1, 128u * 512u); /* 64 KiB = 128 sectors */
  CHECK(UsbDiskBuf != NULL, "alloc virtual USB backing buffer");
  for (CSM_U32 sec = 0u; sec < 128u; sec++) {
    for (CSM_U32 off = 0u; off < 512u; off++) {
      UsbDiskBuf[sec * 512u + off] = (CSM_U8)((sec * 37u + off * 13u + 0xA5u) & 0xFFu);
    }
  }

  {
    /* Attach Port 3 BOT Mass Storage BEFORE reset to verify reset preserves backing handle */
    CHECK(CsmXhciAttachMassStorage(&M->Xhci, NULL, UsbDiskBuf, 128u * 512u, CSM_FALSE),
          "Attach Port 3 USB BOT Mass Storage");
    XhciMmioWr32(M, 0x40u, (1u << 1)); /* USBCMD.HCRST */
    CHECK(M->Xhci.Bot.Attached && M->Xhci.Bot.SectorCount == 128ULL,
          "Port 3 BOT backing preserved across xHCI HCRST");

    /* Check xHCI Capability registers */
    CHECK((XhciMmioRd32(M, 0x00u) & 0xFFu) == 0x40u, "xHCI CAPLENGTH == 0x40");
    CHECK(((XhciMmioRd32(M, 0x04u) >> 24) & 0xFFu) == 4u, "xHCI 4 root ports");

    /* Memory layout for xHCI rings in guest RAM @ 0x00300000 */
    const CSM_U64 Dcbaap  = 0x00300000ULL;
    const CSM_U64 CmdRing = 0x00301000ULL;
    const CSM_U64 Erst    = 0x00302000ULL;
    const CSM_U64 EvtRing = 0x00303000ULL;
    const CSM_U64 InCtx   = 0x00304000ULL;
    const CSM_U64 OutCtx1 = 0x00305000ULL;
    const CSM_U64 OutCtx2 = 0x00306000ULL;
    const CSM_U64 OutCtx3 = 0x00307000ULL;
    const CSM_U64 Ep0R1   = 0x00310000ULL;
    const CSM_U64 Ep1R1   = 0x00311000ULL;
    const CSM_U64 Ep0R2   = 0x00312000ULL;
    const CSM_U64 Ep1R2   = 0x00313000ULL;
    const CSM_U64 Ep0R3   = 0x00314000ULL;
    const CSM_U64 Ep1R3   = 0x00315000ULL; /* Bulk IN (DCI 3) */
    const CSM_U64 Ep2R3   = 0x00316000ULL; /* Bulk OUT (DCI 4) */
    const CSM_U64 XferBuf = 0x00320000ULL;

    /* Program ERST (1 segment of 256 TRBs) */
    CSM_U8 ErstEnt[16];
    memset(ErstEnt, 0, sizeof(ErstEnt));
    CsmWriteLe64(ErstEnt + 0, EvtRing);
    CsmWriteLe32(ErstEnt + 8, 256u);
    CsmPhysWrite(M, Erst, 16u, ErstEnt);

    /* Program DCBAA entries for Slots 1, 2, 3 */
    CSM_U8 B8[8];
    CsmWriteLe64(B8, OutCtx1); CsmPhysWrite(M, Dcbaap + 8ULL, 8u, B8);
    CsmWriteLe64(B8, OutCtx2); CsmPhysWrite(M, Dcbaap + 16ULL, 8u, B8);
    CsmWriteLe64(B8, OutCtx3); CsmPhysWrite(M, Dcbaap + 24ULL, 8u, B8);

    XhciMmioWr32(M, 0x40u + 0x38u, 16u);            /* CONFIG MaxSlotsEn = 16 */
    XhciMmioWr64(M, 0x40u + 0x30u, Dcbaap);         /* DCBAAP */
    XhciMmioWr64(M, 0x40u + 0x18u, CmdRing | 1ULL); /* CRCR atomic 64-bit, RCS=1 */
    XhciMmioWr32(M, 0x1028u, 1u);                   /* ERSTSZ = 1 */
    XhciMmioWr64(M, 0x1038u, EvtRing);              /* ERDP */
    XhciMmioWr64(M, 0x1030u, Erst);                 /* ERSTBA atomic 64-bit */
    XhciMmioWr32(M, 0x1020u, 0x02u);                /* IMAN IE=1 */
    XhciMmioWr32(M, 0x40u, 0x05u);                  /* USBCMD RS=1 | INTE=1 */

    CSM_U64 CmdPtr = CmdRing;
    CSM_U64 EvtPtr = EvtRing;

    /* Reset Ports 1 & 2 (PR) and Port 3 (USB 3.0 Warm Port Reset WPR) */
    XhciMmioWr32(M, 0x440u, (1u << 9) | (1u << 4));          /* Port 1 PR */
    XhciMmioWr32(M, 0x450u, (1u << 9) | (1u << 4));          /* Port 2 PR */
    XhciMmioWr32(M, 0x460u, (1u << 9) | (1u << 31));         /* Port 3 WPR */
    CHECK((XhciMmioRd32(M, 0x440u) & 0x03u) == 0x03u, "xHCI Port 1 CCS|PED");
    CHECK((XhciMmioRd32(M, 0x450u) & 0x03u) == 0x03u, "xHCI Port 2 CCS|PED");
    CSM_U32 P3Sc = XhciMmioRd32(M, 0x460u);
    CHECK((P3Sc & ((1u << 19) | (1u << 21) | 0x03u)) == ((1u << 19) | (1u << 21) | 0x03u),
          "xHCI Port 3 USB 3.0 WPR set WRC|PRC|PED|CCS");
    CHECK(((P3Sc >> 10) & 0xFu) == 4u, "xHCI Port 3 SuperSpeed");
    EvtPtr += 3ULL * 16ULL; /* Consume 3 Port Status Change events */

    /* Helper lambda-like macro to enable, address, and configure a slot */
    CSM_U32 Sl1 = 0, Sl2 = 0, Sl3 = 0;
    CHECK(XhciRunCmd(M, &CmdPtr, &EvtPtr, 0ULL, (9u << 10), &Sl1) == 1u && Sl1 == 1u, "Enable Slot 1");
    CHECK(XhciRunCmd(M, &CmdPtr, &EvtPtr, 0ULL, (9u << 10), &Sl2) == 1u && Sl2 == 2u, "Enable Slot 2");
    CHECK(XhciRunCmd(M, &CmdPtr, &EvtPtr, 0ULL, (9u << 10), &Sl3) == 1u && Sl3 == 3u, "Enable Slot 3");

    /* Verify xHCI IRQ 11 asserted cleanly (and UHCI IRQ 10 untouched!) */
    CHECK((M->IrqSrcMask[11] & (1u << 2)) != 0u, "xHCI asserted IRQ 11 source 2");
    CHECK((M->IrqSrcMask[10] & (1u << 2)) == 0u, "xHCI did NOT touch IRQ 10");

    /* Address & Configure Slot 1 (Port 1 HID Tablet), Slot 2 (Port 2 HID Kbd), Slot 3 (Port 3 BOT MSC) */
    const CSM_U64 Ep0Bases[3] = { Ep0R1, Ep0R2, Ep0R3 };
    const CSM_U64 Ep1Bases[3] = { Ep1R1, Ep1R2, Ep1R3 };
    for (CSM_U32 idx = 0u; idx < 3u; idx++) {
      CSM_U32 Sl = idx + 1u;
      CSM_U8 Ctx[32 * 6];
      memset(Ctx, 0, sizeof(Ctx));
      /* Input Control Context: Add Slot (bit0) + EP0 (bit1) */
      CsmWriteLe32(Ctx + 4, 0x03u);
      /* Slot Context (+0x20): RootHubPortNumber at Dw1[23:16] */
      CsmWriteLe32(Ctx + 0x20 + 4, (Sl << 16));
      /* EP0 Context (+0x40): MaxPacket=64/512, DeqPtr | DCS=1 */
      CsmWriteLe16(Ctx + 0x40 + 6, (idx == 2u) ? 512u : 64u);
      CsmWriteLe64(Ctx + 0x40 + 8, Ep0Bases[idx] | 1ULL);
      CsmPhysWrite(M, InCtx, sizeof(Ctx), Ctx);
      CHECK(XhciRunCmd(M, &CmdPtr, &EvtPtr, InCtx, (Sl << 24) | (11u << 10), NULL) == 1u,
            "Address Device succeeded");

      /* Configure Endpoint: EP1 IN (DCI 3) for all 3 slots, plus EP2 OUT (DCI 4) for Slot 3 BOT */
      memset(Ctx, 0, sizeof(Ctx));
      CsmWriteLe32(Ctx + 4, (idx == 2u) ? ((1u << 0) | (1u << 3) | (1u << 4)) : ((1u << 0) | (1u << 3)));
      CsmWriteLe32(Ctx + 0x20 + 4, (Sl << 16));
      /* DCI 3 = EP1 IN at InCtx + 0x20 + 3*0x20 = +0x80 */
      CsmWriteLe16(Ctx + 0x80 + 6, (idx == 2u) ? 1024u : 8u);
      CsmWriteLe64(Ctx + 0x80 + 8, Ep1Bases[idx] | 1ULL);
      if (idx == 2u) {
        /* DCI 4 = EP2 OUT at InCtx + 0x20 + 4*0x20 = +0xA0 */
        CsmWriteLe16(Ctx + 0xA0 + 6, 1024u);
        CsmWriteLe64(Ctx + 0xA0 + 8, Ep2R3 | 1ULL);
      }
      CsmPhysWrite(M, InCtx, sizeof(Ctx), Ctx);
      CHECK(XhciRunCmd(M, &CmdPtr, &EvtPtr, InCtx, (Sl << 24) | (12u << 10), NULL) == 1u,
            "Configure Endpoint succeeded");
    }

    /* Slot 1 (Port 1 HID Tablet): verify Device Descriptor + live pointer report DMA */
    CSM_U64 Ep0P1 = Ep0R1, Ep1P1 = Ep1R1;
    {
      CSM_U8 SetupDev[8] = { 0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 18, 0 };
      CSM_U32 Rem = 99u;
      CHECK(XhciCtrlIn(M, 1u, &Ep0P1, &EvtPtr, SetupDev, XferBuf, 18u, &Rem) == 1u && Rem == 0u,
            "xHCI Port 1 GET_DESCRIPTOR(Device)");
      CSM_U8 D[18]; CsmPhysRead(M, XferBuf, 18u, D);
      CHECK(CsmReadLe16(D + 8) == 0x0627u && CsmReadLe16(D + 10) == 0x0001u, "xHCI Port 1 Tablet VID/PID");

      /* Queue EP1 IN TRB, feed tablet input via CsmXhciFeedTablet */
      WriteTrb(M, Ep1P1, XferBuf + 0x100u, 6u, (1u << 10) | (1u << 5) | 1u);
      Ep1P1 += 16ULL;
      CsmXhciFeedTablet(&M->Xhci, NULL, 12345u, 23456u, 0x01u, -2);
      XhciMmioWr32(M, 0x2000u + 1u * 4u, 3u); /* Ring EP1 IN doorbell */
      CSM_U64 EvP = 0; CSM_U32 EvS = 0, EvC = 0;
      ReadTrb(M, EvtPtr, &EvP, &EvS, &EvC); EvtPtr += 16ULL;
      CHECK(((EvS >> 24) & 0xFFu) == 1u, "xHCI Tablet EP1 IN transfer event SUCCESS");
      CSM_U8 Rep[6]; CsmPhysRead(M, XferBuf + 0x100u, 6u, Rep);
      CHECK(Rep[0] == 0x01u && CsmReadLe16(Rep + 1) == 12345u &&
            CsmReadLe16(Rep + 3) == 23456u && (CSM_S8)Rep[5] == -2,
            "xHCI HID Tablet 6-byte report exact match");
    }

    /* Slot 2 (Port 2 HID Keyboard): verify Device Descriptor + CsmDevicesProcessInput keyboard routing */
    CSM_U64 Ep0P2 = Ep0R2, Ep1P2 = Ep1R2;
    {
      CSM_U8 SetupDev[8] = { 0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 18, 0 };
      CSM_U32 Rem = 99u;
      CHECK(XhciCtrlIn(M, 2u, &Ep0P2, &EvtPtr, SetupDev, XferBuf, 18u, &Rem) == 1u && Rem == 0u,
            "xHCI Port 2 GET_DESCRIPTOR(Device)");
      CSM_U8 D[18]; CsmPhysRead(M, XferBuf, 18u, D);
      CHECK(CsmReadLe16(D + 8) == 0x0627u && CsmReadLe16(D + 10) == 0x0002u, "xHCI Port 2 Keyboard VID/PID");

      /* Queue 2 EP1 IN TRBs and send LCtrl (0x1D) + 'A' (0x1E) via CsmDevicesProcessInput */
      WriteTrb(M, Ep1P2, XferBuf + 0x200u, 8u, (1u << 10) | (1u << 5) | 1u); Ep1P2 += 16ULL;
      WriteTrb(M, Ep1P2, XferBuf + 0x210u, 8u, (1u << 10) | (1u << 5) | 1u); Ep1P2 += 16ULL;
      CSM_INPUT_EVENT Ev1 = { CSM_INPUT_KEY_DOWN, 0x1D, 0, 0, 0 };
      CSM_INPUT_EVENT Ev2 = { CSM_INPUT_KEY_DOWN, 0x1E, 'a', 0, 0 };
      CsmDevicesProcessInput(M, &Ev1);
      CsmDevicesProcessInput(M, &Ev2);
      EvtPtr += 2ULL * 16ULL; /* Consume 2 transfer events */
      CSM_U8 KRep[8]; CsmPhysRead(M, XferBuf + 0x210u, 8u, KRep);
      CHECK(KRep[0] == 0x01u && KRep[2] == 0x04u, "xHCI HID Keyboard LCtrl+A report (Mod=0x01, Usage=0x04)");
    }

    /* Slot 3 (Port 3 USB 3.0 BOT Mass Storage): Descriptors + SCSI + Negative Controls */
    CSM_U64 Ep0P3 = Ep0R3, InP3 = Ep1R3, OutP3 = Ep2R3;
    {
      CSM_U8 SetupDev[8] = { 0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 18, 0 };
      CSM_U8 SetupCfg[8] = { 0x80, 0x06, 0x00, 0x02, 0x00, 0x00, 44, 0 };
      CSM_U8 SetupBos[8] = { 0x80, 0x06, 0x00, 0x0F, 0x00, 0x00, 22, 0 };
      CSM_U8 SetupLun[8] = { 0xA1, 0xFE, 0x00, 0x00, 0x00, 0x00, 1,  0 };
      CSM_U32 Rem = 99u;
      CSM_U8 Buf[64];

      CHECK(XhciCtrlIn(M, 3u, &Ep0P3, &EvtPtr, SetupDev, XferBuf, 18u, &Rem) == 1u && Rem == 0u, "BOT DevDesc");
      CsmPhysRead(M, XferBuf, 18u, Buf);
      CHECK(CsmReadLe16(Buf + 2) == 0x0300u && Buf[7] == 9u && CsmReadLe16(Buf + 10) == 0x0003u,
            "BOT USB 3.0 Device Descriptor valid");

      CHECK(XhciCtrlIn(M, 3u, &Ep0P3, &EvtPtr, SetupCfg, XferBuf, 44u, &Rem) == 1u && Rem == 0u, "BOT CfgDesc");
      CsmPhysRead(M, XferBuf, 44u, Buf);
      CHECK(Buf[14] == 0x08u && Buf[15] == 0x06u && Buf[16] == 0x50u && Buf[26] == 0x30u,
            "BOT Config Descriptor Class=08/06/50 + SS Companion");

      CHECK(XhciCtrlIn(M, 3u, &Ep0P3, &EvtPtr, SetupBos, XferBuf, 22u, &Rem) == 1u && Rem == 0u, "BOT BOS");
      CsmPhysRead(M, XferBuf, 22u, Buf);
      CHECK(Buf[1] == 0x0Fu && Buf[4] == 2u, "BOT USB 3.0 BOS Descriptor valid");

      CHECK(XhciCtrlIn(M, 3u, &Ep0P3, &EvtPtr, SetupLun, XferBuf, 1u, &Rem) == 1u && Rem == 0u, "BOT GET_MAX_LUN");
      CsmPhysRead(M, XferBuf, 1u, Buf);
      CHECK(Buf[0] == 0u, "BOT MaxLUN == 0");

      const CSM_U64 CbwGpa  = XferBuf + 0x400u;
      const CSM_U64 DataGpa = XferBuf + 0x1000u;
      const CSM_U64 CswGpa  = XferBuf + 0x4000u;
      CSM_U8 Csw[13];

      /* 1) SCSI INQUIRY (0x12) */
      CSM_U8 CdbInq[6] = { 0x12, 0, 0, 0, 36, 0 };
      BotSendCbw(M, 3u, &OutP3, &EvtPtr, CbwGpa, 0x43425355u, 0x1001u, 36u, 0x80u, CdbInq, 6u);
      CHECK(BotRecvInTrb(M, 3u, &InP3, &EvtPtr, DataGpa, 36u, &Rem) == 1u && Rem == 0u, "INQUIRY data");
      CHECK(BotRecvInTrb(M, 3u, &InP3, &EvtPtr, CswGpa, 13u, &Rem) == 1u && Rem == 0u, "INQUIRY CSW");
      CsmPhysRead(M, DataGpa, 36u, Buf);
      CsmPhysRead(M, CswGpa, 13u, Csw);
      CHECK(Buf[0] == 0x00u && Buf[1] == 0x80u &&
            memcmp(Buf + 8, "AURORA  ", 8) == 0 &&
            memcmp(Buf + 16, "VIRTUAL USB DISK", 16) == 0,
            "SCSI INQUIRY vendor/product match");
      CHECK(CsmReadLe32(Csw) == 0x53425355u && CsmReadLe32(Csw + 4) == 0x1001u &&
            CsmReadLe32(Csw + 8) == 0u && Csw[12] == 0u, "SCSI INQUIRY CSW PASSED");

      /* 2) SCSI READ CAPACITY(10) (0x25) */
      CSM_U8 CdbCap[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
      BotSendCbw(M, 3u, &OutP3, &EvtPtr, CbwGpa, 0x43425355u, 0x1002u, 8u, 0x80u, CdbCap, 10u);
      CHECK(BotRecvInTrb(M, 3u, &InP3, &EvtPtr, DataGpa, 8u, &Rem) == 1u && Rem == 0u, "READ_CAP data");
      CHECK(BotRecvInTrb(M, 3u, &InP3, &EvtPtr, CswGpa, 13u, &Rem) == 1u && Rem == 0u, "READ_CAP CSW");
      CsmPhysRead(M, DataGpa, 8u, Buf);
      CsmPhysRead(M, CswGpa, 13u, Csw);
      CSM_U32 LastLba = ((CSM_U32)Buf[0] << 24) | ((CSM_U32)Buf[1] << 16) | ((CSM_U32)Buf[2] << 8) | Buf[3];
      CSM_U32 BlkSz   = ((CSM_U32)Buf[4] << 24) | ((CSM_U32)Buf[5] << 16) | ((CSM_U32)Buf[6] << 8) | Buf[7];
      CHECK(LastLba == 127u && BlkSz == 512u && Csw[12] == 0u, "SCSI READ_CAPACITY(10) == 127 / 512B");

      /* 3) SCSI READ(10) (0x28): LBA 5, 4 sectors (2048B) split across TWO 1024B TRBs */
      CSM_U8 CdbRd[10] = { 0x28, 0, 0, 0, 0, 5, 0, 0, 4, 0 };
      BotSendCbw(M, 3u, &OutP3, &EvtPtr, CbwGpa, 0x43425355u, 0x1003u, 2048u, 0x80u, CdbRd, 10u);
      CHECK(BotRecvInTrb(M, 3u, &InP3, &EvtPtr, DataGpa, 1024u, &Rem) == 1u && Rem == 0u, "READ10 chunk 1");
      CHECK(BotRecvInTrb(M, 3u, &InP3, &EvtPtr, DataGpa + 1024u, 1024u, &Rem) == 1u && Rem == 0u, "READ10 chunk 2");
      CHECK(BotRecvInTrb(M, 3u, &InP3, &EvtPtr, CswGpa, 13u, &Rem) == 1u && Rem == 0u, "READ10 CSW");
      CSM_U8 ReadBack[2048];
      CsmPhysRead(M, DataGpa, 2048u, ReadBack);
      CsmPhysRead(M, CswGpa, 13u, Csw);
      CHECK(memcmp(ReadBack, UsbDiskBuf + 5u * 512u, 2048u) == 0 && Csw[12] == 0u,
            "SCSI READ(10) 4-sector multi-TRB byte-exact match");

      /* 4) SCSI WRITE(10) (0x2A) + READ(10) verification at LBA 12 (2 sectors = 1024B) */
      CSM_U8 Pattern[1024];
      for (CSM_U32 i = 0; i < 1024u; i++) Pattern[i] = (CSM_U8)((i * 7u + 0x5Au) & 0xFFu);
      CsmPhysWrite(M, DataGpa, 1024u, Pattern);
      CSM_U8 CdbWr[10] = { 0x2A, 0, 0, 0, 0, 12, 0, 0, 2, 0 };
      BotSendCbw(M, 3u, &OutP3, &EvtPtr, CbwGpa, 0x43425355u, 0x1004u, 1024u, 0x00u, CdbWr, 10u);
      BotSendOutTrb(M, 3u, &OutP3, &EvtPtr, DataGpa, 1024u);
      CHECK(BotRecvInTrb(M, 3u, &InP3, &EvtPtr, CswGpa, 13u, &Rem) == 1u, "WRITE10 CSW");
      CsmPhysRead(M, CswGpa, 13u, Csw);
      CHECK(Csw[12] == 0u && memcmp(UsbDiskBuf + 12u * 512u, Pattern, 1024u) == 0,
            "SCSI WRITE(10) persisted in backing buffer");

      /* 5) NEGATIVE CONTROL: OOB USB LBA (exact boundary 128, straddle 126+4, 32-bit wrap 0xFFFFFFFF+2) */
      const CSM_U32 BadLbas[3]  = { 128u, 126u, 0xFFFFFFFFu };
      const CSM_U16 BadBlks[3]  = { 1u,   4u,   2u };
      for (CSM_U32 t = 0u; t < 3u; t++) {
        CSM_U8 Canary[512];
        memset(Canary, 0xCC, sizeof(Canary));
        CsmPhysWrite(M, DataGpa, 512u, Canary);

        CSM_U8 CdbOob[10] = {
          0x28, 0,
          (CSM_U8)(BadLbas[t] >> 24), (CSM_U8)(BadLbas[t] >> 16),
          (CSM_U8)(BadLbas[t] >> 8),  (CSM_U8)(BadLbas[t]),
          0, (CSM_U8)(BadBlks[t] >> 8), (CSM_U8)(BadBlks[t]), 0
        };
        BotSendCbw(M, 3u, &OutP3, &EvtPtr, CbwGpa, 0x43425355u, 0x2000u + t, 512u, 0x80u, CdbOob, 10u);
        /* Data-IN TRB stalls with 0 bytes written, followed by CSW status=1, residue=512 */
        CSM_U32 Cc = BotRecvInTrb(M, 3u, &InP3, &EvtPtr, DataGpa, 512u, &Rem);
        CHECK(Cc == 6u && Rem == 512u, "OOB READ(10) stalled Data-IN with full residue");
        CHECK(BotRecvInTrb(M, 3u, &InP3, &EvtPtr, CswGpa, 13u, &Rem) == 1u, "OOB CSW");
        CsmPhysRead(M, CswGpa, 13u, Csw);
        CHECK(Csw[12] == 1u && CsmReadLe32(Csw + 8) == 512u, "OOB CSW FAILED with residue=512");
        CSM_U8 After[512]; CsmPhysRead(M, DataGpa, 512u, After);
        CHECK(memcmp(After, Canary, 512u) == 0, "OOB READ(10) leaked zero bytes into DMA buffer");

        /* REQUEST SENSE (0x03) -> ILLEGAL REQUEST (0x05) / LBA OUT OF RANGE (0x21) */
        CSM_U8 CdbSns[6] = { 0x03, 0, 0, 0, 18, 0 };
        BotSendCbw(M, 3u, &OutP3, &EvtPtr, CbwGpa, 0x43425355u, 0x2100u + t, 18u, 0x80u, CdbSns, 6u);
        CHECK(BotRecvInTrb(M, 3u, &InP3, &EvtPtr, DataGpa, 18u, &Rem) == 1u, "REQUEST SENSE data");
        CHECK(BotRecvInTrb(M, 3u, &InP3, &EvtPtr, CswGpa, 13u, &Rem) == 1u, "REQUEST SENSE CSW");
        CsmPhysRead(M, DataGpa, 18u, Buf);
        CHECK(Buf[0] == 0x70u && Buf[2] == 0x05u && Buf[12] == 0x21u, "Sense 05/21 LBA OUT OF RANGE");
      }
      CHECK(M->Xhci.Bot.RejectedOobCount == 3u, "RejectedOobCount == 3");

      /* 6) NEGATIVE CONTROL: Read-Only media rejects WRITE(10) with DATA PROTECT (0x07/0x27) */
      M->Xhci.Bot.ReadOnly = CSM_TRUE;
      CSM_U8 SavedSec0[512]; memcpy(SavedSec0, UsbDiskBuf, 512u);
      CSM_U8 CdbRoWr[10] = { 0x2A, 0, 0, 0, 0, 0, 0, 0, 1, 0 };
      BotSendCbw(M, 3u, &OutP3, &EvtPtr, CbwGpa, 0x43425355u, 0x3001u, 512u, 0x00u, CdbRoWr, 10u);
      CHECK(BotRecvInTrb(M, 3u, &InP3, &EvtPtr, CswGpa, 13u, &Rem) == 1u, "RO WRITE CSW");
      CsmPhysRead(M, CswGpa, 13u, Csw);
      CHECK(Csw[12] == 1u && memcmp(UsbDiskBuf, SavedSec0, 512u) == 0,
            "Read-only media rejected WRITE(10) without mutating backing buffer");
      CHECK(M->Xhci.Bot.SenseKey == 0x07u && M->Xhci.Bot.Asc == 0x27u, "RO Sense 07/27 DATA PROTECT");

      /* 7) NEGATIVE CONTROL: Malformed CBW signature -> CSW Phase Error (status == 2) */
      BotSendCbw(M, 3u, &OutP3, &EvtPtr, CbwGpa, 0xDEADBEEFu, 0x4001u, 0u, 0x80u, CdbInq, 6u);
      CHECK(BotRecvInTrb(M, 3u, &InP3, &EvtPtr, CswGpa, 13u, &Rem) == 1u, "Bad CBW CSW");
      CsmPhysRead(M, CswGpa, 13u, Csw);
      CHECK(Csw[12] == 2u, "Malformed CBW yielded Phase Error (status=2)");
    }
  }

  /* =========================================================================
   * SUITE B: ACPI RSDP / RSDT / XSDT / FADT / FACS / DSDT / MADT Checksums
   * ========================================================================= */
  {
    CSM_U8 Rsdp[36];
    CsmPhysRead(M, CSM_GPA_RSDP_BASE, 36u, Rsdp);
    CHECK(memcmp(Rsdp, "RSD PTR ", 8) == 0 && AcpiSum(Rsdp, 20u) == 0u && AcpiSum(Rsdp, 36u) == 0u,
          "RSDP v2 signature & checksums valid");
    CSM_U32 RsdtGpa = CsmReadLe32(Rsdp + 16);
    CSM_U64 XsdtGpa = CsmReadLe64(Rsdp + 24);

    CSM_U8 Rsdt[48], Xsdt[60];
    CsmPhysRead(M, RsdtGpa, 48u, Rsdt);
    CsmPhysRead(M, XsdtGpa, 60u, Xsdt);
    CHECK(memcmp(Rsdt, "RSDT", 4) == 0 && AcpiSum(Rsdt, 48u) == 0u, "RSDT valid");
    CHECK(memcmp(Xsdt, "XSDT", 4) == 0 && AcpiSum(Xsdt, 60u) == 0u, "XSDT valid");

    CSM_U32 FadtGpa = CsmReadLe32(Rsdt + 36);
    CSM_U32 MadtGpa = CsmReadLe32(Rsdt + 40);
    CSM_U8 Fadt[244];
    CsmPhysRead(M, FadtGpa, 244u, Fadt);
    CHECK(memcmp(Fadt, "FACP", 4) == 0 && AcpiSum(Fadt, 244u) == 0u, "FADT valid");
    CHECK(Fadt[45] == 2u, "FADT Preferred_PM_Profile == Mobile (2)");
    CHECK(CsmReadLe32(Fadt + 36) == (CSM_U32)M->AcpiFacsGpa, "FADT FIRMWARE_CTRL matches M->AcpiFacsGpa");
    CHECK(CsmReadLe32(Fadt + 64) == 0x0604u, "FADT PM1a_CNT_BLK == 0x0604");

    CSM_U8 Facs[64];
    CsmPhysRead(M, M->AcpiFacsGpa, 64u, Facs);
    CHECK(memcmp(Facs, "FACS", 4) == 0 && CsmReadLe32(Facs + 4) == 64u, "FACS table valid");

    /* Verify MADT checksum and 16 enabled LAPICs */
    CSM_U8 MadtHdr[36];
    CsmPhysRead(M, MadtGpa, 36u, MadtHdr);
    CSM_U32 MadtLen = CsmReadLe32(MadtHdr + 4);
    CSM_U8 *MadtBuf = (CSM_U8 *)malloc(MadtLen);
    CsmPhysRead(M, MadtGpa, MadtLen, MadtBuf);
    CHECK(memcmp(MadtBuf, "APIC", 4) == 0 && AcpiSum(MadtBuf, MadtLen) == 0u, "MADT checksum valid");
    CSM_U32 LapicCnt = 0u;
    for (CSM_U32 off = 44u; off + 2u <= MadtLen; ) {
      CSM_U8 Ty = MadtBuf[off];
      CSM_U8 Ln = MadtBuf[off + 1u];
      CHECK(Ln >= 2u, "MADT record len >= 2");
      if (Ty == 0u && Ln == 8u && (CsmReadLe32(MadtBuf + off + 4u) & 1u) != 0u) LapicCnt++;
      off += Ln;
    }
    CHECK(LapicCnt == 16u, "MADT lists 16 enabled LAPICs");
    free(MadtBuf);

    /* Extract live DSDT from guest RAM, verify checksum, and dump for iasl -d */
    CSM_U32 DsdtGpa = CsmReadLe32(Fadt + 40);
    CSM_U8 DsdtHdr[36];
    CsmPhysRead(M, DsdtGpa, 36u, DsdtHdr);
    CSM_U32 DsdtLen = CsmReadLe32(DsdtHdr + 4);
    CHECK(memcmp(DsdtHdr, "DSDT", 4) == 0 && DsdtLen >= 5000u && DsdtLen < 65536u, "DSDT header valid");
    CSM_U8 *DsdtBuf = (CSM_U8 *)malloc(DsdtLen);
    CsmPhysRead(M, DsdtGpa, DsdtLen, DsdtBuf);
    CHECK(AcpiSum(DsdtBuf, DsdtLen) == 0u, "Live guest DSDT checksum == 0");

    FILE *Fp = fopen(DsdtOutPath, "wb");
    CHECK(Fp != NULL, "open live_dsdt.aml for writing");
    CHECK(fwrite(DsdtBuf, 1u, DsdtLen, Fp) == DsdtLen, "write live_dsdt.aml");
    fclose(Fp);
    free(DsdtBuf);
  }

  /* =========================================================================
   * SUITE C: Brightness, Kbd Backlight, Battery/G9SM, Display Idle & S3 SMP
   * ========================================================================= */

  /* C1: Brightness & DXP1 round-trip + invalid brightness negative control */
  {
    CHECK(CsmIoRead(M, 0x50E0u, 4u) == CSM_G7PM_MAGIC, "G7PM magic == G7P1");
    CHECK(CsmIoRead(M, 0x50D0u, 4u) == CSM_DXP1_MAGIC, "DXP1 magic == DXP1");
    CHECK(CsmIoRead(M, 0x50D4u, 4u) == 120u, "DXP1 refresh == 120 Hz");

    const CSM_U32 Levels[4] = { 0u, 50u, 80u, 100u };
    const CSM_U32 ExpectNits[4] = { 0u, 250u, 400u, 500u };
    for (CSM_U32 i = 0; i < 4u; i++) {
      CsmIoWrite(M, 0x50E4u, 4u, Levels[i]);
      CHECK(CsmIoRead(M, 0x50E4u, 4u) == Levels[i], "G7PM brightness readback");
      CHECK(CsmIoRead(M, 0x50D8u, 4u) == ExpectNits[i], "DXP1 nits synced");
      CHECK(HostCtx.LastBrightPct == Levels[i] && HostCtx.LastBrightNits == ExpectNits[i],
            "Host brightness callback synced");
    }

    /* DXP1 +/-25 nit step round-trip */
    CsmIoWrite(M, 0x50E4u, 4u, 50u); /* 250 nits */
    CsmIoWrite(M, 0x50DCu, 4u, 1u);  /* +25 -> 275 nits */
    CHECK(CsmIoRead(M, 0x50D8u, 4u) == 275u && CsmIoRead(M, 0x50E4u, 4u) == 55u, "DXP1 step UP +25 nits");
    CsmIoWrite(M, 0x50DCu, 4u, 2u);  /* -25 -> 250 nits */
    CHECK(CsmIoRead(M, 0x50D8u, 4u) == 250u && CsmIoRead(M, 0x50E4u, 4u) == 50u, "DXP1 step DOWN -25 nits");

    /* NEGATIVE CONTROL: invalid brightness % (>100) rejected fail-closed */
    CSM_U32 CallsBefore = HostCtx.BrightCalls;
    CsmIoWrite(M, 0x50E4u, 4u, 101u);
    CHECK(CsmIoRead(M, 0x50E4u, 4u) == 50u, "Brightness 101 rejected; value unchanged");
    CHECK(HostCtx.BrightCalls == CallsBefore, "Invalid brightness did not invoke host callback");
    CHECK((CsmIoRead(M, 0x50FCu, 4u) & CSM_G7PM_STS_BAD_BRIGHTNESS) != 0u, "BAD_BRIGHTNESS latched");
    CsmIoWrite(M, 0x50E4u, 4u, 0xFFFFFFFFu);
    CHECK(CsmIoRead(M, 0x50E4u, 4u) == 50u, "Brightness 0xFFFFFFFF rejected");
    CsmIoWrite(M, 0x50FCu, 4u, CSM_G7PM_STS_BAD_BRIGHTNESS); /* RW1C clear */
    CHECK((CsmIoRead(M, 0x50FCu, 4u) & CSM_G7PM_STS_BAD_BRIGHTNESS) == 0u, "BAD_BRIGHTNESS RW1C cleared");
  }

  /* C2: Keyboard backlight FPWM0 + G9SM Battery/AC sync */
  {
    CsmIoWrite(M, 0x50E8u, 4u, 192u);
    CHECK(CsmIoRead(M, 0x50E8u, 4u) == 192u, "Kbd BL 192 readback");
    CHECK(HostCtx.LastKblLevel == 192u && HostCtx.LastKblOn == 722u &&
          HostCtx.LastKblOn + HostCtx.LastKblOff == 960u,
          "Kbd BL FPWM0 960-cycle math exact");

    /* NEGATIVE CONTROL: Kbd BL > 255 rejected fail-closed */
    CSM_U32 KCallsBefore = HostCtx.KblCalls;
    CsmIoWrite(M, 0x50E8u, 4u, 256u);
    CHECK(CsmIoRead(M, 0x50E8u, 4u) == 192u && HostCtx.KblCalls == KCallsBefore, "Kbd BL 256 rejected");
    CHECK((CsmIoRead(M, 0x50FCu, 4u) & CSM_G7PM_STS_BAD_KBD_BL) != 0u, "BAD_KBD_BL latched");
    CsmIoWrite(M, 0x50FCu, 4u, CSM_G7PM_STS_BAD_KBD_BL);

    /* G9SM Battery & AC sync: discharging 64% off AC */
    PublishG9sm(M, 2u, 0x003Fu, 64u, 0u, 0u, 315);
    CSM_U32 Acbs = CsmIoRead(M, 0x50ECu, 4u);
    CSM_U32 Bcap = CsmIoRead(M, 0x50F0u, 4u);
    CHECK((Acbs & 0x01u) == 0u, "AC offline synced from G9SM");
    CHECK((Acbs & 0x02u) != 0u, "Battery present synced from G9SM");
    CHECK((Acbs & 0x04u) != 0u, "Battery discharging synced from G9SM");
    CHECK((Acbs & 0x20u) != 0u, "SMC live bit set");
    CHECK(((Acbs >> 8) & 0xFFu) == 64u, "Battery 64% synced from G9SM");
    CHECK(Bcap == (99600u * 64u) / 100u, "Battery remaining mWh matches 64%");

    /* Torn odd-seqlock G9SM must be ignored without corrupting cached values */
    PublishG9sm(M, 3u, 0x003Fu, 5u, 1u, 1u, 900);
    CHECK(((CsmIoRead(M, 0x50ECu, 4u) >> 8) & 0xFFu) == 64u, "Odd seqlock G9SM ignored");
  }

  /* C3: Display Idle + PM1a_CNT S3 Enter/Wake State Machine + Negative Controls */
  {
    /* Display Idle blank / unblank */
    CsmIoWrite(M, 0x50F8u, 4u, 1u);
    CHECK(M->Power.DisplayBlanked && HostCtx.LastBlank, "Display idle blanked");
    CsmIoWrite(M, 0x50F8u, 4u, 0u);
    CHECK(!M->Power.DisplayBlanked && !HostCtx.LastBlank && M->Vga.Dirty, "Display idle unblanked");

    /* Put BSP into synthetic 64-bit Long Mode with non-NULL HwMmu & TSO sentinels */
    static int FakeHwMmu[16];
    M->Cpu.HwMmu        = &FakeHwMmu[0];
    M->Cpu.TsoActive    = 1u;
    M->Cpu.Cr0          = 0x80050033ULL; /* PE | PG */
    M->Cpu.Cr3          = 0x00123000ULL;
    M->Cpu.Efer         = 0x00000D01ULL; /* LME | LMA | SCE | NXE */
    M->Cpu.Rip          = 0xFFFFF80012345678ULL;
    M->Cpu.Rflags       = 0x00000246ULL;
    M->JitEnabled       = CSM_TRUE;
    M->Pci.Pm1Cnt       = 0x0001u; /* SCI_EN = 1 */
    M->IoApic.Redir[11] = 0x000000000000A051ULL;
    const CSM_U64 RamCanaryAddr = 0x00050000ULL;
    const CSM_U64 RamCanaryVal  = 0xCAFEBABE1337C0DEULL;
    {
      CSM_U8 C8[8]; CsmWriteLe64(C8, RamCanaryVal);
      CsmPhysWrite(M, RamCanaryAddr, 8u, C8);
    }

    /* Put 15 APs into CSM_AP_RUNNING with unique Lapic.Id & HwMmu sentinels */
    for (CSM_U32 v = 1u; v < 16u; v++) {
      CSM_AP_VCPU *Ap = CsmGetApVcpu(M, v);
      Ap->State     = CSM_AP_RUNNING;
      Ap->Lapic.Id  = v << 24;
      Ap->Cpu.HwMmu = &FakeHwMmu[v];
    }

    /* NEGATIVE CONTROL 1: Missing FACS FirmwareWakingVector (== 0) */
    M->Power.S3PrereqOk = CSM_TRUE;
    HostCtx.SuspendReturnCode = CSM_S3_OK;
    CSM_U8 Vec0[4] = {0, 0, 0, 0};
    CsmPhysWrite(M, M->AcpiFacsGpa + 12ULL, 4u, Vec0);
    CsmIoWrite(M, 0x0600u, 2u, 0x8000u); /* Clear WAK_STS */
    CsmIoWrite(M, 0x0604u, 2u, 0x2C01u); /* SLP_EN | SLP_TYP=3 | SCI_EN */
    CHECK(!M->Power.S3Pending, "Missing FACS vector refused synchronously");
    CHECK(M->Power.S3LastErr == CSM_S3_ERR_NO_WAKING_VECTOR, "S3LastErr == NO_WAKING_VECTOR");
    CHECK((CsmIoRead(M, 0x50FCu, 4u) & CSM_G7PM_STS_S3_REFUSED) != 0u, "S3_REFUSED fault latched");
    CHECK((CsmIoRead(M, 0x0600u, 2u) & 0x8000u) != 0u, "WAK_STS set on fail-closed abort");
    CHECK(M->Cpu.Rip == 0xFFFFF80012345678ULL && M->Cpu.Cr0 == 0x80050033ULL && M->Power.S3Count == 0u,
          "BSP untouched on missing FACS vector");

    /* NEGATIVE CONTROL 2: Out-of-bounds FACS Waking Vector (0xB8000 VGA MMIO & 0x100000 >= 1MiB) */
    CSM_U32 BadVecs[2] = { 0x000B8000u, 0x00100000u };
    for (CSM_U32 i = 0; i < 2u; i++) {
      CSM_U8 B4[4]; CsmWriteLe32(B4, BadVecs[i]);
      CsmPhysWrite(M, M->AcpiFacsGpa + 12ULL, 4u, B4);
      CsmIoWrite(M, 0x0604u, 2u, 0x2C01u);
      CHECK(!M->Power.S3Pending && M->Power.S3LastErr == CSM_S3_ERR_BAD_WAKING_VECTOR &&
            M->Cpu.Rip == 0xFFFFF80012345678ULL,
            "OOB FACS waking vector failed closed");
    }

    /* NEGATIVE CONTROL 3: Absent J516c S2R prerequisites */
    const CSM_U32 ValidVec = 0x00012344u;
    { CSM_U8 B4[4]; CsmWriteLe32(B4, ValidVec); CsmPhysWrite(M, M->AcpiFacsGpa + 12ULL, 4u, B4); }
    M->Power.S3PrereqOk = CSM_FALSE;
    CsmIoWrite(M, 0x0604u, 2u, 0x2C01u);
    CHECK(!M->Power.S3Pending && M->Power.S3LastErr == CSM_S3_ERR_J516C_PREREQ &&
          M->Cpu.Rip == 0xFFFFF80012345678ULL,
          "Absent J516c S2R prerequisites failed closed");

    /* NEGATIVE CONTROL 4: Host S2R hook refusal */
    M->Power.S3PrereqOk = CSM_TRUE;
    HostCtx.SuspendReturnCode = CSM_S3_ERR_HOST_REFUSED;
    CsmIoWrite(M, 0x0604u, 2u, 0x2C01u);
    CHECK(M->Power.S3Pending && M->Cpu.Halted == 1u, "Valid preflight queued S3Pending");
    CHECK(CsmPowerExecuteS3(M) == CSM_S3_ERR_HOST_REFUSED, "Host refusal propagated");
    CHECK(!M->Power.S3Pending && !M->Power.DisplayBlanked && M->Cpu.Halted == 0u &&
          M->Cpu.Rip == 0xFFFFF80012345678ULL && M->Power.S3Count == 0u,
          "Host S3 refusal preserved BSP/display state cleanly");

    /* POSITIVE FULL 16-CPU SMP S3 SUSPEND & RESUME */
    HostCtx.SuspendReturnCode = CSM_S3_OK;
    HostCtx.EventLen = 0u;
    gJitInvCount = 0u;
    gHwMmuFlushCount = 0u;
    CsmIoWrite(M, 0x0600u, 2u, 0x8000u); /* Clear WAK_STS */
    CsmIoWrite(M, 0x50FCu, 4u, 0x07u);   /* Clear fault bits */
    CsmIoWrite(M, 0x0604u, 2u, 0x2C01u); /* SLP_EN | SLP_TYP=3 | SCI_EN */
    CHECK(M->Power.S3Pending && M->Cpu.Halted == 1u, "S3 entry armed");
    CHECK(CsmPowerExecuteS3(M) == CSM_S3_OK, "16-CPU SMP S3 suspend/resume succeeded");

    /* Verify exact handshake ordering: blank_on(1) -> suspend(2) -> blank_off(3) */
    CHECK(HostCtx.EventLen == 3u && HostCtx.EventSeq[0] == 1u &&
          HostCtx.EventSeq[1] == 2u && HostCtx.EventSeq[2] == 3u &&
          HostCtx.LastWakeVec == ValidVec,
          "S3 handshake sequence blank -> suspend -> unblank verified");

    /* Verify BSP Real-Mode ACPI §16.1.6 waking state */
    CHECK(M->Cpu.Cr0 == 0x60000010ULL && M->Cpu.Cr3 == 0ULL && M->Cpu.Efer == 0ULL,
          "BSP resumed in Real Mode (PE=0, PG=0, EFER=0)");
    CHECK(M->Cpu.Seg[X86_SEG_CS].Selector == 0x1234u &&
          M->Cpu.Seg[X86_SEG_CS].Base == 0x12340ULL &&
          M->Cpu.Rip == 0x4ULL &&
          M->Cpu.Rflags == 0x2ULL &&
          M->Cpu.A20Enabled == 1u &&
          M->Cpu.Halted == 0u,
          "BSP resumed at exact FACS CS:IP = 1234:0004 with IF=0");
    CHECK(M->Cpu.HwMmu == &FakeHwMmu[0] && M->Cpu.TsoActive == 1u,
          "BSP HwMmu pointer & TsoActive preserved");
    CHECK(M->Cpu.TlbInitialized == CSM_TRUE &&
          M->Cpu.TlbRead[0].Tag == CSM_TLB_INVALID &&
          M->Cpu.TlbWrite[0].Tag == CSM_TLB_INVALID &&
          M->Cpu.TlbExec[0].Tag == CSM_TLB_INVALID,
          "BSP SoftTLB properly initialized to CSM_TLB_INVALID after S3 wake");
    CHECK(gJitInvCount >= 1u && gHwMmuFlushCount == 16u,
          "JIT invalidated and all 16 vCPU HW-MMU shadow roots flushed");

    /* Verify all 15 APs parked cleanly for INIT-SIPI-SIPI with preserved Lapic.Id & HwMmu */
    for (CSM_U32 v = 1u; v < 16u; v++) {
      CSM_AP_VCPU *Ap = CsmGetApVcpu(M, v);
      CHECK(Ap->State == CSM_AP_WAIT_INIT &&
            Ap->Lapic.Id == (v << 24) &&
            Ap->Cpu.HwMmu == &FakeHwMmu[v],
            "Secondary AP parked cleanly for INIT-SIPI-SIPI");
    }

    /* Verify preserved PCI BARs, IOAPIC redir, guest RAM canary, WAK_STS, SCI_EN, and counters */
    CHECK(PciRead32(M, 0x05, 0, 0x10) == (CSM_U32)CSM_GPA_XHCI_MMIO_BASE &&
          PciRead32(M, 0x01, 2, 0x20) == (CSM_PIO_UHCI_BASE | 1u),
          "PCI BARs preserved across S3");
    CHECK(M->IoApic.Redir[11] == 0x000000000000A051ULL, "IOAPIC redirection entry preserved");
    {
      CSM_U8 C8[8]; CsmPhysRead(M, RamCanaryAddr, 8u, C8);
      CHECK(CsmReadLe64(C8) == RamCanaryVal, "Guest RAM preserved across S3");
    }
    CHECK((CsmIoRead(M, 0x0600u, 2u) & 0x8000u) != 0u, "PM1a_STS.WAK_STS == 1");
    CHECK((CsmIoRead(M, 0x0604u, 2u) & 0x0001u) != 0u, "PM1a_CNT.SCI_EN preserved");
    CSM_U32 Dslp = CsmIoRead(M, 0x50F8u, 4u);
    CHECK((Dslp & 0x01u) == 0u && (Dslp & 0x04u) != 0u &&
          ((Dslp >> 8) & 0xFFu) == 0u && ((Dslp >> 16) & 0xFFFFu) == 1u,
          "G7PM DSLP reports unblanked, S3_RESUMED=1, err=0, S3_COUNT=1");
  }

  printf("ALL_CSM_HOST_E2E_CHECKS_PASSED\n");
  free(UsbDiskBuf);
  free(M);
  free(Scratch);
  free(Vram);
  free(Ram);
  return 0;
}
'''


def build_and_run_csm_harness(*, scratch: Path, overlay_dir: Path, clang: Path, iasl: Path) -> dict:
    harness_c = scratch / "csm_usb_power_e2e.c"
    harness_bin = scratch / "csm_usb_power_e2e"
    live_dsdt = scratch / "live_dsdt.aml"
    harness_c.write_text(HOST_HARNESS_C)

    c_sources = [
        harness_c,
        overlay_dir / "AuroraCsmAudioUsb.c",
        overlay_dir / "AuroraCsmAcpi.c",
        overlay_dir / "AuroraCsmDevices.c",
        overlay_dir / "AuroraCsmMmu.c",
        overlay_dir / "AuroraCsmCore.c",
        overlay_dir / "AuroraCsmCpu.c",
        overlay_dir / "AuroraCsmSseFpu.c",
        overlay_dir / "AuroraCsmStorage.c",
        overlay_dir / "AuroraCsmNetPxe.c",
        overlay_dir / "AuroraCsmBios.c",
        overlay_dir / "AuroraCsmUefi.c",
    ]
    cmd = [
        str(clang), "-std=c11", "-O2", "-DAURORA_CSM_HOST",
        "-Wall", "-Wextra", "-Wno-unused-function", "-Wno-unused-parameter",
        "-Werror", f"-I{overlay_dir}",
        *[str(s) for s in c_sources],
        "-o", str(harness_bin),
    ]
    run(cmd)
    res = run([str(harness_bin), str(live_dsdt)])
    require("ALL_CSM_HOST_E2E_CHECKS_PASSED" in res.stdout, f"Harness output:\n{res.stdout}")

    # Disassemble live guest-extracted DSDT with iasl -d and validate AML symbols & _PRT routing
    dis_dsl = scratch / "live_dsdt.dsl"
    if dis_dsl.exists():
        dis_dsl.unlink()
    run([str(iasl), "-d", str(live_dsdt)], cwd=scratch)
    dsl = dis_dsl.read_text()

    required_tokens = [
        "Name (_S0,",
        "Name (_S3,",
        "Name (_S5,",
        "Method (_PTS,",
        "Method (_WAK,",
        "Device (G7PM)",
        'EisaId ("PNP0C02")',
        "OperationRegion (G7IO, SystemIO, 0x50E0, 0x20)",
        "Device (AC0)",
        '"ACPI0003"',
        "Method (_PSR,",
        "Device (BAT0)",
        'EisaId ("PNP0C0A")',
        "Method (_BIF,",
        "Method (_BST,",
        "Device (KBL0)",
        '"NTAS0051"',
        "Method (KBGL,",
        "Method (KBSL,",
        "Device (GFX0)",
        "Name (_ADR, 0x00020000)",
        "Method (_DOD,",
        "0x80000110",
        "Device (LCD0)",
        "Name (_ADR, 0x0110)",
        "Method (_BCL,",
        "Method (_BCM,",
        "Method (_BQC,",
        "Device (UHCI)",
        "Device (XHCI)",
        "Device (CPUF)",
    ]
    for tok in required_tokens:
        require(tok in dsl, f"Disassembled DSDT missing token: {tok}")

    # Verify _PRT (PICP and APCP) IRQ routing in disassembled DSDT:
    #   UHCI (00:01.2 pin 3) -> LNKD (PICP) / GSI 10 (APCP)
    #   xHCI (00:05.0 pin 0) -> LNKA (PICP) / GSI 11 (APCP)
    #   VGA  (00:02.0 pin 0) -> LNKB (PICP) / GSI 10 (APCP)
    #   AHCI (00:1F.2 pin 0) -> LNKC (PICP) / GSI 11 (APCP)
    prt_checks = [
        ("uhci_picp_lnkd", r"0x0001FFFF,\s*0x03,\s*LNKD,(?:\s*,)?\s*Zero"),
        ("uhci_apcp_gsi10", r"0x0001FFFF,\s*0x03,\s*Zero,\s*0x0A"),
        ("xhci_picp_lnka", r"0x0005FFFF,\s*Zero,\s*LNKA,(?:\s*,)?\s*Zero"),
        ("xhci_apcp_gsi11", r"0x0005FFFF,\s*Zero,\s*Zero,\s*0x0B"),
        ("vga_picp_lnkb", r"0x0002FFFF,\s*Zero,\s*LNKB,(?:\s*,)?\s*Zero"),
        ("vga_apcp_gsi10", r"0x0002FFFF,\s*Zero,\s*Zero,\s*0x0A"),
        ("ahci_picp_lnkc", r"0x001FFFFF,\s*Zero,\s*LNKC,(?:\s*,)?\s*Zero"),
        ("ahci_apcp_gsi11", r"0x001FFFFF,\s*Zero,\s*Zero,\s*0x0B"),
    ]
    prt_results = {}
    for name, pat in prt_checks:
        found = re.search(pat, dsl, re.MULTILINE) is not None
        require(found, f"Disassembled DSDT _PRT check failed: {name} ({pat})")
        prt_results[name] = True

    return {
        "c_harness_passed": True,
        "uhci_xhci_irq_disjoint": {"uhci_irq": 10, "xhci_irq": 11},
        "uhci_dma_enum_and_irq10": True,
        "xhci_hid_tablet_and_keyboard": True,
        "xhci_bot_scsi_inquiry_readcap_read10_write10": True,
        "xhci_bot_negative_oob_lba_ro_bad_cbw": True,
        "acpi_tables_and_checksums_valid": True,
        "iasl_disassembly_verified": True,
        "live_dsdt_bytes": live_dsdt.stat().st_size,
        "live_dsdt_sha256": sha256_file(live_dsdt),
        "prt_routing_verified": prt_results,
        "brightness_dxp1_kbd_bl_g9sm_roundtrip": True,
        "s3_16cpu_smp_enter_wake_and_negatives": True,
    }


WMI_HOST_MOCK_C = r'''
#include <stdio.h>
#include <stdint.h>
#include <string.h>
typedef uint8_t  BYTE;
typedef uint16_t WORD;
typedef uint32_t DWORD;
typedef uint32_t ULONG;
#include "gxp.h"
#include "panel_abi.h"

typedef struct {
    BYTE ucDisplayPolicy;
    BYTE ucACBrightness;
    BYTE ucDCBrightness;
} G7_DISPLAY_BRIGHTNESS;

typedef struct {
    ULONG Brightness;
    ULONG MaxBrightness;
} G7_APPLE_KBL_BRIGHTNESS;

typedef struct {
    int available, ac_online, batt_pct, charging, critical, no_battery;
    DWORD life_sec;
} G7_ACPI_POWER_INFO;

extern int g7power_main(int argc, char **argv);

static int   g_os_ok = 1;
static DWORD g_os_maj = 6u, g_os_min = 3u, g_os_bld = 9600u;
static int   g_smc_corrupt = 0;
static BYTE  g_bright = 80u;
static ULONG g_nits = 400u;
static ULONG g_kbl = 128u;

int mock_check_os(DWORD *maj, DWORD *min, DWORD *bld) {
    *maj = g_os_maj; *min = g_os_min; *bld = g_os_bld;
    return g_os_ok;
}
void mock_query_acpi_power(G7_ACPI_POWER_INFO *out) {
    memset(out, 0, sizeof(*out));
    out->available = 1; out->ac_online = 1; out->batt_pct = 88;
    out->charging = 1; out->life_sec = 0xFFFFFFFFu;
}
int mock_query_smc_raw(GXP_INFO *info_out, BYTE g9sm[32]) {
    info_out->version = 1u; info_out->size = sizeof(*info_out);
    info_out->chip = 0x6031u; info_out->board = 0x46u; info_out->capabilities = GXP_CAP_SMC;
    memset(g9sm, 0, 32u);
    g9sm[0]='G'; g9sm[1]='9'; g9sm[2]='S'; g9sm[3]='M';
    g9sm[4]=1u; g9sm[5]=32u; g9sm[6]=0x3Fu; g9sm[7]=0u;
    g9sm[8]=g_smc_corrupt ? 3u : 4u; /* odd seqlock when corrupt */
    g9sm[12]=88u; g9sm[13]=1u; g9sm[14]=1u; g9sm[15]=1u;
    g9sm[16]=0xE5u; g9sm[17]=0x01u; /* 485 deci-C */
    g9sm[18]=0x3Bu; g9sm[19]=0x01u; /* 315 deci-C */
    return 0;
}
int mock_query_dxp_panel(GXP_PANEL_STATUS *out) {
    memset(out, 0, sizeof(*out));
    out->version = 1u; out->size = sizeof(*out);
    out->flags = GXP_PANEL_FLAG_LIVE | GXP_PANEL_FLAG_RATE_VALID | GXP_PANEL_FLAG_NITS_VALID | GXP_PANEL_FLAG_READY;
    out->magic = GXP_PANEL_MAGIC; out->refresh_hz = 120u; out->brightness_nits = g_nits;
    return 1;
}
int mock_step_dxp_panel(ULONG dir, GXP_PANEL_STATUS *out) {
    if (dir == GXP_PANEL_STEP_UP) g_nits += 25u;
    else if (dir == GXP_PANEL_STEP_DOWN && g_nits >= 25u) g_nits -= 25u;
    else return 0;
    return mock_query_dxp_panel(out);
}
int mock_lcd_query_levels(BYTE levels[256], int *count_out) {
    static const BYTE kLvls[11] = {0,10,20,30,40,50,60,70,80,90,100};
    memcpy(levels, kLvls, sizeof(kLvls));
    *count_out = 11;
    return 1;
}
int mock_lcd_query_brightness(G7_DISPLAY_BRIGHTNESS *out) {
    out->ucDisplayPolicy = 3u; out->ucACBrightness = g_bright; out->ucDCBrightness = g_bright;
    return 1;
}
int mock_lcd_set_brightness(const G7_DISPLAY_BRIGHTNESS *in) {
    if (in->ucACBrightness > 100u) return 0;
    g_bright = in->ucACBrightness;
    return 1;
}
int mock_wmi_query_brightness(int *cur_out, int *levels_out) {
    *cur_out = (int)g_bright; *levels_out = 11; return 1;
}
int mock_kbl_get(G7_APPLE_KBL_BRIGHTNESS *out) {
    out->Brightness = g_kbl; out->MaxBrightness = 255u; return 1;
}
int mock_kbl_set(ULONG level) {
    if (level > 255u) return 0;
    g_kbl = level; return 1;
}

#define ASSERT_RC(rc, exp, name) do { \
    if ((rc) != (exp)) { fprintf(stderr, "WMI TEST FAIL %s: got %d expected %d\n", (name), (rc), (exp)); return 1; } \
} while (0)

int main(void) {
    char *a_probe[]   = { "g7power_wmi.exe", "/probe" };
    char *a_setb[]    = { "g7power_wmi.exe", "/set-brightness:75" };
    char *a_badb[]    = { "g7power_wmi.exe", "/set-brightness:101" };
    char *a_setk[]    = { "g7power_wmi.exe", "/set-kbd-bl:192" };
    char *a_badk[]    = { "g7power_wmi.exe", "/set-kbd-bl:256" };
    char *a_stepup[]  = { "g7power_wmi.exe", "/panel-step:up" };
    char *a_badstep[] = { "g7power_wmi.exe", "/panel-step:sideways" };

    ASSERT_RC(g7power_main(2, a_probe), 0, "probe_win81");
    ASSERT_RC(g7power_main(2, a_setb), 0, "set_brightness_75");
    if (g_bright != 75u) return 2;
    ASSERT_RC(g7power_main(2, a_badb), 2, "reject_brightness_101");
    if (g_bright != 75u) return 3;
    ASSERT_RC(g7power_main(2, a_setk), 0, "set_kbd_192");
    if (g_kbl != 192u) return 4;
    ASSERT_RC(g7power_main(2, a_badk), 2, "reject_kbd_256");
    if (g_kbl != 192u) return 5;
    ASSERT_RC(g7power_main(2, a_stepup), 0, "panel_step_up");
    if (g_nits != 425u) return 6;
    ASSERT_RC(g7power_main(2, a_badstep), 2, "reject_bad_step");

    /* Torn G9SM -> exit 5 (EXIT_DATA_ERROR) */
    g_smc_corrupt = 1;
    ASSERT_RC(g7power_main(2, a_probe), 5, "reject_corrupt_g9sm");
    g_smc_corrupt = 0;

    /* Unsupported OS (Win10) -> exit 10 */
    g_os_ok = 0; g_os_maj = 10u; g_os_min = 0u; g_os_bld = 22631u;
    ASSERT_RC(g7power_main(2, a_probe), 10, "reject_win10");

    printf("WMI_HOST_BEHAVIORAL_E2E_PASSED\n");
    return 0;
}
'''


def build_and_audit_g7power_wmi(
    *,
    scratch: Path,
    clang: Path,
    mingw_cc: Path,
    mingw_objdump: Path,
) -> dict:
    wmi_exe = scratch / "g7power_wmi.exe"
    # 1. Cross-compile native x64 PE32+ binary -> <out-dir>/g7power_wmi.exe
    run([
        str(mingw_cc), "-std=c99", "-O2", "-Wall", "-Wextra", "-Werror",
        "-DWINVER=0x0600", "-D_WIN32_WINNT=0x0600",
        str(WMI_SRC), "-o", str(wmi_exe),
        "-Wl,--subsystem,console:6.0",
        "-Wl,--major-os-version,6,--minor-os-version,0",
        "-Wl,--major-subsystem-version,6,--minor-subsystem-version,0",
        "-Wl,--no-insert-timestamp",
        "-Wl,--dynamicbase,--nxcompat,--disable-high-entropy-va",
        "-lole32", "-loleaut32", "-lwbemuuid",
    ])
    data = wmi_exe.read_bytes()
    require(data[:2] == b"MZ", "g7power_wmi.exe missing MZ header")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    require(data[pe_off:pe_off + 4] == b"PE\x00\x00", "missing PE signature")
    machine, _, timestamp = struct.unpack_from("<HHI", data, pe_off + 4)
    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    os_maj, os_min = struct.unpack_from("<HH", data, opt_off + 40)
    sub_maj, sub_min = struct.unpack_from("<HH", data, opt_off + 48)
    subsystem = struct.unpack_from("<H", data, opt_off + 68)[0]

    require(machine == 0x8664 and magic == 0x020B, "g7power_wmi.exe not PE32+ AMD64")
    require(timestamp == 0, "g7power_wmi.exe non-zero timestamp")
    require((os_maj, os_min) == (6, 0) and (sub_maj, sub_min) == (6, 0), "NT 6.0 floor mismatch")
    require(subsystem == 3, "not WINDOWS_CUI subsystem")

    # Audit disassembly for zero Ring-3 port I/O instructions
    dis = run([str(mingw_objdump), "-d", str(wmi_exe)]).stdout
    port_io_hits = []
    port_re = re.compile(r"^\s*[0-9a-f]+:\s+(?:[0-9a-f]{2}\s+)+(in|out|inb|inw|inl|outb|outw|outl|insb|insw|insl|outsb|outsw|outsl)\b", re.IGNORECASE)
    for line in dis.splitlines():
        if port_re.match(line):
            port_io_hits.append(line.strip())
    require(len(port_io_hits) == 0, f"Forbidden Ring-3 port I/O found: {port_io_hits[:5]}")

    # 2. Host behavioral E2E test of g7power_wmi.c
    mock_c = scratch / "wmi_host_mock.c"
    wmi_host_bin = scratch / "g7power_wmi_host_test"
    mock_c.write_text(WMI_HOST_MOCK_C)
    run([
        str(clang), "-std=c99", "-O2", "-DG7POWER_HOST_TEST",
        "-Wall", "-Wextra", "-Werror",
        f"-I{WMI_SRC.parent}",
        f"-I{GLASS7_ROOT / 'include'}",
        f"-I{GLASS7_ROOT / 'drivers/bridge'}",
        str(WMI_SRC), str(mock_c),
        "-o", str(wmi_host_bin),
    ])
    res = run([str(wmi_host_bin)])
    require("WMI_HOST_BEHAVIORAL_E2E_PASSED" in res.stdout, f"WMI host test failed:\n{res.stdout}")
    require("0x6031" not in res.stdout and "0x46" not in res.stdout, "Privacy leak of chip/board ID in stdout")

    return {
        "exe_path": str(wmi_exe),
        "exe_bytes": len(data),
        "exe_sha256": sha256_file(wmi_exe),
        "pe32p_amd64_nt60_verified": True,
        "zero_ring3_port_io": True,
        "host_behavioral_e2e_passed": True,
        "privacy_no_chip_board_leak": True,
    }


def main(argv: list[str] | None = None) -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--source", type=Path,
        default=Path(os.environ["MU_EXPORT"]) if os.environ.get("MU_EXPORT") else None,
        help="Exported Mu PC profile (or set MU_EXPORT)",
    )
    parser.add_argument(
        "--out-dir", "--scratch", "--work-dir", dest="out_dir", type=Path,
        default=Path(os.environ["G7_SCRATCH_DIR"]) if os.environ.get("G7_SCRATCH_DIR") else None,
        help="Private scratch output directory (defaults to a fresh temp directory)",
    )
    args = parser.parse_args(argv)
    if args.source is None:
        parser.error("--source (or MU_EXPORT env var) is required")

    mu_export = args.source.resolve()
    scratch = (args.out_dir.resolve() if args.out_dir is not None
               else Path(tempfile.mkdtemp(prefix="glass7-usb-power-")))
    scratch.mkdir(parents=True, exist_ok=True)
    overlay_dir = scratch / "overlay"
    artifact_json = scratch / "usb_power_e2e.json"

    iasl = resolve_tool("IASL", "iasl")
    clang = resolve_tool("CLANG", "clang")
    mingw_cc = resolve_tool("MINGW_CC", "x86_64-w64-mingw32-gcc")
    mingw_objdump = resolve_tool("MINGW_OBJDUMP", "x86_64-w64-mingw32-objdump")

    require(FAILURE_MODES_MD.is_file(), "USB_POWER_FAILURE_MODES.md missing")
    require(USB_PATCH.is_file(), "usb-xhci-uhci.patch missing")
    require(ACPI_PATCH.is_file(), "acpi-brightness-sleep.patch missing")
    require(WMI_SRC.is_file(), "g7power_wmi.c missing")

    t0 = time.time()
    patch_res = compose_and_patch(mu_export=mu_export, scratch=scratch, overlay_dir=overlay_dir, iasl=iasl)
    csm_res = build_and_run_csm_harness(scratch=scratch, overlay_dir=overlay_dir, clang=clang, iasl=iasl)
    wmi_res = build_and_audit_g7power_wmi(scratch=scratch, clang=clang, mingw_cc=mingw_cc, mingw_objdump=mingw_objdump)
    elapsed_s = round(time.time() - t0, 3)

    report = {
        "schema": 1,
        "suite": "glass7_usb_brightness_s3_e2e",
        "qualification_scope": "host_emulation_iasl_validation_and_x64_cross_build",
        "hardware_touched": False,
        "elapsed_seconds": elapsed_s,
        "failure_modes_doc_sha256": sha256_file(FAILURE_MODES_MD),
        "overlay_and_patches": patch_res,
        "csm_usb_acpi_s3_e2e": csm_res,
        "g7power_wmi_x64": wmi_res,
        "overall_status": "PASS",
    }
    artifact_json.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
    print(f"\nE2E PASS -> {artifact_json}")


if __name__ == "__main__":
    main()
