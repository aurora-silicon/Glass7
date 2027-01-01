# Direct3D 9 to G15C AGX3B Shader Translation Failure Model (`tools/agx-shaders`)

Documented before writing any code or isolated tests, per `AGENTS.md`.
Every failure class below must fail closed before writing cache entries,
before emitting physical-compatible exports, or before advertising an offline
verification pass.

## Resident point-sampled inputs

* Reject implicit sampler state, cube or volume declarations, undeclared
  coordinates, missing XY, duplicate or unreferenced samplers, modified
  fetch operands and any index outside s0/s1 or t0/t1. Check both parsers.
* A wrong bank, byte order, stride or UV clamp can return the wrong color
  or access unrelated GPU memory. Restrict the profile to tightly packed
  BGRA8 images with power-of-two dimensions through 16, point filtering
  and clamp on both axes. Clamp the final integer index independently.
* Reject incomplete image data and invalid slots before the first write.
  Keep both banks clear of constants, metadata and vertices. Check bytes
  through the translated GPU address at submission and again after a
  second frame without a new upload. Never update while work is in flight.
* Separate the sampler profile in the cache key and pinned bundle.
  Translation, stream validation and UAT visibility alone cannot prove
  texture rendering on a physical device.

## 1. D3D9 Bytecode Ingestion & Structural Parsing Failures

1. **Malformed, truncated, unaligned, or oversized token streams**:
   - *Failure*: NULL/empty input, byte length not divisible by 4, fewer than 2
     DWORDs (`version` + `end`), stream length exceeding `G7S_D3D9_MAX_WORDS`
     (4096 DWORDs), executable instruction count exceeding `G7S_D3D9_MAX_INSNS`
     (256), `D3DSIO_COMMENT` length overflowing remaining words, `inst_len`
     overflowing remaining words, missing `D3DSIO_END` (`0x0000FFFF`), or
     trailing tokens after `D3DSIO_END`.
   - *Consequence*: Out-of-bounds reads, parser desynchronization, unbounded
     compilation time, or silently truncated shaders.
   - *Mitigation*: Enforce overflow-safe remaining-word checks (`need <= words - idx`)
     in both Python (`d3d9_bc.py`) and freestanding C (`g7s_d3d9_validate_tokens`),
     require `D3DSIO_END` strictly as the final DWORD, and reject all malformed
     streams fail-closed.
2. **Header extraction drift when ingesting C token arrays (`tools/d3dprobe/g7d3d_abi.h`)**:
   - *Failure*: Regex or parser misses words, parses comments as tokens, or
     extracts a different element count than the declared C array dimension.
   - *Consequence*: Silently translating altered or partial probe bytecode.
   - *Mitigation*: Strip C comments before token extraction, require the
     extracted DWORD count to match the declared `[N]` array bound exactly, and
     record the source file SHA-256 and extracted bytecode SHA-256 in every
     receipt.
3. **Unsupported shader models or non-D3D9 containers**:
   - *Failure*: Passing `vs_1_1`, `ps_1_1`..`ps_1_4`, `vs_2_x`, `ps_2_x`,
     `vs_3_0`, `ps_3_0`, SM 4.0+ DXBC (`"DXBC"`), or arbitrary binary blobs.
   - *Consequence*: Silent semantic misinterpretation (e.g. `ps_1_x` implicit
     `r0` output or `sm_3_0` `oN` output semantics).
   - *Mitigation*: Require exact `0xFFFE0200` (`vs_2_0`) for vertex shaders and
     exact `0xFFFF0200` (`ps_2_0`) for pixel shaders; reject everything else.

## 2. Unsupported Opcodes, Register Banks, Modifiers & Semantic Mismatches

4. **Unsupported instruction flags, addressing modes, or opcodes**:
   - *Failure*: Co-issue (bit 30), predication (bit 28), reserved instruction
     bits (bits 31/29), non-zero opcode-specific control bits (bits 16..23),
     relative addressing (`a0.x`, parameter bit 13), legacy `ps_1_x` destination
     shift (bits 24..27), reserved parameter bits (bit 31 clear or bits 14..15
     set), texture ops outside the point profile (`texldb`/`texldp`/`texldl`/`texldd`),
     fragment discard (`texkill`), dynamic flow control
     (`if`/`ifc`/`rep`/`loop`/`call`/`break`/`ret`), derivatives (`dsx`/`dsy`),
     predication (`setp`), or unknown opcodes.
   - *Consequence*: Emitting wrong GPU instructions, activating unsupported
     AGX3B sampler-heap / `tag_write_disable` / loop / scratch hardware paths
     that are unsupported by the opaque G15C pipeline.
   - *Mitigation*: Strict whitelist of supported SM 2.0 opcodes, exact
     `inst_len` per opcode, and explicit rejection of every unsupported bit,
     opcode, and register bank with structured error codes.
5. **Out-of-range, undeclared, write-only, read-only, or missing-output registers**:
   - *Failure*: `r12+`, `c32+`, undeclared `vN`/`tN`, duplicate `dcl`/`def`,
     `dcl`/`def` after executable instructions, `m4x4..m3x2` matrix blocks
     extending past `c31`/`r11`, MRT outputs (`oC1..oC3`), `oDepth`, `oFog`,
     `oPts`, reading write-only outputs (`oPos`, `oD0`, `oT0`, `oC0`), writing
     read-only inputs/constants, non-`mov` writes or partial-channel writes that
     leave `oPos.xyzw` (VS) or `oC0.xyzw` (PS) incomplete, or non-finite
     `NaN`/`Inf` literals in `def`.
   - *Consequence*: Undefined UVS/tilebuffer channels, OOB constant fetches, or
     invalid NIR/AGX output.
   - *Mitigation*: Decode split register types (`REGTYPE_MASK | REGTYPE_MASK2`),
     track declarations and written masks per output, enforce `oPos.xyzw` in VS
     and `oC0.xyzw` in PS, enforce `ps_2_0` `mov`-only writes to `oC0`, and
     reject non-finite `def` floats.
6. **Operand-order, swizzle, modifier, aliasing, and singularity bugs**:
   - *Failure*: Wrong `lrp(s0, s1, s2)` operand order (`mix(s2, s1, s0)`),
     wrong `cmp(s0, s1, s2)` boundary (`s0 >= 0.0 ? s1 : s2`), swapped `sincos`
     (`.x = cos`, `.y = sin`), `dst == src` register corruption mid-instruction
     (especially `dp4`/`m4x4`/`crs`/`nrm`), unsupported source modifiers
     (`DZ`/`DW`/`NOT`), or `NaN` generation from `rsq(<=0)`/`log(<=0)`/`pow(neg, y)`/`rcp(0)`.
   - *Consequence*: Corrupted vertex positions or pixel colors, silent channel
     swaps, or `NaN` pixels.
   - *Mitigation*: Evaluate every instruction RHS into a fresh SSA `vec4`
     temporary before applying `_sat` and write masks to `dst`; use D3D9 `abs()`
     and safe finite singularity guards on `rcp`/`rsq`/`log`/`exp`/`pow`/`nrm`;
     cross-check translated shader math with an independent D3D9 SM 2.0
     reference evaluator in E2E.
7. **Coordinate-system mismatch (D3D9 clip-space Y vs `g7_render_encode.c` viewport)**:
   - *Failure*: D3D9 clip-space has `+Y` upward (`y=+1` at top pixel `0`),
     whereas `firmware/agx/render/g7_render_encode.c` programs positive viewport
     scale `sy = +vp_h/2` (Vulkan `+Y` downward). A symmetric centered quad
     (like `tools/d3dprobe`'s `[-0.5, +0.5]`) hides a missing Y-flip, while any
     asymmetric geometry renders vertically inverted.
   - *Consequence*: Vertically flipped geometry on hardware.
   - *Mitigation*: Make `y_flip` an explicit, cache-keyed translation option
     (default `true` for `g7_render_encode.c`'s positive-`sy` convention,
     selectable `false` if a caller supplies a negative-`sy` D3D9 viewport) and
     export it in `struct g7s_d3d9_shader_abi`.

## 3. Cross-Stage Linkage, Constant ABI & AGX3B Resource-Budget Failures

8. **VS <-> PS varying or vertex-layout mismatch**:
   - *Failure*: PS declares `v0` (diffuse color) or `t0`/`t1` (texcoords) that
     the paired VS never wrote (`oD0`, `oT0`, `oT1`), or VS declares an input
     usage (`POSITION0`, `COLOR0`, `TEXCOORD0`) absent from the vertex buffer
     layout.
   - *Consequence*: Broken VIT coefficient bindings, uninitialized UVS slots,
     or out-of-bounds vertex pulls.
   - *Mitigation*: Validate vertex layout against VS `dcl` inputs and validate
     PS `dcl` inputs against VS written outputs before emitting GLSL; verify
     linked UVS/VIT and `generate_primitive_id == false` inside the Mesa
     compiler backend.
9. **AGX3B uniform ceiling, Ioto slot overflow, or `G7R_DATA_VA` collision**:
   - *Failure*: Packing too many runtime D3D9 `c0..c31` constants into Ioto
     exceeds `AGX3_FRAGMENT_UNIFORM_END` (252 halfs for FS), `AGX_NUM_UNIFORMS`
     (512 halfs), or `G7R_USC_IOTO_SLOT_CAP` (1024 bytes), or placing constant
     storage at an offset overlapping `G7R_VS_UNIFORM_OFF`, `G7R_CLEAR_COLOR_OFF`,
     `G7R_PBE_OFF`, `G7R_VIT_OFF`, `G7R_RODATA_OFF`, or `G7R_VERTEX_BUF_OFF`.
   - *Consequence*: Mesa Ioto composition failure, truncated stage program, or
     clobbered vertex/PBE/VIT descriptors in `G7R_DATA_VA`.
   - *Mitigation*: Reserve fixed non-overlapping `G7R_DATA_VA` windows inside
     the unused `0x0400..0x0FFF` gap (`G7S_VS_CONST_OFF = 0x0400`, 512 B;
     `G7S_PS_CONST_OFF = 0x0600`, 512 B), enforce compile-time `_Static_assert`
     non-overlap checks in `g7_agx_shader_abi.h`, pack only actually-referenced
     runtime `cN` registers (folding `def` constants inline), and fail closed
     if uniform halfs or generated Ioto bytes exceed hardware/slot caps.
10. **Wrong chip/ISA encoding, disallowed AGX3B shader features, or bad containers**:
    - *Failure*: Compiling for non-G15C or non-AGX3B, emitting a preamble,
      scratch/spectpr spill, threadgroup memory, `txf`, sampler heap, resource
      info query, ray traversal, FS `rodata`, `reads_tib`, `writes_sample_mask`,
      `tag_write_disable`, wrong container constant program, missing
      `0x0000000e` stop, or nonzero trailing code bytes.
    - *Consequence*: Immediate G15C USC fault or Mesa stream validator rejection.
    - *Mitigation*: Pin `AGX_CHIP_G15C` + `AGX_ISA_ENCODING_AGX3B`, run
      `nir_validate_shader()` after SPIR-V lowering, enforce every resource
      invariant inside `g7_agx_shader_compiler.c`, verify container constant
      programs against `agx3_build_container_constant_program()`, disassemble
      all 4 stages through `AGX3b.xml`, and validate packed bundles through all
      5 Mesa AGX3B stream validators in E2E.

## 4. Dynamic Compilation, Cache Integrity & Unsafe Firmware Loading Failures

11. **Cache key collision, stale provenance, partial writes, or tampered cache entries**:
    - *Failure*: Omitting Mesa commit, translator source hashes, vertex layout,
      or `y_flip` from the cache key; concurrent/interrupted non-atomic cache
      writes; symlinks inside cache/output directories; or silent reuse of
      corrupted cached binaries.
    - *Consequence*: Returning stale, incompatible, or corrupted G15C machine
      code on cache hit.
    - *Mitigation*: Derive cache keys from SHA-256 of canonical JSON covering
      schema, chip/ISA, Mesa commit, translator+compiler source SHA-256s, exact
      VS/PS bytecode, vertex layout, and compile options; refuse paths inside
      Git repos and symlinks; write entries atomically (`0600` temp + rename);
      re-verify every cached file's SHA-256 on every cache hit and fail closed
      on any mismatch.
12. **Unsafe firmware loading of untrusted or unattested shader blobs**:
    - *Failure*: Allowing guest Windows code to upload arbitrary AGX machine
      code or unverified `.g7sb` bundles directly into firmware UX pages, or
      skipping cryptographic integrity checks before calling
      `g7_render_install_program()`.
    - *Consequence*: Arbitrary GPU code execution / firmware compromise / GMMU
      faults on live Apple Silicon hardware.
    - *Mitigation*: `g7s_validate_binary_bundle()` requires a caller-pinned
      32-byte SHA-256 digest by default (`G7S_BUNDLE_REQUIRE_PINNED_SHA256`),
      recomputes freestanding SHA-256 over the full binary payload, verifies
      exact `G7SB` magic/version/G15C/AGX3B fields, verifies all `g7_render`
      metadata bounds and alignments, and never executes or maps untrusted
      buffers. Host-side offline inspection must opt in explicitly via
      `G7S_BUNDLE_ALLOW_SELF_DIGEST`.
13. **Freestanding ARM64 codegen violations in `g7_agx_shader_abi.c`**:
    - *Failure*: Introducing `float`/`double`, CRT calls, `__chkstk`, or
      unaligned SIMD stores (`stur qN`) in the shared C ABI module.
    - *Consequence*: Broken freestanding ARM64 UEFI / `AuroraCsm` linkage or
      EL1 alignment fault.
    - *Mitigation*: Strictly zero floating-point types/instructions in
      `g7_agx_shader_abi.{h,c}` (constants staged as raw `uint32_t` IEEE-754
      bits with integer finiteness check), verified in E2E via
      `--target=aarch64-windows-msvc -ffreestanding -mstrict-align` COFF audit.

## 5. Qualification Boundary

Offline D3D9 token translation, SPIR-V validation, Mesa NIR validation, G15C
AGX3B compilation and disassembly, cache determinism/tamper tests, ARM64
freestanding codegen audit, and host `g7_render` + 42/42 UAT + `agxw_g15_job` +
all 5 Mesa AGX3B stream validators verify **compiler, ABI, cache, and command-stream
conformance only** (`executed_on_device: false`). They do **not** establish live
J516c silicon execution, real RTKit scheduling, or Windows guest rendering.

## Vertex upload through the renderer

The compiled stride must agree with the declared inputs. A shader using
TEXCOORD1 alone still reserves TEXCOORD0. Reject mismatched strides, missing
planes, a second plane without a first, non-finite UVs, and any upload beyond
the 60 KiB vertex window. Exercise all three layouts through the same host
submission as the Mesa checks. Read each position, color and varying back
via the simulated UAT at its shader-visible address. Stream validity alone
cannot catch a 32-byte copy followed by 48- or 64-byte shader loads.
