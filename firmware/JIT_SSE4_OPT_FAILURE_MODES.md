# Aurora x86-64 AArch64 JIT SSSE3 / SSE4.1 / SSE4.2 & Hot-Loop Optimizer — Failure Modes

Written before implementation per workspace testing discipline (`AGENTS.md`). Every failure mode documented here is explicitly defended in `jit-sse4-opt.patch` (stacked cleanly on top of `jit-sse-neon.patch` in a `prepare.py --smp-jit --cpus 16` overlay) and verified by the compiled host JIT-vs-interpreter differential E2E suite (`verify_jit_sse4.py`).

## 1. Interpreter-vs-JIT CPUID Feature Parity

1. **Advertising CPUID feature bits without 100% interpreter coverage (`#UD` BSOD on page-crossing / bailout)**
   - *Failure*: If CPUID leaf `0x00000001` ECX advertises `SSSE3` (bit 9), `CX16` (bit 13), `SSE4.1` (bit 19), `SSE4.2` (bit 20), or `POPCNT` (bit 23) while the interpreter lacks any opcode in those sets, any page-crossing fetch, TLB miss, MMIO access, unaligned load, or `#NM` fallback causes an unexpected `#UD` BSOD in Windows.
   - *Audit & Mitigation*: Verified prior to JIT coding that:
     - `AuroraCsmMmu.c` (`CsmCpuid` leaf 1 ECX) already advertises `(1<<0) SSE3 | (1<<9) SSSE3 | (1<<13) CX16 | (1<<19) SSE4.1 | (1<<20) SSE4.2 | (1<<23) POPCNT`.
     - `AuroraCsmSseFpu.c` (`SseExec0F38`, `SseExec0F3A`) already implements 100% of SSSE3, SSE4.1, and SSE4.2 SIMD instructions (including `PCMPESTRM/I`, `PCMPISTRM/I`, `PHMINPOSUW`, `MPSADBW`, `PACKUSDW`, `MOVNTDQA`, `PTEST`, `PMOVSX*`, `PMOVZX*`, `DPPS`, `DPPD`, `ROUND*`, `BLEND*`, `PEXTR*`, `PINSR*`, `INSERTPS`, `EXTRACTPS`, `PCMPGTQ`).
     - `AuroraCsmCpu.c` (`Exec0FOpcode`) already implements `CRC32` (`F2 0F 38 F0/F1`), `POPCNT` (`F3 0F B8`), `BSF/BSR` (`0F BC/BD`), `BT/BTS/BTR/BTC` (`0F A3/AB/B3/BB/BA`), `SHLD/SHRD` (`0F A4/A5/AC/AD`), `XADD` (`0F C0/C1`), `CMPXCHG16B` (`0F C7 /1`), and `REP MOVS/STOS`.
     - Every instruction JIT-lowered in `jit-sse4-opt.patch` therefore has a 1:1 bit-exact interpreter counterpart for any bailout or page-crossing instruction, while non-JIT'd rare forms (MMX `Pfx == 0`, `PCMP*STR*`, `MPSADBW`, `PHMINPOSUW`, 16-bit `SHLD/SHRD/BT*/BSF/BSR`) fall back cleanly to the interpreter.
2. **Incorrect `CR0.TS` (`E->SseReady`) gating on non-SIMD SSE4.2 / bit instructions**
   - *Failure*: Gating `CRC32` (`F2 0F 38 F0/F1`) or `POPCNT` (`F3 0F B8`) on `E->SseReady` causes needless interpreter bailouts when `CR0.TS == 1`, or worse, incorrectly emitting `#NM` when `CRC32`/`POPCNT` are integer instructions that never trap on `CR0.TS`. Conversely, failing to gate SSSE3/SSE4.1/SSE4.2 XMM instructions (`0F 38` / `0F 3A`) on `E->SseReady` would bypass Windows lazy FPU/SSE `#NM` traps.
   - *Mitigation*: Dispatch `CRC32` and `POPCNT` outside the `E->SseReady` block (matching `AuroraCsmCpu.c`), while keeping all `66 0F 38` / `66 0F 3A` XMM instructions strictly gated on `E->SseReady && !HasLock`.
3. **Prefix precedence mismatch (`F2`/`F3` + `66` on `CRC32`, `POPCNT`, and SIMD `0F 38`/`0F 3A`)**
   - *Failure A*: Folding `F2 66 0F 38 F1` (`CRC32 r32, r/m16`) into `SsePfx = 0xF2` and dropping `Has66` loses the 16-bit operand size (`CRC32CH` vs `CRC32CW`).
   - *Failure B*: Rejecting `F3 66 0F B8` (`POPCNT r16, r/m16`) or accepting `F3 66 0F 38 00` as valid `PSHUFB` diverges from `AuroraCsmCpu.c` (`Pfx = Rep ? Rep : (Has66 ? 0x66 : 0)`).
   - *Failure C*: Accepting `SsePfx == 0x00` (MMX) on SSSE3 opcodes (`0F 38 00..0B, 1C..1E`, `0F 3A 0F`) corrupts XMM registers instead of MMX/x87 state.
   - *Mitigation*: Dispatch `CRC32` (`RepPrefix == 0xF2 && (Op3 == 0xF0 || Op3 == 0xF1)`) and `POPCNT` (`RepPrefix == 0xF3 && Op2 == 0xB8`) using `ResolveOpSize(E->Is64, Rex, Has66)` *before* `SsePfx`-based SIMD dispatch; strictly require `SsePfx == 0x66` for all JIT-lowered SSSE3/SSE4.1/SSE4.2 XMM opcodes.

## 2. Exact SSSE3 Edge Semantics

4. **`PSHUFB` (`66 0F 38 00`) control bytes in `0x10..0x7F` zeroed by bare ARM64 `TBL`**
   - *Failure*: ARM64 `TBL Vd.16B, {Vn.16B}, Vm.16B` zeroes any lane whose index is `>= 16` (including `0x10..0x7F`), whereas x86 `PSHUFB` ONLY zeroes when bit 7 is set (`>= 0x80`) and masks bits `[3:0]` for `0x00..0x7F` (`A.U8[B & 0x0F]`).
   - *Mitigation*: Emit `MOVI V0.16B, #0x8F` + `AND V0.16B, SrcV.16B, V0.16B` before `TBL DstV.16B, {DstV.16B}, V0.16B`. Bytes `0x00..0x7F` map to `0x00..0x0F` (valid table lookup) and bytes `0x80..0xFF` map to `0x80..0x8F` (`>= 16`, unconditionally zeroed by `TBL`). Safe when `DstV == SrcV`.
5. **`PMADDUBSW` (`66 0F 38 04`) unsigned×signed overflow and signed-int16 saturation**
   - *Failure*: Treating both operands as signed (or both unsigned) corrupts products for `A.U8 >= 128` or `B.S8 < 0`; using wrapping `ADD.8H` instead of saturating `SQADD.8H` fails on `255 * (-128) + 255 * (-128) = -65280` (must saturate to `-32768`) and `255 * 127 + 255 * 127 = +64770` (must saturate to `+32767`).
   - *Mitigation*: Note every individual product `u8 * s8` lies in `[-32640, +32385]`, which fits strictly inside `int16_t` (`[-32768, +32767]`) without overflow. Zero-extend `Dst` bytes via `UXTL`/`UXTL2` (`USHLL #0`), sign-extend `Src` bytes via `SXTL`/`SXTL2` (`SSHLL #0`), multiply in `int16` (`MUL.8H`), deinterleave even/odd products (`UZP1.8H`/`UZP2.8H`), and sum with `SQADD.8H`. Safe when `DstV == SrcV`.
6. **`PMULHRSW` (`66 0F 38 0B`) `(-32768) * (-32768)` divergence with ARM64 `SQRDMULH`**
   - *Failure*: ARM64 `SQRDMULH.8H` saturates `(-32768) * (-32768)` to `+32767` (`0x7FFF`), whereas x86 `PMULHRSW` computes `(((int32)(-32768) * (-32768) >> 14) + 1) >> 1 = 0x8000` (`-32768`, non-saturating low 16 bits).
   - *Mitigation*: Emit `SMULL.4S` + `SMULL2.4S` followed by non-saturating rounding narrow `RSHRN.4H #15` + `RSHRN2.8H #15`. Mathematically equivalent to `((x >> 14) + 1) >> 1` for all `2^32` `(s16, s16)` pairs including `(-32768, -32768) -> 0x8000`.
7. **`PSIGNB/W/D` (`66 0F 38 08..0A`) `INT_MIN` negation and zero-masking**
   - *Failure*: Using saturating `SQNEG` turns `-(-128)` into `+127` instead of wrapping `-128` (`0x80`), or forgetting the `Src == 0 -> 0` case when `Dst != 0`.
   - *Mitigation*: Compute `CMLT V0, SrcV, #0`, `CMEQ V2, SrcV, #0`, wrapping `NEG V3, DstV`, `BSL V0, V3, DstV`, and `BIC DstV, V0, V2`.
8. **`PALIGNR` (`66 0F 3A 0F ib`) `imm8 >= 16`, `imm8 >= 32`, operand order, and memory fault preservation**
   - *Failure A*: Passing `Imm >= 16` into ARM64 `EXT` (4-bit immediate) wraps `Imm & 15` instead of shifting zeros in from the top (`16..31`) or zeroing the entire register (`>= 32`).
   - *Failure B*: Reversing `EXT` operand order (`EXT Dst, Dst, Src, #Imm` instead of `EXT Dst, Src, Dst, #Imm`) puts `Dst` in the low 16 bytes instead of `[Dst:Src] >> (8 * Imm)`.
   - *Failure C*: Skipping memory load/alignment check when `Imm == 16` or `Imm >= 32` suppresses `#PF`/`#GP` faults on bad memory operands.
   - *Failure D*: Computing RIP-relative `NextRip` before consuming `imm8` shifts RIP-relative addresses by `-1`.
   - *Mitigation*: Always consume `Imm` before `NextRip` and load `SrcV` (with 16B alignment check) before branching on `Imm`: `0 -> MOV Dst, Src`; `1..15 -> EXT Dst, Src, Dst, #Imm`; `16 -> no-op`; `17..31 -> MOVI V0, #0; EXT Dst, Dst, V0, #(Imm - 16)`; `>= 32 -> MOVI Dst, #0`.

## 3. Exact SSE4.1 & SSE4.2 SIMD Edge Semantics

9. **`ROUNDPS/PD/SS/SD` (`66 0F 3A 08..0B ib`) MXCSR rounding mode, scalar upper lanes, and SNaN**
   - *Failure A*: Ignoring `Imm[2]` (`Imm & 4`, use `MXCSR.RC`) uses `Imm[1:0]` when `MXCSR.RC` overrides it, or hardcoding `FRINTN` fails when guest `MXCSR.RC != 0`.
   - *Failure B*: Using scalar `FRINT*` directly into `DstV` breaks upper-lane preservation when `FPCR.NEP == 0` vs `1`.
   - *Failure C*: Checking 16-byte alignment on `ROUNDSS` (4B mem) or `ROUNDSD` (8B mem) causes false alignment bailouts.
   - *Failure D (Interpreter SNaN nuance)*: In `AuroraCsmSseFpu.c`, `CsmRoundWithRcD(double)` returns raw SNaN without setting quiet bit 51, whereas real x86 hardware and ARM64 `FRINT*` quiet SNaN to QNaN (`ROUNDPS/SS` already quiet via float->double->float cast). All finite values, `±0.0`, `±Inf`, ties-to-even (`±0.5, ±1.5`), and all `±QNaN` payloads match bit-for-bit.
   - *Mitigation*: When `(Imm & 4) != 0`, check `(Cpu->Mxcsr & 0x6000) != 0` and bail to interpreter if non-zero (clearing `E->NzcvKind = NZCV_NONE`, and setting `Rd = X86_FLAGS_OSZAPC` in `JitPrescanFlagLiveness`); otherwise map `Rc = Imm & 3` directly to `FRINTN`/`FRINTM`/`FRINTP`/`FRINTZ`. Scalar forms compute into `V0` and write lane 0 via `EmitInsVecLane0`.
10. **`PTEST` (`66 0F 38 17`) ZF/CF exact logic, clearing AF/OF/PF/SF, and lazy flag synchronization**
    - *Failure A*: Confusing `CF` (`(~Dst & Src) == 0`) with `(Dst & ~Src) == 0`, or forgetting to clear `OF/SF/AF/PF = 0`, or failing to clear deferred `Ctx->CcOp` (`EmitMarkFlagsClean`) so a later `MaterializeFlagsStub` overwrites `PTEST`'s flags.
    - *Failure B*: Using 64-bit `ORR` reduction without checking all 128 bits, or omitting `PTEST` from `JitPrescanFlagLiveness` (`Wr = X86_FLAGS_OSZAPC`).
    - *Mitigation*: Emit `AND V0.16B, DstV, SrcV` (`A & B`), `BIC V2.16B, SrcV, DstV` (`B & ~A`), `UMAXP V0.4S, V0, V2`, extract `X0 = V0.D[0]` (zero iff `A & B == 0`) and `X1 = V0.D[1]` (zero iff `~A & B == 0`), clear `X86_FLAGS_OSZAPC` in `X23`, insert `ZF = (X0 == 0)` at bit 6 and `CF = (X1 == 0)` at bit 0, call `EmitMarkFlagsClean(E)`, and set `E->NzcvKind = NZCV_NONE`.
11. **`DPPS` / `DPPD` (`66 0F 3A 40/41 ib`) mask bits `[7:4]` & `[3:0]`, `-0.0`, NaN isolation, and summation order**
    - *Failure A*: Multiplying and summing all lanes before applying `Imm[7:4]` allows a masked-out `Inf * 0.0` or `NaN` lane to poison the dot product.
    - *Failure B*: Using pairwise tree reduction `(p0+p1)+(p2+p3)` or omitting the initial `+0.0` accumulator produces wrong `-0.0` signs (`(-0.0) + (-0.0) = -0.0` vs `+0.0 + (-0.0) + (-0.0) = +0.0`) and 1-ULP rounding divergence against `AuroraCsmSseFpu.c`'s sequential left-fold `Sum = 0.0; for (i) if (mask) Sum += a[i]*b[i]`.
    - *Failure C*: Relying on scalar `FMOV` to zero disabled output lanes breaks under `FPCR.NEP == 1`.
    - *Mitigation*: Compute `FMUL V0, DstV, SrcV`, initialize `S2/D2 = +0.0` via `FMOV S2, WZR` / `FMOV D2, XZR`, sequentially `FADD` ONLY lanes enabled in `Imm[7:4]` in index order `0..3` (`0..1`), then write enabled lanes in `Imm[3:0]` and zero disabled lanes via `MOVI DstV.16B, #0` + `INS` (or `DUP` when all output bits are set).
12. **`PMOVSX*` / `PMOVZX*` (`66 0F 38 20..25, 30..35`) partial memory widths and false 16B alignment**
    - *Failure*: Reading 16 bytes (or enforcing 16B alignment) on `PMOVSX/ZX` memory operands faults past the end of a page or triggers bogus alignment bailouts. Exact widths are: `BW/WD/DQ = 8B`, `BD/WQ = 4B`, `BQ = 2B`.
    - *Mitigation*: Load exact `2/4/8` bytes with NO 16-byte alignment check (`EmitHostLoad(2)` + `FMOV S1, W3` for `BQ`, `EmitLdrS` for `BD/WQ`, `EmitLdrD` for `BW/WD/DQ`), then chain `SXTL`/`UXTL` (`SSHLL/USHLL #0`).
13. **`PBLENDVB`/`BLENDVPS`/`BLENDVPD` aliasing with implicit `XMM0` mask (`V16`)**
    - *Failure*: Overwriting `DstV` before reading the sign-bit mask from `XMM0` (`V16`) corrupts the blend when `Dst == XMM0`.
    - *Mitigation*: Extract the full-lane sign mask into scratch `V0` (`SSHR V0.{16B,4S,2D}, V16, #{7,31,63}`) FIRST, then emit `BIT DstV.16B, SrcV.16B, V0.16B`.
14. **`PEXTRB/W/D/Q`, `EXTRACTPS`, `PINSRB/D/Q`, `INSERTPS` operand direction, REX.W, and register zero-extension**
    - *Failure A*: Swapping `M.Reg` and `M.Rm` on `PEXTR*`/`EXTRACTPS` (where `M.Reg` is the *source* XMM and `M.Rm` is the *destination* GPR/mem!).
    - *Failure B*: Passing `Size = 1` or `2` to `EmitStoreGpr` on `PEXTRB`/`PEXTRW` reg destination fails to zero-extend bits `[63:8]`/`[63:16]` and erroneously writes `AH..BH` when `M.Rm in 4..7 && !HasRex` (whereas x86 `PEXTRB/W r32/r64, xmm, imm8` ALWAYS zero-extends to 32/64 bits). Same hazard for `PINSRB` reg source (reads low 8 bits of `r32`, never `AH..BH`).
    - *Failure C*: Letting `REX.W` widen `EXTRACTPS` to 64-bit (always 32-bit, unlike `PEXTRD/Q` and `PINSRD/Q`).
    - *Failure D*: Using `Imm[7:6]` as source lane on `INSERTPS xmm, m32, imm8` (memory form ALWAYS uses lane 0 of the 4-byte load!).
    - *Mitigation*: Explicitly match every width, `REX.W` rule, `M.Mod == 3` vs mem rule, and zero-mask ordering (`INSERTPS` inserts first, then zeroes `Imm[3:0]`).
15. **`MOVNTDQA` (`66 0F 38 2A`) register form (`Mod == 3` `#UD`)**
    - *Failure*: Lowering `Mod == 3` instead of rejecting it masks `#UD`.
    - *Mitigation*: Require `M.Mod != 3` (return `JIT_INSN_UNSUP` otherwise) and enforce 16-byte alignment (`EmitBailIfUnaligned(E, A64_X5, 16u)`).

## 4. SSE4.2, Bit-Ops, Atomics & Hot-Loop String Operations

16. **`CRC32` (`F2 0F 38 F0/F1`) polynomial, width selection, high-byte regs, and 32->64 zero-extension**
    - *Failure A*: Using IEEE 802.3 `CRC32B/H/W/X` (`0x04C11DB7`) instead of Castagnoli `CRC32CB/H/W/X` (`0x1EDC6F41` / bit-reversed `0x82F63B78`).
    - *Failure B*: Writing only 16 bits or preserving upper 32 bits of the destination GPR (x86 `CRC32` always zero-extends the 32-bit CRC into the full 32/64-bit destination register, even for `r64, r/m64` and `r32, r/m16`).
    - *Failure C*: Mishandling `AH/CH/DH/BH` vs `SPL/BPL/SIL/DIL` on `F2 0F 38 F0` (`r/m8`) when `HasRex` is false vs true.
    - *Mitigation*: Use `CRC32CB/CH/CW/CX` (`0x1AC05000 / 5400 / 5800 / 0x9AC05C00`), read source via `EmitLoadGpr(..., SrcSize, HasRex)` (handles `AH..BH`), read `Dst` 32-bit CRC, write via `EmitStoreGpr(..., 4u, HasRex)` (zero-extends to 64-bit). Zero flag/NZCV side effects.
17. **`POPCNT` (`F3 0F B8`) exact flags and 16-bit upper-bit contamination**
    - *Failure A*: Leaving stale upper bits in `X0` before `FMOV D0, X0; CNT V0.8B; ADDV B0, V0.8B` inflates popcount for 16-bit/32-bit inputs.
    - *Failure B*: Forgetting to clear `CF = OF = SF = AF = PF = 0`, setting `ZF` from `Dst` width instead of masked `Src == 0`, or forgetting `EmitMarkFlagsClean(E)`.
    - *Mitigation*: `EmitLoadGpr`/`EmitHostLoad` zero-extend `16/32/64`-bit sources into full `X0`; `FMOV D0, X0; CNT V0.8B, V0.8B; ADDV B0, V0.8B; UMOV W3, V0.B[0]`; write via `EmitStoreGpr(..., OpSize, HasRex)`; clear `X86_FLAGS_OSZAPC` in `X23`, set `ZF = (W3 == 0)`, call `EmitMarkFlagsClean(E)`, set `E->NzcvKind = NZCV_NONE`.
18. **`BSF` / `BSR` (`0F BC/BD`) zero-input dest-unchanged + `ZF=1` & `TZCNT`/`LZCNT` (`F3`) exclusion**
    - *Failure A*: Clobbering destination register (or zeroing its upper 32 bits in 64-bit mode!) when `Src == 0` instead of leaving `Dst` completely unchanged and setting `ZF = 1`.
    - *Failure B*: Clearing non-ZF flags (`CF/OF/SF/AF/PF`) or accepting `F3 0F BC/BD` (`TZCNT`/`LZCNT`, which writes `Bits` and sets `CF=1, ZF=0` on zero!) as `BSF`/`BSR`.
    - *Mitigation*: Guard `RepPrefix == 0u`; flush prior lazy flags via `EmitEnsureFlagsClean(E)`, update ONLY `X23.ZF`, and `CBZ` over `EmitStoreGpr` when `Src == 0`.
19. **`SHLD` / `SHRD` (`0F A4/A5/AC/AD`) `Cnt == 0` no-op, `Cnt == 1` vs `Cnt > 1` `OF`, `CL` aliasing, and `AF=0`**
    - *Failure A*: Modifying flags (`CF/ZF/SF/PF/AF/OF`) when `(Cnt & Mask) == 0` (must be a complete flag no-op while still faulting on bad memory read).
    - *Failure B*: Overwriting `OF` when `Cnt > 1` (`AuroraCsmCpu.c` preserves `OF` for `Cnt > 1` and sets `OF = (Res ^ Dst) >> (Width - 1)` only for `Cnt == 1`) or forgetting to clear `AF = 0`.
    - *Failure C*: Clobbering `Cnt` in `X2` inside `EmitUpdatePf(E, A64_X3)` before testing `Cnt == 1` for `OF`, or reading `RCX` after `EmitStoreGpr` overwrites `RCX` in `SHLD RCX, RDX, CL`.
    - *Failure D*: Emitting invalid `EXTR` shift (`0` or `>= Width`) or mismatching `16`-bit wrap when `Cnt >= 16`.
    - *Mitigation*: Bail 16-bit (`Has66 && !RexW`) cleanly to interpreter. For 32/64-bit imm8: compile-time `Cnt == 0` does optional read-only EA/load + no-op; `1 <= Cnt < Width` uses 1-insn `EXTR`; `Cnt > 1` preserves `OF` (materializing prior lazy flags if `OF` is live). For 32/64-bit `CL`: `EmitEnsureFlagsClean(E)` before `CBZ Cnt, Skip`, save `Cnt` in `X2` before storing `Dst`, compute `OF` on `Cnt == 1` BEFORE `EmitUpdatePf(E, A64_X3)`.
20. **`XADD` (`0F C0/C1`) 8-bit `AH..BH` / `LOCK` alignment & `Rm == Reg` order**
    - *Failure*: Omitting 8-bit `0F C0`, or running `EmitBailIfUnaligned(1)` / mishandling `AH..BH` when `!HasRex`.
    - *Mitigation*: Support `0F C0` (`Size = 1`, `SzCode = 0`, no alignment bailout) alongside `0F C1`, matching `AuroraCsmCpu.c`'s exact `WriteRm(Sum)` then `SetGpr(Reg, OldDst)` order and `LDAXRB/STLXRB` atomicity under `LOCK`.
21. **`CMPXCHG16B` (`0F C7 /1`) 16-byte alignment `#GP`, `CASPAL` register-pair encoding, and mismatch write-permission check**
    - *Failure A*: Skipping `EmitBailIfUnaligned(E, A64_X5, 16u)` misses `#GP(0)` on misaligned `m128` (required by Intel SDM & Win7 x64 `ntoskrnl`).
    - *Failure B*: Mis-encoding ARMv8.1 LSE `CASPAL` (`0x4860FC00 | (Rs<<16) | (Rn<<5) | Rt` where `Rs` is the even compare pair `(X0,X1)` and `Rt` is the even swap pair `(X2,X3)`), or omitting `RecordHwExSite(E, E->Pos)` under HW MMU.
    - *Failure C*: Leaving `RAX/RDX` corrupted on match or failing to load observed `(mem.lo, mem.hi)` on mismatch.
    - *Mitigation*: Check 16B alignment before `CASPAL`, record `HwExSite` and clear `MemCache.HasStoreVal` inside `EmitCaspal64`, execute single wait-free `CASPAL X0, X1, X2, X3, [X5]` (which atomically checks write permission even on mismatch via `AccType_ATOMICRW`), and branchlessly update `ZF` and `(RAX, RDX)` via `CSEL`.
22. **`REP MOVSB/W/D/Q` & `REP STOSB/W/D/Q` `DF=1`, overlapping `memmove`, and page-boundary fault restartability**
    - *Failure A*: Executing forward bulk copy when `RFLAGS.DF == 1` (bit 10) copies in the wrong direction.
    - *Failure B*: Using 64-byte unrolled NEON `LDP Q0,Q1; LDP Q2,Q3; STP Q0,Q1; STP Q2,Q3` when `0 < HostDst - HostSrc < 64` (e.g., `Dst = Src + 32` repeating-pattern overlap!) reads `[Src+32..Src+63]` before `[Dst..Dst+31]` is written, corrupting the forward byte-wise propagation! Similarly `Bulk16` requires unsigned `HostDst - HostSrc >= 16` and `Tail8` requires `>= 8` (for `ElemSize < 8`).
    - *Failure C*: Crossing a 4 KiB page boundary inside the bulk loop breaks exact `#PF` restartability because partial writes would already be committed while `RSI/RDI/RCX` are not updated until loop exit.
    - *Failure D*: Mutating `RSI/RDI` or faulting memory when `RCX == 0` (must be an architectural no-op).
    - *Mitigation*: Check `RCX == 0` first (no-op exit to `NextRip`); bail on `DF == 1`; clamp `ChunkCount = min(RCX, (4096 - SrcOff)>>Shift, (4096 - DstOff)>>Shift)` so the entire bulk copy stays strictly within ONE source 4 KiB page and ONE destination 4 KiB page (so iter 0 loads/stores fault before ANY memory or architectural register is mutated, and all subsequent iterations in the chunk cannot fault); guard `Bulk64` with unsigned `(HostDst - HostSrc) >= 64`, `Bulk16` with `>= 16`, `Tail8` with `>= 8`, falling back to exact element-by-element loop for tight positive overlaps; update exact `RSI/RDI/RCX` per completed page and loop to `CurRip` if `RCX > 0`.

## 5. `StageBuf`, Superblock Limits & `JitPrescanFlagLiveness` Soundness

23. **`JitPrescanFlagLiveness` desynchronization on `0F 38`/`0F 3A`/`POPCNT`/`SHLD`/`SHRD`/`BSF`/`BSR`/`BT*`/`XADD`/`CMPXCHG16B`**
    - *Failure A*: Rejecting `F2`/`F3` on `0F` when `!SseReady` stops prescan prematurely on `CRC32`/`POPCNT`.
    - *Failure B*: Miscomputing instruction length on `0F 38` (missing `Op3`), `0F 3A` (missing `Op3` + `imm8`), `0F A4/AC` (missing `imm8`), or `0F BA` (missing `imm8`) shifts all subsequent instruction offsets and produces garbage `LiveAfter` masks!
    - *Failure C*: Marking `SHLD/SHRD imm8` (`Cnt > 1`) as writing `OF` (it preserves `OF`!), or marking `SHLD/SHRD CL` as unconditionally writing flags (when `CL & Mask == 0`, it preserves ALL flags!), or forgetting `Rd = X86_FLAGS_OSZAPC` on runtime-bailing `ROUND*` (`Imm & 4`) / memory operands / `CMPXCHG16B` drops live flags prior to a preserve or bailout!
    - *Failure D*: Multi-instruction NEON/bit lowerings (`PMADDUBSW`, `DPPS`, `SHLD CL`, `PTEST`, `PSIGN*`) emit up to ~28 ARM64 words; if `TailMaxInsns`/`SideMaxInsns` estimates `< actual words/insn`, a superblock could stop early due to `StageBuf` (`JIT_STAGE_WORDS = 4096`) headroom BEFORE reaching a flag killer assumed by prescan.
    - *Mitigation*: Mirror exact `(Op2, Op3, SsePfx, Rep, Mod, Sub, imm8)` decoding and exact `(Rd, Wr)` masks in `JitPrescanFlagLiveness`; conservatively set `Rd = X86_FLAGS_OSZAPC` on every memory op, MXCSR-checked `ROUND*`, `SHLD/SHRD CL`, and `CMPXCHG16B`; tighten superblock prescan word-budget estimate from `RemWords / 20u` to `RemWords / 32u` while retaining `Em->Pos + 1024u + Reserved < Em->Cap` for `UsePrescan`.
