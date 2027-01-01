#!/usr/bin/env python3
"""End-to-end verification suite for Glass7 HighMem (>2 GiB Guest RAM),
Fast 64-bit Multi-PRDT AHCI Storage (--ahci-only), and offline msahci registry staging.

Workflow:
1. Composes a fresh prepare.py overlay in `<work-dir>/overlay`.
2. Applies highmem-4g.patch + ahci-fast-io.patch cleanly (also checks reverse
   order and --wddm-irq compatibility, plus bare-metal AArch64 UEFI syntax).
3. Compiles and executes a native host C E2E harness linking the real patched
   AuroraCsm modules under -O2 -Wall -Wextra -Werror:
   a) 4 GiB & 8 GiB guest RAM configurations:
      - E820 table validation via CsmBiosGetE820Entry & INT 15h AX=E820h
        (zero overlap with 0xC0000000..0xFFFFFFFF PCI MMIO hole)
      - CMOS 0x34/0x35 & 0x5B..0x5D, SMBIOS Type 19 split, ACPI SRAT & DSDT
        64-bit PCI _CRS QWordMemory (disassembled & verified with iasl -d)
      - CsmGpaToHva + CsmMmu 64-bit 4-level paging + CsmMemRead/Write across
        0x00100000, 0xBFFF0000, 0x1_0000_0000, 0x1_3FFF_F000 (and 8 GiB tail)
   b) Fast AHCI (8086:2922) --ahci-only + 64-bit multi-PRDT DMA:
      - --ahci-only topology (HDD exclusively on AHCI Port 0; IDE Ch0 hidden;
        optional ATAPI CD-ROM preserved; dynamic PCI BAR5 relocation)
      - 256 KiB 64-entry scatter/gather READ/WRITE_DMA_EXT across mixed Low
        (<3 GiB) + High (>4 GiB, non-zero DBAU/CLBU/FBU/CTBAU) with SHA-256
      - 512 KiB coalesced single-burst write/read & 64 KiB COW-line alignment
      - NCQ READ/WRITE FPDMA QUEUED (0x60/0x61) + PxSACT + SDB FIS
      - Throughput comparison: AHCI 256 KiB multi-PRDT DMA vs 512-byte PIO IDE
      - Negative controls: OOB LBA, PCI MMIO-hole GPA DMA, boundary-straddling
        PRDT, OOB >4 GiB GPA DMA, and MMIO-hole CTBA rejection
4. Verifies tools/stage/enable_msahci.py (copy, in-place+backup, rollback,
   storahci+StartOverride, dirty-hive fail-closed, and hivexsh cross-check).
5. Writes verifiable artifact JSON to `<work-dir>/highmem_ahci_e2e.json`.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
from typing import Any, Dict, List

sys.dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
GLASS7_ROOT = HERE.parent
DEFAULT_MU_REPO = GLASS7_ROOT.parent / "mu"


HARNESS_C = r'''
#include <CommonCrypto/CommonDigest.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#include "AuroraCsmMachine.h"
#include "AuroraCsmBiosRom.h"

#define TEST_DISK_BYTES   (64ULL * 1024ULL * 1024ULL)  /* 64 MiB virtual disk */
#define TEST_CDROM_BYTES  (2ULL * 1024ULL * 1024ULL)   /* 2 MiB optional CD-ROM */
#define TEST_SCRATCH_SIZE (32u * 1024u * 1024u)

typedef struct {
  CSM_U8   *Hdd;
  CSM_U64  HddSize;
  CSM_U8   *Cdrom;
  CSM_U64  CdromSize;
  CSM_U64  ReadCalls;
  CSM_U64  WriteCalls;
  CSM_U64  UnalignedSplitLines;
  CSM_U64  FakeNowNs;
  CSM_BOOL LogEnabled;
} TEST_HOST_CTX;

static CSM_U64 NowMonoNs(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (CSM_U64)ts.tv_sec * 1000000000ULL + (CSM_U64)ts.tv_nsec;
}

static CSM_U64 HostGetDiskSize(void *Ctx, CSM_U32 DriveId) {
  TEST_HOST_CTX *H = (TEST_HOST_CTX *)Ctx;
  if (DriveId == CSM_DRIVE_HDD)   return H->HddSize;
  if (DriveId == CSM_DRIVE_CDROM) return H->CdromSize;
  return 0ULL;
}

static CSM_BOOL HostReadDisk(void *Ctx, CSM_U32 DriveId, CSM_U64 Off, CSM_U32 Len, void *OutBuf) {
  TEST_HOST_CTX *H = (TEST_HOST_CTX *)Ctx;
  CSM_U8 *Src = (DriveId == CSM_DRIVE_HDD) ? H->Hdd : (DriveId == CSM_DRIVE_CDROM ? H->Cdrom : NULL);
  CSM_U64 Sz  = (DriveId == CSM_DRIVE_HDD) ? H->HddSize : (DriveId == CSM_DRIVE_CDROM ? H->CdromSize : 0ULL);
  if (!Src || Off > Sz || (CSM_U64)Len > (Sz - Off)) {
    return CSM_FALSE;
  }
  memcpy(OutBuf, Src + Off, Len);
  if (DriveId == CSM_DRIVE_HDD) {
    H->ReadCalls++;
  }
  return CSM_TRUE;
}

static CSM_BOOL HostWriteDisk(void *Ctx, CSM_U32 DriveId, CSM_U64 Off, CSM_U32 Len, const void *InBuf) {
  TEST_HOST_CTX *H = (TEST_HOST_CTX *)Ctx;
  if (DriveId != CSM_DRIVE_HDD || !H->Hdd || Off > H->HddSize || (CSM_U64)Len > (H->HddSize - Off)) {
    return CSM_FALSE;
  }
  memcpy(H->Hdd + Off, InBuf, Len);
  H->WriteCalls++;
  return CSM_TRUE;
}

static CSM_U64 HostGetTicksNs(void *Ctx) {
  TEST_HOST_CTX *H = (TEST_HOST_CTX *)Ctx;
  return H->FakeNowNs ? H->FakeNowNs : NowMonoNs();
}

static void HostLog(void *Ctx, const char *Msg) {
  TEST_HOST_CTX *H = (TEST_HOST_CTX *)Ctx;
  if (H && H->LogEnabled && Msg) {
    fprintf(stderr, "%s", Msg);
  }
}

static void Sha256Hex(const void *Buf, size_t Len, char HexOut[65]) {
  unsigned char Digest[CC_SHA256_DIGEST_LENGTH];
  static const char Dig[] = "0123456789abcdef";
  CC_SHA256(Buf, (CC_LONG)Len, Digest);
  for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
    HexOut[i * 2]     = Dig[(Digest[i] >> 4) & 0xFu];
    HexOut[i * 2 + 1] = Dig[Digest[i] & 0xFu];
  }
  HexOut[64] = '\0';
}

static CSM_U8 *AllocAlignedRam(CSM_U64 Bytes, void **RawOut, CSM_U64 *RawBytesOut) {
  CSM_U64 Total = Bytes + 0x200000ULL;
  void *P = mmap(NULL, (size_t)Total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (P == MAP_FAILED) {
    return NULL;
  }
  *RawOut = P;
  *RawBytesOut = Total;
  uintptr_t Aligned = ((uintptr_t)P + 0x1FFFFFULL) & ~(uintptr_t)0x1FFFFFULL;
  return (CSM_U8 *)Aligned;
}

static void FillPattern(CSM_U8 *Buf, size_t Len, CSM_U64 Seed) {
  CSM_U64 x = Seed ^ 0x9E3779B97F4A7C15ULL;
  for (size_t i = 0; i < Len; i++) {
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    Buf[i] = (CSM_U8)((x * 2685821657736338717ULL) >> 56);
  }
}

static CSM_U8 AcpiSum(const CSM_U8 *Buf, size_t Len) {
  CSM_U8 s = 0;
  for (size_t i = 0; i < Len; i++) s = (CSM_U8)(s + Buf[i]);
  return s;
}

static int InitMachine(CSM_MACHINE *M, TEST_HOST_CTX *H, CSM_U8 *Ram, CSM_U64 RamBytes,
                       CSM_U8 *Vram, CSM_U8 *Scratch, CSM_U8 AhciOnly) {
  CSM_HOST_OPS Ops;
  memset(&Ops, 0, sizeof(Ops));
  Ops.Ctx             = H;
  Ops.GetDiskSize     = HostGetDiskSize;
  Ops.ReadDisk        = HostReadDisk;
  Ops.WriteDisk       = HostWriteDisk;
  Ops.GetTicksNs      = HostGetTicksNs;
  Ops.Log             = HostLog;
  Ops.NumVcpus        = 1u;
  Ops.BootDeviceOrder = 3u;
  Ops.DisableNic      = 1u;
  Ops.DisablePxe      = 1u;
  Ops.DisableAudio    = 1u;
  Ops.DisableUsb      = 1u;
  Ops.AhciOnly        = AhciOnly;

  /* Valid MBR signature on sector 0 so CsmBiosPrepareBoot succeeds cleanly. */
  H->Hdd[510] = 0x55u;
  H->Hdd[511] = 0xAAu;

  return CsmMachineInit(M, &Ops, Ram, RamBytes, Vram, Scratch, TEST_SCRATCH_SIZE,
                        CSM_BOOT_LEGACY_BIOS, CSM_FALSE, CSM_FALSE) ? 1 : 0;
}

/* Helper: verify HighMem (4 GiB or 8 GiB) E820, ACPI/SMBIOS, CsmGpaToHva, and 64-bit CsmMmu paging */
static int VerifyHighMemConfig(CSM_U64 RamMiB, const char *DsdtDumpPath, TEST_HOST_CTX *H,
                               CSM_U8 *Vram, CSM_U8 *Scratch, FILE *JsonOut) {
  CSM_U64 RamBytes = RamMiB * 1024ULL * 1024ULL;
  void *RawRam = NULL;
  CSM_U64 RawBytes = 0;
  CSM_U8 *Ram = AllocAlignedRam(RamBytes, &RawRam, &RawBytes);
  if (!Ram) {
    fprintf(stderr, "FAIL: mmap %llu MiB failed\n", (unsigned long long)RamMiB);
    return 0;
  }

  CSM_MACHINE *M = (CSM_MACHINE *)calloc(1, sizeof(CSM_MACHINE));
  if (!M || !InitMachine(M, H, Ram, RamBytes, Vram, Scratch, 1u)) {
    fprintf(stderr, "FAIL: CsmMachineInit failed for %llu MiB\n", (unsigned long long)RamMiB);
    free(M);
    munmap(RawRam, (size_t)RawBytes);
    return 0;
  }

  int Ok = 1;
  CSM_U64 ExpectedLow  = CSM_GPA_PCI_HOLE_BASE;
  CSM_U64 ExpectedHigh = RamBytes - CSM_GPA_PCI_HOLE_BASE;
  if (M->LowRamSize != ExpectedLow || M->HighRamSize != ExpectedHigh) {
    fprintf(stderr, "FAIL: split mismatch Low=0x%llx High=0x%llx\n",
            (unsigned long long)M->LowRamSize, (unsigned long long)M->HighRamSize);
    Ok = 0;
  }

  /* 1. Validate E820 map via CsmBiosGetE820Entry AND real INT 15h AX=E820h */
  CSM_U32 E820Count = CsmBiosGetE820Entry(M, 0u, NULL, NULL, NULL);
  CSM_U64 PrevEnd = 0ULL;
  CSM_U64 UsableLow = 0ULL, UsableHigh = 0ULL;
  int PciOverlap = 0;
  int Int15Matches = 1;

  /* Prepare real-mode stack for INT 15h E820 hypercall:
   * BIOS stub layout: [SS:SP+0]=saved AX, +2=IP, +4=CS, +6=FLAGS */
  M->Cpu.Seg[X86_SEG_SS].Selector = 0x0000u;
  M->Cpu.Seg[X86_SEG_SS].Base     = 0x00000000ULL;
  M->Cpu.Seg[X86_SEG_ES].Selector = 0x0000u;
  M->Cpu.Seg[X86_SEG_ES].Base     = 0x00000000ULL;
  M->Cpu.Regs[X86_RSP]            = 0x7000ULL;
  CSM_U32 ContEbx = 0u;

  for (CSM_U32 i = 0; i < E820Count; i++) {
    CSM_U64 Base = 0, Len = 0;
    CSM_U32 Type = 0;
    CsmBiosGetE820Entry(M, i, &Base, &Len, &Type);
    CSM_U64 End = Base + Len;
    if (Len == 0ULL || End < Base || Base < PrevEnd) {
      fprintf(stderr, "FAIL: E820[%u] malformed or overlapping\n", i);
      Ok = 0;
    }
    PrevEnd = End;
    /* No Type 1 Usable RAM may intersect [0xC0000000..0xFFFFFFFF] */
    if (Type == 1u && Base < CSM_GPA_HIGH_RAM_BASE && End > CSM_GPA_PCI_HOLE_BASE) {
      PciOverlap = 1;
      Ok = 0;
    }
    if (Type == 1u) {
      if (Base >= CSM_GPA_HIGH_RAM_BASE) UsableHigh += Len;
      else UsableLow += Len;
    }

    /* Cross-check real INT 15h AX=E820h hypercall (seed CF=1 to confirm BIOS clears CF) */
    CsmPhysWrite16(M, 0x7000ULL, 0xE820u);
    CsmPhysWrite16(M, 0x7006ULL, 0x0003u);
    M->Cpu.Regs[X86_RAX] = 0x0000E820ULL;
    M->Cpu.Regs[X86_RBX] = ContEbx;
    M->Cpu.Regs[X86_RCX] = 24ULL;
    M->Cpu.Regs[X86_RDX] = 0x534D4150ULL;
    M->Cpu.Regs[X86_RDI] = 0x5000ULL;
    CsmBiosHypercall(M, CSM_BIOS_SVC_INT15);
    CSM_U16 OutFlags = CsmPhysRead16(M, 0x7006ULL);
    CSM_U64 HBase = CsmPhysRead64(M, 0x5000ULL);
    CSM_U64 HLen  = CsmPhysRead64(M, 0x5008ULL);
    CSM_U32 HType = CsmPhysRead32(M, 0x5010ULL);
    if ((OutFlags & 1u) != 0u || (CSM_U32)M->Cpu.Regs[X86_RAX] != 0x534D4150u ||
        HBase != Base || HLen != Len || HType != Type) {
      Int15Matches = 0;
      Ok = 0;
    }
    ContEbx = (CSM_U32)M->Cpu.Regs[X86_RBX];
  }
  if (ContEbx != 0u || UsableHigh != ExpectedHigh ||
      UsableLow < (2ULL * 1024ULL * 1024ULL * 1024ULL) || UsableLow > ExpectedLow) {
    Int15Matches = 0;
    Ok = 0;
  }

  /* 2. Validate CMOS high memory bytes */
  CSM_U32 CmosHigh64K = (CSM_U32)M->Rtc.Cmos[0x5B] |
                        ((CSM_U32)M->Rtc.Cmos[0x5C] << 8) |
                        ((CSM_U32)M->Rtc.Cmos[0x5D] << 16);
  int CmosOk = ((CSM_U64)CmosHigh64K * 65536ULL == ExpectedHigh);
  if (!CmosOk) Ok = 0;

  /* 3. Validate ACPI RSDP -> XSDT -> FADT -> DSDT & SRAT, and dump DSDT for iasl -d */
  CSM_U8 Rsdp[36];
  CsmPhysRead(M, M->AcpiRsdpGpa, 36u, Rsdp);
  int AcpiOk = (memcmp(Rsdp, "RSD PTR ", 8) == 0 && AcpiSum(Rsdp, 20) == 0 && AcpiSum(Rsdp, 36) == 0);
  CSM_U64 XsdtGpa = CsmReadLe64(Rsdp + 24);
  CSM_U8 Xsdt[128];
  CsmPhysRead(M, XsdtGpa, 68u, Xsdt);
  CSM_U32 XsdtLen = CsmReadLe32(Xsdt + 4);
  if (memcmp(Xsdt, "XSDT", 4) != 0 || XsdtLen < 68u || AcpiSum(Xsdt, XsdtLen) != 0) AcpiOk = 0;

  CSM_U64 FadtGpa = CsmReadLe64(Xsdt + 36);
  CSM_U64 SratGpa = CsmReadLe64(Xsdt + 60);

  CSM_U8 Fadt[244];
  CsmPhysRead(M, FadtGpa, 244u, Fadt);
  CSM_U64 DsdtGpa = CsmReadLe64(Fadt + 140);
  CSM_U8 DsdtHdr[36];
  CsmPhysRead(M, DsdtGpa, 36u, DsdtHdr);
  CSM_U32 DsdtLen = CsmReadLe32(DsdtHdr + 4);
  CSM_U8 *DsdtBuf = (CSM_U8 *)malloc(DsdtLen);
  CsmPhysRead(M, DsdtGpa, DsdtLen, DsdtBuf);
  if (memcmp(DsdtBuf, "DSDT", 4) != 0 || AcpiSum(DsdtBuf, DsdtLen) != 0) AcpiOk = 0;
  if (DsdtDumpPath) {
    FILE *df = fopen(DsdtDumpPath, "wb");
    if (df) {
      fwrite(DsdtBuf, 1, DsdtLen, df);
      fclose(df);
    }
  }
  free(DsdtBuf);

  /* Validate SRAT */
  CSM_U8 Srat[512];
  CsmPhysRead(M, SratGpa, 36u, Srat);
  CSM_U32 SratLen = CsmReadLe32(Srat + 4);
  int SratLowFound = 0, SratHighFound = 0;
  if (memcmp(Srat, "SRAT", 4) == 0 && SratLen <= sizeof(Srat)) {
    CsmPhysRead(M, SratGpa, SratLen, Srat);
    if (AcpiSum(Srat, SratLen) != 0) AcpiOk = 0;
    CSM_U32 pos = 48u;
    while (pos + 2u <= SratLen) {
      CSM_U8 t = Srat[pos], l = Srat[pos + 1];
      if (l < 2u || pos + l > SratLen) { AcpiOk = 0; break; }
      if (t == 1u && l == 40u) {
        CSM_U64 mb = CsmReadLe64(Srat + pos + 8);
        CSM_U64 ml = CsmReadLe64(Srat + pos + 16);
        if (mb == 0ULL && ml == ExpectedLow) SratLowFound = 1;
        if (mb == CSM_GPA_HIGH_RAM_BASE && ml == ExpectedHigh) SratHighFound = 1;
      }
      pos += l;
    }
  } else {
    AcpiOk = 0;
  }
  if (!SratLowFound || !SratHighFound) AcpiOk = 0;
  if (!AcpiOk) Ok = 0;

  /* 4. Validate SMBIOS Type 19 split */
  CSM_U8 Eps[31];
  CsmPhysRead(M, M->SmbiosGpa, 31u, Eps);
  CSM_U16 SmLen = CsmReadLe16(Eps + 22);
  CSM_U32 SmAddr = CsmReadLe32(Eps + 24);
  CSM_U8 *SmBuf = (CSM_U8 *)malloc(SmLen);
  CsmPhysRead(M, SmAddr, SmLen, SmBuf);
  int Sm19Low = 0, Sm19High = 0;
  for (CSM_U32 p = 0; p + 4u <= SmLen; ) {
    CSM_U8 st = SmBuf[p], sl = SmBuf[p + 1];
    if (sl < 4u || p + sl > SmLen) break;
    if (st == 19u && sl >= 15u) {
      CSM_U32 s_kb = CsmReadLe32(SmBuf + p + 4);
      CSM_U32 e_kb = CsmReadLe32(SmBuf + p + 8);
      if (s_kb == 0u && e_kb == (CSM_U32)((ExpectedLow / 1024ULL) - 1ULL)) Sm19Low = 1;
      if (s_kb == (CSM_U32)(CSM_GPA_HIGH_RAM_BASE / 1024ULL) &&
          e_kb == (CSM_U32)(((CSM_GPA_HIGH_RAM_BASE + ExpectedHigh) / 1024ULL) - 1ULL)) Sm19High = 1;
    }
    p += sl;
    while (p + 1u < SmLen && !(SmBuf[p] == 0u && SmBuf[p + 1u] == 0u)) p++;
    p += 2u;
    if (st == 127u) break;
  }
  free(SmBuf);
  int Smbios19Ok = (Sm19Low && Sm19High);
  if (!Smbios19Ok) Ok = 0;

  /* 5. Validate CsmGpaToHva negative controls (MMIO hole, ROMs, straddlers, wraparound, OOB) */
  int GpaNegOk = 1;
  if (CsmGpaToHva(M, 0x000A0000ULL, 4ULL) != NULL) GpaNegOk = 0;
  if (CsmGpaToHva(M, 0x000F0000ULL, 4ULL) != NULL) GpaNegOk = 0;
  if (CsmGpaToHva(M, 0xBFFFF800ULL, 4096ULL) != NULL) GpaNegOk = 0;
  if (CsmGpaToHva(M, 0xC0000000ULL, 4ULL) != NULL) GpaNegOk = 0;
  if (CsmGpaToHva(M, 0xE0000000ULL, 4ULL) != NULL) GpaNegOk = 0;
  if (CsmGpaToHva(M, 0xFEBF0000ULL, 4ULL) != NULL) GpaNegOk = 0;
  if (CsmGpaToHva(M, 0xFFFFF800ULL, 4096ULL) != NULL) GpaNegOk = 0;
  if (CsmGpaToHva(M, CSM_GPA_HIGH_RAM_BASE + ExpectedHigh, 4ULL) != NULL) GpaNegOk = 0;
  if (CsmGpaToHva(M, CSM_GPA_HIGH_RAM_BASE + ExpectedHigh - 2048ULL, 4096ULL) != NULL) GpaNegOk = 0;
  if (CsmGpaToHva(M, 0xFFFFFFFFFFFFFFF8ULL, 16ULL) != NULL) GpaNegOk = 0;
  if (!GpaNegOk) Ok = 0;

  /* 6. Exercise CsmMmu 64-bit 4-level Long Mode paging + CsmGpaToHva + CsmMemRead/Write
   *    at 0x00100000, 0xBFFF0000, 0x1_0000_0000, 0x1_3FFF_F000 (and 8 GiB / 16 GiB top page) */
  CSM_U64 HighTailGpa = CSM_GPA_HIGH_RAM_BASE + ExpectedHigh - 0x1000ULL;
  CSM_U64 TestGpas[5] = {
    0x00100000ULL,
    0xBFFF0000ULL,
    0x100000000ULL,
    0x13FFFF000ULL,
    HighTailGpa
  };
  const int NumGpas = (HighTailGpa != 0x13FFFF000ULL) ? 5 : 4;

  /* Build 4-level page tables at GPA 0x200000 (PML4), 0x201000 (PDPT), 0x202000 (PD), 0x203000 (PT) */
  CSM_U64 Pml4Gpa = 0x200000ULL;
  CSM_U64 PdptGpa = 0x201000ULL;
  CSM_U64 PdGpa   = 0x202000ULL;
  CSM_U64 PtGpa   = 0x203000ULL;
  memset(CsmGpaToHva(M, Pml4Gpa, 0x4000ULL), 0, 0x4000u);
  CsmPhysWrite64(M, Pml4Gpa + 0ULL, PdptGpa | 0x03ULL);
  CsmPhysWrite64(M, PdptGpa + 0ULL, PdGpa   | 0x03ULL);
  CsmPhysWrite64(M, PdGpa   + 0ULL, PtGpa   | 0x03ULL);
  for (int i = 0; i < NumGpas; i++) {
    CsmPhysWrite64(M, PtGpa + (CSM_U64)i * 8ULL, TestGpas[i] | 0x03ULL);
  }

  /* Switch CPU into 64-bit Long Mode with paging enabled */
  M->Cpu.Cr3  = Pml4Gpa;
  M->Cpu.Cr4  = X86_CR4_PAE | X86_CR4_PGE;
  M->Cpu.Efer = X86_EFER_LME | X86_EFER_LMA | X86_EFER_NXE;
  M->Cpu.Cr0  = X86_CR0_PE | X86_CR0_PG | X86_CR0_WP;
  M->Cpu.Cpl  = 0u;
  M->Cpu.Seg[X86_SEG_CS].Attr = 0xA09Bu; /* L=1, P=1, S=1, Code */
  M->Cpu.Seg[X86_SEG_DS].Attr = 0xC093u;
  CsmCpuUpdateMode(&M->Cpu);
  CsmTlbFlushAll(&M->Cpu);

  int MmuRwOk = 1;
  for (int i = 0; i < NumGpas; i++) {
    CSM_U64 Va = (CSM_U64)i * 0x1000ULL;
    CSM_U64 Gpa = TestGpas[i];
    CSM_U8 *Hva = CsmGpaToHva(M, Gpa, 4096ULL);
    if (!Hva) { MmuRwOk = 0; break; }

    CSM_U64 PhysOut = 0ULL;
    if (!CsmLinearTranslate(M, Va, CSM_TRUE, CSM_FALSE, CSM_FALSE, &PhysOut) || PhysOut != Gpa) {
      fprintf(stderr, "FAIL: CsmLinearTranslate(VA=0x%llx) -> 0x%llx expected 0x%llx\n",
              (unsigned long long)Va, (unsigned long long)PhysOut, (unsigned long long)Gpa);
      MmuRwOk = 0;
      break;
    }

    CSM_U8 WrBuf[4096], RdMem[4096], RdPhys[4096];
    FillPattern(WrBuf, sizeof(WrBuf), 0xA5000000ULL + (RamMiB << 8) + (CSM_U64)i);
    if (!CsmMemWrite(M, X86_SEG_DS, Va, sizeof(WrBuf), WrBuf)) { MmuRwOk = 0; break; }
    /* Verify direct HVA pointer, CsmPhysRead, CsmPhysRead64, and TLB-hit CsmMemRead all agree! */
    if (memcmp(Hva, WrBuf, sizeof(WrBuf)) != 0) { MmuRwOk = 0; break; }
    if (!CsmPhysRead(M, Gpa, sizeof(RdPhys), RdPhys) || memcmp(RdPhys, WrBuf, sizeof(WrBuf)) != 0) {
      MmuRwOk = 0; break;
    }
    if (CsmPhysRead64(M, Gpa + 0xFF8ULL) != CsmReadLe64(WrBuf + 0xFF8u)) { MmuRwOk = 0; break; }
    if (!CsmMemRead(M, X86_SEG_DS, Va, sizeof(RdMem), RdMem) || memcmp(RdMem, WrBuf, sizeof(WrBuf)) != 0) {
      MmuRwOk = 0; break;
    }
  }
  /* Verify no aliasing between distinct test GPAs (re-check pattern 0 after writing all others) */
  for (int i = 0; i < NumGpas && MmuRwOk; i++) {
    CSM_U8 Exp[4096], Got[4096];
    FillPattern(Exp, sizeof(Exp), 0xA5000000ULL + (RamMiB << 8) + (CSM_U64)i);
    if (!CsmMemRead(M, X86_SEG_DS, (CSM_U64)i * 0x1000ULL, sizeof(Got), Got) ||
        memcmp(Exp, Got, sizeof(Exp)) != 0) {
      MmuRwOk = 0;
    }
  }
  if (!MmuRwOk) Ok = 0;

  fprintf(JsonOut,
          "    \"%lluMiB\": {\n"
          "      \"ram_bytes\": %llu,\n"
          "      \"low_ram_bytes\": %llu,\n"
          "      \"high_ram_bytes\": %llu,\n"
          "      \"e820_entries\": %u,\n"
          "      \"e820_usable_low_bytes\": %llu,\n"
          "      \"e820_usable_high_bytes\": %llu,\n"
          "      \"e820_pci_hole_overlap\": %s,\n"
          "      \"e820_int15_verified\": %s,\n"
          "      \"cmos_high64k_verified\": %s,\n"
          "      \"acpi_srat_dsdt_verified\": %s,\n"
          "      \"smbios_type19_split_verified\": %s,\n"
          "      \"gpa_negative_controls_passed\": %s,\n"
          "      \"mmu_64bit_rw_gpas_verified\": %s,\n"
          "      \"passed\": %s\n"
          "    }",
          (unsigned long long)RamMiB,
          (unsigned long long)RamBytes,
          (unsigned long long)M->LowRamSize,
          (unsigned long long)M->HighRamSize,
          E820Count,
          (unsigned long long)UsableLow,
          (unsigned long long)UsableHigh,
          PciOverlap ? "true" : "false",
          Int15Matches ? "true" : "false",
          CmosOk ? "true" : "false",
          AcpiOk ? "true" : "false",
          Smbios19Ok ? "true" : "false",
          GpaNegOk ? "true" : "false",
          MmuRwOk ? "true" : "false",
          Ok ? "true" : "false");

  CsmMachineDestroy(M);
  free(M);
  munmap(RawRam, (size_t)RawBytes);
  return Ok;
}

/* Helpers to drive AHCI MMIO registers directly */
static void AhciMmioWr(CSM_MACHINE *M, CSM_U64 Base, CSM_U32 Off, CSM_U32 Val) {
  CsmPhysWrite32(M, Base + Off, Val);
}
static CSM_U32 AhciMmioRd(CSM_MACHINE *M, CSM_U64 Base, CSM_U32 Off) {
  return CsmPhysRead32(M, Base + Off);
}

static void SetupAhciPort(CSM_MACHINE *M, CSM_U64 Abar, CSM_U32 Port, CSM_U64 ClbGpa, CSM_U64 FbGpa) {
  CSM_U32 Po = 0x100u + Port * 0x80u;
  AhciMmioWr(M, Abar, 0x04u, 0x80000002u); /* GHC: AE=1, IE=1 */
  AhciMmioWr(M, Abar, Po + 0x00u, (CSM_U32)(ClbGpa & 0xFFFFFFFFULL));
  AhciMmioWr(M, Abar, Po + 0x04u, (CSM_U32)(ClbGpa >> 32));
  AhciMmioWr(M, Abar, Po + 0x08u, (CSM_U32)(FbGpa & 0xFFFFFFFFULL));
  AhciMmioWr(M, Abar, Po + 0x0Cu, (CSM_U32)(FbGpa >> 32));
  AhciMmioWr(M, Abar, Po + 0x10u, 0xFFFFFFFFu); /* Clear PxIS */
  AhciMmioWr(M, Abar, 0x08u, 0xFFFFFFFFu);      /* Clear HBA.IS */
  AhciMmioWr(M, Abar, Po + 0x14u, 0x7DC0007Fu); /* PxIE: DHRS, PSS, SDBS, DPS, HBDS, TFES */
  AhciMmioWr(M, Abar, Po + 0x18u, 0x00000017u); /* PxCMD: FRE | POD | SUD | ST */
}

typedef struct {
  CSM_U64 Dba;
  CSM_U32 Len;
  int     Interrupt;
} PRDT_DESC;

static void BuildAhciAtaCmd(CSM_MACHINE *M, CSM_U64 ClbGpa, CSM_U32 Slot, CSM_U64 CtbaGpa,
                            CSM_U8 AtaCmd, CSM_U64 Lba, CSM_U32 Sectors, int IsWrite, int IsNcq,
                            const PRDT_DESC *Prdt, CSM_U16 Prdtl) {
  CSM_U8 Hdr[32];
  memset(Hdr, 0, sizeof(Hdr));
  CSM_U32 Dw0 = 5u | (IsWrite ? (1u << 6) : 0u) | ((CSM_U32)Prdtl << 16);
  CsmWriteLe32(Hdr + 0, Dw0);
  CsmWriteLe32(Hdr + 4, 0u);
  CsmWriteLe32(Hdr + 8, (CSM_U32)(CtbaGpa & 0xFFFFFFFFULL));
  CsmWriteLe32(Hdr + 12, (CSM_U32)(CtbaGpa >> 32));
  CsmPhysWrite(M, ClbGpa + (CSM_U64)Slot * 32ULL, 32u, Hdr);

  CSM_U8 Fis[64];
  memset(Fis, 0, sizeof(Fis));
  Fis[0] = 0x27u; /* Register H2D FIS */
  Fis[1] = 0x80u; /* C=1 (command) */
  Fis[2] = AtaCmd;
  Fis[4] = (CSM_U8)(Lba & 0xFFu);
  Fis[5] = (CSM_U8)((Lba >> 8) & 0xFFu);
  Fis[6] = (CSM_U8)((Lba >> 16) & 0xFFu);
  Fis[7] = 0x40u; /* LBA mode */
  Fis[8] = (CSM_U8)((Lba >> 24) & 0xFFu);
  Fis[9] = (CSM_U8)((Lba >> 32) & 0xFFu);
  Fis[10] = (CSM_U8)((Lba >> 40) & 0xFFu);
  if (IsNcq) {
    Fis[3]  = (CSM_U8)(Sectors & 0xFFu);
    Fis[11] = (CSM_U8)((Sectors >> 8) & 0xFFu);
    Fis[12] = (CSM_U8)(Slot << 3);
  } else {
    Fis[12] = (CSM_U8)(Sectors & 0xFFu);
    Fis[13] = (CSM_U8)((Sectors >> 8) & 0xFFu);
  }
  CsmPhysWrite(M, CtbaGpa, 64u, Fis);

  for (CSM_U16 i = 0; i < Prdtl; i++) {
    CSM_U8 Ent[16];
    memset(Ent, 0, sizeof(Ent));
    CsmWriteLe32(Ent + 0, (CSM_U32)(Prdt[i].Dba & 0xFFFFFFFFULL));
    CsmWriteLe32(Ent + 4, (CSM_U32)(Prdt[i].Dba >> 32));
    CsmWriteLe32(Ent + 12, ((Prdt[i].Len - 1u) & 0x003FFFFFu) | (Prdt[i].Interrupt ? 0x80000000u : 0u));
    CsmPhysWrite(M, CtbaGpa + 0x80ULL + (CSM_U64)i * 16ULL, 16u, Ent);
  }
}

static CSM_U32 PciReadCfg32(CSM_MACHINE *M, CSM_U8 Dev, CSM_U8 Fn, CSM_U8 Reg) {
  CSM_U32 Addr = 0x80000000u | ((CSM_U32)Dev << 11) | ((CSM_U32)Fn << 8) | (Reg & 0xFCu);
  CsmIoWrite(M, 0x0CF8u, 4u, Addr);
  return CsmIoRead(M, 0x0CFCu, 4u);
}

static void PciWriteCfg32(CSM_MACHINE *M, CSM_U8 Dev, CSM_U8 Fn, CSM_U8 Reg, CSM_U32 Val) {
  CSM_U32 Addr = 0x80000000u | ((CSM_U32)Dev << 11) | ((CSM_U32)Fn << 8) | (Reg & 0xFCu);
  CsmIoWrite(M, 0x0CF8u, 4u, Addr);
  CsmIoWrite(M, 0x0CFCu, 4u, Val);
}

static int VerifyAhciAndBenchmark(TEST_HOST_CTX *H, CSM_U8 *Vram, CSM_U8 *Scratch, FILE *JsonOut) {
  const CSM_U64 RamBytes = 4096ULL * 1024ULL * 1024ULL; /* 4 GiB: Low=3 GiB, High=1 GiB */
  void *RawRam = NULL;
  CSM_U64 RawBytes = 0;
  CSM_U8 *Ram = AllocAlignedRam(RamBytes, &RawRam, &RawBytes);
  if (!Ram) return 0;

  CSM_MACHINE *M = (CSM_MACHINE *)calloc(1, sizeof(CSM_MACHINE));
  if (!M || !InitMachine(M, H, Ram, RamBytes, Vram, Scratch, 1u)) {
    free(M);
    munmap(RawRam, (size_t)RawBytes);
    return 0;
  }

  int Ok = 1;

  /* 1. Verify --ahci-only topology */
  CSM_U32 AhciId = PciReadCfg32(M, 0x1Fu, 2u, 0x00u);
  CSM_U32 IdeTim = PciReadCfg32(M, 0x01u, 1u, 0x40u);
  CSM_U32 IdePriStatus = CsmIdeIoRead(M, 0x1F7u, 1u);
  CSM_U32 IdeSecStatus = CsmIdeIoRead(M, 0x177u, 1u);
  CSM_U32 AhciCap = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x00u);
  CSM_U32 AhciPi  = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x0Cu);
  CSM_U32 P0Sig   = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x124u);
  int TopologyOk = (AhciId == 0x29228086u) &&
                   ((AhciCap & 0x80000000u) != 0u) && /* S64A=1 */
                   ((AhciCap & 0x1Fu) == 0u) &&       /* NP=0 (1 port) */
                   (AhciPi == 0x01u) &&               /* Port 0 only */
                   (P0Sig == 0x00000101u) &&          /* SATA HDD on Port 0 */
                   ((IdeTim & 0x00008000u) == 0u) &&  /* Primary IDE decode disabled */
                   (IdePriStatus == 0xFFu) &&         /* Primary IDE floating (no duplicate HDD!) */
                   (IdeSecStatus == 0x50u);           /* Secondary ATAPI CD-ROM preserved! */
  if (!TopologyOk) {
    fprintf(stderr, "FAIL: --ahci-only topology check failed (id=0x%x cap=0x%x pi=0x%x sig=0x%x idetim=0x%x pri=0x%x sec=0x%x)\n",
            AhciId, AhciCap, AhciPi, P0Sig, IdeTim, IdePriStatus, IdeSecStatus);
    Ok = 0;
  }

  /* Verify dynamic PCI BAR5 relocation inside 32-bit PCI hole */
  CSM_U64 RelocAbar = 0xFEBE0000ULL;
  PciWriteCfg32(M, 0x1Fu, 2u, 0x24u, (CSM_U32)RelocAbar);
  int Bar5RelocOk = (AhciMmioRd(M, RelocAbar, 0x00u) == AhciCap) &&
                    (AhciMmioRd(M, RelocAbar, 0x0Cu) == 0x01u);
  PciWriteCfg32(M, 0x1Fu, 2u, 0x24u, (CSM_U32)CSM_GPA_AHCI_ABAR);
  if (!Bar5RelocOk) Ok = 0;

  /* 2. Place CLB, FB, and CTBA in HIGH RAM (>4 GiB, non-zero CLBU/FBU/CTBAU!) */
  CSM_U64 ClbGpa  = 0x101000000ULL; /* > 4 GiB */
  CSM_U64 FbGpa   = 0x101001000ULL; /* > 4 GiB */
  CSM_U64 CtbaGpa = 0x101002000ULL; /* > 4 GiB */
  SetupAhciPort(M, CSM_GPA_AHCI_ABAR, 0u, ClbGpa, FbGpa);

  /* 3. 256 KiB 64-entry Multi-PRDT Scatter/Gather DMA WRITE_DMA_EXT + READ_DMA_EXT
   *    spanning 32 Low RAM (<3 GiB) + 32 High RAM (>4 GiB, DBAU=1) non-contiguous 4 KiB pages,
   *    at non-64 KiB-aligned LBA 63 (offset 32256)! */
  const CSM_U32 XferBytes = 256u * 1024u;
  const CSM_U16 NumEnts   = 64u;
  CSM_U8 *SrcPayload = (CSM_U8 *)malloc(XferBytes);
  CSM_U8 *DstPayload = (CSM_U8 *)calloc(1, XferBytes);
  FillPattern(SrcPayload, XferBytes, 0xCAFEBABE12345678ULL);
  char ExpSha[65], DiskSha[65], GotSha[65];
  Sha256Hex(SrcPayload, XferBytes, ExpSha);

  PRDT_DESC WrPrdt[64], RdPrdt[64];
  for (CSM_U16 i = 0; i < NumEnts; i++) {
    CSM_U64 WrGpa = (i < 32u)
                    ? (0x04000000ULL + (CSM_U64)i * 0x2000ULL)          /* Low RAM (< 3 GiB), strided */
                    : (0x108000000ULL + (CSM_U64)(i - 32u) * 0x2000ULL); /* High RAM (> 4 GiB, DBAU=1), strided */
    CSM_U64 RdGpa = (i < 32u)
                    ? (0x06000000ULL + (CSM_U64)i * 0x2000ULL)          /* Different Low RAM pages */
                    : (0x10C000000ULL + (CSM_U64)(i - 32u) * 0x2000ULL); /* Different High RAM pages (DBAU=1) */
    WrPrdt[i].Dba = WrGpa; WrPrdt[i].Len = 4096u; WrPrdt[i].Interrupt = (i == NumEnts - 1u);
    RdPrdt[i].Dba = RdGpa; RdPrdt[i].Len = 4096u; RdPrdt[i].Interrupt = (i == NumEnts - 1u);
    memcpy(CsmGpaToHva(M, WrGpa, 4096ULL), SrcPayload + (size_t)i * 4096u, 4096u);
  }

  CSM_U64 TestLba = 63ULL; /* Non-64 KiB-aligned start offset = 32256 */
  H->WriteCalls = 0;
  BuildAhciAtaCmd(M, ClbGpa, 0u, CtbaGpa, 0x35u, TestLba, XferBytes / 512u, 1, 0, WrPrdt, NumEnts);
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x138u, 1u); /* PxCI slot 0 */

  CSM_U32 WrCi    = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x138u);
  CSM_U32 WrTfd   = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x120u);
  CSM_U32 WrIs    = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x110u);
  CSM_U32 WrPrdbc = CsmPhysRead32(M, ClbGpa + 4ULL);
  CSM_U8  D2hType = CsmPhysRead8(M, FbGpa + 0x40ULL);
  CSM_U64 WrDiskCalls = H->WriteCalls;
  Sha256Hex(H->Hdd + TestLba * 512ULL, XferBytes, DiskSha);
  /* Clear PxIS + HBA.IS (W1C) */
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x110u, WrIs);
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x08u, 1u);

  H->ReadCalls = 0;
  BuildAhciAtaCmd(M, ClbGpa, 1u, CtbaGpa, 0x25u, TestLba, XferBytes / 512u, 0, 0, RdPrdt, NumEnts);
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x138u, 1u << 1); /* PxCI slot 1 */

  CSM_U32 RdCi    = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x138u);
  CSM_U32 RdTfd   = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x120u);
  CSM_U32 RdIs    = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x110u);
  CSM_U32 RdPrdbc = CsmPhysRead32(M, ClbGpa + 32ULL + 4ULL);
  CSM_U64 RdDiskCalls = H->ReadCalls;
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x110u, RdIs);
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x08u, 1u);

  for (CSM_U16 i = 0; i < NumEnts; i++) {
    memcpy(DstPayload + (size_t)i * 4096u, CsmGpaToHva(M, RdPrdt[i].Dba, 4096ULL), 4096u);
  }
  Sha256Hex(DstPayload, XferBytes, GotSha);

  int Dma256kOk = (WrCi == 0u && WrTfd == 0x50u && (WrIs & 0x21u) == 0x21u && (WrIs & 0x50000000u) == 0u &&
                   WrPrdbc == XferBytes && D2hType == 0x34u && WrDiskCalls == 1ULL &&
                   RdCi == 0u && RdTfd == 0x50u && (RdIs & 0x21u) == 0x21u && (RdIs & 0x50000000u) == 0u &&
                   RdPrdbc == XferBytes && RdDiskCalls == 1ULL &&
                   strcmp(ExpSha, DiskSha) == 0 && strcmp(ExpSha, GotSha) == 0);
  if (!Dma256kOk) {
    fprintf(stderr, "FAIL: 256KiB 64-bit multi-PRDT DMA failed\n");
    Ok = 0;
  }

  /* 4. 512 KiB coalesced burst + NCQ FPDMA QUEUED (0x61/0x60) in High RAM (DBAU=1) */
  const CSM_U32 Burst512k = 512u * 1024u;
  PRDT_DESC Prdt512[128];
  CSM_U8 *Buf512 = (CSM_U8 *)malloc(Burst512k);
  FillPattern(Buf512, Burst512k, 0x51205120ULL);
  char Sha512Exp[65], Sha512Got[65];
  Sha256Hex(Buf512, Burst512k, Sha512Exp);
  for (CSM_U16 i = 0; i < 128u; i++) {
    Prdt512[i].Dba = 0x110000000ULL + (CSM_U64)i * 4096ULL;
    Prdt512[i].Len = 4096u;
    Prdt512[i].Interrupt = (i == 127u);
    memcpy(CsmGpaToHva(M, Prdt512[i].Dba, 4096ULL), Buf512 + (size_t)i * 4096u, 4096u);
  }
  H->WriteCalls = 0;
  BuildAhciAtaCmd(M, ClbGpa, 2u, CtbaGpa, 0x61u, 1024ULL, Burst512k / 512u, 1, 1, Prdt512, 128u);
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x134u, 1u << 2); /* PxSACT */
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x138u, 1u << 2); /* PxCI */
  CSM_U32 NcqWrSact = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x134u);
  CSM_U32 NcqWrIs   = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x110u);
  CSM_U8  SdbType   = CsmPhysRead8(M, FbGpa + 0x58ULL);
  CSM_U64 Burst512WrCalls = H->WriteCalls;
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x110u, NcqWrIs);
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x08u, 1u);

  /* Read back via NCQ READ FPDMA QUEUED (0x60) into separate High RAM buffer */
  for (CSM_U16 i = 0; i < 128u; i++) {
    Prdt512[i].Dba = 0x111000000ULL + (CSM_U64)i * 4096ULL;
  }
  H->ReadCalls = 0;
  BuildAhciAtaCmd(M, ClbGpa, 3u, CtbaGpa, 0x60u, 1024ULL, Burst512k / 512u, 0, 1, Prdt512, 128u);
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x134u, 1u << 3);
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x138u, 1u << 3);
  CSM_U32 NcqRdSact = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x134u);
  CSM_U32 NcqRdIs   = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x110u);
  CSM_U64 Burst512RdCalls = H->ReadCalls;
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x110u, NcqRdIs);
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x08u, 1u);
  Sha256Hex(CsmGpaToHva(M, 0x111000000ULL, Burst512k), Burst512k, Sha512Got);
  int Ncq512kOk = (NcqWrSact == 0u && NcqRdSact == 0u && (NcqWrIs & 0x08u) != 0u &&
                   (NcqRdIs & 0x08u) != 0u && SdbType == 0xA1u &&
                   Burst512WrCalls == 1ULL && Burst512RdCalls == 1ULL &&
                   strcmp(Sha512Exp, Sha512Got) == 0);
  if (!Ncq512kOk) Ok = 0;
  free(Buf512);

  /* 5. Negative Controls: OOB LBA, MMIO-hole GPA, boundary-straddler, OOB >4 GiB GPA, bad CTBA */
  CSM_U32 RejBefore = M->Ahci.DmaRejectCount;

  /* 5a. OOB LBA read past 64 MiB disk */
  PRDT_DESC ValidPrdt = { 0x102000000ULL, 4096u, 1 };
  CSM_U64 OobLba = (TEST_DISK_BYTES / 512ULL) + 16ULL;
  BuildAhciAtaCmd(M, ClbGpa, 4u, CtbaGpa, 0x25u, OobLba, 8u, 0, 0, &ValidPrdt, 1u);
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x138u, 1u << 4);
  CSM_U32 OobTfd   = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x120u);
  CSM_U32 OobIs    = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x110u);
  CSM_U32 OobPrdbc = CsmPhysRead32(M, ClbGpa + 4ULL * 32ULL + 4ULL);
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x110u, OobIs);
  AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x08u, 1u);
  int NegOobLbaOk = ((OobTfd & 0xFFu) == 0x51u && ((OobTfd >> 8) & 0xFFu) == 0x10u &&
                     (OobIs & (1u << 30)) != 0u && OobPrdbc == 0u);
  if (!NegOobLbaOk) Ok = 0;

  /* 5b. PCI MMIO-hole GPA DMA rejection (0xC0000000, 0xFEBF0000, and 0xBFFFF800 straddler) */
  CSM_U64 BadDbas[4] = {
    0xC0000000ULL,  /* PCI MMIO hole base */
    0xFEBF0000ULL,  /* AHCI ABAR itself (must never recurse!) */
    0xBFFFF800ULL,  /* Straddles LowRamSize -> PCI hole */
    0x140000000ULL  /* OOB High RAM (> 4 GiB) */
  };
  int NegMmioDmaOk = 1;
  for (int k = 0; k < 4; k++) {
    PRDT_DESC BadPrdt = { BadDbas[k], 4096u, 1 };
    CSM_U32 Slot = (CSM_U32)(5 + k);
    H->ReadCalls = 0;
    BuildAhciAtaCmd(M, ClbGpa, Slot, CtbaGpa, 0x25u, 0ULL, 8u, 0, 0, &BadPrdt, 1u);
    AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x138u, 1u << Slot);
    CSM_U32 Tfd   = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x120u);
    CSM_U32 Is    = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x110u);
    CSM_U32 Prdbc = CsmPhysRead32(M, ClbGpa + (CSM_U64)Slot * 32ULL + 4ULL);
    AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x110u, Is);
    AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x08u, 1u);
    if ((Tfd & 0xFFu) != 0x51u || (Is & ((1u << 28) | (1u << 30))) != ((1u << 28) | (1u << 30)) ||
        Prdbc != 0u || H->ReadCalls != 0ULL) {
      NegMmioDmaOk = 0;
    }
  }
  /* 5c. Invalid CTBA pointing into PCI MMIO hole */
  {
    CSM_U8 BadHdr[32];
    memset(BadHdr, 0, sizeof(BadHdr));
    CsmWriteLe32(BadHdr + 0, 5u | (1u << 16));
    CsmWriteLe32(BadHdr + 8, 0xC0001000u);
    CsmPhysWrite(M, ClbGpa + 9ULL * 32ULL, 32u, BadHdr);
    AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x138u, 1u << 9);
    CSM_U32 Is = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x110u);
    AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x110u, Is);
    AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x08u, 1u);
    if ((Is & ((1u << 28) | (1u << 30))) != ((1u << 28) | (1u << 30))) NegMmioDmaOk = 0;
  }
  CSM_U32 DmaRejectCount = M->Ahci.DmaRejectCount;
  if ((DmaRejectCount - RejBefore) < 5u) NegMmioDmaOk = 0;
  if (!NegMmioDmaOk) Ok = 0;

  /* 6. Throughput benchmark: AHCI 256 KiB multi-PRDT DMA (64 MiB total) vs 512-byte PIO IDE (16 MiB total) */
  const CSM_U32 AhciIters = 256u; /* 256 * 256 KiB = 64 MiB */
  H->ReadCalls = 0;
  CSM_U64 T0 = NowMonoNs();
  for (CSM_U32 it = 0; it < AhciIters; it++) {
    CSM_U64 Lba = (CSM_U64)(it % 128u) * 512ULL;
    BuildAhciAtaCmd(M, ClbGpa, 0u, CtbaGpa, 0x25u, Lba, XferBytes / 512u, 0, 0, RdPrdt, NumEnts);
    AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x138u, 1u);
    CSM_U32 Is = AhciMmioRd(M, CSM_GPA_AHCI_ABAR, 0x110u);
    AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x110u, Is);
    AhciMmioWr(M, CSM_GPA_AHCI_ABAR, 0x08u, 1u);
  }
  CSM_U64 T1 = NowMonoNs();
  double AhciSec = (double)(T1 - T0) / 1e9;
  double AhciMbs = ((double)AhciIters * (double)XferBytes / (1024.0 * 1024.0)) / (AhciSec > 1e-9 ? AhciSec : 1e-9);
  CSM_U64 AhciBenchBackendCalls = H->ReadCalls;

  CsmMachineDestroy(M);

  /* Re-initialize with AhciOnly=0 to benchmark 512-byte PIO IDE (16 MiB = 32768 x 512B READ SECTORS) */
  if (!InitMachine(M, H, Ram, RamBytes, Vram, Scratch, 0u)) {
    free(SrcPayload); free(DstPayload); free(M); munmap(RawRam, (size_t)RawBytes);
    return 0;
  }
  const CSM_U32 PioSectors = 32768u; /* 16 MiB via 512-byte single-sector PIO reads */
  H->ReadCalls = 0;
  CSM_U64 P0 = NowMonoNs();
  CSM_U32 PioXor = 0u;
  for (CSM_U32 s = 0; s < PioSectors; s++) {
    CSM_U32 Lba = s & 0xFFFFu;
    CsmIdeIoWrite(M, 0x1F6u, 1u, 0xE0u | ((Lba >> 24) & 0x0Fu));
    CsmIdeIoWrite(M, 0x1F2u, 1u, 1u); /* 1 sector = 512 bytes */
    CsmIdeIoWrite(M, 0x1F3u, 1u, Lba & 0xFFu);
    CsmIdeIoWrite(M, 0x1F4u, 1u, (Lba >> 8) & 0xFFu);
    CsmIdeIoWrite(M, 0x1F5u, 1u, (Lba >> 16) & 0xFFu);
    CsmIdeIoWrite(M, 0x1F7u, 1u, 0x20u); /* READ SECTORS (512B PIO) */
    for (CSM_U32 w = 0; w < 256u; w++) {
      PioXor ^= CsmIdeIoRead(M, 0x1F0u, 2u);
    }
    (void)CsmIdeIoRead(M, 0x1F7u, 1u); /* Ack status/IRQ */
  }
  CSM_U64 P1 = NowMonoNs();
  (void)PioXor;
  double PioSec = (double)(P1 - P0) / 1e9;
  double PioMbs = ((double)PioSectors * 512.0 / (1024.0 * 1024.0)) / (PioSec > 1e-9 ? PioSec : 1e-9);
  CSM_U64 PioBenchBackendCalls = H->ReadCalls;
  double Speedup = (PioMbs > 1e-6) ? (AhciMbs / PioMbs) : 0.0;
  if (AhciMbs <= PioMbs) Ok = 0;

  fprintf(JsonOut,
          "  \"ahci_fast_io\": {\n"
          "    \"ahci_only_topology_verified\": %s,\n"
          "    \"bar5_relocation_verified\": %s,\n"
          "    \"dma_256k_64bit_multi_prdt\": {\n"
          "      \"passed\": %s,\n"
          "      \"prdt_entries\": %u,\n"
          "      \"low_ram_entries\": 32,\n"
          "      \"high_ram_dbau1_entries\": 32,\n"
          "      \"clb_gpa\": \"0x%llx\",\n"
          "      \"fb_gpa\": \"0x%llx\",\n"
          "      \"ctba_gpa\": \"0x%llx\",\n"
          "      \"lba\": %llu,\n"
          "      \"expected_sha256\": \"%s\",\n"
          "      \"disk_sha256\": \"%s\",\n"
          "      \"readback_sha256\": \"%s\",\n"
          "      \"write_backend_calls\": %llu,\n"
          "      \"read_backend_calls\": %llu\n"
          "    },\n"
          "    \"ncq_512k_highmem_burst\": {\n"
          "      \"passed\": %s,\n"
          "      \"expected_sha256\": \"%s\",\n"
          "      \"readback_sha256\": \"%s\",\n"
          "      \"write_backend_calls\": %llu,\n"
          "      \"read_backend_calls\": %llu\n"
          "    },\n"
          "    \"negative_controls\": {\n"
          "      \"oob_lba_rejected_idnf_tfes\": %s,\n"
          "      \"mmio_hole_and_oob_dma_rejected_hbds_tfes\": %s,\n"
          "      \"dma_reject_count\": %u\n"
          "    },\n"
          "    \"throughput_comparison\": {\n"
          "      \"ahci_256k_multi_prdt_mbs\": %.2f,\n"
          "      \"ahci_64m_backend_calls\": %llu,\n"
          "      \"ide_512b_pio_mbs\": %.2f,\n"
          "      \"ide_16m_backend_calls\": %llu,\n"
          "      \"speedup_x\": %.2f\n"
          "    },\n"
          "    \"passed\": %s\n"
          "  }\n",
          TopologyOk ? "true" : "false",
          Bar5RelocOk ? "true" : "false",
          Dma256kOk ? "true" : "false",
          (unsigned)NumEnts,
          (unsigned long long)ClbGpa,
          (unsigned long long)FbGpa,
          (unsigned long long)CtbaGpa,
          (unsigned long long)TestLba,
          ExpSha, DiskSha, GotSha,
          (unsigned long long)WrDiskCalls,
          (unsigned long long)RdDiskCalls,
          Ncq512kOk ? "true" : "false",
          Sha512Exp, Sha512Got,
          (unsigned long long)Burst512WrCalls,
          (unsigned long long)Burst512RdCalls,
          NegOobLbaOk ? "true" : "false",
          NegMmioDmaOk ? "true" : "false",
          DmaRejectCount,
          AhciMbs, (unsigned long long)AhciBenchBackendCalls,
          PioMbs, (unsigned long long)PioBenchBackendCalls,
          Speedup,
          Ok ? "true" : "false");

  CsmMachineDestroy(M);
  free(SrcPayload);
  free(DstPayload);
  free(M);
  munmap(RawRam, (size_t)RawBytes);
  return Ok;
}

int main(int argc, char **argv) {
  const char *OutDir = (argc > 1) ? argv[1] : ".";
  char Dsdt4g[512], Dsdt8g[512], Dsdt16g[512], JsonPath[512];
  snprintf(Dsdt4g, sizeof(Dsdt4g), "%s/guest_dsdt_4g.aml", OutDir);
  snprintf(Dsdt8g, sizeof(Dsdt8g), "%s/guest_dsdt_8g.aml", OutDir);
  snprintf(Dsdt16g, sizeof(Dsdt16g), "%s/guest_dsdt_16g.aml", OutDir);
  snprintf(JsonPath, sizeof(JsonPath), "%s/harness_results.json", OutDir);

  TEST_HOST_CTX H;
  memset(&H, 0, sizeof(H));
  H.Hdd       = (CSM_U8 *)calloc(1, (size_t)TEST_DISK_BYTES);
  H.HddSize   = TEST_DISK_BYTES;
  H.Cdrom     = (CSM_U8 *)calloc(1, (size_t)TEST_CDROM_BYTES);
  H.CdromSize = TEST_CDROM_BYTES;
  CSM_U8 *Vram    = (CSM_U8 *)calloc(1, (size_t)CSM_GPA_LFB_SIZE);
  CSM_U8 *Scratch = (CSM_U8 *)calloc(1, (size_t)TEST_SCRATCH_SIZE);

  FILE *Json = fopen(JsonPath, "wb");
  if (!H.Hdd || !H.Cdrom || !Vram || !Scratch || !Json) {
    fprintf(stderr, "FAIL: harness allocation/open error\n");
    return 2;
  }

  fprintf(Json, "{\n  \"highmem\": {\n");
  int Ok4 = VerifyHighMemConfig(4096ULL, Dsdt4g, &H, Vram, Scratch, Json);
  fprintf(Json, ",\n");
  int Ok8 = VerifyHighMemConfig(8192ULL, Dsdt8g, &H, Vram, Scratch, Json);
  fprintf(Json, ",\n");
  int Ok16 = VerifyHighMemConfig(16384ULL, Dsdt16g, &H, Vram, Scratch, Json);
  fprintf(Json, "\n  },\n");
  int OkAhci = VerifyAhciAndBenchmark(&H, Vram, Scratch, Json);
  fprintf(Json, "}\n");
  fclose(Json);

  free(H.Hdd);
  free(H.Cdrom);
  free(Vram);
  free(Scratch);

  return (Ok4 && Ok8 && Ok16 && OkAhci) ? 0 : 1;
}
'''


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run_checked(cmd: List[str], *, cwd: Path | None = None, input_text: str | None = None) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(cmd, cwd=cwd, input=input_text, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        raise RuntimeError(
            f"command failed (rc={proc.returncode}): {' '.join(cmd)}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    return proc


def build_synthetic_system_hive(*, msahci_start: int = 3, storahci_start: int = 3, dirty: bool = False) -> bytes:
    """Build a valid Windows 7 regf 1.5 SYSTEM hive for enable_msahci.py E2E verification."""
    hbin = bytearray(0x1000)
    hbin[0:4] = b"hbin"
    struct.pack_into("<II", hbin, 4, 0, 0x1000)
    cur = 0x20

    def alloc_cell(payload: bytes) -> int:
        nonlocal cur
        cell_len = ((4 + len(payload) + 7) // 8) * 8
        off = cur
        struct.pack_into("<i", hbin, off, -cell_len)
        hbin[off + 4 : off + 4 + len(payload)] = payload
        cur += cell_len
        return off

    def make_vk_dword(name: str, val: int, inline: bool = True) -> int:
        nb = name.encode("latin-1")
        if inline:
            data_len = 0x80000004
            data_field = val
        else:
            data_len = 4
            data_field = alloc_cell(struct.pack("<I", val))
        payload = struct.pack("<2sHIIIHH", b"vk", len(nb), data_len, data_field, 4, 0x0001, 0) + nb
        return alloc_cell(payload)

    def make_nk(name: str, subkeys: list, vks: list, is_root: bool = False) -> int:
        vlist_off = alloc_cell(struct.pack(f"<{len(vks)}I", *vks)) if vks else 0xFFFFFFFF
        if subkeys:
            parts = [struct.pack("<2sH", b"lh", len(subkeys))]
            for cname, coff in subkeys:
                h = 0
                for ch in cname.upper().encode("latin-1"):
                    h = (h * 37 + ch) & 0xFFFFFFFF
                parts.append(struct.pack("<II", coff, h))
            slist_off = alloc_cell(b"".join(parts))
        else:
            slist_off = 0xFFFFFFFF
        nb = name.encode("latin-1")
        flags = 0x002C if is_root else 0x0020
        nk = bytearray(0x4C + len(nb))
        nk[0:2] = b"nk"
        struct.pack_into("<H", nk, 0x02, flags)
        struct.pack_into("<I", nk, 0x10, 0xFFFFFFFF)
        struct.pack_into("<I", nk, 0x14, len(subkeys))
        struct.pack_into("<I", nk, 0x1C, slist_off)
        struct.pack_into("<I", nk, 0x20, 0xFFFFFFFF)
        struct.pack_into("<I", nk, 0x24, len(vks))
        struct.pack_into("<I", nk, 0x28, vlist_off)
        struct.pack_into("<I", nk, 0x2C, 0xFFFFFFFF)
        struct.pack_into("<I", nk, 0x30, 0xFFFFFFFF)
        struct.pack_into("<H", nk, 0x48, len(nb))
        nk[0x4C:] = nb
        my_off = alloc_cell(bytes(nk))
        for _cname, coff in subkeys:
            struct.pack_into("<I", hbin, coff + 4 + 0x10, my_off)
        return my_off

    vk_cur = make_vk_dword("Current", 1, inline=True)
    vk_def = make_vk_dword("Default", 1, inline=True)
    select_off = make_nk("Select", [], [vk_cur, vk_def])

    vk_ms_start = make_vk_dword("Start", msahci_start, inline=True)
    vk_ms_type = make_vk_dword("Type", 1, inline=True)
    msahci_off = make_nk("msahci", [], [vk_ms_start, vk_ms_type])

    vk_so_0 = make_vk_dword("0", 3, inline=False)
    so_off = make_nk("StartOverride", [], [vk_so_0])
    vk_st_start = make_vk_dword("Start", storahci_start, inline=True)
    storahci_off = make_nk("storahci", [("StartOverride", so_off)], [vk_st_start])

    services_off = make_nk("Services", [("msahci", msahci_off), ("storahci", storahci_off)], [])
    cs1_off = make_nk("ControlSet001", [("Services", services_off)], [])
    root_off = make_nk("SYSTEM", [("ControlSet001", cs1_off), ("Select", select_off)], [], is_root=True)
    struct.pack_into("<i", hbin, cur, 0x1000 - cur)

    hdr = bytearray(0x1000)
    hdr[0:4] = b"regf"
    struct.pack_into("<II", hdr, 0x04, 7, 6 if dirty else 7)
    struct.pack_into("<IIII", hdr, 0x14, 1, 5, 0, 1)
    struct.pack_into("<II", hdr, 0x24, root_off, 0x1000)
    xor_val = 0
    for w in struct.unpack_from("<127I", hdr, 0):
        xor_val ^= w
    if xor_val == 0xFFFFFFFF:
        xor_val = 0xFFFFFFFE
    elif xor_val == 0:
        xor_val = 1
    struct.pack_into("<I", hdr, 0x1FC, xor_val)
    return bytes(hdr) + bytes(hbin)


def verify_dsdt_with_iasl(dsdt_path: Path, expected_pci64_base: int, expected_pci64_len: int) -> Dict[str, Any]:
    raw = dsdt_path.read_bytes()
    needle = struct.pack(
        "<BHBBBQQQQQ",
        0x8A,
        0x2B,
        0x00,
        0x0C,
        0x01,
        0,
        expected_pci64_base,
        expected_pci64_base + expected_pci64_len - 1,
        0,
        expected_pci64_len,
    )
    has_qword = needle in raw
    iasl = shutil.which("iasl")
    iasl_ok = False
    if iasl:
        run_checked([iasl, "-d", str(dsdt_path)])
        iasl_ok = dsdt_path.with_suffix(".dsl").is_file()
    return {
        "dsdt_bytes": len(raw),
        "checksum_zero": (sum(raw) & 0xFF) == 0,
        "pci64_window_base": f"0x{expected_pci64_base:x}",
        "pci64_window_len": f"0x{expected_pci64_len:x}",
        "qword_descriptor_exact": has_qword,
        "iasl_disassembled": iasl_ok,
        "passed": has_qword and ((sum(raw) & 0xFF) == 0) and (iasl_ok if iasl else True),
    }


def verify_enable_msahci(work_dir: Path) -> Dict[str, Any]:
    reg_dir = work_dir / "reg_e2e"
    if reg_dir.exists():
        shutil.rmtree(reg_dir)
    reg_dir.mkdir(mode=0o700, parents=True)

    tool = GLASS7_ROOT / "tools/stage/enable_msahci.py"
    use_hivex = shutil.which("hivexsh") is not None
    hivex_flag = ["--verify-hivex"] if use_hivex else []

    src = reg_dir / "SYSTEM"
    src.write_bytes(build_synthetic_system_hive(msahci_start=3, storahci_start=3))
    out_copy = reg_dir / "SYSTEM.msahci"
    r_copy = json.loads(
        run_checked([sys.executable, str(tool), "--hive", str(src), "--output", str(out_copy), *hivex_flag]).stdout
    )

    # In-place + backup + rollback verification
    ip = reg_dir / "SYSTEM.inplace"
    ip.write_bytes(src.read_bytes())
    bak = reg_dir / "SYSTEM.inplace.bak"
    r_ip = json.loads(
        run_checked(
            [sys.executable, str(tool), "--hive", str(ip), "--in-place", "--backup", str(bak), *hivex_flag]
        ).stdout
    )
    r_rb = json.loads(
        run_checked([sys.executable, str(tool), "--rollback", "--hive", str(ip), "--backup", str(bak)]).stdout
    )
    rollback_exact = ip.read_bytes() == src.read_bytes()

    # storahci + cell-backed StartOverride\0
    out_st = reg_dir / "SYSTEM.storahci"
    r_st = json.loads(
        run_checked(
            [
                sys.executable,
                str(tool),
                "--hive",
                str(src),
                "--output",
                str(out_st),
                "--driver",
                "storahci",
                *hivex_flag,
            ]
        ).stdout
    )

    # Negative control: dirty hive (Sequence1 != Sequence2) must fail closed
    dirty = reg_dir / "SYSTEM.dirty"
    dirty.write_bytes(build_synthetic_system_hive(dirty=True))
    p_dirty = subprocess.run(
        [sys.executable, str(tool), "--hive", str(dirty), "--output", str(reg_dir / "SYSTEM.dirty.out")],
        capture_output=True,
        text=True,
        check=False,
    )
    dirty_rejected = p_dirty.returncode == 1 and not (reg_dir / "SYSTEM.dirty.out").exists()

    passed = (
        r_copy["checks"]["readback_verified"]
        and r_copy["checks"]["source_preserved"]
        and (r_copy["checks"]["hivex_verified"] if use_hivex else True)
        and r_ip["changes"]["ControlSet001"]["previous_start"] == 3
        and r_ip["changes"]["ControlSet001"]["target_start"] == 0
        and r_rb["rollback_verified"]
        and rollback_exact
        and r_st["changes"]["ControlSet001"]["target_start_override_0"] == 0
        and dirty_rejected
    )
    return {
        "copy_mode_verified": r_copy["checks"]["readback_verified"],
        "hivex_cross_verified": r_copy["checks"]["hivex_verified"],
        "in_place_backup_verified": r_ip["checks"]["backup_verified"],
        "rollback_bit_exact": rollback_exact,
        "storahci_start_override_verified": r_st["changes"]["ControlSet001"]["target_start_override_0"] == 0,
        "dirty_hive_rejected": dirty_rejected,
        "passed": passed,
    }


def main() -> int:
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--source", type=Path,
        default=Path(os.environ["MU_EXPORT"]) if os.environ.get("MU_EXPORT") else None,
        help="Exported Mu PC profile (or set MU_EXPORT)",
    )
    parser.add_argument(
        "--work-dir", "--out-dir", "--scratch", dest="work_dir", type=Path,
        default=Path(os.environ["G7_SCRATCH_DIR"]) if os.environ.get("G7_SCRATCH_DIR") else None,
        help="Private scratch output directory (defaults to a fresh temp directory)",
    )
    parser.add_argument(
        "--mu-repo", type=Path,
        default=Path(os.environ.get("MU_REPO", str(DEFAULT_MU_REPO))),
        help="Read-only Mu repo for UEFI syntax check",
    )
    args = parser.parse_args()
    if args.source is None:
        parser.error("--source (or MU_EXPORT env var) is required")

    work = (args.work_dir.resolve() if args.work_dir is not None
            else Path(tempfile.mkdtemp(prefix="glass7-highmem-ahci-")))
    work.mkdir(mode=0o700, parents=True, exist_ok=True)
    source = args.source.resolve()

    highmem_patch = HERE / "highmem-4g.patch"
    ahci_patch = HERE / "ahci-fast-io.patch"
    prepare_py = HERE / "prepare.py"

    # 1. Compose fresh prepare.py overlay and copy into work/overlay
    composed = work / "composed"
    overlay = work / "overlay"
    for d in (composed, overlay, work / "overlay_rev", work / "composed_wddm", work / "host_src"):
        if d.exists():
            shutil.rmtree(d)

    run_checked(
        [
            sys.executable,
            str(prepare_py),
            "--source",
            str(source),
            "--out",
            str(composed),
            "--smp-jit",
            "--cpus",
            "16",
            "--persistent",
        ]
    )
    shutil.copytree(composed / "overlay", overlay)
    shutil.copytree(composed / "overlay", work / "overlay_rev")

    # Apply highmem-4g.patch + ahci-fast-io.patch into work/overlay
    run_checked(["git", "apply", str(highmem_patch)], cwd=overlay)
    run_checked(["git", "apply", str(ahci_patch)], cwd=overlay)

    # Verify reverse application order (ahci -> highmem)
    run_checked(["git", "apply", str(ahci_patch)], cwd=work / "overlay_rev")
    run_checked(["git", "apply", str(highmem_patch)], cwd=work / "overlay_rev")

    # Verify compatibility with --wddm-irq profile
    run_checked(
        [
            sys.executable,
            str(prepare_py),
            "--source",
            str(source),
            "--out",
            str(work / "composed_wddm"),
            "--smp-jit",
            "--cpus",
            "16",
            "--persistent",
            "--wddm-irq",
        ]
    )
    run_checked(["git", "apply", str(highmem_patch)], cwd=work / "composed_wddm/overlay")
    run_checked(["git", "apply", str(ahci_patch)], cwd=work / "composed_wddm/overlay")

    # 2. Assemble full AuroraCsm host build directory from MU_EXPORT + patched overlay
    csm_src = source / "Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm"
    host_src = work / "host_src"
    shutil.copytree(csm_src, host_src)
    shutil.copytree(overlay, host_src, dirs_exist_ok=True)
    harness_c = host_src / "e2e_highmem_ahci.c"
    harness_c.write_text(HARNESS_C)

    # Bare-metal AArch64 UEFI syntax verification (checks #if !defined(AURORA_CSM_HOST) EL1 HWMMU + UefiHost)
    baremetal_syntax_ok = False
    mu_mde = args.mu_repo.resolve() / "MU_BASECORE/MdePkg/Include"
    if mu_mde.is_dir():
        mu = args.mu_repo.resolve()
        inc = [
            "-I.",
            f"-I{mu}/MU_BASECORE/MdePkg/Include",
            f"-I{mu}/MU_BASECORE/MdePkg/Include/AArch64",
            f"-I{mu}/MU_BASECORE/MdeModulePkg/Include",
            f"-I{mu}/MU_BASECORE/ArmPkg/Include",
            f"-I{mu}/Silicon/Apple/AppleSiliconPkg/Include",
            f"-I{mu}/Silicon/Apple/AppleSiliconPkg/Application",
            f"-I{mu}/Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm",
        ]
        run_checked(
            [
                "clang",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fshort-wchar",
                "-target",
                "aarch64-none-elf",
                *inc,
                "-fsyntax-only",
                "AuroraCsmHwMmu.c",
                "AuroraCsmCore.c",
                "AuroraCsmMmu.c",
                "AuroraCsmCpu.c",
                "AuroraCsmDevices.c",
                "AuroraCsmStorage.c",
                "AuroraCsmAcpi.c",
                "AuroraCsmBios.c",
            ],
            cwd=host_src,
        )
        run_checked(
            [
                "clang",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Wno-unused-function",
                "-Wno-unused-parameter",
                "-fshort-wchar",
                "-target",
                "aarch64-none-elf",
                *inc,
                "-fsyntax-only",
                "AuroraCsmUefiHost.c",
            ],
            cwd=host_src,
        )
        baremetal_syntax_ok = True

    # Compile and link native host E2E harness under strict -Wall -Wextra -Werror
    units = [
        f"AuroraCsm{u}.c"
        for u in "Core Mmu HwMmu Cpu SseFpu JitA64 Devices NetPxe AudioUsb Storage Acpi Bios Uefi".split()
    ]
    harness_bin = work / "e2e_harness"
    run_checked(
        [
            "clang",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-DAURORA_CSM_HOST",
            "-I.",
            *units,
            str(harness_c),
            "-o",
            str(harness_bin),
        ],
        cwd=host_src,
    )

    # 3. Execute host E2E harness
    run_checked([str(harness_bin), str(work)])
    harness_data = json.loads((work / "harness_results.json").read_text())

    # 4. Disassemble & verify live emitted DSDT 64-bit PCI _CRS windows with iasl -d
    dsdt_4g = verify_dsdt_with_iasl(work / "guest_dsdt_4g.aml", 0x200000000, 0x400000000)
    dsdt_8g = verify_dsdt_with_iasl(work / "guest_dsdt_8g.aml", 0x300000000, 0x400000000)
    dsdt_16g = verify_dsdt_with_iasl(work / "guest_dsdt_16g.aml", 0x500000000, 0x400000000)

    # 5. Verify enable_msahci.py end-to-end
    msahci_res = verify_enable_msahci(work)

    all_passed = (
        harness_data["highmem"]["4096MiB"]["passed"]
        and harness_data["highmem"]["8192MiB"]["passed"]
        and harness_data["highmem"]["16384MiB"]["passed"]
        and harness_data["ahci_fast_io"]["passed"]
        and dsdt_4g["passed"]
        and dsdt_8g["passed"]
        and dsdt_16g["passed"]
        and msahci_res["passed"]
    )

    artifact = {
        "schema": "glass7.highmem_ahci.e2e.v1",
        "patches": {
            "highmem_4g_sha256": sha256_file(highmem_patch),
            "ahci_fast_io_sha256": sha256_file(ahci_patch),
            "apply_highmem_then_ahci": True,
            "apply_ahci_then_highmem": True,
            "apply_with_wddm_irq": True,
            "host_compile_werror": True,
            "baremetal_aarch64_uefi_syntax": baremetal_syntax_ok,
        },
        "highmem": harness_data["highmem"],
        "acpi_dsdt_pci64": {
            "4096MiB": dsdt_4g,
            "8192MiB": dsdt_8g,
            "16384MiB": dsdt_16g,
        },
        "ahci_fast_io": harness_data["ahci_fast_io"],
        "enable_msahci": msahci_res,
        "all_passed": all_passed,
    }

    artifact_path = work / "highmem_ahci_e2e.json"
    artifact_path.write_text(json.dumps(artifact, indent=2, sort_keys=True) + "\n")
    print(json.dumps(artifact, indent=2, sort_keys=True))
    return 0 if all_passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
