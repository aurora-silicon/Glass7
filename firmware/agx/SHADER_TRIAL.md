# Windows 7 vertex and pixel shader trial

## Failure modes

* Success with software vertex processing, a shader created but never drawn,
  CPU coverage in place of a retired job or stale captures must not qualify
  a physical shader result. Match the actual HAL device flags, instruction
  inputs, output pixels, full coverage mask, queue fence and retirement.
* A passthrough vertex shader could pass a centered-quad color test. Submit
  a full clip-space quad and scale XY to one half in the vertex program.
  A missed multiply paints 16,384 pixels instead of 4,096. A missed pixel
  add leaves the input color. Require both the background and foreground.
* Reject mismatched code, helper, translator metadata or unsupported
  operands. Only one build-pinned, precompiled pair can execute. No guest
  shader bytes, GPU addresses or variable-length programs cross the BAR.
* Reject mixed program batches and stale uniforms. The next flat draw must
  see identity scaling and zero bias. A changed constant must be visible to
  the GPU before the doorbell. The render queue must retire before reuse.
* Preserve the regular driver, installed boot payload and physical disk.
  Run only on disposable media. Verify the emulator first, repeat on
  hardware with a fresh receipt, then check the installed desktop.

## Reproduce the three paths

Build the disposable [WDDM driver](../../drivers/graphics/wddm/README.md)
with `PS20=1` and package with `--ps20 --queue-stress`. Use the same
signed guest disk for all runs. Keep the installed OS out of this trial.

1. On a cold QEMU boot the HAL can accept hardware vertex processing
   (HWVP) while the driver falls back to CPU rendering. Use this to check
   the Windows API contract in isolation from the firmware.
2. Build the [Aurora host](TRIANGLE.md) with `--wddm-irq --triangles`.
   Its Metal implementation consumes the same raw inputs and bias as the
   M3 Max. Save both the COM1 transcript and the host log.
3. Run the [Mesa compiler E2E](../../tools/agx-shaders/README.md) into a
   fresh private directory. Use its `exports/d3dprobe_sm20` directory for
   `--render-shaders` in `firmware/agx/verify_combined.py` and for
   `--agx-triangle GLASS DIRECTORY` in the combined RAM profile with
   `--agx-present GLASS PRESENT`. Retain the initial RAM record, final
   record and guest log separately. Check the installed disk and boot
   payload hashes before restoring the regular desktop.

Run the following from the checkout root with the private capture paths.

```sh
check=drivers/graphics/wddm/receipt.py
set -- --require-hwvp --require-shader --require-stress --require-depth --require-linear
python3 -B "$check" cold.log "$@"
python3 -B "$check" com.log --bench bench.log "$@" --require-sm2
python3 -B "$check" guest.bin --board receipt --previous before-ram.bin \
    "$@" --require-sm2 --require-combined
```

## What the captures establish

The V3 command carries raw XY, a constant diffuse RGB and the fragment
bias. The program fixes Z at zero, W and alpha at one, and XY scale at
one half. Both colors use exact multiples of 1/256. The host checks every
pixel against zero or the expected opaque color before returning the mask.
The Windows driver still expands the mask into the locked destination.

Only one bytecode pair, one 128×128 viewport and one uniform-color draw
format have this native path. Matching the two device creation results
alone cannot qualify shader execution. The physical replay also checks
the pinned shader identifiers, retired draw, 4,096-pixel mask, subsequent
unscaled draw, desktop conversion, AP park and GPU teardown. Desktop
composition needs its own successful `--require-aero` result.

### Vertex shader 2.0 capabilities

The Win7 HAL can reject the entire adapter if the number of vertex
streams is below eight or static flow control has zero depth. Checking
device caps alone would miss missing backing state or both branches
taking the same path. Exercise one Boolean conditional in the driver
fallback with opposite values and verify the outer pixel changes while
the center stays filled. Reject nested blocks, duplicate ELSE, missing
ENDIF, invalid Boolean registers and incomplete position writes. This
draw must never match the pinned GPU program or consume a queue slot.
