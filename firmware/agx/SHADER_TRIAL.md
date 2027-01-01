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
set -- --require-hwvp --require-shader --require-stress --require-depth --require-linear \
       --require-translation --require-aniso --require-eight --require-packed
python3 -B "$check" cold.log "$@"
python3 -B "$check" com.log --bench bench.log "$@" --require-sm2
python3 -B "$check" guest.bin --board receipt --previous before-ram.bin \
    "$@" --require-sm2 --require-combined
```

## What the captures establish

The original V3 command carries raw XY, a constant diffuse RGB and the fragment
bias. The program fixes Z at zero, W and alpha at one, and XY scale at
one half. Both colors use exact multiples of 1/256. The host checks every
pixel against zero or the expected opaque color before returning the mask.
The Windows driver still expands the mask into the locked destination.

The original trial selected one bytecode pair. The
[compiled path](../../drivers/graphics/wddm/TRANSLATION.md) now recognizes
compatible expressions in the typed shader program. A separate capability
register selects independent X and Y scales. Older firmware retains the
original half-scale command. The 128×128 viewport and uniform-color
restrictions remain. Matching the two device creation results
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

## Original J516c result, 2026-12-31

Revision `c56119990fa0` passed on the M3 Max G15C in a 16-vCPU RAM
guest running Windows 7 Professional SP1 x64, build 7601. The disposable
WDDM 1.1 package ran at 800×600. This result applies to that profile.

| Observation | Captured result |
|---|---|
| D3D9 and 9Ex HAL creation | Both probes returned S_OK with HWVP and skipped the software VP retry |
| Vertex and pixel programs | vs_2_0 MUL/MOV, ps_2_0 ADD/MOV, bundle SHA-256 `45a7c74587dfe365f93516cca1b0f8edf285095f698191260295553b53121699` |
| Shader job | Fence 134, six input vertices, XY checksum `FF142F9D`, diffuse `204080`, bias `C04000` |
| Readback | 4,096 covered pixels, ARGB `FFDF8080`, mask checksum `DBCD3A45` on both sides |
| Queue | 2,058 triangles across 135 submissions, four outstanding at peak |
| Other checks | Both conditional paths, nine depth/stencil samples, linear filtering, two-texture checks and the final unscaled draw passed |
| Desktop | Eleven frame conversions verified during the trial. DWM composition and Aero remained off |

The generic software-renderer heuristic recognizes the g7umd driver name.
For this hybrid driver, the two device creation logs and the per-draw
retirement and readback records distinguish the paths. Unmatched programs
still depend on the CPU subset. The ordinary installed driver is separate.

## Compiled SM2 result on J516c, 2026-12-31

Revision `90e259e` passed the extended draw checks on QEMU, Aurora Metal
and a temporary 16-vCPU Windows 7 SP1 guest on M3 Max. The board and
Metal both retired 2,062 primitives in 137 submissions. The board captured
720 desktop frames with 11 verified samples. The Windows checks also
matched every pixel on the two- and eight-input paths, packed vertex
draw, linear stretch and stripe grid. Those additional texture and
packed vertex operations use the CPU rasterizer.

| G15C fence | Scale X, Y | Pixels | ARGB | Coverage checksum |
| --- | --- | --- | --- | --- |
| 134 | 1/2, 1/2 | 4,096 | FFDF8080 | DBCD3A45 |
| 135 | 1/4, 3/4 | 3,072 | FF4080BF | FD2F60C5 |
| 136 | 3/4, 1/4 | 3,072 | FF9F409F | 1ED65AC5 |

Fences 135 and 136 reused the same VS and PS objects after changing
their constants. The firmware ran the resident G15C program with the
derived uniforms. General SM2 execution still uses the CPU. Windows
returned 0x80004002 for the DWM feature-level 9_1 request on all three
backends. Both live glass deltas were zero. The [capability comparison](../../drivers/graphics/wddm/AERO_NOTES.md)
records the outstanding requirements.
