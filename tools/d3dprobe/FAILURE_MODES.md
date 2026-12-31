# Direct3D 9 and Aero failure cases

The acceptance run uses Windows 7 SP1 x64. Keep these failure cases separate
in the [graphics lab](../aero/).

* A missing import, runtime library, bad manifest, unsupported OS or session,
  or an inaccessible window may prevent the probe from running at all.
  Require a complete record and the expected exit status.
* A local D3D9 DLL may identify itself as a HAL or even implement 9Ex on
  XDDM. Check the origin, adapter and D3DKMT independently. Vertex processing
  flags alone cannot establish hardware rasterization.
* A GDI theme can paint a gradient while desktop composition is disabled.
  Check DWM and test actual transmission through glass with G7GLASS.
* Device creation may succeed while a backbuffer has the wrong format, a
  rectangle is clipped, a triangle is culled, or a shader fails validation.
  Read back fixed-function and shader draws separately. Check pixels on
  both sides of geometry edges and keep Present results separate.
* A 9Ex object may have no usable adapter, no matching LUID, or no device.
  Check the 9Ex draw, both sample pixels and PresentEx separately.
* Truncation, duplicated fields or a stale partial log can conceal a failed
  draw. Require the serial completion marker and link the result to the
  original capture by SHA-256. Keep paths, window contents and machine
  identifiers out of the numeric report.

## Optional linear filtering trial

A capability bit, a valid texture handle and a successful Present cannot
distinguish bilinear filtering from a point sample. A uniform texture
cannot reveal a lost UV stream. Draw a two-by-two texture with four
distinct colors. Require exact texel centers, both edge midpoints and the
four-way average to survive render-target readback. Check the texture
pitch before writing, and release the binding and resource on failure.
This trial is opt-in and runs after the existing shader probe.

## Optional depth and stencil trial

Nonzero `ZCmpCaps` and `StencilCaps` bits alone cannot prove working depth
or stencil buffering. Keep these concrete failure modes covered under
`--require-depth`:

* `CheckDeviceFormat(D3DUSAGE_DEPTHSTENCIL)` or `CheckDepthStencilMatch`
  may fail for `D3DFMT_D24S8` or `D3DFMT_D16` (for example if arbitrary
  color depth matching or `D3DMULTISAMPLE_NONE` quality levels are missing).
  Check and report both format HRESULTs before drawing.
* Drawing far geometry before near geometry passes even with depth testing
  broken (painter's order). Draw the near quad before the overlapping far
  quad with `D3DCMP_LESS` on both `D24S8` and `D16`, and verify both the
  occluded overlap and the unoccluded far pixel.
* `D3DRS_ZWRITEENABLE = FALSE` can be ignored, leaving stale depth that
  wrongly rejects a later deeper quad. Verify that a no-ZWrite draw still
  writes color while allowing a later deeper quad to overwrite the overlap.
* A depth-only `Clear(D3DCLEAR_ZBUFFER)` on `D24S8` can erase the stencil
  channel, or `D3DRS_COLORWRITEENABLE = 0` can skip stencil/depth updates.
  Clear stencil to `1`, perform a depth-only clear, draw a depth-only
  blocker with `COLORWRITEENABLE = 0`, then verify stencil preservation
  and `D3DRS_STENCILZFAIL = D3DSTENCILOP_KEEP`.
* Testing only symmetric `D3DCMP_EQUAL` misses reversed D3D9 stencil
  comparison order `((ref & mask) func (buf & mask))`, and single-sided
  draws miss `D3DRS_TWOSIDEDSTENCILMODE`. Draw a CW quad (`INCRSAT` to 2)
  and a CCW quad (`ZERO` to 0) with `D3DCULL_NONE`, then shade with
  `D3DCMP_LESS` and `STENCILREF = 1` so only the CW Z-passing region
  passes (`1 < 2`) while both Z-failed (`1 < 1`) and CCW (`1 < 0`) regions
  remain background.
* Leaking a bound depth surface or dirty depth/stencil render state into
  subsequent work can break cleanup or later passes. Always restore the
  prior depth-stencil binding and common render states and release all
  created surfaces on every exit path.
