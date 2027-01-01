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
  textures and precision loss must retain the compiled software path.
  Preserve the branch probe and exercise failed submissions on plain QEMU.
* Old firmware must not consume new scale encodings. Use a separate capability
  register. Keep all executable code and GPU addresses out of the guest ABI.
* A working shader does not establish desktop composition. Require the live
  DWM state before and after Present and both Glass background changes.

## Texture footprint checks

Check 2x minification along U and V independently with a two-color edge
at the center of the long axis. A point or single bilinear lookup gives
solid red there. The two bilinear taps should contribute 75% red and
25% green or blue, respectively. Repeat at the same position with the
anisotropy limit set to one, and preserve the seven magnification checks.
Degenerate, nonfinite and isotropic footprints must avoid unsafe casts and
normalization by zero. Each tap must retain the sampler's address mode.

## What is translated

Shader creation compiles a bounded D3D9 token stream into an immutable
program per shader object. Vertex and pixel execution consume typed
instructions, so neither the vertex loop nor the pixel loop decodes
raw D3D tokens. Both stages read the current constant registers at draw
time. See [execution boundaries](UMD_SM2_FAILURE_MODES.md).

For the native path, the driver follows the sources of each output lane
through temporaries, masks, swizzles, negation, DEF constants, MOV, MUL,
ADD, SUB, MAD and uniform MIN/MAX. It specializes only programs whose
position is representable as independent X/Y scales in units of 1/256,
whose Z/W and diffuse values pass through, and whose pixel output adds
a uniform RGBA bias. The firmware checks the program encoding and draws
with a fixed, precompiled G15C pair. Existing restrictions on coverage,
target size (128×128), flat color and render state still apply. Other
supported programs run through the CPU executor. Mesa's offline compiler
can translate additional programs, but these binaries are never accepted
as arbitrary code from the guest.

## Replay a Windows boot

Build the PS20 profile and package it with both `--ps20` and
`--queue-stress`. Follow the disposable boot steps in [README](README.md).
From the repository root, check one complete Windows COM1 recording.

```sh
python3 drivers/graphics/wddm/receipt.py guest.log \
  --require-shader --require-hwvp --require-translation --require-stress \
  --require-depth --require-linear --require-aniso --require-eight --require-packed
```

For Aurora Metal append `--bench bench.log --require-sm2`. For the J516c
append `--board receipt --previous before-ram.bin --require-sm2 --require-combined`.
Preserve the previous receipt before boot. The checker correlates raw
geometry, uniform values, coverage and native fences with guest readback.
The second pair draws 32×96 then 96×32 using the same shader handles.
Each draw covers 3,072 pixels. The asymmetric colors and coverage masks
must also change. The complete workload retires 137 submissions.

Add `--require-aero` for a separate composition verdict. Inspect the
[Windows 7 device findings](AERO_NOTES.md) on failure.
