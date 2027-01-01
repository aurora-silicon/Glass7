# Direct3D 9 SM 2.0 / 2.a / 2.b / 3.0 -> Mesa NIR -> G15C AGX3B & Apple Metal MSL Failure Model

Documented before writing any compiler code or verification tests, per `AGENTS.md`.
Every failure class below MUST fail closed at the earliest boundary (bytecode decode,
cross-stage semantic linking, GLSL/MSL emission, SPIR-V validation, Mesa NIR validation,
AGX3B binary/disassembly audit, Metal AIR compilation, or SHA-256 cache verification).

---

## 1. Bytecode Framing, Version Dispatch & Instruction Encoding Hazards

1. **Malformed, truncated, unaligned, or oversized token streams**:
   - *Failure*: Empty buffer, non-4-byte-aligned byte length, fewer than 2 DWORDs,
     stream length > `SM3_MAX_WORDS` (32,768 DWORDs), decoded instruction count >
     `SM3_MAX_INSNS` (4,096), `D3DSIO_COMMENT` payload overflowing stream bounds,
     instruction `inst_len` overflowing remaining words, missing `D3DSIO_END`
     (`0x0000FFFF`), or trailing tokens after `D3DSIO_END`.
   - *Mitigation*: Overflow-safe remaining-word bounds checks on every opcode,
     comment, `def`/`defi`/`defb`, relative-address token, and predicate token;
     require `D3DSIO_END` strictly as the final DWORD.

2. **Unsupported shader profiles or non-D3D9 binary containers**:
   - *Failure*: Passing `vs_1_1`, `ps_1_1`..`ps_1_4`, `vs_2_sw`, `ps_2_sw`,
     `vs_3_sw`, `ps_3_sw`, DXBC (`"DXBC"`), DXIL, or random garbage.
   - *Mitigation*: Whitelist ONLY exact D3D9 profiles:
     - Vertex: `vs_2_0` (`0xFFFE0200`), `vs_2_a` (`0xFFFE0201`), `vs_3_0` (`0xFFFE0300`)
     - Pixel: `ps_2_0` (`0xFFFF0200`), `ps_2_a`/`ps_2_b` (`0xFFFF0201`), `ps_3_0` (`0xFFFF0300`)
     Reject every other version token with `ERR_VERSION`.

3. **Version-dependent opcode & operand length traps**:
   - *Failure*:
     - `sincos` takes **4** operand tokens in SM 2.0/2.a/2.b (`dst, src, const1, const2`)
       but **2** operand tokens in SM 3.0 (`dst, src`). Assuming fixed `len=4` breaks
       every `vs_3_0`/`ps_3_0` `sincos` shader; assuming `len=2` breaks SM 2.0.
     - `texkill` encodes its sole operand in **destination-token** format (write mask,
       no swizzle), NOT source-token format.
     - `D3DSIO_DP2ADD` is decimal `90` (`0x005A`), NOT `0x0059` (`D3DSIO_BEM`).
       `D3DSIO_DSX=91 (0x5B)`, `DSY=92 (0x5C)`, `TEXLDD=93 (0x5D)`, `SETP=94 (0x5E)`,
       `TEXLDL=95 (0x5F)`, `BREAKP=96 (0x60)`. Wrong opcode numbers silently misdecode
       or reject real compiled HLSL shaders.
     - Relative addressing (`ADDRMODE_RELATIVE`, bit 13) appends an extra address token
       immediately after the operand token, and instruction predication (`bit 28`)
       appends an extra predicate source token (`p0` / `!p0`) immediately after the
       destination token (or first if no destination). Both are included in `inst_len`.
     - Co-issue (`D3DSI_COISSUE`, bit 30), legacy `ps_1_x` destination shift
       (bits 24..27 of dst token), reserved opcode bit 29 or 31, and non-zero
       control bits on opcodes that do not take comparison/texld controls are illegal.
   - *Mitigation*: Enforce exact per-profile, per-opcode operand counts accounting for
     predicate and relative-address extension tokens; verify exact `inst_len` matches
     consumed tokens; reject co-issue, dstshift, and unknown control bits fail-closed.

---

## 2. SM 3.0 Arbitrary Semantic Declarations & Cross-Stage Linking Hazards

4. **Linking by register number instead of `(D3DDECLUSAGE, usage_index)`**:
   - *Failure*: In SM 3.0, VS declares arbitrary `dcl_<semantic> o0..o11` (e.g.
     `dcl_position o0`, `dcl_normal o1`, `dcl_texcoord0 o2`, `dcl_tangent o3`) and PS
     declares arbitrary `dcl_<semantic> v0..v9` (e.g. `dcl_texcoord0 v0`,
     `dcl_normal v1`). Linking `o1 -> v1` and `o2 -> v2` by register index instead
     of matching `(usage, usage_index)` swaps normals with UVs and corrupts lighting.
   - *Mitigation*: Normalize BOTH SM 2.x fixed registers (`oPos`, `oD0..1`, `oT0..7`,
     `oFog`, `oPts`; PS `v0..1`, `t0..7`) and SM 3.0 declared registers (`o0..o11`,
     `v0..v9`) into a unified `(usage, usage_index)` semantic interface. Assign
     deterministic Vulkan `layout(location = N)` / Metal `[[user(locN)]]` slots by
     matched semantic pairs, never by raw register number.

5. **Missing, duplicate, conflicting, or mismatched cross-stage semantics**:
   - *Failure*:
     - VS omits `POSITION0` (`oPos` in SM 2.x, `dcl_position0 oN` in SM 3.0) or leaves
       any `.xyzw` channel of `POSITION0` unwritten.
     - VS declares duplicate `(usage, usage_index)` on two `vN` inputs or two `oN`
       outputs; or PS declares duplicate semantics or uses `POSITION0` as a normal
       `vN` varying (clip position is NOT readable as a PS varying; screen position
       uses `RT_MISCTYPE(0)` `vPos`).
     - PS declares a semantic `(usage, usage_index)` that VS never declared/wrote,
       or reads channels that VS never wrote.
     - PS declares `t0..t7` (`RT_TEXTURE`) in `ps_3_0` (forbidden in SM 3.0) or
       uses `oPos`/`oD0`/`oT0` in `vs_3_0` (forbidden in SM 3.0).
     - Mixed interpolation qualifiers (`_centroid` on PS input).
     - VS writes `PSIZE0` (`oPts` / `dcl_psize oN`) which must emit `gl_PointSize` /
       `[[point_size]]` as a scalar float (`.x`), NOT a `vec4` varying.
   - *Mitigation*: Strictly validate stage-appropriate register banks, reject duplicate
     semantics, enforce `POSITION0.xyzw` in VS and at least `oC0.xyzw` (or `oDepth`
     for depth-only pass, configurable; default require `oC0` written) in PS, and
     reject any PS varying semantic missing from VS outputs with `ERR_LINKAGE`.

---

## 3. SM 3.0 Special Registers, MRT, Depth & Indexing Hazards

6. **`vPos` (`RT_MISCTYPE`, reg 0) pixel-center coordinate convention**:
   - *Failure*: D3D9 defines `vPos.xy` as integer-centered screen-space pixel
     coordinates `(0.0, 0.0)` at the center of the top-left pixel, whereas Vulkan
     `gl_FragCoord.xy` and Metal `[[position]].xy` are half-integer `(0.5, 0.5)` at
     the top-left pixel center. Using raw `gl_FragCoord.xy` shifts every screen-space
     effect, dither mask, and shadow lookup by half a pixel.
   - *Mitigation*: Emit `vec4 vPos = vec4(gl_FragCoord.xy - vec2(0.5), gl_FragCoord.z, gl_FragCoord.w);`
     in GLSL and `float4 vPos = float4(frag_pos.xy - float2(0.5f), frag_pos.z, frag_pos.w);` in MSL.

7. **`vFace` (`RT_MISCTYPE`, reg 1) front/back facing sign convention**:
   - *Failure*: D3D9 defines `vFace.x > 0` (typically `+1.0`) for front-facing
     primitives and `vFace.x < 0` (typically `-1.0`) for back-facing primitives
     (used in `cmp` or `ifc_lt` for two-sided foliage normals). Passing boolean
     `0.0`/`1.0` breaks `cmp r0, vFace, n, -n` because `0.0 >= 0.0` evaluates true!
   - *Mitigation*: Emit `vec4 vFace = vec4(gl_FrontFacing ? 1.0 : -1.0);` in GLSL
     and `float4 vFace = float4(front_facing ? 1.0f : -1.0f);` in MSL.

8. **`oDepth` (`RT_DEPTHOUT`) & `oC0..oC3` MRT outputs**:
   - *Failure*: Writing `oDepth` in a pixel shader without disabling early-Z tests
     or without lowering `FRAG_RESULT_DEPTH` via `agx_nir_lower_discard_zs_emit()`
     causes Mesa AGX3B instruction selection failure or stale Z-buffer output.
     Writing `oC1..oC3` without matching tilebuffer MRT layout or Metal `[[color(N)]]`
     struct fields causes NIR validation errors or dropped MRT attachments.
     Writing `oDepth` with non-`.x` mask or reading write-only `oDepth`/`oC0..oC3`.
   - *Mitigation*: Restrict `oDepth` writes to scalar `.x` (clamped/written to
     `gl_FragDepth = oDepth.x` / `out.depth = oDepth.x` with `[[depth(any)]]`);
     track `mrt_mask` (bits 0..3) and size AGX tilebuffer / EOT / MSL `G7Sm3PsOut`
     for all written `oC0..oC3` targets; forbid reading output registers.

9. **Relative constant indexing `c[a0.x + N]` / `c[aL + N]` & `mova` rounding**:
   - *Failure*:
     - Out-of-bounds static base register (`N >= 256` in VS, `N >= 224` in PS, or
       `N >= 32` in `ps_2_0`/`ps_2_a`/`ps_2_b`) or matrix `m4x4` starting at `c253+`.
     - Dynamic `a0.x + N` evaluating `< 0` or `>= max_consts` at runtime, causing
       out-of-bounds GPU memory read / UAT page fault in skeletal skinning shaders!
     - `mova a0, src` truncating via `int(x)` instead of D3D9's round-to-nearest
       semantics (`int(roundEven(x))` / `int(rint(x))`), causing bone index `2.9999`
       to pick bone `2` instead of bone `3`!
     - Using `aL` outside an enclosing `loop`/`endloop` block.
   - *Mitigation*: Reject static OOB constant indices fail-closed (`ERR_REGISTER`);
     enforce `aL` reads only inside `loop` nesting depth > 0; emit `ivec4(roundEven(...))`
     / `int4(rint(...))` for `mova`; ALWAYS clamp dynamic constant indices to
     `clamp(idx, 0, MAX_CONSTS - 1)` in both GLSL and MSL!

10. **Integer (`i0..i15`), boolean (`b0..b15`), and predicate (`p0`) registers**:
    - *Failure*: Reading `i16+`, `b16+`, or `p1+`; writing `iN`/`bN` from ALU ops;
      using `setp`/`p0` in `vs_2_0`/`ps_2_0` (predication requires `vs_2_a`/`ps_2_a`/SM 3.0);
      inverting `!p0` (`D3DSPSM_NOT`) incorrectly or applying predication to control-flow
      ops (`if`/`rep`/`loop`/`endif`/`endrep`/`endloop`) where predication is illegal.
    - *Mitigation*: Enforce register bounds (`i0..i15`, `b0..b15`, `p0`), validate
      per-channel boolean vector `bvec4 p0` / `bool4 p0` with `setp_<cmp>`, apply
      per-channel predicate masking `dst = mix(dst, res, pred_mask)` respecting
      `!p0` (`D3DSPSM_NOT`) and predicate swizzle, and reject predicated CF ops.

---

## 4. Full 8-Sampler Texture Ops, Vertex Texture Fetch, `texkill` & Derivatives

11. **Sampler type/dimension mismatch and undeclared or OOB samplers**:
    - *Failure*: Sampling `s8+` (outside the 8-sampler ABI `s0..s7`) or `s4+` in VS
      (SM 3.0 vertex textures are `s0..s3`), sampling an undeclared sampler,
      using `texld` (implicit LOD) in a vertex shader (VS has NO screen-space
      derivatives — only `texldl` is legal in `vs_3_0`!), or feeding wrong coord
      arity to `sampler2D` (`.xy`), `samplerCube` (`.xyz`), `sampler3D` (`.xyz`),
      or `texldp` (2D divides `.xy` by `.w`; 3D divides `.xyz` by `.w`; Cube `texldp`
      is illegal!).
    - *Mitigation*: Require explicit `dcl_2d` / `dcl_cube` / `dcl_volume` for every
      sampled `sN`; reject `sN >= 8` (PS) or `sN >= 4` (VS); forbid implicit-LOD
      `texld`/`texldb` in VS; emit exact coord projections for `texldp`, bias in
      `coord.w` for `texldb`, explicit LOD in `coord.w` for `texldl`, and explicit
      `ddx`/`ddy` vectors matching sampler dimension for `texldd`.

12. **`texkill` semantics and AGX3B sample-mask interaction**:
    - *Failure*:
      - Checking `.w < 0` in `texkill` (D3D9 ONLY tests `.x < 0 || .y < 0 || .z < 0`!).
      - Failing to run `agx_nir_lower_discard_zs_emit()` +
        `agx_nir_lower_sample_mask_deferred_g17p()` + folding
        `load_shader_part_tests_zs_agx` -> `UINT16_MAX` in `g7_sm3_compiler.c`,
        causing Mesa AGX3B compilation failure or broken helper-lane derivatives.
      - Setting `AGX_PASS_TYPE_OPAQUE` instead of `AGX_PASS_TYPE_PUNCH_THROUGH`
        when `writes_sample_mask` is set.
    - *Mitigation*: Emit `if (any(lessThan(src.xyz, vec3(0.0)))) discard;` (GLSL)
      and `if (any(src.xyz < float3(0.0f))) discard_fragment();` (MSL); run the
      exact G17P/G15C discard+sample-mask lowering passes in `g7_sm3_compiler.c`
      and set `AGX_PASS_TYPE_PUNCH_THROUGH` + `writes_sample_mask = true` in Ioto/PPP.

13. **Derivatives (`dsx`/`dsy`) and quad helper lanes**:
    - *Failure*: Emitting `dsx`/`dsy` in a vertex shader or in `ps_2_0` (only legal
      in `ps_2_a`/`ps_3_0`), or leaving `disable_tri_merging = false` when FS takes
      derivatives.
    - *Mitigation*: Restrict `dsx`/`dsy` to PS (`ps_2_a`/`ps_3_0`), emit `dFdx`/`dFdy`
      (GLSL) and `dfdx`/`dfdy` (MSL), and propagate `fs_part.info.disable_tri_merging`
      and `fs_part.info.needs_quad_derivatives` into `.g7sb` v2 metadata.

---

## 5. Structured Control Flow & Bounded Execution Hazards

14. **Malformed control-flow nesting, unmatched blocks, or misplaced `else`/`break`**:
    - *Failure*:
      - Unclosed `if`/`ifc`, `rep`, or `loop` at `D3DSIO_END` (or at `ret`).
      - `else` without matching `if`/`ifc`, duplicate `else` in the same `if`, or
        `endif` closing a `rep`/`loop` (crossed nesting).
      - `break`/`breakc`/`breakp` outside any enclosing `rep` or `loop`.
      - Nesting depth exceeding D3D9 / compiler safety cap (`MAX_CF_DEPTH = 24`).
    - *Mitigation*: Maintain an explicit control-flow block stack during decoding
      (`IF`, `IF_ELSE`, `REP`, `LOOP`) and reject every mismatch, orphan, duplicate
      `else`, out-of-loop `break*`, or excessive nesting fail-closed with `ERR_FLOW`.

15. **Unbounded loops or runaway subroutines (`rep`/`loop`/`call`/`ret`)**:
    - *Failure*:
      - Negative or huge runtime `iN.x` repeat count causing GPU hang / watchdog TDR
        (D3D9 SM 3.0 spec caps hardware loop counts to `0..255`).
      - `call`/`callnz` targeting an undefined label `lN`, duplicate `label lN`,
        missing `ret` at subroutine end, forward/backward recursion cycles (`A -> B -> A`),
        or `label` placed inside an unclosed `if`/`rep`/`loop`.
      - `ret` inside main body before subroutines vs trailing `ret`.
    - *Mitigation*:
      - Clamp runtime `rep` / `loop` iteration counts to `clamp(iN.x, 0, 255)` in
        generated GLSL and MSL so every GPU loop terminates strictly within 255 iterations.
      - Validate subroutine structure: main body runs until first `label` (optional
        terminating `ret`), every `label lN` is unique and terminated by `ret`,
        build call graph and verify DAG (zero recursion, bounded inline depth <= 8),
        reject undefined labels or cycles with `ERR_FLOW`.

---

## 6. Constant Buffers, Arithmetic Precision & Singularity Hazards

16. **Float4 constant budget, `def`/`defi`/`defb` folding, and NaN/Inf/sat semantics**:
    - *Failure*:
      - Exceeding 256 VS float4s (`c0..c255`) or 224 PS float4s (`c0..c223`, or
        32 for `ps_2_0`/`ps_2_a`/`ps_2_b`).
      - Non-finite (`NaN`/`Inf`) literal bits in `def`.
      - Overwriting `dst` before all sources are evaluated when `dst == src`
        (e.g. `dp4 r0, r0, c0`, `m4x4 r0, r0, c0`, `crs r0, r0, r1`, `nrm r0, r0`).
      - Singularities in `rcp(0)`, `rsq(<=0)`, `log(<=0)`, `pow(neg, y)`, `nrm(0)`
        producing `NaN`/`Inf` that propagate across blends or `saturate`.
      - Wrong `lrp(s0, s1, s2)` order (D3D9 is `s0 * (s1 - s2) + s2 = mix(s2, s1, s0)`),
        wrong `cmp(s0, s1, s2)` boundary (`s0 >= 0.0 ? s1 : s2`), or wrong `sincos`
        channel assignment (`.x = cos`, `.y = sin`).
      - `sat(NaN)` in IEEE-754 `clamp(NaN, 0, 1)` returning `NaN` on some backends
        instead of D3D9's `0.0`.
    - *Mitigation*:
      - Enforce exact per-profile constant caps; reject non-finite `def` literals with
        `ERR_NONFINITE`; fold `def`/`defi`/`defb` constants inline with exact IEEE-754
        bit preservation (`uintBitsToFloat` / `as_type<float>`).
      - Evaluate every instruction RHS into a fresh scoped temporary before applying
        `_sat`, predication, and partial write masks to `dst`.
      - Guard `rcp`, `rsq`, `log`, `exp`, `pow`, `nrm`, `lit`, and `_sat` against
        singularities and `NaN` propagation consistently across GLSL, MSL, and the
        reference evaluator.

---

## 7. Mesa NIR -> G15C AGX3B Backend Hazards

17. **Speculative `0x100000000` (`AGX_ZERO_PAGE_ADDRESS`) loads**:
    - *Failure*: Mesa's `agx_nir_opt_flatten_loads` and `agx_nir_opt_guard_chains`
      flatten guarded memory loads by redirecting untaken lanes to Vulkan's zero page
      at `AGX_ZERO_PAGE_ADDRESS` (`0x100000000`). If the Glass7 GPU VM does not map
      `0x100000000` (or if dynamic branching loads UBO constants without speculatable
      access flags), hardware faults immediately on untaken lanes!
    - *Mitigation*:
      - Mark all lowered UBO constant buffer `nir_load_global_constant` intrinsics
        (whose dynamic offsets are already clamped inside the always-mapped 4 KiB
        constant arena) with `ACCESS_CAN_SPECULATE | ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE`
        so Mesa keeps their real always-mapped address instead of redirecting to
        `0x100000000`.
      - Audit BOTH the post-compile NIR (`nir_op_load_const` 64-bit and split
        `pack_64_2x32_split`) AND the final `AGX3b.xml` disassembly text for ZERO
        occurrences of `0x100000000..0x100003fff`! Fail closed on any hit.

18. **NIR validation errors, unsupported AGX3B texture/sampler shapes, or bad codegen**:
    - *Failure*:
      - Lowering SPIR-V textures without running `nir_lower_tex` (`.lower_txp = ~0`,
        `.lower_invalid_implicit_lod = true`, `.lower_txd_cube_map = true`),
        `nir_legalize_16bit_sampler_srcs` (16-bit `lod`/`bias`, 32-bit `coord`/`ddx`/`ddy`),
        and moving `nir_tex_src_coord` -> `nir_tex_src_backend1` causes AGX3B
        instruction selection or binary packing refusals.
      - Leaving `agx_nir_pack_uniform_levels_ex()` as an aborting stub crashes on
        any textured shader.
      - Forgetting `nir_validate_shader()` hides broken SSA dominance or bit-size
        mismatches in control flow or UBO lowering.
      - Overflowing G15C USC code slots, Ioto program slot capacity, or failing to
        verify AGX3B stop instruction `0x0000000e` and zero trailing padding bytes.
    - *Mitigation*: Run `nir_validate_shader()` at every lowering stage (after
      SPIR-V ingest, after UBO/texture/discard/depth lowering, and after AGX UVS /
      tilebuffer lowering); implement safe non-aborting `agx_nir_pack_uniform_levels_ex`
      returning `false`; disassemble every stage with `agx3b_disassemble_instr()`
      verifying clean decode, exact `0x0000000e` stop, zero trailing non-zero bytes,
      and bit-identical determinism across repeated compiles.

---

## 8. Apple Metal MSL ABI & Compilation Hazards

19. **`render3d_metal` binding drift or invalid Metal 2.4+ syntax**:
    - *Failure*:
      - Vertex constant buffer colliding with vertex stream buffers `[[buffer(0..15)]]`.
      - Mismatched `[[user(locN)]]` varying names/types between `g7_sm3_vs` and
        `g7_sm3_ps`, or emitting `[[color(0)]]` without matching `G7Sm3PsOut` struct.
      - Using GLSL intrinsics (`fma`/`fract`/`mix`/`inversesqrt`/`dFdx`/`discard`)
        instead of MSL intrinsics (`fma`/`fract`/`mix`/`rsqrt`/`dfdx`/`discard_fragment`),
        or `texture2d.sample(smp, uv, bias(b))` in a vertex shader (Metal forbids
        implicit-LOD/bias sampling in vertex functions — vertex must use `level(lod)`!).
      - Failing to verify emitted MSL with real `xcrun metal -c`!
    - *Mitigation*: Pin the canonical `render3d_metal` MSL 2.4+ ABI:
      - VS: `[[stage_in]]` attributes `0..21` by canonical D3D9 semantic;
        `constant G7Sm3VsConsts &cb [[buffer(16)]]`; vertex textures `[[texture(0..3)]]`
        & `[[sampler(0..3)]]`.
      - PS: `[[stage_in]]` `G7Sm3PsIn` matching VS `G7Sm3VsOut` via `[[user(locN)]]`;
        `constant G7Sm3PsConsts &cb [[buffer(0)]]`; textures `[[texture(0..7)]]`
        & `[[sampler(0..7)]]`; optional `[[position]]` (`vPos`), `[[front_facing]]` (`vFace`);
        outputs `[[color(0..3)]]` and optional `[[depth(any)]]`.
      - Compile EVERY emitted MSL source through real `xcrun metal -std=macos-metal2.4 -c`
        in E2E verification, failing closed on any compiler error or warning.

---

## 9. Content-Addressed Cache & Bundle Attestation Hazards

20. **Cache key collisions, non-determinism, or tampered `.g7sb` v2 bundles**:
    - *Failure*: Omitting shader profile, options (`y_flip`, `half_pixel_offset`),
      Mesa commit, or compiler source fingerprint from the SHA-256 cache key;
      non-atomic writes; unverified cache hits; or corrupted `.g7sb` v2 payloads.
    - *Mitigation*: Compute deterministic SHA-256 keys over canonical JSON containing
      exact VS+PS bytecode SHA-256s, options, Mesa commit, and compiler source hashes;
      write atomically into private scratch/cache dirs; verify SHA-256 digests on
      every `.g7sb` v2 bundle and cache hit fail-closed.

---

## 10. Qualification Boundary

Offline E2E verification proves:
- Strict D3D9 SM 2.0 / 2.a / 2.b / 3.0 bytecode decoding, semantic linking, and
  fail-closed rejection of malformed/invalid shaders;
- Valid Vulkan 1.2 GLSL 450 -> `glslangValidator` -> `spirv-val` SPIR-V;
- Valid Mesa NIR (`nir_validate_shader`) -> real G15C AGX3B machine code,
  `AGX3b.xml` disassembly, zero `0x100000000` speculative loads, deterministic
  rebuilds, and attested `.g7sb` v2 bundles;
- Valid Apple Metal MSL 2.4+ compiled to real Metal AIR via `xcrun metal -c`.

Offline compiler receipts always report `"executed_on_device": false` and do not
claim live silicon rendering until independently executed on hardware.
