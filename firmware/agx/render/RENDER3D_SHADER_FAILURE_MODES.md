# Render3D v2 AGX3B Shader Bundle & Freestanding Runtime SM 2.0 Compiler Failure Model

Documented **before** implementing `g7_render3d_shaders.h`,
`g7_3d_agx3b_emit.{h,c}`, `g7_3d_agx_shader.{h,c}`,
`tools/agx-shaders/gen_render3d_bundle.py`, and
`tools/agx-shaders/verify_render3d_shaders.py`, per `AGENTS.md`.

Every failure mode below MUST fail closed before emitting GPU-executable
AGX3B bytecode, installing an IOTO program into `G7_3D_IOTO_VA`, mutating
the 64-entry SHA-256 LRU runtime shader cache, or retiring a batch.

---

## Architecture Scope

1. **Build-time Mesa-attested AGX3B shader bundle (`g7_render3d_shaders.h`)**:
   - Generated reproducibly by `tools/agx-shaders/gen_render3d_bundle.py`
     against Aurora Mesa (`AGX_CHIP_G15C`, `AGX_ISA_ENCODING_AGX3B`) and
     verified instruction-by-instruction with `agx3b_disassemble_instr()`.
   - Contains pass-level shaders (`bg_clear`, `bg_load`, `eot_store`),
     rect-clear shaders (`partial_clear_vs`, `partial_clear_fs`), universal
     parameterized FFP shaders (`ffp_vs`, `ffp_ps`), and the SHA-256-keyed
     pinned attested SM 2.0 / SM 3.0 shader table (`g7_r3d_pinned_shaders[]`)
     covering `g7d3d_vs20`/`g7d3d_ps20` and all 8 `g73d_bench.c` shaders.
   - Every fragment shader embeds the inline `movmsk` alpha-test +
     `lldcol`/`lstcol` programmable 15-factor D3D9 blend + color-write-mask +
     XRGB/sRGB epilogue driven by `G7_3D_GPU_DRAW_UNIFORMS`.
2. **Freestanding pure-integer ARM64 runtime SM 2.0 -> AGX3B compiler**
   (`g7_3d_agx3b_emit.{h,c}`, `g7_3d_agx_shader.{h,c}`):
   - Zero `float`/`double` types, zero libc headers (`<stdint.h>`, `<stddef.h>`,
     `<stdbool.h>` only), `-mgeneral-regs-only -mstrict-align -ffreestanding
     -fno-builtin -O2 -Wall -Werror`, 0 `_fltused`, 0 `__chkstk`, 0 FP/NEON
     instructions, stack frames strictly `< 2 KiB`.
   - Straight-line D3D9 `vs_2_0` / `ps_2_0` -> G15C AGX3B container emitter
     plus a 64-entry SHA-256 LRU compiled-shader cache.

---

## 1. Invalid AGX3B Encoding & Container Framing Failures

1. **FM-SH-01 — Malformed AGX3B instruction bitfields or illegal register bank**:
   - Encoding an invalid AGX3B opcode, out-of-range GPR half index (`>= 256`),
     out-of-range uniform half (`>= 512`), invalid size/lane bit, or
     contradictory field deposits causes undefined USC execution or GPU hang.
   - *Mitigation*: Every instruction emitted by `g7_3d_agx3b_emit.c` uses
     Mesa-verified G15C AGX3B bitfield encodings validated exhaustively via
     `agx3b_disassemble_instr()` in `verify_render3d_shaders.py`; any
     out-of-range register or buffer capacity overrun latches an emitter error
     and returns a negative error code without publishing code.
2. **FM-SH-02 — Missing terminal `0x0000000e` stop word or nonzero tail bytes**:
   - Apple G15C USC prefetches past the end of a shader block; omitting the
     4-byte `0x0000000e` (`stop`) word or leaving nonzero bytes between `stop`
     and the 64-byte-aligned block end causes runaway instruction fetch or
     container rejection.
   - *Mitigation*: Both build-time and runtime container packers append
     `0x0000000e`, zero-pad to a 64-byte boundary, and verify the exact
     `block_size = 0x80 + align64(main_size)` word at `entry - 0x80` (`+0x340`)
     and the 64-byte constant program at `entry - 0x40` (`+0x380`).
3. **FM-SH-03 — Container lead size mismatch (`0x340` hardware vs `0x380` constant)**:
   - On G15C silicon, an AGX3B code container begins with the `0x340`-byte
     leading block (`+0x000 = 0x00000340`, two 10-slot helper tables at
     `+0x100`/`+0x200`), followed by the CODE block header at `+0x340`, the
     64-byte constant program at `+0x380`, and the 64-byte-aligned main entry
     at `+0x3c0`. Note that `g7_render3d.h:113` currently defines
     `G7_3D_AGX3_CONTAINER_LEAD_SIZE` as `0x380` instead of `0x340`.
   - *Mitigation*: Emit hardware-accurate `0x340` container leads (`entry_off =
     0x3c0`) in both `g7_render3d_shaders.h` and `g7_3d_agx3b_emit.c`, and
     explicitly flag the `0x380 -> 0x340` fix in `g7_render3d_submit.c`
     integration notes so hardware execution matches Mesa/Apple G15C.
4. **FM-SH-04 — Output buffer overflow or unaligned container size**:
   - Writing past `out_cap` in `g7_3d_agx_compile_sm2()` corrupts caller
     memory; emitting a container whose total size is not a 64-byte multiple
     violates USC entry alignment.
   - *Mitigation*: Track `pos` and `error` strictly in `g7_agx3b_buf_t`; reject
     immediately when `out_buf == NULL`, `out_meta == NULL`, `out_cap < 0x400`,
     or remaining capacity cannot hold the next instruction + stop + pad.

---

## 2. Speculative `0x100000000` Zero-Page Load Failures

5. **FM-SH-05 — Mesa `0x100000000` (`AGX_ZERO_PAGE_ADDRESS`) speculative load injection**:
   - When Mesa compiles NIR global/UBO/SSBO loads without `ACCESS_CAN_SPECULATE
     | ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE` (or with unbounded
     conditional loads), `agx_nir_opt_flatten_loads` rewrites conditional
     addresses to select `0x100000000`. In Glass7 `VM_present`, `0x100000000`
     is deliberately an unmapped guard page, causing an immediate GMMU fault!
   - *Mitigation*:
     - Mark every constant/vertex/uniform buffer global load in our build-time
       Mesa NIR lowering with `ACCESS_CAN_SPECULATE | ACCESS_CAN_REORDER |
       ACCESS_NON_WRITEABLE`, and clamp all dynamic indices into valid mapped
       bounds.
     - Audit BOTH post-lowering NIR and the full `agx3b_disassemble_instr()`
       disassembly of every build-time and runtime-compiled shader for ZERO
       occurrences of `100000000` (`0x100000000`).
     - In the runtime compiler (`g7_3d_agx_shader.c`), never emit any
       `0x100000000` immediate or predicated null-page address.

---

## 3. Unclamped Vertex Buffer, Constant Buffer & Texture Table Indexing Failures

6. **FM-SH-06 — Out-of-bounds vertex attribute fetch**:
   - A malformed `vertex_stride`, bogus `vertex_decl_mask`, or out-of-range
     `gl_VertexIndex` (e.g., indexed draw with huge index or `RHW` vs `POS`
     stride mismatch) could read past the mapped VB into adjacent `VM_present`
     allocations or unmapped guard pages.
   - *Mitigation*:
     - Clamp `vertex_idx` to `[0, 65535]` (`G7_3D_MAX_VERTICES_PER_DRAW - 1`)
       and clamp `vertex_stride` to `[4, 256]` (`G7_3D_MAX_VERTEX_STRIDE`)
       before computing `vb_va + idx * stride + attr_off`.
     - Follow the exact canonical attribute layout verified by
       `umd_render3d.inc:1396-1462` (`umd_r3d_build_vdecl_mask`):
       `POS`/`RHW` -> `NORMAL` -> `DIFFUSE` (`D3DCOLOR` 4 B or `FLOAT4` 16 B)
       -> `SPECULAR` (4 B) -> `TEX0..TEX7` (`FLOAT2`/`FLOAT3`/`FLOAT4`),
       defaulting absent attributes to `(0,0,0,1)` for position/color and
       `(0,0,0,0)` for normals/texcoords without issuing an out-of-stride load.
     - Unpack 4-byte `D3DCOLOR` (`0xAARRGGBB`, little-endian memory bytes
       `[B, G, R, A]`) into linear `vec4(R/255, G/255, B/255, A/255)` rather
       than misreading it as float4!
7. **FM-SH-07 — Out-of-bounds VS/PS constant register load**:
   - Loading `c[idx]` beyond `G7_3D_MAX_CONST_VEC4 - 1` (`255`) or beyond
     the 4 KiB per-draw constant window (`G7_3D_DRAW_VS_CONST_OFF` /
     `G7_3D_DRAW_PS_CONST_OFF`) reads past the draw slot.
   - *Mitigation*: Validate constant indices `< 256` (VS) / `< 32` (PS SM 2.0)
     at decode time, mask/clamp runtime constant byte offsets strictly within
     `[0, 4080]` (`255 * 16`), and ensure every constant window lies inside
     the mapped `G7_3D_DATA_VA` draw slot.
8. **FM-SH-08 — Sampling an unbound or out-of-range texture slot**:
   - Sampling slot `s >= 8` or referencing an unbound sampler without checking
     `tex_mask` could read invalid descriptors or return uninitialized garbage.
   - *Mitigation*: Reject `s >= 8` (or `s >= 16` in SM 2.0) fail-closed; gate
     FFP Stage-0 texture sampling on `(tex_mask & 1u) != 0u` so untextured
     draws never execute a `sample` against a blank descriptor.

---

## 4. D3D9 Coordinate Convention, Y-Flip & Winding Failures

9. **FM-SH-09 — Missing or double D3D9 Y-flip vs PPP culling/winding**:
   - D3D9 clip space has `+Y` up while G15C framebuffer/NDC space has `+Y`
     down; flipping `oPos.y = -oPos.y` in vertex shaders maps D3D9 clip space
     onto G15C screen coordinates. Failing to negate `oPos.y` renders scenes
     upside down and inverts CW/CCW front-face winding relative to
     `umd_render3d.inc` (`front_face_ccw = 0`).
   - Conversely, pre-transformed `XYZRHW` (`G7_3D_VDECL_RHW`) vertices arrive
     already in screen pixel coordinates `(x_px, y_px, z, rhw)` where `+Y` is
     ALREADY down; transforming `RHW` into G15C clip space requires:
     `clip.x = (x_px / (0.5 * vp_w)) - 1.0`,
     `clip.y = (y_px / (0.5 * vp_h)) - 1.0` (NO extra negation!),
     `clip.z = z`, `clip.w = 1.0` (or divided by `rhw` with safe nonzero guard).
   - *Mitigation*:
     - Apply `oPos.y = -oPos.y` unconditionally in every non-RHW vertex shader
       (FFP WVP path, all pinned SM 2.0 / SM 3.0 VS, and runtime-compiled
       SM 2.0 VS).
     - Handle `G7_3D_VDECL_RHW` separately in `g7_r3d_sh_ffp_vs` using the
       pass framebuffer dimensions (`G7_3D_DATA_PASS_UNIF_OFF` width/height)
       without double-flipping Y.
     - Note `partial_clear_vs` emits a full-screen clip-space triangle
       `(-1,-1), (3,-1), (-1,3)` which covers `[-1,1]^2` identically under
       either Y orientation; PPP scissor clips it to the exact `rect_x/y/w/h`.

---

## 5. Missing `lldcol`/`lstcol` Programmable Blend & `movmsk` Alpha-Test Failures

10. **FM-SH-10 — Omitting `lldcol`/`lstcol` programmable blend epilogue**:
    - Apple G15C AGX has NO fixed-function blend unit; all D3D9 alpha blending
      and color-write masking MUST execute inside the fragment shader via
      `lldcol` (read current RT0 tilebuffer pixel) -> blend factor/op math ->
      `lstcol` (store blended RT0 pixel).
    - Supporting only `SRCALPHA/INVSRCALPHA` breaks D3D9 apps using
      `SRCCOLOR`, `INVSRCCOLOR`, `DESTALPHA`, `INVDESTALPHA`, `DESTCOLOR`,
      `INVDESTCOLOR`, `SRCALPHASAT`, `BLENDFACTOR`, `INVBLENDFACTOR`, or
      `SUBTRACT`/`REVSUBTRACT`/`MIN`/`MAX` blend ops, or partial
      `color_write_mask` (`R=1,G=2,B=4,A=8`).
    - *Mitigation*: Embed the complete programmable D3D9 blend epilogue
      covering all 13 `G7_3D_BLEND_*` factors (`0..12`, all D3D9 modes), all
      5 `G7_3D_BLENDOP_*` ops (`0..4`), `color_write_mask`, XRGB alpha=1.0
      override (`blend_pack` bit 28), and sRGB encode (`blend_pack` bit 29)
      using `lldcol` + `lstcol` in `g7_r3d_sh_ffp_ps`, every pinned PS in
      `g7_r3d_pinned_shaders[]`, and every runtime-compiled SM 2.0 PS!
11. **FM-SH-11 — Missing `movmsk` alpha-test or `texkill` coverage discard**:
    - Simply returning early or zeroing color without updating the sample
      coverage mask via `movmsk` still writes depth/stencil and clobbers the
      tilebuffer on G15C!
    - *Mitigation*: Lower alpha-test (`blend_pack` bit 16 = enable, bits
      17..19 = `G7_3D_CMP_*` 0..7, bits 20..27 = `alpha_test_ref` 0..255) and
      SM 2.0 `texkill` to genuine G15C `movmsk` (deferred sample-mask discard)
      before `lstcol`, and flag `G7_3D_COMPILED_FLAG_KILLS` so PPP selects
      `Pass Type = Punch-through / Translucent punch-through`.
12. **FM-SH-12 — Missing pixel-wait/pixel-release ordering around `lldcol`/`lstcol`/`movmsk`**:
    - Issuing `lldcol` or `lstcol` without the G15C colour-entry `pixwait`
      gate (`87 02 54 00 06 00`) or omitting the terminal `pixrel` deadlocks
      the fragment pixel scoreboard on G15C silicon.
    - *Mitigation*: Always bracket fragment tile accesses with the verified
      G15C `pixwait` -> (`movmsk`) -> `lldcol` -> `lstcol` -> `pixrel` ->
      `stop` sequence.

---

## 6. IOTO Relocation & Uniform ABI Failures

13. **FM-SH-13 — Incorrect IOTO `LDIMM64` relocation offset or half-register**:
    - `g7_render3d_submit.c` patches per-draw uniform addresses at runtime via
      `g7_render3d_patch_ioto_ldimm(reloc_half, lo32, ioto + reloc_off)` and
      `g7_render3d_patch_ioto_ldimm(reloc_half + 2, hi32, ioto + reloc_off + 8)`.
    - If Mesa emits a short 2-byte `LDIMM` instead of an 8-byte `LDIMM` (i.e.
      `patchable = false`), patching 16 bytes overwrites the following `LDDEV`
      instruction and corrupts the IOTO program!
    - *Mitigation*: Generate patchable IOTO templates using Mesa's
      `agx3_g17p_graphics_program_template_generate()` with `patchable = true`,
      asserting `reloc.low_length == 8 && reloc.high_length == 8`, and export
      the exact verified `ioto_patch_off` and `ioto_patch_half` in
      `g7_render3d_shaders.h`.
14. **FM-SH-14 — FS uniform base mismatch (`DRAW_RES_PAIR_OFF` vs `DRAW_UNIF_HDR_OFF`)**:
    - `g7_render3d_submit.c:1522` patches FS IOTO relocation 0 to
      `draw_data_va + G7_3D_DRAW_RES_PAIR_OFF` (`+0x40`), where `u0..u3` is
      `tex_table_va` (`slot_va + 0x100`) and `u4..u7` is `smp_table_va`
      (`slot_va + 0x200`) as required by HAL200 texture sampling, while
      `blend_pack` / `blend_factor` live at `slot_va + 0x38` / `slot_va + 0x3C`
      (`tex_table_va - 0xC8` / `tex_table_va - 0xC4`).
    - *Mitigation*: All FS shaders receive `DRAW_RES_PAIR_OFF` in `u0..u31`
      and derive `unif_va = tex_table_va - 0x100` (`G7_3D_DRAW_TEX_TABLE_OFF`)
      to read `blend_pack` (`+0x38`) and `blend_factor` (`+0x3C`) with
      speculatable global constant loads, requiring only ONE patchable IOTO
      relocation!

---

## 7. Freestanding ARM64 Build & Codegen Failures

15. **FM-SH-15 — Floating-point / NEON / `_fltused` / `__chkstk` contamination**:
    - Any `float`/`double` declaration, FP literal, implicit `memcpy`/`memset`
      vectorization (`stur qN`), or stack frame `>= 4096` bytes (`__chkstk`)
      breaks bare-metal ARM64 UEFI / WDDM KMD linking.
    - *Mitigation*:
      - Restrict includes in `g7_3d_agx3b_emit.{h,c}` and
        `g7_3d_agx_shader.{h,c}` strictly to `<stdint.h>`, `<stddef.h>`, and
        `<stdbool.h>` (ZERO libc headers, ZERO `float`/`double`).
      - Keep all per-call compiler state either compact on stack (`< 2 KiB`
        per frame) or inside a caller/static workspace struct.
      - Audit compiled ARM64 COFF objects (`clang --target=aarch64-unknown-windows
        -ffreestanding -fno-builtin -mstrict-align -mgeneral-regs-only -O2
        -Wall -Werror`) in `verify_render3d_shaders.py` to assert:
        0 `_fltused`, 0 `__chkstk`, 0 FP/NEON instructions (`q`/`d`/`s`/`v`
        register ops, `fadd`/`fmul`/`fmov`/`ldr q`/`str q`/`stp q`), and max
        stack frame `< 2048` bytes!

---

## 8. Adversarial & Malformed SM 2.0 Bytecode Failures

16. **FM-SH-16 — Truncated stream, corrupt version token, or missing `end`**:
    - Null pointer, `word_count < 2`, `word_count > 4096`, version not
      `0xFFFE0200` (`vs_2_0`) / `0xFFFF0200` (`ps_2_0`), stage mismatch with
      `is_ps`, or stream ending without `0x0000FFFF` (`D3DSIO_END`).
    - *Mitigation*: Fail closed with negative error code before emitting any
      AGX3B instructions.
17. **FM-SH-17 — Comment/instruction length wrap-around or trailing garbage**:
    - Comment token (`0xFFFE`) with `comment_len >= remaining_words`, ALU
      instruction with `inst_len` mismatching opcode arity or overflowing
      `word_count`, or nonzero reserved bits (`predicated`, `co-issue`,
      bit 31 on opcode, missing bit 31 on parameter tokens).
    - *Mitigation*: Use subtraction-based bounds checks (`clen >= word_count - i`)
      and strict per-opcode arity validation; reject any mismatch cleanly.
18. **FM-SH-18 — Unsupported flow-control, relative addressing, or SM 3.0 opcodes**:
    - Runtime SM 2.0 compiler receives `if`, `ifc`, `else`, `endif`, `rep`,
      `endrep`, `loop`, `endloop`, `call`, `callnz`, `label`, `ret`, `break`,
      `breakc`, `breakp`, `setp`, `mova`, relative addressing (`bit 13`),
      predication (`bit 28`), `oDepth`, MRT `oC1..oC3`, or unknown opcodes.
    - *Mitigation*: Immediately return `-1` (soft-reject) so `g7_render3d_submit.c`
      returns `G7_3D_ERR_ENCODE` (`IDLE|FAULT` soft-reject, never latching a
      terminal hardware fault!).
19. **FM-SH-19 — Out-of-bounds register numbers, undeclared inputs, or missing mandatory outputs**:
    - Referencing `r12+`, `c256+` (VS), `c32+` (PS), `v16+`, `s8+`, `t8+`,
      writing to input/constant/sampler registers, or failing to write `oPos`
      (VS) or `oC0` (PS).
    - *Mitigation*: Validate every destination & source operand bank, index,
      swizzle, and modifier during pass 1; require `wrote_opos` (VS) /
      `wrote_oc0` (PS) before accepting the shader.
20. **FM-SH-20 — 64-entry SHA-256 LRU cache key collision or partial-write corruption**:
    - Keying the runtime cache only on bytecode SHA-256 without including
      `(is_ps, vdecl_mask, tex_mask)` would return a compiled shader with the
      wrong vertex layout or texture bindings!
    - *Mitigation*: Compute the full SHA-256 over the bytecode AND store/match
      `(sha256[32], is_ps, vdecl_mask, tex_mask)` as the composite cache key;
      compile into a staging buffer or validate success BEFORE updating LRU
      metadata so failed compiles never poison cache slots.

---

## 9. Qualification Boundary

All build-time shaders in `g7_render3d_shaders.h` and all runtime-emitted
SM 2.0 shaders (including `g7d3d_vs20`/`ps20`, `g73d_bench` SM 2.0 shaders,
and adversarial fuzz inputs) are verified offline via Mesa's
`agx3b_disassemble_instr()`, zero-page `0x100000000` scanning, and ARM64
freestanding COFF codegen auditing (`executed_on_device: false`). Live J516c
silicon execution is verified in a subsequent hardware trial.
