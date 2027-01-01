#!/usr/bin/env python3
"""Host ARM64 JIT-vs-interpreter differential E2E verifier & hot-loop benchmark for jit-sse4-opt.patch."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
PATCH_PATH = HERE / "jit-sse4-opt.patch"

HARNESS_C = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#if defined(__APPLE__) && defined(__aarch64__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif

#include "AuroraCsmMachine.h"

#define TEST_FLAGS_OSZAPC (X86_FLAG_OF | X86_FLAG_SF | X86_FLAG_ZF | X86_FLAG_AF | X86_FLAG_PF | X86_FLAG_CF)

// ---------------------------------------------------------------------------
// Minimal Host Callbacks (Single-vCPU Deterministic Harness)
// ---------------------------------------------------------------------------
static CSM_U64 HostGetTicksNs(void *Ctx) {
  (void)Ctx;
  struct timespec Ts;
  clock_gettime(CLOCK_MONOTONIC, &Ts);
  return (CSM_U64)Ts.tv_sec * 1000000000ULL + (CSM_U64)Ts.tv_nsec;
}

static void *HostAllocJit(void *Ctx, CSM_SIZE Bytes) {
  (void)Ctx;
  int Flags = MAP_PRIVATE | MAP_ANON;
#if defined(__APPLE__) && defined(__aarch64__)
  Flags |= MAP_JIT;
#endif
  void *P = mmap(NULL, Bytes, PROT_READ | PROT_WRITE | PROT_EXEC, Flags, -1, 0);
  return (P == MAP_FAILED) ? NULL : P;
}

static void HostFreeJit(void *Ctx, void *Ptr, CSM_SIZE Bytes) {
  (void)Ctx;
  if (Ptr) munmap(Ptr, Bytes);
}

static void HostFlushICache(void *Addr, CSM_SIZE Bytes) {
#if defined(__APPLE__) && defined(__aarch64__)
  sys_icache_invalidate(Addr, Bytes);
#else
  __builtin___clear_cache((char *)Addr, (char *)Addr + Bytes);
#endif
}

static void HostJitWriteProtect(CSM_BOOL WriteEnable) {
#if defined(__APPLE__) && defined(__aarch64__)
  pthread_jit_write_protect_np(WriteEnable ? 0 : 1);
#else
  (void)WriteEnable;
#endif
}

static void HostLog(void *Ctx, const char *Msg) {
  (void)Ctx; (void)Msg;
}

static CSM_U64 HostGetDiskSize(void *Ctx, CSM_U32 Dev) {
  (void)Ctx;
  return (Dev == 1u) ? 512ULL : 0ULL;
}

static CSM_BOOL HostReadDisk(void *Ctx, CSM_U32 Dev, CSM_U64 Offset, CSM_U32 Bytes, void *Buf) {
  (void)Ctx; (void)Dev;
  memset(Buf, 0, (size_t)Bytes);
  if (Offset == 0ULL && Bytes >= 512u) {
    ((CSM_U8 *)Buf)[510] = 0x55u;
    ((CSM_U8 *)Buf)[511] = 0xAAu;
  }
  return CSM_TRUE;
}

// ---------------------------------------------------------------------------
// Guest Memory Layout (8 MiB RAM)
//   0x00100000 : PML4 (4 KiB)
//   0x00101000 : PDPT (4 KiB)
//   0x00102000 : PD   (4 KiB) -> 2 MiB pages covering 0..6 MiB, plus 4 KiB PT at 0x00103000 for 0x00200000..0x003FFFFF!
//   0x00103000 : PT   (4 KiB) -> maps 0x00200000..0x003FEFFF PRESENT+RW, leaves 0x003FF000 UNMAPPED for #PF tests!
//   0x00104000 : GDT  (4 KiB)
//   0x00105000 : IDT  (4 KiB)
//   0x00110000 : Code page (CODE_RIP)
//   0x00200000 : Data scratch (DATA_BASE, 2 MiB - 4 KiB mapped; 0x003FF000 unmapped!)
//   0x00280000 : Stack top (RSP = 0x00280000)
// ---------------------------------------------------------------------------
#define RAM_BYTES   (32u * 1024u * 1024u)
#define PML4_PA     0x00100000ULL
#define PDPT_PA     0x00101000ULL
#define PD_PA       0x00102000ULL
#define PT_PA       0x00103000ULL
#define GDT_PA      0x00104000ULL
#define IDT_PA      0x00105000ULL
#define CODE_RIP         0x00110000ULL
#define EXC_HANDLER_BASE 0x00118000ULL
#define DATA_BASE        0x00200000ULL
#define UNMAPPED_VA 0x003FF000ULL
#define STACK_TOP   0x00280000ULL

typedef struct {
  CSM_MACHINE *M;
  CSM_U8      *Ram;
  CSM_U8      *Vram;
  CSM_U8      *Scratch;
  CSM_BOOL     UseJit;
} ENV;

static void SetupPageTables(CSM_U8 *Ram) {
  memset(Ram + PML4_PA, 0, 0x6000u);
  // PML4[0] -> PDPT
  CsmWriteLe64(Ram + PML4_PA, PDPT_PA | 0x07ULL);
  // PDPT[0] -> PD
  CsmWriteLe64(Ram + PDPT_PA, PD_PA | 0x07ULL);
  // PD[0]: 2 MiB identity page for 0x00000000..0x001FFFFF (Code, tables, low RAM)
  CsmWriteLe64(Ram + PD_PA + 0u * 8u, 0x00000000ULL | 0x87ULL);
  // PD[1]: 4 KiB PT for 0x00200000..0x003FFFFF
  CsmWriteLe64(Ram + PD_PA + 1u * 8u, PT_PA | 0x07ULL);
  // PD[2]: 2 MiB identity page for 0x00400000..0x005FFFFF (Benchmark buffers)
  CsmWriteLe64(Ram + PD_PA + 2u * 8u, 0x00400000ULL | 0x87ULL);
  // PD[3]: 2 MiB identity page for 0x00600000..0x007FFFFF
  CsmWriteLe64(Ram + PD_PA + 3u * 8u, 0x00600000ULL | 0x87ULL);

  for (CSM_U32 i = 0; i < 511u; i++) {
    CSM_U64 Pa = 0x00200000ULL + (CSM_U64)i * 4096ULL;
    CsmWriteLe64(Ram + PT_PA + (CSM_SIZE)i * 8u, Pa | 0x07ULL);
  }
  // Entry 511 (0x003FF000) intentionally left 0 (unmapped) for #PF restartability tests!

  // Minimal GDT: 0x08 = 64-bit code, 0x10 = flat data, 0x18 = 32-bit code
  CsmWriteLe64(Ram + GDT_PA + 0x08u, 0x00AF9A000000FFFFULL);
  CsmWriteLe64(Ram + GDT_PA + 0x10u, 0x00CF92000000FFFFULL);
  CsmWriteLe64(Ram + GDT_PA + 0x18u, 0x00CF9A000000FFFFULL);

  // Real 64-bit IDT gates for vectors 0..31 -> EXC_HANDLER_BASE + vec*16 (each holds HLT 0xF4!)
  for (CSM_U32 vec = 0; vec < 32u; vec++) {
    CSM_U64 Handler = EXC_HANDLER_BASE + (CSM_U64)vec * 16ULL;
    CSM_U8 *Gate = Ram + IDT_PA + (CSM_SIZE)vec * 16u;
    CsmWriteLe16(Gate + 0,  (CSM_U16)(Handler & 0xFFFFULL));
    CsmWriteLe16(Gate + 2,  0x0008u); // 64-bit CS
    Gate[4] = 0u;                     // IST=0
    Gate[5] = 0x8Eu;                  // Present, DPL=0, 64-bit Interrupt Gate
    CsmWriteLe16(Gate + 6,  (CSM_U16)((Handler >> 16) & 0xFFFFULL));
    CsmWriteLe32(Gate + 8,  (CSM_U32)((Handler >> 32) & 0xFFFFFFFFULL));
    CsmWriteLe32(Gate + 12, 0u);
    Ram[Handler] = 0xF4u;             // HLT
  }
}

static void EnvInit(ENV *E, CSM_BOOL UseJit) {
  memset(E, 0, sizeof(*E));
  E->UseJit = UseJit;
  E->Ram = (CSM_U8 *)mmap(NULL, RAM_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  E->Vram = (CSM_U8 *)mmap(NULL, (size_t)CSM_GPA_LFB_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  CSM_SIZE ScratchSz = 16u * 1024u * 1024u;
  E->Scratch = (CSM_U8 *)calloc(1, ScratchSz);
  E->M = (CSM_MACHINE *)calloc(1, sizeof(CSM_MACHINE));

  CSM_HOST_OPS Ops;
  memset(&Ops, 0, sizeof(Ops));
  Ops.GetTicksNs      = HostGetTicksNs;
  Ops.GetDiskSize     = HostGetDiskSize;
  Ops.ReadDisk        = HostReadDisk;
  Ops.Log             = HostLog;
  Ops.AllocJit        = HostAllocJit;
  Ops.FreeJit         = HostFreeJit;
  Ops.FlushICache     = HostFlushICache;
  Ops.JitWriteProtect = HostJitWriteProtect;
  Ops.NumVcpus        = 1u;
  Ops.DisableNic      = 1u;
  Ops.DisablePxe      = 1u;
  Ops.DisableAudio    = 1u;
  Ops.DisableUsb      = 1u;

  if (!CsmMachineInit(E->M, &Ops, E->Ram, RAM_BYTES, E->Vram, E->Scratch, ScratchSz,
                      CSM_BOOT_LEGACY_BIOS, CSM_TRUE, UseJit)) {
    fprintf(stderr, "FATAL: CsmMachineInit failed (UseJit=%d)\n", (int)UseJit);
    exit(2);
  }
  SetupPageTables(E->Ram);
}

static void EnvResetCpu(ENV *E, CSM_BOOL Is64, CSM_BOOL SseReady) {
  CSM_MACHINE *M = E->M;
  CSM_CPU_STATE *Cpu = CsmCurCpu(M);
  memset(Cpu->Regs, 0, sizeof(Cpu->Regs));
  memset(Cpu->Xmm, 0, sizeof(Cpu->Xmm));
  Cpu->Rip = CODE_RIP;
  Cpu->Rflags = 0x202ULL;
  Cpu->Mxcsr = 0x1F80u;
  Cpu->Cpl = 0u;
  Cpu->Halted = CSM_FALSE;
  Cpu->ExcPending = CSM_FALSE;
  Cpu->ExcVector = 0u;
  Cpu->ExcErrorCode = 0u;
  Cpu->InhibitIrq = 0u;
  Cpu->InsnCount = 0ULL;
  M->Running = CSM_TRUE;
  M->MaxSteps = 0ULL;

  Cpu->GdtrBase = GDT_PA;
  Cpu->GdtrLimit = 0x3Fu;
  Cpu->IdtrBase = IDT_PA;
  Cpu->IdtrLimit = 0xFFFu;
  Cpu->Cr3 = PML4_PA;
  Cpu->Cr2 = 0ULL;

  if (Is64) {
    Cpu->Cr0 = X86_CR0_PE | X86_CR0_PG | X86_CR0_MP | X86_CR0_NE | (SseReady ? 0ULL : X86_CR0_TS);
    Cpu->Cr4 = X86_CR4_PAE | X86_CR4_OSFXSR | X86_CR4_OSXMMEXCPT;
    Cpu->Efer = X86_EFER_LME | X86_EFER_LMA | X86_EFER_SCE;
    Cpu->ModeFlags = CSM_MODE_PE | CSM_MODE_PG | CSM_MODE_LMA | CSM_MODE_CS64 | CSM_MODE_CS32;
    Cpu->Seg[X86_SEG_CS].Selector = 0x08u;
    Cpu->Seg[X86_SEG_CS].Base = 0ULL;
    Cpu->Seg[X86_SEG_CS].Limit = 0xFFFFFFFFu;
    Cpu->Seg[X86_SEG_CS].Attr = 0xA09Bu; // L=1, D=0, P=1, S=1, Code
  } else {
    Cpu->Cr0 = X86_CR0_PE | X86_CR0_MP | X86_CR0_NE | (SseReady ? 0ULL : X86_CR0_TS);
    Cpu->Cr4 = X86_CR4_OSFXSR | X86_CR4_OSXMMEXCPT;
    Cpu->Efer = 0ULL;
    Cpu->ModeFlags = CSM_MODE_PE | CSM_MODE_CS32;
    Cpu->Seg[X86_SEG_CS].Selector = 0x18u;
    Cpu->Seg[X86_SEG_CS].Base = 0ULL;
    Cpu->Seg[X86_SEG_CS].Limit = 0xFFFFFFFFu;
    Cpu->Seg[X86_SEG_CS].Attr = 0xC09Bu; // G=1, D=1, P=1, S=1, Code32
  }
  for (int s = 0; s < 6; s++) {
    if (s == X86_SEG_CS) continue;
    Cpu->Seg[s].Selector = 0x10u;
    Cpu->Seg[s].Base = 0ULL;
    Cpu->Seg[s].Limit = 0xFFFFFFFFu;
    Cpu->Seg[s].Attr = 0xC093u; // Flat 4GiB RW data
  }
  Cpu->Regs[X86_RSP] = STACK_TOP;
  CsmTlbFlushAll(Cpu);
  if (E->UseJit) {
    CsmJitInvalidateAll(M);
  }
}

static void WarmTlbPages(ENV *E, CSM_U64 Addr, CSM_U32 Pages, CSM_BOOL Write) {
  CSM_U64 Phys = 0;
  for (CSM_U32 i = 0; i < Pages; i++) {
    CsmLinearTranslate(E->M, Addr + (CSM_U64)i * 4096ULL, Write, CSM_FALSE, CSM_FALSE, &Phys);
  }
}

// ---------------------------------------------------------------------------
// Deterministic PRNG for Fuzz Vectors
// ---------------------------------------------------------------------------
static CSM_U64 gRng = 0x9E3779B97F4A7C15ULL;
static CSM_U64 Rng64(void) {
  CSM_U64 x = gRng;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  gRng = x;
  return x * 0x2545F4914F6CDD1DULL;
}

static CSM_XMM MakeXmm(CSM_U64 Lo, CSM_U64 Hi) {
  CSM_XMM V;
  V.U64[0] = Lo;
  V.U64[1] = Hi;
  return V;
}

static CSM_XMM MakeXmmF32(float a, float b, float c, float d) {
  CSM_XMM V;
  V.F32[0] = a; V.F32[1] = b; V.F32[2] = c; V.F32[3] = d;
  return V;
}

static CSM_XMM MakeXmmF64(double a, double b) {
  CSM_XMM V;
  V.F64[0] = a; V.F64[1] = b;
  return V;
}

// ---------------------------------------------------------------------------
// Global Differential Stats
// ---------------------------------------------------------------------------
static ENV gInterp, gJit;
static CSM_U64 gPassCount = 0;
static CSM_U64 gFailCount = 0;
static CSM_U64 gJitNativeVerified = 0;
static CSM_U64 gBailVerified = 0;

typedef struct {
  CSM_U64 Regs[16];
  CSM_XMM Xmm[16];
  CSM_U64 Rflags;
  CSM_U32 Mxcsr;
  CSM_BOOL Is64;
  CSM_BOOL SseReady;
  CSM_U64 MemBase;
  CSM_U32 MemLen;
  const CSM_U8 *MemInit;
} TEST_STATE;

static void InitDefaultState(TEST_STATE *S, CSM_BOOL Is64) {
  memset(S, 0, sizeof(*S));
  S->Is64 = Is64;
  S->SseReady = CSM_TRUE;
  S->Rflags = 0x202ULL;
  S->Mxcsr = 0x1F80u;
  S->Regs[X86_RSP] = STACK_TOP;
  for (int i = 0; i < 16; i++) {
    if (i == X86_RSP) continue;
    S->Regs[i] = Rng64();
    if (!Is64) S->Regs[i] &= 0xFFFFFFFFULL;
  }
  for (int i = 0; i < 16; i++) {
    S->Xmm[i] = MakeXmm(Rng64(), Rng64());
  }
}

static void ApplyState(ENV *E, const TEST_STATE *S, const CSM_U8 *Code, CSM_U32 CodeLen) {
  EnvResetCpu(E, S->Is64, S->SseReady);
  CSM_CPU_STATE *Cpu = CsmCurCpu(E->M);
  memcpy(Cpu->Regs, S->Regs, sizeof(Cpu->Regs));
  memcpy(Cpu->Xmm, S->Xmm, sizeof(Cpu->Xmm));
  Cpu->Rflags = S->Rflags;
  Cpu->Mxcsr  = S->Mxcsr;
  memcpy(E->Ram + CODE_RIP, Code, CodeLen);
  if (S->MemInit && S->MemLen > 0) {
    memcpy(E->Ram + S->MemBase, S->MemInit, S->MemLen);
    WarmTlbPages(E, S->MemBase & ~0xFFFULL, (S->MemLen + (CSM_U32)(S->MemBase & 0xFFFULL) + 4095u) / 4096u, CSM_FALSE);
    WarmTlbPages(E, S->MemBase & ~0xFFFULL, (S->MemLen + (CSM_U32)(S->MemBase & 0xFFFULL) + 4095u) / 4096u, CSM_TRUE);
  }
  WarmTlbPages(E, DATA_BASE, 16u, CSM_FALSE);
  WarmTlbPages(E, DATA_BASE, 16u, CSM_TRUE);
}

static int CompareEnvs(const char *Name, const TEST_STATE *S, CSM_U64 CheckMemBase, CSM_U32 CheckMemLen) {
  const CSM_CPU_STATE *CI = CsmCurCpu(gInterp.M);
  const CSM_CPU_STATE *CJ = CsmCurCpu(gJit.M);
  int Ok = 1;
  if (CI->Rip != CJ->Rip) {
    fprintf(stderr, "FAIL [%s]: RIP interp=%016llx jit=%016llx\n", Name,
            (unsigned long long)CI->Rip, (unsigned long long)CJ->Rip);
    Ok = 0;
  }
  if (CI->Rflags != CJ->Rflags) {
    fprintf(stderr, "FAIL [%s]: RFLAGS interp=%016llx jit=%016llx\n", Name,
            (unsigned long long)CI->Rflags, (unsigned long long)CJ->Rflags);
    Ok = 0;
  }
  if (CI->ExcPending != CJ->ExcPending ||
      (CI->ExcPending && (CI->ExcVector != CJ->ExcVector || CI->ExcErrorCode != CJ->ExcErrorCode || CI->Cr2 != CJ->Cr2))) {
    fprintf(stderr, "FAIL [%s]: EXC interp=(%d,v=%u,ec=%u,cr2=%llx) jit=(%d,v=%u,ec=%u,cr2=%llx)\n",
            Name, (int)CI->ExcPending, CI->ExcVector, CI->ExcErrorCode, (unsigned long long)CI->Cr2,
            (int)CJ->ExcPending, CJ->ExcVector, CJ->ExcErrorCode, (unsigned long long)CJ->Cr2);
    Ok = 0;
  }
  int NumGpr = S->Is64 ? 16 : 8;
  for (int i = 0; i < NumGpr; i++) {
    CSM_U64 vi = S->Is64 ? CI->Regs[i] : (CI->Regs[i] & 0xFFFFFFFFULL);
    CSM_U64 vj = S->Is64 ? CJ->Regs[i] : (CJ->Regs[i] & 0xFFFFFFFFULL);
    if (vi != vj) {
      fprintf(stderr, "FAIL [%s]: GPR[%d] interp=%016llx jit=%016llx\n", Name, i,
              (unsigned long long)vi, (unsigned long long)vj);
      Ok = 0;
    }
  }
  int NumXmm = S->Is64 ? 16 : 8;
  for (int i = 0; i < NumXmm; i++) {
    if (CI->Xmm[i].U64[0] != CJ->Xmm[i].U64[0] || CI->Xmm[i].U64[1] != CJ->Xmm[i].U64[1]) {
      fprintf(stderr, "FAIL [%s]: XMM%d interp=(%016llx,%016llx) jit=(%016llx,%016llx)\n",
              Name, i,
              (unsigned long long)CI->Xmm[i].U64[0], (unsigned long long)CI->Xmm[i].U64[1],
              (unsigned long long)CJ->Xmm[i].U64[0], (unsigned long long)CJ->Xmm[i].U64[1]);
      Ok = 0;
    }
  }
  if (CheckMemLen > 0) {
    if (memcmp(gInterp.Ram + CheckMemBase, gJit.Ram + CheckMemBase, CheckMemLen) != 0) {
      for (CSM_U32 off = 0; off < CheckMemLen; off++) {
        if (gInterp.Ram[CheckMemBase + off] != gJit.Ram[CheckMemBase + off]) {
          fprintf(stderr, "FAIL [%s]: MEM[+%u] interp=%02x jit=%02x\n",
                  Name, off, gInterp.Ram[CheckMemBase + off], gJit.Ram[CheckMemBase + off]);
          break;
        }
      }
      Ok = 0;
    }
  }
  if (Ok) gPassCount++;
  else    gFailCount++;
  return Ok;
}

  // Execute a single non-terminating instruction (appends NOP; HLT) and ASSERT native JIT execution!
static void RunDiffOne(const char *Name, const CSM_U8 *Insn, CSM_U32 Len,
                       const TEST_STATE *S, CSM_BOOL ExpectNativeJit,
                       CSM_U64 CheckMemBase, CSM_U32 CheckMemLen) {
  CSM_U8 Code[32];
  memcpy(Code, Insn, Len);
  Code[Len]     = 0x90u; // NOP
  Code[Len + 1] = 0xF4u; // HLT

  ApplyState(&gInterp, S, Code, Len + 2u);
  ApplyState(&gJit,    S, Code, Len + 2u);

  // Interpreter runs 1 instruction (+ NOP if it did not fault to IDT handler!)
  CSM_BOOL OkI = CsmCpuStepOne(gInterp.M);
  if (OkI && !CsmCurCpu(gInterp.M)->ExcPending && CsmCurCpu(gInterp.M)->Rip == CODE_RIP + Len) {
    CsmCpuStepOne(gInterp.M); // NOP
  }

  // JIT: CsmJitRunBurst(M, 1) with MaxSteps==0 runs full 2-insn block [Insn; NOP] iff Insn is native & zero-bail!
  CSM_U32 DoneJ = CsmJitRunBurst(gJit.M, 1u);
  if (ExpectNativeJit) {
    if (DoneJ != 2u || CsmCurCpu(gJit.M)->Rip != CODE_RIP + Len + 1u) {
      fprintf(stderr, "FAIL [%s]: Expected native 0-bail JIT (DoneJ=2), got DoneJ=%u Rip=%llx (want %llx)\n",
              Name, DoneJ, (unsigned long long)CsmCurCpu(gJit.M)->Rip,
              (unsigned long long)(CODE_RIP + Len + 1u));
      gFailCount++;
      return;
    }
    gJitNativeVerified++;
  } else {
    // Expected bailout or exception: finish NOP if instruction succeeded without faulting!
    if (!CsmCurCpu(gJit.M)->ExcPending && CsmCurCpu(gJit.M)->Rip == CODE_RIP + Len) {
      CsmCpuStepOne(gJit.M);
    }
    gBailVerified++;
  }
  CompareEnvs(Name, S, CheckMemBase, CheckMemLen);
}

// Execute a multi-instruction program terminated by HLT (0xF4)
static void RunDiffProg(const char *Name, const CSM_U8 *Code, CSM_U32 Len,
                        const TEST_STATE *S, CSM_U32 MaxSteps,
                        CSM_U64 CheckMemBase, CSM_U32 CheckMemLen,
                        CSM_BOOL VerifyRepNative) {
  ApplyState(&gInterp, S, Code, Len);
  ApplyState(&gJit,    S, Code, Len);

  for (CSM_U32 st = 0; st < MaxSteps; st++) {
    CSM_CPU_STATE *CI = CsmCurCpu(gInterp.M);
    if (CI->Halted || CI->ExcPending || !gInterp.M->Running) break;
    if (!CsmCpuStepOne(gInterp.M)) break;
  }

  if (VerifyRepNative) {
    // Code starts with [NOP; REP ...] -> first CsmJitRunBurst(M, 1) MUST return 2 (0 bailout)!
    CSM_U32 First = CsmJitRunBurst(gJit.M, 1u);
    if (First != 2u) {
      fprintf(stderr, "FAIL [%s]: Expected native REP JIT (First=2), got First=%u\n", Name, First);
      gFailCount++;
      return;
    }
    gJitNativeVerified++;
  }

  for (CSM_U32 iter = 0; iter < MaxSteps; iter++) {
    CSM_CPU_STATE *CJ = CsmCurCpu(gJit.M);
    if (CJ->Halted || CJ->ExcPending || !gJit.M->Running) break;
    CSM_U32 d = CsmJitRunBurst(gJit.M, 1024u);
    if (d == 0u) break;
  }

  CompareEnvs(Name, S, CheckMemBase, CheckMemLen);
}

// ---------------------------------------------------------------------------
// Encoding Helpers
// ---------------------------------------------------------------------------
static CSM_U32 Enc66_0F38(CSM_U8 *B, CSM_U8 Op3, int Dst, int Src, CSM_BOOL IsMem, int BaseReg, CSM_S32 Disp) {
  CSM_U32 n = 0;
  B[n++] = 0x66u;
  CSM_U8 Rex = 0x40u;
  if (Dst >= 8) Rex |= 4u;
  if ((!IsMem && Src >= 8) || (IsMem && BaseReg >= 8)) Rex |= 1u;
  if (Rex != 0x40u) B[n++] = Rex;
  B[n++] = 0x0Fu; B[n++] = 0x38u; B[n++] = Op3;
  if (!IsMem) {
    B[n++] = (CSM_U8)(0xC0u | ((Dst & 7) << 3) | (Src & 7));
  } else {
    CSM_U8 Rm = (CSM_U8)(BaseReg & 7);
    if (Disp == 0 && Rm != 5u) {
      B[n++] = (CSM_U8)(((Dst & 7) << 3) | Rm);
      if (Rm == 4u) B[n++] = 0x24u;
    } else {
      B[n++] = (CSM_U8)(0x80u | ((Dst & 7) << 3) | Rm);
      if (Rm == 4u) B[n++] = 0x24u;
      CsmWriteLe32(B + n, (CSM_U32)Disp); n += 4u;
    }
  }
  return n;
}

static CSM_U32 Enc66_0F3A(CSM_U8 *B, CSM_U8 Op3, int Reg, int Rm, CSM_U8 Imm,
                          CSM_BOOL RexW, CSM_BOOL IsMem, int BaseReg, CSM_S32 Disp) {
  CSM_U32 n = 0;
  B[n++] = 0x66u;
  CSM_U8 Rex = 0x40u;
  if (RexW) Rex |= 8u;
  if (Reg >= 8) Rex |= 4u;
  if ((!IsMem && Rm >= 8) || (IsMem && BaseReg >= 8)) Rex |= 1u;
  if (Rex != 0x40u) B[n++] = Rex;
  B[n++] = 0x0Fu; B[n++] = 0x3Au; B[n++] = Op3;
  if (!IsMem) {
    B[n++] = (CSM_U8)(0xC0u | ((Reg & 7) << 3) | (Rm & 7));
  } else {
    CSM_U8 RmB = (CSM_U8)(BaseReg & 7);
    B[n++] = (CSM_U8)(0x80u | ((Reg & 7) << 3) | RmB);
    if (RmB == 4u) B[n++] = 0x24u;
    CsmWriteLe32(B + n, (CSM_U32)Disp); n += 4u;
  }
  B[n++] = Imm;
  return n;
}

// ---------------------------------------------------------------------------
// 1. CPUID Parity Test
// ---------------------------------------------------------------------------
static void TestCpuidParity(void) {
  CSM_U32 Eax = 0, Ebx = 0, Ecx = 0, Edx = 0;
  CsmCpuid(gJit.M, 1u, 0u, &Eax, &Ebx, &Ecx, &Edx);
  CSM_U32 Required = (1u << 0) | (1u << 9) | (1u << 13) | (1u << 19) | (1u << 20) | (1u << 23);
  if ((Ecx & Required) != Required) {
    fprintf(stderr, "FAIL [CPUID]: ECX=%08x missing required bits %08x\n", Ecx, Required);
    gFailCount++;
  } else {
    gPassCount++;
  }
}

// ---------------------------------------------------------------------------
// 2. SSSE3 Differential Suite
// ---------------------------------------------------------------------------
static void TestSsse3(void) {
  CSM_U8 Insn[16];
  TEST_STATE S;

  // PSHUFB: exhaustive sweep of all 256 control bytes (0x00..0xFF) across 16 batches + Dst==Src + mem!
  for (int batch = 0; batch < 16; batch++) {
    InitDefaultState(&S, CSM_TRUE);
    CSM_XMM Ctrl;
    for (int i = 0; i < 16; i++) Ctrl.U8[i] = (CSM_U8)(batch * 16 + i);
    S.Xmm[2] = MakeXmm(0x0706050403020100ULL, 0x0F0E0D0C0B0A0908ULL);
    S.Xmm[11] = Ctrl;
    CSM_U32 n = Enc66_0F38(Insn, 0x00u, 2, 11, CSM_FALSE, 0, 0);
    RunDiffOne("PSHUFB_all256", Insn, n, &S, CSM_TRUE, 0, 0);
  }
  // PSHUFB Dst==Src & Memory
  {
    InitDefaultState(&S, CSM_TRUE);
    S.Xmm[9] = MakeXmm(0x807F151003020100ULL, 0xFF8170251F110F0EULL);
    CSM_U32 n = Enc66_0F38(Insn, 0x00u, 9, 9, CSM_FALSE, 0, 0);
    RunDiffOne("PSHUFB_alias", Insn, n, &S, CSM_TRUE, 0, 0);

    CSM_U8 Mem[16] = { 0x10, 0x7F, 0x80, 0xFF, 0x0F, 0x1F, 0x20, 0x35,
                       0x81, 0x00, 0x42, 0x53, 0x64, 0x75, 0xC0, 0x07 };
    S.Regs[X86_RAX] = DATA_BASE + 0x100u;
    S.MemBase = DATA_BASE + 0x100u; S.MemLen = 16; S.MemInit = Mem;
    n = Enc66_0F38(Insn, 0x00u, 14, 0, CSM_TRUE, X86_RAX, 0);
    RunDiffOne("PSHUFB_mem", Insn, n, &S, CSM_TRUE, 0, 0);
  }

  // PHADDW / PHADDD / PHADDSW / PHSUBW / PHSUBD / PHSUBSW
  const CSM_U8 hOps[6] = { 0x01, 0x02, 0x03, 0x05, 0x06, 0x07 };
  const char *hNames[6] = { "PHADDW", "PHADDD", "PHADDSW", "PHSUBW", "PHSUBD", "PHSUBSW" };
  for (int k = 0; k < 6; k++) {
    for (int t = 0; t < 12; t++) {
      InitDefaultState(&S, CSM_TRUE);
      if (t == 0) {
        // Extreme int16/int32 saturation edge cases
        S.Xmm[3] = MakeXmm(0x800080007FFF7FFFULL, 0x800000017FFFFFFFULL);
        S.Xmm[12] = MakeXmm(0x7FFF800080007FFFULL, 0x00018000FFFF7FFFULL);
      }
      int dst = (t % 3 == 0) ? 3 : (t % 3 == 1) ? 12 : 15;
      int src = (t % 4 == 0) ? dst : 12;
      CSM_U32 n = Enc66_0F38(Insn, hOps[k], dst, src, CSM_FALSE, 0, 0);
      RunDiffOne(hNames[k], Insn, n, &S, CSM_TRUE, 0, 0);
    }
  }

  // PMADDUBSW: extreme u8*s8 saturation cases + random + alias + mem
  for (int t = 0; t < 24; t++) {
    InitDefaultState(&S, CSM_TRUE);
    if (t == 0) {
      // 255*(-128)+255*(-128)=-65280 -> -32768; 255*127+255*127=+64770 -> +32767
      S.Xmm[1] = MakeXmm(0xFFFFFFFFFFFFFFFFULL, 0xFF00FFFF808001FFULL);
      S.Xmm[2] = MakeXmm(0x7F7F808080807F7FULL, 0x807F807F807F807FULL);
    } else if (t == 1) {
      S.Xmm[1] = MakeXmm(0x8080FF01FE02FD03ULL, 0x0000FFFF7F7F8181ULL);
      S.Xmm[2] = MakeXmm(0x808080807F7F7F7FULL, 0x807F807F01FF00FEULL);
    }
    int src = (t == 2) ? 1 : 2;
    CSM_U32 n = Enc66_0F38(Insn, 0x04u, 1, src, CSM_FALSE, 0, 0);
    RunDiffOne("PMADDUBSW", Insn, n, &S, CSM_TRUE, 0, 0);
  }

  // PMULHRSW: MUST test (-32768, -32768) -> 0x8000 (SQRDMULH fails here!) + rounding ties
  for (int t = 0; t < 24; t++) {
    InitDefaultState(&S, CSM_TRUE);
    if (t == 0) {
      S.Xmm[4] = MakeXmm(0x800080007FFF8000ULL, 0x4000C0004001BFFFULL);
      S.Xmm[5] = MakeXmm(0x80007FFF7FFF0001ULL, 0x0001000100010001ULL);
    } else if (t == 1) {
      S.Xmm[4] = MakeXmm(0x8000800080008000ULL, 0x8000800080008000ULL);
      S.Xmm[5] = S.Xmm[4];
    }
    int src = (t == 2) ? 4 : 5;
    CSM_U32 n = Enc66_0F38(Insn, 0x0Bu, 4, src, CSM_FALSE, 0, 0);
    RunDiffOne("PMULHRSW", Insn, n, &S, CSM_TRUE, 0, 0);
  }

  // PSIGNB/W/D & PABSB/W/D (including INT_MIN, 0, +1, -1, alias)
  const CSM_U8 spOps[6] = { 0x08, 0x09, 0x0A, 0x1C, 0x1D, 0x1E };
  const char *spNames[6] = { "PSIGNB", "PSIGNW", "PSIGND", "PABSB", "PABSW", "PABSD" };
  for (int k = 0; k < 6; k++) {
    for (int t = 0; t < 12; t++) {
      InitDefaultState(&S, CSM_TRUE);
      if (t == 0) {
        S.Xmm[6] = MakeXmm(0x800000008000807FULL, 0x00000000FFFFFFFFULL);
        S.Xmm[7] = MakeXmm(0x8000000000000000ULL, 0x0001FFFF80007FFFULL);
      }
      int src = (t == 1) ? 6 : 7;
      CSM_U32 n = Enc66_0F38(Insn, spOps[k], 6, src, CSM_FALSE, 0, 0);
      RunDiffOne(spNames[k], Insn, n, &S, CSM_TRUE, 0, 0);
    }
  }

  // PALIGNR: 0, 1, 2, 7, 8, 15, 16, 17, 23, 31, 32, 33, 64, 128, 255 + mem + RIP-relative!
  const CSM_U8 pImms[] = { 0, 1, 2, 7, 8, 15, 16, 17, 23, 31, 32, 33, 64, 128, 255 };
  for (size_t i = 0; i < sizeof(pImms); i++) {
    InitDefaultState(&S, CSM_TRUE);
    S.Xmm[1] = MakeXmm(0x1716151413121110ULL, 0x1F1E1D1C1B1A1918ULL);
    S.Xmm[10] = MakeXmm(0x0706050403020100ULL, 0x0F0E0D0C0B0A0908ULL);
    CSM_U32 n = Enc66_0F3A(Insn, 0x0Fu, 1, 10, pImms[i], CSM_FALSE, CSM_FALSE, 0, 0);
    RunDiffOne("PALIGNR_reg", Insn, n, &S, CSM_TRUE, 0, 0);
    n = Enc66_0F3A(Insn, 0x0Fu, 1, 1, pImms[i], CSM_FALSE, CSM_FALSE, 0, 0);
    RunDiffOne("PALIGNR_alias", Insn, n, &S, CSM_TRUE, 0, 0);
  }
  // PALIGNR RIP-relative (checks NextRip includes imm8!)
  {
    InitDefaultState(&S, CSM_TRUE);
    CSM_U8 Mem[16] = { 0xA0,0xA1,0xA2,0xA3,0xA4,0xA5,0xA6,0xA7,0xA8,0xA9,0xAA,0xAB,0xAC,0xAD,0xAE,0xAF };
    // Put target at CODE_RIP + 0x100 (16B aligned). Insn length = 10 bytes (66 0F 3A 0F 0D disp32 imm8) -> disp = 0x100 - 10
    CSM_U8 RipInsn[10] = { 0x66, 0x0F, 0x3A, 0x0F, 0x0D, 0, 0, 0, 0, 5u }; // XMM1, [RIP+disp], 5
    CsmWriteLe32(RipInsn + 5, (CSM_U32)(0x100u - 10u));
    S.MemBase = CODE_RIP + 0x100u; S.MemLen = 16; S.MemInit = Mem;
    RunDiffOne("PALIGNR_riprel", RipInsn, 10u, &S, CSM_TRUE, 0, 0);
  }
}

// ---------------------------------------------------------------------------
// 3. SSE4.1 & SSE4.2 SIMD Differential Suite
// ---------------------------------------------------------------------------
static void TestSse4Simd(void) {
  CSM_U8 Insn[16];
  TEST_STATE S;

  // PBLENDVB / BLENDVPS / BLENDVPD (including Dst==XMM0, Src==XMM0, Dst==Src!)
  const CSM_U8 bvOps[3] = { 0x10, 0x14, 0x15 };
  const char *bvNames[3] = { "PBLENDVB", "BLENDVPS", "BLENDVPD" };
  for (int k = 0; k < 3; k++) {
    int pairs[5][2] = { {2, 3}, {0, 3}, {3, 0}, {0, 0}, {13, 15} };
    for (int p = 0; p < 5; p++) {
      InitDefaultState(&S, CSM_TRUE);
      S.Xmm[0] = MakeXmm(0x807F80007FFF0080ULL, 0x7FFFFFFF80000000ULL);
      CSM_U32 n = Enc66_0F38(Insn, bvOps[k], pairs[p][0], pairs[p][1], CSM_FALSE, 0, 0);
      RunDiffOne(bvNames[k], Insn, n, &S, CSM_TRUE, 0, 0);
    }
  }

  // BLENDPS (all 16 masks), BLENDPD (all 4 masks), PBLENDW (diverse masks)
  for (CSM_U8 m = 0; m < 16u; m++) {
    InitDefaultState(&S, CSM_TRUE);
    CSM_U32 n = Enc66_0F3A(Insn, 0x0Cu, 2, 11, m, CSM_FALSE, CSM_FALSE, 0, 0);
    RunDiffOne("BLENDPS", Insn, n, &S, CSM_TRUE, 0, 0);
  }
  for (CSM_U8 m = 0; m < 4u; m++) {
    InitDefaultState(&S, CSM_TRUE);
    CSM_U32 n = Enc66_0F3A(Insn, 0x0Du, 4, 12, m, CSM_FALSE, CSM_FALSE, 0, 0);
    RunDiffOne("BLENDPD", Insn, n, &S, CSM_TRUE, 0, 0);
  }
  const CSM_U8 pwMasks[] = { 0x00, 0xFF, 0x0F, 0xF0, 0x55, 0xAA, 0x01, 0x80, 0x3C, 0xC3, 0x96, 0x69 };
  for (size_t i = 0; i < sizeof(pwMasks); i++) {
    InitDefaultState(&S, CSM_TRUE);
    CSM_U32 n = Enc66_0F3A(Insn, 0x0Eu, 5, 13, pwMasks[i], CSM_FALSE, CSM_FALSE, 0, 0);
    RunDiffOne("PBLENDW", Insn, n, &S, CSM_TRUE, 0, 0);
  }

  // PTEST: all 4 (ZF,CF) states, hi/lo 64-bit isolation, dirty OF/SF/AF/PF clearing!
  {
    CSM_U64 cases[8][4] = {
      { 0ULL, 0ULL, 0ULL, 0ULL },                             // ZF=1, CF=1
      { 0xFFULL, 0ULL, 0x00ULL, 0xFFULL },                    // ZF=1, CF=0
      { 0xFFULL, 0xFFULL, 0x0FULL, 0x0FULL },                 // ZF=0, CF=1
      { 0x0FULL, 0ULL, 0xFFULL, 0ULL },                       // ZF=0, CF=0
      { 0ULL, 1ULL << 63, 0ULL, 1ULL << 63 },                 // hi-bit match: ZF=0, CF=1
      { 0ULL, 1ULL << 63, 1ULL, 0ULL },                       // hi vs lo disjoint: ZF=1, CF=0
      { ~0ULL, ~0ULL, ~0ULL, ~0ULL },                         // all-ones: ZF=0, CF=1
      { 0x123456789ABCDEF0ULL, 0xFEDCBA9876543210ULL, 0x123456789ABCDEF0ULL, 0x0000000000000001ULL },
    };
    for (int i = 0; i < 8; i++) {
      InitDefaultState(&S, CSM_TRUE);
      // Poison ALL 6 OSZAPC flags to 1 before PTEST so clearing AF/OF/PF/SF is verified!
      S.Rflags = 0x202ULL | TEST_FLAGS_OSZAPC;
      S.Xmm[1] = MakeXmm(cases[i][0], cases[i][1]);
      S.Xmm[9] = MakeXmm(cases[i][2], cases[i][3]);
      CSM_U32 n = Enc66_0F38(Insn, 0x17u, 1, 9, CSM_FALSE, 0, 0);
      RunDiffOne("PTEST", Insn, n, &S, CSM_TRUE, 0, 0);
    }
  }

  // PMOVSX* (0x20..0x25) & PMOVZX* (0x30..0x35) reg + partial-width mem right at page end!
  const CSM_U32 pmWidths[6] = { 8, 4, 2, 8, 4, 8 };
  for (int zx = 0; zx < 2; zx++) {
    for (int sub = 0; sub < 6; sub++) {
      CSM_U8 op3 = (CSM_U8)((zx ? 0x30u : 0x20u) + sub);
      InitDefaultState(&S, CSM_TRUE);
      S.Xmm[8] = MakeXmm(0x807FFF00817EFE01ULL, 0xDEADBEEFCAFEBABEULL);
      CSM_U32 n = Enc66_0F38(Insn, op3, 3, 8, CSM_FALSE, 0, 0);
      RunDiffOne("PMOV_reg", Insn, n, &S, CSM_TRUE, 0, 0);
      // Alias Dst==Src
      n = Enc66_0F38(Insn, op3, 8, 8, CSM_FALSE, 0, 0);
      RunDiffOne("PMOV_alias", Insn, n, &S, CSM_TRUE, 0, 0);
      // Partial-width unaligned memory right before UNMAPPED_VA (tests exact partial width & no 16B align!)
      CSM_U8 Mem[8] = { 0x80, 0x7F, 0xFF, 0x00, 0xFE, 0x01, 0x81, 0x7E };
      CSM_U64 EdgeAddr = UNMAPPED_VA - pmWidths[sub];
      S.Regs[X86_RBX] = EdgeAddr;
      S.MemBase = EdgeAddr; S.MemLen = pmWidths[sub]; S.MemInit = Mem;
      n = Enc66_0F38(Insn, op3, 10, 0, CSM_TRUE, X86_RBX, 0);
      RunDiffOne("PMOV_edge_mem", Insn, n, &S, CSM_TRUE, 0, 0);
    }
  }

  // PMULDQ, PCMPEQQ, PACKUSDW, PCMPGTQ (SSE4.2), PMIN/PMAX SB/SD/UW/UD, PMULLD
  const CSM_U8 binOps[] = { 0x28, 0x29, 0x2B, 0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40 };
  for (size_t k = 0; k < sizeof(binOps); k++) {
    for (int t = 0; t < 10; t++) {
      InitDefaultState(&S, CSM_TRUE);
      if (t == 0) {
        S.Xmm[2] = MakeXmm(0x800000007FFFFFFFULL, 0x00010000FFFFFFFFULL);
        S.Xmm[14] = MakeXmm(0x8000000080000000ULL, 0x0000FFFF7FFFFFFFULL);
      } else if (t == 1) {
        S.Xmm[2] = MakeXmm(0x7FFFFFFFFFFFFFFFULL, 0x8000000000000000ULL);
        S.Xmm[14] = MakeXmm(0x8000000000000000ULL, 0x7FFFFFFFFFFFFFFFULL);
      }
      int src = (t == 2) ? 2 : 14;
      CSM_U32 n = Enc66_0F38(Insn, binOps[k], 2, src, CSM_FALSE, 0, 0);
      RunDiffOne("SSE4_BIN", Insn, n, &S, CSM_TRUE, 0, 0);
    }
  }

  // MOVNTDQA: aligned mem (native JIT) + Mod==3 (#UD bailout parity!)
  {
    InitDefaultState(&S, CSM_TRUE);
    CSM_U8 Mem[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
    S.Regs[X86_RAX] = DATA_BASE + 0x200u;
    S.MemBase = DATA_BASE + 0x200u; S.MemLen = 16; S.MemInit = Mem;
    CSM_U32 n = Enc66_0F38(Insn, 0x2Au, 15, 0, CSM_TRUE, X86_RAX, 0);
    RunDiffOne("MOVNTDQA_mem", Insn, n, &S, CSM_TRUE, 0, 0);

    n = Enc66_0F38(Insn, 0x2Au, 15, 1, CSM_FALSE, 0, 0);
    RunDiffOne("MOVNTDQA_ud", Insn, n, &S, CSM_FALSE, 0, 0);
    if (CsmCurCpu(gJit.M)->Rip != EXC_HANDLER_BASE + (CSM_U64)X86_EXC_UD * 16ULL) {
      fprintf(stderr, "FAIL [MOVNTDQA_ud]: did not vector to #UD handler (rip=%llx)\n",
              (unsigned long long)CsmCurCpu(gJit.M)->Rip);
      gFailCount++;
    } else {
      gPassCount++;
    }
  }

  // ROUNDPS / ROUNDPD / ROUNDSS / ROUNDSD: all 4 explicit modes + MXCSR RC=0 (native) + RC=1..3 (bail)
  {
    float fVals[] = { 0.0f, -0.0f, 0.25f, -0.25f, 0.5f, -0.5f, 1.5f, -1.5f, 2.5f, -2.5f,
                      123456.75f, -123456.75f, 1e20f, -1e20f, 1.0f/0.0f, -1.0f/0.0f };
    double dVals[] = { 0.0, -0.0, 0.25, -0.25, 0.5, -0.5, 1.5, -1.5, 2.5, -2.5,
                       123456.75, -123456.75, 1e20, -1e20, 1.0/0.0, -1.0/0.0 };
    const CSM_U8 rImms[] = { 0, 1, 2, 3, 4, 8, 9, 10, 11, 12 };
    for (size_t ri = 0; ri < sizeof(rImms); ri++) {
      CSM_U8 imm = rImms[ri];
      for (int vi = 0; vi < 16; vi += 4) {
        InitDefaultState(&S, CSM_TRUE);
        S.Xmm[1] = MakeXmmF32(fVals[vi], fVals[vi+1], fVals[vi+2], fVals[vi+3]);
        CSM_U32 n = Enc66_0F3A(Insn, 0x08u, 2, 1, imm, CSM_FALSE, CSM_FALSE, 0, 0);
        RunDiffOne("ROUNDPS", Insn, n, &S, CSM_TRUE, 0, 0);
        n = Enc66_0F3A(Insn, 0x0Au, 2, 1, imm, CSM_FALSE, CSM_FALSE, 0, 0);
        RunDiffOne("ROUNDSS", Insn, n, &S, CSM_TRUE, 0, 0);
      }
      for (int vi = 0; vi < 16; vi += 2) {
        InitDefaultState(&S, CSM_TRUE);
        S.Xmm[1] = MakeXmmF64(dVals[vi], dVals[vi+1]);
        CSM_U32 n = Enc66_0F3A(Insn, 0x09u, 2, 1, imm, CSM_FALSE, CSM_FALSE, 0, 0);
        RunDiffOne("ROUNDPD", Insn, n, &S, CSM_TRUE, 0, 0);
        n = Enc66_0F3A(Insn, 0x0Bu, 2, 1, imm, CSM_FALSE, CSM_FALSE, 0, 0);
        RunDiffOne("ROUNDSD", Insn, n, &S, CSM_TRUE, 0, 0);
      }
    }
    // QNaN preservation on ROUNDPS/PD/SS/SD
    InitDefaultState(&S, CSM_TRUE);
    S.Xmm[1] = MakeXmm(0x7FC12345FFC54321ULL, 0x7FF8123456789ABCULL);
    CSM_U32 n = Enc66_0F3A(Insn, 0x08u, 3, 1, 0u, CSM_FALSE, CSM_FALSE, 0, 0);
    RunDiffOne("ROUNDPS_qnan", Insn, n, &S, CSM_TRUE, 0, 0);
    n = Enc66_0F3A(Insn, 0x09u, 3, 1, 1u, CSM_FALSE, CSM_FALSE, 0, 0);
    RunDiffOne("ROUNDPD_qnan", Insn, n, &S, CSM_TRUE, 0, 0);
    // MXCSR.RC != 0 with Imm=4 -> clean bailout to interpreter!
    for (CSM_U32 rc = 1u; rc <= 3u; rc++) {
      InitDefaultState(&S, CSM_TRUE);
      S.Mxcsr = 0x1F80u | (rc << 13);
      S.Xmm[1] = MakeXmmF32(1.25f, -1.25f, 1.75f, -1.75f);
      n = Enc66_0F3A(Insn, 0x08u, 2, 1, 4u, CSM_FALSE, CSM_FALSE, 0, 0);
      RunDiffOne("ROUNDPS_mxcsr_bail", Insn, n, &S, CSM_FALSE, 0, 0);
    }
  }

  // DPPS & DPPD: mask bits [7:4] & [3:0], -0.0, disabled Inf*0 isolation, non-associative order!
  {
    const CSM_U8 dppsMasks[] = { 0xFF, 0x00, 0xF0, 0x0F, 0x71, 0x5A, 0xF1, 0x88, 0x35, 0xE7 };
    for (size_t i = 0; i < sizeof(dppsMasks); i++) {
      InitDefaultState(&S, CSM_TRUE);
      S.Xmm[2] = MakeXmmF32(1e20f, 1.0f, -1e20f, 0.5f);
      S.Xmm[3] = MakeXmmF32(1.0f, 2.0f, 1.0f, 4.0f);
      CSM_U32 n = Enc66_0F3A(Insn, 0x40u, 2, 3, dppsMasks[i], CSM_FALSE, CSM_FALSE, 0, 0);
      RunDiffOne("DPPS_order", Insn, n, &S, CSM_TRUE, 0, 0);
    }
    // Disabled lane has Inf * 0.0 -> must NOT poison result with NaN!
    InitDefaultState(&S, CSM_TRUE);
    S.Xmm[2] = MakeXmmF32(1.5f, 1.0f/0.0f, -0.0f, 2.0f);
    S.Xmm[3] = MakeXmmF32(2.0f, 0.0f, 1.0f, 3.0f);
    CSM_U32 n = Enc66_0F3A(Insn, 0x40u, 2, 3, 0xDFu, CSM_FALSE, CSM_FALSE, 0, 0); // lane 1 disabled!
    RunDiffOne("DPPS_inf0_masked", Insn, n, &S, CSM_TRUE, 0, 0);
    // Negative zero test: +0.0 + (-0.0) = +0.0
    S.Xmm[2] = MakeXmmF32(-0.0f, -0.0f, -0.0f, -0.0f);
    S.Xmm[3] = MakeXmmF32(1.0f, 1.0f, 1.0f, 1.0f);
    n = Enc66_0F3A(Insn, 0x40u, 2, 3, 0xFFu, CSM_FALSE, CSM_FALSE, 0, 0);
    RunDiffOne("DPPS_negzero", Insn, n, &S, CSM_TRUE, 0, 0);

    const CSM_U8 dppdMasks[] = { 0x33, 0x31, 0x32, 0x30, 0x13, 0x23, 0x03, 0x00, 0x11, 0x22 };
    for (size_t i = 0; i < sizeof(dppdMasks); i++) {
      InitDefaultState(&S, CSM_TRUE);
      S.Xmm[4] = MakeXmmF64(-0.0, 3.25);
      S.Xmm[5] = MakeXmmF64(1.0, -2.5);
      n = Enc66_0F3A(Insn, 0x41u, 4, 5, dppdMasks[i], CSM_FALSE, CSM_FALSE, 0, 0);
      RunDiffOne("DPPD", Insn, n, &S, CSM_TRUE, 0, 0);
    }
    S.Xmm[4] = MakeXmmF64(1.0/0.0, 4.5);
    S.Xmm[5] = MakeXmmF64(0.0, 2.0);
    n = Enc66_0F3A(Insn, 0x41u, 4, 5, 0x23u, CSM_FALSE, CSM_FALSE, 0, 0); // lane 0 disabled!
    RunDiffOne("DPPD_inf0_masked", Insn, n, &S, CSM_TRUE, 0, 0);
  }

  // PEXTRB/W/D/Q, EXTRACTPS, PINSRB/D/Q, INSERTPS (all lanes, reg & mem, high bits zero-ext!)
  for (int lane = 0; lane < 16; lane++) {
    InitDefaultState(&S, CSM_TRUE);
    // Test M.Rm = 5 (RBP, no REX -> tests NOT AH/CH/DH/BH!) and M.Rm = 12 (R12)
    int gpr = (lane & 1) ? 12 : 5;
    S.Regs[gpr] = 0xDEADBEEFCAFEBABEULL;
    CSM_U32 n = Enc66_0F3A(Insn, 0x14u, 9, gpr, (CSM_U8)lane, CSM_FALSE, CSM_FALSE, 0, 0);
    RunDiffOne("PEXTRB_reg", Insn, n, &S, CSM_TRUE, 0, 0);
    S.Regs[X86_RAX] = DATA_BASE + 0x300u;
    n = Enc66_0F3A(Insn, 0x14u, 9, 0, (CSM_U8)lane, CSM_FALSE, CSM_TRUE, X86_RAX, lane);
    RunDiffOne("PEXTRB_mem", Insn, n, &S, CSM_TRUE, DATA_BASE + 0x300u, 32u);

    n = Enc66_0F3A(Insn, 0x20u, 9, gpr, (CSM_U8)lane, CSM_FALSE, CSM_FALSE, 0, 0);
    RunDiffOne("PINSRB_reg", Insn, n, &S, CSM_TRUE, 0, 0);
    n = Enc66_0F3A(Insn, 0x20u, 9, 0, (CSM_U8)lane, CSM_FALSE, CSM_TRUE, X86_RAX, lane);
    RunDiffOne("PINSRB_mem", Insn, n, &S, CSM_TRUE, 0, 0);
  }
  for (int lane = 0; lane < 8; lane++) {
    InitDefaultState(&S, CSM_TRUE);
    S.Regs[6] = 0xFFFFFFFFFFFFFFFFULL;
    CSM_U32 n = Enc66_0F3A(Insn, 0x15u, 10, 6, (CSM_U8)lane, CSM_FALSE, CSM_FALSE, 0, 0);
    RunDiffOne("PEXTRW_reg", Insn, n, &S, CSM_TRUE, 0, 0);
    S.Regs[X86_RAX] = DATA_BASE + 0x340u;
    n = Enc66_0F3A(Insn, 0x15u, 10, 0, (CSM_U8)lane, CSM_FALSE, CSM_TRUE, X86_RAX, lane * 2);
    RunDiffOne("PEXTRW_mem", Insn, n, &S, CSM_TRUE, DATA_BASE + 0x340u, 32u);
  }
  for (int lane = 0; lane < 4; lane++) {
    InitDefaultState(&S, CSM_TRUE);
    S.Regs[7] = 0xFFFFFFFFFFFFFFFFULL;
    CSM_U32 n = Enc66_0F3A(Insn, 0x16u, 11, 7, (CSM_U8)lane, CSM_FALSE, CSM_FALSE, 0, 0);
    RunDiffOne("PEXTRD_reg", Insn, n, &S, CSM_TRUE, 0, 0);
    n = Enc66_0F3A(Insn, 0x17u, 11, 7, (CSM_U8)lane, CSM_TRUE, CSM_FALSE, 0, 0); // REX.W ignored by EXTRACTPS!
    RunDiffOne("EXTRACTPS_rexw", Insn, n, &S, CSM_TRUE, 0, 0);
    n = Enc66_0F3A(Insn, 0x22u, 11, 7, (CSM_U8)lane, CSM_FALSE, CSM_FALSE, 0, 0);
    RunDiffOne("PINSRD_reg", Insn, n, &S, CSM_TRUE, 0, 0);
  }
  for (int lane = 0; lane < 2; lane++) {
    InitDefaultState(&S, CSM_TRUE);
    CSM_U32 n = Enc66_0F3A(Insn, 0x16u, 12, 13, (CSM_U8)lane, CSM_TRUE, CSM_FALSE, 0, 0);
    RunDiffOne("PEXTRQ_reg", Insn, n, &S, CSM_TRUE, 0, 0);
    n = Enc66_0F3A(Insn, 0x22u, 12, 13, (CSM_U8)lane, CSM_TRUE, CSM_FALSE, 0, 0);
    RunDiffOne("PINSRQ_reg", Insn, n, &S, CSM_TRUE, 0, 0);
  }
  // INSERTPS: reg, alias with src zeroed, mem with Imm[7:6]!=0!
  {
    const CSM_U8 insImms[] = { 0x00, 0x10, 0x64, 0x9F, 0xE5, 0xFD, 0xC0, 0x3A };
    for (size_t i = 0; i < sizeof(insImms); i++) {
      InitDefaultState(&S, CSM_TRUE);
      CSM_U32 n = Enc66_0F3A(Insn, 0x21u, 3, 14, insImms[i], CSM_FALSE, CSM_FALSE, 0, 0);
      RunDiffOne("INSERTPS_reg", Insn, n, &S, CSM_TRUE, 0, 0);
      n = Enc66_0F3A(Insn, 0x21u, 3, 3, insImms[i], CSM_FALSE, CSM_FALSE, 0, 0);
      RunDiffOne("INSERTPS_alias", Insn, n, &S, CSM_TRUE, 0, 0);
      CSM_U8 M4[4] = { 0x11, 0x22, 0x33, 0x44 };
      S.Regs[X86_RAX] = DATA_BASE + 0x380u;
      S.MemBase = DATA_BASE + 0x380u; S.MemLen = 4; S.MemInit = M4;
      n = Enc66_0F3A(Insn, 0x21u, 3, 0, insImms[i], CSM_FALSE, CSM_TRUE, X86_RAX, 0);
      RunDiffOne("INSERTPS_mem", Insn, n, &S, CSM_TRUE, 0, 0);
    }
  }
}

// ---------------------------------------------------------------------------
// 4. CRC32, POPCNT, BSF/BSR, BT*, SHLD/SHRD, XADD, CMPXCHG16B
// ---------------------------------------------------------------------------
static void TestBitAtomicCrc(void) {
  TEST_STATE S;

  // CRC32: 8/16/32/64-bit, AH..BH, SPL..DIL, R8..R15, mem, CR0.TS=1!
  {
    // Verify IEEE/Castagnoli check value: CRC32C("123456789") = 0xE3069283
    InitDefaultState(&S, CSM_TRUE);
    S.SseReady = CSM_FALSE; // CR0.TS = 1: CRC32 MUST still JIT natively without #NM!
    S.Regs[X86_RAX] = 0xDEADBEEFFFFFFFFFULL; // Upper 32 poisoned; low 32 = ~0
    CSM_U8 Str[9] = "123456789";
    S.Regs[X86_RSI] = DATA_BASE + 0x400u;
    S.MemBase = DATA_BASE + 0x400u; S.MemLen = 9; S.MemInit = Str;
    // CRC32 RAX, qword [RSI] (8B "12345678") + CRC32 EAX, byte [RSI+8] ('9') + NOT EAX + HLT
    CSM_U8 Prog[] = {
      0xF2, 0x48, 0x0F, 0x38, 0xF1, 0x06,       // crc32 rax, qword [rsi]
      0xF2, 0x0F, 0x38, 0xF0, 0x46, 0x08,       // crc32 eax, byte [rsi+8]
      0xF7, 0xD0,                               // not eax
      0xF4                                      // hlt
    };
    RunDiffProg("CRC32C_123456789_TS1", Prog, sizeof(Prog), &S, 16u, 0, 0, CSM_FALSE);
    if (CsmCurCpu(gJit.M)->Regs[X86_RAX] != 0xE3069283ULL) {
      fprintf(stderr, "FAIL [CRC32C_checkval]: got %016llx want 00000000e3069283\n",
              (unsigned long long)CsmCurCpu(gJit.M)->Regs[X86_RAX]);
      gFailCount++;
    } else {
      gPassCount++;
    }
    // Single-insn native JIT verification for 8/16/32/64-bit CRC32 + AH high-byte!
    CSM_U8 c8_ah[]  = { 0xF2, 0x0F, 0x38, 0xF0, 0xC4 };       // crc32 eax, ah
    CSM_U8 c8_spl[] = { 0xF2, 0x40, 0x0F, 0x38, 0xF0, 0xC4 }; // crc32 eax, spl
    CSM_U8 c16[]    = { 0xF2, 0x66, 0x0F, 0x38, 0xF1, 0xC3 }; // crc32 eax, bx
    CSM_U8 c32[]    = { 0xF2, 0x0F, 0x38, 0xF1, 0xC3 };       // crc32 eax, ebx
    CSM_U8 c64[]    = { 0xF2, 0x49, 0x0F, 0x38, 0xF1, 0xC2 }; // crc32 rax, r10
    CSM_U8 c66w[]   = { 0xF2, 0x66, 0x48, 0x0F, 0x38, 0xF1, 0xC3 }; // REX.W overrides 66 -> 64-bit!
    InitDefaultState(&S, CSM_TRUE); S.SseReady = CSM_FALSE;
    RunDiffOne("CRC32_8_ah",  c8_ah,  sizeof(c8_ah),  &S, CSM_TRUE, 0, 0);
    RunDiffOne("CRC32_8_spl", c8_spl, sizeof(c8_spl), &S, CSM_TRUE, 0, 0);
    RunDiffOne("CRC32_16",    c16,    sizeof(c16),    &S, CSM_TRUE, 0, 0);
    RunDiffOne("CRC32_32",    c32,    sizeof(c32),    &S, CSM_TRUE, 0, 0);
    RunDiffOne("CRC32_64",    c64,    sizeof(c64),    &S, CSM_TRUE, 0, 0);
    RunDiffOne("CRC32_66_W",  c66w,   sizeof(c66w),   &S, CSM_TRUE, 0, 0);
  }

  // POPCNT: 16/32/64-bit, zero, all-1s, upper-bit poison, dirty flags, CR0.TS=1!
  {
    CSM_U64 vals[] = { 0ULL, 1ULL, 0x8000ULL, 0xFFFFULL, 0xFFFF0000ULL, 0x8000000000000000ULL,
                       0xFFFFFFFF00000000ULL, 0x5555555555555555ULL, ~0ULL, 0x123456789ABCDEF0ULL };
    CSM_U8 p16[] = { 0xF3, 0x66, 0x0F, 0xB8, 0xC3 };       // popcnt ax, bx
    CSM_U8 p32[] = { 0xF3, 0x0F, 0xB8, 0xC3 };             // popcnt eax, ebx
    CSM_U8 p64[] = { 0xF3, 0x48, 0x0F, 0xB8, 0xC3 };       // popcnt rax, rbx
    CSM_U8 pm64[] = { 0xF3, 0x48, 0x0F, 0xB8, 0x06 };      // popcnt rax, [rsi]
    for (size_t i = 0; i < sizeof(vals)/sizeof(vals[0]); i++) {
      InitDefaultState(&S, CSM_TRUE);
      S.SseReady = (i & 1) ? CSM_TRUE : CSM_FALSE;
      S.Rflags = 0x202ULL | TEST_FLAGS_OSZAPC; // Poison all flags!
      S.Regs[X86_RAX] = 0xFEEDFACECAFEBEEFULL;
      S.Regs[X86_RBX] = vals[i];
      RunDiffOne("POPCNT_16", p16, sizeof(p16), &S, CSM_TRUE, 0, 0);
      RunDiffOne("POPCNT_32", p32, sizeof(p32), &S, CSM_TRUE, 0, 0);
      RunDiffOne("POPCNT_64", p64, sizeof(p64), &S, CSM_TRUE, 0, 0);
      CSM_U8 M8[8]; CsmWriteLe64(M8, vals[i]);
      S.Regs[X86_RSI] = DATA_BASE + 0x440u;
      S.MemBase = DATA_BASE + 0x440u; S.MemLen = 8; S.MemInit = M8;
      RunDiffOne("POPCNT_m64", pm64, sizeof(pm64), &S, CSM_TRUE, 0, 0);
    }
  }

  // BSF / BSR: zero input MUST preserve Dst (including hi32!) + set ZF=1 + preserve non-ZF flags!
  {
    CSM_U64 vals[] = { 0ULL, 1ULL, 0x80000000ULL, 0x8000000000000000ULL, 0x0010000000000000ULL, 0x10203040ULL };
    CSM_U8 bsf32[] = { 0x0F, 0xBC, 0xC3 };
    CSM_U8 bsr32[] = { 0x0F, 0xBD, 0xC3 };
    CSM_U8 bsf64[] = { 0x48, 0x0F, 0xBC, 0xC3 };
    CSM_U8 bsr64[] = { 0x48, 0x0F, 0xBD, 0xC3 };
    for (size_t i = 0; i < sizeof(vals)/sizeof(vals[0]); i++) {
      InitDefaultState(&S, CSM_TRUE);
      S.Rflags = 0x202ULL | X86_FLAG_CF | X86_FLAG_OF | X86_FLAG_SF;
      S.Regs[X86_RAX] = 0xABCD1234567890EFULL;
      S.Regs[X86_RBX] = vals[i];
      RunDiffOne("BSF32", bsf32, sizeof(bsf32), &S, CSM_TRUE, 0, 0);
      RunDiffOne("BSR32", bsr32, sizeof(bsr32), &S, CSM_TRUE, 0, 0);
      RunDiffOne("BSF64", bsf64, sizeof(bsf64), &S, CSM_TRUE, 0, 0);
      RunDiffOne("BSR64", bsr64, sizeof(bsr64), &S, CSM_TRUE, 0, 0);
    }
  }

  // BT / BTS / BTR / BTC: reg + mem + NEGATIVE bit offsets + LOCK!
  {
    CSM_S64 bitOffs[] = { 0, 1, 7, 8, 31, 32, 63, -1, -7, -8, -9, -64 };
    const CSM_U8 btOps[4] = { 0xA3, 0xAB, 0xB3, 0xBB };
    CSM_U8 Mem[64];
    for (int i = 0; i < 64; i++) Mem[i] = (CSM_U8)(i * 37 + 11);
    for (int k = 0; k < 4; k++) {
      for (size_t bi = 0; bi < sizeof(bitOffs)/sizeof(bitOffs[0]); bi++) {
        InitDefaultState(&S, CSM_TRUE);
        S.Regs[X86_RAX] = (CSM_U64)bitOffs[bi];
        S.Regs[X86_RBX] = DATA_BASE + 0x520u; // center of 64-byte buffer so negative offsets stay in-bounds!
        S.MemBase = DATA_BASE + 0x500u; S.MemLen = 64; S.MemInit = Mem;
        CSM_U8 reg64[] = { 0x48, 0x0F, btOps[k], 0xC1 }; // bt* rcx, rax
        CSM_U8 mem64[] = { 0x48, 0x0F, btOps[k], 0x03 }; // bt* [rbx], rax
        RunDiffOne("BT_reg64", reg64, sizeof(reg64), &S, CSM_TRUE, 0, 0);
        RunDiffOne("BT_mem64", mem64, sizeof(mem64), &S, CSM_TRUE, DATA_BASE + 0x500u, 64u);
        if (k > 0) {
          CSM_U8 lockMem[] = { 0xF0, 0x48, 0x0F, btOps[k], 0x03 };
          RunDiffOne("LOCK_BT_mem", lockMem, sizeof(lockMem), &S, CSM_TRUE, DATA_BASE + 0x500u, 64u);
        }
      }
      // Imm8 form 0F BA /4..7
      InitDefaultState(&S, CSM_TRUE);
      CSM_U8 immOp[] = { 0x48, 0x0F, 0xBA, (CSM_U8)(0xC0u | ((k + 4) << 3) | 1u), 45u };
      RunDiffOne("BT_imm64", immOp, sizeof(immOp), &S, CSM_TRUE, 0, 0);
    }
  }

  // SHLD & SHRD: 32/64-bit, imm8 & CL, Cnt=0/1/2/31/32/63/64, OF preservation, alias RCX & Rm==Reg!
  {
    const CSM_U8 cnts[] = { 0, 1, 2, 15, 31, 32, 33, 63, 64, 65 };
    for (size_t ci = 0; ci < sizeof(cnts); ci++) {
      for (int ofInit = 0; ofInit < 2; ofInit++) {
        InitDefaultState(&S, CSM_TRUE);
        S.Rflags = 0x202ULL | (ofInit ? X86_FLAG_OF : 0ULL) | X86_FLAG_AF | X86_FLAG_CF;
        S.Regs[X86_RAX] = 0x8000000112345678ULL;
        S.Regs[X86_RDX] = 0x7FFFFFFF89ABCDEFULL;
        S.Regs[X86_RCX] = (S.Regs[X86_RCX] & ~0xFFULL) | cnts[ci];
        CSM_U8 shld32i[] = { 0x0F, 0xA4, 0xD0, cnts[ci] };       // shld eax, edx, imm8
        CSM_U8 shrd32i[] = { 0x0F, 0xAC, 0xD0, cnts[ci] };       // shrd eax, edx, imm8
        CSM_U8 shld64i[] = { 0x48, 0x0F, 0xA4, 0xD0, cnts[ci] }; // shld rax, rdx, imm8
        CSM_U8 shrd64i[] = { 0x48, 0x0F, 0xAC, 0xD0, cnts[ci] }; // shrd rax, rdx, imm8
        CSM_U8 shld32c[] = { 0x0F, 0xA5, 0xD0 };                 // shld eax, edx, cl
        CSM_U8 shrd32c[] = { 0x0F, 0xAD, 0xD0 };                 // shrd eax, edx, cl
        CSM_U8 shld64c[] = { 0x48, 0x0F, 0xA5, 0xD0 };           // shld rax, rdx, cl
        CSM_U8 shrd64c[] = { 0x48, 0x0F, 0xAD, 0xD0 };           // shrd rax, rdx, cl
        CSM_U8 shldCrcx[]= { 0x48, 0x0F, 0xA5, 0xD1 };           // shld rcx, rdx, cl (dst==rcx!)
        CSM_U8 shrdSame[]= { 0x48, 0x0F, 0xAD, 0xC0 };           // shrd rax, rax, cl (dst==src!)
        RunDiffOne("SHLD32_i", shld32i, sizeof(shld32i), &S, CSM_TRUE, 0, 0);
        RunDiffOne("SHRD32_i", shrd32i, sizeof(shrd32i), &S, CSM_TRUE, 0, 0);
        RunDiffOne("SHLD64_i", shld64i, sizeof(shld64i), &S, CSM_TRUE, 0, 0);
        RunDiffOne("SHRD64_i", shrd64i, sizeof(shrd64i), &S, CSM_TRUE, 0, 0);
        RunDiffOne("SHLD32_c", shld32c, sizeof(shld32c), &S, CSM_TRUE, 0, 0);
        RunDiffOne("SHRD32_c", shrd32c, sizeof(shrd32c), &S, CSM_TRUE, 0, 0);
        RunDiffOne("SHLD64_c", shld64c, sizeof(shld64c), &S, CSM_TRUE, 0, 0);
        RunDiffOne("SHRD64_c", shrd64c, sizeof(shrd64c), &S, CSM_TRUE, 0, 0);
        RunDiffOne("SHLD_rcx", shldCrcx,sizeof(shldCrcx),&S, CSM_TRUE, 0, 0);
        RunDiffOne("SHRD_same",shrdSame,sizeof(shrdSame),&S, CSM_TRUE, 0, 0);

        // Memory SHLD/SHRD
        CSM_U8 M8[8] = { 0xFE,0xDC,0xBA,0x98,0x76,0x54,0x32,0x10 };
        S.Regs[X86_RBX] = DATA_BASE + 0x580u;
        S.MemBase = DATA_BASE + 0x580u; S.MemLen = 8; S.MemInit = M8;
        CSM_U8 shldm[] = { 0x48, 0x0F, 0xA4, 0x13, cnts[ci] }; // shld [rbx], rdx, imm8
        CSM_U8 shrdmc[]= { 0x48, 0x0F, 0xAD, 0x13 };           // shrd [rbx], rdx, cl
        RunDiffOne("SHLD_m64_i", shldm, sizeof(shldm), &S, CSM_TRUE, DATA_BASE + 0x580u, 8u);
        RunDiffOne("SHRD_m64_c", shrdmc, sizeof(shrdmc), &S, CSM_TRUE, DATA_BASE + 0x580u, 8u);
      }
    }
  }

  // XADD: 8/16/32/64-bit, AH..BH, LOCK mem, Rm==Reg!
  {
    CSM_U8 x8_ah[]  = { 0x0F, 0xC0, 0xEC };                   // xadd ah, ch
    CSM_U8 x8_m[]   = { 0xF0, 0x0F, 0xC0, 0x03 };             // lock xadd [rbx], al
    CSM_U8 x16_r[]  = { 0x66, 0x0F, 0xC1, 0xD0 };             // xadd ax, dx
    CSM_U8 x32_r[]  = { 0x0F, 0xC1, 0xD0 };                   // xadd eax, edx
    CSM_U8 x64_m[]  = { 0xF0, 0x48, 0x0F, 0xC1, 0x13 };       // lock xadd [rbx], rdx
    CSM_U8 x64_eq[] = { 0x48, 0x0F, 0xC1, 0xC0 };             // xadd rax, rax
    for (int t = 0; t < 6; t++) {
      InitDefaultState(&S, CSM_TRUE);
      CSM_U8 M8[8] = { 0xFF, 0x7F, 0x80, 0x00, 0x01, 0xFE, 0x55, 0xAA };
      S.Regs[X86_RBX] = DATA_BASE + 0x600u;
      S.MemBase = DATA_BASE + 0x600u; S.MemLen = 8; S.MemInit = M8;
      RunDiffOne("XADD8_ah",  x8_ah,  sizeof(x8_ah),  &S, CSM_TRUE, 0, 0);
      RunDiffOne("XADD8_lm",  x8_m,   sizeof(x8_m),   &S, CSM_TRUE, DATA_BASE + 0x600u, 8u);
      RunDiffOne("XADD16_r",  x16_r,  sizeof(x16_r),  &S, CSM_TRUE, 0, 0);
      RunDiffOne("XADD32_r",  x32_r,  sizeof(x32_r),  &S, CSM_TRUE, 0, 0);
      RunDiffOne("XADD64_lm", x64_m,  sizeof(x64_m),  &S, CSM_TRUE, DATA_BASE + 0x600u, 8u);
      RunDiffOne("XADD64_eq", x64_eq, sizeof(x64_eq), &S, CSM_TRUE, 0, 0);
    }
  }

  // CMPXCHG16B (CASPAL): aligned match, aligned mismatch, LOCK, and unaligned #GP(0)!
  {
    CSM_U8 cx16[]     = { 0x48, 0x0F, 0xC7, 0x0E };       // cmpxchg16b [rsi]
    CSM_U8 lockCx16[] = { 0xF0, 0x48, 0x0F, 0xC7, 0x0E }; // lock cmpxchg16b [rsi]
    CSM_U8 M16[16];
    CsmWriteLe64(M16,     0x1122334455667788ULL);
    CsmWriteLe64(M16 + 8, 0x99AABBCCDDEEFF00ULL);
    // Match case
    InitDefaultState(&S, CSM_TRUE);
    S.Regs[X86_RAX] = 0x1122334455667788ULL;
    S.Regs[X86_RDX] = 0x99AABBCCDDEEFF00ULL;
    S.Regs[X86_RBX] = 0xCAFEBABE12345678ULL;
    S.Regs[X86_RCX] = 0xDEADBEEF87654321ULL;
    S.Regs[X86_RSI] = DATA_BASE + 0x700u;
    S.MemBase = DATA_BASE + 0x700u; S.MemLen = 16; S.MemInit = M16;
    RunDiffOne("CMPXCHG16B_match",      cx16,     sizeof(cx16),     &S, CSM_TRUE, DATA_BASE + 0x700u, 16u);
    RunDiffOne("LOCK_CMPXCHG16B_match", lockCx16, sizeof(lockCx16), &S, CSM_TRUE, DATA_BASE + 0x700u, 16u);
    // Mismatch case (differ in hi64)
    S.Regs[X86_RDX] ^= 1ULL;
    RunDiffOne("CMPXCHG16B_mismatch_hi", lockCx16, sizeof(lockCx16), &S, CSM_TRUE, DATA_BASE + 0x700u, 16u);
    // Mismatch case (differ in lo64)
    S.Regs[X86_RDX] ^= 1ULL;
    S.Regs[X86_RAX] ^= 1ULL;
    RunDiffOne("CMPXCHG16B_mismatch_lo", lockCx16, sizeof(lockCx16), &S, CSM_TRUE, DATA_BASE + 0x700u, 16u);
    // Unaligned m128 (+8): MUST bail and vector cleanly to #GP(0) IDT handler (vec 13)!
    S.Regs[X86_RSI] = DATA_BASE + 0x708u;
    RunDiffOne("CMPXCHG16B_unaligned_GP", lockCx16, sizeof(lockCx16), &S, CSM_FALSE, 0, 0);
    if (CsmCurCpu(gJit.M)->Rip != EXC_HANDLER_BASE + (CSM_U64)X86_EXC_GP * 16ULL) {
      fprintf(stderr, "FAIL [CMPXCHG16B_unaligned_GP]: did not vector to #GP handler (rip=%llx)!\n",
              (unsigned long long)CsmCurCpu(gJit.M)->Rip);
      gFailCount++;
    } else {
      gPassCount++;
    }
  }
}

// ---------------------------------------------------------------------------
// 5. REP MOVS / REP STOS (64B NEON, Overlap, DF=1, Multi-Page, #PF Restartability!)
// ---------------------------------------------------------------------------
static void TestRepStrings(void) {
  TEST_STATE S;
  static CSM_U8 InitBuf[16384];
  for (int i = 0; i < 16384; i++) InitBuf[i] = (CSM_U8)((i * 131 + 17) & 0xFF);

  // Sizes covering all 64B/16B/8B/elem tail paths + multi-page!
  const CSM_U32 sizes[] = { 0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 31, 32, 33, 48, 63, 64, 65, 127, 128, 255, 1024, 4096, 6000 };
  for (size_t si = 0; si < sizeof(sizes)/sizeof(sizes[0]); si++) {
    CSM_U32 cnt = sizes[si];
    // REP STOSB (NOP; F3 AA; HLT)
    {
      CSM_U8 prog[] = { 0x90, 0xF3, 0xAA, 0xF4 };
      InitDefaultState(&S, CSM_TRUE);
      S.Regs[X86_RAX] = 0x11223344556677A5ULL;
      S.Regs[X86_RDI] = DATA_BASE + 0x1003u; // unaligned!
      S.Regs[X86_RCX] = cnt;
      S.MemBase = DATA_BASE + 0x1000u; S.MemLen = 8192u; S.MemInit = InitBuf;
      RunDiffProg("REP_STOSB", prog, sizeof(prog), &S, 64u, DATA_BASE + 0x1000u, 8192u, CSM_TRUE);
    }
    // REP STOSQ (NOP; F3 48 AB; HLT)
    {
      CSM_U8 prog[] = { 0x90, 0xF3, 0x48, 0xAB, 0xF4 };
      InitDefaultState(&S, CSM_TRUE);
      S.Regs[X86_RAX] = 0x0123456789ABCDEFULL;
      S.Regs[X86_RDI] = DATA_BASE + 0x1008u;
      S.Regs[X86_RCX] = (cnt > 768u) ? 768u : cnt;
      S.MemBase = DATA_BASE + 0x1000u; S.MemLen = 8192u; S.MemInit = InitBuf;
      RunDiffProg("REP_STOSQ", prog, sizeof(prog), &S, 64u, DATA_BASE + 0x1000u, 8192u, CSM_TRUE);
    }
    // REP MOVSB non-overlapping (NOP; F3 A4; HLT)
    {
      CSM_U8 prog[] = { 0x90, 0xF3, 0xA4, 0xF4 };
      InitDefaultState(&S, CSM_TRUE);
      S.Regs[X86_RSI] = DATA_BASE + 0x1005u;
      S.Regs[X86_RDI] = DATA_BASE + 0x5003u;
      S.Regs[X86_RCX] = cnt;
      S.MemBase = DATA_BASE + 0x1000u; S.MemLen = 8192u; S.MemInit = InitBuf;
      WarmTlbPages(&gInterp, DATA_BASE + 0x5000u, 4u, CSM_TRUE);
      WarmTlbPages(&gJit,    DATA_BASE + 0x5000u, 4u, CSM_TRUE);
      RunDiffProg("REP_MOVSB", prog, sizeof(prog), &S, 64u, DATA_BASE + 0x5000u, 8192u, CSM_TRUE);
    }
    // REP MOVSQ non-overlapping (NOP; F3 48 A5; HLT)
    {
      CSM_U8 prog[] = { 0x90, 0xF3, 0x48, 0xA5, 0xF4 };
      InitDefaultState(&S, CSM_TRUE);
      S.Regs[X86_RSI] = DATA_BASE + 0x1008u;
      S.Regs[X86_RDI] = DATA_BASE + 0x5000u;
      S.Regs[X86_RCX] = (cnt > 768u) ? 768u : cnt;
      S.MemBase = DATA_BASE + 0x1000u; S.MemLen = 8192u; S.MemInit = InitBuf;
      RunDiffProg("REP_MOVSQ", prog, sizeof(prog), &S, 64u, DATA_BASE + 0x5000u, 8192u, CSM_TRUE);
    }
  }

  // Overlapping forward REP MOVSB deltas (CRITICAL for Bulk64/Bulk16/Tail8 overlap guards!)
  const int deltas[] = { 0, 1, 2, 4, 7, 8, 15, 16, 24, 32, 48, 63, 64, 65, -1, -7, -8, -16, -32, -64, -96 };
  for (size_t di = 0; di < sizeof(deltas)/sizeof(deltas[0]); di++) {
    CSM_U8 prog[] = { 0x90, 0xF3, 0xA4, 0xF4 };
    InitDefaultState(&S, CSM_TRUE);
    S.Regs[X86_RSI] = DATA_BASE + 0x2200u;
    S.Regs[X86_RDI] = (CSM_U64)((CSM_S64)(DATA_BASE + 0x2200u) + deltas[di]);
    S.Regs[X86_RCX] = 256u;
    S.MemBase = DATA_BASE + 0x2000u; S.MemLen = 4096u; S.MemInit = InitBuf;
    RunDiffProg("REP_MOVSB_overlap", prog, sizeof(prog), &S, 64u, DATA_BASE + 0x2000u, 4096u, CSM_TRUE);
  }

  // DF == 1 reverse direction (must bail cleanly to interpreter & match 100%!)
  {
    CSM_U8 progM[] = { 0xF3, 0xA4, 0xF4 };
    CSM_U8 progS[] = { 0xF3, 0xAA, 0xF4 };
    InitDefaultState(&S, CSM_TRUE);
    S.Rflags = 0x202ULL | X86_FLAG_DF;
    S.Regs[X86_RSI] = DATA_BASE + 0x2300u;
    S.Regs[X86_RDI] = DATA_BASE + 0x2340u;
    S.Regs[X86_RCX] = 192u;
    S.MemBase = DATA_BASE + 0x2000u; S.MemLen = 4096u; S.MemInit = InitBuf;
    RunDiffProg("REP_MOVSB_DF1", progM, sizeof(progM), &S, 64u, DATA_BASE + 0x2000u, 4096u, CSM_FALSE);
    RunDiffProg("REP_STOSB_DF1", progS, sizeof(progS), &S, 64u, DATA_BASE + 0x2000u, 4096u, CSM_FALSE);
    // Zero count with DF=1 and UNMAPPED address: MUST be architectural no-op!
    S.Regs[X86_RSI] = UNMAPPED_VA;
    S.Regs[X86_RDI] = UNMAPPED_VA;
    S.Regs[X86_RCX] = 0u;
    RunDiffProg("REP_MOVSB_rcx0_unmapped", progM, sizeof(progM), &S, 16u, 0, 0, CSM_FALSE);
  }

  // Page-boundary #PF fault restartability: copy/fill starts at UNMAPPED_VA - 200, len = 512!
  // First 200 bytes MUST commit, RSI/RDI advance by 200, RCX = 312, RIP stays on REP, #PF CR2 == UNMAPPED_VA!
  {
    CSM_U8 progM[] = { 0xF3, 0xA4, 0xF4 };
    CSM_U8 progS[] = { 0xF3, 0xAA, 0xF4 };
    InitDefaultState(&S, CSM_TRUE);
    S.Regs[X86_RAX] = 0x5Au;
    S.Regs[X86_RSI] = DATA_BASE + 0x2000u;
    S.Regs[X86_RDI] = UNMAPPED_VA - 200u;
    S.Regs[X86_RCX] = 512u;
    S.MemBase = UNMAPPED_VA - 4096u; S.MemLen = 4096u; S.MemInit = InitBuf;
    RunDiffProg("REP_MOVSB_PF_restart", progM, sizeof(progM), &S, 64u, UNMAPPED_VA - 4096u, 4096u, CSM_FALSE);
    // HLT at EXC_HANDLER_BASE + 14*16 advances RIP by 1 to EXC_HANDLER_BASE + 14*16 + 1!
    CSM_U64 WantPfRip = EXC_HANDLER_BASE + (CSM_U64)X86_EXC_PF * 16ULL + 1ULL;
    if (CsmCurCpu(gJit.M)->Rip != WantPfRip ||
        CsmCurCpu(gJit.M)->Cr2 != UNMAPPED_VA ||
        CsmCurCpu(gJit.M)->Regs[X86_RCX] != 312u ||
        CsmCurCpu(gJit.M)->Regs[X86_RDI] != UNMAPPED_VA ||
        CsmCurCpu(gJit.M)->Regs[X86_RSI] != DATA_BASE + 0x2000u + 200u) {
      fprintf(stderr, "FAIL [REP_MOVSB_PF_restart]: rip=%llx cr2=%llx rcx=%llu rdi=%llx rsi=%llx\n",
              (unsigned long long)CsmCurCpu(gJit.M)->Rip, (unsigned long long)CsmCurCpu(gJit.M)->Cr2,
              (unsigned long long)CsmCurCpu(gJit.M)->Regs[X86_RCX],
              (unsigned long long)CsmCurCpu(gJit.M)->Regs[X86_RDI],
              (unsigned long long)CsmCurCpu(gJit.M)->Regs[X86_RSI]);
      gFailCount++;
    } else {
      gPassCount++;
    }
    RunDiffProg("REP_STOSB_PF_restart", progS, sizeof(progS), &S, 64u, UNMAPPED_VA - 4096u, 4096u, CSM_FALSE);
    if (CsmCurCpu(gJit.M)->Rip != WantPfRip ||
        CsmCurCpu(gJit.M)->Cr2 != UNMAPPED_VA ||
        CsmCurCpu(gJit.M)->Regs[X86_RCX] != 312u ||
        CsmCurCpu(gJit.M)->Regs[X86_RDI] != UNMAPPED_VA) {
      fprintf(stderr, "FAIL [REP_STOSB_PF_restart]: rip=%llx cr2=%llx rcx=%llu rdi=%llx\n",
              (unsigned long long)CsmCurCpu(gJit.M)->Rip, (unsigned long long)CsmCurCpu(gJit.M)->Cr2,
              (unsigned long long)CsmCurCpu(gJit.M)->Regs[X86_RCX],
              (unsigned long long)CsmCurCpu(gJit.M)->Regs[X86_RDI]);
      gFailCount++;
    } else {
      gPassCount++;
    }
  }
}

// ---------------------------------------------------------------------------
// 6. 32-Bit Flat Protected Mode & Prescan / Superblock Liveness Stress Suite
// ---------------------------------------------------------------------------
static void TestMode32AndPrescan(void) {
  TEST_STATE S;
  // 32-bit flat mode SSSE3 / SSE4.1 / SSE4.2 / CRC32 / POPCNT / SHLD / XADD / REP
  {
    CSM_U8 prog32[] = {
      0x66, 0x0F, 0x38, 0x00, 0xC1,             // pshufb xmm0, xmm1
      0x66, 0x0F, 0x38, 0x04, 0xC2,             // pmaddubsw xmm0, xmm2
      0x66, 0x0F, 0x38, 0x37, 0xD3,             // pcmpgtq xmm2, xmm3
      0x66, 0x0F, 0x3A, 0x0F, 0xC3, 0x07,       // palignr xmm0, xmm3, 7
      0x66, 0x0F, 0x3A, 0x40, 0xE5, 0xF5,       // dpps xmm4, xmm5, 0xF5
      0xF2, 0x0F, 0x38, 0xF1, 0xC3,             // crc32 eax, ebx
      0xF3, 0x0F, 0xB8, 0xD0,                   // popcnt edx, eax
      0x0F, 0xA4, 0xD0, 0x05,                   // shld eax, edx, 5
      0x0F, 0xC0, 0xC2,                         // xadd dl, al
      0xF4                                      // hlt
    };
    for (int t = 0; t < 16; t++) {
      InitDefaultState(&S, CSM_FALSE);
      S.Xmm[4] = MakeXmmF32(1.5f, -2.25f, 3.0f, 0.5f);
      S.Xmm[5] = MakeXmmF32(2.0f, 4.0f, -1.0f, 8.0f);
      RunDiffProg("MODE32_MIX", prog32, sizeof(prog32), &S, 64u, 0, 0, CSM_FALSE);
    }
  }

  // Prescan / Dead-Flag / Live-Flag Superblock Stress:
  // Tests flags surviving across SSSE3/SSE4.1/CRC32, PTEST->Jcc, POPCNT->Jcc, SHLD(cnt>1) OF preservation!
  {
    CSM_U8 progFlags[] = {
      // 1) Set OF=1 via ADD EAX, EAX (0x40000000 + 0x40000000 = 0x80000000, OF=1)
      0x01, 0xC0,                               // add eax, eax
      // 2) Interleave non-flag SSSE3 + SSE4.1 + CRC32 (must NOT clobber virtual OF!)
      0x66, 0x0F, 0x38, 0x00, 0xC1,             // pshufb xmm0, xmm1
      0x66, 0x0F, 0x38, 0x04, 0xD3,             // pmaddubsw xmm2, xmm3
      0x66, 0x0F, 0x3A, 0x08, 0xE5, 0x01,       // roundps xmm4, xmm5, 1 (floor)
      0xF2, 0x48, 0x0F, 0x38, 0xF1, 0xCE,       // crc32 rcx, rsi
      // 3) SHLD RDX, RBX, 5 (cnt > 1 MUST preserve OF from step 1!)
      0x48, 0x0F, 0xA4, 0xDA, 0x05,             // shld rdx, rbx, 5
      // 4) Record OF into R8B via SETO R8B
      0x41, 0x0F, 0x90, 0xC0,                   // seto r8b
      // 5) PTEST XMM6, XMM7 -> JZ +3 -> INC R9
      0x66, 0x0F, 0x38, 0x17, 0xF7,             // ptest xmm6, xmm7
      0x74, 0x03,                               // jz +3
      0x49, 0xFF, 0xC1,                         // inc r9
      // 6) POPCNT R10, R11 -> JZ +3 -> INC R12
      0xF3, 0x4D, 0x0F, 0xB8, 0xD3,             // popcnt r10, r11
      0x74, 0x03,                               // jz +3
      0x49, 0xFF, 0xC4,                         // inc r12
      // 7) BSF R13, R14 -> SETZ R15B
      0x4D, 0x0F, 0xBC, 0xEE,                   // bsf r13, r14
      0x41, 0x0F, 0x94, 0xC7,                   // setz r15b
      0xF4                                      // hlt
    };
    for (int t = 0; t < 32; t++) {
      InitDefaultState(&S, CSM_TRUE);
      S.Regs[X86_RAX] = (t & 1) ? 0x40000000ULL : 0x10000000ULL;
      S.Regs[X86_R11] = (t & 2) ? 0ULL : Rng64();
      S.Regs[X86_R14] = (t & 4) ? 0ULL : Rng64();
      S.Xmm[4] = MakeXmmF32(1.7f, -1.7f, 0.5f, -0.5f);
      S.Xmm[5] = MakeXmmF32(-2.3f, 2.3f, -0.0f, 0.0f);
      if (t & 8) {
        S.Xmm[6] = MakeXmm(0ULL, 0ULL);
        S.Xmm[7] = MakeXmm(0xFFULL, 0ULL);
      }
      RunDiffProg("PRESCAN_SUPERBLOCK", progFlags, sizeof(progFlags), &S, 128u, 0, 0, CSM_FALSE);
    }
  }

  // Randomized Differential Fuzz Suite (+1,600 vectors across ALL SSSE3/SSE4.1/SSE4.2/bit ops!)
  {
    const CSM_U8 f38[] = {
      0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
      0x08, 0x09, 0x0A, 0x0B, 0x10, 0x14, 0x15, 0x17,
      0x1C, 0x1D, 0x1E, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25,
      0x28, 0x29, 0x2B, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35,
      0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40
    };
    CSM_U8 Insn[16];
    for (int iter = 0; iter < 32; iter++) {
      for (size_t k = 0; k < sizeof(f38); k++) {
        InitDefaultState(&S, CSM_TRUE);
        int dst = (int)(Rng64() & 15u);
        int src = (int)(Rng64() & 15u);
        CSM_U32 n = Enc66_0F38(Insn, f38[k], dst, src, CSM_FALSE, 0, 0);
        RunDiffOne("FUZZ_0F38", Insn, n, &S, CSM_TRUE, 0, 0);
      }
      const CSM_U8 f3a[] = { 0x0C, 0x0D, 0x0E, 0x0F, 0x14, 0x15, 0x16, 0x17, 0x20, 0x21, 0x22 };
      for (size_t k = 0; k < sizeof(f3a); k++) {
        InitDefaultState(&S, CSM_TRUE);
        int r1 = (int)(Rng64() & 15u);
        int r2 = (int)(Rng64() & 15u);
        CSM_U8 imm = (CSM_U8)(Rng64() & 0xFFu);
        CSM_BOOL rw = ((Rng64() & 1u) != 0u);
        CSM_U32 n = Enc66_0F3A(Insn, f3a[k], r1, r2, imm, rw, CSM_FALSE, 0, 0);
        RunDiffOne("FUZZ_0F3A", Insn, n, &S, CSM_TRUE, 0, 0);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// 7. Realistic Hot-Loop Performance Benchmarks (JIT vs Interpreter)
// ---------------------------------------------------------------------------
typedef struct {
  const char *Name;
  double InterpMs;
  double JitMs;
  double Speedup;
  CSM_U64 Digest;
} BENCH_RES;

static BENCH_RES RunBench(const char *Name, const CSM_U8 *Code, CSM_U32 Len,
                          const TEST_STATE *S, CSM_U64 MaxSteps, CSM_U32 JitReps) {
  BENCH_RES R;
  memset(&R, 0, sizeof(R));
  R.Name = Name;

  // 1) Interpreter run (1 rep)
  ApplyState(&gInterp, S, Code, Len);
  CSM_U64 t0 = HostGetTicksNs(NULL);
  for (CSM_U64 st = 0; st < MaxSteps; st++) {
    CSM_CPU_STATE *CI = CsmCurCpu(gInterp.M);
    if (CI->Halted || CI->ExcPending || !gInterp.M->Running) break;
    if (!CsmCpuStepOne(gInterp.M)) break;
  }
  CSM_U64 t1 = HostGetTicksNs(NULL);
  R.InterpMs = (double)(t1 - t0) / 1e6;

  // 2) JIT warm-up + differential check against interpreter!
  ApplyState(&gJit, S, Code, Len);
  for (CSM_U64 it = 0; it < MaxSteps; it++) {
    CSM_CPU_STATE *CJ = CsmCurCpu(gJit.M);
    if (CJ->Halted || CJ->ExcPending || !gJit.M->Running) break;
    if (CsmJitRunBurst(gJit.M, 100000u) == 0u) break;
  }
  CompareEnvs(Name, S, 0, 0);
  if (CsmCurCpu(gJit.M)->Rip != CODE_RIP + Len || !CsmCurCpu(gJit.M)->Halted) {
    fprintf(stderr, "FAIL [%s]: benchmark did not reach HLT cleanly (rip=%llx want=%llx halted=%d)\n",
            Name, (unsigned long long)CsmCurCpu(gJit.M)->Rip,
            (unsigned long long)(CODE_RIP + Len), (int)CsmCurCpu(gJit.M)->Halted);
    gFailCount++;
  }
  R.Digest = CsmCurCpu(gJit.M)->Regs[X86_RAX] ^ CsmCurCpu(gJit.M)->Xmm[0].U64[0];

  // 3) JIT timed run (JitReps iterations using cached native code!)
  CSM_U64 j0 = HostGetTicksNs(NULL);
  for (CSM_U32 r = 0; r < JitReps; r++) {
    CSM_CPU_STATE *CJ = CsmCurCpu(gJit.M);
    memcpy(CJ->Regs, S->Regs, sizeof(CJ->Regs));
    memcpy(CJ->Xmm, S->Xmm, sizeof(CJ->Xmm));
    CJ->Rip = CODE_RIP;
    CJ->Rflags = S->Rflags;
    CJ->Halted = CSM_FALSE;
    CJ->ExcPending = CSM_FALSE;
    gJit.M->Running = CSM_TRUE;
    for (CSM_U64 it = 0; it < MaxSteps; it++) {
      if (CJ->Halted || CJ->ExcPending || !gJit.M->Running) break;
      if (CsmJitRunBurst(gJit.M, 100000u) == 0u) break;
    }
  }
  CSM_U64 j1 = HostGetTicksNs(NULL);
  R.JitMs = ((double)(j1 - j0) / 1e6) / (double)JitReps;
  R.Speedup = (R.JitMs > 0.0) ? (R.InterpMs / R.JitMs) : 0.0;
  return R;
}

int main(int argc, char **argv) {
  const char *JsonOut = (argc > 1) ? argv[1] : NULL;
  EnvInit(&gInterp, CSM_FALSE);
  EnvInit(&gJit,    CSM_TRUE);

  TestCpuidParity();
  TestSsse3();
  TestSse4Simd();
  TestBitAtomicCrc();
  TestRepStrings();
  TestMode32AndPrescan();

  // --- Benchmarks ---
  TEST_STATE S;
  static CSM_U8 BenchBuf[65536];
  for (int i = 0; i < 65536; i++) BenchBuf[i] = (CSM_U8)((i * 73 + 29) & 0xFF);
  memcpy(gInterp.Ram + 0x00400000u, BenchBuf, 65536u);
  memcpy(gJit.Ram    + 0x00400000u, BenchBuf, 65536u);
  WarmTlbPages(&gInterp, 0x00400000u, 64u, CSM_FALSE);
  WarmTlbPages(&gInterp, 0x00400000u, 64u, CSM_TRUE);
  WarmTlbPages(&gJit,    0x00400000u, 64u, CSM_FALSE);
  WarmTlbPages(&gJit,    0x00400000u, 64u, CSM_TRUE);

  // Bench 1a: 256-byte x 4096 REP MOVSB + REP STOSB hot-loop (2 MiB total; realistic struct/scanline!)
  CSM_U8 bMemSmall[] = {
    // rbx = 4096
    // loop:
    0x48, 0xC7, 0xC6, 0x00, 0x00, 0x40, 0x00, // mov rsi, 0x400000
    0x48, 0xC7, 0xC7, 0x00, 0x00, 0x42, 0x00, // mov rdi, 0x420000
    0xB9, 0x00, 0x01, 0x00, 0x00,             // mov ecx, 256
    0xF3, 0xA4,                               // rep movsb
    0x48, 0xC7, 0xC7, 0x00, 0x00, 0x44, 0x00, // mov rdi, 0x440000
    0xB9, 0x00, 0x01, 0x00, 0x00,             // mov ecx, 256
    0xF3, 0xAA,                               // rep stosb
    0x48, 0xFF, 0xCB,                         // dec rbx
    0x75, 0xD8,                               // jnz loop (-40)
    0xF4                                      // hlt
  };
  InitDefaultState(&S, CSM_TRUE);
  S.Regs[X86_RAX] = 0xA5ULL;
  S.Regs[X86_RBX] = 4096ULL;
  BENCH_RES rMemSmall = RunBench("bench_rep_memcpy_memset_256B_4K", bMemSmall, sizeof(bMemSmall), &S, 50000000ULL, 100u);

  // Bench 1b: 64 KiB x 32 REP MOVSQ + REP STOSQ bulk loop (4 MiB total!)
  CSM_U8 bMemQ[] = {
    // rbx = 32
    // loop:
    0x48, 0xC7, 0xC6, 0x00, 0x00, 0x40, 0x00, // mov rsi, 0x400000
    0x48, 0xC7, 0xC7, 0x00, 0x00, 0x42, 0x00, // mov rdi, 0x420000
    0xB9, 0x00, 0x20, 0x00, 0x00,             // mov ecx, 8192 (64 KiB)
    0xF3, 0x48, 0xA5,                         // rep movsq
    0x48, 0xC7, 0xC7, 0x00, 0x00, 0x44, 0x00, // mov rdi, 0x440000
    0xB9, 0x00, 0x20, 0x00, 0x00,             // mov ecx, 8192 (64 KiB)
    0xF3, 0x48, 0xAB,                         // rep stosq
    0x48, 0xFF, 0xCB,                         // dec rbx
    0x75, 0xD6,                               // jnz loop (-42)
    0xF4                                      // hlt
  };
  InitDefaultState(&S, CSM_TRUE);
  S.Regs[X86_RAX] = 0x0123456789ABCDEFULL;
  S.Regs[X86_RBX] = 32ULL;
  BENCH_RES rMemQ = RunBench("bench_rep_movsq_stosq_4MB", bMemQ, sizeof(bMemQ), &S, 50000000ULL, 100u);

  // Bench 2: 64 KiB x 16 CRC32C 64-bit checksum loop (1 MiB -> 131072 CRC32Q ops!)
  CSM_U8 bCrc[] = {
    // rsi = 0x400000, rcx = 8192 (64 KiB / 8), rdx = outer 16, eax = ~0
    // outer:
    0x48, 0xC7, 0xC6, 0x00, 0x00, 0x40, 0x00, // mov rsi, 0x400000
    0xB9, 0x00, 0x20, 0x00, 0x00,             // mov ecx, 8192
    // inner:
    0xF2, 0x48, 0x0F, 0x38, 0xF1, 0x06,       // crc32 rax, qword [rsi]
    0x48, 0x83, 0xC6, 0x08,                   // add rsi, 8
    0x48, 0xFF, 0xC9,                         // dec rcx
    0x75, 0xF1,                               // jnz inner (-15)
    0x48, 0xFF, 0xCA,                         // dec rdx
    0x75, 0xE0,                               // jnz outer (-32)
    0xF4                                      // hlt
  };
  InitDefaultState(&S, CSM_TRUE);
  S.Regs[X86_RAX] = 0xFFFFFFFFULL;
  S.Regs[X86_RDX] = 16ULL;
  BENCH_RES rCrc = RunBench("bench_crc32c_1MB", bCrc, sizeof(bCrc), &S, 50000000ULL, 50u);

  // Bench 3: SSSE3 + SSE4.1 pixel swizzle/blend/min-max/pack loop (65536 iters x 16B = 1 MiB)
  CSM_U8 bSse4[] = {
    // rcx = 65536
    // loop:
    0x66, 0x0F, 0x38, 0x00, 0xCA,             // pshufb xmm1, xmm2
    0x66, 0x0F, 0x38, 0x04, 0xCB,             // pmaddubsw xmm1, xmm3
    0x66, 0x0F, 0x38, 0x0B, 0xCC,             // pmulhrsw xmm1, xmm4
    0x66, 0x0F, 0x38, 0x3D, 0xCD,             // pmaxsd xmm1, xmm5
    0x66, 0x0F, 0x38, 0x10, 0xC1,             // pblendvb xmm0, xmm1 (<xmm0>)
    0x66, 0x0F, 0x3A, 0x0F, 0xC2, 0x05,       // palignr xmm0, xmm2, 5
    0x48, 0xFF, 0xC9,                         // dec rcx
    0x75, 0xDC,                               // jnz loop (-36)
    0xF4                                      // hlt
  };
  InitDefaultState(&S, CSM_TRUE);
  S.Regs[X86_RCX] = 65536ULL;
  BENCH_RES rSse4 = RunBench("bench_ssse3_sse41_blend_64K", bSse4, sizeof(bSse4), &S, 50000000ULL, 50u);

  // Bench 4: Bit-scan + POPCNT + SHLD hot loop (65536 iters)
  CSM_U8 bBits[] = {
    // rcx = 65536
    // loop:
    0xF3, 0x48, 0x0F, 0xB8, 0xD0,             // popcnt rdx, rax
    0x48, 0x0F, 0xA4, 0xD0, 0x07,             // shld rax, rdx, 7
    0x48, 0x0F, 0xBC, 0xD8,                   // bsf rbx, rax
    0x48, 0x01, 0xD8,                         // add rax, rbx
    0x48, 0xFF, 0xC9,                         // dec rcx
    0x75, 0xEA,                               // jnz loop (-22)
    0xF4                                      // hlt
  };
  InitDefaultState(&S, CSM_TRUE);
  S.Regs[X86_RAX] = 0x123456789ABCDEF1ULL;
  S.Regs[X86_RCX] = 65536ULL;
  BENCH_RES rBits = RunBench("bench_popcnt_shld_bsf_64K", bBits, sizeof(bBits), &S, 50000000ULL, 50u);

  printf("DIFF_SUMMARY pass=%llu fail=%llu jit_native_verified=%llu bail_verified=%llu\n",
         (unsigned long long)gPassCount, (unsigned long long)gFailCount,
         (unsigned long long)gJitNativeVerified, (unsigned long long)gBailVerified);
  BENCH_RES benches[5] = { rMemSmall, rMemQ, rCrc, rSse4, rBits };
  for (int i = 0; i < 5; i++) {
    printf("BENCH %s interp_ms=%.3f jit_ms=%.4f speedup=%.1fx digest=%016llx\n",
           benches[i].Name, benches[i].InterpMs, benches[i].JitMs, benches[i].Speedup,
           (unsigned long long)benches[i].Digest);
  }

  if (JsonOut) {
    FILE *F = fopen(JsonOut, "w");
    if (F) {
      fprintf(F, "{\n");
      fprintf(F, "  \"differential\": {\n");
      fprintf(F, "    \"passed\": %llu,\n", (unsigned long long)gPassCount);
      fprintf(F, "    \"failed\": %llu,\n", (unsigned long long)gFailCount);
      fprintf(F, "    \"jit_native_zero_bail_verified\": %llu,\n", (unsigned long long)gJitNativeVerified);
      fprintf(F, "    \"expected_bail_verified\": %llu\n", (unsigned long long)gBailVerified);
      fprintf(F, "  },\n");
      fprintf(F, "  \"benchmarks\": [\n");
      for (int i = 0; i < 5; i++) {
        fprintf(F, "    {\"name\": \"%s\", \"interp_ms\": %.4f, \"jit_ms\": %.5f, \"speedup\": %.2f, \"digest\": \"0x%016llx\"}%s\n",
                benches[i].Name, benches[i].InterpMs, benches[i].JitMs, benches[i].Speedup,
                (unsigned long long)benches[i].Digest, (i < 4) ? "," : "");
      }
      fprintf(F, "  ]\n");
      fprintf(F, "}\n");
      fclose(F);
    }
  }
  return (gFailCount == 0) ? 0 : 1;
}
'''


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--source", type=Path,
        default=Path(os.environ["MU_EXPORT"]) if os.environ.get("MU_EXPORT") else None,
        help="Exported Mu PC profile (or set MU_EXPORT)",
    )
    parser.add_argument(
        "--scratch", "--out-dir", "--work-dir", dest="scratch", type=Path,
        default=Path(os.environ["G7_SCRATCH_DIR"]) if os.environ.get("G7_SCRATCH_DIR") else None,
        help="Private scratch output directory (defaults to a fresh temp directory)",
    )
    args = parser.parse_args()
    if args.source is None:
        parser.error("--source (or MU_EXPORT env var) is required")

    source = args.source.resolve()
    scratch = (args.scratch.resolve() if args.scratch is not None
               else Path(tempfile.mkdtemp(prefix="glass7-jit-sse4-")))
    scratch.mkdir(parents=True, exist_ok=True)

    overlay_root = scratch / "overlay_run"
    if overlay_root.exists():
        shutil.rmtree(overlay_root)

    # 1. Compose clean prepare.py --smp-jit --cpus 16 overlay (already includes jit-sse-neon.patch!)
    subprocess.run(
        [sys.executable, "-B", str(HERE / "prepare.py"),
         "--source", str(source), "--out", str(overlay_root),
         "--smp-jit", "--cpus", "16"],
        check=True,
    )
    overlay = overlay_root / "overlay"

    # 2. Apply jit-sse4-opt.patch cleanly on top of overlay
    subprocess.run(
        ["git", "apply", "--whitespace=error", str(PATCH_PATH)],
        cwd=overlay,
        check=True,
    )
    print(f"[ok] Applied {PATCH_PATH.name} cleanly onto {overlay}")

    # 3. Assemble host build tree (source CSM + patched overlay)
    host = scratch / "host_sse4"
    if host.exists():
        shutil.rmtree(host)
    shutil.copytree(source / "Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm", host)
    shutil.copytree(overlay, host, dirs_exist_ok=True)

    harness_c = scratch / "diff_jit_sse4.c"
    harness_c.write_text(HARNESS_C)
    harness_bin = scratch / "diff_jit_sse4"
    artifact_json = scratch / "jit_sse4_e2e.json"

    # 4. Strict -Wall -Wextra -Werror compile check of patched AuroraCsmJitA64.c!
    jit_obj = scratch / "AuroraCsmJitA64.o"
    subprocess.run(
        ["clang", "-O3", "-Wall", "-Wextra", "-Werror", "-DAURORA_CSM_HOST",
         "-I", str(host), "-c", str(host / "AuroraCsmJitA64.c"), "-o", str(jit_obj)],
        check=True,
    )
    print("[ok] AuroraCsmJitA64.c compiled cleanly under -Wall -Wextra -Werror")

    # 5. Link full host ARM64 JIT + interpreter differential verifier
    units = ["Core", "Mmu", "HwMmu", "Cpu", "SseFpu", "Devices", "NetPxe",
             "AudioUsb", "Storage", "Acpi", "Bios", "Uefi"]
    subprocess.run(
        ["clang", "-O3", "-DAURORA_CSM_HOST", "-I", str(host),
         *(str(host / f"AuroraCsm{u}.c") for u in units),
         str(jit_obj), str(harness_c), "-o", str(harness_bin)],
        check=True,
    )
    print(f"[ok] Built {harness_bin}")

    # 6. Execute differential & benchmark E2E suite
    res = subprocess.run([str(harness_bin), str(artifact_json)], check=True, text=True, capture_output=True)
    print(res.stdout, end="")
    if res.stderr:
        print(res.stderr, end="", file=sys.stderr)

    data = json.loads(artifact_json.read_text())
    assert data["differential"]["failed"] == 0, data
    assert data["differential"]["passed"] > 3000, data
    assert data["differential"]["jit_native_zero_bail_verified"] > 3000, data
    print(f"[ok] Verified artifact written to {artifact_json}")


if __name__ == "__main__":
    main()
