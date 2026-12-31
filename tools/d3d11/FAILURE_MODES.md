# Direct3D 11 failure cases

* Windows 7 may lack optional SDK components. Avoid a dependency on an
  installed shader compiler, DirectX SDK or C runtime. Load DXGI and D3D11
  from the system directory. Report missing exports and creation errors.
* WARP may succeed after a hardware device fails. Record the results for
  each requested driver, the selected driver and the actual feature level.
* Bad shader signatures, bytecode, input offsets, rasterizer winding or
  a driver rejecting a resource can produce a blank or partial frame.
  Check creation results, clear color, primary colors, culled background
  and an interpolated pixel after reading the staging texture.
* The returned pitch can include padding. Hash only the actual RGBA pixels.
  Verify that the color channels survive the BGRA conversion for a GDI copy.
* A successful readback can precede a hidden or failed presentation.
  DXGI_STATUS_OCCLUDED is a nonnegative status. Retry briefly and check
  three visible patches. A GDI copy must pass the same check. Keep a
  headless draw separate from visible desktop qualification.
* Close events and failed presents must release resources and finish
  without modal prompts. A partial or missing serial record cannot pass.

See the [Windows graphics lab](../aero/) for the complete runs.
