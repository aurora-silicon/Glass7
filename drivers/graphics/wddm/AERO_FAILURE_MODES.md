# Failure modes for Windows 7 SP1 Feature Level 9_1 and Aero Glass

Documented before implementing the remaining FL 9_1 capabilities, texture
formats, 3D/cube/mip sampling, specular shading, gamma ramp, scanline, and
flip-present paths in the PS20 lab driver (`PS20=1`).

## 1. D3D10Level9 FL 9_1 admission (`d3d10level9.dll`)

* **Missing or inconsistent `D3DCAPS9` bits/minima**: `Caps2` requires
  `D3DCAPS2_FULLSCREENGAMMA` (`0x20000`) and `D3DCAPS2_DYNAMICTEXTURES`;
  `ShadeCaps` requires `D3DPSHADECAPS_SPECULARGOURAUDRGB` (`0x200`);
  `TextureCaps` requires `D3DPTEXTURECAPS_CUBEMAP` (`0x800`) and
  `D3DPTEXTURECAPS_MIPMAP` (`0x4000`) while keeping `POW2` and
  `NONPOW2CONDITIONAL` equal (both clear for full NPOT); `MaxVolumeExtent`
  requires `>= 256`; `MaxTextureRepeat` requires `0` or `>= 128`.
* **DXT2/DXT4 FourCC trap**: Windows 7 SP1 `d3d10level9.dll` maps
  `DXGI_FORMAT_BC2_UNORM` to `D3DDDIFMT_DXT2` (not `DXT3`) and
  `DXGI_FORMAT_BC3_UNORM` to `D3DDDIFMT_DXT4` (not `DXT5`), and maps
  `DXGI_FORMAT_R8_UNORM` to `D3DDDIFMT_L8` (not `A8`). Missing any of
  `L8`, `V8U8`, `Q8W8V8U8`, `V16U16`, `DXT1`, `DXT2`, `DXT4` fails FL 9_1
  with `0x80004002`.
* **Missing sRGB `FORMATOP` bits**: `B8G8R8A8_UNORM_SRGB`,
  `B8G8R8X8_UNORM_SRGB`, and `R8G8B8A8_UNORM_SRGB` require BOTH
  `FORMATOP_SRGBREAD` and `FORMATOP_SRGBWRITE` on `A8R8G8B8` and `X8R8G8B8`;
  `BC1/2/3_UNORM_SRGB` require `FORMATOP_SRGBREAD` on `DXT1`/`DXT2`/`DXT4`.
* **Missing `FORMATOP_CUBETEXTURE` / `FORMATOP_VOLUMETEXTURE`**: `A8R8G8B8`
  and `X8R8G8B8` require both; `L8` requires both; `Q8W8V8U8`, `DXT1`, `DXT2`,
  `DXT4` require `FORMATOP_CUBETEXTURE`.
* **Display-mode bit pollution**: Setting `FORMATOP_DISPLAYMODE` or
  `FORMATOP_3DACCELERATION` on `A8R8G8B8` or non-display formats breaks D3D9
  mode enumeration; `d3d10level9.dll` grants `DISPLAY` and `BACK_BUFFER_CAST`
  to `B8G8R8A8_UNORM`/`R8G8B8A8_UNORM` directly.
* **Post-caps device initialization**: `d3d10level9.dll` closes and reopens
  the adapter, creates a 1x1 or dummy `A8R8G8B8` render target, sets 137
  default render states, invokes `pfnUpdateWInfo` without a NULL check, and
  compiles three built-in `vs_2_0`/`ps_2_0` shaders. Failing any of these
  aborts `D3D10CreateDevice1`.

## 2. Texture subresources, formats, cube, volume, mipmaps & sRGB

* **Cubemap subresource overflow**: A 2048x2048 mipmapped cubemap needs
  `6 * 12 = 72` subresources (`face * mip_levels + mip`), exceeding the
  previous 16-subresource array. Non-multiple-of-6 `SurfCount`, non-square
  faces, or invalid `CubeMapFace >= 6` in `TexBlt` must be rejected.
* **Volume texture size & pitch overflow**: A 256x256x256x4 volume needs
  64 MiB (plus ~9 MiB for mips), exceeding the 16 MiB KMD surface limit and
  requiring 64-bit byte-size arithmetic, explicit `depth`/`slice_pitch`,
  `BoxValid` locking, and `VolBlt` box bounds/overlap checks.
* **DXT block alignment & edge texels**: Block-compressed textures (`DXT1..5`)
  have `ceil(w/4) * block_bytes` row pitch and `ceil(h/4)` block rows, not
  `w * bpp`. Sub-rectangle `Lock(AreaValid)` or `TexBlt`/`Blt` on non-4-aligned
  origins or dimensions smaller than 4x4 (e.g., 1x1/2x2 mip tails) must never
  read out of bounds. `DXT1` must handle both 4-color (`c0 > c1`) and 3-color
  plus transparent (`c0 <= c1`) blocks; `DXT4`/`DXT5` must handle both 8-value
  and 6-value+0/255 alpha palettes.
* **Signed normalized formats (`V8U8`, `Q8W8V8U8`, `V16U16`)**: `-128` and
  `-32768` must map cleanly to `-1.0f` without negating `INT_MIN` or clamping
  away negative values before shader reads.
* **sRGB read/write**: sRGB-to-linear must apply on texture fetch when
  `D3DDDITSS_SRGBTEXTURE != 0` on sRGB-capable formats (RGB only, alpha
  linear), and linear-to-sRGB must apply on RT write (with linear blend when
  alpha blending is enabled) when `D3DDDIRS_SRGBWRITEENABLE != 0`.
* **Mipmap LOD selection**: Zero/degenerate derivatives, `mip_levels == 0`
  (e.g., opened shared surfaces), `MAXMIPLEVEL >= mip_levels`, or non-finite
  `MIPMAPLODBIAS`/`texldb` bias must not produce out-of-range subresource
  indices or NaN blends.
* **Cube direction degeneracy**: `(0, 0, 0)` or non-finite cube coordinates
  must avoid division by zero and pick a well-defined fallback texel.

## 3. Shader Model 2.0, 4-component texcoords & specular shading

* **Truncated `t0..t7` `.zw` lanes**: Windows 7 `dwmcore.dll` packs eight
  bilinear glass-blur sample coordinates into four `float4` texcoords
  (`t1..t4.xyzw`) and swizzles `.zw` in `ps_2_0`. Interpolating only 2
  components per stage breaks Aero Glass blur, cube/volume 3D coordinates,
  and projective `texldp`.
* **Specular Gouraud (`oD1` / `v1` / `D3DFVF_SPECULAR` / `SPECULARENABLE`)**:
  Ignoring `D3DFVF_SPECULAR`, `D3DDECLUSAGE_COLOR[1]`, VS `oD1`, PS `v1`, or
  `D3DDDIRS_SPECULARENABLE` silently produces wrong shading while falsely
  advertising `D3DPSHADECAPS_SPECULARGOURAUDRGB`. Flat vs Gouraud and
  perspective-correct interpolation must match diffuse color rules, and
  clipping must interpolate specular channels.
* **Full-screen software PS latency**: Propagating screen-space `dx`/`dy`
  through 40-instruction `dwmcore.dll` blur shaders across full desktop frames
  when all bound samplers are single-mip non-anisotropic `MIN == MAG` wastes
  3x CPU time and risks stalling `DwmFlush` under QEMU TCG.

## 4. Miniport (`g7w11.sys`) & DWM Desktop Composition (`dwmcore.dll`)

* **Gamma ramp validation**: `G7UpdateActiveVidPnPresentPath` must accept
  `UNINITIALIZED` (no-op), `DEFAULT` (clear custom LUT), and valid
  `RGB256x3x16` (copy 1536-byte LUT), while rejecting malformed sizes/pointers
  or unsupported ramp types.
* **Flip Present rejection**: `d3d10level9.dll` / `IDXGISwapChainDWM` can
  submit `Flags.Flip` (and `Flip | FlipWithNoWait`) to `G7Present` with no
  destination allocation. Rejecting `Flags.Flip` breaks DWM presentation;
  flips must validate VRAM bounds and update DISPI scanout cleanly.
* **Missing `DxgkDdiGetScanLine`**: Returning `STATUS_NOT_SUPPORTED` can
  prevent DXGI/DWM VBlank timing sync; a 60 Hz QPC-derived scanline must
  handle `VidPnTargetId != 0` and zero frequency safely.
* **Shared GDI redirection surface opening**: `G7UmdOpenResource` must
  initialize `mip_levels = 1` and preserve KM allocation handles so `dwmcore`
  can sample live redirected window surfaces via `OpenSharedResource`.
* **Baseline driver regression**: Regular (`PS20=0`) builds must remain
  isolated from experimental PS20/Aero caps and continue compiling cleanly.
* **Verification rule**: Passing `D3D10CreateDevice1` FL 9_1 is necessary but
  insufficient for Aero; only live `DwmIsCompositionEnabled`, translucent
  glass (`opaque=0`), non-zero red/blue background deltas in `G7GLASS.EXE`,
  and `receipt.py --require-aero` qualify Aero Glass.
