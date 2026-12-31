# G15C AGX3B Desktop Present Compute Shader Compiler (`firmware/agx/present`)

Offline compiler and packer for the J516c (T6031 / M3 Max / `AGX_CHIP_G15C` /
`AGX3B` / HAL200) desktop XRGB8888-to-30-bit conversion compute shader, built
from the public Aurora Mesa sources (`$MESA` below)
following the LLVM-free `Glass7/firmware/agx/render` compiler recipe.

## Fixed GPU ABI Contract

All addresses and parameter offsets are fixed so the compiled AGX3B compute
shader requires zero uniform-load ranges (`uniform_range_count == 0`, 90-byte
no-resource HAL200 compute Ioto program), zero constant rodata, zero scratch,
and zero threadgroup memory:

- **Workgroup size**: `8 x 8 x 1` (`layout(local_size_x = 8, local_size_y = 8, local_size_z = 1)`).
- **Params buffer VA**: `0x4000000000` (10 packed `uint32_t` = 40 bytes, matching `struct g7_present`):
  - `+0x00`: `srcWidth`
  - `+0x04`: `srcHeight`
  - `+0x08`: `srcPitchPixels`
  - `+0x0c`: `dstWidth`
  - `+0x10`: `dstHeight`
  - `+0x14`: `dstPitchPixels`
  - `+0x18`: `dstX`
  - `+0x1c`: `dstY`
  - `+0x20`: `firstDstRow`
  - `+0x24`: `rowCount`
- **Source framebuffer VA**: `0x5000000000` (`uint32_t[]`, XRGB8888 pixels, stride `srcPitchPixels`).
- **Destination framebuffer VA**: `0x6000000000` (`uint32_t[]`, 30-bit packed Apple Display pixels, stride `dstPitchPixels`).
- **USC helper base page VA**: `0x10000000000` (16 KiB, UX, 10-core x 4-cluster `AGX_CHIP_G15C` base page).
- **USC code/Ioto page VA**: `0x10000100000` default (16 KiB, UX; configurable via `--usc-code-va`, must remain 64-byte aligned inside `[0x10000000000, 0x10100000000)`):
  - `+0x0000`: 90-byte G15C compute Ioto program (`program_va = usc_code_va + 0x0000`).
  - `+0x1000`: G15C AGX3B code container (`0x340` lead + `0x80` code block header/constant program + 64-byte-padded AGX3B `main`; entry `shader_va = usc_code_va + 0x13c0`).
- **Mapping and pixel conversion**:
  - `x = gl_GlobalInvocationID.x`, `gy = gl_GlobalInvocationID.y`.
  - Workitems with `x >= dstWidth`, `gy >= rowCount`, `y = gy + firstDstRow >= dstHeight`, `y < firstDstRow` (uint32 wrap), or `srcWidth == 0 || srcHeight == 0` return immediately without reading `src` or writing `dst`.
  - Nearest-neighbor integer floor coordinates:
    `srcX = (x * srcWidth) / dstWidth`, `srcY = (y * srcHeight) / dstHeight`.
    (Valid for all display widths/heights where `dstWidth * srcWidth < 2^32` and `dstHeight * srcHeight < 2^32`; `g7_present_region` bounds widths/pitches to `<= 16384` and heights to `<= 4096`, giving >16x headroom.)
  - Source index: `srcY * srcPitchPixels + srcX` (unsigned 32-bit pixel index, zero-extended to 64-bit byte offset).
  - Destination index: `(dstY + y) * dstPitchPixels + (dstX + x)` (unsigned 32-bit pixel index, zero-extended to 64-bit byte offset).
  - Pixel pack (matching `UefiPresentFb` / `PackPixel` / `PackRow30BitScale1Neon`):
    `0xC0000000u | ((xrgb & 0x00FF0000u) << 6) | ((xrgb & 0x0000FF00u) << 4) | ((xrgb & 0x000000FFu) << 2)`.

## Documented Failure Cases (Pre-Implementation / Pre-Verification)

Documented before code implementation and isolated verification per `AGENTS.md`:

1. **Wrong ISA encoding or target chip**:
   - Compiling for AGX2, AGX3C (M5), or AGX3D (G18G) instead of `AGX_CHIP_G15C` + `AGX_ISA_ENCODING_AGX3B` would fault on J516c hardware.
   - Verification: explicitly set `.chip = AGX_CHIP_G15C`, `.encoding = AGX_ISA_ENCODING_AGX3B`, `.emit_agx3d = false`; disassemble every instruction strictly through `AGX3b.xml` (`agx3b_disassemble_instr`), require clean decode up to exact `0x0000000e` (`stop`), and require all trailing padding bytes to be `0x00`.
2. **Wrong code container constant program (fragment vs compute)**:
   - Passing `fragment = true` to `agx3_build_code_block()` emits the fragment stop constant program instead of the vertex/compute constant program (`03 00 07 00 02 00 00 00 60 00 0e 00 00 00 ...`), breaking compute entry/helper linkage.
   - Verification: pass `fragment = false`, verify container lead is `0x340` bytes (`agx3_build_container_lead(..., AGX_CHIP_G15C, 10)`), entry offset is `0x3c0` (64-byte aligned), and the 64 bytes at `+0x380` match `agx3_build_container_constant_program(..., false, false)`.
3. **Unexpected preamble, scratch, threadgroup memory, rodata, uniforms, or texture/RT usage**:
   - A compute shader that unexpectedly requests a preamble, thread-private scratch/spill, local memory, constant rodata, uniform registers, sampler heap, `txf`, resource-info query TI spill, or ray traversal would violate the minimal no-resource 90-byte Ioto contract and zero-TI-spill launch template.
   - Verification: fail closed in `g7_present_compiler` if `has_preamble`, `scratch_size`, `agx3_spectpr_scratch_size`, `local_size`, `rodata.size_16`, `push_count`, `uses_txf`, `uses_sampler_heap`, `uses_resource_info_query`, `uses_ray_traversal`, or `!agx3_staging_known` or `nr_gprs == 0`.
4. **Wrong workgroup size or base-workgroup sysval lowering**:
   - Missing `local_size = (8, 8, 1)` or lowering `gl_GlobalInvocationID` through a Vulkan `has_base_workgroup_id` root table would read an unmapped uniform buffer instead of hardware `thread_position_in_grid` special registers (`sr80`/`sr81`).
   - Verification: assert `nir->info.workgroup_size == {8, 8, 1}` in `g7_present_compiler.c`, lower compute system values with `NULL` options (`has_base_workgroup_id = false`), and audit `g7_present.agx3b.asm` for `get_sr` reading thread position in grid and zero uniform (`uN`) reads.
5. **Wrong constant addresses or signed index extension**:
   - Truncating `0x4000000000`, `0x5000000000`, or `0x6000000000` to 32 bits, swapping source/dest/params addresses, or sign-extending a 32-bit pixel index would corrupt memory or page-fault the GPU.
   - Verification: audit `g7_present.agx3b.asm` for exact 64-bit upper words (`0x40`, `0x50`, `0x60` at bits `[39:32]` with zero low base) and unsigned index arithmetic into `device_load` / `device_store`.
6. **Inaccurate integer division or divide-by-zero / OOB edge-group writes**:
   - An unrefined reciprocal `frcp` without Newton-Raphson refinement can be off by 1 ULP and mis-index nearest-neighbor pixels; missing bounds checks on edge 8x8 workgroups or zero/wrapped parameters would clobber row padding, letterbox pixels, or divide by zero.
   - Verification: confirm Mesa's `agx_nir_lower_integer_division` runs exact `nir_lower_idiv` + `libagx_frcp` refinement (`g7_present.agx3b.asm` contains `rcp` + FMA refinement + integer remainder correction), and confirm early-return guards precede both divisions and both global pixel accesses.
7. **Wrong 30-bit pixel packing or leaked source alpha**:
   - Omitting channel masks (`0x00FF0000`, `0x0000FF00`, `0x000000FF`), using wrong shift amounts, or failing to force top alpha bits `0xC0000000` would produce wrong colors or let garbage XRGB top bits bleed into R/A.
   - Verification: audit `g7_present.comp`, SPIR-V validation (`spirv-val`), and `g7_present.agx3b.asm` bitfield mask/shift/or sequence against `UefiPresentFb`.
8. **Wrong G15C CDM launch record, Ioto alignment, or barrier encoding**:
   - J516c (T6031 / G15C on 26B123/27.2 & 26C60/27.3) uses the HAL200 direct compute launch layout (`AGXW_G17_FEATURE_COMPUTE_TI_SPILL_LAUNCH`, `g15_hal200_launch = true`), where word 1 carries `program_va[47:38] << 22`, word 2 carries `program_va >> 6`, word 3 carries `0x40000000 | program_va[47:40]`, followed by G15C wide-visibility strong barrier `0x600215fe` (or ordering `0x60000160`) and terminate `0x40000000`. Legacy RTKit-2419 G15 firmware used word 3 = `0x40`. Hardcoding bit 40 (`0x40000001`) for an arbitrary VA or misaligning `program_va`/`shader_va` (< 64 bytes) or placing them outside `[0x10000000000, 0x10100000000)` would fault the CDM/USC.
   - Verification: generate Ioto via `agx3_g17p_compute_program_generate(AGX_CHIP_G15C, ...)`, pack CDM streams via `agx3_g17p_native_compute_dispatch_append_with_barrier` + `agx3_cdm_stream_terminate_pack`, round-trip decode via `agx3_cdm_launch_unpack`, `agx3_cdm_barrier_unpack`, and `agx3_cdm_stream_terminate_validate`, and validate all VA bounds/alignments.
9. **Missing 10-core x 4-cluster USC helper base page return fill**:
   - G15C has 4 clusters x 10 cores; `agx3_build_usc_base_page(..., AGX_CHIP_G15C, 10, 4)` fills return terminals past the two 10-slot helper tables for `num_clusters > 2`. Omitting it risks runaway execution on helper calls.
   - Verification: build full 16 KiB `usc_helper.page` via Mesa's `agx3_build_usc_base_page(..., AGX_CHIP_G15C, 10, 4)` and record its SHA-256.
10. **Repository contamination, host mutation, or non-reproducible build**:
    - Writing generated outputs or Meson caches inside `Glass7` or `mesa`, or modifying upstream Mesa sources, violates isolation rules.
    - Verification: `compile_present.py` refuses `--out` or `--mesa-cache` inside `Glass7` or `mesa`, sets `umask 077`, leaves `git status` clean in Mesa and only owns new files under `Glass7/firmware/agx/present/`, and emits `present_shader.json` with exact `mesa_commit` and SHA-256 digests of every input and output.
11. **Speculative load redirection to unmapped `AGX_ZERO_PAGE_ADDRESS` (`0x100000000`)**:
    - Mesa's `agx_nir_opt_flatten_loads` and `agx_nir_opt_guard_chains` flatten sequential guarded loads by redirecting untaken lanes to Vulkan's read-only zero page at `AGX_ZERO_PAGE_ADDRESS` (`0x100000000`). A freestanding firmware VM that only maps `0x4000000000`, `0x5000000000`, `0x6000000000`, and the USC window would immediately page-fault on edge workgroups if any load redirects to `0x100000000`.
    - Mitigation & verification: read all 10 parameter uints unconditionally from `0x4000000000` (3 coalesced vector loads `uvec4`/`uvec4`/`uvec2`) before a single combined bounds-check branch guarding the source load and destination store; audit the final post-RA AGX IR and AGX3B disassembly to prove zero loads target `0x100000000` and all memory accesses exclusively target `0x4000000000`, `0x5000000000`, and `0x6000000000`.
12. **Isolation limit (compile-only vs hardware E2E)**:
    - Offline compilation + `spirv-val` + `AGX3b.xml` disassembly + CDM round-trip verification proves shader compilation, ABI encoding, and metadata integrity, but does **not** prove live J516c GPU execution, UAT mapping, cache coherency, or display scanout (`executed_on_device: false`).

## Offline Build Command

```sh
umask 077
python3 -B firmware/agx/present/compile_present.py \
  --mesa-src "$MESA" \
  --mesa-cache /path/to/private/mesa-cache \
  --out /path/to/private/present-out
```

Optional flags:
- `--mesa-tools <dir>`: reuse a prebuilt Mesa native-tools root instead of `--mesa-src`.
- `--usc-code-va <hex>`: override `usc_code_va` (default `0x10000100000`, must be 16 KiB aligned inside the 4 GiB USC window starting at `0x10000000000`).
