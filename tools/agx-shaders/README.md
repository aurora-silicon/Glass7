# Glass7 Direct3D 9 -> Mesa NIR -> G15C AGX3B Shader Translation (`tools/agx-shaders`)

Standalone, fail-closed Direct3D 9 Shader Model 2.0 (`vs_2_0` / `ps_2_0`) shader
translation, dynamic compilation, content-addressed caching, and
physical-compatible export pipeline targeting **J516c (`AGX_CHIP_G15C` /
`AGX_ISA_ENCODING_AGX3B` / HAL200)**.

See [FAILURE_MODES.md](FAILURE_MODES.md) for the documented failure model and
enforced invariants.

## Pipeline Architecture

```text
D3D9 SM 2.0 token stream (tools/d3dprobe/g7d3d_abi.h or raw .dx9 DWORDs)
  -> d3d9_bc.py              (strict SM 2.0 decoder, validator, disassembler)
  -> d3d9_to_glsl.py         (cross-stage VS<->PS linker & Vulkan 1.2 GLSL 450 emitter)
  -> glslangValidator        (Vulkan 1.2 SPIR-V)
  -> spirv-val               (SPIR-V validation)
  -> g7_agx_shader_compiler  (pinned local Aurora Mesa LLVM-free backend:
                              spirv_to_nir -> nir_validate_shader -> NIR dumps
                              -> agx_nir_lower_uvs / agx_nir_lower_tilebuffer
                              -> agx_compile_shader_nir(AGX_CHIP_G15C, AGX3B)
                              -> G15C containers + 16 KiB USC helper + 4 Ioto programs
                              + linked VIT + VDM state update + AGX3b.xml disasm)
  -> G15CShaderCache         (content-addressed, atomic, SHA-256-verified on every hit)
  -> Physical-compatible exports:
       - program.g7sb        (fixed-width LE binary bundle with SHA-256 attestation)
       - g7_render_bundle.h  (directly compatible with firmware/agx/render/g7_render.h)
       - vs.nir, fs.nir, vs.agx.nir, fs.agx.nir, *.agx3b.asm, shader_program.json
```

## Validated & Supported D3D9 SM 2.0 Subset

* **Shader profiles**: Strictly `vs_2_0` (`0xFFFE0200`) and `ps_2_0` (`0xFFFF0200`).
* **Declarations & constants**:
  * VS inputs (`dcl`): `POSITION0`, `COLOR0`, `TEXCOORD0`, `TEXCOORD1` mapped to
    `G7Vertex` pull buffers (32 B for `POSITION0`+`COLOR0`, 48 B with `TEXCOORD0`,
    64 B with `TEXCOORD1`).
  * PS inputs (`dcl`): `v0` (`COLOR0`), `t0` (`TEXCOORD0`), `t1` (`TEXCOORD1`),
    verified against VS written outputs (`oD0`, `oT0`, `oT1`).
  * Compile-time `def c0..c31` (finite IEEE-754 float4, folded inline with exact
    bit preservation via `uintBitsToFloat`).
  * Runtime float4 constants `c0..c31` (up to 24 active runtime `vec4` slots per
    stage, packed into G15C Ioto uniform ranges sourced from `G7R_DATA_VA`).
  * `D3DSIO_COMMENT` (bounds-checked & skipped) and `D3DSIO_NOP`.
* **Registers**: `r0..r11`, `c0..c31`, VS `oPos` (required `.xyzw`) / `oD0` /
  `oT0` / `oT1`, PS `oC0` (required full `.xyzw` via `mov`, matching strict Win7
  `d3d9.dll` `ps_2_0` validation).
* **Opcodes**:
  * Shared VS & PS: `mov`, `add`, `sub`, `mul`, `mad`, `dp3`, `dp4`, `min`,
    `max`, `frc`, `abs`, `rcp`, `rsq`, `exp`, `log`, `pow`, `nrm`, `crs`,
    `m4x4`, `m4x3`, `m3x4`, `m3x3`, `m3x2`, `sincos` (SM 2.0 4-operand form).
  * VS-only: `sge`, `slt`.
  * PS-only: `lrp`, `cmp`, `dp2add`.
* **Modifiers**: Arbitrary 4-channel swizzles, partial write masks, `_sat`,
  `_pp` (promoted to fp32), and source modifiers `NONE`, `NEG`, `BIAS`,
  `BIASNEG`, `SIGN`, `SIGNNEG`, `COMP`, `X2`, `X2NEG`, `ABS`, `ABSNEG`.
* **Coordinate convention**: `y_flip=True` by default to match
  `firmware/agx/render/g7_render_encode.c`'s positive viewport `sy = +vp_h/2`
  (Vulkan NDC). Configurable via `--no-y-flip` / `CompileOptions(y_flip=False)`
  and included in both the cache key and `g7s_d3d9_shader_abi.flags`.

## Physical-Compatible `G7R_DATA_VA` Constant ABI & Concrete APIs

All runtime D3D9 float4 constants reside inside the previously unused
`0x0400..0x07FF` gap of `firmware/agx/render/g7_render.h`'s 64 KiB `G7R_DATA_VA`
(`0x40_0000_0000`) arena (already mapped in 42/42 UAT and PoC-cleaned per frame
by `g7_render_submit_frame()`):

| Window | Offset in `G7R_DATA_VA` | GPU VA | Size | Purpose |
| --- | --- | --- | --- | --- |
| VS constants (`c0..c31`) | `0x0400` | `0x40_0000_0400` | 512 B | D3D9 VS runtime float4 constants |
| PS constants (`c0..c31`) | `0x0600` | `0x40_0000_0600` | 512 B | D3D9 PS runtime float4 constants |

### Resident point images

The offline compiler accepts the two-sampler pixel shader in
[the Windows workload](../../drivers/graphics/wddm/draw_verify.inc) with
`--point-clamp` or `CompileOptions(point_clamp=True)`. Plain `texld rN,tN,sN`
uses t0/t1 and declared 2D s0/s1 inputs. The compiler emits bounded AGX
device loads, with no sampler heap. Bits 2 and 3 of the authenticated ABI
flags indicate which source images the program requires.

After installing the program and before submitting any frame, call
`g7s_stage_point_image` for every active bank. Supply tightly packed
0xAARRGGBB words in a separate buffer. Width and height must each be
1, 2, 4, 8 or 16. The uploader replicates the texels into a 16×16
BGRA8 tile at data offset 0x800 or 0xc00. Clamp and nearest sampling
on that tile preserve the original samples. Both banks survive subsequent
frame encodes. Only update an idle context. Re-upload after replacing the
installed program, which clears the data arena.

The offline run compiles the exact Windows pixel shader, checks its reference
colors and verifies two submissions through the GPU page tables with one
upload. Windows still uses the software texture path. This check does not
execute the compiled shader on the M3 Max.

### Concrete C API (`g7_agx_shader_abi.h` / `g7_agx_shader_abi.c`)

Strictly freestanding C11 with zero floating-point types/instructions
(verified against `--target=aarch64-windows-msvc -ffreestanding -mstrict-align`):

* `g7s_d3d9_validate_tokens()` / `g7s_d3d9_validate_linkage()`: Freestanding
  SM 2.0 token stream and cross-stage linkage validation.
* `g7s_validate_binary_bundle()`: Strict fail-closed `.g7sb` binary verifier
  with pure-C SHA-256 attestation. Produces a zero-copy
  `struct g7_render_program_bundle` view directly consumable by
  `g7_render_validate_bundle()`, `g7_render_install_program()`, and
  `g7_render_submit_init()`.
* `g7s_stage_vs_const_bits()`, `g7s_stage_ps_const_bits()`,
  `g7s_stage_consts_from_abi()`: Bounds-checked, finite-checked IEEE-754 bit
  staging into `data_cpu + G7S_{VS,PS}_CONST_OFF`.

### Security Model (No Unsafe Firmware Loading)

* `g7s_validate_binary_bundle()` enforces `G7S_VERIFY_REQUIRE_PINNED_SHA256` by
  default and rejects `expected_sha256 == NULL` with `G7S_ERR_UNPINNED`.
* Untrusted guest Windows processes must **never** upload arbitrary AGX machine
  code or unpinned `.g7sb` blobs into firmware UX pages (`G7R_USC_CODE_VA`).
  Dynamic host compilation + cache produces attested bundles whose SHA-256 is
  pinned before firmware integration (matching `firmware/agx/present/desktop.py`).

## Usage & Repeatable Offline E2E Verification

Keep `MESA`, `AURORASILICON`, and `PRIV` outside all Git repositories (`umask 077`):

```sh
umask 077

# 1. Inspect & translate real tools/d3dprobe VS+PS token streams to GLSL 450
python3 -B tools/agx-shaders/agx_shaders.py translate --from-d3dprobe

# 2. Dynamically compile, cache, and export real tools/d3dprobe shaders to G15C AGX3B
python3 -B tools/agx-shaders/agx_shaders.py compile \
  --from-d3dprobe \
  --mesa-src "$MESA" \
  --mesa-cache "$PRIV/mesa-cache" \
  --shader-cache "$PRIV/shader-cache" \
  --export "$PRIV/d3dprobe-export" --force

# 3. Run the full verifiable offline E2E suite (produces $PRIV/e2e/e2e_receipt.json)
python3 -B tools/agx-shaders/e2e_verify.py \
  --glass "$AURORASILICON" \
  --mesa-src "$MESA" \
  --mesa-cache "$PRIV/mesa-cache" \
  --out "$PRIV/e2e" --force
```

## Documented Limitations & Honest Qualification Boundary

* **Rejected / Unsupported D3D9 features (all fail closed)**:
  * Texture filtering beyond point/clamp, mipmapping, cube and volume
    textures, projected or biased samples, and hardware sampler heaps.
  * Fragment discard (`texkill`): sets `tag_write_disable` / `writes_sample_mask`,
    incompatible with `AGX_PASS_TYPE_OPAQUE` in `g7_render_encode.c`.
  * Dynamic flow control (`if`/`ifc`/`rep`/`loop`/`call`/`break`/`ret`),
    predication (`setp` / bit 28), co-issue (bit 30), relative addressing (`a0.x`),
    derivatives (`dsx`/`dsy`), MRT (`oC1..oC3`), depth output (`oDepth`),
    `ps_1_x` / `vs_1_x` / `sm_2_x` / `sm_3_0`, and SM 4.0+ DXBC containers.
  * Shaders exceeding 24 simultaneous runtime `c0..c31` registers per stage,
    spilling to scratch/spectpr, requiring a preamble, or emitting FS `rodata`.
* **Vertex upload**. The render encoder interleaves 32-byte position and
  color records with zero, one or two float4 coordinate planes for 32, 48
  or 64 byte strides. The host submission check reads back all six vertices
  through the UAT for each compiled program, including a shader that uses
  TEXCOORD1 without TEXCOORD0. The 64-byte layout reserves both planes.
* **No claim of runtime silicon execution**:
  * All E2E receipts set `"executed_on_device": false`.
  * Offline verification proves D3D9 SM 2.0 ingestion and math, Vulkan 1.2 SPIR-V
    validity, Mesa NIR validity, G15C AGX3B codegen and `AGX3b.xml` disassembly,
    cache determinism and tamper rejection, freestanding ARM64 COFF compliance,
    and conformance with real 42/42 UAT + `agxw_g15_job` + all 5 Aurora Mesa
    AGX3B stream validators. The separate [J516c RAM trial](../../firmware/agx/SHADER_TRIAL.md)
    records hardware execution of the pinned `d3dprobe_sm20` pair. Other
    compiler outputs still require independent hardware qualification.
