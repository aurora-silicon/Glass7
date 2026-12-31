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
