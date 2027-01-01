# Host Metal 1:1 3D Render3D Twin & Shader Runtime Failure Modes (`render3d_metal`)

Documented before writing any code or tests for the Glass7 Render3D v2 host
macOS Metal backend (`tools/console/g7_render3d.metal`,
`tools/console/render3d_metal.h`, `tools/console/render3d_metal.m`,
`tools/console/G7Render3dHost.inc`, and
`tools/console/e2e_render3d_metal_test.m`), per `AGENTS.md`.

Every failure mode below must fail closed cleanly before mutating Metal GPU
state, before submitting invalid command buffers, before advancing
`COMPLETED_SEQ`, or before reporting a pass.

---

## Architecture Summary

`render3d_metal` implements the 1:1 macOS Apple Silicon Metal hardware 3D
backend and Aurora CSM BAR2 `+0x640..+0x67C` register handler for Glass7's
Render3D v2 pipeline (`ID = 0x47373344 "G73D"`, `VERSION = 0x00020001`,
command magic `0x33443747 "G7D3"`):

1. **BAR2 MMIO Engine (`G7Render3dHost.inc`)**: Exposes `+0x640..+0x67C`
   (`ID`, `VERSION`, `CAPS`, `STATUS`, `RING_GPA_LO/HI`, `RING_BYTES <= 262144`,
   `DOORBELL`, `COMPLETED_SEQ`, `LAST_ERR`, `BATCH_COUNT`, `DRAW_COUNT`,
   `FAULT_COUNT`, `GPU_US_LO/HI`, `RESET = 0x52535433`). Snapshots the guest
   command ring atomically, validates GPAs against guest RAM limits, executes
   the batch on the Metal GPU, updates telemetry, and enforces clean soft/hard
   fault semantics.
2. **Metal 3D Resource & Pipeline Runtime (`render3d_metal.{h,m}` + `g7_render3d.metal`)**:
   - Manages cached `MTLTexture` (RT, DS, 2D, Cube, mipmapped), `MTLBuffer`
     (VB/IB/UBO + 256-byte-aligned per-draw constant ring), `MTLDepthStencilState`,
     `MTLSamplerState` (point/linear/aniso up to 16x, wrap/mirror/clamp/border),
     and `MTLRenderPipelineState` objects.
   - Executes all 9 Render3D opcodes: `1=CLEAR`, `2=BIND_RT`, `3=UPLOAD_BUF`,
     `4=UPLOAD_TEX`, `5=SET_SHADER`, `6=SET_STATE`, `7=DRAW`, `8=SYNC_READ`,
     `9=DISCARD_RES`.
   - Translates real Direct3D 9 SM 2.0/3.0 DWORD shader bytecode (`vs_2_0`,
     `vs_2_x`, `vs_3_0`, `ps_2_0`, `ps_2_x`, `ps_3_0`) on the fly to Metal
     Shading Language (MSL), compiles via `newLibraryWithSource:options:error:`
     in IEEE-safe math mode, and caches compiled `MTLFunction` objects by
     SHA-256 digest with bounded LRU eviction.

---

## 1. BAR2 Register Map, Command Stream & Guest Physical Memory Failures

1. **FM-3D-01 — BAR2 register offset drift or collision with `accel2d` (`+0x610..+0x63C`)**:
   - Any Render3D register below `0x640` collides with `accel2d_abi.h`
     (`G7_2D_REG_END == 0x63C`); any register beyond `0x67C` drifts from the
     locked v2.1 contract.
   - *Mitigation*: Lock every offset `+0x640..+0x67C` and all struct sizes with
     `_Static_assert` in `render3d_metal.h`.
2. **FM-3D-02 — Invalid batch magic, version mismatch, truncated header, or oversized ring**:
   - A guest submitting `magic != 0x33443747 ("G7D3")`, `version != 0x00020001`,
     `ring_bytes > 262144`, `total_bytes > ring_bytes`, `total_bytes < sizeof(hdr)`,
     or `cmd_bytes != total_bytes - sizeof(hdr)` could trigger OOB reads or
     garbage command interpretation.
   - *Mitigation*: Pre-validate the entire command ring header and walk every
     `G7_3D_CMD_HDR` (checking `size_bytes >= 8`, 8-byte alignment, opcode in
     `1..9`, and exact sum `offset == cmd_bytes`) BEFORE mutating any resource
     or encoding Metal commands. Reject with `G7_3D_ERR_MAGIC` / `G7_3D_ERR_BATCH`,
     increment `FAULT_COUNT`, set `STATUS = IDLE | FAULT`, leave `COMPLETED_SEQ`
     unchanged, and allow the next valid batch to succeed.
3. **FM-3D-03 — Out-of-bounds, unaligned, or firmware-carveout guest physical address (GPA)**:
   - A guest pointing `RING_GPA`, `UPLOAD_BUF.data_gpa`, `UPLOAD_TEX.data_gpa`,
     `SET_SHADER.bytecode_gpa/const_gpa`, or `SYNC_READ.dst_gpa` to address `0`,
     outside guest RAM bounds, overflowing 64-bit `gpa + len`, or into the
     firmware carveout / PCI hole would crash the host process with SIGSEGV.
   - *Mitigation*: Route every guest physical memory read/write through checked
     `guest_read` / `guest_write` callbacks that verify `gpa != 0`, overflow-safe
     `gpa + size >= gpa`, and every 4 KiB page validity before copying a single
     byte. Return `G7_3D_ERR_GUEST_MEM` cleanly without touching Metal state.
4. **FM-3D-04 — Non-monotonic doorbell sequence or doorbell while `BUSY`**:
   - Replaying an old sequence number or writing `DOORBELL` while another batch
     is executing causes race conditions or duplicate draws.
   - *Mitigation*: Require `doorbell == completed_seq + 1` (wrapping `0xFFFFFFFF -> 1`)
     when idle, reject concurrent doorbells while `BUSY` with `G7_3D_ERR_BUSY`,
     and reject non-monotonic doorbells with `G7_3D_ERR_SEQ`.
5. **FM-3D-05 — Incomplete or partial `RESET` leaving stale Metal state or hung fault latch**:
   - Writing any value other than `0x52535433 ("RST3")` to `G7_3D_REG_RESET`
     must be ignored; writing `0x52535433` must wait for any in-flight GPU work,
     discard all cached buffers/textures/RTs/DSs, reset render state to D3D9
     defaults, clear `FAULT` and `LAST_ERR`, reset counters/sequences to 0, and
     return to `G7_3D_STATUS_IDLE`.
6. **FM-3D-06 — `render3d_abi.h` coexistence and ABI skew**:
   - `drivers/graphics/wddm/render3d_abi.h` is owned by P2A. If absent at build
     time, fallback definitions must match the locked BAR2 + command contract
     1:1; if present, `__has_include` guards avoid redefinition collisions.
   - *Mitigation*: Guard `render3d_metal.h` cleanly with `#if __has_include(...)`
     and exact `_Static_assert` checks on all locked register offsets, magics,
     versions, capability bits, and command opcodes.

---

## 2. D3D9 vs Metal Coordinate Systems, Depth Range, Half-Pixel Offset & Winding

7. **FM-3D-07 — D3D9 vs Metal NDC Y-orientation mismatch**:
   - Both Direct3D 9 and Metal define Normalized Device Coordinates (NDC) with
     `x in [-1, +1]` (left-to-right), `y in [-1, +1]` (**bottom-to-top**: `+1`
     maps to viewport top / texture row `0`, `-1` maps to viewport bottom /
     texture row `H-1`), and texture/window `(0, 0)` at top-left.
   - Flipping Y unconditionally for standard clip-space vertices mirrors all 3D
     geometry vertically; conversely, failing to flip Y for pre-transformed
     screen-space `POSITIONT` vertices (where `y = 0` is top and `y = H` is
     bottom) inverts 2D/UI quads!
   - *Mitigation*:
     - Standard clip-space VS outputs (`POSITION`) pass Y unflipped by default,
       with an explicit `ndc_y_flip` state toggle (negating `position.y` and
       flipping `frontFacingWinding`) for callers delivering OpenGL/AGX-style
       Y-inverted clip space.
     - Pre-transformed `POSITIONT` vertices explicitly map
       `ndc_x = ((x - vp_x) / vp_w) * 2.0 - 1.0` and
       `ndc_y = 1.0 - ((y - vp_y) / vp_h) * 2.0` (with `w = 1.0 / rhw` if `rhw != 0`).
8. **FM-3D-08 — Clip-space Z `[0, 1]` range vs OpenGL `[-1, 1]`**:
   - Direct3D 9 and Metal BOTH use clip-space `0 <= z <= w` (NDC `z in [0, 1]`).
     Applying an OpenGL `(z + w) * 0.5` remap corrupts depth values and breaks
     depth occlusion and near-plane clipping.
   - *Mitigation*: Preserve D3D9 `z` directly in `[0, w]` and configure
     `MTLViewport` with exact `znear = vp_min_z`, `zfar = vp_max_z` (clamped
     to `[0.0, 1.0]`, default `[0.0, 1.0]`).
9. **FM-3D-09 — D3D9 half-pixel center offset (`(0, 0)` vs `(0.5, 0.5)`)**:
   - D3D9 places pixel `(0, 0)`'s sample center at `(0.0, 0.0)`, whereas Metal
     places pixel `(0, 0)`'s sample center at `(0.5, 0.5)`. Without optional
     compensation, D3D9 apps that emit texel-aligned quads spanning `[-0.5, W-0.5]`
     experience a 0.5-texel blur/shift on Metal.
   - *Mitigation*: Expose explicit `half_pixel_offset` state bit. When set:
     - For `POSITIONT`, shift screen `(x, y)` by `(+0.5, +0.5)` prior to NDC
       conversion.
     - For clip-space VS outputs, shift `pos.x += pos.w / vp_w` and
       `pos.y -= pos.w / vp_h` (equivalent to `+0.5` px right and `+0.5` px down
       in window space so D3D9 `x = -0.5` lands on Metal `x = 0.0`).
     When cleared, apply zero offset so clip-space NDC coordinates map verbatim.
10. **FM-3D-10 — Backface culling & front-face winding inversion**:
    - D3D9 treats clockwise (CW) triangles in window space (Y-down) as
      front-facing (`D3DCULL_CCW` culls counter-clockwise back faces;
      `D3DCULL_CW` culls clockwise faces). Metal's default `frontFacingWinding`
      is `MTLWindingClockwise` (matching D3D9 when window Y is down), but if
      `ndc_y_flip` is enabled, screen-space winding reverses.
    - *Mitigation*: Explicitly call `[enc setFrontFacingWinding:]` on every
      render pass (`MTLWindingClockwise` normally, `MTLWindingCounterClockwise`
      when `ndc_y_flip` is active) and map `D3DCULL_NONE -> MTLCullModeNone`,
      `D3DCULL_CCW -> MTLCullModeBack`, `D3DCULL_CW -> MTLCullModeFront`.
11. **FM-3D-11 — Out-of-bounds viewport or scissor rectangle causing Metal API validation abort**:
    - Metal asserts `scissor.x + scissor.width <= rt_width` and
      `scissor.y + scissor.height <= rt_height` (with width/height > 0 when
      enabled, or empty scissor discarding all fragments). Passing unclipped
      D3D9 scissor coordinates aborts the host process inside Metal validation.
    - *Mitigation*: Clamp scissor rectangles strictly against `[0, rt_width] x
      [0, rt_height]`. If the clamped scissor rect is empty (`left >= right` or
      `top >= bottom`), skip issuing the Metal draw call cleanly (0 pixels
      touched, zero Metal error) while still counting the validated draw.
    - Clamp `vp_min_z`/`vp_max_z` to finite `[0.0, 1.0]` and reject NaN/Inf
      viewport dimensions (`vp_w <= 0` or `vp_h <= 0` defaults safely to RT size
      or fails validation).
12. **FM-3D-12 — Arbitrary non-power-of-two / Retina resolutions (e.g. `320x240`, `1728x1117`)**:
    - Hardcoding 128x128 or power-of-two assumptions or rounding stride down
      causes torn scanlines or cropped readbacks on arbitrary display modes like
      `1728x1117`.
    - *Mitigation*: Support arbitrary `1..8192` x `1..8192` RTs/DSs, validate
      `pitch >= width * bpp`, and compute exact per-row readback strides for
      `getBytes:bytesPerRow:fromRegion:mipmapLevel:`.

---

## 3. Depth / Stencil Format & Apple Silicon Hardware Constraints

13. **FM-3D-13 — `MTLPixelFormatDepth24Unorm_Stencil8` unsupported on Apple Silicon**:
    - Apple Silicon GPUs (M1–M5) report `device.depth24Stencil8PixelFormatSupported == NO`.
      Creating a `Depth24Unorm_Stencil8` texture directly fails or triggers a
      Metal validation crash.
    - *Mitigation*: Probe `device.isDepth24Stencil8PixelFormatSupported` at init;
      on Apple Silicon map guest `G7_3D_FMT_D24S8` transparently to
      `MTLPixelFormatDepth32Float_Stencil8` (and always allocate depth/stencil
      textures with `MTLStorageModePrivate` as required by Metal on macOS).
14. **FM-3D-14 — Depth/stencil attachment mismatch with active render pipeline descriptor**:
    - Metal requires `pipelineDesc.depthAttachmentPixelFormat` and
      `pipelineDesc.stencilAttachmentPixelFormat` to match the render pass
      attachments identically (including `MTLPixelFormatInvalid` when no DS is
      bound, or `Invalid` stencil when DS is `Depth32Float` without stencil).
    - *Mitigation*: Include both `rt_pixel_format` and `ds_pixel_format` in the
      PSO cache key, and set `stencilAttachmentPixelFormat = ds_has_stencil ?
      ds_pixel_format : MTLPixelFormatInvalid`. When `ds_res_id == 0`, force
      depth test/write and stencil off in the effective `MTLDepthStencilState`
      key.
15. **FM-3D-15 — Depth/stencil dimension mismatch between bound RT and DS**:
    - Metal requires depth/stencil attachment dimensions to be `>=` color RT
      dimensions (and strictly matching for reliable rasterization).
    - *Mitigation*: Validate `ds_width >= rt_width && ds_height >= rt_height`
      (and auto-reallocate DS if `BIND_RT` changes dimensions on the same DS
      resource ID).

---

## 4. Texture Formats, Swizzling, DXT1/3/5 (BC1/2/3), Mipmaps & Cubemaps

16. **FM-3D-16 — DXT1/DXT3/DXT5 (`BC1_RGBA`/`BC2_RGBA`/`BC3_RGBA`) pitch, small-mip, and buffer-overrun hazards**:
    - Block-compressed formats operate on `4x4` pixel blocks (8 bytes/block for
      DXT1/BC1, 16 bytes/block for DXT3/BC2 and DXT5/BC3).
    - Passing pixel-row pitch instead of block-row pitch (`ceil(mip_w/4) * block_bytes`)
      or rounding `MTLRegion` width/height up to multiples of 4 on `2x2` or `1x1`
      mip levels violates Metal's `replaceRegion:` contract and corrupts mip
      tails or faults.
    - *Mitigation*:
      - Check `[device supportsBCTextureCompression]` at init. When supported
        (true on Apple Silicon macOS), allocate native `MTLPixelFormatBC1_RGBA`,
        `MTLPixelFormatBC2_RGBA`, `MTLPixelFormatBC3_RGBA` (or `_sRGB`). Provide
        a clean software BC1/BC2/BC3 -> `BGRA8Unorm` fallback path if running on
        a device without BC support.
      - Compute `mip_w = max(1, w >> level)`, `mip_h = max(1, h >> level)`,
        `blocks_x = (mip_w + 3) / 4`, `blocks_y = (mip_h + 3) / 4`.
      - Validate `src_pitch >= blocks_x * block_bytes` (defaulting to tight
        `blocks_x * block_bytes` when `src_pitch == 0`) and
        `data_bytes >= (blocks_y - 1) * src_pitch + blocks_x * block_bytes`
        before uploading. Pass exact `MTLRegionMake2D(0, 0, mip_w, mip_h)` to
        `replaceRegion:`.
17. **FM-3D-17 — Non-BGRA8 channel swizzling (`L8`, `A8`, `XRGB8`)**:
    - D3D9 defines:
      - `L8` -> `(L, L, L, 1.0)` (whereas raw Metal `R8Unorm` returns `(L, 0, 0, 1.0)`!)
      - `A8` -> `(0.0, 0.0, 0.0, A)` (whereas raw Metal `R8Unorm` returns `(A, 0, 0, 1.0)`!)
      - `XRGB8` (`X8R8G8B8`) -> `(R, G, B, 1.0)` (ignoring undefined alpha byte `X`!)
    - *Mitigation*: Create hardware-swizzled `MTLTexture` views via
      `newTextureViewWithPixelFormat:textureType:levels:slices:swizzle:`:
      - `L8`: `R8Unorm` with `(Red, Red, Red, One)`
      - `A8`: `R8Unorm` with `(Zero, Zero, Zero, Red)`
      - `XRGB8`: `BGRA8Unorm` with `(Red, Green, Blue, One)` (and force `0xFF`
        alpha on `SYNC_READ` of `XRGB8` render targets).
18. **FM-3D-18 — Cubemap face ordering, non-square rejection, and 2D-vs-Cube shader binding mismatch**:
    - Metal requires cubemap textures to have `width == height` and `cube_face in 0..5`
      (`+X, -X, +Y, -Y, +Z, -Z`, identical to D3D9 `D3DCUBEMAP_FACES`).
    - Binding a `MTLTextureTypeCube` into a shader parameter declared as
      `texture2d<float>` (or vice versa) causes a Metal GPU fault / validation
      crash!
    - *Mitigation*: Reject non-square cubemaps or `cube_face >= 6` with
      `G7_3D_ERR_TEX`. Maintain disjoint texture binding slots: `texture(0..7)`
      strictly for 2D textures and `texture(8..15)` strictly for Cube textures,
      with valid 1x1 dummy fallback textures bound to every inactive slot.
19. **FM-3D-19 — Mipmap level bounds & incomplete mip chain sampling**:
    - Uploading `mip_level >= mip_levels` or exceeding `floor(log2(max(w, h))) + 1`
      causes Metal out-of-range exceptions.
    - *Mitigation*: Clamp/validate `mip_levels <= max_mips_for_dims(w, h)` and
      `mip_level < tex->mip_levels`; reject out-of-range uploads with
      `G7_3D_ERR_TEX`. Reallocate texture if geometry/format/type/mip_levels
      changes on an existing `tex_id`.
20. **FM-3D-20 — Sampler anisotropy and border color limits**:
    - Metal clamps `maxAnisotropy` to `[1, 16]` and requires `mipFilter != NotMipmapped`
      for anisotropy > 1 on some pipelines; Metal native border colors are
      restricted to `TransparentBlack`, `OpaqueBlack`, and `OpaqueWhite`.
    - *Mitigation*: Clamp `max_aniso` to `[1, 16]`, map arbitrary `border_argb`
      deterministically to the nearest Metal `MTLSamplerBorderColor`
      (`a == 0 -> TransparentBlack`, `rgb >= 0x808080 -> OpaqueWhite`, else
      `OpaqueBlack`), and cache `MTLSamplerState` by full normalized key.
21. **FM-3D-21 — Unbound texture sampler returning undefined memory or crashing shader**:
    - D3D9 allows shaders or fixed-function stages to sample an unbound stage
      (returning `(0, 0, 0, 1)` or transparent black safely).
    - *Mitigation*: Pre-create a 1x1 `MTLTextureType2D` dummy texture (black,
      alpha 1) and a 1x1 `MTLTextureTypeCube` dummy texture at init, and bind
      them to all unbound `texture(0..7)` / `texture(8..15)` slots plus a
      default point-clamp sampler to unbound `sampler(0..7)` slots.
22. **FM-3D-22 — Modifying a texture while it is referenced by an open render pass**:
    - Calling `replaceRegion:` on a `MTLStorageModeShared` texture that is
      already scheduled for reading or writing in an uncommitted `MTLCommandBuffer`
      creates a CPU/GPU data race!
    - *Mitigation*: Before `UPLOAD_TEX` mutates an existing texture (or
      `UPLOAD_BUF` mutates an existing VB/IB) that was used in the current
      uncommitted command buffer, flush & commit the in-flight command buffer
      and wait for GPU completion (or allocate a fresh backing object) so CPU
      writes never race with prior GPU draws!

---

## 5. Dynamic D3D9 SM 2.0/3.0 Bytecode -> MSL Translator & Shader Cache Failures

23. **FM-3D-23 — Malformed, truncated, or unsupported D3D9 bytecode tokens**:
    - Truncated streams, missing `D3DSIO_END` (`0x0000FFFF`), trailing tokens,
      unsupported version tokens (not `vs_1_1`/`vs_2_0`/`vs_2_x`/`vs_3_0`/
      `ps_2_0`/`ps_2_x`/`ps_3_0`), stage mismatch (VS bytecode submitted to PS
      stage or vice versa), out-of-range register indices (`r >= 32`,
      `c >= 256`, `s >= 8`, `b >= 16`, `i >= 16`), unmatched `if`/`else`/`endif`
      or `rep`/`endrep` nesting, excessive control-flow depth, or non-finite
      `def` float bits could emit broken MSL or crash the translator.
    - *Mitigation*: Validate every token, instruction length, register bound,
      operand count, and control-flow stack strictly BEFORE generating MSL.
      Reject with `G7_3D_ERR_SHADER_BYTECODE`, leave the previously bound shader
      untouched (or cleanly fail the batch without crashing), and increment
      `FAULT_COUNT`.
24. **FM-3D-24 — D3D9 instruction semantic traps vs MSL**:
    - **`lrp dst, s0, s1, s2`**: D3D9 computes `s0 * s1 + (1 - s0) * s2`
      (i.e. `mix(s2, s1, s0)` — OPPOSITE argument order from MSL `mix(a, b, t)`!).
    - **`cmp dst, s0, s1, s2`**: D3D9 computes `(s0 >= 0.0) ? s1 : s2` per
      component (note `>= 0.0`, NOT `> 0.0`!).
    - **`dp2add dst, s0, s1, s2`**: Official Microsoft `d3d9types.h` opcode is
      `0x005A` (`90`); computes `dot(s0.xy, s1.xy) + s2.x` replicated to `.xyzw`!
    - **`texkill src`**: Kills fragment if `any(src.xyz < 0.0f)` (ONLY `x, y, z`,
      NOT `w`!).
    - **`rcp` / `rsq` / `log` / `pow` / `nrm` singularities**: D3D9 defines
      `rsq(x) = 1/sqrt(|x|)`, `log(x) = log2(|x|)`, `pow(a, b) = exp2(b * log2(|a|))`
      (with `pow(0, 0) = 1`, `rcp(0) = FLT_MAX`, `nrm(0) = 0`), avoiding NaN
      poisoning on zero-length normals or negative inputs.
    - **`sincos`**: SM 2.0 encodes 4 operands (`dst, src0, cA, cB`), while SM 3.0
      encodes 2 operands (`dst, src0`); writes `.x = cos(src0.x)`, `.y = sin(src0.x)`.
    - **`m4x4`/`m4x3`/`m3x3`/`m3x4`/`m3x2`**: Uses consecutive rows `src1[0..R-1]`
      (validating `reg_num + R <= max_reg`!).
    - **`def` inline constants overriding runtime `cN`**: Bytecode `def cN, ...`
      values must take precedence over host `c[N]` registers inside the shader
      body without corrupting the host's runtime `c[N]` table for other shaders.
    - *Mitigation*: Implement dedicated safe MSL helper functions in the generated
      shader preamble (`g7_rcp`, `g7_rsq`, `g7_log`, `g7_pow`, `g7_nrm`,
      `g7_sincos`), honor exact D3D9 operand orders and `>= 0` rules, support
      both SM 2.0 (4-op) and SM 3.0 (2-op) `sincos`, and initialize local shadow
      constants from `def` tokens cleanly.
25. **FM-3D-25 — Dynamic MSL compilation failure & fail-closed recovery**:
    - If `newLibraryWithSource:options:error:` ever fails on generated MSL, an
      unhandled `nil` library would dereference nil or abort the host.
    - *Mitigation*: Compile with explicit `MTLCompileOptions` (`MTLMathModeSafe`
      / `fastMathEnabled = NO`), check `lib != nil && fn != nil`, log the exact
      `NSError`, record `G7_3D_ERR_SHADER_COMPILE`, do NOT cache the failed
      entry, and fail the batch cleanly while preserving engine stability for
      subsequent valid batches (and allowing fallback to fixed-function if the
      guest switches back via `SET_SHADER mode=FIXED`).
26. **FM-3D-26 — Shader / PSO / DSS / Sampler cache unbounded growth or stale-ID aliasing**:
    - Long-running games compile hundreds of shader permutations and PSOs.
      Unbounded arrays overflow memory; evicting a shader cache entry while a
      PSO still references its old slot index causes a mismatched pipeline!
    - *Mitigation*: Use bounded LRU caches (`128` shaders, `256` PSOs, `64`
      depth-stencil states, `128` samplers). Assign every compiled shader entry
      a monotonically increasing 64-bit `shader_uid` (never reused across
      evictions!) and key PSOs by `(vs_uid, ps_uid, ...)`, invalidating any PSO
      referencing an evicted shader entry.
27. **FM-3D-27 — Constant buffer mutation race across multiple draws in one command buffer**:
    - Updating a single shared `MTLBuffer` for `vs_c[256]` / `ps_c[256]` between
      Draw 1 and Draw 2 inside the same uncommitted `MTLCommandBuffer` causes
      Draw 1 to execute with Draw 2's constants!
    - Also, `setVertexBytes`/`setFragmentBytes` has a hard 4096-byte Metal limit.
    - *Mitigation*: Allocate a 4 MiB `MTLStorageModeShared` constant ring buffer
      sub-allocated at 256-byte alignment for every draw's uniforms and `c[256]`
      blocks. If the ring fills mid-batch, flush/commit the current command
      buffer, wait for completion, reset ring offset to 0, and continue seamlessly.
28. **FM-3D-28 — VS/PS inter-stage varying mismatch between fixed-function, SM 2.0, and SM 3.0**:
    - Pairing a fixed-function VS with a dynamic SM 2.0/3.0 PS (or SM 2.0 VS
      with SM 3.0 PS) fails Metal pipeline creation if `[[user(locnN)]]` structs
      differ.
    - *Mitigation*: Enforce ONE canonical `G7R3dVaryings` struct (`position`,
      `color0`, `color1`, `tex0..7`, `fog`) across fixed-function, SM 2.0, and
      SM 3.0 VS/PS entry points.
29. **FM-3D-29 — SM 2.0/3.0 `rep` infinite loop or GPU hang (watchdog timeout)**:
    - A malicious or buggy `rep iN` with `iN.x = 1000000` could trigger macOS
      Metal GPU watchdog reset (5s timeout).
    - *Mitigation*: Clamp D3D9 `rep` iteration count to `[0, 255]` (per D3D9
      SM 2.0/3.0 specification where `iN.x` max repeat count is 255!).
30. **FM-3D-30 — Missing `alpha_test` in dynamic SM 2.0/3.0 pixel shaders**:
    - In D3D9, `D3DRS_ALPHATESTENABLE` applies AFTER the pixel shader writes
      `oC0`, even for programmable SM 2.0/3.0 pixel shaders! Metal has no fixed
      alpha-test hardware block.
    - *Mitigation*: Emit a compact epilogue in every translated PS (and in the
      fixed-function PS) that evaluates `u.alpha_test_enable` / `u.alpha_func` /
      `u.alpha_ref` against `out_color.a` and executes `discard_fragment()` on
      failure!

---

## 6. Render Pass Load/Store Actions, Clears, Primitive Topologies & Vertex Decls

31. **FM-3D-31 — Render pass `MTLLoadActionClear` wiping prior draws in the same batch**:
    - Opening a new render encoder per draw with `MTLLoadActionClear` erases
      earlier draws; conversely, failing to flush a trailing `CLEAR` with zero
      subsequent draws leaves stale pixels in the RT!
    - *Mitigation*:
      - Coalesce full-target `OP_CLEAR` into `pending_clear_mask` (ending any
        currently open encoder first so prior draws are stored with
        `MTLStoreActionStore`).
      - When opening a render pass for a draw: use `MTLLoadActionClear` ONLY for
        attachments present in `pending_clear_mask`, and `MTLLoadActionLoad` for
        all other attachments; clear `pending_clear_mask` once consumed.
      - Keep a single `MTLRenderCommandEncoder` open across consecutive draws
        targeting the same `(RT, mip, slice, DS)`.
      - Flush any unconsumed `pending_clear_mask` before `BIND_RT` switch,
        `SYNC_READ`, `DISCARD_RES`, or end-of-batch!
32. **FM-3D-32 — Sub-rectangle `OP_CLEAR` clearing the whole render target**:
    - Metal's `MTLLoadActionClear` always clears the entire attachment.
    - *Mitigation*: Detect when `OP_CLEAR` specifies a non-empty sub-rectangle
      strictly smaller than the RT/DS; flush any pending full clear, then draw a
      fullscreen clear quad (`g7_r3d_clear_vs`/`g7_r3d_clear_fs`) clipped by
      `MTLScissorRect` with exact color/depth/stencil write masks matching the
      clear flags!
33. **FM-3D-33 — `D3DPT_TRIANGLEFAN` unsupported natively in Metal**:
    - Passing an unmapped primitive enum to `drawPrimitives:` crashes Metal.
    - *Mitigation*: Expand `G7_3D_PRIM_TRIANGLEFAN` (both indexed and
      non-indexed) into triangle-list indices in a ring-allocated staging
      `MTLBuffer` (`uint32_t`) and issue `drawIndexedPrimitives:MTLPrimitiveTypeTriangle`.
34. **FM-3D-34 — Flexible vertex declaration with missing attributes or integer-to-float format mismatch**:
    - A shader reading `COLOR0` or `TEXCOORD0` when the vertex declaration only
      supplies `POSITION` fails Metal validation if `vertexDescriptor.attributes[k]`
      is unset. Binding unnormalized `MTLVertexFormatUChar4` to a `float4`
      attribute triggers a Metal pipeline error.
    - *Mitigation*: Populate every unused canonical attribute `0..15` in
      `MTLVertexDescriptor` from `buffer(4)` with `MTLVertexStepFunctionConstant`
      (`stepRate = 0`) pointing to canonical defaults (`COLOR0 = (1,1,1,1)`,
      `POSITION/TEXCOORD = (0,0,0,1)`, `COLOR1 = (0,0,0,0)`). Map `D3DCOLOR` to
      `MTLVertexFormatUChar4NormalizedBGRA` and validate every element's stream
      index (`< 4`), stride, buffer bounds, and format compatibility before PSO
      creation.
35. **FM-3D-35 — Vertex buffer or index buffer OOB draw parameters**:
    - A draw specifying `start_vertex + vertex_count` or `ib_offset + index_count * idx_size`
      exceeding the uploaded `MTLBuffer.length` can fault the GPU or read
      adjacent allocations.
    - *Mitigation*: Validate `vb != nil`, `stream_offset + stride <= vb.length`
      for non-zero draws, and `ib_offset + index_count * idx_stride <= ib.length`
      (and verify `prim_count > 0`) before encoding the draw.

---

## 7. Command Buffer Error Reporting, Shared Surface Coherency with `accel2d`, & Hygiene

36. **FM-3D-36 — Silent Metal GPU command buffer error (`MTLCommandBufferStatusError`)**:
    - Ignoring `cmd.status != MTLCommandBufferStatusCompleted` hides GPU faults,
      watchdog timeouts, or shader hangs and reports false success.
    - *Mitigation*: Wait for `[cmd waitUntilCompleted]` on batch commit /
      `SYNC_READ`, inspect `cmd.status == MTLCommandBufferStatusCompleted`,
      accumulate real hardware GPU microseconds from `(cmd.GPUEndTime -
      cmd.GPUStartTime) * 1e6`, and on error latch hard `FAULT` (`STATUS = FAULT`,
      `LAST_ERR = G7_3D_ERR_GPU_FAULT`, `FAULT_COUNT++`), logging `cmd.error`.
37. **FM-3D-37 — Shared surface coherency hazard between `render3d` and `accel2d`**:
    - When Windows DWM/D3D9 renders a 3D scene into a surface shared with
      `accel2d` (`G7_3D_CAP_SHARED_VM_WITH_2D`), stale pixels in `accel2d`'s
      64 MiB GPU pool or unread `gpu_dirty` 2D draws cause visible corruption or
      flicker.
    - *Mitigation*: Provide explicit `sync_2d_surface(ctx, surf_id, dir)` hook:
      - Before `BIND_RT` loads a `SHARED_WITH_2D | LOAD_EXISTING` RT from guest
        RAM, invoke `sync_2d_surface(surf_id, TO_CPU)` so `accel2d` flushes any
        pending `gpu_dirty` pixels first.
      - After `SYNC_READ` writes 3D output back to guest RAM for a shared RT,
        invoke `sync_2d_surface(surf_id, FROM_CPU)` so `accel2d` marks the
        surface `cpu_dirty` and re-uploads on its next 2D/DWM composite.
      - Allow `render3d_metal_init` to share the exact same `id<MTLDevice>` and
        `id<MTLCommandQueue>` as `metal.m` and `accel2d.inc`.
38. **FM-3D-38 — ObjC ARC autorelease memory accumulation across thousands of frames**:
    - Creating `MTLRenderPassDescriptor`, `NSString`, and `MTLCommandBuffer`
      objects in C-callable host loops without `@autoreleasepool` leaks memory
      linearly with frame count.
    - *Mitigation*: Wrap every public `g7_r3d_*` entry point (`init`, `submit`,
      `reset`, `destroy`) in `@autoreleasepool { ... }`.
39. **FM-3D-39 — Blending factor/op mismatch between D3D9 and Metal**:
    - Mapping `D3DBLEND_INVSRCALPHA` or `D3DBLENDOP_REVSUBTRACT` incorrectly,
      or forgetting `[enc setBlendColorRed:green:blue:alpha:]` for
      `D3DBLEND_BLENDFACTOR` / `INVBLENDFACTOR`, produces wrong blended RGB/A.
    - *Mitigation*: Map all 15 D3D9 blend factors and all 5 D3D9 blend ops
      (`ADD`, `SUBTRACT`, `REVSUBTRACT`, `MIN`, `MAX`) 1:1 to Metal enums, honor
      `separate_alpha_enable`, apply `blend_factor_argb` via `setBlendColor...`,
      and verify exact blended RGB channels in real GPU E2E Test 2.
40. **FM-3D-40 — E2E verification boundary**:
    - `e2e_render3d_metal_test.m` runs directly on the host Mac's real Apple
      Silicon Metal GPU via the BAR2 +0x640..+0x67C handler (`G7Render3dHost.inc`),
      validating arbitrary resolutions (`320x240` and `1728x1117`), indexed 3D
      quads with hardware depth occlusion + depth-func flip, alpha blending
      (`SRCALPHA`/`INVSRCALPHA`), 8 simultaneous textures + bilinear filtering +
      mipmaps + hardware DXT1/BC1 + cubemap, real on-the-fly SM 2.0 & SM 3.0
      bytecode -> MSL compilation with changing constant buffers & SHA-256 cache
      hits, and negative/rejection recovery tests, emitting a verifiable JSON
      artifact at `<OUT_DIR>/render3d_metal_e2e.json`.
