# Aurora x86-64 AArch64 JIT SSE/SSE2/SSE3 NEON Lowering — Failure Modes

Written before implementation per workspace testing discipline (`AGENTS.md`). Every failure mode listed here is explicitly defended in `jit-sse-neon.patch` and exercised by the differential JIT-vs-interpreter E2E verifier.

## 1. 16-XMM Register Pinning & AAPCS64 ABI Safety

1. **AAPCS64 callee-saved FP/SIMD corruption (`V8..V15`)**
   - *Failure*: Using `V8..V15` as scratch or pinned XMM registers without saving/restoring `D8..D15` in `TrampolineEntry`/`TrampolineExit` corrupts host C/UEFI caller registers.
   - *Mitigation*: Map `XMM0..XMM15` exclusively to caller-saved `V16..V31` (`JIT_NUM_PINNED_XMMS = 16u`, `JIT_XMM_VBASE = 16u`). Restrict ALL JIT scratch vector usage strictly to `V0..V7`.
2. **Incomplete `XMM8..XMM15` context sync on trampoline entry/exit**
   - *Failure*: Pinning `XMM8..XMM15` in `V24..V31` without loading/storing them at `Cpu->Xmm + {128, 160, 192, 224}` causes silent state loss across JIT bursts, interpreter fallbacks, FXSAVE/FXRSTOR, or context switches.
   - *Mitigation*: Add 4 `EmitLdpQOff` pairs in `TrampolineEntry` and 4 `EmitStpQOff` pairs in `TrampolineExit` at offsets `128, 160, 192, 224` (`imm7 = 8, 10, 12, 14`, well within `[-64, +63]`).
3. **Runtime stub / REP helper clobbering `V16..V31`**
   - *Failure*: `MaterializeFlagsStub`, `IndirectDispatchStub`, or `REP MOVS`/`REP STOS` bulk loops touching `V16..V31` would silently corrupt guest `XMM0..XMM15`.
   - *Mitigation*: Audited all stubs and REP helpers — `MaterializeFlagsStub` and `IndirectDispatchStub` use GPRs only; `REP STOS` uses `V0`; `REP MOVS` uses `V0..V1`.

## 2. Host (`FpcrModified == 0`) vs Bare-Metal J516c (`FpcrModified == 1`) FPCR Divergence

4. **`MINPS/MAXPS/MINPD/MAXPD/MINSS/MAXSS/MINSD/MAXSD` NaN and `±0.0` semantics**
   - *Failure*: Native ARM64 `FMIN`/`FMAX` with `FPCR.AH == 0` (macOS host EL0 `bench`) returns `-0.0` for `FMIN(-0.0, +0.0)` and propagates NaN even when `dst` is NaN and `src` is finite, whereas x86 (`(X < Y) ? X : Y` / `(X > Y) ? X : Y`) MUST return `src` (`Y`) whenever either operand is NaN or both are `±0.0` (and preserve `Y` bit-for-bit, including SNaN payloads).
   - *Mitigation*: Emit `FCMGT` + `BIF` (packed) or `FCMGT` + `BSL` + `INS lane 0` (scalar). `FCMGT` yields all-1s iff strictly ordered `Y > X` (min) or `X > Y` (max), and all-0s on NaN or `±0.0`, selecting `src` unmodified identically for both `FpcrModified == 0` and `FpcrModified == 1` with zero NZCV clobber.
5. **`SQRTPS/SQRTPD` and `RSQRTPS/RSQRTSS` negative-input default NaN sign bit**
   - *Failure*: `AuroraCsmSseFpu.c` returns x86 `-QNaN` (`0xFFC00000` / `0xFFF8000000000000`) for `sqrt(x < 0)`. ARM64 `FSQRT` returns `-QNaN` when `FPCR.AH == 1` (J516c), but returns `+QNaN` (`0x7FC00000` / `0x7FF8000000000000`) when `FPCR.AH == 0` (macOS host). `1.0f / sqrt(-1.0f)` then propagates the wrong sign bit.
   - *Mitigation*: When `!(E->Ctx && E->Ctx->FpcrModified)`, mask lanes with `FCMLT SrcV, #0.0` (false on `-0.0` and all NaNs) and `ORR` the sign bit after `FSQRT`. Zero overhead on J516c (`FpcrModified == 1`).
6. **`FPCR.NEP == 1` scalar upper-lane interaction**
   - *Failure*: Assuming a scalar FP op zeroes upper lanes when `FPCR.NEP == 1`, or assuming a scalar FP op preserves upper lanes when `FPCR.NEP == 0`.
   - *Mitigation*: Never rely on `FPCR.NEP` for upper-lane preservation: always compute scalar results in scratch `V0` and write lane 0 back via `EmitInsVecLane0` (`INS`), and use vector `Q=0` / `FMOV D` only where ARMv8 guarantees upper-64-bit zeroing independent of `FPCR.NEP`.
7. **`ADDSUBPS/ADDSUBPD` NaN sign-bit flip if lowered via negate + add**
   - *Failure*: Implementing `A[even] - B[even]` by flipping `B`'s sign bit (`EOR 0x80000000`) and executing `FADD` flips the sign bit of a NaN in `B`, diverging from `A - B`.
   - *Mitigation*: Compute both `V0 = FSUB(A, B)` and `V2 = FADD(A, B)` and blend even/odd lanes (`INS V0.D[1], V2.D[1]` for `PD`; `MOVI V3.2D, #0xFFFFFFFF00000000` + `BSL` for `PS`).
8. **`RCPPS/RCPSS` and `RSQRTPS/RSQRTSS` approximation mismatch**
   - *Failure*: Using ARM64 approximate `FRECPE`/`FRSQRTE` diverges bit-for-bit from `AuroraCsmSseFpu.c` (`1.0f / Y` and `1.0f / CsmSqrtF(Y)`).
   - *Mitigation*: Emit exact `FMOV #1.0` + `FDIV` (and exact `FSQRT` + `FDIV` for `RSQRT`).

## 3. Floating-Point Conversions & Predicates

9. **`CVTPD2DQ` (`F2 0F E6`) and `CVTTPD2DQ` (`66 0F E6`) boundary, rounding, and negative-overflow failures**
   - *Failure A*: Checking `D < 2^31` *before* rounding misses `D = 2147483647.5` under `CVTPD2DQ` (round-to-nearest-even produces `2147483648.0`, which overflows `int32` and MUST return `0x80000000`, whereas `CVTTPD2DQ` truncates to `2147483647` = `0x7FFFFFFF`).
   - *Failure B*: Using `XTN` instead of `SQXTN` after `FCVTZS.2D` turns negative overflows (`-2147483649.0` -> `0xFFFFFFFF7FFFFFFF`, `-Inf` -> `INT64_MIN` = `0x8000000000000000`) into `0x7FFFFFFF` or `0x00000000` instead of `0x80000000`.
   - *Failure C*: Ignoring `MXCSR.RC != 0` on `CVTPD2DQ` uses round-to-nearest-even when guest requested floor/ceil/trunc.
   - *Failure D*: Forgetting to zero upper 64 bits `[127:64]` of the destination XMM register.
   - *Mitigation*: Bail on `(Cpu->Mxcsr & 0x6000) != 0` for `CVTPD2DQ` (clearing `E->NzcvKind = NZCV_NONE`). Round first in FP (`FRINTN.2D` / `FRINTZ.2D`), test `2147483648.0 > R` via `FCMGT.2D` (rejects NaN, `+Inf`, and `R >= 2^31` including rounded `2147483647.5`), convert `FCVTZS.2D` + `SQXTN.2S` (saturates all `R <= -2^31` and `-Inf` to `0x80000000`), narrow mask via `XTN.2S`, and select against `MOVI V2.2S, #0x80, LSL #24` using `BSL.8B` (which guarantees upper 64 bits are zeroed).
10. **`CMPPS/CMPPD/CMPSS/CMPSD` predicate NaN/unordered errors & NZCV clobber**
    - *Failure*: Inverting `EQ`/`LT`/`LE` incorrectly on NaN, or using scalar `FCMP` which clobbers NZCV.
    - *Mitigation*: Implement all 8 predicates (`Imm & 7`) purely with NEON `FCMEQ`/`FCMGT`/`FCMGE`/`AND`/`NOT` (zero NZCV clobber):
      - `0 (EQ)`: `FCMEQ(A,B)`
      - `1 (LT)`: `FCMGT(B,A)`
      - `2 (LE)`: `FCMGE(B,A)`
      - `3 (UNORD)`: `NOT(FCMEQ(A,A) & FCMEQ(B,B))`
      - `4 (NEQ)`: `NOT(FCMEQ(A,B))`
      - `5 (NLT)`: `NOT(FCMGT(B,A))`
      - `6 (NLE)`: `NOT(FCMGE(B,A))`
      - `7 (ORD)`: `FCMEQ(A,A) & FCMEQ(B,B)`

## 4. Packed Integer Shifts, Packs, Shuffles & Register Aliasing

11. **Immediate shifts (`66 0F 71/72/73 ib`) edge counts `Imm == 0` and `Imm >= width` and `REX.R` contamination**
    - *Failure A*: Emitting ARM64 `USHR`/`SSHR`/`SHL` with `Imm == 0` or `Imm >= width` produces invalid/unallocated ARM64 encodings (`immh == 0` or out-of-range shift).
    - *Failure B*: Using `M.Reg` instead of `M.Reg & 7u` breaks `/2, /3, /4, /6, /7` when a redundant `REX.R` prefix is present.
    - *Failure C*: Not requiring `M.Mod == 3u` or accepting MMX (`Pfx == 0`).
    - *Mitigation*: Require `SsePfx == 0x66u && M.Mod == 3u`, dispatch on `Sub = M.Reg & 7u`, operate on `M.Rm`, emit no-op for `Imm == 0`, emit `EOR DstV, DstV, DstV` for logical/byte shifts with `Imm >= width`, and clamp arithmetic right shifts to `width - 1` (`15` for `PSRAW`, `31` for `PSRAD`).
12. **Variable shifts (`66 0F D1..D3, E1..E2, F1..F3`) unsigned 64-bit count truncation/sign bug**
    - *Failure*: Passing `Src.u64[0]` directly to ARM64 `USHL`/`SSHL` (which reads only signed `int8_t` low byte of each lane) causes counts like `128` (`0x80` = `-128`), `256` (`0x100` -> `0`), or `2^32 + 1` to wrap or reverse shift direction.
    - *Mitigation*: Extract full 64-bit `Src.u64[0]` via `FMOV X0, D(SrcV)`, unsigned-clamp `X0 = (X0 < 64) ? X0 : 64` via 64-bit `CMP X0, #64` + `CSEL LO` (clears `E->NzcvKind`), negate `X0 = -X0` for right shifts, duplicate with `DUP V0.<T>, W0/X0`, then emit `USHL`/`SSHL`.
13. **`DstV == SrcV` register aliasing hazards**
    - *Failure*: Multi-instruction lowerings (`PACKSSWB/PACKUSWB/PACKSSDW`, `SHUFPS`, `PSHUFD/PSHUFLW/PSHUFHW`, `PMULHW/PMULHUW/PMADDWD/PMULUDQ`, `HSUBPS/PD`, `ADDSUBPS/PD`, `PSADBW`) corrupt source lanes if `DstV` is written before all source lanes are read.
    - *Mitigation*: Never overwrite `DstV` until all reads of `DstV` and `SrcV` are complete — build into scratch `V0..V3` whenever `DstV == SrcV` (or unconditionally when writing scratch first costs 0–1 extra instructions).
14. **`PACKUSWB` (`66 0F 67`) signed-vs-unsigned saturation bug**
    - *Failure*: Using `UQXTN` treats negative `int16_t` inputs (e.g. `-1 = 0xFFFF`) as unsigned `65535` and saturates to `255` instead of `0`.
    - *Mitigation*: Use `SQXTUN` + `SQXTUN2` (signed source -> unsigned `[0, 255]` destination), matching `SatU8(A.S16[I])`.

## 5. Decoding, Prefix Precedence, `#UD`, Alignment, Memory, Flags & Prescan

15. **MMX (`Pfx == 0`) accidentally lowered as XMM**
    - *Failure*: Accepting `SsePfx == 0x00u` on packed integer opcodes (`60..6D`, `70..76`, `C4`, `C5`, `D1..FE`) modifies `XMM` instead of `MM0..MM7` (x87 FPU registers).
    - *Mitigation*: Compute `SsePfx = (RepPrefix != 0u) ? RepPrefix : (Has66 ? 0x66u : 0u)` matching `AuroraCsmCpu.c`, and strictly require `SsePfx == 0x66u` (or exact allowed prefix set) for every SSE2/SSE3 integer opcode; return `JIT_INSN_UNSUP` for MMX.
16. **RIP-relative addressing with `imm8` (`0F 70, C2, C4, C6`) off-by-one**
    - *Failure*: Computing `NextRip = MaskRip(E->Is64, CurRip + Pos)` before consuming the trailing `imm8` shifts RIP-relative addresses by `-1` byte.
    - *Mitigation*: Always check `Pos < MaxLen` and consume `Imm = Code[Pos++]` *before* computing `NextRip` for `0F 70, C2, C4, C6`.
17. **Illegal `Mod == 3` / `Mod != 3` `#UD` encodings not bailing**
    - *Failure*: Translating `#UD` forms (`66 0F 12/16` with `Mod==3`; `00/66 0F 13/17/2B` and `F2 0F F0` with `Mod==3`; `00/66 0F 50`, `66 0F D7`, `66 0F C5`, `66 0F 71/72/73` with `Mod!=3`; invalid `/r` subopcodes on `71/72/73`; invalid prefixes `F2 0F 16`, `66/F2 0F 52/53`, `00/F3 0F 7C/7D/D0`, `00 0F E6`) instead of letting the interpreter raise `#UD`.
    - *Mitigation*: Explicitly check exact `SsePfx`, `M.Mod`, and `Sub` preconditions and return `JIT_INSN_UNSUP` on any invalid combination.
18. **Incorrect 16B alignment checks**
    - *Failure A*: Checking 16B alignment on 8-byte (`MOVLPS/LPD/HPS/HPD`, `MOVDDUP`, `CVTDQ2PD`, `MINSD/MAXSD/CMPSD`), 4-byte (`MINSS/MAXSS/CMPSS/RCPSS/RSQRTSS`), 2-byte (`PINSRW`), or unaligned 16-byte (`LDDQU`) memory ops causes unnecessary interpreter bailouts or false `#GP(0)`.
    - *Failure B*: Omitting `EmitBailIfUnaligned(E, A64_X5, 16u)` on aligned 128-bit SSE/SSE2/SSE3 memory ops (`MOVNTPS/PD`, `MOVSLDUP/SHDUP`, `MINPS/PD`, `MAXPS/PD`, `CMPPS/PD`, `SHUFPS/PD`, `PSHUF*`, `CVTPD2DQ/CVTTPD2DQ`, `SQRTPS/PD`, `RCPPS`, `RSQRTPS`, `ADDSUBPS/PD`, `HADDPS/PD`, `HSUBPS/PD`, all packed-int 128-bit mem ops) skips `#GP(0)` bailout.
    - *Mitigation*: Apply `EmitBailIfUnaligned(E, A64_X5, 16u)` if and only if the opcode is a 128-bit aligned memory operation.
19. **HW-MMU fault atomicity, `RecordHwExSite`, and TSO barriers**
    - *Failure A*: Emitting raw memory loads/stores against `A64_X5` skips `RecordHwExSite(E, E->Pos)` and causes an unrecovered EL1 Data Abort under HW-MMU.
    - *Failure B*: Mutating `DstV` or a guest GPR before a memory load/store or MXCSR/alignment check can fault breaks exact restartability.
    - *Failure C*: Missing `if (!E->TsoActive) EmitDmbIshLd(E)` after loads or `EmitDmbIshSt(E)` before stores breaks x86 TSO memory ordering on non-TSO hosts.
    - *Mitigation*: Use exclusively `EmitLdrQ/D/S`, `EmitStrQ/D/S`, `EmitHostLoad`, `EmitHostStore` (all record HW-MMU ExTable entries and clear `MemCache.HasStoreVal`), perform all checks and loads into scratch before mutating any guest register, and emit TSO barriers whenever `!E->TsoActive`.
20. **Stale `VirtCc`, `MemCache`, or `E->NzcvKind` after GPR writes or `CMP`/`TST`**
    - *Failure A*: Writing GPRs directly for `MOVMSKPS/PD`, `PMOVMSKB`, `PEXTRW` without calling `EmitStoreGpr` leaves stale `VirtCc` or `MemCache` references to that GPR.
    - *Failure B*: Emitting `TST`/`CMP` (e.g. `CVTPD2DQ` MXCSR check, variable-shift clamping) without clearing `E->NzcvKind = NZCV_NONE` corrupts subsequent fused `Jcc`/`CMOVcc`/`SETcc`.
    - *Mitigation*: Always write GPRs through `EmitStoreGpr(E, A64_X3, M.Reg, 4u, HasRex)` (which invokes `JitBeforeWriteX86Gpr` and zero-extends 32->64 bits), and ensure every flag-setting instruction clears `E->NzcvKind = NZCV_NONE`.
21. **`JitPrescanFlagLiveness` desynchronization / unsound dead-flag elimination**
    - *Failure A*: `JitPrescanFlagLiveness` breaking early on `F2`/`F3` `0F` instructions degrades dead-flag elimination across SSE scalar/SSE3 blocks.
    - *Failure B*: `JitPrescanFlagLiveness` miscomputing instruction length (e.g., forgetting `imm8` on `70/71/72/73/C2/C4/C5/C6`) or accepting an encoding that `JitTranslateOne` rejects causes subsequent instructions to get wrong `LiveAfter` masks and falsely eliminate live flags.
    - *Failure C*: Not marking `Rd = X86_FLAGS_OSZAPC` on instructions that can bail at runtime (`Mod != 3u`, plus `F2 0F E6` `CVTPD2DQ` and `66 0F 5B` `CVTPS2DQ` MXCSR checks) can drop live flags before a bailout.
    - *Mitigation*: Mirror exact `(Op2, SsePfx, Mod, Sub, imm8)` acceptance and length decoding in `JitPrescanFlagLiveness`, reject `Rep != 0u` on non-SSE `0F` opcodes, and conservatively set `Rd = X86_FLAGS_OSZAPC` on every memory operand and MXCSR-checked conversion.
22. **Freestanding UEFI build & `-Werror` hygiene**
    - *Failure*: Using libc headers, non-C11 constructs, unused helpers, or tautological comparisons breaks freestanding Project Mu UEFI / host clang builds.
    - *Mitigation*: Pure freestanding C11 using only existing `CSM_*` types and `Emit*` helpers; verify clean compilation under both `-Wall -Wextra -Werror` (differential harness) and `build_host.py`.
23. **Dead-flag prescan overshoot past `JIT_MAX_INSNS_PER_BLOCK` or stage-buffer limit on long SSE superblocks**
    - *Failure*: Expanding `JitPrescanFlagLiveness` to scan through all SSE/SSE2/SSE3 instructions enables 40–64 instruction superblocks after diamond/side-exit extensions. If `JitPrescanFlagLiveness` scans up to `JIT_MAX_INSNS_PER_BLOCK` instructions starting from `ScanBaseInsn > 0` (past the block's `JIT_MAX_INSNS_PER_BLOCK` cutoff) or past the remaining `StageBuf` headroom, an earlier flag-writing instruction can receive `LiveFlags = 0` from a killing instruction beyond the cutoff, and the block loop terminates before reaching that killer, exiting with corrupted `RFLAGS`.
    - *Mitigation*: Pass an explicit `MaxInsns` cap to `JitPrescanFlagLiveness` bounded by both `JIT_MAX_INSNS_PER_BLOCK - BaseInsn` and remaining `StageBuf` headroom (`RemWords / 20u`), and require `Em->Pos + 1024u + Reserved < Em->Cap` for `UsePrescan`.
