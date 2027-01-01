# Windows shader translation trial

## Failure cases to exercise

* A token matcher can pass the original draw. Use another vertex/pixel pair
  with temporaries, source swizzles, disjoint destination masks, arithmetic
  and constants outside c0. Rebind the same shaders with different data.
* Reused constants, swapped axes, a software pre-transform, the old half
  scale, or a stale fence can produce plausible center pixels. Check an
  interior and exterior sample on each axis, the original raw coordinates,
  full host coverage and per-draw constants, then repeat a flat draw.
* Unsupported operands, invalid ranges, nonuniform inputs, control flow,
  textures and precision loss must leave the original interpreter available.
  Preserve the branch probe and exercise failed submissions on plain QEMU.
* Old firmware must not consume new scale encodings. Use a separate capability
  register. Keep all executable code and GPU addresses out of the guest ABI.
* A working shader does not establish desktop composition. Require the live
  DWM state before and after Present and both Glass background changes.
